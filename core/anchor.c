#include "anchor.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmu.h"
#include "trans_cache.h"
#include "jit_image.h"

/* The page tables are walked from the translating CPU's own thread, with its current TTBR0 --
   the same context the block's fetch used -- so a walk here answers for the mapping the block
   really runs in. Nothing below walks with a lock held. */

/* A page's answer, cached per thread: user blocks are translated a page's worth at a time (a
   page unit, a pre-decode pass, a replay), and every one of those lookups asks for the same
   page. The table is direct-mapped by the page number -- 256 pages, 4 MB of address space, so
   pages next to each other do not collide -- and a slot holds either the extent its page was
   found in (base, span, pinned) or that the page has no anchor (span 0). The epoch is the
   machine's (hv_anchor_init gives every instance a fresh one), so a cached answer cannot be
   handed to a later machine that reuses the same address. */
#define ANCHOR_CACHE 256
typedef struct {
    uint64_t epoch, page, base, span;
    uint8_t pinned;
} AnchorCache;
static __thread AnchorCache anchor_cache[ANCHOR_CACHE];
static uint64_t anchor_epoch_next;

static AnchorCache *anchor_slot(uint64_t page) {
    return &anchor_cache[(page >> HV_TLB_PAGE_BITS) & (ANCHOR_CACHE - 1)];
}

/* 1: an extent covering va (base_out and pinned_out set); -1: the page is known to have no
   anchor; 0: no cached answer for this page. */
static int anchor_cache_get(HvMachine *m, uint64_t page, uint64_t va, uint64_t *base_out, uint8_t *pinned_out) {
    AnchorCache *c = anchor_slot(page);
    if (c->epoch != m->anchor_epoch || c->page != page) return 0;
    if (!c->span) return -1;
    if (va - c->base >= c->span) return 0;
    if (base_out) *base_out = c->base;
    if (pinned_out) *pinned_out = c->pinned;
    return 1;
}

static void anchor_cache_put(HvMachine *m, uint64_t page, uint64_t base, uint64_t span, uint8_t pinned) {
    AnchorCache *c = anchor_slot(page);
    c->epoch = 0;
    c->page = page;
    c->base = base;
    c->span = span;
    c->pinned = pinned;
    c->epoch = m->anchor_epoch;
}

void hv_anchor_init(HvMachine *m) {
    if (!m) return;
    pthread_mutex_init(&m->anchor_mu, NULL);
    m->anchor_epoch = __atomic_add_fetch(&anchor_epoch_next, 1, __ATOMIC_RELAXED);
    m->nmap_anchors = 0;
    m->nno_anchors = 0;
    m->no_anchor_next = 0;
}

/* The registry is read on every user block's record and lookup, without the mutex: a slot's
   base is written once before the count that names it is published, and only its span and pinned
   flag can change after that. Aligned 64-bit loads and stores on arm64 are atomic, which is the
   whole protocol the rest of this engine already relies on (HvTlbEntry, the slot arrays). A hit
   fills the thread's slot for the page; a miss is the caller's to remember. */
static int anchor_find(HvMachine *m, uint64_t va, uint64_t *base_out, uint8_t *pinned_out) {
    uint64_t pgmask = (1ull << HV_TLB_PAGE_BITS) - 1;
    uint64_t page = va & ~pgmask;
    uint32_t n = __atomic_load_n(&m->nmap_anchors, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < HV_MAP_ANCHORS; i++) {
        uint64_t base = __atomic_load_n(&m->map_anchors[i].base, __ATOMIC_RELAXED);
        uint64_t span = __atomic_load_n(&m->map_anchors[i].span, __ATOMIC_RELAXED);
        if (span && va - base < span) {
            uint8_t pinned = __atomic_load_n(&m->map_anchors[i].pinned, __ATOMIC_RELAXED);
            anchor_cache_put(m, page, base, span, pinned);
            if (base_out) *base_out = base;
            if (pinned_out) *pinned_out = pinned;
            return 1;
        }
    }
    return 0;
}

/* The registry's answer with the thread cache in front: 1 and the extent's base (and pinned
   flag) when one covers va, 0 otherwise. A page the cache has already answered without an
   anchor costs nothing; a registry scan that misses is not cached here, because hv_anchor_for_block
   decides what a page with no extent in the registry is (discovery, no-anchor, full registry). */
static int anchor_lookup(HvMachine *m, uint64_t va, uint64_t *base_out, uint8_t *pinned_out) {
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    int c = anchor_cache_get(m, page, va, base_out, pinned_out);
    if (c > 0) return 1;
    if (c < 0) {
        if (base_out) *base_out = 0;
        if (pinned_out) *pinned_out = 0;
        return 0;
    }
    return anchor_find(m, va, base_out, pinned_out);
}

uint64_t hv_map_anchor_lookup(HvMachine *m, uint64_t va, int user) {
    if (!m || !va) return 0;
    /* The kernel image's rule first, unchanged: its blocks anchor to the text anchor whatever
       their mapping looks like, and a user mapping's base is never within the window of it. An
       EL1 block never takes a user mapping's extent: iBoot and the kernel run at low and high
       VAs whose plans are the kernel rule's alone. */
    uint64_t k = hv_trans_cache_entry_anchor(m->text_anchor, va);
    if (k || !user) return k;
    if ((va >> 55) & 1) return 0;   /* canonical low VAs only */
    uint64_t base = 0;
    return anchor_lookup(m, va, &base, NULL) ? base : 0;
}

/* Grow an extent the descent reached (slot idx is the registry's, found by nearest_anchor_below):
   the span only grows, so a CAS loop from any reader's thread is all a merge needs -- no mutex to
   take and no scan of the registry, which a full registry (2048 slots in the 2026-12-28 log)
   charged on every newly translated page. */
static int grow_anchor(HvMachine *m, uint32_t idx, uint64_t base, uint64_t top, int pinned) {
    if (idx >= HV_MAP_ANCHORS || top <= base || top - base > HV_ANCHOR_SPAN_MAX) return 0;
    uint64_t want = top - base;
    uint64_t cur = __atomic_load_n(&m->map_anchors[idx].span, __ATOMIC_RELAXED);
    while (cur < want) {
        if (__atomic_compare_exchange_n(&m->map_anchors[idx].span, &cur, want, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            break;
    }
    if (pinned) __atomic_store_n(&m->map_anchors[idx].pinned, 1, __ATOMIC_RELAXED);
    uint64_t span = __atomic_load_n(&m->map_anchors[idx].span, __ATOMIC_RELAXED);
    uint8_t pn = __atomic_load_n(&m->map_anchors[idx].pinned, __ATOMIC_RELAXED);
    anchor_cache_put(m, top - (1ull << HV_TLB_PAGE_BITS), base, span, pn);
    return 1;
}

/* Returns 1 when the extent is added to the registry, 0 when the registry is full: the caller
   then remembers the run as one without an anchor so no block walks it again. */
static int publish_anchor(HvMachine *m, uint64_t base, uint64_t top, int pinned) {
    if (top <= base || top - base > HV_ANCHOR_SPAN_MAX) return 0;
    uint64_t span = top - base;
    /* A full registry takes no lock: no slot can be added, and the descent already grew the
       extent it reached through grow_anchor (so a base that got here is new). */
    if (__atomic_load_n(&m->nmap_anchors, __ATOMIC_ACQUIRE) >= HV_MAP_ANCHORS) return 0;
    pthread_mutex_lock(&m->anchor_mu);
    uint32_t n = m->nmap_anchors;
    for (uint32_t i = 0; i < n && i < HV_MAP_ANCHORS; i++) {
        if (__atomic_load_n(&m->map_anchors[i].base, __ATOMIC_RELAXED) == base) {
            uint64_t old = __atomic_load_n(&m->map_anchors[i].span, __ATOMIC_RELAXED);
            if (span < old) span = old;
            else __atomic_store_n(&m->map_anchors[i].span, span, __ATOMIC_RELAXED);
            if (pinned) __atomic_store_n(&m->map_anchors[i].pinned, 1, __ATOMIC_RELAXED);
            uint8_t pn = __atomic_load_n(&m->map_anchors[i].pinned, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&m->anchor_mu);
            anchor_cache_put(m, top - (1ull << HV_TLB_PAGE_BITS), base, span, pn);
            return 1;
        }
    }
    if (n < HV_MAP_ANCHORS) {
        uint32_t i = n;
        __atomic_store_n(&m->map_anchors[i].base, base, __ATOMIC_RELAXED);
        __atomic_store_n(&m->map_anchors[i].pinned, (uint8_t)(pinned != 0), __ATOMIC_RELAXED);
        __atomic_store_n(&m->map_anchors[i].span, span, __ATOMIC_RELAXED);
        __atomic_store_n(&m->nmap_anchors, i + 1, __ATOMIC_RELEASE);
        fprintf(stderr, "hengevm: user mapping anchored at %llx (a block at %llx, %llu MB below it)%s\n",
                (unsigned long long)base, (unsigned long long)top - 1,
                (unsigned long long)(span >> 20), pinned ? " (dyld shared cache: pinned)" : "");
        pthread_mutex_unlock(&m->anchor_mu);
        anchor_cache_put(m, top - (1ull << HV_TLB_PAGE_BITS), base, span, (uint8_t)(pinned != 0));
        /* The shared cache's records in the placed-code image waited for this anchor: the first
           restore ran before any user mapping was anchored, so ask for their pass now (once a
           boot). Other mappings' anchors are not asked for -- their blocks replay. */
        if (pinned) hv_jit_image_user_anchor(m);
        return 1;
    }
    pthread_mutex_unlock(&m->anchor_mu);
    return 0;
}

int hv_anchor_pinned(HvMachine *m, uint64_t va) {
    if (!m || !va || (va >> 55) & 1) return 0;
    uint8_t pinned = 0;
    return anchor_lookup(m, va, NULL, &pinned) ? pinned : 0;
}

static void publish_noanchor(HvMachine *m, uint64_t base, uint64_t top) {
    if (top <= base) return;
    pthread_mutex_lock(&m->anchor_mu);
    for (uint32_t i = 0; i < m->nno_anchors; i++) {
        if (__atomic_load_n(&m->no_anchors[i].base, __ATOMIC_RELAXED) == base) {
            uint64_t span = top - base;
            if (span > __atomic_load_n(&m->no_anchors[i].span, __ATOMIC_RELAXED))
                __atomic_store_n(&m->no_anchors[i].span, span, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&m->anchor_mu);
            return;
        }
    }
    uint32_t i = m->nno_anchors < HV_NO_ANCHORS ? m->nno_anchors++ : (m->no_anchor_next++) % HV_NO_ANCHORS;
    __atomic_store_n(&m->no_anchors[i].base, base, __ATOMIC_RELAXED);
    __atomic_store_n(&m->no_anchors[i].span, top - base, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&m->anchor_mu);
}

static int in_noanchor(HvMachine *m, uint64_t va) {
    uint32_t n = __atomic_load_n(&m->nno_anchors, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < HV_NO_ANCHORS; i++) {
        uint64_t base = __atomic_load_n(&m->no_anchors[i].base, __ATOMIC_RELAXED);
        uint64_t span = __atomic_load_n(&m->no_anchors[i].span, __ATOMIC_RELAXED);
        if (span && va - base < span) return 1;
    }
    return 0;
}

/* A descent's step cap: HV_ANCHOR_WALK_STEPS, else the default. A cap bounds the one-time hitch
   a long run's first block pays; the tests set it small to reach it without mapping gigabytes. */
static int walk_steps(void) {
    static int cap;
    if (!cap) {
        const char *v = getenv("HV_ANCHOR_WALK_STEPS");
        int n = v ? atoi(v) : 0;
        cap = n > 0 && n < HV_ANCHOR_WALK_STEPS ? n : HV_ANCHOR_WALK_STEPS;
    }
    return cap;
}

/* The extent the descent from `below` can meet first: one that already covers that page, else the
   nearest extent that ends at or below it. The descent checks its pages against this one extent
   instead of searching the registry at every step: a walk of a large mapping is tens of thousands
   of steps, and the registry is no longer small enough to scan inside that loop. The slot index
   comes back too, so a merge grows it directly (grow_anchor). */
static void nearest_anchor_below(HvMachine *m, uint64_t below, uint64_t *base, uint64_t *span,
                                 uint8_t *pinned, uint32_t *idx) {
    uint32_t n = __atomic_load_n(&m->nmap_anchors, __ATOMIC_ACQUIRE);
    uint64_t best_end = 0, bb = 0, bs = 0;
    uint8_t bp = 0;
    uint32_t bi = 0;
    int covers = 0;
    for (uint32_t i = 0; i < n && i < HV_MAP_ANCHORS; i++) {
        uint64_t b = __atomic_load_n(&m->map_anchors[i].base, __ATOMIC_RELAXED);
        uint64_t s = __atomic_load_n(&m->map_anchors[i].span, __ATOMIC_RELAXED);
        if (!s || b >= below || b > UINT64_MAX - s) continue;
        uint64_t end = b + s;
        int c = end > below;
        if ((covers && !c) || (!covers && !c && end <= best_end)) continue;
        covers = c;
        best_end = end;
        bb = b;
        bs = s;
        bp = __atomic_load_n(&m->map_anchors[i].pinned, __ATOMIC_RELAXED);
        bi = i;
    }
    *base = bb;
    *span = bs;
    *pinned = bp;
    if (idx) *idx = bi;
}

/* The macOS shared region's window: the dyld shared cache is mapped somewhere inside it, its
   header page ("dyld_v1") at the bottom. Sequoia faults the cache's pages in lazily, so the
   page tables between a block's page and that header are mostly unpresent and a contiguous
   descent ends at the first hole; inside this window the descent steps over holes down to the
   magic instead. mmu.c counts light fills in the same range. */
#define ANCHOR_SHARED_BASE 0x180000000ull
#define ANCHOR_SHARED_SIZE 0x100000000ull

/* Walk down from the block's page to the run's base, at the mappings' own granularity: a block
   descriptor's size (8 MB and up where the guest maps them) is stepped over whole. The base is
   the first page of the contiguous mapped, readable run -- or the page whose first bytes are the
   dyld shared cache header's magic, whichever comes first from above. */
static uint64_t anchor_discover(HvCpu *cpu, uint64_t va) {
    HvMachine *m = cpu->m;
    const uint64_t pg = 1ull << HV_TLB_PAGE_BITS, pgmask = pg - 1;
    uint64_t page = va & ~pgmask;
    if (page < pg) return 0;
    uint64_t cur = page, low = page;
    uint64_t anchor = 0;
    int pinned = 0, merged = 0;
    int shared_region = page - ANCHOR_SHARED_BASE < ANCHOR_SHARED_SIZE;
    int shared_done = 0;
    int cap = walk_steps();
    uint64_t known_base = 0, known_span = 0;
    uint8_t known_pinned = 0;
    uint32_t known_idx = 0;
    nearest_anchor_below(m, page, &known_base, &known_span, &known_pinned, &known_idx);
    for (int steps = 0; steps < cap; steps++) {
        if (shared_region && cur < ANCHOR_SHARED_BASE) { shared_done = 1; break; }
        HvWalk w;
        hv_mmu_walk(cpu, cur, HV_ACC_READ, 0, &w);
        /* A page whose access flag is clear is mapped and readable like any other: xnu clears it to
           age a page, and taking that fault as the run's end split every aged mapping into one-page
           anchors -- the 2026-12-28 Sequoia log filled all 2048 slots that way, none pinned, never
           reaching the shared cache's dyld_v1 page. Only an unmapped or unreadable page ends it. */
        int mapped = !w.fsc || (w.fsc >= HV_FSC_ACCESS(0) && w.fsc <= HV_FSC_ACCESS(3));
        /* A leaf was found (the page is mapped), even if only to fault on permissions or its
           access flag: its physical page is known and its bytes can be read. */
        int present = !w.fsc || (w.fsc >= HV_FSC_ACCESS(0) && w.fsc <= HV_FSC_PERMISSION(3));
        if (!shared_region && (!mapped || !w.r)) { anchor = cur + pg; break; } /* the run ends here: its first page */
        /* The walk reached a page an extent already covers: the run below connects to that
           extent's confirmed run, so its base is this run's too, and the extent grows over what
           was just walked. Without this every block past an extent's top would walk the whole
           way down again. */
        if (known_span && cur >= known_base && cur - known_base < known_span) {
            anchor = known_base;
            pinned = known_pinned;
            merged = 1;
            break;
        }
        if (known_span && cur < known_base)
            nearest_anchor_below(m, cur, &known_base, &known_span, &known_pinned, &known_idx);
        if (present) {
            const uint8_t *p = hv_phys_ptr(m, w.pa & ~pgmask, 8);
            if (p && !memcmp(p, "dyld_v1", 7)) { anchor = cur; pinned = 1; break; }
        }
        /* In the shared region a page that is not present yet is only waiting to be faulted in,
           not the end of the mapping: step one page at a time through the holes (a present
           superpage could hold the header page partway in). Everywhere else a hole ends the run
           and a superpage is skipped whole. */
        uint64_t bs = !shared_region && w.block_size >= pg && !(w.block_size & (w.block_size - 1)) ? w.block_size : pg;
        uint64_t base = cur & ~(bs - 1);
        if (base < pg) break;                              /* reached VA 0: no base below */
        low = base - pg;
        cur = low;
    }
    if (!anchor) {
        /* The walk ran out of steps (or reached VA 0) without an end: no anchor for this run,
           and remember the range so the next block here does not walk it again. A descent
           through the whole shared-region window that found no header marks the window. */
        if (shared_region && shared_done)
            publish_noanchor(m, ANCHOR_SHARED_BASE, ANCHOR_SHARED_BASE + ANCHOR_SHARED_SIZE);
        else
            publish_noanchor(m, low, page + pg);
        anchor_cache_put(m, page, 0, 0, 0);
        return 0;
    }
    if (page - anchor >= HV_ANCHOR_SPAN_MAX) {
        anchor_cache_put(m, page, 0, 0, 0);
        return 0;                                          /* too far above its base to be worth anchoring */
    }
    int ok = merged ? grow_anchor(m, known_idx, anchor, page + pg, pinned)
                    : publish_anchor(m, anchor, page + pg, pinned);
    if (!ok) {
        /* The registry is full (or the span would pass its limit): no extent can be added for this
           run, so its blocks record raw and the descent is not paid for each of them. */
        publish_noanchor(m, anchor, page + pg);
        anchor_cache_put(m, page, 0, 0, 0);
        return 0;
    }
    return anchor;
}

uint64_t hv_anchor_for_block(HvCpu *cpu, uint64_t va, int user) {
    if (!cpu || !va) return 0;
    if (!user) return hv_trans_cache_entry_anchor(cpu->m->text_anchor, va);
    HvMachine *m = cpu->m;
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    uint64_t base = 0;
    int c = anchor_cache_get(m, page, va, &base, NULL);
    if (c > 0) return base;
    if (c < 0) return 0;
    if (anchor_find(m, va, &base, NULL)) return base;
    if (!hv_knob[HV_K_ANCHORS]) return 0;
    /* Once the registry is full no new extent can be added and no growing descent can publish
       one: the page records raw and remembers that without walking the page tables. The
       2026-12-28 log filled all 2048 slots in early boot, after which every new page descended
       again (and a full publish scanned the whole registry under its mutex). */
    if (__atomic_load_n(&m->nmap_anchors, __ATOMIC_ACQUIRE) >= HV_MAP_ANCHORS) {
        anchor_cache_put(m, page, 0, 0, 0);
        return 0;
    }
    if (in_noanchor(m, va)) {
        anchor_cache_put(m, page, 0, 0, 0);
        return 0;
    }
    return anchor_discover(cpu, va);
}

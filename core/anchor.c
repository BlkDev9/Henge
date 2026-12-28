#include "anchor.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mmu.h"
#include "trans_cache.h"

/* The page tables are walked from the translating CPU's own thread, with its current TTBR0 --
   the same context the block's fetch used -- so a walk here answers for the mapping the block
   really runs in. Nothing below walks with a lock held. */

void hv_anchor_init(HvMachine *m) {
    if (!m) return;
    pthread_mutex_init(&m->anchor_mu, NULL);
}

/* The registry is read on every user block's record and lookup, without the mutex: entries are
   written once under it before the count that names them is published, and a span grows after
   the entry is live. Aligned 64-bit loads and stores on arm64 are atomic, which is the whole
   protocol the rest of this engine already relies on (HvTlbEntry, the slot arrays). */
uint64_t hv_map_anchor_lookup(HvMachine *m, uint64_t va, int user) {
    if (!m || !va) return 0;
    /* The kernel image's rule first, unchanged: its blocks anchor to the text anchor whatever
       their mapping looks like, and a user mapping's base is never within the window of it. An
       EL1 block never takes a user mapping's extent: iBoot and the kernel run at low and high
       VAs whose plans are the kernel rule's alone. */
    uint64_t k = hv_trans_cache_entry_anchor(m->text_anchor, va);
    if (k || !user) return k;
    if ((va >> 55) & 1) return 0;   /* canonical low VAs only */
    uint32_t n = __atomic_load_n(&m->nmap_anchors, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < HV_MAP_ANCHORS; i++) {
        uint64_t base = __atomic_load_n(&m->map_anchors[i].base, __ATOMIC_RELAXED);
        uint64_t span = __atomic_load_n(&m->map_anchors[i].span, __ATOMIC_RELAXED);
        if (span && va - base < span) return base;
    }
    return 0;
}

static void publish_anchor(HvMachine *m, uint64_t base, uint64_t top, int pinned) {
    if (top <= base || top - base > HV_ANCHOR_SPAN_MAX) return;
    pthread_mutex_lock(&m->anchor_mu);
    for (uint32_t i = 0; i < m->nmap_anchors; i++) {
        if (__atomic_load_n(&m->map_anchors[i].base, __ATOMIC_RELAXED) == base) {
            uint64_t span = top - base;
            if (span > __atomic_load_n(&m->map_anchors[i].span, __ATOMIC_RELAXED))
                __atomic_store_n(&m->map_anchors[i].span, span, __ATOMIC_RELAXED);
            if (pinned) __atomic_store_n(&m->map_anchors[i].pinned, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&m->anchor_mu);
            return;
        }
    }
    if (m->nmap_anchors < HV_MAP_ANCHORS) {
        uint32_t i = m->nmap_anchors;
        __atomic_store_n(&m->map_anchors[i].base, base, __ATOMIC_RELAXED);
        __atomic_store_n(&m->map_anchors[i].pinned, (uint8_t)(pinned != 0), __ATOMIC_RELAXED);
        __atomic_store_n(&m->map_anchors[i].span, top - base, __ATOMIC_RELAXED);
        __atomic_store_n(&m->nmap_anchors, i + 1, __ATOMIC_RELEASE);
        fprintf(stderr, "hengevm: user mapping anchored at %llx (a block at %llx, %llu MB below it)%s\n",
                (unsigned long long)base, (unsigned long long)top - 1,
                (unsigned long long)((top - base) >> 20), pinned ? " (dyld shared cache: pinned)" : "");
    }
    pthread_mutex_unlock(&m->anchor_mu);
}

int hv_anchor_pinned(HvMachine *m, uint64_t va) {
    if (!m || !va || (va >> 55) & 1) return 0;
    uint32_t n = __atomic_load_n(&m->nmap_anchors, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < n && i < HV_MAP_ANCHORS; i++) {
        uint64_t base = __atomic_load_n(&m->map_anchors[i].base, __ATOMIC_RELAXED);
        uint64_t span = __atomic_load_n(&m->map_anchors[i].span, __ATOMIC_RELAXED);
        if (span && va - base < span) return __atomic_load_n(&m->map_anchors[i].pinned, __ATOMIC_RELAXED);
    }
    return 0;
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
    int pinned = 0;
    int cap = walk_steps();
    for (int steps = 0; steps < cap; steps++) {
        HvWalk w;
        hv_mmu_walk(cpu, cur, HV_ACC_READ, 0, &w);
        if (w.fsc || !w.r) { anchor = cur + pg; break; }   /* the run ends here: its first page */
        /* The walk reached a page an extent already covers: the run below connects to that
           extent's confirmed run, so its base is this run's too, and the extent grows over what
           was just walked. Without this every block past an extent's top would walk the whole
           way down again. */
        uint64_t known = hv_map_anchor_lookup(m, cur, 1);
        if (known && cur - known < HV_ANCHOR_SPAN_MAX) { anchor = known; pinned = hv_anchor_pinned(m, cur); break; }
        const uint8_t *p = hv_phys_ptr(m, w.pa & ~pgmask, 8);
        if (p && !memcmp(p, "dyld_v1", 7)) { anchor = cur; pinned = 1; break; }
        uint64_t bs = w.block_size >= pg && !(w.block_size & (w.block_size - 1)) ? w.block_size : pg;
        uint64_t base = cur & ~(bs - 1);
        if (base < pg) break;                              /* reached VA 0: no base below */
        low = base - pg;
        cur = low;
    }
    if (!anchor) {
        /* The walk ran out of steps (or reached VA 0) without an end: no anchor for this run,
           and remember the range so the next block here does not walk it again. */
        publish_noanchor(m, low, page + pg);
        return 0;
    }
    if (page - anchor >= HV_ANCHOR_SPAN_MAX) return 0;     /* too far above its base to be worth anchoring */
    publish_anchor(m, anchor, page + pg, pinned);
    return anchor;
}

uint64_t hv_anchor_for_block(HvCpu *cpu, uint64_t va, int user) {
    if (!cpu || !va) return 0;
    if (!user) return hv_trans_cache_entry_anchor(cpu->m->text_anchor, va);
    uint64_t a = hv_map_anchor_lookup(cpu->m, va, 1);
    if (a || !hv_knob[HV_K_ANCHORS]) return a;
    if (in_noanchor(cpu->m, va)) return 0;
    a = anchor_discover(cpu, va);
    return a;
}

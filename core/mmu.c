#include "mmu.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "exception.h"
#include "machine.h"
#include "scroll_trace.h"

extern int hv_wc_gate; /* defined with its note below; wc_key above it reads the gate */

/* VMSAv8-64 stage 1 translation for the EL1&0 regime, 4 KB, 16 KB and 64 KB
   granules, 48-bit VA and PA. There is no stage 2: HengeVM is the hypervisor. */

#define PAGE_MASK ((1ull << HV_TLB_PAGE_BITS) - 1)
#define OA_MASK 0x0000ffffffffffffull

static int granule_bits(uint32_t tg, int ttbr1) {
    if (ttbr1) return tg == 1 ? 14 : tg == 3 ? 16 : 12; /* TG1: 01 16K, 10 4K, 11 64K */
    return tg == 2 ? 14 : tg == 1 ? 16 : 12;            /* TG0: 00 4K, 01 64K, 10 16K */
}

/* This file is built with -mgeneral-regs-only, and the walk and the TLB fill
   call nothing in libc: hv_tlb_refill runs them from translated code without
   saving the guest's SIMD registers, which libc's memory routines would use. */
static HvRam *ram_of(HvMachine *m, uint64_t pa) {
    /* A walk's reads and its fill are mostly in the same region the last one used (the
       tables or the guest's RAM), so try that first; the bounds check makes a hit
       correct whatever the thread saw last. */
    static __thread HvMachine *last_m;
    static __thread int last_i = -1;
    if (last_m == m && last_i >= 0 && last_i < m->nram) {
        HvRam *r = &m->ram[last_i];
        if (pa - r->pa < r->size) return r;
    }
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if (pa - r->pa < r->size) {
            last_m = m, last_i = i;
            return r;
        }
    }
    return NULL;
}

/* A descriptor: RAM, 8 bytes, aligned. Device memory as a page table is not supported. */
static int read_desc(HvMachine *m, uint64_t pa, uint64_t *out) {
    HvRam *r = ram_of(m, pa);
    if (!r || pa + 8 - r->pa > r->size) return -1;
    *out = __atomic_load_n((const uint64_t *)(const void *)(r->host + (pa - r->pa)), __ATOMIC_RELAXED);
    return 0;
}

/* r, w and x at the EL asked about, from what was found, and the fault they leave the access
   with. A walk and a walk-cache hit both come here, so a hit answers exactly as the walk did: the
   EL asked about and PAN are the caller's, and change without the mapping changing. */
static void walk_perms(HvCpu *cpu, HvWalk *out, int el, HvAccess acc) {
    int el0_access = (out->ap & 1) && !(out->ap_table & 1);
    int read_only = (out->ap & 2) || (out->ap_table & 2);
    if (el == 0) {
        out->r = (uint8_t)el0_access;
        out->w = (uint8_t)(el0_access && !read_only);
        out->x = (uint8_t)!out->uxn;
    } else {
        int pan = (cpu->pstate_extra & HV_PSTATE_PAN) && !(cpu->pstate_extra & HV_PSTATE_UAO) && el0_access;
        out->r = (uint8_t)!pan;
        out->w = (uint8_t)(!pan && !read_only);
        /* EL1 never executes what EL0 can write. */
        out->x = (uint8_t)(!out->pxn && !(el0_access && !read_only));
    }
    if ((cpu->sctlr_el1 >> 19) & 1 && !read_only && (el == 0 ? el0_access : 1)) out->x = 0; /* WXN */
    int ok = acc == HV_ACC_READ ? out->r : acc == HV_ACC_WRITE ? out->w : out->x;
    if (!ok) out->fsc = HV_FSC_PERMISSION(out->level);
}

/* The walk itself: the descriptors, read one after another. hv_mmu_walk is this with the walk
   cache in front of it; hv_tlb_check_all is this without, since what it checks for is a walk
   cache's own way of being wrong. */
static void walk_page_tables(HvCpu *cpu, uint64_t va, HvAccess acc, int el, HvWalk *out) {
    *out = (HvWalk){0};
    uint64_t sctlr = cpu->sctlr_el1;
    if (!(sctlr & 1)) {
        /* MMU off: flat, everything allowed. Data is Device-nGnRnE, fetches Normal. */
        out->pa = va;
        out->r = out->w = out->x = 1;
        out->block_size = 1ull << 30;
        out->attr = acc == HV_ACC_EXEC ? 0xff : 0x00;
        return;
    }

    uint64_t tcr = cpu->tcr_el1;
    int hi = (va >> 55) & 1;
    int tbi = hi ? (tcr >> 38) & 1 : (tcr >> 37) & 1;
    int tbid = hi ? (tcr >> 52) & 1 : (tcr >> 51) & 1;
    if (acc == HV_ACC_EXEC && tbid) tbi = 0;
    uint32_t tsz = hi ? (tcr >> 16) & 63 : tcr & 63;
    int epd = hi ? (tcr >> 23) & 1 : (tcr >> 7) & 1;
    int hpd = hi ? (tcr >> 42) & 1 : (tcr >> 41) & 1;
    int g = granule_bits(hi ? (tcr >> 30) & 3 : (tcr >> 14) & 3, hi);
    if (tsz < 16) tsz = 16;
    if (tsz > 39) tsz = 39;
    int inputsize = 64 - (int)tsz;

    /* Bits above the input size must all match bit 55 (or bit 63 without TBI). */
    int top = tbi ? 55 : 63;
    uint64_t mask = (top - inputsize + 1 >= 64 ? ~0ull : ((1ull << (top - inputsize + 1)) - 1)) << inputsize;
    if ((va & mask) != (hi ? mask : 0) || epd) {
        out->fsc = HV_FSC_TRANSLATION(0);
        return;
    }

    int stride = g - 3;
    int levels = (inputsize - g + stride - 1) / stride;
    int level = 4 - levels;
    uint64_t base = (hi ? cpu->ttbr1_el1 : cpu->ttbr0_el1) & OA_MASK & ~1ull;
    int ap_table = 0, pxn_table = 0, uxn_table = 0;

    for (;; level++) {
        int shift = g + stride * (3 - level);
        int idx_bits = level == 4 - levels ? inputsize - shift : stride;
        uint64_t idx = (va >> shift) & ((1ull << idx_bits) - 1);
        uint64_t desc;
        if (read_desc(cpu->m, base + idx * 8, &desc) != 0) {
            out->fsc = 0x14 + level; /* synchronous external abort on a table walk */
            out->s1ptw = 1;
            return;
        }
        if (!(desc & 1)) {
            out->fsc = HV_FSC_TRANSLATION(level);
            return;
        }
        if (level < 3 && (desc & 2)) { /* table */
            base = desc & OA_MASK & ~((1ull << g) - 1);
            if (!hpd) {
                pxn_table |= (desc >> 59) & 1;
                uxn_table |= (desc >> 60) & 1;
                ap_table |= (desc >> 61) & 3;
            }
            continue;
        }
        if (level == 3 && !(desc & 2)) {
            out->fsc = HV_FSC_TRANSLATION(level);
            return;
        }
        if (level < 3) { /* block: 4K at levels 1-2, 16K and 64K at level 2 */
            if (level == 0 || (g != 12 && level == 1)) {
                out->fsc = HV_FSC_TRANSLATION(level);
                return;
            }
        }
        uint64_t size = 1ull << shift;
        out->block_size = size;
        out->pa = (desc & OA_MASK & ~(size - 1)) | (va & (size - 1));
        out->attr = (cpu->mair_el1 >> (((desc >> 2) & 7) * 8)) & 0xff;
        /* The leaf descriptor and where it was: the walk cache keeps both and reads it again on
           a hit, so a descriptor changed behind the cache's back (xnu clearing an access flag
           or invalidating a PTE, no TLBI) is walked again. */
        out->desc_pa = base + idx * 8;
        out->desc = desc;
        /* What permissions are worked out from, kept so that the walk cache can work them out
           again: the descriptor's own AP and the tables' aggregates. Filled even when the access
           flag is clear: the page is mapped, and an anchor descent has to see it as readable. */
        out->ap = (uint8_t)((desc >> 6) & 3);
        out->ap_table = (uint8_t)ap_table;
        out->uxn = (uint8_t)(((desc >> 54) & 1) | uxn_table);
        out->pxn = (uint8_t)(((desc >> 53) & 1) | pxn_table);
        out->level = (uint8_t)level;
        if (!(desc & (1u << 10))) {
            walk_perms(cpu, out, el, acc);
            out->fsc = HV_FSC_ACCESS(level);
            return;
        }
        walk_perms(cpu, out, el, acc);
        return;
    }
}

/* ---- the walk cache ---- */

/* The granule a walk of va uses, in bits: TG0 or TG1, by the regime the address is in. */
static int wc_granule(const HvCpu *cpu, uint64_t va) {
    uint64_t tcr = cpu->tcr_el1;
    int hi = (int)((va >> 55) & 1);
    return granule_bits((uint32_t)(hi ? (tcr >> 30) & 3 : (tcr >> 14) & 3), hi);
}

/* What a walk of va reads besides the page tables, hashed so two different register states cannot
   share a word: a plain XOR aliases (TCR and MAIR fields can cancel), and the walk reads TCR's
   TG/TBI/TBID/EPD/HPD/TSZ and MAIR's attribute bytes. The fields are mixed in one at a time rather
   than XORed together. SCTLR's WXN alone: xnu flips the PAC enables on every process switch, and a
   state word holding those would miss for every page each time. */
static uint64_t wc_state(const HvCpu *cpu) {
    uint64_t h = cpu->tcr_el1 * 0x9e3779b97f4a7c15ull;
    h ^= cpu->mair_el1 + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    h ^= ((cpu->sctlr_el1 >> 19) & 1) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

/* The address space a walk of va starts from: for a process's walk, the TTBR0 value the stash and
   the process switch are keyed on -- the table base with the ASID that names it -- so a base xnu
   hands to another ASID is another space to the cache, and a switch away from a space keeps its
   walks, as it keeps its TLB entries, until a TLBI by ASID drops them. The kernel's: one space
   under TTBR1, its table base alone (a kernel walk answers the same whoever holds which ASID). */
static uint64_t wc_space(const HvCpu *cpu, uint64_t va) {
    return (va >> 55) & 1 ? cpu->ttbr1_el1 & OA_MASK & ~1ull : cpu->ttbr0_el1 & ~1ull;
}

/* The slot an address space's generation lives in: hashed, so two spaces colliding there only
   cost each other's walks, and dropping one bumps one slot rather than a whole half. */
static uint32_t wc_bslot(uint64_t space) {
    return (uint32_t)((space * 0x9e3779b97f4a7c15ull) >> 54);
}

static uint32_t wc_bgen_of(const HvCpu *cpu, uint64_t va) {
    return __atomic_load_n(&cpu->wc_bgen[wc_bslot(wc_space(cpu, va))], __ATOMIC_RELAXED);
}

/* Drop every walk of one address space: a TLBI by ASID (hv_wc_drop_asid), a TTBR0 value rewritten
   with the same one (hv_tlb_switch_user), an ASID given to another base (hv_ijc_switch). Bump its
   slot, and find/insert compare against it, so that space's entries stop answering while every
   other space's survive. `space` is wc_space's: the TTBR0 value, or TTBR1's for the kernel. */
static void wc_drop_space(HvCpu *cpu, uint64_t space) {
    __atomic_add_fetch(&cpu->wc_bgen[wc_bslot(space & ~1ull)], 1, __ATOMIC_RELAXED);
}

/* The address a walk of va and acc actually translates: TBID turns TBI off for fetches, so a tagged
   VA that a data access walks (top byte ignored) faults as an address-size error when fetched.
   The walk cache is keyed on this address, not the raw one, or an entry cached by a read would be
   served to a fetch that must fault (and the other way round). Bits above 55 are the tag the walk
   ignores when TBI is on, so they are cleared here too: two taggings of one address are one walk. */
static uint64_t wc_va(const HvCpu *cpu, uint64_t va, HvAccess acc) {
    uint64_t tcr = cpu->tcr_el1;
    int hi = (int)((va >> 55) & 1);
    int tbi = hi ? (tcr >> 38) & 1 : (tcr >> 37) & 1;
    int tbid = hi ? (tcr >> 52) & 1 : (tcr >> 51) & 1;
    if (acc == HV_ACC_EXEC && tbid) tbi = 0;
    return tbi ? va & 0x00ffffffffffffffull : va;
}

/* ---- the device translation cache ---- */

static uint64_t dtlb_state(const HvCpu *cpu) {
    uint64_t h = wc_state(cpu);
    h ^= ((cpu->sctlr_el1 & 1) ? UINT64_C(0x243f6a8885a308d3) : 0) + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
    return h;
}

static void dtlb_drop_half(HvCpu *cpu, int half) {
    HvPerCpu *p = cpu ? cpu->pc_state : NULL;
    if (!p) return;
    for (int i = 0; i < HV_DEV_TLB_ENTRIES; i++)
        if (__atomic_load_n(&p->dev_tlb[i].valid, __ATOMIC_RELAXED) && p->dev_tlb[i].half == (uint8_t)(half & 1))
            __atomic_store_n(&p->dev_tlb[i].valid, 0, __ATOMIC_RELAXED);
}

static void dtlb_drop_va(HvCpu *cpu, uint64_t va) {
    HvPerCpu *p = cpu ? cpu->pc_state : NULL;
    if (!p) return;
    uint64_t raw = va, ev[2];
    ev[0] = wc_va(cpu, va, HV_ACC_READ);
    ev[1] = wc_va(cpu, va, HV_ACC_EXEC);
    for (int i = 0; i < HV_DEV_TLB_ENTRIES; i++) {
        HvDeviceTlbEntry *e = &p->dev_tlb[i];
        if (!__atomic_load_n(&e->valid, __ATOMIC_RELAXED)) continue;
        uint64_t size = 1ull << (12u + e->shift);
        uint64_t mask = ~(size - 1);
        if ((raw & mask) == e->va_base || (ev[0] & mask) == e->va_base || (ev[1] & mask) == e->va_base)
            __atomic_store_n(&e->valid, 0, __ATOMIC_RELAXED);
    }
}

static int dtlb_lookup(HvCpu *cpu, uint64_t va, HvAccess acc, int el, HvWalk *out) {
    HvPerCpu *p = cpu ? cpu->pc_state : NULL;
    if (!p || !cpu->m || !(cpu->sctlr_el1 & 1)) return 0;
    uint64_t eva = wc_va(cpu, va, acc);
    uint64_t space = wc_space(cpu, eva);
    uint64_t state = dtlb_state(cpu);
    uint32_t bgen = wc_bgen_of(cpu, eva);
    uint8_t half = (uint8_t)((eva >> 55) & 1);
    for (int i = 0; i < HV_DEV_TLB_ENTRIES; i++) {
        HvDeviceTlbEntry *e = &p->dev_tlb[i];
        if (!__atomic_load_n(&e->valid, __ATOMIC_ACQUIRE) || e->half != half || e->space != space ||
            e->state != state || e->bgen != bgen) continue;
        uint64_t size = 1ull << (12u + e->shift);
        if ((eva & ~(size - 1)) != e->va_base) continue;
        if (e->desc_pa) {
            uint64_t desc;
            if (read_desc(cpu->m, e->desc_pa, &desc) != 0 || desc != e->desc) {
                __atomic_store_n(&e->valid, 0, __ATOMIC_RELAXED);
                continue;
            }
        }
        *out = (HvWalk){0};
        out->block_size = size;
        out->pa = e->pa_base | (eva & (size - 1));
        out->attr = e->attr;
        out->desc_pa = e->desc_pa;
        out->desc = e->desc;
        out->ap = e->ap;
        out->ap_table = e->ap_table;
        out->uxn = e->uxn;
        out->pxn = e->pxn;
        out->level = e->level;
        walk_perms(cpu, out, el, acc);
        if (cpu->m->stats_interval) hv_cpu_stats(cpu)->dtlb_hits++;
        return 1;
    }
    return 0;
}

static void dtlb_insert(HvCpu *cpu, uint64_t va, HvAccess acc, const HvWalk *w) {
    HvPerCpu *p = cpu ? cpu->pc_state : NULL;
    if (!p || !cpu->m || w->fsc || !w->block_size) return;
    uint64_t size = w->block_size;
    if (size < 4096 || size > (1ull << 30) || (size & (size - 1))) return;
    uint64_t eva = wc_va(cpu, va, acc);
    uint64_t va_base = eva & ~(size - 1);
    uint64_t space = wc_space(cpu, eva);
    uint8_t half = (uint8_t)((eva >> 55) & 1);
    int slot = -1;
    for (int i = 0; i < HV_DEV_TLB_ENTRIES; i++) {
        HvDeviceTlbEntry *e = &p->dev_tlb[i];
        if (!__atomic_load_n(&e->valid, __ATOMIC_RELAXED)) {
            if (slot < 0) slot = i;
            continue;
        }
        if (e->half == half && e->space == space && e->va_base == va_base) {
            slot = i;
            break;
        }
    }
    if (slot < 0) slot = (int)(p->dev_tlb_clock++ & (HV_DEV_TLB_ENTRIES - 1));
    HvDeviceTlbEntry *e = &p->dev_tlb[slot];
    __atomic_store_n(&e->valid, 0, __ATOMIC_RELAXED);
    e->va_base = va_base;
    e->space = space;
    e->pa_base = w->pa & ~(size - 1);
    e->desc_pa = w->desc_pa;
    e->desc = w->desc;
    e->state = dtlb_state(cpu);
    e->bgen = wc_bgen_of(cpu, eva);
    e->half = half;
    e->shift = (uint8_t)(__builtin_ctzll(size) - 12);
    e->attr = w->attr;
    e->ap = w->ap;
    e->ap_table = w->ap_table;
    e->uxn = w->uxn;
    e->pxn = w->pxn;
    e->level = w->level;
    __atomic_store_n(&e->valid, 1, __ATOMIC_RELAXED);
    if (cpu->m->stats_interval) hv_cpu_stats(cpu)->dtlb_fills++;
}

static uint32_t wc_set_index(HvCpu *cpu, uint64_t va, HvAccess acc) {
    return (uint32_t)((wc_va(cpu, va, acc) >> wc_granule(cpu, va)) & (HV_WC_SETS - 1));
}

static HvWalkCacheEntry *wc_set(HvCpu *cpu, uint64_t va, HvAccess acc) {
    return cpu->wc[wc_set_index(cpu, va, acc)];
}

/* Tree pseudo-LRU for four ways. Bit 0 picks the half a victim comes from (0: ways 0-1,
   1: ways 2-3); bit 1 picks within ways 0-1 and bit 2 within ways 2-3 (0: the first way of
   the pair, 1: the second). A hit or an insert points every bit on its path away from the
   way it used, so the next replacement takes the least recently used way; an empty or spent
   way is still taken first (the tree only decides between live ones). */
static inline void wc_lru_touch(HvCpu *cpu, uint32_t set, int way) {
    uint8_t *b = &cpu->wc_lru[set];
    uint8_t v = *b;
    if (way < 2) {
        v |= 1u;
        if (way == 0) v |= 2u;
        else v &= (uint8_t)~2u;
    } else {
        v &= (uint8_t)~1u;
        if (way == 2) v |= 4u;
        else v &= (uint8_t)~4u;
    }
    *b = v;
}

static inline int wc_lru_victim(const HvCpu *cpu, uint32_t set) {
    uint8_t v = cpu->wc_lru[set];
    if (!(v & 1u)) return (v & 2u) ? 1 : 0;
    return (v & 4u) ? 3 : 2;
}

/* A page and the space it was walked in, in one word: the set says which page, and two address
   spaces' pages can collide there, so the space is in the tag. Never 0 (the prime is odd), which
   is what leaves a way empty. `va` is the effective address (wc_va), so a fetch and a data access
   to the same page under TBID tag differently, as they translate differently. The granule is in
   the tag too, not only in the set index: a TCR change moves a page to another set, but two
   granules' sets overlap, and an entry made at one granule must not answer a walk at another,
   whose `shift` would reconstruct the wrong block size. */
static uint64_t wc_tag(const HvCpu *cpu, uint64_t va) {
    int g = wc_granule(cpu, va);
    uint64_t page = va & ~((1ull << g) - 1);
    return (page ^ wc_space(cpu, va) * 0x9e3779b97f4a7c15ull ^ (uint64_t)(g - 12) * 0x2545f4914f6cdd1dull) | 1;
}

/* Everything a walk-cache lookup needs from the registers and the address, computed once:
   wc_va's tag handling, the half's generation, the space's hashed generation, the register
   state hash, the tag and the set. The old lookup recomputed these in wc_find, wc_set,
   wc_lru_touch and wc_hit on every TLB miss, several times over the same words. */
typedef struct WcKey {
    uint64_t eva, want, state;
    uint32_t gen, bgen, set;
} WcKey;

static int wc_key(const HvCpu *cpu, uint64_t va, HvAccess acc, WcKey *k) {
    if (!hv_wc_on || !(hv_wc_gate || cpu->wc_armed) || !cpu->m || !(cpu->sctlr_el1 & 1)) return 0;
    int g = wc_granule(cpu, va);
    uint64_t space = wc_space(cpu, va);
    k->eva = wc_va(cpu, va, acc);
    k->gen = __atomic_load_n(&cpu->wc_gen[(va >> 55) & 1], __ATOMIC_RELAXED);
    k->bgen = __atomic_load_n(&cpu->wc_bgen[wc_bslot(space)], __ATOMIC_RELAXED);
    k->state = wc_state(cpu);
    uint64_t page = k->eva & ~((1ull << g) - 1);
    k->want = (page ^ space * 0x9e3779b97f4a7c15ull ^ (uint64_t)(g - 12) * 0x2545f4914f6cdd1dull) | 1;
    k->set = (uint32_t)((k->eva >> g) & (HV_WC_SETS - 1));
    return 1;
}

static const HvWalkCacheEntry *wc_find_key(HvCpu *cpu, const WcKey *k) {
    const HvWalkCacheEntry *s = cpu->wc[k->set];
    for (int w = 0; w < HV_WC_WAYS; w++) {
        /* The tag first: wc_insert writes it last, so the fields beside it are the ones that tag
           was made with (another CPU inserts into the same sets, though it only ever drops here). */
        uint64_t tag = __atomic_load_n(&s[w].tag, __ATOMIC_ACQUIRE);
        if (tag == k->want && s[w].gen == k->gen && s[w].bgen == k->bgen && s[w].state == k->state) {
            /* The leaf descriptor again: the cache answers only if it still says what the walk read.
               xnu changes descriptors in place without a TLBI the cache saw (an access flag cleared,
               a PTE invalidated), and the cache would answer them valid; one descriptor read is
               still less than the walk's four. A table above the leaf changed is not seen here and
               is HV_WC_CHECK's to find. */
            uint64_t desc;
            if (cpu->m && read_desc(cpu->m, s[w].desc_pa, &desc) == 0 && desc == s[w].desc) {
                wc_lru_touch(cpu, k->set, w);
                return &s[w];
            }
        }
    }
    return NULL;
}

/* What the walk found, answered again: the mapping's physical base and the address's bits below
   its size give the physical address, and walk_perms the permissions. `eva` is the effective
   address the lookup was keyed on. */
static void wc_hit(HvCpu *cpu, const HvWalkCacheEntry *e, uint64_t eva, HvAccess acc, int el, HvWalk *out) {
    uint64_t size = 1ull << (12 + e->shift);
    *out = (HvWalk){0};
    out->block_size = size;
    out->pa = e->pa | (eva & (size - 1));
    out->attr = e->attr;
    out->desc_pa = e->desc_pa;
    out->desc = e->desc;
    out->ap = (uint8_t)(e->perms & 3);
    out->ap_table = (uint8_t)((e->perms >> 2) & 3);
    out->uxn = (uint8_t)((e->perms >> 4) & 1);
    out->pxn = (uint8_t)((e->perms >> 5) & 1);
    out->level = e->level;
    walk_perms(cpu, out, el, acc);
    /* The panic dump's ring: what the cache last *answered*, newest at
       wc_log_at -- a stale hit is what a walk-cache bug shows as. */
    uint32_t at = (cpu->wc_log_at + 1) & 7;
    cpu->wc_log_at = at;
    cpu->wc_log[at] = eva;
    cpu->wc_log_pa[at] = out->pa & ~(size - 1);
}

static void wc_insert(HvCpu *cpu, uint64_t va, HvAccess acc, const HvWalk *w) {
    HvWalkCacheEntry *s = wc_set(cpu, va, acc);
    uint32_t set = wc_set_index(cpu, va, acc);
    uint32_t gen = __atomic_load_n(&cpu->wc_gen[(va >> 55) & 1], __ATOMIC_RELAXED);
    uint32_t bgen = wc_bgen_of(cpu, va);
    int way = -1, dead = -1;
    for (int i = 0; i < HV_WC_WAYS; i++) {
        if (!s[i].tag) { way = i; break; } /* empty: nothing to lose */
        /* Made before the half was dropped: spent, whatever it says. A walk of a space dropped by
           ASID or by a switch away (its slot bumped) cannot be told from another space's in this
           set -- its bgen is that space's slot, not this one's -- and taking it for spent would
           evict a live walk of another space: the tree takes it within a few inserts of the set. */
        if (s[i].gen != gen) dead = i;
    }
    if (way < 0) {
        way = dead >= 0 ? dead : wc_lru_victim(cpu, set);
        /* No empty way and no spent half: this set was full, so the miss cost capacity (or the
           other spaces sharing the set), not a drop. HV_STATS counts them, so a run says which. */
        if (dead < 0 && cpu->m && cpu->m->stats_interval) hv_cpu_stats(cpu)->wc_replaced++;
    }
    wc_lru_touch(cpu, set, way);
    HvWalkCacheEntry *e = &s[way];
    /* The tag goes first and comes back last: the page may be here already, and a reader that
       took its old tag for its new fields would read the mapping it just replaced. */
    __atomic_store_n(&e->tag, 0, __ATOMIC_RELAXED);
    e->pa = w->pa & ~(w->block_size - 1);
    e->state = wc_state(cpu);
    e->gen = gen;
    e->bgen = bgen;
    e->desc_pa = w->desc_pa;
    e->desc = w->desc;
    e->attr = w->attr;
    e->perms = (uint8_t)((w->ap & 3) | (w->ap_table & 3) << 2 | (w->uxn & 1) << 4 | (w->pxn & 1) << 5);
    e->level = w->level;
    e->shift = (uint8_t)(__builtin_ctzll(w->block_size) - 12);
    __atomic_store_n(&e->tag, wc_tag(cpu, wc_va(cpu, va, acc)), __ATOMIC_RELEASE);
}

/* A TLBI of one page: its walk goes with its TLB entry. The set goes, which is at most four
   entries, for the same page in other address spaces: a collision costs a walk, nothing else.
   Which set a page's entries are in is fixed while TCR is, and a change to TCR goes through
   hv_tlb_flush, which drops the half outright. Under TBID a fetch and a data access tag the page
   differently (wc_va), so both sets go: a TLBI names a VA, not an access type. */
static void wc_drop_page(HvCpu *cpu, uint64_t va) {
    dtlb_drop_va(cpu, va);
    for (int a = 0; a < 2; a++) {
        HvWalkCacheEntry *s = wc_set(cpu, va, a ? HV_ACC_EXEC : HV_ACC_READ);
        for (int w = 0; w < HV_WC_WAYS; w++)
            if (__atomic_load_n(&s[w].tag, __ATOMIC_RELAXED)) __atomic_store_n(&s[w].tag, 0, __ATOMIC_RELAXED);
        if (wc_va(cpu, va, HV_ACC_EXEC) == wc_va(cpu, va, HV_ACC_READ)) break; /* one tagging: one set */
    }
}

/* A TLBI of everything in one half. The bump is the drop: no entry of that half matches any
   more, and one made before it leaves like any other. */
static void wc_drop_all(HvCpu *cpu, int half) {
    dtlb_drop_half(cpu, half);
    __atomic_add_fetch(&cpu->wc_gen[half & 1], 1, __ATOMIC_RELAXED);
}

/* A TLBI of a range: page by page while that is cheaper than the half (a set is one 128-byte
   line, so a few hundred of them is what the flush itself costs; more than the cache holds and
   the bump wins). */
static void wc_drop_range(HvCpu *cpu, uint64_t va, uint64_t len, int half) {
    if (!len) return;
    int g = wc_granule(cpu, va);
    uint64_t first = va & ~((1ull << g) - 1);
    uint64_t pages = (len + (va - first) + (1ull << g) - 1) >> g;
    if (pages > HV_WC_SETS) {
        wc_drop_all(cpu, half);
        return;
    }
    for (uint64_t i = 0; i < pages; i++) wc_drop_page(cpu, first + (i << g));
}

/* Bracketing a walk (defined with the remote-drop machinery below): a walk's window is the CPU's
   walk_seq (odd while it runs), which a remote TLBI checks to know no fill from the old tables
   raced its drop. hv_mmu_walk brackets the lookups of callers that only ask for the answer (an
   insert from the translator's cross-page lookup, a stats walk, an AT or IC IVAU used to land
   outside the window, where a drop racing it could be overwritten by a fill from the old tables);
   walk_fill brackets the TLB-miss paths, whose one window spans the fill it ends in. */
static void walk_begin(HvCpu *cpu, uint64_t va);
static void walk_end(HvCpu *cpu);

int hv_wc_on;
/* The walk cache answers only once hv_wc_gate is set -- the guest's first frame
   is drawn (host/vm.c), iBoot is over -- or wc_armed is, which only the tests
   set. Everything earlier was tried and was too early: a full flush never meant
   the tables were done (hv_cpu_reset flushes at machine creation), and
   iBootStage1 switches TTBR0 to a new value long before its tables are, so even
   a changed-value process switch had the cache answering mid-build, where its
   unbounded memory served stage 1 a stale walk for a page it had remapped: the
   macOS 27 `1e87eca99c7dc29:8117` panic (the panic dump showed the cache full,
   4096 live and 3846 replacements, before the stage's banner had printed).
   Every miss walks until the guest is drawing. */
int hv_wc_gate;
void hv_wc_gate_set(int on) { hv_wc_gate = on != 0; }

/* HV_WC_CHECK: every walk the cache answers is also walked for real, and the two answers compared:
   a hit whose answer the tables no longer give is a stale walk the drops missed. A leaf changed
   behind the cache is caught by wc_find's descriptor read; this catches what that cannot see, a
   table above the leaf changed without a TLBI. Logged (the first 16, then every 4096th) with the
   CPU, the guest's pc and va, the pa, size, rwx and attribute the cache answered, the fsc, pa,
   size, rwx and attribute the walk finds now, and TTBR0 and TTBR1; wc_check_bad counts them in
   the stats and the panic dump. The walk is bracketed like a miss's, so a remote TLBI that meets
   it leaves the page's drop to this CPU rather than racing it. Off unless asked: every hit walks
   the tables again, so the cache is as slow as it is without it. */
static int wc_check = -1;
static int wc_check_on(void) {
    if (wc_check < 0) wc_check = getenv("HV_WC_CHECK") ? atoi(getenv("HV_WC_CHECK")) != 0 : 0;
    return wc_check;
}
void hv_wc_check_set(int on) { wc_check = on != 0; }

static void wc_check_hit(HvCpu *cpu, uint64_t va, HvAccess acc, int el, const HvWalk *cached) {
    HvWalk real;
    walk_begin(cpu, va);
    walk_page_tables(cpu, va, acc, el, &real);
    walk_end(cpu);
    if (real.fsc == cached->fsc && real.pa == cached->pa && real.block_size == cached->block_size &&
        real.attr == cached->attr && real.r == cached->r && real.w == cached->w && real.x == cached->x &&
        real.level == cached->level)
        return;
    uint64_t n = __atomic_add_fetch(&hv_cpu_stats(cpu)->wc_check_bad, 1, __ATOMIC_RELAXED);
    if (n > 16 && (n & 4095) != 0) return;
    fprintf(stderr, "hengevm: walk cache check: cpu %u pc %llx %s va %llx: cache pa %llx size %llu rwx %u%u%u attr %02x; "
                    "walk fsc %x pa %llx size %llu rwx %u%u%u attr %02x; ttbr0 %llx ttbr1 %llx (%llu bad)\n",
            cpu->index, (unsigned long long)cpu->pc, acc == HV_ACC_EXEC ? "exec" : acc == HV_ACC_WRITE ? "write" : "read",
            (unsigned long long)va, (unsigned long long)cached->pa, (unsigned long long)cached->block_size,
            cached->r, cached->w, cached->x, cached->attr, real.fsc, (unsigned long long)real.pa,
            (unsigned long long)real.block_size, real.r, real.w, real.x, real.attr,
            (unsigned long long)cpu->ttbr0_el1, (unsigned long long)cpu->ttbr1_el1, (unsigned long long)n);
}

/* One lookup: the walk cache, else the tables (and an insert into the cache when the walk
   succeeded). Only a walk that reads the tables and inserts opens the window; a walk the cache
   answers inserts nothing and fills nothing, so it has no window to open (and no atomics on its
   path). walk_fill brackets the lookup and the TLB fill in its own; windows nest (walk_depth). */
static void walk_lookup(HvCpu *cpu, uint64_t va, HvAccess acc, int el, HvWalk *out) {
    WcKey k;
    if (wc_key(cpu, va, acc, &k)) {
        const HvWalkCacheEntry *e = wc_find_key(cpu, &k);
        if (cpu->m->stats_interval) hv_cpu_stats(cpu)->wc_hits += e != NULL, hv_cpu_stats(cpu)->wc_misses += e == NULL; /* hv_tlb_check_all calls walk_page_tables itself, so it never reaches here */
        if (e) {
            wc_hit(cpu, e, k.eva, acc, el, out);
            if (wc_check_on()) wc_check_hit(cpu, va, acc, el, out);
            return;
        }
        walk_begin(cpu, va);
        walk_page_tables(cpu, va, acc, el, out);
        if (!out->fsc) wc_insert(cpu, va, acc, out);
        walk_end(cpu);
        return;
    }
    walk_page_tables(cpu, va, acc, el, out);
}

void hv_mmu_walk(HvCpu *cpu, uint64_t va, HvAccess acc, int el, HvWalk *out) {
    /* A walk the cache holds is the walk this would do: the cached answer and one read of the
       leaf descriptor instead of four dependent descriptor reads (each one looking its address up
       in m->ram), and the hit answers only if that leaf is still the one the walk read. What the
       walk reads of the registers is in the key, so a change to them misses by itself; only the
       page tables need the drops above. */
    walk_lookup(cpu, va, acc, el, out);
}

int hv_tlb_tmajor;

void hv_tlb_flush(HvCpu *cpu) {
    if (cpu->m) hv_cpu_stats(cpu)->tlb_flushes++;
    if (cpu->m) hv_cpu_stats(cpu)->reset_why[0]++;
    hv_ijc_reset(cpu, 0); /* mappings changed: branch targets cached by VA are no longer trusted */
    hv_ijc_reset(cpu, 1);
    wc_drop_all(cpu, 0); /* and so are the walks of either half: what they answered is about to be old */
    wc_drop_all(cpu, 1);
    /* Only the entries filled since the last flush can be valid (both logs, unless one ran over). The logs are
       written by the fill and by a process switch's restore; a count past its cap means "clear everything", and so
       does a code that is not a slot of the TLB (a log written wrongly would otherwise clear the wrong entry and
       leave a live one behind -- a whole-TLB flush that does not flush, which at the ~800 a second a macOS 27 boot
       sends would leave stale translations in use). */
    uint32_t nu = cpu->nuser_fills, nk = cpu->nkernel_fills;
    int all = hv_knob[HV_K_FLUSHALL] || nu > (uint32_t)HV_USER_FILLS || nk > (uint32_t)HV_KERNEL_FILLS;
    for (uint32_t k = 0; k < nu && !all; k++)
        if (cpu->user_fills[k] >= HV_TLB_SIZE * 4u) all = 1;
    for (uint32_t k = 0; k < nk && !all; k++)
        if (cpu->kernel_fills[k] >= HV_TLB_SIZE * 4u) all = 1;
    if (!all) {
        for (uint32_t k = 0; k < nu; k++) memset(&cpu->tlb[cpu->user_fills[k]], 0x80, sizeof cpu->tlb[0]);
        for (uint32_t k = 0; k < nk; k++) memset(&cpu->tlb[cpu->kernel_fills[k]], 0x80, sizeof cpu->tlb[0]);
    } else {
        memset(cpu->tlb, 0x80, sizeof cpu->tlb);
    }
    cpu->nuser_fills = 0;
    cpu->nkernel_fills = 0;
    hv_tlb_stash_drop(cpu, -1);
}

/* Clear the tables of one half (user tables are the even flags values, kernel ones odd). */
static uint32_t hint_slot(uint64_t key) {
    return (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> 52);
}

static void ijc_clear(HvCpu *cpu, int kernel) {
    if (!cpu->pc_state) return;
    memset(cpu->pc_state->ijc_hint[kernel], 0, sizeof cpu->pc_state->ijc_hint[kernel]);
    for (int t = kernel; t < HV_IJC_TABLES; t += 2)
        memset(cpu->pc_state->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8), 0, HV_IJC_TABLE_BYTES);
}

/* ASIDs live in TTBR0 unless TCR.A1 puts them in TTBR1; then every process looks alike to us. */
static int current_asid(HvCpu *cpu) {
    return (cpu->tcr_el1 >> 22) & 1 ? -1 : (int)(cpu->ttbr0_el1 >> 48);
}

int hv_tlb_current_asid(HvCpu *cpu) { return current_asid(cpu); }

uint64_t hv_space_key(HvCpu *cpu) {
    return current_asid(cpu) >= 0 ? (cpu->ttbr0_el1 & ~1ull) : ~0ull;
}

/* ---- the (user id, page) set ---- */

static uint64_t ucode_key(uint32_t cid, uint64_t va) {
    return ((uint64_t)cid << 40 | ((va >> HV_TLB_PAGE_BITS) & 0xffffffffffull)) + 1; /* never 0, the empty slot */
}

static uint32_t ucode_slot(uint64_t key) {
    return (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> (64 - HV_UCODE_BITS));
}

static void ucode_clear(HvPerCpu *m) {
    if (m) m->last_fill[0] = 0;
    if (m && m->ucode) memset(m->ucode, 0, (sizeof *m->ucode) << HV_UCODE_BITS);
    if (m) m->ucode_count = 0;
}

static int ucode_has(HvPerCpu *m, uint32_t cid, uint64_t va) {
    uint64_t key = ucode_key(cid, va);
    for (uint32_t i = ucode_slot(key);; i = (i + 1) & ((1u << HV_UCODE_BITS) - 1)) {
        if (m->ucode[i] == key) return 1;
        if (!m->ucode[i]) return 0;
    }
}

void hv_ucode_add(HvCpu *cpu, uint64_t va) {
    HvPerCpu *m = cpu->pc_state;
    uint32_t cid = (uint32_t)(cpu->ijc_salt[0] >> 48);
    if (!m || !cid) return;
    uint64_t key = ucode_key(cid, va);
    uint32_t i = ucode_slot(key);
    for (; m->ucode[i]; i = (i + 1) & ((1u << HV_UCODE_BITS) - 1))
        if (m->ucode[i] == key) return;
    if (m->ucode_count >= (1u << HV_UCODE_BITS) / 2) { /* half full: start the user half over */
        ucode_clear(m);
        hv_ijc_reset(cpu, 0);
        hv_ijc_switch(cpu);
        cid = (uint32_t)(cpu->ijc_salt[0] >> 48);
        key = ucode_key(cid, va);
        i = ucode_slot(key);
    }
    m->ucode[i] = key;
    m->ucode_count++;
}

/* Empty the user half of the return tables. From the CPU's own thread. */
static void ret_user_clear(HvCpu *cpu) {
    for (int t = 0; t < HV_IJC_TABLES; t += 2) memset(cpu->ret_tab[t], 0, HV_RET_TAB_BYTES);
    memset(cpu->ret_gen, 0, sizeof cpu->ret_gen);
    cpu->ret_gen_all = 0;
    uint64_t pid = cpu->ijc_salt[0] & 0xffff000000000000ull;
    cpu->ret_salt[0] = pid ? pid : 1ull << 48;
}

/* A user id no tag in the tables uses yet; when they run out, empty the user tables and start over. */
static uint16_t fresh_cid(HvCpu *cpu) {
    if (cpu->next_cid == 0 || cpu->next_cid > 0xffff) {
        if (cpu->pc_state && cpu->pc_state->cid_chunks) memset(cpu->pc_state->cid_chunks, 0, 65536 * sizeof *cpu->pc_state->cid_chunks);
        if (cpu->pc_state) cpu->pc_state->last_fill[0] = cpu->pc_state->last_fill[1] = 0;
        ijc_clear(cpu, 0);
        ucode_clear(cpu->pc_state);
        memset(cpu->asid_cid, 0, sizeof cpu->asid_cid);
        cpu->nasid_log = 0;
        cpu->next_cid = 1;
        ret_user_clear(cpu); /* old ids repeat: no user return entry may answer under one */
    }
    if (cpu->pc_state && cpu->pc_state->cid_chunks) memset(cpu->pc_state->cid_chunks[cpu->next_cid], 0, sizeof cpu->pc_state->cid_chunks[0]);
    return (uint16_t)cpu->next_cid++;
}

/* Empty the kernel half of the return tables by giving it a new salt. From the CPU's own thread;
   the salts run out here, and it is the only one that may clear the tables. The kernel half keeps
   its bits 63..48 counter. A tag is VA ^ salt, so any change of it empties that half. User returns
   are per process (ret_gen[cid], below) plus a global generation (ret_gen_all) for a flush of every
   address space: a page or range flush bumps only the address space it names. */
static void ret_new(HvCpu *cpu, int kernel) {
    (void)kernel;
    if (cpu->ret_salt[1] >> 48 >= 0xf000) {
        hv_ret_clear(cpu); /* both halves: nothing is left under any salt */
        return;
    }
    __atomic_add_fetch(&cpu->ret_salt[1], 1ull << 48, __ATOMIC_RELAXED);
}

/* The same from another CPU's thread. 0 if it is too near running out to do it here. */
static int ret_new_remote(HvCpu *cpu, int kernel) {
    (void)kernel;
    if (__atomic_load_n(&cpu->ret_salt[1], __ATOMIC_RELAXED) >> 48 >= 0xff00) return 0;
    __atomic_add_fetch(&cpu->ret_salt[1], 1ull << 48, __ATOMIC_RELAXED);
    return 1;
}

/* The salt of user process id cid under the generations in force now: the id in bits 63..48, the
   space's own generation in bits 47..32, and the global generation in bits 31..0. */
static uint64_t ret_salt_for(HvCpu *cpu, uint32_t cid) {
    uint64_t g = __atomic_load_n(&cpu->ret_gen[cid], __ATOMIC_RELAXED);
    uint64_t ga = __atomic_load_n(&cpu->ret_gen_all, __ATOMIC_RELAXED);
    return ((uint64_t)cid << 48) | (g << 32) | ga;
}

/* Bring ret_salt[0] in line with ret_gen[cid] and ret_gen_all if cid is the process now current;
   a remote TLBI may have bumped either generation while the process runs. */
static void ret_user_sync(HvCpu *cpu, uint32_t cid) {
    uint64_t s = __atomic_load_n(&cpu->ret_salt[0], __ATOMIC_RELAXED);
    while ((uint32_t)(s >> 48) == cid) {
        uint64_t nv = ret_salt_for(cpu, cid);
        if (nv == s) break;
        if (__atomic_compare_exchange_n(&cpu->ret_salt[0], &s, nv, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
}

/* Drop a user address space's return predictions (asid -1: every space, which bumps the global
   generation). The entries of other processes stay valid, and the space's new generation is used
   the next time it is current. */
static void ret_user_drop_cid_local(HvCpu *cpu, uint32_t cid) {
    if (!cid) return;
    uint16_t g = cpu->ret_gen[cid];
    if (g >= 0xf000) {
        ret_user_clear(cpu);
        return;
    }
    cpu->ret_gen[cid] = (uint16_t)(g + 1);
    ret_user_sync(cpu, cid);
}

static void ret_user_drop_all_local(HvCpu *cpu) {
    if (__atomic_load_n(&cpu->ret_gen_all, __ATOMIC_RELAXED) >= 0xfffffff0) {
        ret_user_clear(cpu);
        return;
    }
    __atomic_add_fetch(&cpu->ret_gen_all, 1, __ATOMIC_RELAXED);
    uint32_t cur = (uint32_t)(cpu->ijc_salt[0] >> 48);
    if (cur) ret_user_sync(cpu, cur);
}

static void ret_user_drop_local(HvCpu *cpu, int asid) {
    if (asid < 0) ret_user_drop_all_local(cpu);
    else if (asid < 65536) {
        /* Without ASIDs (TCR.A1) every switch has a fresh id, so only the current one is live. */
        uint32_t cid = current_asid(cpu) < 0 ? (uint32_t)(cpu->ijc_salt[0] >> 48) : cpu->asid_cid[asid];
        ret_user_drop_cid_local(cpu, cid);
    }
}

/* The same from another CPU's thread; 0 if the target must do it (too near a generation limit). */
static int ret_user_drop_cid_remote(HvCpu *cpu, uint32_t cid) {
    if (!cid) return 1;
    uint16_t g = __atomic_load_n(&cpu->ret_gen[cid], __ATOMIC_RELAXED);
    if (g >= 0xff00) return 0;
    __atomic_add_fetch(&cpu->ret_gen[cid], 1, __ATOMIC_RELAXED);
    ret_user_sync(cpu, cid);
    return 1;
}

static int ret_user_drop_remote(HvCpu *cpu, int asid) {
    if (asid < 0) {
        /* Every address space: one global generation, which no user salt carries past, however
           many process ids the CPU has given out. */
        if (__atomic_load_n(&cpu->ret_gen_all, __ATOMIC_RELAXED) >= 0xfffffff0) return 0;
        __atomic_add_fetch(&cpu->ret_gen_all, 1, __ATOMIC_RELAXED);
        uint32_t cur = (uint32_t)(__atomic_load_n(&cpu->ijc_salt[0], __ATOMIC_RELAXED) >> 48);
        if (cur) ret_user_sync(cpu, cur);
        return 1;
    }
    if (asid >= 65536) return 1;
    if (current_asid(cpu) < 0) { /* no ASIDs: only the current id is live */
        uint32_t cid = (uint32_t)(__atomic_load_n(&cpu->ijc_salt[0], __ATOMIC_RELAXED) >> 48);
        return ret_user_drop_cid_remote(cpu, cid);
    }
    uint32_t cid = __atomic_load_n(&cpu->asid_cid[asid], __ATOMIC_RELAXED);
    if (!cid) return 1;
    return ret_user_drop_cid_remote(cpu, cid);
}

/* Empty both halves of the return tables the cheap way: the kernel half gets a new salt and the
   user half a new global generation, which re-keys every tag (a tag is VA ^ ret_salt) without
   touching the 8 MB of tables. A lookup under the new salt misses every entry of the old one --
   the same lazy clear a whole-regime TLBI already does -- and the tables refill as returns
   happen, so an eviction's begin and its last visit stop for microseconds instead of memsetting
   32 MB. Where a generation is near running out, or no process is current (the user salt then
   names no generation a bump would re-key), the ordinary clear runs instead. */
void hv_ret_evict_clear(HvCpu *cpu) {
    ret_new(cpu, 1);              /* kernel half: new salt (a full clear when the salts run out) */
    if (cpu->ijc_salt[0] >> 48) ret_user_drop_all_local(cpu);
    else ret_user_clear(cpu);     /* no process is current: the user half's salt names nothing to re-key */
}

/* Point the user return tables at the process now current: its id is the top 16 bits of
   ijc_salt[0], its generation is ret_gen[cid] and the global generation is ret_gen_all. Switching
   away and back restores the same salt, so its return entries answer again; a different process's
   id never matches. */
static void ret_user_switch(HvCpu *cpu) {
    uint64_t pid = cpu->ijc_salt[0] & 0xffff000000000000ull;
    if (!pid) pid = 1ull << 48;
    uint32_t cid = (uint32_t)(pid >> 48);
    for (;;) {
        uint64_t old = __atomic_load_n(&cpu->ret_salt[0], __ATOMIC_RELAXED);
        uint64_t nv = ret_salt_for(cpu, cid);
        if (__atomic_compare_exchange_n(&cpu->ret_salt[0], &old, nv, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) break;
    }
    /* A remote flush may have bumped a generation between the load above and the store. */
    ret_user_sync(cpu, cid);
}

void hv_ijc_switch(HvCpu *cpu) {
    int asid = current_asid(cpu);
    /* A low-VA EL1 block (iBootStage1/2) is cached under the TTBR0 mapping it ran with, as a user block is: a switch
       gives the EL1 half a new salt too, once, and the next low-VA EL1 block fill arms it again. */
    if (cpu->pc_state && cpu->pc_state->low_el1) {
        cpu->pc_state->low_el1 = 0;
        cpu->pc_state->last_fill[1] = 0;
        if (++cpu->kernel_gen >= 0xffff) {
            ijc_clear(cpu, 1);
            memset(cpu->pc_state->ijc_pages[1], 0, sizeof cpu->pc_state->ijc_pages[1]);
            cpu->kernel_gen = 1;
        }
        cpu->ijc_salt[1] = (uint64_t)cpu->kernel_gen << 48;
        ret_new(cpu, 1);
    }
    if (asid < 0) { /* no ASIDs to tell processes apart: a switch forgets the old one */
        cpu->ijc_salt[0] = (uint64_t)fresh_cid(cpu) << 48;
        ret_user_switch(cpu);
        return;
    }
    uint64_t base = cpu->ttbr0_el1 & OA_MASK & ~1ull;
    if (!cpu->asid_cid[asid] || cpu->asid_base[asid] != base) {
        /* The ASID is given to another table: what the old base's walks answered is another space's
           now, and asid_base no longer names it (hv_wc_drop_asid would not find it). The old space
           is gone: its ring segments go to the front of the eviction order. */
        if (cpu->asid_base[asid]) {
            /* A different base: the old space is gone, and its ring segments go to the front of the
               eviction order. The same base (an ASIDE1 flush dropped the id): the space may still run. */
            if (cpu->asid_base[asid] != base)
                hv_space_retire(cpu->m, cpu->asid_base[asid] | (uint64_t)(unsigned)asid << 48);
            wc_drop_space(cpu, cpu->asid_base[asid] | (uint64_t)(unsigned)asid << 48);
        }
        cpu->asid_cid[asid] = fresh_cid(cpu);
        cpu->asid_base[asid] = base;
        cpu->cid_asid[cpu->asid_cid[asid]] = (uint16_t)asid;
        if (cpu->nasid_log < HV_ASID_LOG) cpu->asid_log[cpu->nasid_log] = (uint16_t)asid;
        if (cpu->nasid_log <= HV_ASID_LOG) cpu->nasid_log++;
    }
    cpu->ijc_salt[0] = (uint64_t)cpu->asid_cid[asid] << 48;
    ret_user_switch(cpu);
}

void hv_ijc_drop_asid(HvCpu *cpu, uint16_t asid) {
    if (cpu->m) cpu->m->stats.ijc_resets++;
    cpu->asid_cid[asid] = 0;
    int cur = current_asid(cpu);
    if (cur == asid || cur < 0) hv_ijc_switch(cpu); /* without ASIDs, any drop may be about the current process */
}

void hv_ijc_reset(HvCpu *cpu, int kernel) {
    if (cpu->m && cpu->m->stats_interval) cpu->m->stats.ijc_reset_kind[kernel ? 1 : 0]++;
    if (kernel) ret_new(cpu, 1);
    if (cpu->pc_state) cpu->pc_state->last_fill[0] = cpu->pc_state->last_fill[1] = 0;
    /* Every entry of the half is dead now (new ids or kernel generation): so are their hints. */
    if (cpu->pc_state) memset(cpu->pc_state->ijc_hint[kernel], 0, sizeof cpu->pc_state->ijc_hint[kernel]);
    if (cpu->m) {
        cpu->m->stats.ijc_resets++;
        memset(cpu->pc_state->ijc_pages[kernel], 0, sizeof cpu->pc_state->ijc_pages[kernel]);
        if (kernel) cpu->pc_state->low_el1 = 0;
    }
    if (kernel) {
        /* Kernel VAs have 0xffff in bits 63..48, so the salt must not make that 0 (the empty tag). */
        if (++cpu->kernel_gen >= 0xffff) {
            ijc_clear(cpu, 1);
            cpu->kernel_gen = 1;
        }
        cpu->ijc_salt[1] = (uint64_t)cpu->kernel_gen << 48;
        return;
    }
    /* Every process gets a new user id: clear the ids given since the last time (all, if the log ran over).
       The (id, page) set keeps the dead ids' pages (no live id matches them) until it is half full. */
    if (cpu->nasid_log <= HV_ASID_LOG)
        for (uint32_t k = 0; k < cpu->nasid_log; k++) cpu->asid_cid[cpu->asid_log[k]] = 0;
    else
        memset(cpu->asid_cid, 0, sizeof cpu->asid_cid);
    cpu->nasid_log = 0;
    if (cpu->pc_state) cpu->pc_state->last_fill[0] = 0;
    hv_ijc_switch(cpu);
}

/* TTBR0 changed or an ASID was dropped: only user-half (TTBR0) TLB entries go; the kernel's TTBR1
   entries stay. The user-half walks are the caller's to drop, by the space it names: a TLBI by ASID
   (hv_wc_drop_asid), a switch away with nothing to keep them (hv_tlb_switch_user). A cache keyed
   on the TTBR0 value cannot name a space from a base alone. */
void hv_tlb_flush_user(HvCpu *cpu) {
    if (cpu->m) hv_cpu_stats(cpu)->tlb_flushes++;
    uint32_t n = cpu->nuser_fills;
    cpu->nuser_fills = 0;
    if (n <= HV_USER_FILLS) {
        for (uint32_t k = 0; k < n; k++) {
            HvTlbEntry *e = &cpu->tlb[0] + cpu->user_fills[k];
            uint64_t tag = e->read_tag != HV_TLB_INVALID ? e->read_tag + HV_TLB_ADJ : e->exec_tag != HV_TLB_INVALID ? hv_exec_key(e->exec_tag, e->addend) : e->write_tag + HV_TLB_ADJ;
            if (e->read_tag != HV_TLB_INVALID || e->exec_tag != HV_TLB_INVALID || e->write_tag != HV_TLB_INVALID) if (!((tag >> 55) & 1)) memset(e, 0x80, sizeof *e); /* the slot may hold a kernel page by now */
        }
        return;
    }
    for (int t = 0; t < 3; t++)
        for (uint32_t i = 0; i < HV_TLB_SIZE; i++) {
            HvTlbEntry *e = hv_tlb_ent(cpu, i, t);
            uint64_t tag = e->read_tag != HV_TLB_INVALID ? e->read_tag + HV_TLB_ADJ : e->exec_tag != HV_TLB_INVALID ? hv_exec_key(e->exec_tag, e->addend) : e->write_tag + HV_TLB_ADJ;
            if (e->read_tag != HV_TLB_INVALID || e->exec_tag != HV_TLB_INVALID || e->write_tag != HV_TLB_INVALID) if (!((tag >> 55) & 1)) memset(e, 0x80, sizeof *e);
        }
}

/* A TTBR1 table change with TCR.A1 clear changes only the kernel half's translations. The kernel's
   entries, walks and branch targets go; every process's TTBR0 entries, walks and cached targets stay.
   macOS 27's first boot second rewrote TTBR1 ~14K times a second, each full flush discarding all of
   that state too. */
static int entry_page_tag(const HvTlbEntry *e, uint64_t *tag) {
    if (e->read_tag != HV_TLB_INVALID) *tag = e->read_tag + HV_TLB_ADJ;
    else if (e->exec_tag != HV_TLB_INVALID) *tag = hv_exec_key(e->exec_tag, e->addend);
    else if (e->write_tag != HV_TLB_INVALID) *tag = e->write_tag + HV_TLB_ADJ;
    else return 0;
    return 1;
}

void hv_tlb_flush_kernel(HvCpu *cpu) {
    if (cpu->m) hv_cpu_stats(cpu)->tlb_flushes++;
    wc_drop_all(cpu, 1);
    hv_ijc_reset(cpu, 1);
    uint32_t nk = cpu->nkernel_fills;
    cpu->nkernel_fills = 0;
    int all = nk > (uint32_t)HV_KERNEL_FILLS;
    for (uint32_t k = 0; k < nk && !all; k++)
        if (cpu->kernel_fills[k] >= HV_TLB_SIZE * 4u) all = 1;
    if (!all) {
        for (uint32_t k = 0; k < nk; k++) {
            HvTlbEntry *e = &cpu->tlb[0] + cpu->kernel_fills[k];
            uint64_t tag;
            if (entry_page_tag(e, &tag) && (tag >> 55) & 1) memset(e, 0x80, sizeof *e);
        }
        return;
    }
    for (int t = 0; t < 3; t++)
        for (uint32_t i = 0; i < HV_TLB_SIZE; i++) {
            HvTlbEntry *e = hv_tlb_ent(cpu, i, t);
            uint64_t tag;
            if (entry_page_tag(e, &tag) && (tag >> 55) & 1) memset(e, 0x80, sizeof *e);
        }
}

/* A TLBI by ASID (ASIDE1, hv_tlbi_apply): every walk of the space that ASID names goes, whether
   or not that space is the one running -- another process's tables were freed, and the ASID will be
   given to the next one. Which space it is: the base it was last switched in under (asid_base, from
   hv_ijc_switch), and any stash still holding its TLB entries. asid -1: every ASID, and so every
   user space. The stash's drops are the TLB's (stash_drop), so a space's walks live at least as
   long as its TLB entries do. */
void hv_wc_drop_asid(HvCpu *cpu, int asid) {
    if (asid < 0) {
        wc_drop_all(cpu, 0);
        return;
    }
    if (asid < 65536 && cpu->asid_base[asid])
        wc_drop_space(cpu, cpu->asid_base[asid] | (uint64_t)(unsigned)asid << 48);
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    for (int i = 0; i < HV_STASHES; i++) {
        uint64_t t = __atomic_load_n(&p->stash[i].ttbr0, __ATOMIC_RELAXED);
        if (t && (int)(t >> 48) == asid) wc_drop_space(cpu, t);
    }
}

/* Is this entry a process's (TTBR0) page? */
static int user_entry(const HvTlbEntry *e) {
    if (e->read_tag == HV_TLB_INVALID && e->exec_tag == HV_TLB_INVALID && e->write_tag == HV_TLB_INVALID) return 0;
    uint64_t tag = e->read_tag != HV_TLB_INVALID ? e->read_tag + HV_TLB_ADJ : e->exec_tag != HV_TLB_INVALID ? hv_exec_key(e->exec_tag, e->addend) : e->write_tag + HV_TLB_ADJ;
    return !((tag >> 55) & 1);
}

/* A TLBI for a big user range: only the user entries filled since the last
   flush that fall in it (all of them if there were too many to list). */
void hv_tlb_flush_user_range(HvCpu *cpu, uint64_t va, uint64_t len) {
    uint32_t n = cpu->nuser_fills;
    wc_drop_range(cpu, va, len, 0);
    if (n > HV_USER_FILLS) {
        /* The fill list overflowed, so it cannot say which entries are live. A page's slot
           depends only on its page number, so the range's pages name every slot that can hold
           one of its entries: scan those, not all four tables, and keep the entries outside
           the range (a big unmap is mostly data, and the other processes' code stays). */
        uint64_t first = va & ~(uint64_t)PAGE_MASK;
        uint64_t span = len + (va - first);
        uint64_t pages = (span + PAGE_MASK) >> HV_TLB_PAGE_BITS;
        uint32_t count = pages < HV_TLB_SIZE ? (uint32_t)pages : HV_TLB_SIZE;
        uint32_t slot = count == HV_TLB_SIZE ? 0 : (uint32_t)(first >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
        uint64_t lo = va & 0x00ffffffffffffffull;
        if (cpu->m && cpu->m->stats_interval) cpu->m->stats.tlb_range_flushes++;
        while (count) {
            uint32_t m = count < HV_TLB_SIZE - slot ? count : HV_TLB_SIZE - slot;
            for (uint32_t i = slot; i < slot + m; i++)
                for (int t = 0; t < 3; t++) {
                    HvTlbEntry *e = hv_tlb_ent(cpu, i, t);
                    if (!user_entry(e)) continue;
                    uint64_t tag = e->read_tag != HV_TLB_INVALID ? e->read_tag + HV_TLB_ADJ : e->exec_tag != HV_TLB_INVALID ? hv_exec_key(e->exec_tag, e->addend) : e->write_tag + HV_TLB_ADJ;
                    uint64_t pg = tag & 0x00ffffffffffffffull;
                    if (pg < lo + len && pg + PAGE_MASK + 1 > lo) memset(e, 0x80, sizeof *e);
                }
            count -= m;
            slot = 0;
        }
        return;
    }
    if (cpu->m) if (cpu->m->stats_interval) cpu->m->stats.tlb_range_flushes++;
    uint64_t lo = va & 0x00ffffffffffffffull;
    for (uint32_t k = 0; k < n; k++) {
        HvTlbEntry *e = &cpu->tlb[0] + cpu->user_fills[k];
        if (!user_entry(e)) continue;
        uint64_t tag = e->read_tag != HV_TLB_INVALID ? e->read_tag + HV_TLB_ADJ : e->exec_tag != HV_TLB_INVALID ? hv_exec_key(e->exec_tag, e->addend) : e->write_tag + HV_TLB_ADJ;
        /* Any overlap (a 4 KB-granule range may start inside the page); tagged addresses: by the low 56 bits. */
        uint64_t pg = tag & 0x00ffffffffffffffull;
        if (pg < lo + len && pg + PAGE_MASK + 1 > lo) memset(e, 0x80, sizeof *e);
    }
}

static void flush_kernel_entry(HvTlbEntry *e, uint64_t lo, uint64_t span) {
    uint64_t tag;
    if (e->read_tag != HV_TLB_INVALID) tag = e->read_tag + HV_TLB_ADJ;
    else if (e->exec_tag != HV_TLB_INVALID) tag = hv_exec_key(e->exec_tag, e->addend);
    else if (e->write_tag != HV_TLB_INVALID) tag = e->write_tag + HV_TLB_ADJ;
    else return;
    if (!((tag >> 55) & 1)) return; /* a process's page */
    uint64_t pg = tag & 0x00ffffffffffffffull;
    if (((pg - lo) & 0x00ffffffffffffffull) < span) memset(e, 0x80, sizeof *e);
}

/* A big range of kernel VAs. A full flush here also dropped every process's entries and both halves of the branch
   caches, and macOS 27 sends ranges like this hundreds of times a second (a phone running it did 120-260 full flushes a
   second, Sequoia none). Up to 64 MB page by page, as small ranges are; past that, a scan for kernel entries in the range
   and the kernel half of the branch caches. */
void hv_tlb_flush_kernel_range(HvCpu *cpu, uint64_t va, uint64_t len) {
    if (cpu->m && cpu->m->stats_interval) cpu->m->stats.kernel_ranges++;
    uint64_t first = va & ~(uint64_t)PAGE_MASK;
    uint64_t span = len + (va - first);
    wc_drop_range(cpu, va, span, 1);
    if (len <= (4096ull << HV_TLB_PAGE_BITS)) {
        hv_tlb_flush_va_range(cpu, first, span, -1);
        return;
    }
    uint64_t capture = hv_scroll_trace_active();
    uint64_t since = capture ? hv_scroll_trace_now() : 0;
    const uint64_t lo = first & 0x00ffffffffffffffull;
    uint32_t nk = cpu->nkernel_fills;
    if (nk <= HV_KERNEL_FILLS) {
        /* Every kernel entry still valid was filled since the last whole-TLB flush, and that
           fill is in the list: check those (at most HV_KERNEL_FILLS) instead of the 3 x 65536
           slots the range could occupy. macOS 27 sends these ranges hundreds of times a second. */
        for (uint32_t k = 0; k < nk; k++) flush_kernel_entry(&cpu->tlb[cpu->kernel_fills[k]], lo, span);
    } else {
        uint64_t pages = (span + PAGE_MASK) >> HV_TLB_PAGE_BITS;
        uint32_t count = pages < HV_TLB_SIZE ? (uint32_t)pages : HV_TLB_SIZE;
        uint32_t slot = count == HV_TLB_SIZE ? 0 : (uint32_t)(first >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
        /* Consecutive pages occupy consecutive slots, wrapping at the end of the cache. */
        while (count) {
            uint32_t n = count < HV_TLB_SIZE - slot ? count : HV_TLB_SIZE - slot;
            if (hv_tlb_tmajor) {
                for (int t = 0; t < 3; t++) {
                    HvTlbEntry *entries = hv_tlb_ent(cpu, slot, t);
                    for (uint32_t i = 0; i < n; i++) flush_kernel_entry(&entries[i], lo, span);
                }
            } else {
                for (uint32_t i = slot; i < slot + n; i++) {
                    HvTlbEntry *entries = &cpu->tlb[4 * i];
                    flush_kernel_entry(entries, lo, span);
                    flush_kernel_entry(entries + 1, lo, span);
                    flush_kernel_entry(entries + 2, lo, span);
                }
            }
            count -= n;
            slot = 0;
        }
    }
    hv_ijc_reset(cpu, 1);
    if (capture) hv_scroll_trace_range(capture, since);
}

/* A page just got translated code: writes to it must take the slow path from now
   on, so mark just the entries that map it writable as code pages. */
static int maps_writable(const HvTlbEntry *e, const uint8_t *host_page) {
    return e->write_tag != HV_TLB_INVALID && e->write_tag != HV_TLB_WRITE_CODE &&
           (const uint8_t *)(uintptr_t)(e->write_tag + HV_TLB_ADJ + e->addend) == host_page;
}

static void protect_write_tag(HvCpu *cpu, HvTlbEntry *e, uint32_t code, HvPageSmc *word) {
    /* The sentinel is only usable beside a read tag (hv_tlb_write_code_for): a writable mapping is
       readable, so tlb_fill's entries always have one; a write-only entry made by hand keeps the
       old slow-path miss instead. */
    uint64_t tag = e->read_tag != HV_TLB_INVALID ? HV_TLB_WRITE_CODE : HV_TLB_INVALID;
    /* The island reads the entry's tag first and the page's word pair after: the pair is in place
       before the tag's release store, so an island that accepts the tag cannot read a stale pair. */
    if (cpu->pc_state) cpu->pc_state->tlb_smc[code] = word;
    __atomic_store_n(&e->write_tag, tag, __ATOMIC_RELEASE);
}

/* RAM page pg just became code: drop write permission from cpu's entries for it. */
void hv_tlb_protect_code_page(HvCpu *cpu, HvRam *ram, uint64_t pg) {
    HvPageSmc *word = &ram->smc[pg];
    uint64_t *hint = &ram->whint[(size_t)cpu->index * ram->npages + pg];
    uint64_t h = __atomic_exchange_n(hint, 0, __ATOMIC_SEQ_CST);
    const uint8_t *host_page = ram->host + (pg << HV_TLB_PAGE_BITS);
    if (cpu->m) if (cpu->m->stats_interval) cpu->m->stats.protect_kind[h & HV_WHINT_MANY ? 2 : h ? 1 : 0]++;
    if (h & HV_WHINT_MANY) {
        hv_tlb_protect_code(cpu, host_page, word);
        return;
    }
    for (int k = 0; k < 3; k++) {
        uint64_t c = h >> (HV_WHINT_BITS * k) & ((1ull << HV_WHINT_BITS) - 1);
        if (!c) continue;
        HvTlbEntry *e = &cpu->tlb[0] + (c - 1);
        if (maps_writable(e, host_page)) protect_write_tag(cpu, e, (uint32_t)(c - 1), word);
    }
}

void hv_tlb_protect_code(HvCpu *cpu, const uint8_t *host_page, HvPageSmc *word) {
    for (int t = 0; t < 3; t++)
        for (uint32_t i = 0; i < HV_TLB_SIZE; i++) {
            HvTlbEntry *e = hv_tlb_ent(cpu, i, t);
            if (maps_writable(e, host_page)) protect_write_tag(cpu, e, hv_tlb_code(i, t), word);
        }
}

/* Forget one salt's cached targets in one 16 KB page. A page's 4096 possible
   targets have 4096 known slots in each table, so only those are looked at. */
/* local: cpu itself (it may empty the page's hint slot afterwards). */
static void ijc_clear_page(HvCpu *cpu, uint64_t page, int kernel, uint64_t salt, int local) {
    HvPerCpu *m = cpu->pc_state;
    uint64_t key = (page ^ salt) | 1;
    __typeof__(m->ijc_hint[0][0]) *h = &m->ijc_hint[kernel][hint_slot(key)];
    uint64_t hk = __atomic_load_n(&h->key, __ATOMIC_RELAXED);
    /* Another key's slot means this one has filled nothing since its own drop or the last reset. */
    uint64_t bits = hk == key ? __atomic_load_n(&h->bits, __ATOMIC_RELAXED) : hk == ~0ull ? ~0ull : 0;
    if (!bits) return;
    for (int t = kernel; t < HV_IJC_TABLES; t += 2) {
        if (!(m->ijc_tables_used >> t & 1)) continue;
        uint64_t *tab = m->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8);
        for (uint32_t piece = 0; piece < 64; piece++) {
            if (!(bits >> piece & 1)) continue;
            for (uint32_t o = piece * 64; o < piece * 64 + 64; o++) {
                uint64_t tag = (page | (uint64_t)o << 2) ^ salt;
                uint64_t *set = hv_ijc_set_ptr(tab, tag);
                for (int w = 0; w < HV_IJC_WAYS; w++)
                    if (set[2 * w] == tag) set[2 * w] = 0;
            }
        }
    }
    if (local && hk == key) h->key = 0, h->bits = 0;
}

/* A return may lead into the page. For the kernel only if it is code the CPU has run; xnu remaps
   data all the time and its code hardly ever. */
static int page_el1_code(HvCpu *cpu, uint64_t va) {
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    uint32_t sl = (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
    const HvTlbEntry *t1 = hv_tlb_ent(cpu, sl, 1), *t2 = hv_tlb_ent(cpu, sl, 2);
    return t1->exec_tag == hv_exec_key(page, t1->addend) || t2->exec_tag == hv_exec_key(page, t2->addend);
}

/* Forget the return entries that page can answer: the TLBIs of an address space touch only that
   space's generation (asid -1: all of them), and the kernel half only for a page holding EL1 code. */
static void page_ret_drop_local(HvCpu *cpu, uint64_t va, int asid, int el1_code) {
    if (el1_code) ret_new(cpu, 1);
    if (!((va >> 55) & 1)) ret_user_drop_local(cpu, asid);
}

/* The user ids of the spaces that may hold cached targets, each once. Returns how many, or -1
   when the log of ASIDs given ids since the last reset ran over (not every space is known). */
static int live_cids(HvCpu *cpu, uint32_t *cid) {
    if (cpu->nasid_log > HV_ASID_LOG) return -1;
    int n = 0;
    for (uint32_t k = 0; k < cpu->nasid_log; k++) {
        uint16_t asid = cpu->asid_log[k];
        int seen = 0;
        for (uint32_t j = 0; j < k && !seen; j++) seen = cpu->asid_log[j] == asid;
        if (seen) continue;
        uint32_t c = cpu->asid_cid[asid];
        if (c) cid[n++] = c;
    }
    return n;
}

/* An all-ASID TLBI of one user page: drop that page's cached targets in each live space, not the
   whole user half. xnu sends VAALE1IS/VAAE1IS for nearly every single-page unmap, and a hit in
   the hashed page filter (most of them a collision: the filter keeps 16 bits of the page number)
   started every user half over -- every space a new id, every other page's targets gone, and each
   process translating again the next time it ran. The (id, page) set says which spaces hold a
   target in the page. Returns how many were cleared, or -1 when the live ids are not all known
   (the caller starts the user half over, or leaves it to this CPU when it is another's). */
static int ijc_clear_user_page(HvCpu *cpu, uint64_t page, int remote) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) return 0;
    if (current_asid(cpu) < 0) { /* no ASIDs: a switch gives a new id, so only the current space is live */
        uint32_t cid = (uint32_t)(cpu->ijc_salt[0] >> 48);
        if (!cid || !ucode_has(p, cid, page)) return 0;
        ijc_clear_page(cpu, page, 0, (uint64_t)cid << 48, !remote);
        return 1;
    }
    uint32_t cid[HV_ASID_LOG];
    int n = live_cids(cpu, cid);
    if (n < 0) return -1;
    int cleared = 0;
    for (int k = 0; k < n; k++)
        if (ucode_has(p, cid[k], page)) {
            ijc_clear_page(cpu, page, 0, (uint64_t)cid[k] << 48, !remote);
            cleared++;
        }
    return cleared;
}

/* The page may hold cached branch targets even if its TLB entry is gone: forget
   them, if the filters say it has any. */
/* remote: another CPU doing it (hv_tlbi_drop_remote_va): returns 0 instead of
   starting the user half over, which only cpu itself may do. */
static int ijc_drop_va(HvCpu *cpu, uint64_t va, int asid, int remote) {
    int kernel = (va >> 55) & 1;
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    uint32_t h = (uint32_t)(va >> HV_TLB_PAGE_BITS) & 0xffff;
    /* Low VAs also hold EL1 blocks (iBootStage1/2 at 0x700...): their branch entries are in the kernel half,
       with the kernel salt, even though the VA's bit 55 is clear. */
    int low_el1 = !kernel && p && p->low_el1 && (p->ijc_pages[1][h >> 6] >> (h & 63) & 1);
    if (m && p) {
        uint64_t salt = current_asid(cpu) < 0 ? cpu->ijc_salt[0] : (asid >= 0 && asid < 65536) ? (uint64_t)cpu->asid_cid[asid] << 48 : 0;
        int drop = 0;
        if (kernel) {
            uint32_t k = hv_ijc_key(va, cpu->ijc_salt[1]);
            drop = p->ijc_keyed[k >> 6] >> (k & 63) & 1;
        } else if (asid >= 0) {
            /* A page no process cached a target in has nothing to drop: the hashed page filter
               answers that without the (id, page) probe, and macOS 27 sends tens of thousands of
               these a second, nearly all of them data. */
            drop = (p->ijc_pages[0][h >> 6] >> (h & 63) & 1) && (salt >> 48) && ucode_has(p, (uint32_t)(salt >> 48), page);
        }
        if (low_el1) {
            m->stats.reset_why[3]++;
            ijc_clear_page(cpu, page, 1, cpu->ijc_salt[1], !remote);
        }
        if (!kernel && asid < 0) { /* every address space: each live space's targets in the page */
            if (p->ijc_pages[0][h >> 6] >> (h & 63) & 1) {
                int cleared = ijc_clear_user_page(cpu, page, remote);
                if (cleared < 0) {
                    if (remote) return 0;
                    m->stats.reset_why[5]++;
                    hv_ijc_reset(cpu, 0);
                } else if (cleared) {
                    m->stats.reset_why[2]++;
                }
            }
        } else if (drop) {
            m->stats.reset_why[kernel ? 3 : 2]++;
            if (kernel) ijc_clear_page(cpu, page, 1, cpu->ijc_salt[1], !remote);
            else ijc_clear_page(cpu, page, 0, salt, !remote);
        }
    }
    return 1;
}

void hv_ijc_drop_va(HvCpu *cpu, uint64_t va, int asid) {
    int el1_code = page_el1_code(cpu, va);
    ijc_drop_va(cpu, va, asid, 0);
    page_ret_drop_local(cpu, va, asid, el1_code);
}

static void stash_drop_va(HvPerCpu *p, uint64_t va, int asid);

/* The TLB slots, walk cache and cached targets of one page; the return-table drop is the
   caller's, once per TLBI instruction (a range's pages must not bump it page by page). */
static void tlb_flush_va_asid_raw(HvCpu *cpu, uint64_t va, int asid) {
    /* Tagged addresses may sit in any slot's tag byte, so check by the low 56 bits. */
    uint32_t idx = (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
    ijc_drop_va(cpu, va, asid, 0);
    wc_drop_page(cpu, va);
    /* The stashes are the callers': this runs once per page of a range TLBI, and a
       whole-stash drop here made every multi-page unmap of a switched-out process
       cost it its entire stash -- the next time the process ran, it refilled its
       whole TLB (the "dropped by a TLBI" stat, 125-155 entries each). A range's
       pages go in one pass (hv_tlb_stash_drop_range, sysreg.c), a single page goes
       through hv_tlb_flush_va_page, and the kernel-range flusher that loops this
       for kernel pages has no stash to touch: the stashes hold the user half. */
    for (int el = 0; el < 3; el++) {
        HvTlbEntry *e = hv_tlb_ent(cpu, idx, el);
        memset(e, 0x80, sizeof *e);
    }
}

void hv_tlb_flush_va_asid(HvCpu *cpu, uint64_t va, int asid) {
    int el1_code = page_el1_code(cpu, va);
    tlb_flush_va_asid_raw(cpu, va, asid);
    page_ret_drop_local(cpu, va, asid, el1_code);
}

/* A range of user or kernel pages small enough to walk page by page: one return-table drop
   for the whole range, not one per page. */
void hv_tlb_flush_va_range(HvCpu *cpu, uint64_t va, uint64_t len, int asid) {
    uint64_t first = va & ~(uint64_t)PAGE_MASK;
    uint64_t end = va + len;
    int el1_code = 0;
    for (uint64_t p = first; p < end; p += 1ull << HV_TLB_PAGE_BITS) {
        if (!el1_code) el1_code = page_el1_code(cpu, p);
        tlb_flush_va_asid_raw(cpu, p, asid);
    }
    if (!((va >> 55) & 1)) ret_user_drop_local(cpu, asid);
    if (el1_code) ret_new(cpu, 1);
}

/* One page (a TLBI by VA): as hv_tlb_flush_va_asid, but in the stashes only that page's entries go,
   not every entry of the address space (macOS 27 sends tens of thousands a second, and each made a
   process refill its whole TLB the next time it ran). */
void hv_tlb_flush_va_page(HvCpu *cpu, uint64_t va, int asid) {
    uint32_t idx = (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
    int el1_code = page_el1_code(cpu, va);
    ijc_drop_va(cpu, va, asid, 0);
    wc_drop_page(cpu, va);
    if (!((va >> 55) & 1) && cpu->pc_state) stash_drop_va(cpu->pc_state, va, asid);
    for (int el = 0; el < 3; el++) {
        HvTlbEntry *e = hv_tlb_ent(cpu, idx, el);
        memset(e, 0x80, sizeof *e);
    }
    page_ret_drop_local(cpu, va, asid, el1_code);
}

/* Low-VA EL1 cached targets (iBootStage1/2) in a range: their pages have no user chunk filter, so the
   kernel half's page filter is checked page by page; a range past 4096 pages starts the kernel half over. */
static void ijc_drop_low_el1_range(HvCpu *cpu, uint64_t va, uint64_t len) {
    HvPerCpu *p = cpu->pc_state;
    if (!p || !len) return;
    uint64_t first = va >> HV_TLB_PAGE_BITS, last = (va + len - 1) >> HV_TLB_PAGE_BITS;
    if (last - first >= 4096) {
        hv_ijc_reset(cpu, 1);
        return;
    }
    for (uint64_t pg = first; pg <= last; pg++) {
        uint32_t h = (uint32_t)(pg & 0xffff);
        if (!(p->ijc_pages[1][h >> 6] >> (h & 63) & 1)) continue;
        ijc_clear_page(cpu, pg << HV_TLB_PAGE_BITS, 1, cpu->ijc_salt[1], 1);
    }
}

/* A TLBI by range too big to do page by page in the TLB (which then drops its
   user half): forget cached branch targets only in the range's code pages. */
void hv_ijc_drop_range(HvCpu *cpu, uint64_t va, uint64_t len, int asid) {
    HvMachine *m = cpu->m;
    if (!m) return;
    if (len && !((va >> 55) & 1) && cpu->pc_state && cpu->pc_state->low_el1)
        ijc_drop_low_el1_range(cpu, va, len);
    ret_user_drop_local(cpu, asid);
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    uint32_t cids[HV_ASID_LOG];
    int ncid = 0;
    if (asid < 0) { /* every address space: each live space's targets in the range */
        if (current_asid(cpu) < 0) {
            uint32_t cid = (uint32_t)(cpu->ijc_salt[0] >> 48);
            if (cid) cids[ncid++] = cid;
        } else {
            ncid = live_cids(cpu, cids);
            if (ncid < 0) {
                m->stats.reset_why[5]++;
                hv_ijc_reset(cpu, 0);
                return;
            }
        }
    } else {
        uint64_t salt = current_asid(cpu) < 0 ? cpu->ijc_salt[0] : (uint64_t)cpu->asid_cid[asid] << 48;
        uint32_t cid = (uint32_t)(salt >> 48);
        if (cid) cids[ncid++] = cid;
    }
    if (!ncid) return; /* nothing cached for any of them */
    uint64_t first = va >> HV_TLB_PAGE_BITS, last = (va + len - 1) >> HV_TLB_PAGE_BITS;
    uint64_t c0 = va >> 25, c1 = (va + len - 1) >> 25;
    int wide = c1 - c0 >= 255; /* the chunk bits wrap at 8 GB */
    /* Nothing cached in the chunks the range covers, in any of the spaces: nothing to drop */
    uint64_t n = 0;
    int any = 0;
    for (int k = 0; k < ncid; k++) {
        uint32_t cid = cids[k];
        if (wide) { /* a range of 8 GB or more covers every chunk bit: any set bit may be in it */
            for (int w = 0; w < 4 && !any; w++) any = p->cid_chunks[cid][w] != 0;
            continue;
        }
        for (uint64_t c = c0; c <= c1 && n <= 4096; c++)
            if (p->cid_chunks[cid][(c & 255) >> 6] >> (c & 63) & 1) {
                uint64_t a = c << 11 > first ? c << 11 : first, b = ((c + 1) << 11) - 1 < last ? ((c + 1) << 11) - 1 : last;
                for (uint64_t pg = a; pg <= b; pg++) { /* the hashed page filter: what the (id, page) probes will cost */
                    uint32_t h = (uint32_t)pg & 0xffff;
                    if (p->ijc_pages[0][h >> 6] >> (h & 63) & 1) {
                        any = 1;
                        if (++n > 4096) break;
                    }
                }
            }
    }
    if (!any) {
        if (m->stats_interval) m->stats.range_spared++;
        return;
    }
    /* Page by page, but only in the range's 32 MB chunks that hold cached targets (a big unmapping, a heap or a
       file, mostly holds none); past 4096 probes, scanning costs more than the cold start: drop the whole
       address space (or, for every address space, the user half). */
    if (wide || n > 4096) {
        if (asid < 0) {
            m->stats.reset_why[5]++;
            hv_ijc_reset(cpu, 0);
        } else {
            if (m->stats_interval) m->stats.ijc_reset_kind[3]++;
            hv_ijc_drop_asid(cpu, (uint16_t)asid);
        }
        return;
    }
    for (int k = 0; k < ncid; k++) {
        uint32_t cid = cids[k];
        uint64_t salt = (uint64_t)cid << 48;
        for (uint64_t c = c0; c <= c1; c++) {
            if (!(p->cid_chunks[cid][(c & 255) >> 6] >> (c & 63) & 1)) continue;
            uint64_t a = c << 11 > first ? c << 11 : first, b = ((c + 1) << 11) - 1 < last ? ((c + 1) << 11) - 1 : last;
            for (uint64_t pg = a; pg <= b; pg++) {
                uint32_t h = (uint32_t)pg & 0xffff;
                if (!(p->ijc_pages[0][h >> 6] >> (h & 63) & 1)) continue;
                if (ucode_has(p, cid, pg << HV_TLB_PAGE_BITS)) {
                    m->stats.reset_why[2]++;
                    ijc_clear_page(cpu, pg << HV_TLB_PAGE_BITS, 0, salt, 1);
                }
            }
        }
    }
}

void hv_tlb_flush_va(HvCpu *cpu, uint64_t va) {
    hv_tlb_flush_va_asid(cpu, va, -1);
    if (!((va >> 55) & 1) && cpu->pc_state) stash_drop_va(cpu->pc_state, va, -1);
}

/* A writable entry just went into the TLB at code (slot << 2 | table) for RAM
   page pg. Another CPU may have just translated code from the page, setting
   code_pages and then dropping write tags in every TLB: if that came before
   this entry was there, it must not stay writable. */
static void stash_drop(HvPerCpu *p, int asid);

/* Say where, so that the page becoming code drops just this entry (or, if
   this CPU now maps it writable twice, makes the protector scan). The check
   that must follow, after a full fence, is write_guard's last two lines. */
static void write_hint(HvCpu *cpu, HvRam *ram, uint64_t pg, uint32_t code) {
    uint64_t *hint = &ram->whint[(size_t)cpu->index * ram->npages + pg];
    uint64_t mine = code + 1, old = __atomic_load_n(hint, __ATOMIC_RELAXED);
    if (old & HV_WHINT_MANY) return;
    /* A restored entry often already has its hint. */
    for (int k = 0; k < 3; k++)
        if (((old >> (HV_WHINT_BITS * k)) & ((1ull << HV_WHINT_BITS) - 1)) == mine) return;
    const uint8_t *host_page = ram->host + (pg << HV_TLB_PAGE_BITS);
    for (int k = 0; k < 3; k++) {
        uint64_t c = (old >> (HV_WHINT_BITS * k)) & ((1ull << HV_WHINT_BITS) - 1);
        if (!c || !maps_writable(&cpu->tlb[c - 1], host_page)) {
            uint64_t now = (old & ~(((1ull << HV_WHINT_BITS) - 1) << (HV_WHINT_BITS * k))) | (mine << (HV_WHINT_BITS * k));
            __atomic_store_n(hint, now, __ATOMIC_RELAXED);
            return;
        }
    }
    __atomic_store_n(hint, HV_WHINT_MANY, __ATOMIC_RELAXED);
}

static void write_guard(HvCpu *cpu, HvRam *ram, uint64_t pg, uint32_t code, HvTlbEntry *e) {
    write_hint(cpu, ram, pg, code);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED)) protect_write_tag(cpu, e, code, &ram->smc[pg]);
}

/* HV_KVA_HIST (measuring, for a kernel fastmem window): which kernel VAs get TLB fills, per GB from the bottom of xnu's
   kernel VA space, and how many distinct 16 KB pages. hv_kva_hist_dump writes it out. */
#define KVA_GBS 2048 /* buckets: 2048 of 1 GB from 0xfffffe0000000000 by default; HV_KVA_BASE (hex) and HV_KVA_SHIFT move and widen them */
static uint64_t KVA_BASE = 0xfffffe0000000000ull;
static int kva_shift = 30;
static uint64_t kva_fills[KVA_GBS], kva_pages_n[KVA_GBS], kva_below, kva_above;
static uint8_t *kva_seen; /* one bit per page */
static int kva_on = -1;
static void kva_note(uint64_t va) {
    if (kva_on < 0) {
        kva_on = getenv("HV_KVA_HIST") != NULL;
        if (getenv("HV_KVA_BASE")) KVA_BASE = strtoull(getenv("HV_KVA_BASE"), NULL, 16);
        if (getenv("HV_KVA_SHIFT")) kva_shift = atoi(getenv("HV_KVA_SHIFT"));
    }
    if (!kva_on) return;
    if (!kva_seen) kva_seen = calloc((size_t)KVA_GBS << (kva_shift - HV_TLB_PAGE_BITS - 3), 1);
    if (va < KVA_BASE) { __atomic_add_fetch(&kva_below, 1, __ATOMIC_RELAXED); return; }
    uint64_t off = va - KVA_BASE, gb = off >> kva_shift;
    if (gb >= KVA_GBS) { __atomic_add_fetch(&kva_above, 1, __ATOMIC_RELAXED); return; }
    __atomic_add_fetch(&kva_fills[gb], 1, __ATOMIC_RELAXED);
    uint64_t pg = off >> HV_TLB_PAGE_BITS;
    uint8_t bit = (uint8_t)(1u << (pg & 7));
    if (!(__atomic_fetch_or(&kva_seen[pg >> 3], bit, __ATOMIC_RELAXED) & bit)) __atomic_add_fetch(&kva_pages_n[gb], 1, __ATOMIC_RELAXED);
}

void hv_kva_hist_dump(FILE *f) {
    if (kva_on <= 0) return;
    fprintf(f, "kva below %llu above %llu (outside %d buckets of 2^%d bytes from %llx)\n", (unsigned long long)kva_below, (unsigned long long)kva_above, KVA_GBS, kva_shift, (unsigned long long)KVA_BASE);
    for (int g = 0; g < KVA_GBS; g++)
        if (kva_fills[g]) fprintf(f, "kva gb %d fills %llu pages %llu\n", g, (unsigned long long)kva_fills[g], (unsigned long long)kva_pages_n[g]);
}

/* One stats line (HV_KVA_HIST, for issue #2's window decision on the device): the fill rate of the
   kernel's TLB fills, and, for window sizes 1-128 GB, the contiguous run of buckets that catches the
   most of them -- the window's own answer to where it goes and what it is worth. All integer: mmu.c
   is compiled with the guest's SIMD registers live, so no floating point. dt_ns is the interval. */
static uint64_t kva_last_fills[KVA_GBS], kva_last_pages[KVA_GBS], kva_last_below, kva_last_above;
void hv_kva_stats(FILE *f, uint64_t dt_ns) {
    if (kva_on <= 0 || !dt_ns) return;
    uint64_t below = __atomic_load_n(&kva_below, __ATOMIC_RELAXED);
    uint64_t above = __atomic_load_n(&kva_above, __ATOMIC_RELAXED);
    static uint64_t fills[KVA_GBS]; /* per second */
    static uint64_t last_total;
    uint64_t total = 0, kernel = 0;
    for (int g = 0; g < KVA_GBS; g++) {
        uint64_t now = __atomic_load_n(&kva_fills[g], __ATOMIC_RELAXED);
        fills[g] = (now - kva_last_fills[g]) * 1000000000ull / dt_ns;
        kva_last_fills[g] = now;
        total += now;
        kernel += fills[g];
    }
    if (total == last_total) return; /* nothing new: the line would say nothing */
    last_total = total;
    if (kernel < 1000) return; /* too little traffic yet to be worth a line */
    uint64_t below_rate = (below - kva_last_below) * 1000000000ull / dt_ns;
    uint64_t above_rate = (above - kva_last_above) * 1000000000ull / dt_ns;
    kva_last_below = below, kva_last_above = above;
    /* Prefix sums, then the best contiguous run of each size (a window is one contiguous range). */
    static uint64_t pre[KVA_GBS + 1];
    for (int g = 0; g < KVA_GBS; g++) pre[g + 1] = pre[g] + fills[g];
    uint64_t best[8] = {0};
    static const int run[8] = {1, 2, 4, 8, 16, 32, 64, 128};
    for (int r = 0; r < 8; r++)
        for (int g = 0; g + run[r] <= KVA_GBS; g++) {
            uint64_t v = pre[g + run[r]] - pre[g];
            if (v > best[r]) best[r] = v;
        }
    /* Where the biggest plausible reservation starts, with its own address for the log. */
    int g128 = -1;
    uint64_t b128 = 0;
    for (int g = 0; g + 128 <= KVA_GBS; g++) {
        uint64_t v = pre[g + 128] - pre[g];
        if (v > b128) b128 = v, g128 = g;
    }
    uint64_t distinct = 0;
    for (int g = 0; g < KVA_GBS; g++) {
        uint64_t now = __atomic_load_n(&kva_pages_n[g], __ATOMIC_RELAXED);
        distinct += (now - kva_last_pages[g]) * 1000000000ull / dt_ns;
        kva_last_pages[g] = now;
    }
    /* Percentages, one decimal, as permille so the integer math stays exact. */
    uint64_t all = kernel + below_rate + above_rate;
#define KVA_PCT(v) ((v) * 1000 / (all ? all : 1))
    fprintf(f, "  kva fills (simulated window, HV_KVA_HIST): %lluK/s of %lluK/s in the histogram's range (%lluK below, %lluK above), %lluK distinct pages/s; best runs catch %llu.%llu/%llu.%llu/%llu.%llu/%llu.%llu/%llu.%llu/%llu.%llu/%llu.%llu/%llu.%llu%% of fills at 1/2/4/8/16/32/64/128 GB, the 128 GB one from bucket %d (%llx)\n",
            (unsigned long long)(kernel / 1000), (unsigned long long)(all / 1000),
            (unsigned long long)(below_rate / 1000), (unsigned long long)(above_rate / 1000), (unsigned long long)(distinct / 1000),
            KVA_PCT(best[0]) / 10, KVA_PCT(best[0]) % 10, KVA_PCT(best[1]) / 10, KVA_PCT(best[1]) % 10,
            KVA_PCT(best[2]) / 10, KVA_PCT(best[2]) % 10, KVA_PCT(best[3]) / 10, KVA_PCT(best[3]) % 10,
            KVA_PCT(best[4]) / 10, KVA_PCT(best[4]) % 10, KVA_PCT(best[5]) / 10, KVA_PCT(best[5]) % 10,
            KVA_PCT(best[6]) / 10, KVA_PCT(best[6]) % 10, KVA_PCT(b128) / 10, KVA_PCT(b128) % 10,
            g128, (unsigned long long)(KVA_BASE + ((uint64_t)g128 << kva_shift)));
#undef KVA_PCT
}

/* Measuring (issue #2): how often a direct-mapped window onto the kernel's memory would map a page in (its first
   touch since the window last let it go) and take pages back (the guest's TLBIs that cover them). HV_KWINDOW_SIM=1 keeps
   a stamp per 16 KB page of kernel VA from KW_BASE: the page is in the window if its stamp is the current generation,
   which a TLBI of everything moves on (so dropping everything is one step, as a window's one munmap would be). */
#define KW_BASE 0xfffffc0000000000ull
#define KW_PAGES (1ull << 28) /* 4 TB of kernel VA */
static uint32_t *kw_stamp, kw_gen = 1;
static int kw_on = -1;
uint64_t hv_kw_stats[HV_KW_STATS];
static uint64_t kw_live;

static int kw_ready(void) {
    if (kw_on < 0) {
        kw_on = getenv("HV_KWINDOW_SIM") != NULL;
        if (kw_on) {
            kw_stamp = mmap(NULL, KW_PAGES * sizeof *kw_stamp, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (kw_stamp == MAP_FAILED) kw_on = 0;
        }
    }
    return kw_on;
}

static void kw_fill(uint64_t va) {
    if (!kw_ready() || va < KW_BASE) return;
    uint32_t *s = &kw_stamp[(va - KW_BASE) >> HV_TLB_PAGE_BITS];
    uint32_t gen = __atomic_load_n(&kw_gen, __ATOMIC_RELAXED), old = __atomic_exchange_n(s, gen, __ATOMIC_RELAXED);
    if (old != gen) {
        __atomic_add_fetch(&hv_kw_stats[HV_KW_MAPS], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&kw_live, 1, __ATOMIC_RELAXED);
    }
}

static void kw_drop(uint64_t va, uint64_t len) {
    uint64_t gen = __atomic_load_n(&kw_gen, __ATOMIC_RELAXED);
    for (uint64_t p = va & ~(uint64_t)PAGE_MASK; p < va + len && p >= KW_BASE; p += PAGE_MASK + 1) {
        uint32_t *s = &kw_stamp[(p - KW_BASE) >> HV_TLB_PAGE_BITS];
        if (__atomic_load_n(s, __ATOMIC_RELAXED) == gen && __atomic_exchange_n(s, 0, __ATOMIC_RELAXED) == gen) {
            __atomic_add_fetch(&hv_kw_stats[HV_KW_UNMAPS], 1, __ATOMIC_RELAXED);
            __atomic_sub_fetch(&kw_live, 1, __ATOMIC_RELAXED);
        }
        if (p + PAGE_MASK + 1 < p) break;
    }
}

/* A guest TLBI, once, as the CPU that issues it decodes it (hv_tlbi_apply's encodings). */
void hv_kw_tlbi(uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt) {
    if (!kw_ready()) return;
    int by_va = crn == 8 && op1 == 0 && (crm == 1 || crm == 3 || crm == 7) && (op2 & 1);
    int by_asid = crn == 8 && op1 == 0 && (crm == 1 || crm == 3 || crm == 7) && op2 == 2;
    int by_range = crn == 8 && op1 == 0 && (crm == 2 || crm == 5 || crm == 6) && (op2 & 1);
    if (by_asid) return; /* non-global entries only: the kernel's are global */
    if (by_va) {
        uint64_t va = (uint64_t)((int64_t)((xt & 0xfffffffffffull) << 20) >> 8);
        if (!((va >> 55) & 1)) return;
        hv_kw_stats[HV_KW_VA_OPS]++;
        kw_drop(va, PAGE_MASK + 1);
        return;
    }
    if (by_range) {
        uint32_t tg = (xt >> 46) & 3;
        int shift = tg == 1 ? 12 : tg == 2 ? 14 : tg == 3 ? 16 : 0;
        uint64_t va = shift ? (uint64_t)((int64_t)((xt & 0x1fffffffffull) << (64 - 37)) >> (64 - 37 - shift)) : 0;
        uint64_t len = shift ? ((((xt >> 39) & 31) + 1) << (5 * ((xt >> 44) & 3) + 1)) << shift : 0;
        if (shift && !((va >> 55) & 1)) return;
        hv_kw_stats[HV_KW_RANGE_OPS]++;
        if (shift && len <= (1ull << 34)) {
            kw_drop(va, len);
            return;
        }
    }
    /* Everything (VMALLE1, ALLE1 and the like, or a reserved range): the window lets go of all it holds. */
    hv_kw_stats[crm == 7 ? HV_KW_ALL_LOCAL : HV_KW_ALL_OPS]++;
    hv_kw_stats[HV_KW_ALL_PAGES] += __atomic_exchange_n(&kw_live, 0, __ATOMIC_RELAXED);
    __atomic_add_fetch(&kw_gen, 1, __ATOMIC_RELAXED);
}

uint64_t hv_kw_live(void) { return __atomic_load_n(&kw_live, __ATOMIC_RELAXED); }

static void tlb_fill(HvCpu *cpu, uint64_t va, int el, const HvWalk *w) {
    if ((va >> 55) & 1) kva_note(va & ~(uint64_t)PAGE_MASK), kw_fill(va & ~(uint64_t)PAGE_MASK);
    if (w->block_size < (1ull << HV_TLB_PAGE_BITS)) return; /* smaller guest pages: slow path only */
    HvRam *ram = ram_of(cpu->m, w->pa);
    if (!ram) return;
    uint64_t page_pa = w->pa & ~PAGE_MASK;
    if (page_pa < ram->pa || page_pa + PAGE_MASK + 1 - ram->pa > ram->size) return;
    uint64_t pg = (page_pa - ram->pa) >> HV_TLB_PAGE_BITS;
    uint64_t page_va = va & ~PAGE_MASK;
    int table = hv_tlb_table(cpu, el);
    uint32_t slot = (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
    HvTlbEntry *e = hv_tlb_ent(cpu, slot, table);
    if (cpu->pc_state) cpu->pc_state->tlb_attr[hv_tlb_code(slot, table)] = w->attr;
    if (!((page_va >> 55) & 1)) {
        if (cpu->nuser_fills < HV_USER_FILLS) cpu->user_fills[cpu->nuser_fills] = hv_tlb_code(slot, table);
        if (cpu->nuser_fills <= HV_USER_FILLS) cpu->nuser_fills++;
    } else {
        if (cpu->nkernel_fills < HV_KERNEL_FILLS) cpu->kernel_fills[cpu->nkernel_fills] = hv_tlb_code(slot, table);
        if (cpu->nkernel_fills <= HV_KERNEL_FILLS) cpu->nkernel_fills++;
    }
    e->addend = (int64_t)((uint64_t)(uintptr_t)(ram->host + (page_pa - ram->pa)) - page_va);
    e->read_tag = w->r ? page_va - HV_TLB_ADJ : HV_TLB_INVALID;
    /* Writes to ROM or to pages we translated from take the slow path; a code page's write tag is
       HV_TLB_WRITE_CODE, which still maps the page for C paths and fails the inline write check. */
    int code = __atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED);
    e->write_tag = !w->w || ram->readonly ? HV_TLB_INVALID
                 : code ? (e->read_tag != HV_TLB_INVALID ? HV_TLB_WRITE_CODE : HV_TLB_INVALID)
                 : page_va - HV_TLB_ADJ;
    /* A watched page takes the slow path for every write. */
    if (cpu->m->watch_va && (cpu->m->watch_va & ~PAGE_MASK & 0x00ffffffffffffffull) == (page_va & 0x00ffffffffffffffull))
        e->write_tag = HV_TLB_INVALID;
    if (cpu->m->watch_pa && (cpu->m->watch_pa & ~PAGE_MASK) == page_pa) e->write_tag = HV_TLB_INVALID;
    /* The code-page store island reads the entry's tag first and the page's word pair after: the
       pair is in place before the tag's release store, so an island that accepts the tag cannot
       read a stale pair. */
    if (e->write_tag == HV_TLB_WRITE_CODE) {
        if (cpu->pc_state) cpu->pc_state->tlb_smc[hv_tlb_code(slot, table)] = &ram->smc[pg];
        __atomic_store_n(&e->write_tag, HV_TLB_WRITE_CODE, __ATOMIC_RELEASE);
    }
    e->exec_tag = w->x ? hv_exec_key(page_va, e->addend) : HV_TLB_INVALID;
    if (e->write_tag != HV_TLB_INVALID && e->write_tag != HV_TLB_WRITE_CODE) write_guard(cpu, ram, pg, hv_tlb_code(slot, table), e);
}

/* Walks that may fill the TLB are bracketed by the CPU's walk_seq (odd while
   one runs), so another CPU's TLBI can drop entries here itself and know no
   fill from an old page table raced it (hv_tlbi_drop_remote_va).
   Each walk logs the page it may fill first (walk_page), so a TLBI of another page need not count it as a race.
   HV_WALK_ANY: a process switch, which saves and restores many entries and the stashes. */
#define HV_WALK_ANY (~0ull)
#define WALK_LOG 8
#define WALK_PAGE_BITS 0x00ffffffffffc000ull /* by the low 56 bits, as drops compare tagged addresses */

static void walk_begin(HvCpu *cpu, uint64_t va) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    /* Brackets nest (a lookup inside another's window would open one): only the outermost one
       logs a page and moves walk_seq. The page logged is the outermost walk's, which is the one a
       remote drop must not race; inner walks fill the same page by construction of their callers. */
    if (p->walk_depth++) return;
    uint32_t k = p->walk_seq >> 1; /* only this CPU moves it */
    /* The entry is walk k - WALK_LOG's too: a reader that sees it rewritten must also see walk_seq at 2k or past it.
       A release store (walks_elsewhere's acquire fence pairs with it; walk_end's release does not order a later store). */
    __atomic_store_n(&p->walk_page[k & (WALK_LOG - 1)], va == HV_WALK_ANY ? HV_WALK_ANY : va & WALK_PAGE_BITS, __ATOMIC_RELEASE);
    __atomic_add_fetch(&p->walk_seq, 1, __ATOMIC_SEQ_CST); /* after the log entry, as its release */
}

static void walk_end(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    if (!p || --p->walk_depth) return;
    __atomic_add_fetch(&p->walk_seq, 1, __ATOMIC_RELEASE);
}

/* The TLB-miss paths' one window: the lookup and, when it mapped, the fill. The window has to
   span the fill: a remote TLBI (hv_tlbi_drop_remote_va) reads walk_seq to know no fill from the
   old tables raced its drop, and the fill's install is what that is about — a window that closed
   between the walk and the fill would let a stale install survive the drop. The windows nest
   (walk_depth), so no walk is bracketed twice. A walk-cache hit is the commonest path here
   (macOS 27's TLB misses run through it): it no longer scans the device-TLB entries first, and
   wc_key computes its address/space/tag once for the whole lookup and fill. */
static void walk_fill(HvCpu *cpu, uint64_t va, HvAccess acc, int el, HvWalk *out) {
    WcKey k;
    if (wc_key(cpu, va, acc, &k)) {
        const HvWalkCacheEntry *e = wc_find_key(cpu, &k);
        if (e) {
            if (cpu->m->stats_interval) hv_cpu_stats(cpu)->wc_hits++;
            walk_begin(cpu, va);
            wc_hit(cpu, e, k.eva, acc, el, out);
            if (wc_check_on()) wc_check_hit(cpu, va, acc, el, out);
            tlb_fill(cpu, va, el, out);
            walk_end(cpu);
            return;
        }
        if (dtlb_lookup(cpu, va, acc, el, out)) return;
        if (cpu->m->stats_interval) hv_cpu_stats(cpu)->wc_misses++;
        walk_begin(cpu, va);
        walk_page_tables(cpu, va, acc, el, out);
        if (!out->fsc) {
            wc_insert(cpu, va, acc, out);
            tlb_fill(cpu, va, el, out);
            if (cpu->m && !ram_of(cpu->m, out->pa)) dtlb_insert(cpu, va, acc, out);
        }
        walk_end(cpu);
        return;
    }
    if (dtlb_lookup(cpu, va, acc, el, out)) return;
    walk_begin(cpu, va);
    walk_page_tables(cpu, va, acc, el, out);
    if (!out->fsc) {
        tlb_fill(cpu, va, el, out);
        if (cpu->m && !ram_of(cpu->m, out->pa)) dtlb_insert(cpu, va, acc, out);
    }
    walk_end(cpu);
}

static HvRam *ram_of_host(HvMachine *m, const uint8_t *host);

uint32_t hv_mmu_access(HvCpu *cpu, uint64_t va, HvAccess acc, int el, uint64_t *pa) {
    /* The TLB entry first, as translated code trusts it: slow paths that are slow for another reason (a page's
       last bytes, the access kind) need no walk (macOS 27: 100-250K a second). */
    if (acc != HV_ACC_EXEC && cpu->m) {
        const HvTlbEntry *e = hv_tlb_ent(cpu, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, el));
        if (acc == HV_ACC_WRITE && hv_tlb_write_code_for(e, va)) {
            /* A code page's writable mapping: the write still takes the slow path (the inline check
               cannot trust this tag), but its address needs no walk while the page is still code. */
            const uint8_t *host = (const uint8_t *)(uintptr_t)(va + (uint64_t)e->addend);
            HvRam *ram = ram_of_host(cpu->m, host);
            if (ram && !ram->readonly) {
                uint64_t pg = (uint64_t)(host - ram->host) >> HV_TLB_PAGE_BITS;
                if (__atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED)) {
                    *pa = ram->pa + (uint64_t)(host - ram->host);
                    return 0;
                }
            }
            /* The code is gone: fall through to a walk, whose fill restores an ordinary write tag. */
        } else {
            uint64_t tag = acc == HV_ACC_WRITE ? e->write_tag : e->read_tag;
            if (tag != HV_TLB_INVALID && tag != HV_TLB_WRITE_CODE && tag + HV_TLB_ADJ == (va & ~(uint64_t)PAGE_MASK)) {
                const uint8_t *host = (const uint8_t *)(uintptr_t)(va + (uint64_t)e->addend);
                HvRam *ram = ram_of_host(cpu->m, host);
                if (ram) {
                    *pa = ram->pa + (uint64_t)(host - ram->host);
                    return 0;
                }
            }
        }
    }
    HvWalk w;
    walk_fill(cpu, va, acc, el, &w);
    if (w.fsc) return w.fsc;
    *pa = w.pa;
    return 0;
}

/* HV_WALK_LOG: whether target's walks that ran (or were running) while walk_seq went from s1 to s2 all filled pages
   outside the npages from va, so none can have refilled one of them from the old page tables. By its log of the last
   WALK_LOG walks (a process switch counts as every page). Without the knob, only "no walk at all" passes. */
static int walks_elsewhere(HvCpu *target, uint32_t s1, uint32_t s2, uint64_t va, uint64_t npages) {
    if (s1 == s2 && !(s1 & 1)) return 1;
    if (!hv_knob[HV_K_WALKLOG]) return 0;
    HvPerCpu *p = target->pc_state;
    uint32_t k1 = s1 >> 1, k2 = (s2 + 1) >> 1; /* walks k1 .. k2 - 1 */
    if (k2 - k1 > WALK_LOG) return 0;
    uint64_t lo = va & WALK_PAGE_BITS, span = npages << HV_TLB_PAGE_BITS;
    for (uint32_t k = k1; k != k2; k++) {
        uint64_t pg = __atomic_load_n(&p->walk_page[k & (WALK_LOG - 1)], __ATOMIC_RELAXED);
        if (pg == HV_WALK_ANY || ((pg - lo) & 0x00ffffffffffffffull) < span) return 0;
    }
    /* and no later walk wrote over an entry while it was read: walk k1 + WALK_LOG writes k1's entry once walk_seq is
       2 (k1 + WALK_LOG), before it goes odd */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t s3 = __atomic_load_n(&p->walk_seq, __ATOMIC_SEQ_CST);
    if ((s3 >> 1) - k1 >= WALK_LOG) return 0;
    if (target->m->stats_interval) target->m->stats.race_other_page++;
    return 1;
}

static int ijc_fills_elsewhere(HvCpu *target, uint32_t c1, uint32_t c2, uint64_t va, uint64_t npages) {
    if (c1 == c2 && !(c1 & 1)) return 1;
    if (!hv_knob[HV_K_WALKLOG]) return 0;
    HvPerCpu *p = target->pc_state;
    uint32_t k1 = c1 >> 1, k2 = (c2 + 1) >> 1; /* fills k1 .. k2 - 1 */
    if (k2 - k1 > WALK_LOG) return 0;
    uint64_t lo = va & WALK_PAGE_BITS, span = npages << HV_TLB_PAGE_BITS;
    const uint64_t page_sz = 1ull << HV_TLB_PAGE_BITS;
    for (uint32_t k = k1; k != k2; k++) {
        uint64_t pg = __atomic_load_n(&p->ijc_va[k & (WALK_LOG - 1)], __ATOMIC_RELAXED) & WALK_PAGE_BITS;
        if (((pg - lo) & 0x00ffffffffffffffull) < span ||
            (((pg + page_sz) - lo) & 0x00ffffffffffffffull) < span)
            return 0;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint32_t c3 = __atomic_load_n(&p->ijc_seq, __ATOMIC_SEQ_CST);
    if ((c3 >> 1) - k1 >= WALK_LOG) return 0;
    return 1;
}

int hv_tlbi_drop_remote_va(HvCpu *target, uint64_t va, int asid) {
    HvPerCpu *p = target->pc_state;
    uint32_t s1 = __atomic_load_n(&p->walk_seq, __ATOMIC_SEQ_CST);
    /* mid-walk: it may be about to fill from the old table, unless the walk is of another page (and not a switch's) */
    if ((s1 & 1) && !walks_elsewhere(target, s1, s1, va, 1)) { if (target->m->stats_interval) target->m->stats.race_kind[0]++; return 0; }
    uint32_t c1 = __atomic_load_n(&p->ijc_seq, __ATOMIC_SEQ_CST);
    if ((c1 & 1) && !ijc_fills_elsewhere(target, c1, c1, va, 1)) { if (target->m->stats_interval) target->m->stats.race_kind[1]++; return 0; } /* caching a block it may have looked up through the old mapping */
    if (!((va >> 55) & 1)) stash_drop_va(p, va, asid);
    int el1_code = page_el1_code(target, va);
    /* Its walk of the page goes too, inside this window: a fill of it that raced the drop is what
       walk_seq is read for below. */
    wc_drop_page(target, va);
    uint32_t idx = (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1);
    int fetched = 0; /* the target may be running code from the page: it must leave and look again */
    for (int t = 0; t < 3; t++) { /* the slot whatever its tag byte, as hv_tlb_flush_va_asid does */
        HvTlbEntry *e = hv_tlb_ent(target, idx, t);
        uint64_t r = __atomic_load_n(&e->read_tag, __ATOMIC_RELAXED);
        uint64_t w = __atomic_load_n(&e->write_tag, __ATOMIC_RELAXED);
        uint64_t x = __atomic_load_n(&e->exec_tag, __ATOMIC_RELAXED);
        if (x != HV_TLB_INVALID && ((hv_exec_key(x, e->addend) ^ va) & 0x00ffffffffffc000ull) == 0) fetched = 1;
        /* Only write the tags that are set: most single-page TLBIs name a page this CPU
           has not filled, and a store would dirty its TLB line for nothing. */
        if (r != HV_TLB_INVALID) __atomic_store_n(&e->read_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
        if (w != HV_TLB_INVALID) __atomic_store_n(&e->write_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
        if (x != HV_TLB_INVALID) __atomic_store_n(&e->exec_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    /* Its cached branch targets in the page too: a cache fill checks the TLB
       entry first (hv_ijc_fill_checked), so one after this sees it gone, and one
       during it changed ijc_seq. */
    if (!ijc_drop_va(target, va, asid, 1)) return -1; /* only target can do it: no use trying again */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int ok = walks_elsewhere(target, s1, __atomic_load_n(&p->walk_seq, __ATOMIC_SEQ_CST), va, 1) && /* no fill of it in between */
             ijc_fills_elsewhere(target, c1, __atomic_load_n(&p->ijc_seq, __ATOMIC_SEQ_CST), va, 1);
    if (!ok) {
        if (target->m->stats_interval) target->m->stats.race_kind[2]++;
        return 0;
    }
    if (el1_code && !ret_new_remote(target, 1)) return -1;
    if (!((va >> 55) & 1) && !ret_user_drop_remote(target, asid)) return -1;
    if (fetched) hv_cpu_kick(target);
    return 1;
}

/* hv_tlbi_drop_remote_va for npages pages from va at once (big range TLBIs, HV_RANGE_DROP): one pass over the
   stashes instead of one per page, then each page's TLB slots and cached branch targets, all inside one
   walk_seq/ijc_seq window. Same answers: 1 done, 0 raced (try again), -1 only the target can do it. */
static void stash_drop_range(HvPerCpu *p, uint64_t va, uint64_t npages, int asid);

int hv_tlbi_drop_remote_range(HvCpu *target, uint64_t va, uint64_t npages, int asid) {
    HvPerCpu *p = target->pc_state;
    uint32_t s1 = __atomic_load_n(&p->walk_seq, __ATOMIC_SEQ_CST);
    if ((s1 & 1) && !walks_elsewhere(target, s1, s1, va, npages)) { if (target->m->stats_interval) target->m->stats.race_kind[0]++; return 0; }
    uint32_t c1 = __atomic_load_n(&p->ijc_seq, __ATOMIC_SEQ_CST);
    if ((c1 & 1) && !ijc_fills_elsewhere(target, c1, c1, va, npages)) { if (target->m->stats_interval) target->m->stats.race_kind[1]++; return 0; }
    if (!((va >> 55) & 1)) stash_drop_range(p, va, npages, asid);
    wc_drop_range(target, va, npages << HV_TLB_PAGE_BITS, (int)((va >> 55) & 1));
    int fetched = 0, el1_code = 0;
    uint64_t span = npages << HV_TLB_PAGE_BITS;
    for (uint64_t i = 0; i < npages && i < HV_TLB_SIZE; i++) { /* past HV_TLB_SIZE pages the slots come round again */
        uint32_t idx = (uint32_t)((va >> HV_TLB_PAGE_BITS) + i) & (HV_TLB_SIZE - 1);
        for (int t = 0; t < 3; t++) {
            HvTlbEntry *e = hv_tlb_ent(target, idx, t);
            uint64_t r = __atomic_load_n(&e->read_tag, __ATOMIC_RELAXED);
            uint64_t w = __atomic_load_n(&e->write_tag, __ATOMIC_RELAXED);
            uint64_t x = __atomic_load_n(&e->exec_tag, __ATOMIC_RELAXED);
            /* the slot whatever its tag, as for one page; fetched if it holds code from the range */
            if (x != HV_TLB_INVALID) {
                uint64_t off = ((hv_exec_key(x, e->addend) & 0x00ffffffffffc000ull) - (va & 0x00ffffffffffc000ull)) & 0x00ffffffffffffffull;
                if (off < span) {
                    fetched = 1;
                    if (t >= 1) el1_code = 1;
                }
            }
            if (r != HV_TLB_INVALID) __atomic_store_n(&e->read_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
            if (w != HV_TLB_INVALID) __atomic_store_n(&e->write_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
            if (x != HV_TLB_INVALID) __atomic_store_n(&e->exec_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
        }
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    for (uint64_t i = 0; i < npages; i++)
        if (!ijc_drop_va(target, va + (i << HV_TLB_PAGE_BITS), asid, 1)) return -1;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    int ok = walks_elsewhere(target, s1, __atomic_load_n(&p->walk_seq, __ATOMIC_SEQ_CST), va, npages) &&
             ijc_fills_elsewhere(target, c1, __atomic_load_n(&p->ijc_seq, __ATOMIC_SEQ_CST), va, npages);
    if (!ok) {
        if (target->m->stats_interval) target->m->stats.race_kind[2]++;
        return 0;
    }
    if (el1_code && !ret_new_remote(target, 1)) return -1;
    if (!((va >> 55) & 1) && !ret_user_drop_remote(target, asid)) return -1;
    if (fetched) hv_cpu_kick(target);
    return 1;
}

const uint32_t *hv_mmu_fetch(HvCpu *cpu, uint64_t va, uint64_t *pa, uint32_t *avail) {
    if (va & 3) {
        hv_raise_sync(cpu, HV_EC_PC_ALIGN, 0, va, va);
        return NULL;
    }
    HvTlbEntry *t = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, cpu->el));
    if (t->exec_tag == hv_exec_key(va & ~PAGE_MASK, t->addend)) {
        uint8_t *host = (uint8_t *)(uintptr_t)(va + t->addend);
        for (int i = 0; i < cpu->m->nram; i++) {
            HvRam *r = &cpu->m->ram[i];
            if ((uint64_t)(host - r->host) < r->size) {
                *pa = r->pa + (uint64_t)(host - r->host);
                *avail = (uint32_t)(((1ull << HV_TLB_PAGE_BITS) - (va & PAGE_MASK)) / 4);
                return (const uint32_t *)host;
            }
        }
    }
    HvWalk w;
    hv_cpu_stats(cpu)->fetch_walks++;
    walk_fill(cpu, va, HV_ACC_EXEC, cpu->el, &w);
    if (w.fsc) {
        hv_raise_abort(cpu, 1, va, w.fsc, 0, w.s1ptw, va);
        return NULL;
    }
    uint64_t chunk = w.block_size < (1ull << HV_TLB_PAGE_BITS) ? w.block_size : 1ull << HV_TLB_PAGE_BITS;
    uint64_t left = chunk - (va & (chunk - 1));
    const uint32_t *p = hv_phys_ptr(cpu->m, w.pa, 4);
    if (!p) {
        hv_raise_abort(cpu, 1, va, HV_FSC_EXTERNAL, 0, 0, va);
        return NULL;
    }
    HvRam *ram = hv_ram_lookup(cpu->m, w.pa);
    uint64_t ram_left = ram->size - (w.pa - ram->pa);
    if (left > ram_left) left = ram_left;
    *pa = w.pa;
    *avail = (uint32_t)(left / 4);
    return p;
}

/* A TLB miss in translated code, before the full helper: walk and fill, and
   say whether the fast path will now succeed (0) or the helper must do the
   access (a fault, device memory, a write to a code page, an access that
   crosses into the next page). Called by hv_helper_thunk with the guest's SIMD
   registers live, so nothing here may use them (see read_desc). flags: bit 0
   write, bits 2..1 the TLB table (0 EL0 or unprivileged, 1 EL1, 2 EL1 with
   PAN), bits 5..3 log2(bytes). */
int hv_tlb_refill(HvCpu *cpu, uint64_t va, uint32_t flags) {
    int write = flags & 1, table = (flags >> 1) & 3;
    uint32_t bytes = 1u << ((flags >> 3) & 7);
    int el = table ? 1 : 0;
    uint64_t off = va & PAGE_MASK;
    if (off + bytes > PAGE_MASK + 1) { /* crosses into the next page: the helper */
        if (cpu->m->stats_interval) {
            hv_cpu_stats(cpu)->refills++;
            hv_cpu_stats(cpu)->refill_failed++;
        }
        return 1;
    }
    HvTlbEntry *e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    /* A code page's sentinel already says the page is mapped writable: the inline check can never
       accept the tag, so hand it to the helper without a walk (hv_mmu_access uses the mapping). */
    if (write && hv_tlb_write_code_for(e, va)) {
        if (cpu->m->stats_interval) {
            hv_cpu_stats(cpu)->refills++;
            hv_cpu_stats(cpu)->refill_failed++;
        }
        return 1;
    }
    /* The entry already maps this page for this access: the inline check did not fail for a missing
       mapping, so it failed for something a refill cannot change (an atomic's alignment, say). Hand
       it to the helper before walking; returning 0 would send the retry back to the same failing
       check for ever. */
    uint64_t have = write ? e->write_tag : e->read_tag;
    if (have != HV_TLB_INVALID && have != HV_TLB_WRITE_CODE && have + HV_TLB_ADJ == (va & ~(uint64_t)PAGE_MASK)) {
        if (cpu->m->stats_interval) {
            hv_cpu_stats(cpu)->refills++;
            hv_cpu_stats(cpu)->refill_failed++;
        }
        return 1;
    }
    HvWalk w;
    walk_fill(cpu, va, write ? HV_ACC_WRITE : HV_ACC_READ, el, &w);
    if (w.fsc) {
        if (cpu->m->stats_interval) {
            hv_cpu_stats(cpu)->refills++;
            hv_cpu_stats(cpu)->refill_failed++;
        }
        return 1;
    }
    /* walk_fill filled this same slot and table. */
    uint64_t tag = write ? e->write_tag : e->read_tag;
    int failed = !(tag != HV_TLB_INVALID && tag != HV_TLB_WRITE_CODE && tag + HV_TLB_ADJ == (va & ~(uint64_t)PAGE_MASK));
    if (cpu->m->stats_interval) {
        hv_cpu_stats(cpu)->refills++;
        if (failed) hv_cpu_stats(cpu)->refill_failed++;
    }
    return failed ? 1 : 0;
}

/* A simple GPR load from a device whose read is marked SIMD-safe (HvMmio.fast_read), completed from
   the TLB-miss slow path without saving the guest's SIMD state or taking the full helper: the
   commonest hot device poll (a status register read in a loop) used to save and restore all 32 Q
   registers, x2-x29 and the links just to fetch one word from a struct. Called by hv_memslow_thunk
   after hv_tlb_refill could not fill the TLB (this is a device page): 0 when the load is done and
   its value is in cpu->x[rt] (the thunk's restore reloads it), 1 to let the helper emulate it.
   Only unsigned-offset and unscaled-offset single GPR loads of 1/2/4/8 bytes, into a register the
   thunk reloads (x0-x18, x28, x30 or XZR), are taken; stores and everything else go to the helper. */
int hv_mem_fast_device(HvCpu *cpu, uint64_t va, uint32_t rflags, uint32_t insn, uint64_t pc) {
    if (rflags & 1) return 1; /* a store: can raise an interrupt or start DMA */
    if (insn & (1u << 26)) return 1; /* SIMD&FP register */
    if ((insn & 0x3f000000u) != 0x39000000u && (insn & 0x3f200c00u) != 0x38000000u) return 1; /* not single unsigned/unscaled offset */
    uint32_t size = insn >> 30, opc = (insn >> 22) & 3;
    int rt = insn & 31;
    if (opc == 0) return 1; /* store */
    if ((opc == 2 && size == 3) || (opc == 3 && size >= 2)) return 1; /* PRFM/unallocated: decode's own refusals */
    /* x19-x27 and x29 stay in host registers across the call; the thunk does not reload them. */
    if ((rt >= 19 && rt <= 27) || rt == 29) return 1;
    uint32_t bytes = 1u << size;
    uint32_t table = (rflags >> 1) & 3u;
    if (((rflags >> 3) & 7u) != size || table > 2) return 1;
    int el = table ? 1 : 0;
    uint64_t pa;
    if (hv_mmu_access(cpu, va, HV_ACC_READ, el, &pa)) return 1; /* fault: the helper raises it */
    HvMachine *m = cpu->m;
    HvMmio *d = hv_mmio_lookup(m, pa);
    if (!d || !d->fast_read) return 1;
    uint64_t raw = 0;
    if (!d->fast_read(d->opaque, pa - d->pa, bytes, &raw)) return 1;
    uint64_t v;
    int bits = 8 << size;
    if (opc == 1) v = bits == 64 ? raw : raw & ((1ull << bits) - 1);
    else {
        int64_t sv = (int64_t)(raw << (64 - bits)) >> (64 - bits);
        v = opc == 2 ? (uint64_t)sv : (uint32_t)(int32_t)sv; /* LDRSW: 64-bit; LDRSB/LDRSH Wt: 32-bit, zero-extended */
    }
    if (rt != 31) cpu->x[rt] = v;
    m->access_pc = pc;
    if (m->stats_interval) {
        hv_cpu_stats(cpu)->slow_why[0]++;  /* MMIO, as the helper path counts it */
        hv_cpu_stats(cpu)->slow_kind[0]++; /* HV_MEM_SINGLE */
    }
    return 0;
}

/* A grouped access's whole-range TLB miss: fill the page for va and say whether the group's
   exact check now passes. params: bits 0..11 length-1, bits 12..13 TLB table, bit 14 store.
   Called from hv_helper_entry, so no SIMD/libc. A range crossing a page, a fault, or a mapping
   whose tags the hot check cannot use returns 1: the caller leaves for a plain block. */
int hv_tlb_group_refill(HvCpu *cpu, uint64_t va, uint32_t params) {
    uint32_t len = (params & 0xfffu) + 1u;
    uint32_t table = (params >> 12) & 3u;
    int write = (int)((params >> 14) & 1u);
    uint64_t off = va & PAGE_MASK;
    if (table > 2 || off + len > PAGE_MASK + 1) return 1;
    int el = table ? 1 : 0;
    HvTlbEntry *e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    /* As hv_tlb_refill: a store group to a code page never passes the hot check on the sentinel,
       so leave for the plain block without walking. */
    if (write && hv_tlb_write_code_for(e, va)) {
        if (cpu->m->stats_interval) hv_cpu_stats(cpu)->refills++;
        return 1;
    }
    /* Already mapped for this access: the hot range check failed for something else, so a retry
       would fail the same way (as hv_tlb_refill). */
    uint64_t have = write ? e->write_tag : e->read_tag;
    if (have != HV_TLB_INVALID && have != HV_TLB_WRITE_CODE && have + HV_TLB_ADJ == (va & ~(uint64_t)PAGE_MASK)) {
        if (cpu->m->stats_interval) hv_cpu_stats(cpu)->refills++;
        return 1;
    }
    HvWalk w;
    walk_fill(cpu, va, write ? HV_ACC_WRITE : HV_ACC_READ, el, &w);
    if (w.fsc) return 1;
    e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    uint64_t tag = write ? e->write_tag : e->read_tag;
    if (cpu->m->stats_interval) hv_cpu_stats(cpu)->refills++;
    return tag != HV_TLB_INVALID && tag != HV_TLB_WRITE_CODE && tag + HV_TLB_ADJ == (va & ~(uint64_t)PAGE_MASK) ? 0 : 1;
}

/* Put block b in this CPU's indirect-branch cache under its VA (b->va must be in
   the half its flags say: kernel blocks, kernel VAs). */
void hv_ijc_fill(HvCpu *cpu, HvBlock *b) {
    HvMachine *m = cpu->m;
    HvPerCpu *pcs = cpu->pc_state;
    int kernel = b->flags & HV_BLOCK_EL1;
    uint64_t *t = pcs->ijc + (size_t)(b->flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
    uint64_t salt = cpu->ijc_salt[kernel];
    uint64_t tag = b->va ^ salt;
    uint64_t code = (uint64_t)(uintptr_t)b->code;
    uint64_t *set = hv_ijc_set_ptr(t, tag);
    /* The newest target is way 0, the one translated code checks inline; the rest sit behind
       it in the ways the shared thunk scans. A target already in the set moves back to way 0
       with its code refreshed instead of being inserted twice; else the older ways shift down
       and way 7 (the oldest) goes. Eight ways keep a set of colliding targets (the boot27
       benchmark's 8, a jump table's, a busy call site's) that two ways evicted on every
       lookup. */
    int dup = -1;
    for (int w = 0; w < HV_IJC_WAYS; w++)
        if (set[2 * w] == tag) {
            dup = w;
            break;
        }
    if (dup == 0) {
        set[1] = code;
    } else if (dup > 0) {
        uint64_t t0 = set[0], c0 = set[1];
        set[0] = tag, set[1] = code;
        set[2 * dup] = t0, set[2 * dup + 1] = c0;
    } else {
        for (int w = HV_IJC_WAYS - 1; w > 0; w--) {
            set[2 * w] = set[2 * w - 2];
            set[2 * w + 1] = set[2 * w - 1];
        }
        set[0] = tag, set[1] = code;
    }
    pcs->ijc_tables_used |= 1u << (b->flags & (HV_IJC_TABLES - 1));
    {   /* the page's hint: which piece has a target now */
        uint64_t key = ((b->va & ~(uint64_t)PAGE_MASK) ^ cpu->ijc_salt[kernel]) | 1, bit = 1ull << ((b->va >> 8) & 63);
        __typeof__(pcs->ijc_hint[0][0]) *h = &pcs->ijc_hint[kernel][hint_slot(key)];
        if (h->key == key) h->bits |= bit;
        else if (!h->key) h->bits = bit, __atomic_store_n(&h->key, key, __ATOMIC_RELEASE);
        else if (h->key != ~0ull) h->bits = ~0ull, __atomic_store_n(&h->key, ~0ull, __ATOMIC_RELEASE);
    }
    /* The filters below are per page: the next fill is mostly in the same one. */
    uint64_t pkey = (b->va & ~(uint64_t)PAGE_MASK) ^ cpu->ijc_salt[kernel] ^ 1;
    if (pcs->last_fill[kernel] == pkey) return;
    if (!kernel) {
        hv_ucode_add(cpu, b->va);
        uint32_t h = (uint32_t)(b->va >> HV_TLB_PAGE_BITS) & 0xffff;
        pcs->ijc_pages[0][h >> 6] |= 1ull << (h & 63);
        uint32_t ch = (uint32_t)(b->va >> 25) & 255, cid = (uint32_t)(cpu->ijc_salt[0] >> 48); /* the id after any reset in ucode_add */
        pcs->cid_chunks[cid][ch >> 6] |= 1ull << (ch & 63);
    } else if (!((b->va >> 55) & 1)) { /* EL1 at a low VA (iBootStage1/2): tracked so low-VA drops clear its half too */
        uint32_t h = (uint32_t)(b->va >> HV_TLB_PAGE_BITS) & 0xffff;
        pcs->ijc_pages[1][h >> 6] |= 1ull << (h & 63);
        pcs->low_el1 = 1;
    }
    uint32_t k = hv_ijc_key(b->va, cpu->ijc_salt[kernel]);
    if (!(pcs->ijc_keyed[k >> 6] >> (k & 63) & 1)) {
        pcs->ijc_keyed[k >> 6] |= 1ull << (k & 63);
        if (++pcs->ijc_keyed_count > (1u << 17)) { /* an eighth full: start the cache and the filter over */
            m->stats.reset_why[6]++;
            hv_ijc_reset(cpu, 0);
            hv_ijc_reset(cpu, 1);
            memset(pcs->ijc_keyed, 0, sizeof pcs->ijc_keyed);
            pcs->ijc_keyed_count = 0;
        }
    }
    pcs->last_fill[kernel] = (b->va & ~(uint64_t)PAGE_MASK) ^ cpu->ijc_salt[kernel] ^ 1; /* the salt after any reset above */
}

/* An indirect-branch cache miss in translated code, before the dispatcher: if
   the target's block already exists (found through this CPU's TLB and the
   block hash), cache it and return its code for the thunk to jump to; else 0
   and the dispatcher does it. Called by hv_ijc_thunk with the guest's SIMD
   registers live (see read_desc), so nothing that could reach libc runs: a
   fill that would reset the cache's filters goes to the dispatcher instead.
   flags: the block flags the branch was translated under (the target's too). */
/* Does this CPU's TLB (the table for flags) map b's page where b came from? */
static int tlb_maps_block(HvCpu *cpu, const HvBlock *b) {
    int table = !(b->flags & HV_BLOCK_EL1) ? 0 : (b->flags & HV_BLOCK_PAN) ? 2 : 1;
    const HvTlbEntry *e = hv_tlb_ent(cpu, (b->va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    uint64_t page_va = b->va & ~(uint64_t)PAGE_MASK, page_pa = b->pa & ~(uint64_t)PAGE_MASK;
    return __atomic_load_n(&e->exec_tag, __ATOMIC_RELAXED) == hv_exec_key(page_va, e->addend) &&
           (uint64_t)e->addend == (uint64_t)(uintptr_t)(b->ram->host + (page_pa - b->ram->pa)) - page_va;
}

/* The dispatcher caching a block it found for va: only while the TLB still
   says va is there, inside ijc_seq, so another CPU's TLBI can drop this CPU's
   cached targets itself (hv_tlbi_drop_remote_va). */
/* Note on b's physical page the VA page it is cached under (the page's code changing then drops just those targets,
   hv_invalidate_code), then check b is still current. Both read-modify-writes and the load are sequentially
   consistent, against the generation bump and the note's exchange there: either the change sees this note, or this
   sees the new generation and caches nothing. */
static int ijc_note_page(const HvBlock *b) {
    HvRam *r = b->ram;
    if (!r || !r->ijc_va) return 1;
    uint64_t pg = (b->pa - r->pa) >> HV_TLB_PAGE_BITS, v = (b->va & ~(uint64_t)PAGE_MASK) | 2;
    uint64_t *slot = &r->ijc_va[pg];
    uint64_t old = __atomic_load_n(slot, __ATOMIC_RELAXED);
    /* Noted already (v, or ~0): what this read saw is what the next change's exchange sees first, so that change
       drops this target too (its request reaches this CPU after the fill). Else noted here, in the order. */
    while (old != v && old != ~0ull)
        if (__atomic_compare_exchange_n(slot, &old, old ? ~0ull : v, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) break;
    return __atomic_load_n(&r->page_gen[pg], __ATOMIC_SEQ_CST) == b->gen;
}

void hv_ijc_drop_code_page(HvCpu *cpu, uint64_t v) {
    ret_user_drop_all_local(cpu);
    ret_new(cpu, 1);
    if (v == 1 || !cpu->pc_state) return;
    uint64_t page = v & ~(uint64_t)PAGE_MASK;
    int kernel = (page >> 55) & 1;
    if (kernel) {
        ijc_clear_page(cpu, page, 1, cpu->ijc_salt[1], 1);
        return;
    }
    /* A low-VA page can hold EL1 blocks too (iBootStage1/2): drop their cached targets from the kernel half. */
    if (cpu->pc_state->low_el1) {
        uint32_t h = (uint32_t)(page >> HV_TLB_PAGE_BITS) & 0xffff;
        if (cpu->pc_state->ijc_pages[1][h >> 6] >> (h & 63) & 1)
            ijc_clear_page(cpu, page, 1, cpu->ijc_salt[1], 1);
    }
    if (current_asid(cpu) < 0) {
        ijc_clear_page(cpu, page, 0, cpu->ijc_salt[0], 1);
        return;
    }
    if (cpu->nasid_log > HV_ASID_LOG) { /* the ids given out are not all known: start the user half over */
        hv_ijc_reset(cpu, 0);
        return;
    }
    /* Every live process id that cached a target in the page (the (id, page) set says which). */
    for (uint32_t k = 0; k < cpu->nasid_log; k++) {
        uint32_t cid = cpu->asid_cid[cpu->asid_log[k]];
        if (cid && ucode_has(cpu->pc_state, cid, page)) ijc_clear_page(cpu, page, 0, (uint64_t)cid << 48, 1);
    }
}

int hv_ijc_fill_checked(HvCpu *cpu, HvBlock *b) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) {
        hv_ijc_fill(cpu, b);
        return 1;
    }
    if (!ijc_note_page(b)) return 0;
    uint32_t ik = __atomic_load_n(&p->ijc_seq, __ATOMIC_RELAXED) >> 1;
    __atomic_store_n(&p->ijc_va[ik & (WALK_LOG - 1)], b->va & ~(uint64_t)PAGE_MASK, __ATOMIC_RELEASE);
    __atomic_add_fetch(&p->ijc_seq, 1, __ATOMIC_SEQ_CST);
    int ok = tlb_maps_block(cpu, b);
    if (ok) hv_ijc_fill(cpu, b);
    __atomic_add_fetch(&p->ijc_seq, 1, __ATOMIC_RELEASE);
    return ok;
}

static void *ijc_resolve(HvCpu *cpu, uint64_t va, uint32_t flags, int raw);

void *hv_ijc_resolve(HvCpu *cpu, uint64_t va, uint32_t flags, int raw) {
    return ijc_resolve(cpu, va, flags, raw);
}

static void *ijc_resolve(HvCpu *cpu, uint64_t va, uint32_t flags, int raw) {
    HvMachine *m = cpu->m;
    HvPerCpu *pcs = cpu->pc_state;
    int kernel = flags & HV_BLOCK_EL1;
#define FAIL(k) do { if (m->stats_interval) hv_cpu_stats(cpu)->light_fail[k]++; return 0; } while (0)
    /* Why the inline branch cache refused: said apart, so the stats tell whether
       the odd refusals are expected (a stop pc) or a bug (an EL mismatch would
       mean the flags the caller named disagree with the target it got). */
    if (!m->chain || va == m->stop_pc || va == m->stop_pc2) {
        if (m->stats_interval) hv_cpu_stats(cpu)->ijc_refuse[0]++;
        FAIL(0);
    }
    /* No VA-bit-55 EL check: iBootStage1/2 run EL1 at low VAs (0x700...), and the block lookup below is
       keyed by the flags (which carry the EL), so a low-VA EL1 target resolves exactly as any other does. */
    if (va & 3) {
        if (m->stats_interval) hv_cpu_stats(cpu)->ijc_refuse[2]++;
        FAIL(0);
    }
    if (pcs->ijc_keyed_count >= (1u << 17) || pcs->ucode_count + 1 >= (1u << HV_UCODE_BITS) / 2) FAIL(1);
    int table = !kernel ? 0 : (flags & HV_BLOCK_PAN) ? 2 : 1;
    HvTlbEntry *e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    if (e->exec_tag != hv_exec_key(va & ~(uint64_t)PAGE_MASK, e->addend)) {
        /* Not in the TLB (a process switch, or another page took the slot):
           walk for it here, as hv_tlb_refill does for data. A fault is for the
           dispatcher to take. */
        HvWalk w;
        walk_fill(cpu, va, HV_ACC_EXEC, kernel ? 1 : 0, &w);
        if (w.fsc || e->exec_tag != hv_exec_key(va & ~(uint64_t)PAGE_MASK, e->addend)) FAIL(2);
        if (m->stats_interval) hv_cpu_stats(cpu)->light_walks++;
    }
    const uint8_t *host = (const uint8_t *)(uintptr_t)(va + (uint64_t)e->addend);
    HvRam *ram = NULL;
    for (int i = 0; i < m->nram; i++)
        if ((uint64_t)(host - m->ram[i].host) < m->ram[i].size) ram = &m->ram[i];
    if (!ram) return 0;
    uint64_t pa = ram->pa + (uint64_t)(host - ram->host);
    uint32_t gen = __atomic_load_n(&ram->page_gen[(pa - ram->pa) >> HV_TLB_PAGE_BITS], __ATOMIC_ACQUIRE);
    /* This CPU's small cache in front of the block hash first (as the dispatcher's lookup). Its
       epoch is checked like there: an eviction unlinks the evicted segment's blocks from the hash
       and bumps jc_epoch, so a slot from before it can name a block whose code now belongs to
       another block (or lies in the middle of one) in the refilled segment. */
    uint32_t j = (uint32_t)((va >> 2) ^ (va >> 18) ^ ((uint64_t)flags << 13)) & ((1u << HV_JC_BITS) - 1);
    HvBlock *b = pcs->jc[j].va == va && pcs->jc[j].epoch == pcs->jc_epoch ? pcs->jc[j].b : NULL;
    if (!(b && b->pa == pa && b->flags == flags && b->gen == gen)) {
        b = hv_block_find(m, hv_block_hash(va, pa, flags), va, pa, flags, gen);
        if (!b) FAIL(3);
#undef FAIL
        /* The dispatcher's front-hit trusts this slot only while the TLB still holds the exec tag
           the block was entered under, so it has to be written here too (front_key is the
           dispatcher's, in dispatch.c; this is the same compare on the entry just walked). */
        pcs->jc[j].b = b;
        pcs->jc[j].key = e->exec_tag == hv_exec_key(va & ~(uint64_t)PAGE_MASK, e->addend) ? e->exec_tag : HV_TLB_INVALID;
        pcs->jc[j].epoch = pcs->jc_epoch;
        __atomic_store_n(&pcs->jc[j].va, va, __ATOMIC_RELAXED); /* last, as front_put writes it */
    }
    if (m->stats_interval) { /* what the fill replaces, as the dispatcher counts it */
        uint64_t *t = pcs->ijc + (size_t)(b->flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
        uint64_t tag = b->va ^ cpu->ijc_salt[kernel];
        uint64_t *set = hv_ijc_set_ptr(t, tag);
        uint64_t old = set[2 * (HV_IJC_WAYS - 1)];
        int k = !old ? 0 : (old >> 48) != (tag >> 48) ? 1 : 2;
        if (k == 1) {
            uint32_t c = (uint32_t)(old >> 48);
            if (!(kernel ? (c ^ 0xffff) == cpu->kernel_gen : cpu->asid_cid[cpu->cid_asid[c]] == c)) k = 3;
        }
        hv_cpu_stats(cpu)->light_kind[k]++;
        hv_cpu_stats(cpu)->ijc_light++;
        if (raw) hv_cpu_stats(cpu)->ijc_light_raw++;
        else hv_cpu_stats(cpu)->ijc_light_lookup++;
        if (!kernel) hv_cpu_stats(cpu)->light_region[(va - 0x180000000ull) < 0x100000000ull ? 0 : 1]++;
    }
    /* Cached only while the TLB still maps it, inside ijc_seq (see hv_ijc_fill_checked). */
    if (!hv_ijc_fill_checked(cpu, b)) return 0;
    hv_jit_use(&m->jit, b->code); /* entered without the dispatcher: the ring's eviction keeps the segment */
    return b->code;
}

/* ---- user TLB entries kept across process switches (HvTlbStash) ---- */

/* Forget the stashed entries of address space asid (-1: all). Other CPUs call
   this on the target's stashes too, between reading and rechecking its
   walk_seq: saves and restores run inside walk_begin/walk_end, so a TLBI that
   races one of them falls back to waiting for the target. */
static void stash_drop(HvPerCpu *p, int asid) {
    for (int i = 0; i < HV_STASHES; i++) {
        uint64_t t = __atomic_load_n(&p->stash[i].ttbr0, __ATOMIC_SEQ_CST);
        if (t && (asid < 0 || (int)(t >> 48) == asid)) __atomic_add_fetch(&p->stash[i].gen, 1, __ATOMIC_SEQ_CST);
    }
}

/* Forget the stashed entries for va's page in address space asid (-1: all). Other CPUs do this to
   the target's stashes too, under the same walk_seq check as stash_drop; they only ever write tags
   (never an addend), so a restore racing it reads each entry whole or with a tag gone. */
static inline void stash_pf_bits(uint64_t page, uint32_t *a, uint32_t *b) {
    uint64_t h = (page >> HV_TLB_PAGE_BITS) * UINT64_C(0x9e3779b97f4a7c15);
    h ^= h >> 29;
    *a = (uint32_t)h & (HV_STASH_PF_WORDS * 64u - 1u);
    *b = (uint32_t)(h >> 13) & (HV_STASH_PF_WORDS * 64u - 1u);
}

static uint64_t stash_entry_page(const HvTlbEntry *e) {
    uint64_t rt = e->read_tag, wt = e->write_tag, xt = e->exec_tag;
    if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) return 0;
    uint64_t tag = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : xt != HV_TLB_INVALID ? hv_exec_key(xt, e->addend) : wt + HV_TLB_ADJ;
    return tag & 0x00ffffffffffffffull & ~(uint64_t)PAGE_MASK;
}

static void stash_drop_va(HvPerCpu *p, uint64_t va, int asid) {
    uint64_t pg = va & 0x00ffffffffffffffull & ~(uint64_t)PAGE_MASK; /* tagged addresses: by the low 56 bits */
    uint32_t b0, b1;
    stash_pf_bits(pg, &b0, &b1);
    for (int i = 0; i < HV_STASHES; i++) {
        HvTlbStash *s = &p->stash[i];
        uint64_t t = __atomic_load_n(&s->ttbr0, __ATOMIC_SEQ_CST);
        if (!t || (asid >= 0 && (int)(t >> 48) != asid)) continue;
        if (!((__atomic_load_n(&p->stash_pf[i][b0 >> 6], __ATOMIC_RELAXED) >> (b0 & 63)) & 1) ||
            !((__atomic_load_n(&p->stash_pf[i][b1 >> 6], __ATOMIC_RELAXED) >> (b1 & 63)) & 1))
            continue;
        uint32_t n = __atomic_load_n(&s->n, __ATOMIC_RELAXED);
        if (n > HV_STASH_CAP) n = HV_STASH_CAP;
        for (uint32_t k = 0; k < n; k++) {
            HvTlbEntry *e = &s->ent[k];
            uint64_t rt = __atomic_load_n(&e->read_tag, __ATOMIC_RELAXED), wt = __atomic_load_n(&e->write_tag, __ATOMIC_RELAXED),
                     xt = __atomic_load_n(&e->exec_tag, __ATOMIC_RELAXED);
            if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) continue;
            uint64_t tag = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : xt != HV_TLB_INVALID ? hv_exec_key(xt, e->addend) : wt + HV_TLB_ADJ;
            if ((tag & 0x00ffffffffffffffull & ~(uint64_t)PAGE_MASK) != pg) continue;
            __atomic_store_n(&e->read_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
            __atomic_store_n(&e->write_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
            __atomic_store_n(&e->exec_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
        }
    }
}

/* stash_drop_va for npages pages from va, in one pass. */
static void stash_drop_range(HvPerCpu *p, uint64_t va, uint64_t npages, int asid) {
    uint64_t lo = va & 0x00ffffffffffffffull & ~(uint64_t)PAGE_MASK, span = npages << HV_TLB_PAGE_BITS;
    for (int i = 0; i < HV_STASHES; i++) {
        HvTlbStash *s = &p->stash[i];
        uint64_t t = __atomic_load_n(&s->ttbr0, __ATOMIC_SEQ_CST);
        if (!t || (asid >= 0 && (int)(t >> 48) != asid)) continue;
        uint32_t n = __atomic_load_n(&s->n, __ATOMIC_RELAXED);
        if (n > HV_STASH_CAP) n = HV_STASH_CAP;
        for (uint32_t k = 0; k < n; k++) {
            HvTlbEntry *e = &s->ent[k];
            uint64_t rt = __atomic_load_n(&e->read_tag, __ATOMIC_RELAXED), wt = __atomic_load_n(&e->write_tag, __ATOMIC_RELAXED),
                     xt = __atomic_load_n(&e->exec_tag, __ATOMIC_RELAXED);
            if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) continue;
            uint64_t tag = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : xt != HV_TLB_INVALID ? hv_exec_key(xt, e->addend) : wt + HV_TLB_ADJ;
            if ((((tag & 0x00ffffffffffffffull & ~(uint64_t)PAGE_MASK) - lo) & 0x00ffffffffffffffull) >= span) continue;
            __atomic_store_n(&e->read_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
            __atomic_store_n(&e->write_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
            __atomic_store_n(&e->exec_tag, HV_TLB_INVALID, __ATOMIC_RELAXED);
        }
    }
}

void hv_tlb_stash_drop(HvCpu *cpu, int asid) {
    if (cpu->pc_state) stash_drop(cpu->pc_state, asid);
}

/* stash_drop_range as an API: a TLBI of npages pages from va drops just those
   pages' entries from the stashes, in one pass over each stash whatever npages
   is -- a whole-stash drop here is what made every multi-page unmap of a
   switched-out process refill its whole TLB on the next run. */
void hv_tlb_stash_drop_range(HvCpu *cpu, uint64_t va, uint64_t npages, int asid) {
    if (cpu->pc_state) stash_drop_range(cpu->pc_state, va, npages, asid);
}

static HvRam *ram_of_host(HvMachine *m, const uint8_t *host) {
    static __thread HvMachine *last_m;
    static __thread int last_i = -1;
    if (last_m == m && last_i >= 0 && last_i < m->nram) {
        HvRam *r = &m->ram[last_i];
        if ((uint64_t)(host - r->host) < r->size) return r;
    }
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if ((uint64_t)(host - r->host) < r->size) {
            last_m = m, last_i = i;
            return r;
        }
    }
    return NULL;
}

/* HV_SWITCH_FLUSH=2 (checking): every entry this CPU holds, in its TLB and in the stashes it would bring back, walked again
   in its own address space. Returns how many no longer match the page tables (a walk fault, or another page), so that
   a whole-TLB flush that is left out would have dropped something the guest expects gone. A cleared access flag alone
   is counted apart (stats) and not as out of date: xnu ages pages with its own TLBIs. */
int hv_tlb_check_all(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    uint64_t ttbr0 = cpu->ttbr0_el1;
    int bad = 0;
    static int told;
    /* Every pass walks inside one window, the live TLB's included: another CPU's TLBI of a page being walked here
       (hv_tlbi_drop_remote_va reads walk_seq for exactly this) then counts as raced and leaves the drop to this CPU,
       instead of clearing the entry under this check and having the check call the entry current from what it read
       either side of the clear. The window is one for all of the passes: the stash passes switch TTBR0 inside it, so
       no TLBI may be allowed to act on a half-changed space. */
    walk_begin(cpu, HV_WALK_ANY);
    for (int pass = -1; pass < (p ? HV_STASHES : 0); pass++) {
        uint32_t n = 3 * HV_TLB_SIZE;
        const HvTlbStash *s = NULL;
        if (pass >= 0) {
            s = &p->stash[pass];
            uint64_t t = __atomic_load_n(&s->ttbr0, __ATOMIC_ACQUIRE);
            if (!t || __atomic_load_n(&s->gen, __ATOMIC_ACQUIRE) != s->saved_gen) continue; /* would not be brought back */
            n = s->n > HV_STASH_CAP ? HV_STASH_CAP : s->n;
            cpu->ttbr0_el1 = t;
        }
        for (uint32_t k = 0; k < n; k++) {
            const HvTlbEntry *e;
            int table;
            if (!s) table = (int)(k / HV_TLB_SIZE), e = hv_tlb_ent(cpu, k % HV_TLB_SIZE, table);
            else table = hv_tlb_tmajor ? s->slot[k] >> HV_TLB_BITS : s->slot[k] & 3, e = &s->ent[k];
            uint64_t rt = e->read_tag, wt = e->write_tag, xt = e->exec_tag;
            if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) continue;
            uint64_t va = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : wt != HV_TLB_INVALID ? wt + HV_TLB_ADJ : hv_exec_key(xt, e->addend);
            if (s && (va >> 55) & 1) continue; /* stashes hold the user half only */
            HvWalk w;
            walk_page_tables(cpu, va, rt != HV_TLB_INVALID || wt != HV_TLB_INVALID ? HV_ACC_READ : HV_ACC_EXEC, table ? 1 : 0, &w);
            if (m->stats_interval) m->stats.flush_check_entries++;
            const char *why = NULL;
            if (w.fsc >= HV_FSC_ACCESS(0) && w.fsc <= HV_FSC_ACCESS(3)) {
                if (m->stats_interval) m->stats.flush_check_af++;
                continue;
            }
            if (w.fsc >= HV_FSC_PERMISSION(0) && w.fsc <= HV_FSC_PERMISSION(3)) continue; /* PAN or EL: not about where the page is */
            if (w.fsc) why = "no mapping";
            else {
                uint64_t page_pa = w.pa & ~(uint64_t)PAGE_MASK;
                const uint8_t *host = (const uint8_t *)(uintptr_t)(va + (uint64_t)e->addend);
                HvRam *ram = ram_of_host(m, host);
                if (!ram || ram->pa + (uint64_t)(host - ram->host) != page_pa) why = "another page";
            }
            if (why) {
                bad++;
                if (told++ < 16)
                    fprintf(stderr, "hengevm: switch-flush check: %s entry (table %d, va %llx, ttbr0 %llx) is out of date: %s (fsc %x)\n",
                            s ? "stashed" : "live", table, (unsigned long long)va, (unsigned long long)cpu->ttbr0_el1, why, w.fsc);
            }
        }
        cpu->ttbr0_el1 = ttbr0;
    }
    cpu->ttbr0_el1 = ttbr0;
    if (p) walk_end(cpu);
    if (m->stats_interval) {
        m->stats.flush_checked++;
        if (bad) m->stats.flush_check_bad++;
    }
    return bad;
}

/* TTBR0 went from old to now (a process switch): keep old's user entries
   aside, drop them from the TLB, and bring back now's if they were kept and no
   TLBI touched them since. The walk cache follows the stash: a space's walks are
   kept across the switch (keyed on the whole TTBR0 value, so no other space can
   answer for it), and dropped where its TLB entries are -- by ASID
   (hv_wc_drop_asid), by page or range, or with the whole user half. */
void hv_tlb_switch_user(HvCpu *cpu, uint64_t old, uint64_t now) {
    HvPerCpu *p = cpu->pc_state;
    HvMachine *m = cpu->m;
    if (old == now) {
        /* The same TTBR0 value rewritten: iBootStage1 reuses one TTBR0 value for
           different tables early in boot, and the walk cache would keep answering
           walks of the old tables. Drop them here too: the bump is all that is
           needed, and no TLB entry is touched. This does not open the cache
           (hv_wc_gate): a same-value rewrite is what stage 1's table building
           looks like, not its end. */
        wc_drop_space(cpu, old);
        return;
    }
    static int no_stash = -1; /* HV_NO_STASH: a switch just drops the user entries */
    if (no_stash < 0) no_stash = getenv("HV_NO_STASH") != NULL;
    if (!p || current_asid(cpu) < 0 || m->watch_va || m->watch_pa || no_stash) {
        wc_drop_all(cpu, 0); /* no stash to keep them: every user space's walks go, as its TLB entries do */
        hv_tlb_flush_user(cpu);
        return;
    }
    walk_begin(cpu, HV_WALK_ANY);
    /* No walk is dropped: the stash keeps now's TLB entries across the switch, and the walk
       cache keeps every space's walks the same way -- nothing of the old one is dropped, so
       nothing of its walks is either (a space that was dropped while away bumped its slot). */
    hv_cpu_stats(cpu)->tlb_flushes++;
    uint32_t n = cpu->nuser_fills;
    cpu->nuser_fills = 0;
    HvTlbStash *s = NULL;
    int s_i = -1;
    if (old) {
        for (int i = 0; i < HV_STASHES && !s; i++)
            if (p->stash[i].ttbr0 == old) s = &p->stash[i], s_i = i;
        for (int i = 0; i < HV_STASHES && !s; i++)
            if (!p->stash[i].ttbr0) s = &p->stash[i], s_i = i;
        if (!s) {
            s = &p->stash[0];
            s_i = 0;
            for (int i = 1; i < HV_STASHES; i++)
                if (p->stash[i].used < s->used) s = &p->stash[i], s_i = i;
        }
        __atomic_store_n(&s->ttbr0, old, __ATOMIC_SEQ_CST);
        s->saved_gen = __atomic_load_n(&s->gen, __ATOMIC_SEQ_CST);
        s->used = ++p->stash_clock;
        if (m->stats_interval) hv_cpu_stats(cpu)->stash_saves++;
    }
    /* The stash holds each live user slot once. The fill log is a history, not a
       set: a page refilled since the last switch names its slot again, and the
       old save copied one stash entry per log entry -- duplicates of a few hot
       pages that wasted the stash's room and let the count run past HV_STASH_CAP,
       which threw the whole stash away (a full refill when the space came back).
       Now a repeat names the entry it already has and replaces it with the slot's
       current content -- the last fill is what is live -- and a pass that runs
       past the cap saves the first HV_STASH_CAP distinct slots instead of none:
       a partial stash refills only what it could not keep. The map is all zero
       between saves (the pass clears every code it set, below), and only this
       CPU's own thread touches it. */
    uint32_t k = 0;
    if (n <= HV_USER_FILLS) {
        for (uint32_t i = 0; i < n; i++) {
            uint32_t code = cpu->user_fills[i];
            HvTlbEntry *e = &cpu->tlb[0] + code;
            if (!user_entry(e)) continue; /* the slot may hold a kernel page by now */
            if (s) {
                uint32_t at = cpu->stash_ix[code];
                if (at) {
                    s->ent[at - 1] = *e;
                    p->stash_attr[s_i][at - 1] = p->tlb_attr[code];
                } else if (k < HV_STASH_CAP) {
                    s->slot[k] = code;
                    s->ent[k] = *e;
                    p->stash_attr[s_i][k] = p->tlb_attr[code];
                    cpu->stash_ix[code] = (uint16_t)++k;
                }
                /* else the stash is full: the entry goes, and its slot is
                   refilled when the space comes back. */
            }
            memset(e, 0x80, sizeof *e);
        }
        if (s)
            for (uint32_t i = 0; i < n; i++) cpu->stash_ix[cpu->user_fills[i]] = 0;
    } else {
        /* The log overflowed, so it cannot say which entries are live: scan the
           tables. The scan visits each slot once, so the stash it fills needs no
           dedup -- and stashing here is what keeps a burst of refills from
           costing the whole stash, which the old form did. */
        for (uint32_t i = 0; i < HV_TLB_SIZE; i++)
            for (int t = 0; t < 3; t++) {
                HvTlbEntry *e = hv_tlb_ent(cpu, i, t);
                if (!user_entry(e)) continue;
                if (s && k < HV_STASH_CAP) {
                    s->slot[k] = hv_tlb_code(i, t);
                    p->stash_attr[s_i][k] = p->tlb_attr[s->slot[k]];
                    s->ent[k++] = *e;
                }
                memset(e, 0x80, sizeof(HvTlbEntry));
            }
    }
    if (s) {
        s->n = k;
        uint64_t pf[HV_STASH_PF_WORDS] = {0};
        for (uint32_t j = 0; j < k; j++) {
            uint64_t key = stash_entry_page(&s->ent[j]);
            if (!key) continue;
            uint32_t b0, b1;
            stash_pf_bits(key, &b0, &b1);
            pf[b0 >> 6] |= UINT64_C(1) << (b0 & 63);
            pf[b1 >> 6] |= UINT64_C(1) << (b1 & 63);
        }
        for (int w = 0; w < HV_STASH_PF_WORDS; w++) __atomic_store_n(&p->stash_pf[s_i][w], pf[w], __ATOMIC_RELAXED);
    }

    for (int i = 0; i < HV_STASHES; i++) {
        HvTlbStash *r = &p->stash[i];
        if (r->ttbr0 != now) continue;
        int fresh = __atomic_load_n(&r->gen, __ATOMIC_SEQ_CST) == r->saved_gen;
        __atomic_store_n(&r->ttbr0, 0, __ATOMIC_SEQ_CST); /* used up either way: the live TLB has them now */
        if (!fresh) {
            if (m->stats_interval) hv_cpu_stats(cpu)->stash_stale++;
            break;
        }
        /* Writable entries: all their hints, one fence, then each page's code check (write_guard, batched: one fence per
           switch instead of one per entry; every entry is in place before the fence and checked after it). */
        struct { const uint8_t *code_page; HvTlbEntry *entry; HvPageSmc *word; uint32_t slot; } pend[HV_STASH_CAP];
        uint32_t npend = 0;
        for (uint32_t j = 0; j < r->n; j++) {
            const HvTlbEntry *from = &r->ent[j];
            if (from->read_tag == HV_TLB_INVALID && from->write_tag == HV_TLB_INVALID && from->exec_tag == HV_TLB_INVALID)
                continue; /* its page had a TLBI while it was put aside (stash_drop_va) */
            HvTlbEntry *e = &cpu->tlb[0] + r->slot[j];
            *e = *from;
            p->tlb_attr[r->slot[j]] = p->stash_attr[i][j];
            /* The log is what the flush trusts: it must never be written past its end, and a full one is marked by
               the count going one past HV_USER_FILLS, which makes the flush clear every table instead. A restore can
               bring HV_STASH_CAP entries in at once on top of the fills since the last switch, so it takes the same
               two steps the fill does (write while there is room, then the marker). */
            if (cpu->nuser_fills < (uint32_t)HV_USER_FILLS) cpu->user_fills[cpu->nuser_fills] = r->slot[j];
            if (cpu->nuser_fills <= (uint32_t)HV_USER_FILLS) cpu->nuser_fills++;
            if (e->write_tag == HV_TLB_WRITE_CODE) {
                /* The page was code when stashed. If it still is, keep the sentinel; if its code went
                   while the process was away, restore an ordinary write tag, guarded like a fresh fill
                   (write_hint + fence + check below). The host page comes from the read tag, which a
                   writable mapping has. */
                const uint8_t *host = from->read_tag != HV_TLB_INVALID
                    ? (const uint8_t *)(uintptr_t)(from->read_tag + HV_TLB_ADJ + from->addend) : NULL;
                HvRam *ram = host ? ram_of_host(m, host) : NULL;
                if (!ram) e->write_tag = HV_TLB_INVALID;
                else {
                    uint64_t pg = (uint64_t)(host - ram->host) >> HV_TLB_PAGE_BITS;
                    if (!__atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED)) {
                        e->write_tag = from->read_tag;
                        write_hint(cpu, ram, pg, r->slot[j]);
                        pend[npend].code_page = &ram->code_pages[pg];
                        pend[npend].word = &ram->smc[pg];
                        pend[npend].slot = r->slot[j];
                        pend[npend++].entry = e;
                    } else {
                        /* Still code: the sentinel stays, and the island's word pair comes back with it. */
                        if (cpu->pc_state) cpu->pc_state->tlb_smc[r->slot[j]] = &ram->smc[pg];
                    }
                }
            } else if (e->write_tag != HV_TLB_INVALID) {
                const uint8_t *host = (const uint8_t *)(uintptr_t)(from->write_tag + HV_TLB_ADJ + from->addend);
                HvRam *ram = ram_of_host(m, host);
                if (!ram) e->write_tag = HV_TLB_INVALID;
                else {
                    uint64_t pg = (uint64_t)(host - ram->host) >> HV_TLB_PAGE_BITS;
                    write_hint(cpu, ram, pg, r->slot[j]);
                    pend[npend].code_page = &ram->code_pages[pg];
                    pend[npend].word = &ram->smc[pg];
                    pend[npend].slot = r->slot[j];
                    pend[npend++].entry = e;
                }
            }
        }
        if (npend) __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (uint32_t q = 0; q < npend; q++) {
            if (__atomic_load_n(pend[q].code_page, __ATOMIC_RELAXED))
                protect_write_tag(cpu, pend[q].entry, pend[q].slot, pend[q].word);
        }
        if (m->stats_interval) hv_cpu_stats(cpu)->stash_hits++, hv_cpu_stats(cpu)->stash_entries += r->n;
        break;
    }
    walk_end(cpu);
}

/* What the walk cache holds, for the guest's panic dump: whether it was even
   answering (the gate, or a test's wc_armed), how many entries are live, the
   hits wc_check found stale (HV_WC_CHECK), and the last hits' va/pa (wc_hit's
   ring). A panic whose dump shows no hits exonerates the cache; one with hits
   names what it last answered, and a checked run names the stale answers it
   found on the way, in the `walk cache check:` lines. */
void hv_wc_dump(HvMachine *m) {
    if (!hv_wc_on || !m) return;
    for (uint32_t i = 0; i < m->ncpus; i++) {
        HvCpu *cpu = m->cpus[i];
        if (!cpu) continue;
        uint32_t live = 0;
        for (uint32_t s = 0; s < HV_WC_SETS; s++)
            for (int w = 0; w < HV_WC_WAYS; w++)
                if (cpu->wc[s][w].tag) live++;
        fprintf(stderr, "  wc cpu %u: gate %d armed %u, %u live of %u, %llu bad checked\n", i, hv_wc_gate, cpu->wc_armed, live,
                (unsigned)HV_WC_SETS * HV_WC_WAYS,
                (unsigned long long)__atomic_load_n(&hv_cpu_stats(cpu)->wc_check_bad, __ATOMIC_RELAXED));
        for (int k = 0; k < 8; k++) { /* newest first, until the ring has an unused slot */
            uint32_t at = (cpu->wc_log_at - (uint32_t)k) & 7;
            if (!cpu->wc_log[at]) break;
            fprintf(stderr, "    hit va %llx pa %llx\n", (unsigned long long)cpu->wc_log[at],
                    (unsigned long long)cpu->wc_log_pa[at]);
        }
    }
}
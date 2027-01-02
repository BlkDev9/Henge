#ifndef HENGEVM_JIT_REGION_H
#define HENGEVM_JIT_REGION_H

#include <stddef.h>
#include <stdint.h>

#define HV_JIT_MAX_SEGS 64
/* One segment index outside the ring for code that is never evicted (the pinned tier, HV_PIN_MB): the
   tail of the region, after the ring's words (hv_jit_ring_words). Its blocks live in segment slot 64,
   whose arrays HvMachine sizes to HV_JIT_SEG_SLOTS; eviction never picks it. */
#define HV_JIT_PIN_SEG  HV_JIT_MAX_SEGS
#define HV_JIT_SEG_SLOTS (HV_JIT_MAX_SEGS + 1)

/* One executable region for translated blocks. Blocks are appended and never
   freed one by one. As a ring (hv_jit_ring): the region is cut into segments
   filled in turn, and when it fills a segment kept is taken back (hv_jit_evict_next;
   the machine drops the blocks in it): the least recently used of them, so that
   a hot set stays while it fits in the ring, or the oldest if all have been used
   alike. Otherwise, or when the ring cannot make room, the whole region is reset.

   Two shapes. macOS: one MAP_JIT mapping, made writable per thread while code
   is copied in (rw_diff is 0). iOS: an executable mapping a debugger granted
   (StikDebug or the built-in helper) plus a writable alias of the same pages
   made with vm_remap; code is written through base + rw_diff and runs at base.
   Everything outside this file and the final copy in the translator sees only
   the executable addresses. HV_JIT_SPLIT=1 makes the macOS build use the iOS
   shape, to test it. */
typedef struct HvJitRegion {
    uint32_t *base;     /* executable addresses */
    intptr_t rw_diff;   /* writable alias = base + rw_diff (bytes), or 0 */
    size_t capacity;    /* in instructions */
    size_t used;        /* in instructions */
    size_t limit;       /* in instructions; 0: all of it (HV_JIT_CAP: a smaller cache in the same region, to compare) */
    /* The pinned tier (HV_PIN_MB): the last pin_words instructions of the usable region are reserved for code
       that is never evicted -- the kernel and kexts (EL1) and the dyld shared cache's read-only mappings --
       so the ring only holds code that can turn over. The ring uses the front of the region (hv_jit_ring_words),
       and hv_jit_reserve_pin hands out the tail from pin_used. pin_words 0: no pinned tier. */
    size_t pin_words;
    size_t pin_used;
    int owned;          /* mapped here (closed here) rather than handed in */
    /* The ring: seg_words 0 means none. used is where the next reservation goes, end where reservations stop
       (the start of the oldest code still kept), and a reservation never crosses from one segment into the next. */
    size_t seg_words;
    uint32_t nseg;
    size_t end;
    int wrapped;        /* written all the way round since the last reset: every segment may hold code */
    int too_big;        /* a reservation larger than a segment failed: only a reset makes room for it */
    uint32_t seg_epoch[HV_JIT_MAX_SEGS]; /* bumped as each segment is taken back: space reserved in it before is gone */
    /* Which physical segment each slot of the ring holds, in the order they are written: ring slot i is segment
       seg_map[i]. A segment that is being used when its slot comes round is swapped with a colder one, so it comes
       round again later instead of being taken back (hv_jit_evict_next). A moved live segment keeps its epoch: it
       stays live at the same addresses, and its epoch is bumped when it eventually comes up for eviction. seg_used
       is the use_clock stamp of when a segment was last run (or finished filling), and fill_seg is the segment the
       writer is filling now: what runs in a segment while it is still being filled is not what keeps it. */
    uint8_t seg_map[HV_JIT_MAX_SEGS];
    uint32_t seg_used[HV_JIT_MAX_SEGS];
    uint32_t use_clock;
    uint32_t evict_seq;
    uint32_t fill_seg;
    uint64_t evict_moved; /* evictions that took back a colder segment than the oldest (diagnostics) */
} HvJitRegion;

int hv_jit_region_open(HvJitRegion *region, size_t bytes);
/* Use memory the host already has: rx executable, rw a writable alias of it (or rx itself on macOS MAP_JIT). */
int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes);
void hv_jit_region_close(HvJitRegion *region);

/* Copy `words` instructions to start (an executable address) and make them runnable. */
void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *src, size_t bytes);
/* The writable window the restore uses (core/jit_image.c): many writes into the region while no
   CPU runs, one protect change instead of one a write, then one instruction-cache pass. A no-op
   where the region is written through an alias (rw_diff) anyway. */
void hv_jit_write_open(HvJitRegion *region);
void hv_jit_write_close(HvJitRegion *region);
void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words);
/* hv_jit_finish for two ranges at once (a block's hot and cold parts): one wait for the instruction caches, not two. */
void hv_jit_finish2(HvJitRegion *region, uint32_t *a, size_t na, uint32_t *b, size_t nb);
/* After rewriting one B (an unconditional branch) as another B, which a CPU may run as it changes (Arm allows it for
   B): the instruction caches drop the line without waiting for them all to have done so. A CPU still running the old
   branch takes the way the old one went (chaining: the exit's stub, which follows the slot) until its cache lets go. */
void hv_jit_finish_branch(HvJitRegion *region, uint32_t *word);

/* After rewriting single words with hv_jit_write while no CPU runs translated code: one barrier for all of them, not
   one per word (an eviction can undo hundreds of thousands of chained exits). */
void hv_jit_finish_words(HvJitRegion *region, uint32_t *const *words, size_t n);
/* Debugging (HV_JIT_POISON): zero `words` instructions at start (an executable address), so running them faults. */
void hv_jit_poison(HvJitRegion *region, uint32_t *start, size_t words);

/* Space for `words` instructions, or NULL when the region is full. */
uint32_t *hv_jit_reserve(HvJitRegion *region, size_t words);
/* The words the ring may use: the usable region (limit or capacity) less the pinned tier. */
size_t hv_jit_ring_words(const HvJitRegion *region);
/* The words of the pinned tier, after the ring: the last hv_jit_pin_words of the usable region. */
size_t hv_jit_pin_words(const HvJitRegion *region);
/* Space for `words` instructions in the pinned tier (the tail of the region), or NULL when it is full.
   Never taken back until a reset (a full flush). Any thread. */
uint32_t *hv_jit_reserve_pin(HvJitRegion *region, size_t words);
/* Mark the segment holding p as used: the guest entered code there since it was filled, so the ring keeps it
   over one that nothing has run in. Not a per-block-entry cost: the dispatcher samples its own entries
   (dispatch.c) and the paths that enter a block without it (fast_resume, ijc_resolve) call this. */
static inline void hv_jit_use(HvJitRegion *region, const uint32_t *p) {
    size_t seg = region->seg_words;
    if (!seg || !p || p < region->base) return;
    if ((size_t)(p - region->base) >= hv_jit_ring_words(region)) return; /* pinned: never evicted */
    uint32_t k = (uint32_t)((size_t)(p - region->base) / seg);
    if (k >= region->nseg || k == __atomic_load_n(&region->fill_seg, __ATOMIC_RELAXED)) return; /* being filled, not kept */
    uint32_t stamp = __atomic_add_fetch(&region->use_clock, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&region->seg_used[k], stamp, __ATOMIC_RELAXED);
}
/* Back to empty (and the ring, if any, to its first segment). */
void hv_jit_reset(HvJitRegion *region);
/* Use the region (as limited) as a ring of nseg segments, or not (nseg < 2, or segments too small to be worth it).
   Only while it is empty: right after hv_jit_reset. */
void hv_jit_ring(HvJitRegion *region, uint32_t nseg);
/* The segment count a region gets when the knob does not say: segments of about 8 MiB, capped at the ring's
   64 slots and floored at 8 for small test regions. */
uint32_t hv_jit_default_segs(const HvJitRegion *region);
/* The ring is full: take back a segment kept and return its index: the least recently used of them (the oldest
   if all have been used alike), and when that is not the oldest, the slot of the one taken back and the oldest
   trade places, so the writer fills the cold one now and the hot one comes round again later. The caller has
   every CPU stopped for this visit. It does not make room by itself: the segment stays out of the writer's way
   until hv_jit_evict_done, so that the rest of taking it back can be spread over visits with the guest running
   between them, while what is left of the previous segment is written. */
uint32_t hv_jit_evict_next(HvJitRegion *region);
/* The segment taken back is free: reservations may go into it from here. A ring asks for an eviction a segment before
   the room is needed (hv_jit_evict_due), so this normally comes well after the first visit, not when the writer is
   already stuck at the boundary. */
void hv_jit_evict_done(HvJitRegion *region);
/* Whether the writer is filling the last segment it may use, so the one after it (the oldest) is due to be taken back
   now. That is what leaves a whole segment's filling for the taking back to be spread over. */
static inline int hv_jit_evict_due(HvJitRegion *region) {
    size_t seg = region->seg_words;
    return seg && region->nseg >= 2 && __atomic_load_n(&region->used, __ATOMIC_RELAXED) + seg >= region->end;
}
/* Instructions from base that may hold code: for diagnostics that scan or bound the region. */
size_t hv_jit_extent(const HvJitRegion *region);

#endif

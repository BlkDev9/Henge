#include "jit_region.h"

#include <TargetConditionals.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/* The split shape on a host that can make it itself: plain RW memory, an
   alias, and the original turned R-X. Works for macOS binaries without the
   hardened runtime; on iOS the executable half has to come from a debugger. */
static int open_split(HvJitRegion *region, size_t bytes) {
    void *rx = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (rx == MAP_FAILED) return -1;
    vm_address_t rw = 0;
    vm_prot_t cur, max;
    if (vm_remap(mach_task_self(), &rw, bytes, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)rx, FALSE, &cur, &max,
                 VM_INHERIT_NONE) != KERN_SUCCESS ||
        mprotect(rx, bytes, PROT_READ | PROT_EXEC) != 0) {
        munmap(rx, bytes);
        return -1;
    }
    if (hv_jit_region_attach(region, rx, (void *)rw, bytes) != 0) return -1;
    region->owned = 1;
    return 0;
}

int hv_jit_region_open(HvJitRegion *region, size_t bytes) {
    memset(region, 0, sizeof *region);
    if (getenv("HV_JIT_SPLIT")) return open_split(region, bytes);
#if TARGET_OS_OSX
    void *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
    if (p == MAP_FAILED) return -1;
    region->base = p;
    region->capacity = bytes / sizeof(uint32_t);
    region->owned = 1;
    return 0;
#else
    return open_split(region, bytes); /* works only where nothing enforces code signing (tests on a jailbroken device) */
#endif
}

int hv_jit_region_attach(HvJitRegion *region, void *rx, void *rw, size_t bytes) {
    memset(region, 0, sizeof *region);
    if (!rx || !rw || bytes < 4096) return -1;
    region->base = rx;
    region->rw_diff = (intptr_t)((uint8_t *)rw - (uint8_t *)rx);
    region->capacity = bytes / sizeof(uint32_t);
    return 0;
}

void hv_jit_region_close(HvJitRegion *region) {
    if (region->owned && region->base) {
        size_t bytes = region->capacity * sizeof(uint32_t);
        if (region->rw_diff) munmap((uint8_t *)region->base + region->rw_diff, bytes);
        munmap(region->base, bytes);
    }
    memset(region, 0, sizeof *region);
}

void hv_jit_write(HvJitRegion *region, uint32_t *start, const void *src, size_t bytes) {
    /* One instruction may be rewritten while other CPUs run it (chaining a branch).
       memcpy may copy a word in pieces, and a CPU fetching in between takes half of
       the old branch and half of the new one: a jump to nowhere. */
    if (bytes == 4) {
        uint32_t word;
        memcpy(&word, src, 4);
#if TARGET_OS_OSX
        if (!region->rw_diff) pthread_jit_write_protect_np(0);
#endif
        __atomic_store_n((uint32_t *)((uint8_t *)start + region->rw_diff), word, __ATOMIC_RELEASE);
        return;
    }
    if (region->rw_diff) {
        memcpy((uint8_t *)start + region->rw_diff, src, bytes);
        return;
    }
#if TARGET_OS_OSX
    pthread_jit_write_protect_np(0); /* MAP_JIT: writable on this thread only, until hv_jit_finish */
#endif
    memcpy(start, src, bytes);
}

void hv_jit_write_open(HvJitRegion *region) {
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(0);
#endif
}

void hv_jit_write_close(HvJitRegion *region) {
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
}

void hv_jit_finish(HvJitRegion *region, uint32_t *start, size_t words) {
    (void)region;
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
    if (start && words) sys_icache_invalidate(start, words * sizeof(uint32_t));
}

void hv_jit_finish_words(HvJitRegion *region, uint32_t *const *words, size_t n) {
    (void)region;
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
    __asm__ volatile("dsb ish" ::: "memory");
    uintptr_t last = 0;
    for (size_t k = 0; k < n; k++) {
        uintptr_t a = (uintptr_t)words[k] & ~(uintptr_t)63;
        if (a == last) continue;
        last = a;
        __asm__ volatile("ic ivau, %0" ::"r"(a) : "memory");
        if (k % 20 == 19) __asm__ volatile("dsb ish" ::: "memory"); /* as sys_icache_invalidate does, for the CPUs that need it */
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

void hv_jit_poison(HvJitRegion *region, uint32_t *start, size_t words) {
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(0); /* MAP_JIT: a direct write faults until this */
#endif
    memset((uint8_t *)start + region->rw_diff, 0, words * sizeof(uint32_t));
    hv_jit_finish(region, start, words);
}

/* As sys_icache_invalidate does it (libsystem_platform: DSB, IC IVAU per 64-byte line with a DSB after every 20 for
   the CPUs that need one, DSB, ISB), over both ranges. */
static void ic_lines(uint32_t *start, size_t words, int *n) {
    if (!start || !words) return;
    uintptr_t a = (uintptr_t)start & ~(uintptr_t)63, end = (uintptr_t)(start + words);
    for (; a < end; a += 64) {
        __asm__ volatile("ic ivau, %0" ::"r"(a) : "memory");
        if (++*n % 20 == 0) __asm__ volatile("dsb ish" ::: "memory");
    }
}

void hv_jit_finish2(HvJitRegion *region, uint32_t *a, size_t na, uint32_t *b, size_t nb) {
    (void)region;
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
    int n = 0;
    __asm__ volatile("dsb ish" ::: "memory");
    ic_lines(a, na, &n);
    ic_lines(b, nb, &n);
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

void hv_jit_finish_branch(HvJitRegion *region, uint32_t *word) {
    (void)region;
#if TARGET_OS_OSX
    if (!region->rw_diff) pthread_jit_write_protect_np(1);
#endif
    /* The store first (so a refetch finds the new word), then the line, with no wait for every CPU's cache. */
    __asm__ volatile("dsb ish\n\tic ivau, %0" ::"r"((uintptr_t)word & ~(uintptr_t)63) : "memory");
}

/* Words the usable region holds: the limit when one is set (HV_JIT_CAP), else the whole region. */
static size_t usable_cap(const HvJitRegion *region) {
    return region->limit && region->limit < region->capacity ? region->limit : region->capacity;
}

size_t hv_jit_pin_words(const HvJitRegion *region) {
    size_t cap = usable_cap(region);
    return region->pin_words < cap ? region->pin_words : cap;
}

size_t hv_jit_ring_words(const HvJitRegion *region) {
    size_t cap = usable_cap(region);
    size_t pin = hv_jit_pin_words(region);
    return cap > pin ? cap - pin : 0;
}

static size_t region_cap(const HvJitRegion *region) {
    return hv_jit_ring_words(region);
}

/* Any thread: an even number of words (blocks stay 8-byte aligned), taken atomically. */
uint32_t *hv_jit_reserve(HvJitRegion *region, size_t words) {
    words = (words + 1) & ~(size_t)1;
    size_t seg = region->seg_words;
    if (!seg) {
        size_t at = __atomic_fetch_add(&region->used, words, __ATOMIC_RELAXED);
        if (at + words > region_cap(region)) return NULL; /* full: the flush resets used */
        return region->base + at;
    }
    if (words > seg) {
        region->too_big = 1;
        return NULL;
    }
    /* Within one segment, so taking a segment back never splits a reservation (a CPU's chunk). */
    size_t at = __atomic_load_n(&region->used, __ATOMIC_RELAXED), to;
    do {
        to = at;
        if (to / seg != (to + words - 1) / seg) to = (to / seg + 1) * seg;
        if (to + words > region->end) return NULL; /* full: the eviction in flight makes room (hv_jit_evict_done) */
    } while (!__atomic_compare_exchange_n(&region->used, &at, to + words, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    /* The ring slot this reservation is in holds the segment it is written to: the slot the writer is filling
       now (what runs in it while it fills is not what keeps it), and the address the slot names. A segment that
       has just been filled is stamped recent, so newly translated code gets a full lap before LRU considers it
       cold; until now it was still carrying the old order. */
    uint32_t phys = region->seg_map[(to / seg) % region->nseg];
    uint32_t old = __atomic_load_n(&region->fill_seg, __ATOMIC_RELAXED);
    if (old != phys) {
        if (old < region->nseg) {
            uint32_t stamp = __atomic_add_fetch(&region->use_clock, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&region->seg_used[old], stamp, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&region->fill_seg, phys, __ATOMIC_RELAXED);
    }
    return region->base + (size_t)phys * seg + (to % seg);
}

uint32_t *hv_jit_reserve_pin(HvJitRegion *region, size_t words) {
    if (!region || !region->base || !region->pin_words) return NULL;
    words = (words + 1) & ~(size_t)1;
    size_t cap = hv_jit_pin_words(region);
    if (words > cap) return NULL;
    size_t at = __atomic_load_n(&region->pin_used, __ATOMIC_RELAXED);
    for (;;) {
        if (at + words > cap) return NULL;
        if (__atomic_compare_exchange_n(&region->pin_used, &at, at + words, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return region->base + hv_jit_ring_words(region) + at;
    }
}

void hv_jit_reset(HvJitRegion *region) {
    region->used = 0;
    region->pin_used = 0;
    region->wrapped = 0;
    region->too_big = 0;
    region->end = (size_t)region->seg_words * region->nseg;
    for (uint32_t k = 0; k < HV_JIT_MAX_SEGS; k++) {
        region->seg_epoch[k]++;
        region->seg_map[k] = (uint8_t)k;
        region->seg_used[k] = 0;
    }
    region->use_clock = 0;
    region->evict_seq = 0;
    region->fill_seg = 0;
}

void hv_jit_ring(HvJitRegion *region, uint32_t nseg) {
    if (nseg > HV_JIT_MAX_SEGS) nseg = HV_JIT_MAX_SEGS;
    size_t seg = nseg >= 2 ? (region_cap(region) / nseg) & ~(size_t)1 : 0;
    if (seg < 2048) seg = 0, nseg = 0; /* under 8 KB a segment holds too few blocks to be worth keeping the rest */
    region->seg_words = seg;
    region->nseg = nseg;
    hv_jit_reset(region);
}

/* The segment count a region gets when the knob does not say: segments of about 8 MiB, capped at the ring's
   64 slots and floored at 8 for small test regions. The ring's LRU keeps what the guest ran and takes back the
   coldest segment; with 64 MiB segments a 512 MiB cache had only 8 candidates, so hot and cold blocks shared
   the same coarse eviction unit and thrashing could not be avoided. Smaller segments give the LRU fine enough
   resolution to keep the hot set while evicting cold code; the per-eviction scan overhead is small and the
   sliced unchain/stop work scales with the segment, so shorter stops are an added benefit. */
uint32_t hv_jit_default_segs(const HvJitRegion *region) {
    uint64_t mb = (uint64_t)region_cap(region) * sizeof(uint32_t) >> 20;
    uint32_t nseg = (uint32_t)(mb / 8);
    if (nseg < 8) nseg = 8;
    if (nseg > HV_JIT_MAX_SEGS) nseg = HV_JIT_MAX_SEGS;
    return nseg;
}

uint32_t hv_jit_evict_next(HvJitRegion *region) {
    size_t seg = region->seg_words, nseg = region->nseg, total = seg * nseg;
    /* Just past what reservations may use: the slot the writer fills next (0 once the ring has gone all the way
       round, end at the end of the region), which holds the oldest segment kept. */
    uint32_t slot = (uint32_t)(region->end >= total ? 0 : region->end / seg);
    uint32_t p = region->seg_map[slot], k = p;
    /* Only the kept slots are candidates: those from the one being taken back up to just before the writer's
       current slot. The slots from the writer to `slot` (its own and any spare already handed over) are not kept
       code; moving a live segment into one of those would let the writer refill it without another eviction.
       When the writer is exactly at the ring's end all slots are kept; when the first lap has filled all slots,
       `slot` is 0 and every other slot is kept. */
    size_t used = __atomic_load_n(&region->used, __ATOMIC_RELAXED);
    uint32_t cur = (uint32_t)((used / seg) % nseg);
    uint32_t kept = (used == region->end ? nseg : (cur + nseg - slot) % nseg);
    if (!kept) kept = nseg;
    /* What has run in a segment since it was filled keeps it: take back the least recently used of the segments
       kept, and if that is not the oldest, trade their slots -- the writer fills the cold one now, and the hot
       one comes round again later. All used alike (or ties): the oldest, as FIFO always did. */
    uint32_t used_at = __atomic_load_n(&region->seg_used[p], __ATOMIC_RELAXED);
    uint32_t best_slot = slot;
    for (uint32_t i = 1; i < kept && i < nseg; i++) {
        uint32_t s = (slot + i) % nseg, c = region->seg_map[s];
        uint32_t at = __atomic_load_n(&region->seg_used[c], __ATOMIC_RELAXED);
        if (at < used_at) used_at = at, k = c, best_slot = s;
    }
    region->evict_seq++;
    if (k != p) {
        region->seg_map[slot] = (uint8_t)k;
        region->seg_map[best_slot] = (uint8_t)p;
        region->evict_moved++;
        /* p stays live at the same addresses; a CPU's cached chunk in it is still valid because the ring cannot
           reach p's new slot until p comes up for eviction there and its epoch is bumped then. */
    }
    uint32_t stamp = __atomic_add_fetch(&region->use_clock, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&region->seg_used[k], stamp, __ATOMIC_RELAXED); /* starts over; stamped again when filled */
    region->seg_epoch[k]++; /* space reserved in it before this is gone */
    return k;
}

void hv_jit_evict_done(HvJitRegion *region) {
    size_t seg = region->seg_words, total = seg * region->nseg;
    if (region->end >= total) { /* round to the first: whatever is left of the last segment is skipped */
        __atomic_store_n(&region->used, (size_t)0, __ATOMIC_RELAXED);
        region->wrapped = 1;
        region->end = seg;
    } else {
        region->end += seg; /* the writer may have the segment taken back */
    }
}

size_t hv_jit_extent(const HvJitRegion *region) {
    size_t ring = region->wrapped ? (size_t)region->seg_words * region->nseg : region->used;
    size_t cap = region_cap(region);
    if (ring > cap) ring = cap;
    size_t pinv = hv_jit_ring_words(region) + __atomic_load_n(&region->pin_used, __ATOMIC_RELAXED);
    return ring > pinv ? ring : pinv;
}

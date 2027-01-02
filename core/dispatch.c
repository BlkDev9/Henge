#include "dispatch.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <dlfcn.h>
#include <setjmp.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "exception.h"
#include "anchor.h"
#include "jit_image.h"
#include "memop.h"
#include "mmu.h"
#include "sysreg.h"
#include "translate.h"
#include "trans_cache.h"

/* The work list of the eviction in progress: the exits in other segments that a chain leads into the segment being
   taken back (see evict_scan, evict_bucket and evict_unchain). evict_cross is the scan's finds in bitmap order with
   the segment each site is in beside it; evict_order is the same finds grouped by that segment, so the rewrites to
   one segment's code pages happen together. Both are realloc'd and kept for the next eviction: a 64 MiB segment
   hands over a few hundred thousand entries at most, a few MB in all. */
static uint32_t *evict_cross;
static size_t evict_cross_cap;
static uint8_t *evict_cross_seg;
static size_t evict_cross_seg_cap;
/* Milestone lines default on; HV_MILESTONES=0 turns them off (tests that count what runs). */
static int milestones_on = -1;
static uint32_t *evict_order;
static size_t evict_order_cap;

/* A list that cannot grow is an eviction that cannot be finished, and the ring is held for it: abort, like the
   ring does when it cannot take a segment's list. */
static void *evict_grow(void *p, size_t *cap, size_t n, size_t elem) {
    if (n <= *cap) return p;
    size_t want = *cap ? *cap : 4096;
    while (want < n) want *= 2;
    void *grown = realloc(p, want * elem);
    if (!grown) abort();
    *cap = want;
    return grown;
}

/* Code that only ever runs once (boot, first launches) takes most of a cache that a full flush
   drops. Every 16th block of the cache is hashed into this bitmap as it is dropped, and a
   translation that hits an entry means that code was wanted again. What is left over is the
   ceiling for not caching a block until its second execution (HV_TIERED): the rest of the
   dropped cache was never asked for again, and held bytes the cache could have used. */
#define COLD_BITS (1u << 23)
static uint64_t cold_seen[COLD_BITS / 64];
static uint32_t cold_key(const HvBlock *b) {
    uint64_t h = ((b->va >> 2) ^ ((uint64_t)b->flags << 40)) * 0x9e3779b97f4a7c15ull;
    return (uint32_t)(h >> 40) & (COLD_BITS - 1);
}

static int poison_on(void) {
    static int poison = -1;
    if (poison < 0) poison = getenv("HV_JIT_POISON") != NULL;
    return poison;
}

/* Whether an eviction's last visit also sweeps every slot for a value whose tag went. Every writer
   moves a slot's value and its tag together -- chain and placement set both, unchain, invalidation
   and the drain clear both, under the translation lock or before the stop that begins the eviction
   releases the CPUs (a translate-and-publish is not interruptible by a stop) -- so at handover a
   slot whose value names the segment without its tag is a bug, not work the eviction needs: the
   Sequoia log of 2026-12-29 (this build's lineage) swept ~216M slot-checks over 36 evictions and
   caught nothing, at 12-30 ms of stopped CPU an eviction, most of the exits phase. Off unless
   HV_EVICT_SWEEP asks for it; a poison run (HV_JIT_POISON) keeps it. */
static int sweep_wanted(void) {
    const char *v = getenv("HV_EVICT_SWEEP");
    return (v && *v && atoi(v)) || poison_on();
}

static int milestones_lazy(void) {
    if (milestones_on < 0) milestones_on = !getenv("HV_MILESTONES") || atoi(getenv("HV_MILESTONES")) != 0;
    return milestones_on;
}

/* Was this code translated before? (hashed, approximate). Cleared on a full flush or eviction so the diagnostic
   counts retranslations in the current cache window rather than saturating. */
static uint64_t seen_va[1 << 18], seen_vapa[1 << 18];
static void reset_retrans(void) { memset(seen_va, 0, sizeof seen_va); memset(seen_vapa, 0, sizeof seen_vapa); }

void hv_flush_blocks(HvMachine *m) {
    /* Before anything is dropped: what the cache holds, for the reuse count in the stats. */
    if (m->stats_interval && m->blocks) {
        memset(cold_seen, 0, sizeof cold_seen);
        uint32_t sampled = 0;
        for (uint32_t i = 0; i < m->nblocks; i += 16) {
            uint32_t k = cold_key(&m->blocks[i]);
            cold_seen[k >> 6] |= 1ull << (k & 63);
            sampled++;
        }
        m->stats.cold_sampled = sampled;
        m->stats.cold_hits = 0;
    }
    /* Every other CPU is parked (stop_the_world): the one moment the TLB layout can change. */
    if ((hv_knob[HV_K_TLBT] != 0) != hv_tlb_tmajor) {
        hv_tlb_tmajor = hv_knob[HV_K_TLBT] != 0;
        for (int i = 0; i < m->ncpus; i++)
            if (m->cpus[i]) {
                m->cpus[i]->nkernel_fills = HV_KERNEL_FILLS + 1; /* the logs hold slots of the old layout: clear it all */
                hv_tlb_flush(m->cpus[i]);
            }
    }
    if (m->main_ram && m->main_ram->code_hash) hv_code_check_all(m);
    m->stats.block_flushes++;
    m->evict_state = 0; /* a partial eviction is moot: everything its cursor would have walked is going */
    __atomic_add_fetch(&m->jit_gen, 1, __ATOMIC_SEQ_CST);
    /* A full flush invalidates the retained user image's placement (its records cannot go back into
       a region that has been reset and may already hold new code). Release it here rather than
       keeping its mapping and records alive for the rest of the boot. */
    hv_jit_image_free(m);
    /* The plans stay: a plan is the translation of a page's bytes, and those are the same after a
       flush. Dropping them would throw away the boot's work at its first flush. */
    reset_retrans();
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_clear(m->cpus[i]); /* they point at code that is going */
            memset(m->percpu[i].jc, 0, sizeof m->percpu[i].jc);
            m->cpus[i]->nogroup_once = 0; /* the blocks it named are going too */
        }
    memset(m->hash, 0, sizeof m->hash);
    m->nblocks = 0;
    hv_reset_block_chunks(m);
    m->nslots = 0;
    m->nslot_free = 0;
    m->slot_free_hint = 0;
    m->nxchained = 0;
    m->slot_trash_head = 0;
    if (m->free_bits) memset(m->free_bits, 0, (size_t)m->free_words * sizeof *m->free_bits);
    for (int i = 0; i < HV_JIT_SEG_SLOTS; i++) m->seg_slots_len[i] = 0;
    for (int i = 0; i < m->nram; i++) memset(m->ram[i].xhead, 0, m->ram[i].npages * sizeof *m->ram[i].xhead); /* slots restart from 0 */
    for (int s = 0; s < HV_JIT_SEG_SLOTS; s++) m->slot_inc[s].len = 0; /* the incoming lists restart with the tags */
    memset(m->slot_inc_failed, 0, sizeof m->slot_inc_failed);
    memset(m->seg_space, 0, sizeof m->seg_space);
    hv_jit_reset(&m->jit);
    m->jit.limit = hv_knob[HV_K_JITCAP] > 0 ? ((size_t)hv_knob[HV_K_JITCAP] << 20) / sizeof(uint32_t) : 0; /* MB of it to use (testing) */
    hv_jit_ring(&m->jit, hv_knob[HV_K_JITSEGS] ? (uint32_t)hv_knob[HV_K_JITSEGS] : hv_jit_default_segs(&m->jit)); /* after the limit: segments of what is used */
    /* HV_JIT_POISON: nothing old is left to run, so a stale pointer faults where it is used. */
    m->gen_checks = poison_on();
    if (m->gen_checks) hv_jit_poison(&m->jit, m->jit.base, m->jit.capacity);
}

/* The code cache as a ring: when it fills, only the oldest segment's blocks go, not every block. A full flush made
   the guest translate its whole working set again at once (a macOS 27 boot on a phone filled 1.5 GB in about three
   minutes, and every flush after that started the storm over); the blocks kept are mostly the hot ones, and the ones
   that went come back one by one as they are run.

   What can lead into the segment, and how it stops: the hash and the per-CPU front caches (rebuilt and emptied),
   the indirect-branch caches and return predictions (emptied, as a flush does), exits chained into its blocks from
   blocks elsewhere (sent back to their stubs, as hv_invalidate_code does for a page), and a CPU's chunk of space there
   (seg_epoch). Exits whose own code was there free their slots for new blocks.

   How the work is spread: the ring takes a segment back one segment before the writer needs the room
   (hv_jit_evict_due), and keeps the writer out of it until the last of this is done (hv_jit_evict_done), so only the
   hash, the caches and the choice of segment must happen in one visit. The exits chained into it and then its own
   exits' slots follow in bounded slices, the guest running between them. */

/* An eviction walks per-slot tables that are 20M entries each at a 1.8 GB cache (max_slots is two per block:
   per slot 4 B slots, 6 B target, 4 B site/stub/cond, 8 B xa, 4 B xpa/xnext/xprev and 1 B tseg, plus the
   free-slot bitmap), and slot numbers stopped being memory order the first time
   one was handed out again. So the walk is nearly all miss: tseg, xpa, the page list's two neighbours and the
   slot itself sit in arrays 80 MB apart. henge-prev.log (2026-12-03, build 8211fd2) put 4577 ms of 15
   evictions in phase 1 -- about 300 ms each, for the segment's own ~300K slots and ~78K unchained exits, 1.2M
   over the run -- which is ~0.8 us a slot: the latency of those misses, not work done in between.

   These are hints, issued a few slots early so the loads overlap instead of taking turns. A prefetch cannot
   change what the eviction does, only how long every CPU stays stopped for it. */
static inline void prefetch_slot_arrays(HvMachine *m, uint32_t idx) {
    __builtin_prefetch(&m->slots[idx], 1, 0);
    __builtin_prefetch(&m->slot_tseg[idx], 0, 0);
    __builtin_prefetch(&m->slot_xpa[idx], 0, 0);
    __builtin_prefetch(&m->slot_xnext[idx], 0, 0);
    __builtin_prefetch(&m->slot_xprev[idx], 0, 0);
    __builtin_prefetch(&m->slot_site[idx], 0, 0);
    __builtin_prefetch(&m->slot_stub[idx], 0, 0);
    __builtin_prefetch(&m->slot_cond[idx], 0, 0);
}

/* Mark a slot free for reuse by the next translation. Called with every CPU stopped (evict_begin, evict_drain),
   so the bit is set before the count that says there is one to claim, and the stop's mutex/condvar release
   publishes both to the CPUs that resume and take slots (they load free_bits/nslot_free atomically, which
   is also what keeps the claim safe once they run). */
static void slot_mark_free(HvMachine *m, uint32_t idx) {
    if (idx >= m->max_slots) return;
    m->free_bits[idx >> 6] |= UINT64_C(1) << (idx & 63);
    m->nslot_free++;
}

/* Slots taken out of the trash (translations discarded before their code was placed), for reuse. Called with every
   CPU stopped, which is what lets free_bits and nslot_free be seen to change together. */
static void drain_slot_trash(HvMachine *m) {
    for (uint32_t k = m->slot_trash_head; k;) {
        uint32_t idx = k - 1u;
        k = m->slot_xnext[idx];
        m->slot_xnext[idx] = 0;
        slot_mark_free(m, idx);
    }
    m->slot_trash_head = 0;
}

/* An eviction's first visit: it takes the segment out of the hash and empties everything that could lead a CPU into
   it without a chain, which is the part that has to happen in one stop. The exits chained into its blocks from other
   segments come after (evict_unchain), and then the slots its own exits used (evict_drain): those are slices, the
   guest running in between (HvMachine.evict_gap_us), because the ring keeps the writer out of the segment until the
   eviction is done (hv_jit_evict_done) and it does not need the room for another segment's fill.

   Why the order is safe: after this visit the hash finds nothing here and every front cache, branch cache and return
   prediction is empty, so no new chain into the segment can be made, and the code is still there (the ring does not
   write into it) -- a CPU that enters by a chain that has not been undone yet runs a translation of the guest's own
   words and leaves by its stub, where the exit is translated afresh. Only once every chain is undone (evict_unchain's
   last visit) does the slot reclaim start, and it starts in that same visit with every CPU stopped, so no CPU is
   inside the segment while its slots are handed out again. A segment's slots are recorded in seg_slots[seg] as its
   code is placed, so the drain's cursor cannot meet one that has been reused, and an entry the writer added (it does
   not, until the eviction is done) would come after evict_slots_n and be kept. */
static void evict_begin(HvMachine *m, uint64_t t0) {
    /* The translation lock from the first step to the state flip: the async worker (HV_ASYNC) is
       not one of the parked CPUs, and its publish must either be complete before the eviction
       starts or see it in flight. The lock also keeps its hash insert out of phase 0's unlinking
       and its incoming-list append out of the list steal below. The scan below runs without it, as
       before, and the unchain takes it back in batches. */
    hv_tr_lock(m, HV_TR_EVICT_BLOCKS);
    /* The oldest segment; the ring keeps the writer out of it until this eviction is done. */
    uint32_t seg = hv_jit_evict_next(&m->jit);
    m->evict_seg = seg;
    __atomic_store_n(&m->seg_space[seg], 0, __ATOMIC_RELAXED); /* refilled from here: its owner is noted anew */
    m->stats.evictions++;
    m->evict_sweep = (uint8_t)sweep_wanted();
    reset_retrans();
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_evict_clear(m->cpus[i]); /* a new salt re-keys the 8 MB of return tables in O(1) */
            m->percpu[i].jc_epoch++;        /* and the 2 MB of front-cache entries die by their epoch */
        }
    /* Phase 0: drop only the blocks in the evicted segment and unlink them from the hash table. */
    uint32_t dropped = 0;
    uint32_t first_c = m->seg_chunk_head[seg], last_c = m->seg_chunk_tail[seg];
    for (uint32_t c = first_c; c != ~0u; c = m->chunk_next[c]) {
        uint32_t len = m->chunk_len[c];
        HvBlock *arr = &m->blocks[(size_t)c * m->block_chunk];
        for (uint32_t i = 0; i < len; i++) {
            HvBlock *b = &arr[i];
            if (b->hash_prev)
                m->blocks[b->hash_prev - 1].next = b->next;
            else
                m->hash[hv_block_hash(b->va, b->pa, b->flags)] = b->next;
            if (b->next) b->next->hash_prev = b->hash_prev;
        }
        dropped += len;
        m->chunk_len[c] = 0;
    }
    if (first_c != ~0u) {
        m->chunk_next[last_c] = m->free_chunk_head;
        m->free_chunk_head = first_c;
        m->seg_chunk_head[seg] = m->seg_chunk_tail[seg] = ~0u;
    }
    m->nblocks -= (int)dropped;
    m->stats.evict_blocks += dropped;
    uint64_t t1 = mach_absolute_time();
    m->stats.evict_phase[0] += t1 - t0;
    drain_slot_trash(m);
    /* What the visits do, in this order: scan slot_tseg for the exits chained into the segment (evict_scan --
       sliced, because it reads every slot and every chained slot's placement site), group what it found
       (evict_bucket), send those exits back to their stubs (evict_unchain, the larger half of the work), and then
       free the slots this segment's own exits used (evict_drain). The tag scan is a snapshot of the slots that
       existed when the eviction began: no new chain can be made into the segment after this visit, and a slot
       whose tag goes away meanwhile is skipped by evict_unchain's re-check. */
    m->evict_scan_at = 0;
    m->evict_scan_done = 0;
    m->evict_n = 0;
    m->evict_inc_at = 0;
    m->evict_inc_n = 0;
    m->evict_slots_at = 0;
    m->evict_slots_n = m->seg_slots_len[seg];
    m->evict_late_at = 0;
    m->evict_late_seen = 0;
    m->evict_late_untagged = 0;
    m->evict_poison = poison_on();
    /* The incoming slots: the segment's own list of them (HvMachine.slot_inc, appended at
       hv_slot_target_insert since the tag was set) when it can be trusted, else the flat walk of
       every slot's tag byte (evict_scan_flat), which recovers anything a failed grow lost. The
       steal swaps the array out whole: the segment starts a fresh list in the held one's buffer,
       and nothing appends into the stolen one -- the first visit dropped the segment's blocks from
       the hash and emptied every front cache, branch cache and return prediction, so nothing can
       chain into it anew (the same snapshot property the flat walk relied on). */
    if (hv_knob[HV_K_EVICTINC] && !m->slot_inc_failed[seg]) {
        HvSlotInc *li = &m->slot_inc[seg];
        uint32_t len = li->len, cap = li->cap;
        uint32_t *v = li->v;
        li->v = m->evict_inc_held;
        li->cap = m->evict_inc_held_cap;
        li->len = 0;
        m->evict_inc_held = v;
        m->evict_inc_held_cap = cap;
        m->evict_scan_n = len;
        m->evict_inc_list = 1;
    } else {
        m->evict_inc_list = 0;
        m->evict_inc_held = NULL;
        m->evict_inc_held_cap = 0;
        m->evict_scan_n = m->nslots < m->max_slots ? m->nslots : m->max_slots;
        if (m->slot_inc_failed[seg]) m->slot_inc_failed[seg] = 0; /* the flat walk recovered it */
        m->stats.evict_inc_flat++;
        m->slot_inc[seg].len = 0; /* the flat walk reads the tags: the list would only grow stale */
    }
    __atomic_store_n(&m->evict_resume_at, 0, __ATOMIC_RELAXED); /* the dispatcher may scan at once */
    /* Optimistic, unless the writer is already at the ring's end: then it cannot place a block until this eviction hands
       the segment over, so there is nothing for a gap to let run (evict_hurry). */
    {
        size_t room = __atomic_load_n(&m->jit.end, __ATOMIC_RELAXED) - __atomic_load_n(&m->jit.used, __ATOMIC_RELAXED);
        __atomic_store_n(&m->evict_hurry, room == 0, __ATOMIC_RELAXED);
    }
    m->evict_state = 1;
    hv_tr_unlock(m);
}

static void evict_bucket(HvMachine *m);

/* The scan, in the shape the knob keeps for a segment whose list could not grow (and for
   HV_EVICT_INC=0): a flat walk of every slot's tag byte. */
static void evict_scan_flat(HvMachine *m, uint64_t deadline, uint32_t gap) {
    uint64_t t0 = mach_absolute_time();
    uint32_t idx = m->evict_scan_at, n = m->evict_scan_n, done = 0, checked = 0;
    const uint8_t mine = (uint8_t)(m->evict_seg + 1u);
    for (; idx < n; idx++) {
        uint8_t tag = __atomic_load_n(&m->slot_tseg[idx], __ATOMIC_RELAXED);
        if ((tag & ~HV_SLOT_PATCHED) == mine) {
            uint32_t *site = hv_slot_dec(m, m->slot_site[idx]);
            uint32_t seg = site ? hv_jit_seg_of(m, site) : 0u;
            /* Its site is in the segment going away: evict_drain frees that one in memory order, nothing here. */
            if (hv_knob[HV_K_EVICTOWN] && seg == m->evict_seg) {
                /* counted by the drain (dispatch.c evict_drain), which sees every own slot's tag
                   at reclaim time; counting here as well doubled the stat */
            } else {
                evict_cross = evict_grow(evict_cross, &evict_cross_cap, (size_t)m->evict_n + 1, sizeof *evict_cross);
                evict_cross_seg = evict_grow(evict_cross_seg, &evict_cross_seg_cap, (size_t)m->evict_n + 1, 1);
                evict_cross[m->evict_n] = idx;
                evict_cross_seg[m->evict_n] = (uint8_t)seg;
                m->evict_n++;
                done++;
            }
        }
        /* A slice ends between two slots: the slot above is done, its entry is in the list. Every 1024 slots the
           clock is read too, so a long run of untagged slots is still sliced. */
        if (deadline && (done - checked >= 64 || (idx & 1023) == 0)) {
            checked = done;
            if (mach_absolute_time() >= deadline) {
                idx++;
                break;
            }
        }
    }
    m->evict_scan_at = idx;
    if (idx < n) {
        m->stats.evict_phase[3] += mach_absolute_time() - t0;
        uint64_t at = gap ? mach_absolute_time() + (uint64_t)gap * 24u : 0;
        __atomic_store_n(&m->evict_resume_at, at, __ATOMIC_RELAXED);
        return;
    }
    evict_bucket(m); /* its time is the scan's: it is the last of the walk's work, all of it in this stop */
    m->stats.evict_phase[3] += mach_absolute_time() - t0;
}

/* Scan the exits chained into the evicted segment a slice at a time, from the segment's own list
   of them (HvMachine.slot_inc, stolen whole at evict_begin) instead of walking every slot's tag
   byte. The list holds what the tags held when the eviction began: nothing can chain into the
   segment anew (its blocks are out of the hash, the caches empty), an entry whose tag an
   invalidation cleared meanwhile is skipped by the read here and by evict_unchain's re-check, and
   an entry may name a slot whose tag has been set again since (the slot was freed by an earlier
   eviction's drain and handed to a new exit) -- the read is of the slot's state now, which is
   what the unchain undoes, and a second entry for the same slot is then a no-op. Each candidate
   costs the tag read and, when it names this segment, the placement-site read the flat walk paid
   per match; what it does not pay is the walk over the slots that never pointed here -- the
   2026-12-29 log (macOS 15, 1 GB JIT) shows why that is worth removing: 17.4K of the entries the
   flat walk matched per eviction were the segment's own exits, each classified by a random read
   of its site, beside some 400 real incoming ones, and the whole flat scan was 5.6 ms of every
   eviction's stops (202 ms over the boot's 36). */
static void evict_scan(HvMachine *m, uint64_t deadline, uint32_t gap) {
    uint64_t t0 = mach_absolute_time();
    uint32_t idx = m->evict_scan_at, n = m->evict_scan_n, done = 0, checked = 0;
    const uint8_t mine = (uint8_t)(m->evict_seg + 1u);
    const uint32_t *list = m->evict_inc_held;
    for (; idx < n; idx++) {
        uint32_t s = list[idx];
        uint8_t tag = __atomic_load_n(&m->slot_tseg[s], __ATOMIC_RELAXED);
        if ((tag & ~HV_SLOT_PATCHED) == mine) {
            uint32_t *site = hv_slot_dec(m, m->slot_site[s]);
            uint32_t seg = site ? hv_jit_seg_of(m, site) : 0u;
            /* Its site is in the segment going away: the drain frees that one; the entry is stale
               (the slot was freed and re-taken by an exit of this segment) or the insert raced
               nothing -- either way it is not the unchain's. */
            if (hv_knob[HV_K_EVICTOWN] && seg == m->evict_seg) {
                /* counted by the drain, as the flat walk's branch above */
            } else {
                evict_cross = evict_grow(evict_cross, &evict_cross_cap, (size_t)m->evict_n + 1, sizeof *evict_cross);
                evict_cross_seg = evict_grow(evict_cross_seg, &evict_cross_seg_cap, (size_t)m->evict_n + 1, 1);
                evict_cross[m->evict_n] = s;
                evict_cross_seg[m->evict_n] = (uint8_t)seg;
                m->evict_n++;
                done++;
            }
        }
        /* A slice ends between two entries. Every 1024 the clock is read too, so a long run of
           stale entries is still sliced. */
        if (deadline && (done - checked >= 64 || (idx & 1023) == 0)) {
            checked = done;
            if (mach_absolute_time() >= deadline) {
                idx++;
                break;
            }
        }
    }
    m->evict_scan_at = idx;
    if (idx < n) {
        m->stats.evict_phase[3] += mach_absolute_time() - t0;
        uint64_t at = gap ? mach_absolute_time() + (uint64_t)gap * 24u : 0;
        __atomic_store_n(&m->evict_resume_at, at, __ATOMIC_RELAXED);
        return;
    }
    evict_bucket(m); /* its time is the scan's: it is the last of the walk's work, all of it in this stop */
    m->stats.evict_phase[3] += mach_absolute_time() - t0;
}

/* Group the scan's finds by the segment their placement site is in -- so the rewrites to one segment's code pages
   happen together, as when the list was built in one stop. Pure array work over the list the scan built (a few ns
   an entry, against 3.6 us a slot for the reads the scan did), so it needs no slice of its own; it runs in the visit
   that finishes the scan, with every CPU stopped. */
static void evict_bucket(HvMachine *m) {
    uint32_t n = m->evict_n;
    uint32_t count[HV_JIT_SEG_SLOTS];
    uint32_t off[HV_JIT_SEG_SLOTS + 1], cursor[HV_JIT_SEG_SLOTS];
    memset(count, 0, sizeof count);
    for (uint32_t i = 0; i < n; i++) count[evict_cross_seg[i]]++;
    off[0] = 0;
    for (int s = 0; s < HV_JIT_SEG_SLOTS; s++) off[s + 1] = off[s] + count[s];
    memcpy(cursor, off, sizeof cursor);
    evict_order = evict_grow(evict_order, &evict_order_cap, (size_t)n + 1, sizeof *evict_order);
    for (uint32_t i = 0; i < n; i++) evict_order[cursor[evict_cross_seg[i]]++] = evict_cross[i];
    m->evict_inc_at = 0;
    m->evict_inc_n = n;
    m->evict_scan_done = 1;
    /* The chains are due at once: this visit's slice may be spent, and hv_evict_blocks asks for the next. */
    __atomic_store_n(&m->evict_resume_at, mach_absolute_time(), __ATOMIC_RELAXED);
}

/* The slots of a segment are random in each of the eight arrays the unchain touches, so the ask reaches
   EVICT_PF_SLOTS words out for the arrays and EVICT_PF_CODE words out for the two words the rewrite writes. */

/* Send back to their stubs the exits in other segments chained into the evicted one: each site's branch is rewritten
   to point at the stub it came from, and the slot gives up its target. In slices, like the drain, because it is the
   larger half of the work: on the phone 263K exits of a 64 MiB segment, about 800 ms with every CPU stopped, against
   about 50 ms for the segment's own slots (whose numbers are still in memory order).

   The translation lock is held per batch of slots, and only for the stores and the branch rewrites: the misses that
   find the slot's arrays and its site take most of the walk, and holding the lock across them was what made every
   publisher wait for a whole 2 ms slice (translation lock waits were 27.9% of a CPU on the phone). The scan, the
   bucket and the prefetching run without it. An invalidation (hv_invalidate_code, under the same lock) or a chain
   (chain(), under it too) can unchain or re-chain a slot between the scan and this walk: the slot's tag is read
   first, without the lock, and checked again under it, and a slot that no longer names this segment is skipped --
   what the other one did to it is the newer chain.

   The batch: one lock acquisition and release per EVICT_UNCHAIN_BATCH slots, against the old per-slot pair. The
   churn of a full region keeps every CPU publishing, and the per-slot lock made the walk pay that contention at
   every entry -- the 2026-12-24 log has 23.5 s of exits over ~5.9M entries, ~4-8 us a slot, where the same arrays'
   scan is 0.6 (its prefetch) and the contiguous drain 0.12. Holding the lock for a batch moves the same total
   wait onto the publishers in bigger pieces and takes the lock's round-trip off every slot. Nothing the walk does
   under the lock waits on another lock (the xlist unlink and the RAM lookup are lock-free), so no publisher can be
   holding something the walk needs, and the walk's own per-slot work is bounded by the slice below.

   A CPU can meet the segment while this runs -- by a chain whose site has not been reached yet -- but its code is
   intact and still a translation of the guest's own words, and the ring does not write into the segment until the
   eviction is done, so such a CPU runs the block it expected and leaves by its stub, where the exit is translated
   afresh. What must not happen is a CPU meeting code that was overwritten, and that is what the slot reclaim
   (evict_drain) waits for: it starts only in a visit where this walk is complete, with every CPU stopped. */
#define EVICT_PF_SLOTS 16u
#define EVICT_PF_CODE 8u
#define EVICT_UNCHAIN_BATCH 32u
static void evict_unchain(HvMachine *m, uint64_t deadline, uint32_t gap) {
    uint64_t t0 = mach_absolute_time();
    HvJitRegion *r = &m->jit;
    uint32_t i = m->evict_inc_at, n = m->evict_inc_n;
    static uint32_t **words; /* the sites rewritten this visit: one instruction-cache pass, not one each */
    static size_t nwords_cap;
    size_t nwords = 0;
    uint32_t unchained = 0, slot_only = 0, done = 0;
    const uint8_t mine = (uint8_t)(m->evict_seg + 1u);
    for (; i < n; ) {
        uint32_t batch = 0;
        hv_tr_lock(m, HV_TR_UNCHAIN);
        while (i < n && batch < EVICT_UNCHAIN_BATCH) {
            uint32_t idx = evict_order[i];
            /* Prefetch the slot arrays a few entries ahead (site order keeps one segment's pages hot). */
            if (i + EVICT_PF_SLOTS < n) prefetch_slot_arrays(m, evict_order[i + EVICT_PF_SLOTS]);
            if (i + EVICT_PF_CODE < n) {
                uint32_t aidx = evict_order[i + EVICT_PF_CODE];
                if (m->slot_tseg[aidx] & HV_SLOT_PATCHED) {
                    uint32_t *site = hv_slot_dec(m, m->slot_site[aidx]);
                    uint32_t *cond = hv_slot_dec(m, m->slot_cond[aidx]);
                    if (site) __builtin_prefetch(site, 1, 0);
                    if (cond) __builtin_prefetch(cond, 1, 0);
                }
            }
            /* Cross-segment only (own entries were filtered in evict_begin). What the slot was chained to, read
               without the lock: an invalidation or a chain that moved it meanwhile leaves it to that one. */
            uint8_t tag = __atomic_load_n(&m->slot_tseg[idx], __ATOMIC_ACQUIRE);
            if ((tag & ~HV_SLOT_PATCHED) != mine) { done++, batch++, i++; continue; }
            int patched = tag & HV_SLOT_PATCHED;
            uint32_t *site = hv_slot_dec(m, m->slot_site[idx]), *stub = hv_slot_dec(m, m->slot_stub[idx]);
            uint32_t *cond = hv_slot_dec(m, m->slot_cond[idx]);
            uint32_t xpa = m->slot_xpa[idx];
            /* The slot's arrays are read above, unlocked; the lock covers only its state and the rewrites. */
            if (__atomic_load_n(&m->slot_tseg[idx], __ATOMIC_ACQUIRE) != tag) { done++, batch++, i++; continue; }
            m->slot_tseg[idx] = 0;
            m->slots[idx] = 0;
            if (xpa) hv_slot_xlist_unlink(m, idx);
            unchained++;
            if (!patched) {
                slot_only++;
            } else {
                size_t before = nwords;
                if (site && stub) {
                    uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
                    if (nwords + 2 > nwords_cap) {
                        size_t cap = nwords_cap ? nwords_cap * 2 : 65536;
                        uint32_t **grown = realloc(words, cap * sizeof *grown);
                        if (!grown) abort();
                        words = grown, nwords_cap = cap;
                    }
                    /* A branch that could not reach its target still points to the stub, and one whose site no longer
                       holds a B (hv_site_is_branch: the slot was handed out again and the ring refilled the old site) is
                       not this exit's to rewrite. */
                    if (*site != insn && hv_site_is_branch(site)) {
                        hv_jit_write(r, site, &insn, 4);
                        words[nwords++] = site;
                    }
                    if (cond) {
                        uint32_t old = *cond, insn = old;
                        if (hv_branch_retarget(&insn, site - cond) && insn != old) {
                            hv_jit_write(r, cond, &insn, 4);
                            words[nwords++] = cond;
                        }
                    }
                }
                slot_only += nwords == before;
            }
            done++, batch++, i++;
            /* A slice ends between two slots, with the lock put back first. */
            if ((m->evict_slice_slots && done >= m->evict_slice_slots) ||
                (deadline && (done & 63) == 0 && mach_absolute_time() >= deadline))
                goto stop_locked;
        }
        hv_tr_unlock(m);
        if (deadline && (done & 63) == 0 && mach_absolute_time() >= deadline) {
            m->evict_inc_at = i;
            goto stop;
        }
        continue;
    stop_locked:
        hv_tr_unlock(m);
        m->evict_inc_at = i;
        goto stop;
    }
    m->evict_inc_at = i;
stop:
    m->stats.evict_unchained += unchained;
    m->stats.evict_slot_only += slot_only;
    /* The words are rewritten, not yet run: one pass over their lines before the guest runs again. */
    uint64_t t1 = mach_absolute_time();
    m->stats.evict_phase[1] += t1 - t0;
    hv_jit_finish_words(r, words, nwords);
    m->stats.evict_phase[2] += mach_absolute_time() - t1;
    if (m->evict_inc_at < n) {
        /* Not done: the guest runs until this visit is due (HvMachine.evict_resume_at, read by the dispatcher). */
        uint64_t at = gap ? mach_absolute_time() + (uint64_t)gap * 24u : 0;
        __atomic_store_n(&m->evict_resume_at, at, __ATOMIC_RELAXED);
        return;
    }
    /* Every exit into the segment is gone: the next visit may hand its slots out again, and it starts from the visit
       that stops every CPU, so no CPU is inside the segment by then. */
    m->evict_state = 2;
    __atomic_store_n(&m->evict_resume_at, mach_absolute_time(), __ATOMIC_RELAXED);
}

/* The segment's own exits' slots, freed in slices. Their code is gone (phase 0) and every chain into it is undone
   (evict_unchain), so nothing can reach them, but each slot costs a few misses in arrays tens of MB apart (its
   incoming entry in the target segment, its place in a page's list, the slot itself), and every CPU pays for them
   while it is stopped. So a visit does a bounded slice of them, and then the guest runs for a while before the next
   (the dispatcher asks for it when it is due). On the phone this was about 50 ms of a 64 MiB eviction, next to
   about 800 ms in the chains (henge.log, build 6e95877, 2026-12-04: 5.8 s of phase 1 over 7 evictions). */
static void evict_drain(HvMachine *m, uint64_t deadline, uint32_t gap) {
    uint64_t t0 = mach_absolute_time();
    uint32_t seg = m->evict_seg;
    uint32_t *ss = m->seg_slots[seg];
    uint32_t nss = m->evict_slots_n;
    uint32_t i = m->evict_slots_at, done = 0;
    while (i < nss) {
        /* The slot arrays a few places ahead are prefetched. */
        if (i + 16 < nss) prefetch_slot_arrays(m, ss[i + 16]);
        uint32_t idx = ss[i];
        /* The source block is gone. Its patch sites and addend are initialized
           again when the translator takes the slot. Only live links need undoing. */
        uint8_t tag = m->slot_tseg[idx];
        if (tag) {
            hv_slot_target_remove(m, idx);
            m->slots[idx] = 0;
            /* What the flat scan used to count here (own exits whose tag named this segment at scan
               time; the list walk never sees them, the drain does, and a tag an invalidation cleared
               meanwhile is a count the scan would have missed too). */
            if ((tag & ~HV_SLOT_PATCHED) == m->evict_seg + 1u) m->stats.evict_own++;
        }
        /* Its page's list entry is undone whether or not the tag was still set: a slot whose tag a chain or an
           invalidation cleared is still a node of that list (slot_xpa names it), and a freed slot that is handed out
           again has its links cleared by the translator while the list keeps pointing at it -- the next unlink then
           splices a stranger out of the list, and the exits left on it are never unchained when their page is
           written. hv_slot_xlist_unlink is a no-op when slot_xpa is 0. */
        if (m->slot_xpa[idx]) hv_slot_xlist_unlink(m, idx);
        /* The slot was this segment's own, so its exit went with the code: free for the next translation.
           Its cross-page addend is cleared with it: the slot handed out again may be another exit's, and
           placement gives its own (translate.c), but nothing else reads a freed slot's before it is placed. */
        m->slot_xa[idx] = 0;
        slot_mark_free(m, idx);
        i++;
        done++;
        if (m->evict_slice_slots && done >= m->evict_slice_slots) break;
        if (deadline && (done & 63) == 0 && mach_absolute_time() >= deadline) break;
    }
    m->evict_slots_at = i;
    if (i < nss) {
        /* Not done: the guest runs until this visit is due (HvMachine.evict_resume_at, read by the dispatcher). */
        m->stats.evict_phase[1] += mach_absolute_time() - t0;
        uint64_t at = gap ? mach_absolute_time() + (uint64_t)gap * 24u : 0;
        __atomic_store_n(&m->evict_resume_at, at, __ATOMIC_RELAXED);
        return;
    }
    /* Every slot whose value names a block in the segment being taken back must go back to its stub
       before the segment is handed back: the ring fills it next and the old address can come to
       lie in the middle of a block. Two kinds are left here: a slot chained into the segment
       after the scan passed it (its tag still carries the segment), and a slot
       whose tag was cleared or named another segment while its value still points into this one
       (the tag and the value disagree, which a tag scan alone would not catch). Both
       go: the site's B back to its stub (the slot's value no longer names a live block), the
       slot cleared, the tag removed and the page list unlinked. The loop reads every slot's value
       as well as its tag, so a slot the scan or the tag missed is still taken out. It is sliced
       like the drain before it: the sweep reads up to every slot the cache ever handed out, and
       keeping a whole segment hand-back in one stop is what made an eviction a 100 ms stop. */
    if (m->evict_sweep) {
        const uint8_t mine = (uint8_t)(seg + 1u);
        uint32_t *words[256];
        size_t nwords = 0;
        const uint64_t seg_base = (uint64_t)(uintptr_t)(m->jit.base + (size_t)seg * m->jit.seg_words);
        const uint64_t seg_end = seg_base + (uint64_t)m->jit.seg_words * 4;
        const uint32_t limit = m->nslots < m->max_slots ? m->nslots : m->max_slots;
        uint32_t idx = m->evict_late_at, seen = 0;
        int split = 0;
        for (; idx < limit; idx++) {
            if (idx + 16 < limit) {
                __builtin_prefetch(&m->slots[idx + 16], 0, 0);
                __builtin_prefetch(&m->slot_tseg[idx + 16], 0, 0);
            }
            uint8_t tag = m->slot_tseg[idx];
            int tagged = (tag & ~HV_SLOT_PATCHED) == mine;
            uint64_t val = (uint64_t)(uintptr_t)hv_slot_dec(m, m->slots[idx]);
            int valued = val >= seg_base && val < seg_end;
            if (!tagged && !valued) {
                seen++;
                if ((m->evict_slice_slots && seen >= m->evict_slice_slots) ||
                    (deadline && (seen & 1023) == 0 && mach_absolute_time() >= deadline)) {
                    idx++;
                    split = 1;
                    break;
                }
                continue;
            }
            uint32_t *site = hv_slot_dec(m, m->slot_site[idx]), *stub = hv_slot_dec(m, m->slot_stub[idx]);
            uint32_t *cond = hv_slot_dec(m, m->slot_cond[idx]);
            uint32_t xpa = m->slot_xpa[idx];
            if (tag) hv_slot_target_remove(m, idx);
            m->slots[idx] = 0;
            if (xpa) hv_slot_xlist_unlink(m, idx);
            if (valued && !tagged) m->evict_late_untagged++;
            if (m->evict_late_seen++ < 4)
                fprintf(stderr, "hengevm: eviction: slot %u %s segment %u (tag %x, value %llx, site %p, stub %p)\n",
                        idx, valued ? "still held a block in" : "was still chained into", seg, tag,
                        (unsigned long long)val, (void *)site, (void *)stub);
            if (site && stub) {
                uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
                if (*site != insn && hv_site_is_branch(site)) {
                    hv_jit_write(&m->jit, site, &insn, 4);
                    words[nwords++] = site;
                }
                if (cond) {
                    insn = *cond;
                    if (hv_branch_retarget(&insn, site - cond)) {
                        hv_jit_write(&m->jit, cond, &insn, 4);
                        words[nwords++] = cond;
                    }
                }
            }
            if (nwords + 2 > sizeof words / sizeof *words) hv_jit_finish_words(&m->jit, words, nwords), nwords = 0;
            seen++;
            if ((m->evict_slice_slots && seen >= m->evict_slice_slots) ||
                (deadline && (seen & 1023) == 0 && mach_absolute_time() >= deadline)) {
                idx++;
                split = 1;
                break;
            }
        }
        if (nwords) hv_jit_finish_words(&m->jit, words, nwords);
        m->stats.evict_phase[1] += mach_absolute_time() - t0;
        if (split) {
            m->evict_late_at = idx;
            uint64_t at = gap ? mach_absolute_time() + (uint64_t)gap * 24u : 0;
            __atomic_store_n(&m->evict_resume_at, at, __ATOMIC_RELAXED);
            return;
        }
        m->evict_late_at = 0;
        if (m->evict_late_seen)
            fprintf(stderr, "hengevm: eviction: %u slots still named segment %u after its tags were scanned (%u by value only): unchained\n",
                    m->evict_late_seen, seg, m->evict_late_untagged);
    } else {
        m->stats.evict_sweep_skipped++; /* the net was not asked for; the stats line says how often */
    }
    /* Done: the entries added to the segment since this eviction began (none while the ring keeps the writer out;
       the tests place code here to check it is kept) move to the front and are the next eviction's. */
    uint32_t added = m->seg_slots_len[seg] - nss;
    if (added) memmove(ss, ss + nss, (size_t)added * sizeof *ss);
    m->seg_slots_len[seg] = added;
    drain_slot_trash(m); /* what was discarded while the guest ran */
    if (m->evict_poison) { /* HV_JIT_POISON: anything still leading into the segment faults there */
        m->gen_checks = 1;
        hv_jit_poison(&m->jit, m->jit.base + (size_t)seg * m->jit.seg_words, m->jit.seg_words);
    }
    /* The return tables, the branch caches and the front caches again, before the segment is handed
       to the writer: a call in a block the guest ran in the segment during the eviction (the code is
       still there, and the ring keeps the writer out) pushed its return entry after the first visit
       re-keyed the tables, and its address is the host code after the call, in this segment. Filled
       again, that address is another block's middle: a return that still finds its tag would jump
       there. Nothing names the segment by now: every chain into it is undone and its slots freed,
       and every CPU is parked. The return tables get a new salt and the front cache a new epoch
       (the cheap way, as at the first visit); the branch caches are emptied here too, for any entry
       a CPU filled while the eviction ran. */
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) {
            hv_ijc_reset(m->cpus[i], 0);
            hv_ijc_reset(m->cpus[i], 1);
            hv_ret_evict_clear(m->cpus[i]);
            m->percpu[i].jc_epoch++;
        }
    hv_tr_lock(m, HV_TR_EVICT_BLOCKS); /* the async worker's placement may not straddle the handover */
    m->evict_state = 0;
    __atomic_store_n(&m->evict_resume_at, 0, __ATOMIC_RELAXED);
    hv_jit_evict_done(&m->jit); /* the writer may have the segment from here; its filling comes next */
    __atomic_store_n(&m->evict_hurry, 0, __ATOMIC_RELAXED); /* room again (the segment just came back): gaps are worth it */
    hv_tr_unlock(m);
}

void hv_evict_blocks(HvMachine *m) {
    HvJitRegion *r = &m->jit;
    if (!r->seg_words || r->too_big) {
        m->stats.flush_full++;
        m->evict_state = 0;
        hv_tr_lock(m, HV_TR_EVICT_BLOCKS); /* the flush's callers' guarantee, taken here now that evict_begin holds its own */
        hv_flush_blocks(m);
        hv_tr_unlock(m);
        return;
    }
    uint64_t t0 = mach_absolute_time();
    uint64_t slice = (uint64_t)m->evict_slice_us * 24u; /* 24 ticks a microsecond */
    /* A gap is only worth anything while the guest can place a block in it: it fills the segment the eviction is going
       to hand over, and that filling is what pays for the wall time the slice costs. Once the writer has run out of
       room, no gap lets the guest run until the segment is handed over, so the writer says when it is out
       (HvMachine.evict_hurry) and the visits follow one another at once (gap 0) -- but each is still a slice, so
       the stop a visit costs stays bounded rather than finishing the rest of the segment in one go (the 183.8 ms
       longest visit of the log). */
    int hurry = __atomic_load_n(&m->evict_hurry, __ATOMIC_RELAXED) != 0;
    /* A hurry (the writer is out of room) drops only the gaps: the visit is still a slice, so an eviction
       never holds every CPU for the rest of a segment's chains in one stop (the 183.8 ms visit of the log). */
    uint64_t deadline = slice ? t0 + slice : 0;
    uint32_t gap = hurry ? 0u : m->evict_gap_us;
    m->stats.evict_slices++;
    if (hurry) m->stats.evict_hurried++;
    if (!m->evict_state) evict_begin(m, t0);
    /* An eviction's visits build its work list first (evict_scan), then undo the chains it names (evict_unchain),
       then free the segment's own slots (evict_drain). Each takes what is left of this visit's slice; the guest runs
       until the next visit is due in between. */
    if (!m->evict_background) {
        if (m->evict_state == 1 && !m->evict_scan_done) {
            if (m->evict_inc_list) evict_scan(m, deadline, gap);
            else evict_scan_flat(m, deadline, gap);
        }
        /* The dispatcher undoes the chains with the guest running (evict_unchain_now); a caller that drives this itself
           (the tests) has no dispatcher, so it is finished here. Only the slot reclaim needs every CPU parked. */
        if (m->evict_state == 1 && m->evict_scan_done && (!deadline || mach_absolute_time() < deadline))
            evict_unchain(m, deadline, gap);
    }
    if (m->evict_state == 2 && (!deadline || mach_absolute_time() < deadline)) evict_drain(m, deadline, gap);
    uint64_t dt = mach_absolute_time() - t0;
    m->stats.evict_ticks += dt;
    if (dt > m->stats.evict_visit_max) m->stats.evict_visit_max = dt; /* the longest one CPU stop the ring cost */
}

/* Ask for room: an eviction, unless something wants (or the ring needs) a full flush. An eviction already
   between its visits (state 1) needs no stop: its scan and chains run in the dispatcher's visits between the
   guest's blocks (evict_unchain_now), and only starting one (state 0) and the slot reclaim (state 2) go
   through stop_the_world. */
static void request_evict(HvMachine *m) {
    if (__atomic_load_n(&m->evict_state, __ATOMIC_RELAXED) == 1) return;
    int none = 0;
    __atomic_compare_exchange_n(&m->flush_pending, &none, m->jit.seg_words ? HV_FLUSH_EVICT : 1, 0, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
}

/* Undo the chains into the segment being taken back without stopping the other CPUs: its code is still intact (the
   ring keeps the writer out until hv_jit_evict_done) and a rewritten site is a valid branch either way, which is what
   chain() already relies on for a live block. A CPU that meets the segment meanwhile runs the translation it expected
   and leaves by its stub, where the exit is translated afresh. Only the slot reclaim (evict_drain) needs every CPU
   parked. The eviction's own lock (evict_mu) is taken with a try so another CPU already in this walk is not waited
   on; the translation lock is only taken inside evict_unchain, per slot, so publishing and chaining never wait for
   the walk's misses or for a whole slice. A hurry (the writer has no room) only drops the gaps: the visit stays a
   slice, so no eviction finishes the rest of a segment in one stop. */
static void evict_unchain_now(HvMachine *m) {
    if (m->evict_state != 1) return;
    /* A full flush drops everything this would walk; let it have the CPUs first. */
    if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) ||
        __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) return;
    if (pthread_mutex_trylock(&m->evict_mu) != 0) return; /* another CPU is in this walk; this comes round again */
    uint64_t t0 = mach_absolute_time();
    int hurry = __atomic_load_n(&m->evict_hurry, __ATOMIC_RELAXED) != 0; /* the writer has no room: nothing to run in a gap */
    uint64_t slice = (uint64_t)m->evict_slice_us * 24u;
    uint64_t deadline = slice ? t0 + slice : 0;
    m->stats.evict_slices++;
    /* The scan reads each chained slot's placement site, an array 80 MB away, 100-260K times a segment. It ran in
       the stop the ring began with (15.1 ms longest in the 2026-12-11 field log); here it runs with the guest
       running, in the same slice as the chains it finds. Nothing can add a bit to the bitmap meanwhile: the
       segment's blocks are already out of the hash and no chain can be made into them. */
    if (!m->evict_scan_done) {
        if (m->evict_inc_list) evict_scan(m, deadline, hurry ? 0u : m->evict_gap_us);
        else evict_scan_flat(m, deadline, hurry ? 0u : m->evict_gap_us);
        if (m->evict_state != 1 || !m->evict_scan_done) goto out; /* the scan used the slice */
        if (deadline && mach_absolute_time() >= deadline) goto out;
    }
    evict_unchain(m, deadline, hurry ? 0u : m->evict_gap_us);
out:
    m->stats.evict_ticks += mach_absolute_time() - t0;
    pthread_mutex_unlock(&m->evict_mu);
    if (m->evict_state == 2) request_evict(m); /* the slot reclaim does need the stop */
}

void hv_evict_run(HvMachine *m) { evict_unchain_now(m); }

/* Parked: not running guest code, nor using its TLB, so other CPUs need not
   wait for it (TLBIs, a flush). It catches up with requests on the way back. */
static void park(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    __atomic_store_n(&p->tlb_live, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
    hv_cpu_ack_wake(cpu); /* a CPU asleep waiting for this one's acknowledgement need not wait any more */
}

static void unpark(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    HvMachine *m = cpu->m;
    /* A flush rewrites every CPU's branch caches and their salts, taking "parked"
       to mean nobody is using them. So not back while one runs: hv_cpu_process_requests
       below may reach them, and a salt read before the flush and stored after it
       brings the entries of dropped translations back to life. */
    for (;;) {
        __atomic_store_n(&p->active, 1, __ATOMIC_SEQ_CST);
        if (!__atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) break;
        __atomic_store_n(&p->active, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_lock(&m->stw_mu);
        while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
        pthread_mutex_unlock(&m->stw_mu);
    }
    if (m->cpu_became_active) m->cpu_became_active();
    __atomic_store_n(&p->tlb_live, 1, __ATOMIC_SEQ_CST);
    hv_cpu_process_requests(cpu); /* what came in while it was parked */
}

static uint32_t block_flags(HvCpu *cpu) {
    uint32_t flags = cpu->el ? HV_BLOCK_EL1 : 0;
    if (cpu->el && cpu->spsel) flags |= HV_BLOCK_SPX;
    if (cpu->el && (cpu->pstate_extra & HV_PSTATE_PAN) && !(cpu->pstate_extra & HV_PSTATE_UAO)) flags |= HV_BLOCK_PAN;
    uint32_t fpen = (cpu->cpacr_el1 >> 20) & 3;
    if (fpen == 0 || fpen == 2 || (fpen == 1 && cpu->el == 0)) flags |= HV_BLOCK_FPOFF;
    if ((cpu->sctlr_el1 >> 14) & 1) flags |= HV_BLOCK_DZE;
    if ((cpu->sctlr_el1 >> 26) & 1) flags |= HV_BLOCK_UCI;
    return flags;
}


/* Finding a block is lock-free (blocks are only ever added, with a release
   store, until a flush, which stops every CPU); making one takes the
   translation lock. Returns NULL if translations must be dropped first
   (m->flush_pending is set: the dispatcher does that, then tries again). */
#define hash_of hv_block_hash
#define find hv_block_find
/* HV_BLOCK_DUMP=file: every 64th (HV_BLOCK_DUMP_EVERY) translated block (guest and host words) for
   bench/hvdis.py, to see what the translator makes of real code. */
static void block_dump(const HvBlock *b, const uint32_t *code) {
    static FILE *f;
    static int on = -1;
    static uint32_t count, every = 64; /* HV_BLOCK_DUMP_EVERY: the sampling */
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (on < 0) {
        const char *path = getenv("HV_BLOCK_DUMP");
        on = path && (f = fopen(path, "wb")) != NULL;
        if (getenv("HV_BLOCK_DUMP_EVERY")) every = (uint32_t)atoi(getenv("HV_BLOCK_DUMP_EVERY"));
        if (!every) every = 1;
    }
    if (!on || __atomic_add_fetch(&count, 1, __ATOMIC_RELAXED) % every) return;
    uint64_t head[3] = {b->va, b->ninsns, 0};
    const uint32_t *w = b->code;
    uint32_t n = hv_translate_last_words();
    head[2] = n;
    pthread_mutex_lock(&mu);
    fwrite(head, 8, 3, f);
    fwrite(code, 4, b->ninsns, f);
    fwrite(w, 4, n, f);
    fflush(f);
    pthread_mutex_unlock(&mu);
}

void hv_tr_lock(HvMachine *m, int owner) {
    if (pthread_mutex_trylock(&m->tr_mu) == 0) {
        if (m->stats_interval) {
            __atomic_store_n(&m->tr_owner, (uint32_t)owner, __ATOMIC_RELAXED);
            m->tr_hold_t0 = mach_absolute_time();
        }
        return;
    }
    uint64_t w0 = m->stats_interval ? mach_absolute_time() : 0;
    uint32_t who = m->stats_interval ? __atomic_load_n(&m->tr_owner, __ATOMIC_RELAXED) : 0;
    int got = 0;
    /* Brief user-space spin before falling back to syscalls when another CPU is mid-publish. */
    for (int spin = 1; spin <= 128 && !got; spin++) {
#if defined(__aarch64__)
        __asm__ volatile("yield");
#endif
        if ((spin & 7) == 0) got = pthread_mutex_trylock(&m->tr_mu) == 0;
    }
    for (int y = 0; y < 8 && !got; y++) {
        sched_yield();
        got = pthread_mutex_trylock(&m->tr_mu) == 0;
    }
    if (!got) pthread_mutex_lock(&m->tr_mu);
    if (m->stats_interval) {
        uint64_t waited = mach_absolute_time() - w0;
        m->stats.tr_waits++;
        m->stats.tr_wait_ticks += waited;
        if (who >= HV_TR_COUNT) who = HV_TR_OTHER;
        __atomic_fetch_add(&m->stats.tr_waits_by[who], 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&m->stats.tr_wait_ticks_by[who], waited, __ATOMIC_RELAXED);
        __atomic_store_n(&m->tr_owner, (uint32_t)owner, __ATOMIC_RELAXED);
        m->tr_hold_t0 = mach_absolute_time();
    }
}

void hv_tr_unlock(HvMachine *m) {
    if (m->stats_interval) {
        uint64_t held = mach_absolute_time() - m->tr_hold_t0;
        uint32_t who = __atomic_load_n(&m->tr_owner, __ATOMIC_RELAXED);
        __atomic_store_n(&m->tr_owner, 0, __ATOMIC_RELAXED);
        if (who >= HV_TR_COUNT) who = HV_TR_OTHER;
        __atomic_fetch_add(&m->stats.tr_hold_ticks[who], held, __ATOMIC_RELAXED);
    }
    pthread_mutex_unlock(&m->tr_mu);
}

HvBlock *hv_alloc_block_in_seg(HvMachine *m, uint32_t seg) {
    uint32_t c = m->seg_chunk_tail[seg];
    if (c == ~0u || m->chunk_len[c] >= m->block_chunk) {
        c = m->free_chunk_head;
        if (c == ~0u) return NULL;
        m->free_chunk_head = m->chunk_next[c];
        m->chunk_len[c] = 0;
        m->chunk_seg[c] = (uint16_t)seg;
        m->chunk_next[c] = ~0u;
        if (m->seg_chunk_head[seg] == ~0u) m->seg_chunk_head[seg] = c;
        else m->chunk_next[m->seg_chunk_tail[seg]] = c;
        m->seg_chunk_tail[seg] = c;
    }
    return &m->blocks[(size_t)c * m->block_chunk + m->chunk_len[c]++];
}

/* HV_REVIVE: the sum of a block's guest instructions (0: no sum, for a block published while its page was being
   written). Read while the page counts the translation and it is under the generation read before the code, so a block
   whose sum matches must have been made from the instructions now in the page. */
static inline uint64_t code_sum(const uint32_t *code, uint32_t n) {
    uint64_t s = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < n; i++) s = (s ^ code[i]) * 0x100000001b3ull;
    return s ? s : 1;
}

/* HV_REVIVE: a stale block of the same VA, PA and flags whose instructions still sum to what it was made from. */
static HvBlock *find_stale(HvMachine *m, uint32_t h, uint64_t va, uint64_t pa, uint32_t flags, uint32_t gen,
                           const uint32_t *code, uint32_t avail, int *changed) {
    for (HvBlock *b = __atomic_load_n(&m->hash[h], __ATOMIC_ACQUIRE); b; b = __atomic_load_n(&b->next, __ATOMIC_ACQUIRE)) {
        if (b->va != va || b->pa != pa || b->flags != flags || b->gen == gen) continue;
        uint64_t sum = (uint64_t)b->sum_hi << 32 | b->sum_lo;
        if (!sum || b->ninsns > avail) continue;
        if (code_sum(code, b->ninsns) == sum) return b;
        *changed = 1; /* the page was written after all: what is there now is different code */
    }
    return NULL;
}

/* The exec tag the TLB holds for va's page, or HV_TLB_INVALID when it has no entry for it (a page
   mapped smaller than the TLB's 16 KB, which tlb_fill does not take). A block is remembered with
   the tag of the moment it was entered, so that a later pass can tell "the same page, where it
   was" from "the same virtual address, however it is mapped now" with one compare. */
static uint64_t front_key(HvCpu *cpu, uint64_t va) {
    const HvTlbEntry *t = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, cpu->el));
    uint64_t key = hv_exec_key(va & ~((1ull << HV_TLB_PAGE_BITS) - 1), t->addend);
    return __atomic_load_n(&t->exec_tag, __ATOMIC_RELAXED) == key ? key : HV_TLB_INVALID;
}

/* Put a block in the front cache, with the tag the page is mapped under now. */
static void front_put(HvCpu *cpu, __typeof__(cpu->pc_state->jc[0]) *jc, uint32_t j, uint64_t va, HvBlock *b) {
    jc[j].b = b;
    jc[j].key = front_key(cpu, va);
    jc[j].epoch = cpu->pc_state->jc_epoch;
    __atomic_store_n(&jc[j].va, va, __ATOMIC_RELAXED); /* last: a reader takes the VA for the rest being its own */
}

/* The block to enter at va without fetching the page it is in, or NULL when the fetch has to
   happen (nothing cached, another page mapped there now, the page's code changed, or the entry
   could not be made executable). `*pa` receives the block's physical address.
   What a fetch would have answered: the TLB's exec tag for the page, read here rather than
   compared against a freshly computed one, and the page's generation. If the page is still mapped
   where it was when the block was entered, the block is the block for it. */
static HvBlock *front_hit(HvCpu *cpu, uint64_t va, uint32_t flags, uint64_t *pa) {
    __typeof__(cpu->pc_state->jc[0]) *jc = cpu->pc_state->jc;
    uint32_t j = (uint32_t)((va >> 2) ^ (va >> 18) ^ ((uint64_t)flags << 13)) & ((1u << HV_JC_BITS) - 1);
    if (__atomic_load_n(&jc[j].va, __ATOMIC_RELAXED) != va) return NULL; /* another VA took the slot */
    if (jc[j].epoch != cpu->pc_state->jc_epoch) return NULL; /* an eviction emptied the cache since it was filled */
    HvBlock *b = jc[j].b;
    uint64_t key = jc[j].key;
    if (key == HV_TLB_INVALID) return NULL;
    const HvTlbEntry *t = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, cpu->el));
    if (__atomic_load_n(&t->exec_tag, __ATOMIC_RELAXED) != key) return NULL; /* another page there, or not executable */
    if (b->flags != flags) return NULL;
    if (__atomic_load_n(&b->ram->page_gen[hv_block_pg(b)], __ATOMIC_ACQUIRE) != b->gen) return NULL; /* its code changed */
    *pa = b->pa;
    return b;
}

/* Mark every live block of this key dead (`keep` excepted): a one-shot plain translation supersedes
   the grouped block(s) of the key. A dead block stays in its bucket's chain -- so eviction still
   unlinks it normally -- but its flags no longer equal any lookup's, which skips it in find(),
   front_hit() and find_stale(), and its segment drops it. Caller holds tr_mu. */
static void retire_key(HvMachine *m, uint32_t h, uint64_t va, uint64_t pa, uint32_t flags, uint32_t gen, const HvBlock *keep) {
    for (HvBlock *p = m->hash[h]; p; p = p->next) {
        uint16_t pf = p->flags;
        if (pf != flags || p == keep) continue;
        if (p->va == va && p->pa == pa && p->gen == gen)
            __atomic_store_n(&p->flags, (uint16_t)(pf | HV_BLOCK_DEAD), __ATOMIC_RELEASE);
    }
}

/* macOS 27's iBootStage1 and the iBootStage2 it loads over itself (mBoot-20457) assert
   that usable RAM is at least 2 GB and panic before their banner with 2 GB or less
   (iBoot Panic b52410ccdddf740:497). iBootStage1 is linked at 0x7006c000 and its check
   is the block at 0x7007adbc, translated once by the boot CPU. iBootStage2 replaces it
   at the same base and repeats the check; its copy is not at the same address, so any
   page of an iBoot stage executing at EL1 low VA is scanned for the instruction pair.
   The same Stage2 page patch also fixes the 2 GB allocator panic
   (iBoot Panic 12fee2c9d9c358a:703): it moves the free span into the unused
   [0xD1400000, 0xE0A00000) hole and cuts the kernelcache reservation from 480 MB to
   128 MB. Only mBoot-20457 iBoot images are matched (iboot_is_macos27 in
   core/machine.c), so earlier releases' iBoot, which boots at 2 GB without the patch,
   is left alone. Patch in guest RAM before its block is looked up so the translation
   sees the patched bytes. HV_IBOOT_PATCH=0 turns it off. */
static void iboot_maybe_patch(HvCpu *cpu, uint64_t va, uint64_t pa) {
    const char *v = getenv("HV_IBOOT_PATCH");
    if (v && (!*v || !atoi(v))) return;
    HvRam *r = hv_ram_lookup(cpu->m, pa);
    if (!r || r->pa != 0x70000000ull || r->size >= 0x80a00000ull) return;
    if (va == 0x7007adbcull && pa == 0x7007adbcull && hv_iboot_stage1_patch(r->host, r->size, r->pa)) {
        fprintf(stderr, "hengevm: iBootStage1: patched the 2 GB usable-RAM check at %llx (guest RAM %llu MB)\n",
                (unsigned long long)0x7007adc0ull, (unsigned long long)(r->size >> 20));
        return;
    }
    /* iBootStage2 loaded over Stage1 at 0x7006c000 keeps the check somewhere in its own
       image (and Stage1's page may already have been scanned). Patch the page of the
       low-VA EL1 block about to be translated. */
    if (cpu->el == 1 && !(va >> 55) && va >= 0x70000000ull && va < 0x71000000ull) {
        int n = hv_iboot_patch_low_ram_page(r->host, r->size, r->pa, pa & ~0x3fffull);
        if (n)
            fprintf(stderr, "hengevm: iBoot: patched %d 2 GB boot fixup%s at %llx (guest RAM %llu MB)\n",
                    n, n == 1 ? "" : "s", (unsigned long long)(pa & ~0x3fffull),
                    (unsigned long long)(r->size >> 20));
    }
}

static HvBlock *lookup(HvCpu *cpu, uint64_t va, uint64_t pa, uint32_t flags, const uint32_t *code, uint32_t avail) {
    HvMachine *m = cpu->m;
    int failed = 0;
    int once = cpu->nogroup_once == va + 1; /* a group's permanent miss named this PC: translate it plain once */
    uint32_t j = (uint32_t)((va >> 2) ^ (va >> 18) ^ ((uint64_t)flags << 13)) & ((1u << HV_JC_BITS) - 1);
    __typeof__(cpu->pc_state->jc[0]) *jc = cpu->pc_state->jc;
    HvBlock *c = !once && jc[j].va == va && jc[j].epoch == cpu->pc_state->jc_epoch ? jc[j].b : NULL;
    if (c && c->pa == pa && c->flags == flags && c->ram->page_gen[hv_block_pg(c)] == c->gen) return c;
    uint32_t h = hash_of(va, pa, flags);
    HvRam *ram = hv_ram_lookup(m, pa);
    uint64_t pg = (pa - ram->pa) >> HV_TLB_PAGE_BITS;
    uint32_t gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
    HvBlock *b = find(m, h, va, pa, flags, gen);
    if (b && (!once || (b->maker & HV_MAKER_NOGROUP))) {
        if (once) {
            cpu->nogroup_once = 0;
            hv_tr_lock(m, HV_TR_RETIRE);
            retire_key(m, h, va, pa, flags, gen, b);
            hv_tr_unlock(m);
        }
        front_put(cpu, jc, j, va, b);
        return b;
    }
    /* The ring has no room until the eviction in flight ends (evict_hurry, still in state 1): a block already in the
       hash is above, but decoding one that has to be placed would only fail -- the dispatcher runs that eviction's
       next visit between this return and the next try. */
    if (__atomic_load_n(&m->evict_state, __ATOMIC_RELAXED) == 1 &&
        __atomic_load_n(&m->evict_hurry, __ATOMIC_RELAXED))
        return NULL;

    if (m->flush_pending) goto flush_unlocked;
    /* This mapping's translation anchor (core/anchor.c), for user blocks: discovered once per run
       (the registry answers after), so the plan this translation records -- and the replay lookup
       below -- are keyed by the mapping-relative address that survives a boot and a process. */
    int user_block = !(flags & HV_BLOCK_EL1);
    if (user_block && !once) (void)hv_anchor_for_block(cpu, va, 1);
    /* Writes to this page must take the slow path from now on so we notice them:
       before its code is read (so a write after that, or the IC IVAU after it,
       invalidates what we make), and without the lock (it may scan every CPU's
       TLB; two CPUs doing it at once is harmless). */
    /* HV_SMC_FINE: counted as translating this page before its code is read, until the block's part of the page is
       noted (hv_code_written: a write that finds neither drops nothing). */
    __atomic_add_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
    int new_code_page = !__atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED);
    if (new_code_page) {
        __atomic_store_n(&ram->code_pages[pg], 1, __ATOMIC_SEQ_CST); /* before the TLBs: see the end of tlb_fill */
        m->stats.code_protects++;
        for (int i = 0; i < m->ncpus; i++) /* in every CPU's TLB, or a write from another CPU goes unnoticed */
            if (m->cpus[i]) hv_tlb_protect_code_page(m->cpus[i], ram, pg);
        gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
        if (ram->code_hash) hv_code_check_note(ram, pg);
    }
    /* An app block whose mapping came up after the image restore can still have its native words
       in the retained image: match its bytes at the in-page offset and put the record back in
       place, as a replay of its own placed code instead of its plan. */
    if (user_block && !once && code && avail) {
        HvBlock *ib = NULL;
        if (hv_jit_image_user_restore(m, cpu, va, pa, flags, gen, ram, code, avail,
                                      (uint8_t)(cpu->index + 1), &ib) && ib) {
            __atomic_or_fetch(&ram->smc[pg].mask,
                              hv_code_bits((pa - ram->pa) & ((1ull << HV_TLB_PAGE_BITS) - 1), 4ull * ib->ninsns),
                              __ATOMIC_SEQ_CST);
            __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
            front_put(cpu, jc, j, va, ib);
            return ib;
        }
    }
    /* HV_REVIVE: a write to a page drops its blocks, and a guest JIT rewrites pages whose functions are running all the
       time; most of those translations are made again from the same instructions. Look for a stale one of the same VA,
       PA and flags whose instructions still sum to what it was made from, and give it the present generation instead of
       translating it again. Its exits into the page were put on the page's list when they were chained (chain(),
       hv_translate_commit_slots), so dropping the page sent every exit into it back to its stub and a revived block is
       only reached where chain() has checked since. */
    if (hv_knob[HV_K_REVIVE] && !once) {
        int changed = 0;
        HvBlock *s = find_stale(m, h, va, pa, flags, gen, code, avail, &changed);
        if (s) {
            __atomic_or_fetch(&ram->smc[pg].mask, hv_code_bits((pa - ram->pa) & ((1ull << HV_TLB_PAGE_BITS) - 1), 4ull * s->ninsns), __ATOMIC_SEQ_CST);
            __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
            hv_tr_lock(m, HV_TR_REVIVE);
            b = find(m, h, va, pa, flags, gen); /* another CPU may have made it by now */
            if (!b) {
                if (m->flush_pending) goto flush; /* the lock goes with it */
                __atomic_store_n(&s->gen, gen, __ATOMIC_RELEASE);
                m->stats.revived++;
                b = s;
            }
            hv_tr_unlock(m);
            front_put(cpu, jc, j, va, b);
            return b;
        }
        if (changed) m->stats.revive_changed++;
    }
    /* Translate without the lock, into this thread's buffer... */
    HvBlock nb = {.va = va, .pa = pa, .flags = flags, .gen = gen, .ram = ram,
                  .maker = (uint8_t)(cpu->index + 1) | (uint8_t)(once ? HV_MAKER_NOGROUP : 0),
                  .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)};
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
    uint8_t phase0 = cpu->pc_state ? cpu->pc_state->phase : 0;
    if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, HV_PHASE_TRANSLATE, __ATOMIC_RELAXED);
    /* Persistent cache first: when this boot kept a plan for exactly these bytes at this VA and PA,
       placement has it again without decoding one instruction. Anything else translates as before.
       A one-shot plain block skips the cache (its plan may hold groups) and is marked so. */
    int replayed = 1;
    if (once) {
        failed = hv_translate_emit_nogroup(m, &nb, code, avail) != 0;
    } else {
        replayed = hv_translate_replay(m, &nb, code, avail);
        failed = replayed < 0 || (replayed > 0 && hv_translate_emit(m, &nb, code, avail) != 0);
        if (m->stats_interval && replayed == 0) m->stats.cache_replays++;
    }
    if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, phase0, __ATOMIC_RELAXED);
    /* HV_SMC_FINE: the 256-byte parts this block's instructions lie in, noted before the count goes (a write that
       finds neither the bits nor a translation under way drops nothing). */
    if (!failed) __atomic_or_fetch(&ram->smc[pg].mask, hv_code_bits((pa - ram->pa) & ((1ull << HV_TLB_PAGE_BITS) - 1), 4ull * (nb.ninsns ? nb.ninsns : 1)), __ATOMIC_SEQ_CST);
    /* HV_REVIVE: the sum of the instructions this block is made from, taken while the page still counts this
       translation: a write landing now drops the page, and the block is published stale with no sum. */
    uint64_t sum = hv_knob[HV_K_REVIVE] && !failed ? code_sum(code, nb.ninsns) : 0;
    __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
    if (failed) goto flush_unlocked;
    if (m->stats_interval) {
        m->stats.translate_ticks += mach_absolute_time() - t0;
        m->stats.translated_insns += nb.ninsns;
    }
    /* ...and place it in the region (space is reserved atomically, so no lock either)... */
    size_t used0 = m->jit.used;
    if (hv_translate_place(m, &nb) != 0) { /* JIT region full: make room */
        hv_translate_discard_slots(m);
        hv_tr_lock(m, HV_TR_FLUSH);
        if (!m->jit.seg_words) m->stats.flush_full++;
        goto evict;
    }
    if (m->gen_checks && nb.jit_gen != __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST))
        fprintf(stderr, "hengevm: cpu %u translated across a flush: gen %u to %u, placed at rx+%llx, used %llx, active %d\n", cpu->index, nb.jit_gen, m->jit_gen, (unsigned long long)(nb.code - m->jit.base) * 4, (unsigned long long)m->jit.used * 4, cpu->pc_state->active);
    block_dump(&nb, code);
    /* ...then take the lock only to publish it. */
    hv_tr_lock(m, HV_TR_PUBLISH);
    b = find(m, h, va, pa, flags, gen); /* another CPU may have just made it: ours is dropped (its space stays used until its segment is taken back) */
    if (b && (!once || (b->maker & HV_MAKER_NOGROUP))) {
        if (once) {
            cpu->nogroup_once = 0;
            retire_key(m, h, va, pa, flags, gen, b);
        }
        hv_translate_discard_slots(m);
        hv_tr_unlock(m);
        front_put(cpu, jc, j, va, b);
        return b;
    }
    if (once) retire_key(m, h, va, pa, flags, gen, NULL); /* the plain block replaces the grouped one(s) of this key */
    if (m->flush_pending) {
        hv_translate_discard_slots(m);
        goto flush;
    }
    uint32_t seg = hv_translate_placed_seg();
    uint32_t tc = m->seg_chunk_tail[seg];
    if ((tc == ~0u || m->chunk_len[tc] >= m->block_chunk) && m->free_chunk_head == ~0u) {
        if (!m->jit.seg_words) m->stats.flush_full++;
        hv_translate_discard_slots(m);
        goto evict;
    }
    /* HV_REVIVE: the page's exits chained as this block was placed go on the page's list, but only if the page has not
       been written since it was read: then its chains are dropped as usual. */
    int fresh = hv_knob[HV_K_REVIVE] && __atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) == gen;
    if (hv_translate_commit_slots(m, fresh ? ram : NULL, pg) != 0) {
        hv_translate_discard_slots(m);
        goto evict;
    }
    if (hv_knob[HV_K_REVIVE]) {
        if (fresh) {
            nb.sum_lo = (uint32_t)sum;
            nb.sum_hi = (uint32_t)(sum >> 32);
        } else {
            m->stats.revive_born_stale++; /* no sum: what it was made from may not be what the page holds now */
        }
    }
    b = hv_alloc_block_in_seg(m, seg);
    *b = nb;
    m->block_cold[b - m->blocks] = hv_translate_placed_cold(); /* the placed-code image reads it (core/jit_image.c) */
    hv_seg_space_note(m, b->code, (nb.flags & HV_BLOCK_EL1) ? ~0ull : hv_space_key(cpu));
    m->stats.translations++;
    if (m->stats_interval) m->stats.translated_words += m->jit.used - used0;
    m->nblocks++;
    b->next = m->hash[h];
    if (b->next) b->next->hash_prev = (uint32_t)(b - m->blocks) + 1;
    __atomic_store_n(&m->hash[h], b, __ATOMIC_RELEASE);
    front_put(cpu, jc, j, va, b); /* the front cache may name the block this replaces, or another VA's */
    if (once) cpu->nogroup_once = 0;
    /* Its plan was kept by placement (record_plan), which is the only place that has the words. */
    hv_tr_unlock(m);
    /* The page unit pass (core/translate.c, HV_UNIT): once, when this translation made the page carry
       code, translate the page's other plausible block starts in one pass, placed with their in-page
       exits linked directly; then the pre-decode pass records plans for the page's starts (for a boot
       that will replay them). Both run on this CPU's thread after publish: they take the cache's own
       lock, and no locks above are held here. */
    if (new_code_page && !once) {
        uint64_t pgmask = (1ull << HV_TLB_PAGE_BITS) - 1;
        uint64_t page_va = va & ~pgmask;
        uint64_t page_pa = pa & ~pgmask;
        uint32_t page_gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE);
        if (user_block) {
            /* HV_ASYNC: hand the page to the worker thread instead of paying its pass on this
               CPU's thread, where the guest waits for it (a runtime latency, not a boot one). The
               worker runs the same unit/precache pass; the words it places are the same. If no
               worker runs the pass is done inline as before; if its queue is full the page is
               skipped (the blocks still translate on demand). */
            HvPageJob job = {.page_va = page_va, .page_pa = page_pa, .gen = page_gen, .skip_va = va,
                             .flags = flags, .cpu_index = cpu->index};
            int q = hv_page_async_enqueue(m, &job);
            if (q <= 0) goto page_pass_done;
        }
        int unit_ran = 0;
        if (hv_knob[HV_K_UNIT] && ram->unit && !m->trace && m->log < 2)
            unit_ran = hv_translate_unit_try(cpu, page_va, page_pa, flags, page_gen, b) == 0;
        if (!unit_ran && user_block && m->trans_cache.recording)
            hv_translate_precache_page(cpu, page_va, page_pa, flags, page_gen,
                                       (void *)((char *)code - (va & pgmask)), va);
    }
page_pass_done:;
    if (m->stats_interval) {
        /* The two 2 MB seen bitmaps and the cold-cache bitmap are diagnostics: updated after the lock
           so their misses do not hold publishing for another CPU. The marks are atomic because
           another CPU may be updating the same word now that this is outside tr_mu. */
        uint32_t hv = (uint32_t)(((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull >> 40);
        uint32_t hp = (uint32_t)((((va >> 2) ^ flags) * 0x9e3779b97f4a7c15ull ^ pa * 0xc2b2ae3d27d4eb4full) >> 40);
        if (__atomic_fetch_or(&seen_va[hv >> 6], UINT64_C(1) << (hv & 63), __ATOMIC_RELAXED) >> (hv & 63) & 1)
            __atomic_fetch_add(&m->stats.retrans_va, 1, __ATOMIC_RELAXED);
        if (__atomic_fetch_or(&seen_vapa[hp >> 6], UINT64_C(1) << (hp & 63), __ATOMIC_RELAXED) >> (hp & 63) & 1)
            __atomic_fetch_add(&m->stats.retrans_vapa, 1, __ATOMIC_RELAXED);
        /* And was it in the cache the last flush dropped? (Each entry counts once.) */
        if (m->stats.cold_sampled) {
            uint32_t ck = cold_key(&nb);
            uint64_t bit = UINT64_C(1) << (ck & 63);
            if (__atomic_fetch_and(&cold_seen[ck >> 6], ~bit, __ATOMIC_RELAXED) & bit)
                __atomic_fetch_add(&m->stats.cold_hits, 1, __ATOMIC_RELAXED);
        }
    }
    return b;
evict:
    __atomic_store_n(&m->evict_hurry, 1, __ATOMIC_RELAXED); /* no room: nothing for a gap to let run */
    request_evict(m);
    goto flush;
flush_unlocked:
    hv_tr_lock(m, HV_TR_FLUSH);
    if (failed) __atomic_store_n(&m->flush_pending, 1, __ATOMIC_SEQ_CST);
flush:
    hv_tr_unlock(m);
    hv_machine_kick_all(m);
    return NULL;
}

/* WFE. xnu's spin loops arm the exclusive monitor on the lock word (LDAXR)
   and wait for it to change; leaving for the dispatcher every time made a
   waiting CPU spin through it (a hundred thousand times a second). Wait here
   instead: the host core sleeps in its own WFE on the host copy of the word,
   which wakes when another core writes it (or at the event stream, about every
   microsecond). A request for this CPU (an interrupt, a TLBI) ends the wait, and
   so does a short timeout, so its timer and devices are seen to. With nothing
   monitored, see wfe_unmonitored. HV_WFE_SPIN: every WFE leaves at once. */

/* The host's WFE wakes at its event stream (about every microsecond on the
   Mac); if it does not come back that soon (no event stream), spin instead. */
static int host_wfe_wakes(void) {
    static int sleep_ok = -1;
    if (sleep_ok < 0) {
        __asm__ volatile("sevl; wfe" ::: "memory"); /* clear the event register */
        uint64_t t0 = mach_absolute_time();
        __asm__ volatile("wfe" ::: "memory");
        sleep_ok = mach_absolute_time() - t0 < 24 * 20;
    }
    return sleep_ok;
}

/* WFE with nothing monitored: xnu waiting for an interrupt when its next timer is
   too close to sleep for (cpu_idle's wfe_to_deadline_or_interrupt), and its delay
   loops. Leaving for the dispatcher at once made such a loop spin through it,
   ticking the timer and the devices under their locks, as fast as the host could.
   Wait here as long as the hardware would: an interrupt pending (masked or not), a
   request for this CPU and this CPU's timer firing end the wait, and the guest's
   event stream bounds it (CNTKCTL_EL1.EVNTEN; xnu asks for about a million events
   a second). The wait never leaves the block, so nothing translated can go away
   under it. HV_WFE_LEAVE: leave at once, as before. */
static int wait_for_event(HvCpu *cpu);

static uint32_t wfe_unmonitored(HvCpu *cpu) {
    cpu->pc_state->in_wait = 1;
    if (wait_for_event(cpu) && cpu->m->stats_interval) hv_cpu_stats(cpu)->wfe_idle++;
    cpu->pc_state->in_wait = 0;
    return 0;
}

/* An ISR_EL1 read that found nothing pending (sysreg.c). xnu reads it only in its idle paths, waiting for an
   interrupt: when its next timer is too close to sleep for, it polls with interrupts masked, and on this
   platform it does so without WFE, a few million reads a second through the helper on a busy iPad. The read
   takes as long as that WFE would have: it ends at once for an interrupt, a request or this CPU's timer, and
   otherwise at the guest's next event-stream tick, so a poll with a deadline of its own overshoots by at most
   that (about a microsecond). Off with HV_WFE_SPIN, HV_WFE_LEAVE or HV_ISR_NO_WAIT. */
void hv_isr_poll_wait(HvCpu *cpu) {
    static int off = -1;
    if (off < 0) off = getenv("HV_WFE_SPIN") || getenv("HV_WFE_LEAVE") || getenv("HV_ISR_NO_WAIT");
    if (off || !cpu->pc_state || cpu->m->big_lock_on) return;
    cpu->pc_state->in_wait = 1;
    if (wait_for_event(cpu) && cpu->m->stats_interval) hv_cpu_stats(cpu)->isr_waits++;
    cpu->pc_state->in_wait = 0;
}

/* Returns 0 at once if a line is up, else 1 once it has waited. */
static int wait_for_event(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (p->irq_line || p->fiq_line) return 0;
    uint64_t now = mach_absolute_time();
    /* The next event: a transition of virtual count bit EVNTI, 0 to 1, or 1 to 0
       with EVNTDIR. Without the event stream, as if it ran at xnu's rate. */
    uint64_t k = cpu->cntkctl_el1;
    uint32_t bit = (k & 4) ? (uint32_t)(k >> 4) & 15 : 4;
    uint64_t period = 2ull << bit, at = (k & 8) ? 0 : period >> 1;
    uint64_t gap = (at - (now - cpu->cntvoff)) & (period - 1);
    uint64_t until = now + (gap ? gap : period);
    uint64_t due = cpu->timer_due;
    for (;;) {
        /* Whoever raises a line or asks for this CPU also sends a host SEV, which ends the WFE below. */
        if (p->irq_line || p->fiq_line || __atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED)) break;
        if (due && now >= due) {
            if (m->timer_tick) cpu->timer_due = m->timer_tick(m, cpu); /* its line, for the ISR_EL1 read after */
            break;
        }
        if (now >= until) break;
        if (host_wfe_wakes()) __asm__ volatile("wfe" ::: "memory");
        else __asm__ volatile("yield" ::: "memory");
        now = mach_absolute_time();
    }
    return 1;
}

static uint32_t wfe(HvCpu *cpu) {
    static int spin = -1, leave = -1;
    if (spin < 0) spin = getenv("HV_WFE_SPIN") != NULL;
    if (leave < 0) leave = getenv("HV_WFE_LEAVE") != NULL;
    uint64_t va = cpu->excl_addr;
    uint32_t size = cpu->excl_size;
    /* The big lock (debugging) lets no other CPU run while this one waits in place. */
    if (!spin && !leave && va == ~0ull && cpu->pc_state && !cpu->m->big_lock_on) return wfe_unmonitored(cpu);
    const HvTlbEntry *e = hv_tlb_ent(cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(cpu, cpu->el));
    uint64_t page = va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    if (spin || va == ~0ull || (size != 1 && size != 2 && size != 4 && size != 8) || (va & (size - 1)) ||
        e->read_tag == HV_TLB_INVALID || e->read_tag + HV_TLB_ADJ != page) {
        __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED); /* let another CPU run: the dispatcher's way */
        return 0;
    }
    const void *host = (const void *)(uintptr_t)(va + (uint64_t)e->addend);
    uint64_t want = cpu->excl_val[0] & (size == 8 ? ~0ull : (1ull << (8 * size)) - 1);
    int sleep_ok = host_wfe_wakes();
    uint64_t deadline = mach_absolute_time() + 24 * 50; /* 50 us at 24 MHz */
    if (cpu->m->stats_interval) hv_cpu_stats(cpu)->wfe_waits++;
    if (cpu->pc_state) cpu->pc_state->in_wait = 1;
    for (;;) {
        uint64_t v;
        switch (size) { /* LDAXR arms the host monitor too, so the WFE below wakes on a write */
        case 1: { uint32_t w; __asm__ volatile("ldaxrb %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        case 2: { uint32_t w; __asm__ volatile("ldaxrh %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        case 4: { uint32_t w; __asm__ volatile("ldaxr %w0, [%1]" : "=r"(w) : "r"(host) : "memory"); v = w; break; }
        default: __asm__ volatile("ldaxr %0, [%1]" : "=r"(v) : "r"(host) : "memory"); break;
        }
        if (v != want || __atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED)) break;
        if (mach_absolute_time() >= deadline) {
            __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_RELAXED);
            break;
        }
        if (sleep_ok) __asm__ volatile("wfe" ::: "memory");
        else __asm__ volatile("yield" ::: "memory");
    }
    if (cpu->pc_state) cpu->pc_state->in_wait = 0;
    __asm__ volatile("clrex" ::: "memory");
    return 0;
}

/* After an SVC or ERET, the block the CPU goes to next, if the dispatcher has
   nothing to do first: no request, interrupt or timer due, no flush, and the
   block in this CPU's indirect-branch cache for the new state. hv_helper then
   resumes there instead of leaving (a hundred thousand round trips a second). */
static void *fast_resume(HvCpu *cpu) {
    static int off = -1; /* HV_NO_FAST_RESUME: every exception and return goes through the dispatcher */
    if (off < 0) off = getenv("HV_NO_FAST_RESUME") != NULL;
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    if (off || !m->chain || m->trace || m->log >= 2 || !p || cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2 || cpu->halted || cpu->off) { if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[0]++; return NULL; }
    if (__atomic_load_n(&cpu->exit_req, __ATOMIC_RELAXED) || __atomic_load_n(&m->flush_pending, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->stw_active, __ATOMIC_RELAXED)) {
        if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[1]++;
        return NULL;
    }
    if ((p->irq_line && !(cpu->daif & HV_PSTATE_I)) || (p->fiq_line && !(cpu->daif & HV_PSTATE_F))) { if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[2]++; return NULL; }
    if (cpu->timer_due && mach_absolute_time() >= cpu->timer_due) {
        /* A due timer with interrupts masked is a pending line, exactly as in hardware, and the
           block keeps running while that line is up: it stays raised until the guest unmasks, and
           the interrupt check above then sends the dispatcher to deliver it. The first tick still
           leaves -- raising the line is the dispatcher's tick, under the device lock, as every
           timer event is, and the fast path only reads what that tick left. Unmasked, the
           interrupt is being taken now: leave. */
        if (!(cpu->daif & HV_PSTATE_I) || !p->irq_line) {
            if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[3]++;
            return NULL;
        }
    }
    uint32_t flags = block_flags(cpu);
    int kernel = flags & HV_BLOCK_EL1;
    uint64_t va = cpu->pc;
    /* The EL is in the flags, not the address: iBootStage1/2 run EL1 at low VAs (0x700...), whose bit 55 is
       clear like a user VA's. The old bit-55 EL check refused every kernel target there (SVC/ERET and returns). */
    if (va & 3) return NULL;
    uint64_t tag = va ^ cpu->ijc_salt[kernel];
    uint64_t *tab = p->ijc + (size_t)(flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
    uint64_t *ent = hv_ijc_lookup(tab, tag);
    void *code = ent ? (void *)(uintptr_t)ent[1] : NULL;
    if (!code) code = hv_ijc_resolve(cpu, va, flags, 0); /* made already but not cached: cache it */
    if (code) {
        cpu->exit_reason = HV_EXIT_BRANCH;
        hv_jit_use(&m->jit, (const uint32_t *)code); /* the guest runs there, and the ring's eviction keeps it */
        if (m->stats_interval) hv_cpu_stats(cpu)->fast_resumes++;
    } else if (m->stats_interval) hv_cpu_stats(cpu)->fr_fail[4]++;
    return code;
}

/* --stats: MRS/MSR/SYS by op0:op1:CRn:CRm:op2 this interval, in this CPU's own table (reads low, writes high 32 bits).
   print_stats takes the counts out of every CPU's. */
static void count_reg(HvCpu *cpu, const HvHelperInfo *info) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    uint64_t *h = p->reg_hist;
    if (!h) {
        if (!(h = calloc(65536, sizeof *h))) return;
        __atomic_store_n(&p->reg_hist, h, __ATOMIC_RELEASE);
    }
    h[(info->insn >> 5) & 0xffff] += info->op == HV_OP_MRS ? 1 : 1ull << 32;
    /* Which guest instruction it was. Only this CPU writes its table, and it starts afresh once print_stats has
       read it: what this CPU counts in between is lost (it is for finding the hot spots, not for totals). */
    HvRegSite *t = p->reg_sites;
    if (!t) {
        if (!(t = calloc(HV_REG_SITES, sizeof *t))) return;
        __atomic_store_n(&p->reg_sites, t, __ATOMIC_RELEASE);
    }
    uint32_t gen = __atomic_load_n(&cpu->m->reg_site_gen, __ATOMIC_RELAXED);
    if (p->reg_site_gen != gen) {
        for (int i = 0; i < HV_REG_SITES; i++) __atomic_store_n(&t[i].pc, 0, __ATOMIC_RELAXED);
        p->reg_site_gen = gen;
    }
    uint32_t reg = (info->insn >> 5) & 0xffff;
    if (info->op == HV_OP_MSR) reg |= 1u << 16;
    else if (info->op == HV_OP_SYS) reg |= 2u << 16;
    uint32_t slot = (uint32_t)((info->pc >> 2) * 0x9e3779b97f4a7c15ull >> 56);
    for (int k = 0; k < 8; k++) {
        HvRegSite *s = &t[(slot + k) % HV_REG_SITES];
        uint64_t at = __atomic_load_n(&s->pc, __ATOMIC_RELAXED);
        if (at == info->pc) {
            __atomic_store_n(&s->n, s->n + 1, __ATOMIC_RELAXED);
            return;
        }
        if (!at) {
            s->reg = reg;
            __atomic_store_n(&s->n, 1, __ATOMIC_RELAXED);
            __atomic_store_n(&s->pc, info->pc, __ATOMIC_RELEASE);
            return;
        }
    }
}

/* Could this TLBI (just done) change the mapping of pc's page? A page or range
   containing it, anything wider than one address space, or one address space's
   all when pc is a user address. */
static int tlbi_may_hit(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t op1 = (insn >> 16) & 7, crm = (insn >> 8) & 0xf, op2 = (insn >> 5) & 7;
    int rt = insn & 0x1f;
    uint64_t xt = rt == 31 ? 0 : cpu->x[rt];
    uint64_t page = pc & 0x00ffffffffffc000ull;
    if (op1 != 0) return 1;
    if ((crm == 1 || crm == 3 || crm == 7) && (op2 & 1)) { /* one page */
        uint64_t va = (uint64_t)((int64_t)((xt & 0xfffffffffffull) << 20) >> 8);
        return (va & 0x00ffffffffffc000ull) == page;
    }
    if ((crm == 2 || crm == 5 || crm == 6) && (op2 & 1)) { /* a range */
        uint32_t tg = (xt >> 46) & 3;
        int shift = tg == 1 ? 12 : tg == 2 ? 14 : tg == 3 ? 16 : 0;
        if (!shift) return 1;
        uint64_t pages = (((xt >> 39) & 31) + 1) << (5 * ((xt >> 44) & 3) + 1);
        uint64_t va = (uint64_t)((int64_t)((xt & 0x1fffffffffull) << (64 - 37)) >> (64 - 37 - shift)) & 0x00ffffffffffffffull;
        uint64_t len = pages << shift;
        return page + (1ull << HV_TLB_PAGE_BITS) > va && page < va + len;
    }
    if ((crm == 1 || crm == 3 || crm == 7) && op2 == 2) return !((pc >> 55) & 1); /* ASIDE1: user pages */
    return 1; /* VMALLE1 and the rest */
}

static uint32_t helper(HvCpu *cpu, const HvHelperInfo *info_in);

/* Blocks call this through hv_helper_entry: `info_bits` is the block's packed helper record
   (low 48 bits the instruction's guest PC, bits 48..51 its op, bit 63 a TLB refill), `insn`
   the word that follows the call's blr (the guest instruction, or HV_OP_GROUP's parameters),
   and `extra` x7 from the call site. Returns 1 to leave the block. */
uint32_t hv_helper(HvCpu *cpu, uint64_t info_bits, uint32_t insn, uint64_t extra) {
    HvPerCpu *pcs = cpu->pc_state;
    HvHelperInfo info = {
        .pc = (uint64_t)((int64_t)(info_bits << 16) >> 16),
        .insn = insn,
        .op = (uint32_t)((info_bits >> 48) & 0xfu),
        .extra = extra,
    };
    if (pcs) __atomic_store_n(&pcs->phase, HV_PHASE_HELPER, __ATOMIC_RELAXED);
    uint32_t r = helper(cpu, &info);
    if (pcs) __atomic_store_n(&pcs->phase, HV_PHASE_RUN, __ATOMIC_RELAXED);
    /* An exception just taken (an abort, an undefined instruction, a trap): its
       vector's block, as after an SVC. */
    if (r && cpu->exit_reason == HV_EXIT_EXCEPTION) {
        void *code = fast_resume(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
    }
    return r;
}

static uint32_t helper(HvCpu *cpu, const HvHelperInfo *info) {
    if (info->op < 16 && cpu->m->stats_interval) hv_cpu_stats(cpu)->helper[info->op]++;
    if (cpu->m->stats_interval && (info->op == HV_OP_MRS || info->op == HV_OP_MSR || info->op == HV_OP_SYS)) count_reg(cpu, info);
    switch (info->op) {
    case HV_OP_MEM:
        return hv_mem_emulate(cpu, info->insn, info->pc);
    case HV_OP_MRS:
        return hv_sysreg_mrs(cpu, info->insn, info->pc);
    case HV_OP_MSR:
        return hv_sysreg_msr(cpu, info->insn, info->pc);
    case HV_OP_SYS: {
        uint32_t r = hv_sysreg_sys(cpu, info->insn, info->pc);
        if (!r && ((info->insn >> 12) & 0xf) == 8 && tlbi_may_hit(cpu, info->insn, info->pc)) {
            cpu->pc = info->pc + 4; /* the block carries on otherwise: leave, to fetch the rest anew */
            return 1;
        }
        return r;
    }
    case HV_OP_EXCEPTION: {
        return hv_exception_insn(cpu, info->insn, info->pc); /* SVC: see hv_helper */
    }
    case HV_OP_COMPAT:
        cpu->x[8] = (cpu->nzcv & (1u << 30)) == 0; /* the original CSET w8, ne */
        if (cpu->m->compat_apply) cpu->m->compat_apply(cpu);
        return 0;
    case HV_OP_GROUP:
        if (hv_tlb_group_refill(cpu, info->extra, info->insn) == 0) return 0;
        cpu->pc = info->pc;
        cpu->nogroup_once = info->pc + 1;
        cpu->exit_reason = HV_EXIT_BRANCH;
        return 1;
    case HV_OP_BARRIER:
        /* A DSB that ran while TLBIs posted by this CPU were still being acknowledged elsewhere: the
           barrier completes once they have (the architecture's ordering for TLBI completion). */
        hv_tlbi_sync_pending(cpu);
        __asm__ volatile("dsb sy" ::: "memory");
        return 0;
    case HV_OP_ERET: {
        hv_eret(cpu);
        void *code = fast_resume(cpu);
        if (code) {
            cpu->helper_ret = (uint64_t)(uintptr_t)code;
            return 0;
        }
        return 1;
    }
    case HV_OP_FPTRAP:
        hv_raise_sync(cpu, HV_EC_FP_ACCESS, 1u << 24 | 0xeu << 20, 0, info->pc);
        return 1;
    case HV_OP_CLREX:
        cpu->excl_addr = ~0ull;
        return 0;
    case HV_OP_WFI:
        cpu->pc = info->pc + 4;
        cpu->exit_reason = HV_EXIT_WFI;
        return 1;
    case HV_OP_WFE:
        return wfe(cpu);
    case HV_OP_UNDEF:
    default:
        /* The trap word the interpreter would have caught travels in the op here: an
           e7ffdeff the translator made an undef of must still count toward the give-up. */
        if (hv_guest_debugger_trap(cpu, info->insn, info->pc)) return 1;
        hv_raise_undef(cpu, info->pc);
        return 1;
    }
}

/* Debugging: EL0 is running a block translated from kernel code. Which block, and how did we get here? */
void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what) {
    {
        {
            HvMachine *m = cpu->m;
            HvPerCpu *p = &m->percpu[cpu->index];
            uint32_t *host = (uint32_t *)(uintptr_t)cpu->helper_ret; /* the block's blr into hv_helper_entry */
            HvBlock *b = hv_block_at(m, host);
            int lo = b ? (int)(b - m->blocks) : 0;
            fprintf(stderr, "hengevm: el0 runs kernel code: block %llx flags %u (index %d of %d), flushes %llu, last stub %llx, "
                            "miss site %llx\n  recent:", b ? (unsigned long long)b->va : 0ull, b ? b->flags : 0, lo, m->nblocks,
                    (unsigned long long)m->stats.block_flushes, (unsigned long long)cpu->last_stub,
                    (unsigned long long)cpu->miss_site);
            for (int k = 15; k >= 0; k--) fprintf(stderr, " %llx", (unsigned long long)p->recent[(p->nrecent - 1 - k) & 15]);
            fprintf(stderr, "\n  (%s) cpu %u el changes, oldest first:\n", what, cpu->index);
            for (int k = 15; k >= 0; k--) {
                uint32_t i = (p->nelchg - 1 - k) & 15;
                if (p->elchg[i].kind == 9)
                    fprintf(stderr, "    eret at %llx from el%u to %llx spsr %llx\n", (unsigned long long)p->elchg[i].from,
                            p->elchg[i].el, (unsigned long long)p->elchg[i].to, (unsigned long long)p->elchg[i].spsr);
                else
                    fprintf(stderr, "    exception type %u esr %llx from el%u pc %llx (spsr %llx)\n", p->elchg[i].kind,
                            (unsigned long long)p->elchg[i].to, p->elchg[i].el,
                            (unsigned long long)p->elchg[i].from, (unsigned long long)p->elchg[i].spsr);
            }
        }
    }
}

/* WFI: sleep until an interrupt is pending (masked or not) or the next timer
   event, at most 10 ms. WFI may complete early, so the guest just runs again
   if nothing happened. */
static int wait_for_interrupt(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    uint64_t deadline = m->tick ? m->tick(m, cpu) : 0;
    HvPerCpu *p = cpu->pc_state;
    if (p->irq_line || p->fiq_line) return 0;
    if (cpu->tlbi_pend) hv_tlbi_sync_pending(cpu); /* no reason to sleep while TLBI acks are owed */
    if (!m->tick) return -1; /* nothing could ever wake us */
    uint64_t now = mach_absolute_time();
    uint64_t wait_ticks = deadline && deadline > now ? deadline - now : 240000; /* the counter runs at 24 MHz */
    if (wait_ticks > 240000) wait_ticks = 240000;
    uint64_t t0 = mach_absolute_time();
    /* Sleep until the next timer event or until a device thread has work for us. */
    hv_big_unlock(m); /* let the other CPUs run while this one sleeps */
    park(cpu);
    /* A thread on another CPU often has something for this one microseconds later
       (a pipe, a Mach message: macOS is made of these), and waking a sleeping host
       thread takes far longer than that: watch for it a little first. HV_WFI_SPIN: microseconds. */
    int spin_us = hv_knob[HV_K_WFI_SPIN];
    if (spin_us) {
        int sleep_ok = host_wfe_wakes();
        uint64_t until = mach_absolute_time() + (uint64_t)spin_us * 24;
        for (;;) {
            uint32_t v;
            __asm__ volatile("ldaxr %w0, [%1]" : "=r"(v) : "r"(&p->wake_pending) : "memory"); /* a store to it wakes the WFE */
            if (v || mach_absolute_time() >= until) break;
            if (sleep_ok) __asm__ volatile("wfe" ::: "memory");
            else __asm__ volatile("yield" ::: "memory");
        }
        __asm__ volatile("clrex" ::: "memory");
    }
    if (hv_wfi_on_address()) {
        __atomic_store_n(&p->sleeping, HV_SLEEP_ADDRESS, __ATOMIC_SEQ_CST); /* before looking at wake_pending: see hv_cpu_wake */
        if (!__atomic_load_n(&p->wake_pending, __ATOMIC_SEQ_CST)) hv_wfi_sleep_on_address(p, wait_ticks);
        __atomic_store_n(&p->sleeping, HV_SLEEP_NONE, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->wake_pending, 0, __ATOMIC_SEQ_CST);
    } else {
        pthread_mutex_lock(&p->wake_mu);
        __atomic_store_n(&p->sleeping, HV_SLEEP_CONDVAR, __ATOMIC_SEQ_CST); /* before looking at wake_pending: see hv_cpu_wake */
        if (!__atomic_load_n(&p->wake_pending, __ATOMIC_SEQ_CST)) {
            struct timespec ts = {(time_t)(wait_ticks / 24000000), (long)(wait_ticks % 24000000) * 1000 / 24};
            pthread_cond_timedwait_relative_np(&p->wake_cv, &p->wake_mu, &ts);
        }
        __atomic_store_n(&p->sleeping, HV_SLEEP_NONE, __ATOMIC_SEQ_CST);
        __atomic_store_n(&p->wake_pending, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&p->wake_mu);
    }
    unpark(cpu);
    hv_qos_check(cpu);
    hv_big_lock(m);
    hv_cpu_stats(cpu)->wfi++;
    hv_cpu_stats(cpu)->wfi_ticks += mach_absolute_time() - t0;
    m->tick(m, cpu);
    return 0;
}

/* --profile: which guest blocks the sampled host PCs were in (hv_block_at). */
static void print_profile(HvMachine *m) {
    enum { SLOTS = 4096 };
    static struct { uint64_t va; uint32_t flags, n, ninsns; } top[SLOTS];
    memset(top, 0, sizeof top);
    uint32_t total = 0, outside = 0;
    static struct { const char *name; uint32_t n; } fn[64];
    static struct { uint32_t off, n; } run_off[256];
    int nfn = 0, nrun = 0;
    uint32_t head = __atomic_load_n(&m->prof_head, __ATOMIC_ACQUIRE);
    if (head - m->prof_tail > HV_PROF_RING) m->prof_tail = head - HV_PROF_RING;
    for (; m->prof_tail != head; m->prof_tail++) {
        uint32_t *pc = (uint32_t *)(uintptr_t)m->prof[m->prof_tail & (HV_PROF_RING - 1)];
        total++;
        HvBlock *b = pc >= m->jit.base && pc < m->jit.base + hv_jit_extent(&m->jit) ? hv_block_at(m, pc) : NULL;
        if (!b) {
            outside++;
            Dl_info di;
            const char *name = dladdr(pc, &di) && di.dli_sname ? di.dli_sname : "?";
            static const char *detail;
            if (!detail) detail = getenv("HV_PROF_FN") ? getenv("HV_PROF_FN") : "run";
            if (!strcmp(name, detail)) { /* per-offset detail for one function (HV_PROF_FN, default the dispatcher loop) */
                uint32_t off = (uint32_t)((uint8_t *)pc - (uint8_t *)di.dli_saddr);
                int r = 0;
                while (r < nrun && run_off[r].off != off) r++;
                if (r == nrun && nrun < 256) { run_off[nrun].off = off; run_off[nrun++].n = 0; }
                if (r < nrun) run_off[r].n++;
            }
            int k = 0;
            while (k < nfn && strcmp(fn[k].name, name)) k++;
            if (k == nfn && nfn < 64) { fn[nfn].name = name; fn[nfn++].n = 0; }
            if (k < nfn) fn[k].n++;
            continue;
        }
        uint32_t h = (uint32_t)((b->va >> 2) ^ b->flags) & (SLOTS - 1);
        int probes = 0;
        while (top[h].n && (top[h].va != b->va || top[h].flags != b->flags) && ++probes < 64) h = (h + 1) & (SLOTS - 1);
        if (probes == 64) continue; /* table full: the block is too cold to make the list anyway */
        top[h].va = b->va;
        top[h].flags = b->flags;
        top[h].ninsns = b->ninsns;
        top[h].n++;
    }
    if (!total) return;
    fprintf(stderr, "  profile: %u samples, %.0f%% outside translated code:", total, 100.0 * outside / total);
    for (int k = 0; k < 10; k++) {
        int best = -1;
        for (int i = 0; i < nfn; i++)
            if (fn[i].n && (best < 0 || fn[i].n > fn[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %s %.1f%%", fn[best].name, 100.0 * fn[best].n / total);
        fn[best].n = 0;
    }
    fprintf(stderr, "\n  %s+:", getenv("HV_PROF_FN") ? getenv("HV_PROF_FN") : "run");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < nrun; i++)
            if (run_off[i].n && (best < 0 || run_off[i].n > run_off[best].n)) best = i;
        if (best < 0) break;
        fprintf(stderr, " %#x:%.1f%%", run_off[best].off, 100.0 * run_off[best].n / total);
        run_off[best].n = 0;
    }
    fprintf(stderr, "\n");
    for (int k = 0; k < 12; k++) {
        int best = -1;
        for (int i = 0; i < SLOTS; i++)
            if (top[i].n && (best < 0 || top[i].n > top[best].n)) best = i;
        if (best < 0 || top[best].n * 200 < total) break;
        fprintf(stderr, "    %5.1f%%  %llx el%u (%u insns)\n", 100.0 * top[best].n / total,
                (unsigned long long)top[best].va, top[best].flags & HV_BLOCK_EL1, top[best].ninsns);
        top[best].n = 0;
    }
}

static void print_stats(HvCpu *cpu) {
    /* This uses floating point, and the host FP registers hold the guest's state. */
    hv_fp_leave(cpu);
    uint64_t zero = 0;
    __asm__ volatile("msr fpcr, %0" ::"r"(zero));
    HvMachine *m = cpu->m;
    HvStats *last = &m->last_stats;
    uint64_t now = mach_absolute_time();
    if (!m->stats_start) {
        m->stats_start = m->stats_last = now;
        m->stats_last_busy = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        hv_stats_total(m, last);
    }
    if (now - m->stats_last < (uint64_t)m->stats_interval * 24000000ull) {
        hv_fp_enter(cpu);
        return;
    }
    double dt = (double)(now - m->stats_last) / 24e6;
    static HvStats total; /* only CPU 0 prints */
    hv_stats_total(m, &total);
    HvStats *s = &total;
#define RATE(f) ((double)(s->f - last->f) / dt)
    fprintf(stderr,
            "stats %5.0fs: blocks %.2fM/s, translated %.0f/s (again: va %.0f%% va+pa %.0f%%; %.0f%% of time, %.1f insns, %.1fx), slow mem %.0fK/s, mrs %.0fK/s msr %.0fK/s sys %.0fK/s, "
            "exc %.0f/s irq %.0f/s, tlb flush %.0f/s, fetch walks %.0fK/s, wfi %.0f/s (%.0f%% idle), flushes %.0f/s (smc %.0f ic %.0f full %.0f), blocks held %d (%.0f MB, %llu full flushes, %llu evictions: %.0f ms (scan %.0f, blocks %.0f, exits %.0f, icache %.0f, %llu visits, longest %.1f ms, %llu rushed, %llu moved), %.0fK blocks dropped, %.0fK exits unchained, %.0fK through slot alone, %llu own), chained %.0f/s ijc fills %.0fK/s resets %.0f/s, el%u pc %llx\n",
            (double)(now - m->stats_start) / 24e6, RATE(blocks) / 1e6, RATE(translations), 100.0 * RATE(retrans_va) / (RATE(translations) + 1e-9), 100.0 * RATE(retrans_vapa) / (RATE(translations) + 1e-9), 100.0 * (double)(s->translate_ticks - last->translate_ticks) / (double)(now - m->stats_last), RATE(translated_insns) / (RATE(translations) + 1e-9), RATE(translated_words) / (RATE(translated_insns) + 1e-9), RATE(helper[HV_OP_MEM]) / 1e3,
            RATE(helper[HV_OP_MRS]) / 1e3, RATE(helper[HV_OP_MSR]) / 1e3, RATE(helper[HV_OP_SYS]) / 1e3,
            RATE(exceptions), RATE(interrupts), RATE(tlb_flushes), RATE(fetch_walks) / 1e3, RATE(wfi),
            100.0 * (double)(s->wfi_ticks - last->wfi_ticks) / (double)(now - m->stats_last), RATE(block_flushes), RATE(flush_smc),
            RATE(flush_ic), RATE(flush_full), m->nblocks, (double)hv_jit_extent(&m->jit) * 4 / (1 << 20), (unsigned long long)s->flush_full,
            (unsigned long long)s->evictions, (double)s->evict_ticks / 24e3, (double)s->evict_phase[3] / 24e3, (double)s->evict_phase[0] / 24e3, (double)s->evict_phase[1] / 24e3, (double)s->evict_phase[2] / 24e3, (unsigned long long)s->evict_slices, (double)s->evict_visit_max / 24e3, (unsigned long long)s->evict_hurried, (unsigned long long)m->jit.evict_moved, (double)s->evict_blocks / 1e3, (double)s->evict_unchained / 1e3, (double)s->evict_slot_only / 1e3, (unsigned long long)s->evict_own, RATE(chained), RATE(ijc_fills) / 1e3, RATE(ijc_resets), cpu->el,
            (unsigned long long)cpu->pc);
        if (s->evict_sweep_skipped != ((HvStats *)last)->evict_sweep_skipped)
            fprintf(stderr, "  evictions: the last-visit slot sweep was skipped %llu times (HV_EVICT_SWEEP runs it)\n",
                    (unsigned long long)(s->evict_sweep_skipped - ((HvStats *)last)->evict_sweep_skipped));
        if (s->evict_inc_flat != ((HvStats *)last)->evict_inc_flat)
            fprintf(stderr, "  evictions: %llu walked every slot's tag byte (HV_EVICT_INC off, or a segment whose list could not grow)\n",
                    (unsigned long long)(s->evict_inc_flat - ((HvStats *)last)->evict_inc_flat));
        if (hv_knob[HV_K_SMCFINE])
            fprintf(stderr, "  writes to code pages/s: %.0f kept the page's blocks (HV_SMC_FINE), %.0f dropped them (%.0f for too many kept, %.0f by atomics)\n",
                    RATE(smc_kept), RATE(flush_smc), RATE(smc_quiet), RATE(smc_atomic));
        if (hv_knob[HV_K_REVIVE])
            fprintf(stderr, "  HV_REVIVE: put back %.0f stale blocks/s (%.0f lookup(s)/s found the page written), %.0f published stale/s, %.0f in-page exits unchained/s\n",
                    RATE(revived), RATE(revive_changed), RATE(revive_born_stale), RATE(revive_unchained));
    {
        double tot = 0;
        for (int k = 0; k < 6; k++) tot += RATE(why[k]);
        /* How much of the interval the CPU thread actually ran: below 100% means the host took it away. */
        uint64_t busy = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        if (busy >= m->stats_last_busy)
            fprintf(stderr, "  cpu thread ran %.0f%% of the interval\n", (double)(busy - m->stats_last_busy) / (dt * 1e7));
        m->stats_last_busy = busy;
        if (m->qos.on) {
            HvQos *q = &m->qos;
            static uint64_t last_t[4], last_sw;
            double t[4], all = 0;
            for (int k = 0; k < 4; k++) all += t[k] = (double)(q->ticks[k] - last_t[k]), last_t[k] = q->ticks[k];
            if (all <= 0) all = 1;
            if (q->pointer_class) fprintf(stderr, "  pointer class: %.0f%% of the time\n", 100 * t[3] / all);
            fprintf(stderr, "  efficiency cores: wanted %.0f%% of the time, fast for input %.0f%%, for load %.0f%%; busy CPU threads %.2f, in foreground work %.2f, busiest foreground thread %.0f%% of a CPU%s; switches %llu, thread moves %.0f/s\n",
                    100 * t[2] / all, 100 * t[0] / all, 100 * t[1] / all, q->busy, q->busy_fg, q->top_pm / 10.0, q->held ? " (holding fast)" : "",
                    (unsigned long long)(q->switches - last_sw), RATE(qos_moves));
            last_sw = q->switches;
        }
        if (m->ncpus > 1) {
            fprintf(stderr, "  cpus:");
            for (int i = 0; i < m->ncpus; i++)
                if (m->cpus[i]) {
                    HvPerCpu *p = m->cpus[i]->pc_state;
                    fprintf(stderr, " [%d] %s el%u pc %llx", i, m->cpus[i]->off ? "off" : "on", m->cpus[i]->el,
                            (unsigned long long)m->cpus[i]->pc);
                    /* What the sampler last saw this CPU running: the name of a CPU that sits
                       in one place for a whole interval, or ? when its read chain failed. */
                    if (!m->cpus[i]->off && p && p->proc_name[0])
                        fprintf(stderr, " (%s)", p->proc_name);
                }
            fprintf(stderr, "\n");
        }
        {
            static uint64_t kw_last[HV_KW_STATS];
            double kw[HV_KW_STATS];
            for (int k = 0; k < HV_KW_STATS; k++) kw[k] = (double)(hv_kw_stats[k] - kw_last[k]) / dt, kw_last[k] = hv_kw_stats[k];
            if (hv_kw_stats[HV_KW_MAPS])
                fprintf(stderr, "  kernel window (simulated): maps %.0f/s, unmaps %.0f/s; TLBIs by VA %.0f/s, ranges %.0f/s, of everything %.0f/s shared %.0f/s local (%.0f pages/s); %llu pages in it\n",
                        kw[HV_KW_MAPS], kw[HV_KW_UNMAPS], kw[HV_KW_VA_OPS], kw[HV_KW_RANGE_OPS], kw[HV_KW_ALL_OPS], kw[HV_KW_ALL_LOCAL],
                        kw[HV_KW_ALL_PAGES], (unsigned long long)hv_kw_live());
        }
        hv_kva_stats(stderr, now - m->stats_last); /* HV_KVA_HIST: where the kernel's TLB fills are, for the window decision */
        fprintf(stderr, "  whole-TLB flushes/s: TLBI all here %.0f, TLBI all shared %.0f, SCTLR %.0f, TTBR1 %.0f, TCR %.0f, MAIR %.0f, range of all %.0f, requests overflowed %.0f\n",
                RATE(flush_why[0]), RATE(flush_why[1]), RATE(flush_why[2]), RATE(flush_why[3]), RATE(flush_why[4]), RATE(flush_why[5]),
                RATE(flush_why[6]), RATE(flush_why[7]));
        if (s->flush_why[3] || s->ttbr1_asid_only)
            fprintf(stderr, "  TTBR1 changes/s: kernel-only base %.0f, base+ASID (A1=1, still kernel-only) %.0f, ASID-only (no flush) %.0f; TCR.A1 now %d\n",
                    RATE(ttbr1_base_flushes), RATE(ttbr1_asid_flushes), RATE(ttbr1_asid_only), (int)((cpu->tcr_el1 >> 22) & 1));
        fprintf(stderr, "  TLBI all here/s by time since a TTBR0 change: <2us %.0f, <20us %.0f, <200us %.0f, later %.0f; left out %.0f (%.0f of them late); at",
                RATE(flush_after_switch[0]), RATE(flush_after_switch[1]), RATE(flush_after_switch[2]), RATE(flush_after_switch[3]), RATE(flush_skipped),
                RATE(flush_skipped_late));
        for (int i = 0; i < 8 && s->flush_pc[i].pc; i++) fprintf(stderr, " %llx x%llu", (unsigned long long)s->flush_pc[i].pc, (unsigned long long)s->flush_pc[i].n);
        fprintf(stderr, "\n");
        if (s->flush_checked)
            fprintf(stderr, "  switch-flush checks/s: %.0f, entries walked %.0f, found out of date %.1f/s (%llu in all, each flushed), access flag only %.0f\n",
                    RATE(flush_checked), RATE(flush_check_entries), RATE(flush_check_bad), (unsigned long long)s->flush_check_bad,
                    RATE(flush_check_af));
        fprintf(stderr, "  cache drops/s: full %.0f, ASID %.0f, user VA %.0f, kernel VA %.0f, code %.0f (whole user half %.0f, filter full %.0f, big user range %.0f)\n", RATE(reset_why[0]),
                RATE(reset_why[1]), RATE(reset_why[2]), RATE(reset_why[3]), RATE(reset_why[4]), RATE(reset_why[5]), RATE(reset_why[6]), RATE(reset_why[7]));
        const char *hash_stats = getenv("HV_STATS_HASH");
        if (!hash_stats || atoi(hash_stats)) { /* an optional full walk for chain lengths and stale blocks */
            uint64_t used = 0, stale = 0, maxlen = 0, sumsq = 0;
            uint32_t worst = 0;
            for (uint32_t h = 0; h < HV_BLOCK_HASH; h++) {
                uint64_t len = 0;
                for (HvBlock *b = m->hash[h]; b; b = b->next) {
                    len++;
                    if (b->ram->page_gen[hv_block_pg(b)] != b->gen) stale++;
                }
                if (len) used++;
                sumsq += len * len;
                if (len > maxlen) maxlen = len, worst = h;
            }
            fprintf(stderr, "  block hash: %llu buckets used, %llu stale blocks, max chain %llu, mean walk %.1f\n",
                    (unsigned long long)used, (unsigned long long)stale, (unsigned long long)maxlen,
                    m->nblocks ? (double)sumsq / m->nblocks : 0.0);
            int k = 0;
            for (HvBlock *b = m->hash[worst]; b && k < 6; b = b->next, k++)
                fprintf(stderr, "    worst: va %llx pa %llx flags %x gen %u/%u\n", (unsigned long long)b->va,
                        (unsigned long long)b->pa, b->flags, b->gen, b->ram->page_gen[hv_block_pg(b)]);
        }
        {
            double tw = RATE(words_inline) + RATE(words_ool) + RATE(words_pool) + 1e-9;
            fprintf(stderr, "  code words: inline %.0f%% out of line %.0f%% literals %.0f%%\n", 100 * RATE(words_inline) / tw,
                    100 * RATE(words_ool) / tw, 100 * RATE(words_pool) / tw);
        }
        if (s->cold_sampled) /* the cache the last full flush dropped, see cold_seen; this runs up to the next flush */
            fprintf(stderr, "  cache reuse so far: %llu of %llu sampled blocks of the dropped cache were wanted again (%.0f%%)\n",
                    (unsigned long long)s->cold_hits, (unsigned long long)s->cold_sampled,
                    100.0 * (double)s->cold_hits / (double)s->cold_sampled);
        /* The persistent cache, as it is doing now: what it holds and what share of this interval's
           translations came from the file instead of the decoder. */
        {
            HvTransCache *tc = &m->trans_cache;
            double from_cache = RATE(cache_replays);
            double from_spill = RATE(cache_spill);
            double fresh = RATE(translations);
            /* Promotions are the cache's own count, not a stat: what a spill hit put back into the
               arena this interval. RATE reads HvStats, so the difference is taken here. */
            static uint64_t promoted_last;
            if (tc->promoted < promoted_last) promoted_last = 0; /* a new machine in this process: the static outlives it */
            double promoted = (double)(tc->promoted - promoted_last) / dt;
            promoted_last = tc->promoted;
            fprintf(stderr, "  trans cache: %zu plans (%.1f MB of %.1f, %zu evicted), %.0f from the file/s, of them %.0f from the spill/s (%.0f promoted/s), %.0f%%, %.0f translated/s; spill: %llu written, %llu replayed\n",
                    tc->count, (double)tc->arena_live / (1 << 20), (double)tc->arena_capacity / (1 << 20), tc->evicted,
                    from_cache, from_spill, promoted, 100.0 * from_cache / (fresh + 1e-9), fresh,
                    (unsigned long long)tc->spill_written, (unsigned long long)tc->spill_hits);
            fprintf(stderr, "  trans cache gate: file %s (loaded %llu plans, %.1f MB), %s at %d%% fill; cold budget %.1f MB; spilled %llu, dropped %llu; turn-overs %llu (%.0f ms); entries %zu/%zu\n",
                    tc->loaded_warm ? "warm" : (tc->loaded_plans ? "cold" : "none"), (unsigned long long)tc->loaded_plans,
                    (double)tc->loaded_bytes / (1 << 20), tc->warm ? "warm" : "cold", tc->warm_pct,
                    (double)hv_trans_cache_spill_cold_budget(tc) / (1 << 20), (unsigned long long)tc->gate_spilled,
                    (unsigned long long)tc->gate_dropped, (unsigned long long)tc->turn_overs, (double)tc->turn_over_ns / 1e6,
                    tc->count, tc->capacity);
            /* Where warm replays come from, next run answers the 2026-12-27 anomaly (a 3.3M-plan
               warm file replaying 1-3%): whether the direct (va, pa, flags) key answers, whether the
               same-bytes content lookup has to (a different physical page each boot), whether key
               hits are unusable, and how many plans were recorded before their boot's text anchor
               was known (those are indexed by raw VA and only content can move them). */
            if (tc->loaded_plans)
                fprintf(stderr, "  trans cache replay: key hits %.0f/s (bad %.0f/s), content hits %.0f/s (misses %.0f/s), from the spill %.0f/s, anchor0 %.0f/s\n",
                        RATE(replay_key_hits), RATE(replay_key_bad), RATE(replay_content_hits),
                        RATE(replay_content_miss), RATE(cache_spill), RATE(replay_anchor0));
        }
        { /* where the out-of-line words go, as shares of that tail that add up: what to attack next */
            double to = RATE(words_ool_kind[2]) + RATE(words_ool_kind[0]) + RATE(words_ool_kind[1]) +
                        RATE(words_ool_kind[4]) + 1e-9;
            fprintf(stderr, "  out of line: TLB-miss slow paths %.0f%%, exits %.0f%%, helper calls %.0f%%, group copies %.0f%%\n",
                    100 * RATE(words_ool_kind[2]) / to, 100 * RATE(words_ool_kind[0]) / to,
                    100 * RATE(words_ool_kind[1]) / to, 100 * RATE(words_ool_kind[4]) / to);
        }
        fprintf(stderr, "  new code pages %.0f/s; waits: tlbi acks %.0f/s %.1f%%, device lock %.0f/s %.1f%%, translation lock %.0f/s %.1f%% (of one CPU)\n",
                RATE(code_protects), RATE(syncs), RATE(sync_ticks) / 240000.0, RATE(dev_waits), RATE(dev_wait_ticks) / 240000.0,
                RATE(tr_waits), RATE(tr_wait_ticks) / 240000.0);
        {
            static const char *tn[HV_TR_COUNT] = {"other", "publish", "retire", "revive", "chain", "unchain", "invalidate", "flush", "evict-blocks", "image"};
            int any = 0;
            for (int i = 0; i < HV_TR_COUNT; i++)
                if (s->tr_hold_ticks[i] != last->tr_hold_ticks[i] || s->tr_wait_ticks_by[i] != last->tr_wait_ticks_by[i]) any = 1;
            if (any) {
                fprintf(stderr, "  translation lock by holder (%% of one CPU: held / waited; waits/s):");
                for (int i = 0; i < HV_TR_COUNT; i++)
                    if (s->tr_hold_ticks[i] != last->tr_hold_ticks[i] || s->tr_wait_ticks_by[i] != last->tr_wait_ticks_by[i] ||
                        s->tr_waits_by[i] != last->tr_waits_by[i])
                        fprintf(stderr, " %s %.1f/%.1f (%llu)", tn[i], RATE(tr_hold_ticks[i]) / 240000.0, RATE(tr_wait_ticks_by[i]) / 240000.0,
                                (unsigned long long)RATE(tr_waits_by[i]));
                fprintf(stderr, "\n");
            }
        }
        {
            /* Logical and touched memory (MB): what a code-cache choice costs on this device, for sizing
               the cache against the app's jetsam limit and the translation arena. */
            size_t lim = m->nslots < m->max_slots ? m->nslots : m->max_slots;
            double slot_b = (double)lim * 43.0 + (double)m->free_words * 8.0;
            double slot_cap = (double)m->max_slots * 43.0 + (double)m->free_words * 8.0;
            const HvTransCache *tc = &m->trans_cache;
            double guest = 0;
            for (int i = 0; i < m->nram; i++) guest += (double)m->ram[i].size;
            fprintf(stderr, "  memory MB: jit %.1f used/%.1f region; blocks %.1f live/%.1f reserved (%d); slots %.1f of %.1f reserved (%zu/%u used); trans arena %.1f/%.1f, entries %.1f (%zu), spill %.0f; guest %.0f\n",
                    (double)hv_jit_extent(&m->jit) * 4 / 1048576.0, (double)m->jit.capacity * 4 / 1048576.0,
                    (double)m->nblocks * sizeof(HvBlock) / 1048576.0, (double)m->max_blocks * sizeof(HvBlock) / 1048576.0, m->nblocks,
                    slot_b / 1048576.0, slot_cap / 1048576.0, lim, m->max_slots,
                    (double)tc->arena_live / 1048576.0, (double)tc->arena_capacity / 1048576.0,
                    (double)tc->capacity * sizeof(HvTransCacheEntry) / 1048576.0, tc->capacity,
                    (double)hv_trans_cache_spill_bytes(tc) / 1048576.0, guest / 1048576.0);
        }
        {
            double l = RATE(syncs) + 1e-9;
            fprintf(stderr, "  tlbi ack waits by length/s: <10us %.0f (%.1f%%), <100us %.0f (%.1f%%), <1ms %.0f (%.1f%%), longer %.0f (%.1f%%); "
                            "at 100 us the CPU waited for was: off a core %.0f, on one %.0f (mid walk %.0f, mid cache fill %.0f)\n",
                    RATE(sync_len[0]), RATE(sync_len_ticks[0]) / 240000.0, RATE(sync_len[1]), RATE(sync_len_ticks[1]) / 240000.0,
                    RATE(sync_len[2]), RATE(sync_len_ticks[2]) / 240000.0, RATE(sync_len[3]), RATE(sync_len_ticks[3]) / 240000.0,
                    RATE(sync_probe[0]), RATE(sync_probe[1]), RATE(sync_probe[2]), RATE(sync_probe[3]));
            fprintf(stderr, "  at 1 ms the CPU waited for was/s: running %.1f, translating %.1f, in a helper %.1f, waiting for acks %.1f, at the flush barrier %.1f, off a core %.1f\n",
                    RATE(sync_phase[0]), RATE(sync_phase[1]), RATE(sync_phase[2]), RATE(sync_phase[3]), RATE(sync_phase[4]), RATE(sync_phase[5]));
            fprintf(stderr, "  sync nudges (HV_SYNC_BOOST): %.0f/s, of them on a thread with no importance of its own %.0f/s\n",
                    RATE(sync_boosts), RATE(sync_boost_low));
            (void)l;
        }
        fprintf(stderr, "  light lookups failed/s: odd %.0f, filters full %.0f, no mapping %.0f, no block yet %.0f; walked %.0fK/s\n",
                RATE(light_fail[0]), RATE(light_fail[1]), RATE(light_fail[2]), RATE(light_fail[3]), RATE(light_walks) / 1e3);
        fprintf(stderr, "  ijc refusals/s: stop pc or chain off %.0f, EL mismatch %.0f, unaligned %.0f\n",
                RATE(ijc_refuse[0]), RATE(ijc_refuse[1]), RATE(ijc_refuse[2]));
        fprintf(stderr, "  big user-range TLBIs/s: %.0f TLB only in the range, %.0f with no cached targets to drop; big kernel ranges %.0f\n",
                RATE(tlb_range_flushes), RATE(range_spared), RATE(kernel_ranges));
        fprintf(stderr, "  whole branch-cache drops/s: user half %.0f, kernel half %.0f, a process's by TLBI ASID %.0f, by a range of 64 MB+ %.0f\n",
                RATE(ijc_reset_kind[0]), RATE(ijc_reset_kind[1]), RATE(ijc_reset_kind[2]), RATE(ijc_reset_kind[3]));
        fprintf(stderr, "  code changes/s: no cached target into the page %.0f, that VA page's targets dropped %.0f, all dropped %.0f\n",
                RATE(code_ijc[0]), RATE(code_ijc[1]), RATE(code_ijc[2]));
        fprintf(stderr, "  TLBIs left to other CPUs/s: raced %.0f, every address space's cached targets %.0f, big range %.0f, ASID or all %.0f\n",
                RATE(posted_kind[0]), RATE(posted_kind[3]), RATE(posted_kind[1]), RATE(posted_kind[2]));
        fprintf(stderr, "  remote drop races/s: walking %.0f, filling %.0f, during %.0f; walks of other pages let through %.0f\n", RATE(race_kind[0]), RATE(race_kind[1]), RATE(race_kind[2]),
                RATE(race_other_page));
        {
            static const char *kn[16] = {"copy", "pcrel", "branch", "branch-reg", "eret", "literal", "memory", "prefetch",
                                         "exception", "sysreg", "sys", "barrier", "wait", "pac", "undef", "?"};
            uint64_t ti = 0, tw = 0;
            for (int k = 0; k < 16; k++) ti += s->kind_insns[k] - last->kind_insns[k], tw += s->kind_words[k] - last->kind_words[k];
            if (ti) {
                fprintf(stderr, "  inline words per insn %.2f:", (double)tw / ti);
                for (int k = 0; k < 16; k++) {
                    uint64_t i = s->kind_insns[k] - last->kind_insns[k], w = s->kind_words[k] - last->kind_words[k];
                    if (i * 200 >= ti) fprintf(stderr, " %s %.0f%%x%.1f", kn[k], 100.0 * i / ti, (double)w / i);
                }
                fprintf(stderr, "\n");
            }
        }
        fprintf(stderr, "  user light fills: shared region %.0fK/s, elsewhere %.0fK/s\n", RATE(light_region[0]) / 1e3, RATE(light_region[1]) / 1e3);
        fprintf(stderr, "  code-page protects/s: none %.0f, one entry %.0f, whole-TLB scans %.0f\n", RATE(protect_kind[0]),
                RATE(protect_kind[1]), RATE(protect_kind[2]));
        fprintf(stderr, "  fast resume refused/s: state %.0f, exit request %.0f, interrupt %.0f, timer %.0f, not cached %.0f\n", RATE(fr_fail[0]),
                RATE(fr_fail[1]), RATE(fr_fail[2]), RATE(fr_fail[3]), RATE(fr_fail[4]));
        fprintf(stderr, "  WFE waits in place %.0f/s (nothing monitored %.0f/s, ISR_EL1 polls %.0f/s); exits chained as placed %.0f/s; SVC/ERET resumed in place %.0f/s\n",
                RATE(wfe_waits), RATE(wfe_idle), RATE(isr_waits), RATE(chained_early), RATE(fast_resumes));
        fprintf(stderr, "  exit requests/s: TLBI posts %.0f, wakes %.0f (of them device work %.0f), kicker %.0f (exit requests, one CPU each since the staggered kicker), own %.0f\n",
                RATE(kick_src[0]), RATE(kick_src[1]), RATE(kick_src[3]), RATE(kick_src[2]), RATE(kick_src[4]));
        fprintf(stderr, "  light refills %.0fK/s (%.1f%% failed, helper emulates), light branch-cache fills %.0fK/s (raw-return %.0fK/s, lookup %.0fK/s), chained to other pages %.0f/s, %llu chain site(s) not a B\n",
                RATE(refills) / 1e3, 100.0 * RATE(refill_failed) / (RATE(refills) + 1e-9), RATE(ijc_light) / 1e3,
                RATE(ijc_light_raw) / 1e3, RATE(ijc_light_lookup) / 1e3,
                RATE(xchained), (unsigned long long)s->chain_stale_site);
        fprintf(stderr, "  walk cache: hits %.0fK/s, misses %.0fK/s (%.0f%% hit, %.0fK/s into a full set, %.0f bad/s checked; HV_WC=0 would walk all of them)\n",
                RATE(wc_hits) / 1e3, RATE(wc_misses) / 1e3,
                100.0 * RATE(wc_hits) / (RATE(wc_hits) + RATE(wc_misses) + 1e-9), RATE(wc_replaced) / 1e3,
                RATE(wc_check_bad));
        fprintf(stderr, "  device tlb: hits %.0fK/s, fills %.0f/s\n", RATE(dtlb_hits) / 1e3, RATE(dtlb_fills));
        fprintf(stderr, "  process switches: %.0f/s saved, %.0f/s restored, %.0f/s dropped by a TLBI (%.0f entries each)\n", RATE(stash_saves), RATE(stash_hits), RATE(stash_stale),
                s->stash_hits - last->stash_hits ? (double)(s->stash_entries - last->stash_entries) / (s->stash_hits - last->stash_hits) : 0.0);
        fprintf(stderr, "  tlb misses K/s: el0 empty %.0f el0 conflict %.0f el1 empty %.0f el1 conflict %.0f\n",
                RATE(tlb_miss_kind[0]) / 1e3, RATE(tlb_miss_kind[1]) / 1e3, RATE(tlb_miss_kind[2]) / 1e3, RATE(tlb_miss_kind[3]) / 1e3);
        fprintf(stderr, "  slow mem causes K/s: mmio %.0f code-page write %.0f page end %.0f tlb miss %.0f other %.0f entry-but-tag %.0f\n",
                RATE(slow_why[0]) / 1e3, RATE(slow_why[1]) / 1e3, RATE(slow_why[2]) / 1e3, RATE(slow_why[3]) / 1e3,
                RATE(slow_why[4]) / 1e3, RATE(slow_why[5]) / 1e3);
        {   /* The busiest MMIO sites this interval: the device and the register inside it the guest polls.
               The top site's guest PC, access size and last value come with it, so the polling loop can be
               found without another build. */
            int any = 0;
            uint64_t top_pc = 0, top_val = 0, top_pa = 0;
            uint32_t top_aux = 0;
            for (int k = 0; k < 8; k++) {
                int bi = -1;
                uint64_t top = 0;
                for (int i = 0; i < HV_MMIO_SKETCH; i++) {
                    uint64_t n = __atomic_load_n(&m->mmio_hits[i].n, __ATOMIC_RELAXED);
                    if (n > top) top = n, bi = i;
                }
                if (bi < 0) break;
                uint64_t pa = __atomic_load_n(&m->mmio_hits[bi].pa, __ATOMIC_RELAXED);
                if (k == 0) {
                    top_pa = pa;
                    top_pc = __atomic_load_n(&m->mmio_hits[bi].pc, __ATOMIC_RELAXED);
                    top_val = __atomic_load_n(&m->mmio_hits[bi].val, __ATOMIC_RELAXED);
                    top_aux = __atomic_load_n(&m->mmio_hits[bi].aux, __ATOMIC_RELAXED);
                }
                __atomic_store_n(&m->mmio_hits[bi].n, 0, __ATOMIC_RELAXED);
                HvMmio *d = hv_mmio_lookup(m, pa);
                fprintf(stderr, "%s %s+%llx %.0fK/s", k ? "," : "  hot mmio/s:", d ? d->name : "?",
                        (unsigned long long)(d ? pa - d->pa : pa), (double)top / dt / 1e3);
                any = 1;
            }
            if (any) fputc('\n', stderr);
            if (any && top_pc) {
                HvMmio *d = hv_mmio_lookup(m, top_pa);
                fprintf(stderr, "  top mmio pc: %s+%llx pc %llx %s size %u val %llx\n", d ? d->name : "?",
                        (unsigned long long)(d ? top_pa - d->pa : top_pa), (unsigned long long)top_pc,
                        (top_aux & 0x100u) ? "write" : "read", top_aux & 0xffu, (unsigned long long)top_val);
            }
        }
        fprintf(stderr, "  slow mem on pages mapped under 16 KB: %.0fK/s; at (MB, el)", RATE(small_pages) / 1e3);
        for (int i = 0; i < 8 && s->small_at[i].mb; i++)
            fprintf(stderr, " %llx/%d x%llu", (unsigned long long)(s->small_at[i].mb >> 1), (int)(s->small_at[i].mb & 1), (unsigned long long)s->small_at[i].n);
        fprintf(stderr, "\n");
        fprintf(stderr, "  slow mem K/s: single %.0f pair %.0f literal %.0f ldra %.0f ordered %.0f excl %.0f cas %.0f casp %.0f atomic %.0f vec %.0f/%.0f\n",
                RATE(slow_kind[0]) / 1e3, RATE(slow_kind[1]) / 1e3, RATE(slow_kind[2]) / 1e3, RATE(slow_kind[3]) / 1e3,
                RATE(slow_kind[4]) / 1e3, RATE(slow_kind[5]) / 1e3, RATE(slow_kind[6]) / 1e3, RATE(slow_kind[7]) / 1e3,
                RATE(slow_kind[8]) / 1e3, RATE(slow_kind[9]) / 1e3, RATE(slow_kind[10]) / 1e3);
        fprintf(stderr, "  ijc fills into: empty %.0fK/s, live other salt %.0fK/s, dead salt %.0fK/s, same salt %.0fK/s\n",
                RATE(fill_kind[0]) / 1e3, RATE(fill_kind[1]) / 1e3, RATE(fill_kind[3]) / 1e3, RATE(fill_kind[2]) / 1e3);
        fprintf(stderr, "  light fills into: empty %.0fK/s, live other salt %.0fK/s, dead salt %.0fK/s, same salt %.0fK/s\n",
                RATE(light_kind[0]) / 1e3, RATE(light_kind[1]) / 1e3, RATE(light_kind[3]) / 1e3, RATE(light_kind[2]) / 1e3);
        fprintf(stderr, "  misses at: RET %.0fK/s, BR/BLR %.0fK/s, B/BL %.0fK/s, conditional %.0fK/s, MSR %.0fK/s, other %.0fK/s, unknown %.0fK/s\n",
                RATE(miss_kind[0]) / 1e3, RATE(miss_kind[1]) / 1e3, RATE(miss_kind[2]) / 1e3, RATE(miss_kind[3]) / 1e3,
                RATE(miss_kind[4]) / 1e3, RATE(miss_kind[5]) / 1e3, RATE(miss_kind[6]) / 1e3);
        fprintf(stderr, "  entries %.2fM/s: chain fill %.0f%%, kick %.0f%%, exception/sysreg %.0f%%, interrupt %.0f%%, cached target %.0f%%, cache miss %.0f%%\n",
                tot / 1e6, 100 * RATE(why[0]) / tot, 100 * RATE(why[1]) / tot, 100 * RATE(why[2]) / tot,
                100 * RATE(why[3]) / tot, 100 * RATE(why[4]) / tot, 100 * RATE(why[5]) / tot);
    }
#undef RATE
    if (m->prof) print_profile(m);
    /* The busiest system registers or SYS operations (reads + writes) this interval, from every CPU's table. */
    static uint64_t reg_hist[65536];
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        uint64_t *h = __atomic_load_n(&m->percpu[i].reg_hist, __ATOMIC_ACQUIRE);
        for (uint32_t r = 0; h && r < 65536; r++)
            if (__atomic_load_n(&h[r], __ATOMIC_RELAXED)) reg_hist[r] += __atomic_exchange_n(&h[r], 0, __ATOMIC_RELAXED);
    }
    for (int k = 0; k < 14; k++) {
        uint64_t best = 0;
        uint32_t bi = 0;
        for (uint32_t r = 0; r < 65536; r++) {
            uint64_t n = (reg_hist[r] & 0xffffffff) + (reg_hist[r] >> 32);
            if (n > best) best = n, bi = r;
        }
        if (!best) break;
        fprintf(stderr, "   S%u_%u_C%u_C%u_%u: %.0f reads %.0f writes/sys per s\n", bi >> 14, (bi >> 11) & 7, (bi >> 7) & 15,
                (bi >> 3) & 15, bi & 7, (double)(reg_hist[bi] & 0xffffffff) / dt, (double)(reg_hist[bi] >> 32) / dt);
        reg_hist[bi] = 0;
    }
    memset(reg_hist, 0, sizeof reg_hist);
    /* Where the busiest of them are in the guest: the same instruction on every CPU counts once. */
    static HvRegSite sites[HV_MAX_CPUS * HV_REG_SITES];
    int nsites = 0;
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        const HvRegSite *t = __atomic_load_n(&m->percpu[i].reg_sites, __ATOMIC_ACQUIRE);
        for (int k = 0; t && k < HV_REG_SITES; k++) {
            uint64_t at = __atomic_load_n(&t[k].pc, __ATOMIC_ACQUIRE);
            if (!at) continue;
            uint32_t n = __atomic_load_n(&t[k].n, __ATOMIC_RELAXED);
            int j = 0;
            while (j < nsites && sites[j].pc != at) j++;
            if (j == nsites) sites[nsites++] = (HvRegSite){at, t[k].reg, 0};
            sites[j].n += n;
        }
    }
    __atomic_fetch_add(&m->reg_site_gen, 1, __ATOMIC_RELAXED);
    for (int k = 0; k < 8 && nsites; k++) {
        int bi = 0;
        for (int j = 1; j < nsites; j++)
            if (sites[j].n > sites[bi].n) bi = j;
        if (!sites[bi].n) break;
        uint32_t r = sites[bi].reg & 0xffff;
        const char *how = sites[bi].reg >> 17 ? "op" : sites[bi].reg >> 16 ? "write" : "read";
        fprintf(stderr, "%s S%u_%u_C%u_C%u_%u %s at %llx %.0f/s", k ? "," : "   busiest sites:", r >> 14, (r >> 11) & 7,
                (r >> 7) & 15, (r >> 3) & 15, r & 7, how, (unsigned long long)sites[bi].pc, (double)sites[bi].n / dt);
        sites[bi].n = 0;
    }
    if (nsites) fputc('\n', stderr);
    {
        /* Which guest processes the CPUs ran (hv_proc_sample), by name, all CPUs together. */
        static HvProcSample all[HV_MAX_CPUS * HV_PROC_SLOTS];
        int nall = 0;
        uint64_t total = 0;
        for (int i = 0; i < HV_MAX_CPUS; i++) {
            const HvProcSample *t = __atomic_load_n(&m->percpu[i].procs, __ATOMIC_ACQUIRE);
            for (int k = 0; t && k < HV_PROC_SLOTS; k++) {
                uint32_t n = __atomic_load_n(&t[k].n, __ATOMIC_ACQUIRE);
                if (!n) continue;
                int j = 0;
                while (j < nall && strncmp(all[j].name, t[k].name, sizeof all[j].name)) j++;
                if (j == nall) {
                    memcpy(all[nall].name, t[k].name, sizeof all[nall].name);
                    all[nall].name[sizeof all[nall].name - 1] = 0;
                    all[nall].n = all[nall].el1 = all[nall].low = 0;
                    nall++;
                }
                all[j].n += n, all[j].el1 += t[k].el1, all[j].low += t[k].low;
                total += n;
            }
        }
        __atomic_fetch_add(&m->proc_gen, 1, __ATOMIC_RELAXED);
        if (total) {
            fprintf(stderr, "   guest processes running (%.0f samples/s, about 4 CPU-ms each):", (double)total / dt);
            for (int k = 0; k < 10; k++) {
                int bi = -1;
                for (int j = 0; j < nall; j++)
                    if (all[j].n && (bi < 0 || all[j].n > all[bi].n)) bi = j;
                if (bi < 0) break;
                fprintf(stderr, "%s %s %.0f%% (kernel %.0f%%", k ? "," : "", all[bi].name, 100.0 * all[bi].n / (double)total,
                        100.0 * all[bi].el1 / (double)all[bi].n);
                if (all[bi].low) fprintf(stderr, ", utility QoS or lower %.0f%%", 100.0 * all[bi].low / (double)all[bi].n);
                fputc(')', stderr);
                all[bi].n = 0;
            }
            fputc('\n', stderr);
        }
        /* The same samples by the guest thread's QoS (hv_guest_qos). */
        static uint64_t shown[8];
        uint64_t d[8], qn = 0;
        for (int k = 0; k < 8; k++) {
            uint64_t c = __atomic_load_n(&m->qos.qos_n[k], __ATOMIC_RELAXED);
            qn += d[k] = c - shown[k];
            shown[k] = c;
        }
        if (qn) {
            static const char *names[8] = {"not read", "maintenance", "background", "utility", "default", "user initiated", "user interactive", "7"};
            fprintf(stderr, "   guest threads running by QoS:");
            for (int k = 6, first = 1; k >= 0; k--)
                if (d[k]) fprintf(stderr, "%s %s %.0f%%", first ? "" : ",", names[k], 100.0 * d[k] / (double)qn), first = 0;
            if (d[7]) fprintf(stderr, ", 7 %.0f%%", 100.0 * d[7] / (double)qn);
            fputc('\n', stderr);
        }
    }
    *last = *s;
    m->stats_last = now;
    hv_fp_enter(cpu);
}

/* Fill the slot of the chainable exit a block just left through, so it jumps
   straight to b next time. Chains never need undoing: both blocks are in the
   same 16 KB page, so when that page's code is invalidated the stale blocks are
   only reachable from each other, and the exit_req check before every chained
   jump gets a block that just wrote its own page back to the dispatcher. */
static void chain(HvMachine *m, uint32_t *slot, HvBlock *b) {
    uint32_t idx = (uint32_t)(slot - m->slots);
    uint32_t *site = hv_slot_dec(m, m->slot_site[idx]);
    if (m->gen_checks && (b->jit_gen != m->jit_gen || (site && (uint64_t)(site - m->jit.base) >= hv_jit_extent(&m->jit))))
        fprintf(stderr, "hengevm: chain slot %u site %p to rx+%llx va %llx: block gen %u now %u\n", idx, (void *)site, (unsigned long long)(b->code - m->jit.base) * 4, (unsigned long long)b->va, b->jit_gen, m->jit_gen);
    uint64_t xa = m->slot_xa[idx]; /* 0: own page; 1: cross-page, addend unknown (a replayed plan placed while the target was unmapped); else the addend */
    uint64_t page_pa = b->pa & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    /* From another page: only to the block in the physical page the exit's
       check names, and not a stale one (see hv_invalidate_code). A replayed plan's exit that
       recorded no addend (1) reaches its site only through its baked exec-tag check, which already
       guarantees the mapping is the one the plan was recorded with. */
    if (xa > 1) {
        uint64_t host = (uint64_t)(uintptr_t)(b->ram->host + (page_pa - b->ram->pa));
        if (host - (b->va & ~((1ull << HV_TLB_PAGE_BITS) - 1)) != xa) return;
    }
    /* HV_REVIVE: an exit chained within the page goes on the page's list too. Without the knob the stale bodies of a
       written page are only reachable from each other, so their hard links can stay (see above, and hv_invalidate_code);
       with it, lookup() hands one of those bodies back and gives it the present generation, and the patched exit would
       then lead straight into a body the page's write left stale, with no page check on the way: what this lists. */
    int list = xa || hv_knob[HV_K_REVIVE];
    hv_tr_lock(m, HV_TR_CHAIN);
    if (__atomic_load_n(&b->ram->page_gen[hv_block_pg(b)], __ATOMIC_ACQUIRE) != b->gen || m->slot_tseg[idx] || m->slots[idx] ||
        (list && m->slot_xpa[idx])) { /* already on a page's list: hv_slot_xlist_unlink finds it by slot_xpa */
        hv_tr_unlock(m);
        return;
    }
    uint32_t tseg = hv_jit_seg_of(m, b->code);
    int patched = 0;
    uint32_t *finish_site = NULL, *finish_cond = NULL;
    if (list) {
        m->slot_xpa[idx] = hv_xpa_enc(m, b->ram, hv_block_pg(b));
        hv_slot_xlist_insert(m, b->ram, hv_block_pg(b), idx); /* on the target page's list (hv_invalidate_code) */
    }
    __atomic_store_n(slot, hv_slot_enc(m, b->code), __ATOMIC_RELEASE);
    /* And the stub's B, when the target is in its range: a direct branch, no load. Only where the exit's site still
       holds a B (hv_site_is_branch): a slot whose site no longer names one is not this exit's any more, and a write
       there would land in the middle of another block. It is left to its stub, as an exit that could not reach is. */
    site = hv_slot_dec(m, m->slot_site[idx]);
    /* A direct B is written only where the target cannot outlive the site: the pinned tier is never
       taken back, and a site and a target in the same JIT segment go when the segment goes. Any
       other chain is data only (the slot, which the exit's stub follows), so an eviction clears
       the slot through its tag and never rewrites a branch in another segment. */
    int target_pinned = tseg == HV_JIT_PIN_SEG;
    int may_patch = site && (target_pinned || hv_jit_seg_of(m, site) == tseg);
    int64_t off = site ? b->code - site : 0;
    if (!hv_site_is_branch(site)) {
        /* The site names no B: the word belongs to another block than this exit's, so the write is skipped. The first
           few say so in the log, so a run's log tells whether a stale slot was met at all. */
        if (site && m->stats.chain_stale_site++ < 4)
            fprintf(stderr, "hengevm: chain: slot %u's site rx+%llx is not a B (word %08x); block rx+%llx's exit left to its stub\n",
                    idx, (unsigned long long)(site - m->jit.base) * 4, *site,
                    (unsigned long long)(b->code - m->jit.base) * 4);
    } else if (may_patch && off >= -(1 << 25) && off < (1 << 25)) {
        uint32_t insn = 0x14000000u | (uint32_t)(off & 0x3ffffff);
        hv_jit_write(&m->jit, site, &insn, 4);
        patched = 1;
        finish_site = site;
    }
    uint32_t *cond = hv_slot_dec(m, m->slot_cond[idx]);
    if (may_patch && !xa && cond) { /* the conditional branch to that stub, too */
        uint32_t insn = *cond;
        if (hv_branch_retarget(&insn, b->code - cond)) {
            hv_jit_write(&m->jit, cond, &insn, 4);
            finish_cond = cond;
            patched = 1;
        }
    }
    hv_slot_target_insert(m, tseg, site ? hv_jit_seg_of(m, site) : 0u, idx, patched);
    m->stats.chained++;
    if (xa && m->stats_interval) m->stats.xchained++;
    hv_tr_unlock(m);
    /* The instruction-cache maintenance is not part of the slot's state another holder waits on: a
       CPU still running the old branch reaches the target through the slot, which was stored and
       tagged above. Finishing after the unlock keeps the barrier and the icache operation out of
       the critical section publishing and unchaining wait for. */
    if (finish_site) hv_jit_finish_branch(&m->jit, finish_site);
    if (finish_cond) hv_jit_finish(&m->jit, finish_cond, 1);
}

static int run_loop(HvCpu *cpu, int one);

static int run(HvCpu *cpu, int one) {
    int r = run_loop(cpu, one);
    park(cpu);
    hv_self = NULL;
    return r;
}

/* A powered-off CPU waits here, without the big lock, for PSCI CPU_ON. */
static void wait_while_off(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    hv_big_unlock(m);
    park(cpu);
    pthread_mutex_lock(&p->wake_mu);
    __atomic_store_n(&cpu->parked_off, 1, __ATOMIC_SEQ_CST);
    __atomic_store_n(&p->sleeping, HV_SLEEP_CONDVAR, __ATOMIC_SEQ_CST); /* a halt wakes it through hv_cpu_wake */
    while (__atomic_load_n(&cpu->off, __ATOMIC_ACQUIRE) && !cpu->halted) {
        __atomic_store_n(&p->wake_pending, 0, __ATOMIC_SEQ_CST);
        pthread_cond_wait(&p->wake_cv, &p->wake_mu);
    }
    __atomic_store_n(&p->sleeping, HV_SLEEP_NONE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&cpu->parked_off, 0, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&p->wake_mu);
    unpark(cpu);
    hv_big_lock(m);
}

/* Dropping every translation: the CPU that finds a flush pending waits until
   all the others have parked (at this barrier, asleep or off), flushes, and
   lets them go. Nobody holds a lock while waiting here. */
static void stop_the_world(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    pthread_mutex_lock(&m->stw_mu);
    if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) && !m->stw_active) {
        __atomic_store_n(&m->stw_active, 1, __ATOMIC_SEQ_CST);
        int kind = __atomic_exchange_n(&m->flush_pending, 0, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&m->stw_mu);
        hv_machine_kick_all(m);
        if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, HV_PHASE_FLUSH, __ATOMIC_RELAXED);
        for (uint32_t spins = 0;; spins++) {
            int busy = 0;
            for (int i = 0; i < m->ncpus; i++)
                if (m->cpus[i] && m->cpus[i] != cpu && __atomic_load_n(&m->cpus[i]->pc_state->active, __ATOMIC_SEQ_CST)) busy = 1;
            if (!busy) break;
            hv_cpu_process_requests(cpu); /* one of them may be waiting on a TLBI of ours */
            if (spins > 100) sched_yield();
        }
        if (m->gen_checks) for (int i = 0; i < m->ncpus; i++) if (m->cpus[i] && m->cpus[i] != cpu && m->cpus[i]->pc_state->active) fprintf(stderr, "hengevm: flush while cpu %d is active\n", i);
        /* The eviction takes the translation lock itself (evict_begin, from phase 0 to its state
           flip) against the async worker's publish; every CPU is parked here, so nothing else
           waits on it. A full flush keeps the lock around the whole flush. */
        if (kind == HV_FLUSH_EVICT) {
            hv_evict_blocks(m);
        } else {
            hv_tr_lock(m, HV_TR_FLUSH);
            hv_flush_blocks(m);
            /* The placed-code image (HV_JIT_IMAGE, core/jit_image.c): asked when this boot's text
               anchor was found. Here every CPU is parked and, after a full flush, the region is
               reset -- the one moment the previous boot's placed code can go back in at the offsets
               it was written at. */
            hv_jit_image_due_stw(m, cpu);
            hv_tr_unlock(m);
        }
        if (cpu->pc_state) __atomic_store_n(&cpu->pc_state->phase, HV_PHASE_RUN, __ATOMIC_RELAXED);
        pthread_mutex_lock(&m->stw_mu);
        __atomic_store_n(&m->stw_active, 0, __ATOMIC_SEQ_CST);
        pthread_cond_broadcast(&m->stw_cv);
        pthread_mutex_unlock(&m->stw_mu);
    } else if (m->stw_active) {
        park(cpu);
        while (m->stw_active) pthread_cond_wait(&m->stw_cv, &m->stw_mu);
        pthread_mutex_unlock(&m->stw_mu);
        unpark(cpu);
    } else {
        pthread_mutex_unlock(&m->stw_mu);
    }
}

/* The fault handler's unwind (host/vm.c's on_ill): the system took a page of guest RAM back
   and a read of it faulted -- the page is mapped but inaccessible, so any engine path that
   reads guest RAM can hit it, and two CPUs translating the same page fault together. The
   guest cannot carry on -- its memory is gone -- but the process can: the CPU thread leaves
   like a fatal execution error and the machine stops with its own reason, instead of dying
   and taking the log with it. One buffer per thread: the thread that armed it is the thread
   that unwinds. */
static __thread jmp_buf no_ram_recover;
static __thread int no_ram_armed;

int hv_run_no_ram_armed(void) { return no_ram_armed; }

int hv_run_no_ram_unwind(void) {
    if (!no_ram_armed) return 0;
    no_ram_armed = 0;
    siglongjmp(no_ram_recover, 1);
}

int hv_run(HvCpu *cpu) {
    if (cpu->pc_state) {
        cpu->pc_state->thread = mach_thread_self();
        cpu->pc_state->qos_have = HV_QOS_FAST; /* a new thread (a resume makes them anew) starts with the base class */
    }
    if (sigsetjmp(no_ram_recover, 1) != 0) { /* the fault handler unwound this thread */
        hv_fp_leave(cpu);
        hv_big_unlock(cpu->m);
        return HV_EXIT_NO_RAM;
    }
    no_ram_armed = 1;
    hv_big_lock(cpu->m);
    hv_fp_enter(cpu);
    int r = run(cpu, 0);
    hv_fp_leave(cpu);
    hv_big_unlock(cpu->m);
    no_ram_armed = 0;
    return r;
}

int hv_run_one(HvCpu *cpu) {
    hv_big_lock(cpu->m);
    hv_fp_enter(cpu);
    int r = run(cpu, 1);
    hv_fp_leave(cpu);
    hv_big_unlock(cpu->m);
    return r;
}

/* Bring-up aid (log >= 4): report the first block entered with a host address
   in a guest register, which means the translator leaked one. */
static int host_pointer_check(HvCpu *cpu, uint64_t prev_pc) {
    HvMachine *m = cpu->m;
    for (int r = 0; r < 31; r++) {
        uint64_t v = cpu->x[r];
        const char *what = NULL;
        for (int i = 0; i < m->nram && !what; i++)
            if (v - (uint64_t)(uintptr_t)m->ram[i].host < m->ram[i].size && m->ram[i].pa != (uint64_t)(uintptr_t)m->ram[i].host)
                what = "host copy of guest RAM";
        if (v - (uint64_t)(uintptr_t)m->jit.base < m->jit.capacity * 4) what = "JIT region";
        if (v - (uint64_t)(uintptr_t)cpu < sizeof *cpu) what = "HvCpu";
        if (what) {
            fprintf(stderr, "host pointer: x%d = %llx (%s) entering %llx, previous block %llx\n", r,
                    (unsigned long long)v, what, (unsigned long long)cpu->pc, (unsigned long long)prev_pc);
            return 1;
        }
    }
    return 0;
}

static int run_loop(HvCpu *cpu, int one) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = &m->percpu[cpu->index];
    uint32_t since_tick = 0;
    uint64_t next_due = 0; /* host time of this CPU's next timer event, from its last tick (0: none armed) */
    uint64_t last_fault = ~0ull, prev_pc = 0;
    HvBlock *prev_b = NULL;
    uint32_t *pending_chain = NULL;
    uint64_t chain_pc = 0;    /* where that exit was going, and in which state */
    uint32_t chain_flags = 0;
    uint32_t last_reason = HV_EXIT_BRANCH;
    hv_self = cpu;
    m->evict_background = 1; /* the dispatcher scans and unchains between guest runs; not in the stop */
    unpark(cpu);
    for (;;) {
        /* An eviction the guest has been let run during (hv_evict_blocks): when its next visit is due, ask for it.
           With none in flight, ask for one as soon as the writer is in the last segment it may use, so that it is a
           segment's filling ahead of the room being needed (hv_jit_evict_due) and the work can be spread over it. */
        if (m->evict_state == 1) {
            if (!m->evict_resume_at || mach_absolute_time() >= m->evict_resume_at) evict_unchain_now(m);
        } else if (m->evict_state ? mach_absolute_time() >= m->evict_resume_at : hv_jit_evict_due(&m->jit)) {
            request_evict(m);
        }
        if (__atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST) || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST)) {
            stop_the_world(cpu);
            pending_chain = NULL;
            prev_b = NULL;
            continue;
        }
        hv_cpu_process_requests(cpu);
        if (cpu->halted) return HV_EXIT_HALT;
        if (cpu->off) {
            wait_while_off(cpu); /* comes back after CPU_ON, reset to its entry point */
            pending_chain = NULL;
            last_reason = HV_EXIT_EXCEPTION;
            continue;
        }
        /* Someone asked the CPU to leave (the 1 ms kicker, a device, an invalidation): service devices now. */
        int kicked = __atomic_exchange_n(&cpu->exit_req, 0, __ATOMIC_RELAXED) != 0;
        if (kicked && m->big_lock_on) {
            /* Give another CPU its turn. Whatever it does in between may touch
               what this CPU's exclusive monitor watches, so the monitor clears. */
            cpu->excl_addr = ~0ull;
            hv_big_yield(m);
        }
        /* Ticks take the device lock, so not every few blocks: on a kick (the 1 ms
           kicker, a device with work for CPU 0, an interrupt raised for this
           CPU) or once this CPU's own timer is due. */
        if (m->tick && (kicked || (++since_tick >= 64 && (since_tick = 0, (next_due = cpu->timer_due) && mach_absolute_time() >= next_due)))) {
            since_tick = 0;
            next_due = m->tick(m, cpu);
            cpu->timer_due = next_due;
            hv_qos_check(cpu); /* a busy CPU never sleeps: look here too */
        }
        int why = pending_chain ? 0 : kicked ? 1 : last_reason != HV_EXIT_BRANCH ? 2 : 5;
        if (hv_check_interrupts(cpu)) {
            pending_chain = NULL;
            why = 3;
        }
        if (cpu->pc == m->stop_pc || cpu->pc == m->stop_pc2) {
            if (!m->stop_hook) return HV_EXIT_HALT;
            m->stop_hook(cpu);
            pending_chain = NULL; /* every call must come back through here */
        }

        if ((m->log || m->gen_checks) && cpu->el && (cpu->sctlr_el1 & 1) && !((cpu->pc >> 55) & 1) && cpu->pc >= 0x100000000ull) { /* EL1 at a user address: how did we get here? */
            static int reported;
            if (reported++ < 4) {
                fprintf(stderr, "hengevm: el1 at user pc %llx: previous block %llx flags %x (%u insns), exit reason %u, why %d, "
                                "miss site %llx, elr %llx spsr %llx x30 %llx, fast resumes %llu\n  recent:",
                        (unsigned long long)cpu->pc, (unsigned long long)prev_pc, prev_b ? prev_b->flags : 0, prev_b ? prev_b->ninsns : 0,
                        last_reason, why, (unsigned long long)cpu->miss_site, (unsigned long long)cpu->elr_el1,
                        (unsigned long long)cpu->spsr_el1, (unsigned long long)cpu->x[30], (unsigned long long)m->stats.fast_resumes);
                for (int k = 0; k < 16; k++)
                    fprintf(stderr, " %llx", (unsigned long long)p->recent[(p->nrecent + k) & 15]);
                fprintf(stderr, "\n");
                /* The branch that put us here: a direct B or B.cond names the va it goes to, and
                   a register branch (BR/BLR/RET) says the guest's own register chose a user
                   address -- its data, not a placement of ours. The encoding decides which. */
                if (prev_b && prev_b->code) {
                    uint32_t n = prev_b->ninsns < 4 ? prev_b->ninsns : 4, last = prev_b->code[prev_b->ninsns - 1];
                    fprintf(stderr, "  its last words (va %llx):", (unsigned long long)((int64_t)prev_b->va + ((int64_t)prev_b->ninsns - n) * 4));
                    for (uint32_t k = prev_b->ninsns - n; k < prev_b->ninsns; k++)
                        fprintf(stderr, " %08x", prev_b->code[k]);
                    if ((last & 0x7c000000u) == 0x14000000u)
                        fprintf(stderr, " -- B to va %llx", (unsigned long long)((int64_t)prev_b->va + ((int64_t)prev_b->ninsns - 1 + ((int64_t)(last << 6) >> 6)) * 4));
                    else if ((last & 0xff000010u) == 0x54000000u)
                        fprintf(stderr, " -- B.cond to va %llx", (unsigned long long)((int64_t)prev_b->va + ((int64_t)prev_b->ninsns - 1 + ((int64_t)(int32_t)(last << 8) >> 13)) * 4));
                    else if ((last & 0xfffffc1fu) == 0xd61f0000u)
                        fprintf(stderr, " -- BR x%u", (last >> 5) & 31);
                    else if ((last & 0xfffffc1fu) == 0xd63f0000u)
                        fprintf(stderr, " -- BLR x%u", (last >> 5) & 31);
                    else if ((last & 0xfffffc1fu) == 0xd65f0000u)
                        fprintf(stderr, " -- RET x%u", (last >> 5) & 31);
                    fprintf(stderr, "\n");
                }
            }
        }
        if (m->log && !cpu->el && ((cpu->pc >> 55) & 1)) { /* EL0 can never run kernel code: say how we got here */
            static int reported;
            if (reported++ < 4)
                fprintf(stderr, "hengevm: el0 at kernel pc %llx: previous block %llx, exit reason %u, why %d, miss site %llx, "
                                "elr %llx spsr %llx x30 %llx\n",
                        (unsigned long long)cpu->pc, (unsigned long long)prev_pc, last_reason, why,
                        (unsigned long long)cpu->miss_site, (unsigned long long)cpu->elr_el1,
                        (unsigned long long)cpu->spsr_el1, (unsigned long long)cpu->x[30]);
        }
        if (m->on_kernel_entry && cpu->el == 1 && ((cpu->pc >> 55) & 1)) {
            /* The first kernel block: before XNU runs, so a host fixup can finish the device tree
               while the kernel has not read boot_args' deviceTreeLength into its DTEnd yet. */
            void (*entry)(HvMachine *) = m->on_kernel_entry;
            m->on_kernel_entry = NULL; /* one shot: XNU entry happens once */
            entry(m);
        }
        /* The plan's comparable phase labels: iBoot's exit is the first high-VA EL1 block (this
           site is on every miss, so the first kernel and first user translations are caught),
           and userspace's start is the first EL0 one. One line each, per machine. The print runs
           as print_stats does: the host FPCR/FPSR hold the guest's here, so park them around it
           (an fprintf's FP use under the guest's FPCR/FPSR shows up as wrong results in it). */
        if (milestones_lazy()) {
            /* "First user code" is only meaningful after the kernel is in: the CPU's el field is the
               reset value (0) for a boot's first blocks, and iBoot runs before the guest raises EL1
               -- without the gate the line fired at 9.7 ms into every boot, before iBootStage1. */
            int say = cpu->el == 1 ? (int)((cpu->pc >> 55) & 1)
                                   : !cpu->el && (m->milestones & (1u << HV_MS_KERNEL));
            if (say) {
                hv_fp_leave(cpu);
                uint64_t fpzero = 0;
                __asm__ volatile("msr fpcr, %0" ::"r"(fpzero));
                hv_machine_milestone(m, cpu->el ? HV_MS_KERNEL : HV_MS_USER,
                                     cpu->el ? "kernel entry" : "first user code");
                hv_fp_enter(cpu);
            }
        }
        uint64_t pa;
        uint32_t avail;
        /* What the block at this pc is, without fetching its page when the front cache already
           knows: a hit needs no code, only the block. A miss fetches, which is what raises the
           instruction abort when the page is not there to run. */
        uint32_t bflags = block_flags(cpu);
        int once = cpu->nogroup_once == cpu->pc + 1;
        HvBlock *b = once ? NULL : front_hit(cpu, cpu->pc, bflags, &pa);
        const uint32_t *code = NULL;
        if (!b) {
            code = hv_mmu_fetch(cpu, cpu->pc, &pa, &avail);
            if (!code) { /* the instruction abort was taken */
                /* The pc is the vector now, not the branch target: the exit that got
                   here must not be chained to whatever runs next (that put EL0 code
                   on a path straight into the kernel's vector code). */
                pending_chain = NULL;
                if (cpu->pc == last_fault) return HV_EXIT_FAULT_LOOP;
                last_fault = cpu->pc;
                continue;
            }
            iboot_maybe_patch(cpu, cpu->pc, pa);
        }
        last_fault = ~0ull;
        uint64_t flushes = m->stats.block_flushes + m->stats.evictions;
        if (!b) b = lookup(cpu, cpu->pc, pa, bflags, code, avail);
        /* A flush or eviction while translating may have freed the slot the last exit came
           through, and new blocks may have it now: chaining it would rewrite one of theirs. */
        if (m->stats.block_flushes + m->stats.evictions != flushes) pending_chain = NULL;
        if (!b) {
            /* Everything is about to be dropped, or just was (another CPU may have
               done the flush this lookup asked for): try again after. */
            if (m->flush_pending || __atomic_load_n(&m->stw_active, __ATOMIC_SEQ_CST) ||
                __atomic_load_n(&m->evict_state, __ATOMIC_RELAXED) ||
                m->stats.block_flushes + m->stats.evictions != flushes) continue;
            fprintf(stderr, "hengevm: cannot translate block at %llx\n", (unsigned long long)cpu->pc);
            park(cpu);
            return HV_EXIT_UNSUPPORTED;
        }
        /* Remember it for indirect branches (not the tests' stop PC: that must reach us). */
        /* Each half has its own salt, selected by the block's EL flag; the VA's bit 55 is not the EL: iBoot
           runs EL1 at low VAs, where that bit is clear as it is for EL0. */
        int kernel = b->flags & HV_BLOCK_EL1;
        if (m->chain && b->va != m->stop_pc && b->va != m->stop_pc2) {
            HvPerCpu *pcs = cpu->pc_state;
            uint64_t *t = pcs->ijc + (size_t)(b->flags & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
            uint64_t tag = b->va ^ cpu->ijc_salt[kernel];
            uint64_t *set = hv_ijc_set_ptr(t, tag);
            uint64_t *ent = hv_ijc_lookup(t, tag);
            if (why == 5 && ent) {
                why = 4; /* it was cached: not a miss */
                static int dbg = -1, shown;
                if (dbg < 0) dbg = getenv("HV_IJC_DEBUG") != NULL;
                if (dbg) { /* what instruction came just before the target (put_exit leaves with pc + 4) */
                    static uint64_t hist[4], total;
                    uint32_t before = 0;
                    uint64_t off = b->pa - b->ram->pa;
                    if (off & 0x3fff) memcpy(&before, b->ram->host + off - 4, 4);
                    int k = cpu->miss_site ? 0 : before == 0xd5033fdf ? 1 : (before & 0xfff00000u) == 0xd5100000u ? 2 : 3;
                    hist[k]++;
                    if (++total % 200000 == 0)
                        fprintf(stderr, "ijc cached-miss kinds: ijc site %llu, after ISB %llu, after MSR %llu, other %llu\n",
                                (unsigned long long)hist[0], (unsigned long long)hist[1], (unsigned long long)hist[2],
                                (unsigned long long)hist[3]);
                    static uint64_t msrs;
                    if (k == 2 && ++msrs % 20000 == 0)
                        fprintf(stderr, "ijc cached-miss msr: S%u_%u_C%u_C%u_%u\n", 2 + ((before >> 19) & 1), (before >> 16) & 7,
                                (before >> 12) & 15, (before >> 8) & 15, (before >> 5) & 7);
                    static uint64_t others;
                    if (k == 3 && ++others % 50000 == 0 && shown < 60) {
                        shown++;
                        fprintf(stderr, "ijc cached-miss other: target %llx el%u reason %u, insn before %08x\n", (unsigned long long)b->va, cpu->el, last_reason, before);
                    }
                }
                if (0) {
                    shown++;
                    uint32_t last = 0;
                    if (prev_b && prev_b->ninsns)
                        memcpy(&last, prev_b->ram->host + (prev_b->pa - prev_b->ram->pa) + 4 * (prev_b->ninsns - 1), 4);
                    fprintf(stderr, "ijc cached-miss: target %llx flags %x from site %llx (prev block %llx flags %x, %u insns, last %08x, reason %u)\n",
                            (unsigned long long)b->va, b->flags, (unsigned long long)cpu->miss_site,
                            (unsigned long long)prev_pc, prev_b ? prev_b->flags : 0, prev_b ? prev_b->ninsns : 0, last, last_reason);
                }
            }
            if (m->stats_interval) { /* what the fill replaces: nothing (cold), another salt's entry, or another target */
                uint64_t old = set[2 * (HV_IJC_WAYS - 1)];
                int kind = !old ? 0 : (old >> 48) != (tag >> 48) ? 1 : 2;
                if (kind == 1) { /* another salt: is it still in use, or dead (dropped address space, reset)? */
                    uint32_t c = (uint32_t)(old >> 48);
                    int alive = kernel ? (c ^ 0xffff) == cpu->kernel_gen : cpu->asid_cid[cpu->cid_asid[c]] == c;
                    if (!alive) kind = 3;
                }
                hv_cpu_stats(cpu)->fill_kind[kind]++;
            }
            if (hv_ijc_fill_checked(cpu, b) && m->stats_interval) hv_cpu_stats(cpu)->ijc_fills++;
        }
        /* The block before left through a chainable direct branch to this one: link them. */
        /* Only if nothing in between (an abort, an interrupt) sent the CPU elsewhere. */
        if (pending_chain && !m->trace && b->va == chain_pc && b->flags == chain_flags) chain(m, pending_chain, b);
        pending_chain = NULL;
        if (m->trace) fprintf(stderr, "block %llx el%u\n", (unsigned long long)cpu->pc, cpu->el);
        if (m->log >= 4 && host_pointer_check(cpu, prev_pc)) return HV_EXIT_UNSUPPORTED;
        prev_pc = cpu->pc;
        prev_b = b;
        if (m->stats_interval) hv_cpu_stats(cpu)->why[why]++;
        p->recent[p->nrecent++ & 15] = cpu->pc | cpu->el;
        if (why == 5 && m->stats_interval) {
            int kind = 6;
            /* A plain walk: fetching could raise an abort in the guest. */
            HvWalk w;
            uint32_t i = 0;
            if (cpu->miss_site) hv_mmu_walk(cpu, cpu->miss_site, HV_ACC_EXEC, cpu->el, &w);
            if (cpu->miss_site && !w.fsc && hv_phys_read(m, w.pa, &i, 4) == 0) {
                if ((i & 0xfffffc1fu) == 0xd65f0000u || (i & 0xfffffbffu) == 0xd65f0bffu) kind = 0;         /* RET, RETAA/AB */
                else if ((i & 0xfe9f0000u) == 0xd61f0000u) kind = 1; /* BR, BLR and their PAC forms (bit 24) */
                else if ((i & 0x7c000000u) == 0x14000000u) kind = 2;                                         /* B, BL */
                else if ((i & 0xff000010u) == 0x54000000u || (i & 0x7e000000u) == 0x34000000u ||
                         (i & 0x7e000000u) == 0x36000000u) kind = 3;                                        /* B.cond, CB(N)Z, TB(N)Z */
                else if ((i & 0xfff8f01fu) == 0xd500401fu) kind = 4;                                         /* MSR (immediate) */
                else kind = 5;
            }
            hv_cpu_stats(cpu)->miss_kind[kind]++;
        }
        cpu->miss_site = 0; /* only the next lookup miss sets it again */
        cpu->exit_reason = HV_EXIT_BRANCH;
        cpu->last_stub = 0;
        cpu->icount++;
        /* The ring's eviction keeps what is used: one entry in 32 marks the block's segment (hv_jit_use). */
        if (!(++p->use_mark & 31)) hv_jit_use(&m->jit, b->code);
        uint64_t entered = ++hv_cpu_stats(cpu)->blocks;
        if (m->stats_interval && cpu->index == 0 && (entered & 0xffff) == 0) print_stats(cpu);
        if (m->gen_checks && ((uint64_t)(b->code - m->jit.base) >= hv_jit_extent(&m->jit) || b->jit_gen != __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)))
            fprintf(stderr, "hengevm: cpu %u entering %p (rx+%llx, used %llx) for va %llx: block gen %u, now %u, maker %u\n", cpu->index, (void *)b->code, (unsigned long long)(b->code - m->jit.base) * 4, (unsigned long long)m->jit.used * 4, (unsigned long long)b->va, b->jit_gen, m->jit_gen, b->maker);
        hv_enter(cpu, b->code);

        if (cpu->exit_reason == HV_EXIT_BRANCH && cpu->last_stub && m->chain) {
            pending_chain = (uint32_t *)(uintptr_t)cpu->last_stub;
            chain_pc = cpu->pc;
            chain_flags = block_flags(cpu); /* the exiting block's state (a block ends where its state changes) */
        }
        last_reason = cpu->exit_reason;
        switch (cpu->exit_reason) {
        case HV_EXIT_BRANCH:
        case HV_EXIT_EXCEPTION:
        case HV_EXIT_SYSREG:
        case HV_EXIT_FLUSH:
            break;
        case HV_EXIT_WFI:
            if (wait_for_interrupt(cpu) != 0) return HV_EXIT_WFI;
            break;
        default:
            return (int)cpu->exit_reason;
        }
        if (one) return HV_EXIT_BRANCH;
    }
}

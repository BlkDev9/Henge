#ifndef HENGEVM_MACHINE_H
#define HENGEVM_MACHINE_H

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

#include "cpu.h"
#include "jit_region.h"
#include "trans_cache.h"

/* Guest physical memory: RAM regions backed by host memory, and MMIO regions
   handled by device callbacks. The fast path only ever sees RAM. */
typedef struct HvPageSmc {
    uint64_t mask;   /* hv_code_bits's 64ths of the page that hold noted instructions */
    uint64_t xlat;   /* translations of this page under way (the old uint8_t counter, wide for one LDAPUR pair) */
} HvPageSmc;

typedef struct HvRam {
    uint64_t pa, size;
    uint8_t *host;
    int readonly;
    uint8_t *code_pages; /* one byte per 16 KB page: a translated block came from here (2^pages_log2 of them) */
    uint32_t pages_log2;
    uint32_t *page_gen;  /* per page: bumped to invalidate the blocks translated from it */
    /* HV_SMC_FINE (hv_code_written in machine.c): per page, which 64ths of it hold instructions a block
       was made from, and the translations of its code under way. One pointer per TLB entry names a
       page's word pair (HvPerCpu.tlb_smc), so the code-page store island checks both with two loads;
       the writes outside those parts since its blocks last went stay in code_quiet. */
    HvPageSmc *smc;
    uint16_t *code_quiet;
    /* HV_PAGE_UNIT: per page, the stamp of the last page-unit attempt (gen, flags, jit_gen and state;
       core/translate.c hv_translate_unit_try). 0 means none; a changed generation or full flush makes
       the old stamp stale. Allocated only while the page-unit knob is on. */
    uint64_t *unit;
    /* Per page and CPU: up to three TLB entries (slot << 2 | table, plus 1;
       HV_WHINT_BITS bits each) that mapped the page writable, or HV_WHINT_MANY when there
       were more. When the page becomes code only those are dropped, not a whole
       TLB scanned. */
    uint64_t *whint;     /* CPU-major: whint[cpu * npages + page], so CPUs filling the same pages write their own lines */
    /* Per page: the VA page (| 2) its blocks have been cached as branch targets under since its code last changed;
       0 none, ~0 more than one. So a code change drops just those cached targets (hv_invalidate_code). */
    uint64_t *ijc_va;
    /* Per page: the exits from other pages chained into it (a slot + 1, 0 none), listed through HvMachine.slot_xnext,
       so its code changing unchains just those (it scanned every such exit, under the translation lock: 2.3% of the
       phone's busy time at a login, and the other CPUs waited for the lock). */
    uint32_t *xhead;
    size_t npages;
    uint64_t *code_hash; /* HV_CODE_CHECK (debugging): each code page's contents when it became code */
} HvRam;

typedef struct HvMmio {
    uint64_t pa, size;
    void *opaque;
    uint64_t (*read)(void *opaque, uint64_t off, unsigned size);
    void (*write)(void *opaque, uint64_t off, uint64_t val, unsigned size);
    const char *name;
    int self_locked;     /* the device takes its own lock (the GIC): no device lock around it */
    /* A read the engine may complete from the memory slow path WITHOUT saving the guest's SIMD
       state (hv_mem_fast_device, core/mmu.c): the device must guarantee the call touches no FP/SIMD
       register (compiled -mgeneral-regs-only) and calls nothing that might. NULL: every read goes
       by the helper. Returns 1 and the value when handled, 0 to fall back to the ordinary read. */
    int (*fast_read)(void *opaque, uint64_t off, unsigned size, uint64_t *out);
} HvMmio;

/* The busiest MMIO addresses this interval, hashed by physical address: which device, and which of its registers,
   the guest is polling. The stats line names them; the top site also keeps the guest PC, access size and last
   value so a poll loop can be located without another build. */
#define HV_MMIO_SKETCH 64
typedef struct { uint64_t pa, n, pc, val; uint32_t aux; } HvMmioHit;

typedef struct HvBlock {
    uint64_t va, pa;
    struct HvBlock *next;
    uint32_t *code;
    struct HvRam *ram;   /* where its page lives, for a quick staleness check */
    uint32_t gen;        /* page_gen of its page when translated */
    uint32_t jit_gen;    /* full flushes when it was made */
    uint32_t hash_prev;  /* previous block index + 1 in this bucket, or 0 at the head */
    uint16_t flags;      /* HV_BLOCK_* state the translation depends on */
    uint8_t ninsns;
    uint8_t maker;       /* the CPU that translated it (index + 1; HV_MAKER_UNIT for a page-unit block;
                            HV_MAKER_NOGROUP when translated plain after a group miss); 0: not a CPU, as in tests */
    /* HV_REVIVE: the sum of the guest instructions it was made from, in two halves (0: none, as for a block
       published while its page was being written), so a block dropped by a page write can be put back rather than
       translated again when the bytes it was made from are unchanged. */
    uint32_t sum_lo, sum_hi;
} HvBlock;
_Static_assert(sizeof(HvBlock) == 64, "compact block record");

/* Per JIT segment: the exits other segments chained into it (see HvMachine.slot_inc). */
typedef struct { uint32_t *v; uint32_t len, cap; } HvSlotInc;

/* The block's 16 KB page index within its RAM region, from ram/pa (once a uint64_t field here). */
static inline uint64_t hv_block_pg(const HvBlock *b) {
    return (b->pa - b->ram->pa) >> HV_TLB_PAGE_BITS;
}
#define HV_MAKER_NOGROUP 0x80u
#define HV_MAKER_UNIT    0x40u /* a block of a page unit: its own-page exits are linked into the unit, not chained */

#define HV_BLOCK_EL1   1u        /* translated for EL1 (selects tlb[1]) */
#define HV_BLOCK_FPOFF 2u        /* CPACR_EL1.FPEN traps FP/SIMD at this EL */
#define HV_BLOCK_SPX   4u        /* EL1 with SPSel = 1 (SP_EL1 in use, SP_EL0 banked) */
#define HV_BLOCK_PAN   8u        /* EL1 with PSTATE.PAN set (selects TLB table 2) */
#define HV_BLOCK_DZE   16u       /* SCTLR_EL1.DZE: DC ZVA runs at EL0 (else it is undefined there) */
#define HV_BLOCK_UCI   32u       /* SCTLR_EL1.UCI: cache maintenance runs at EL0 (else it is undefined there) */
#define HV_BLOCK_DEAD  0x8000u   /* retired by a one-shot plain translation: stays in its hash chain, no key lookup matches it */

#define HV_MAX_RAM 8
#define HV_MAX_MMIO 48
#define HV_BLOCK_HASH (1 << 21) /* one bucket per block: chains are walked on every front-cache miss */
#define HV_JC_BITS 16
#define HV_MAX_BLOCKS (3 << 20) /* a macOS boot runs well over a million distinct blocks; a full flush retranslates them all */
#define HV_PROF_RING (1 << 16)
#define HV_MAX_SLOTS (6 << 20)  /* chainable exits: about two per block */
#define HV_FLUSH_EVICT 2        /* flush_pending: the code cache is full; taking back its oldest segment will do */

/* What held the translation lock while another CPU waited on it (--stats): which path to shorten. */
enum {
    HV_TR_OTHER = 0, HV_TR_PUBLISH, HV_TR_RETIRE, HV_TR_REVIVE, HV_TR_CHAIN,
    HV_TR_UNCHAIN, HV_TR_INVALIDATE, HV_TR_FLUSH, HV_TR_EVICT_BLOCKS, HV_TR_IMAGE, HV_TR_COUNT
};

/* Counters for --stats: where the time goes. */
typedef struct HvStats {
    uint64_t blocks, translations, block_flushes;
    uint64_t evictions, evict_ticks, evict_blocks, evict_unchained; /* code-cache segments taken back, host ticks it took, blocks dropped, chained exits undone */
    uint64_t evict_slot_only; /* surviving exits unchained by clearing the slot alone */
    uint64_t evict_own;       /* chains left to the drain: their site is in the evicted segment (HV_EVICT_OWN) */
    uint64_t evict_sweep_skipped; /* last-visit sweeps not run (HV_EVICT_SWEEP off): every writer moves a slot's
                                     value and its tag together, so the sweep is a net, not work (dispatch.c) */
    uint64_t evict_inc_flat;  /* evictions whose incoming slots the flat scan walked (HV_EVICT_INC off,
                                 or a segment whose list could not grow) */
    uint64_t evict_slices;    /* visits an eviction took: the guest ran between them (HvMachine.evict_slice_us) */
    uint64_t evict_visit_max; /* the longest single visit of any eviction: what the guest was stopped for in one go */
    uint64_t evict_hurried;   /* visits that did the rest of the eviction in one go: the writer had no room to run in */
    uint64_t evict_phase[4];  /* of those ticks: caches, blocks and hash; the chains and the slots; the icache lines;
                                 the walk of the slot target tags that builds the list (evict_scan) */
    uint64_t flush_smc, flush_ic, flush_full;  /* why translations were dropped */
    uint64_t chained, ijc_fills, ijc_resets;
    uint64_t xchained;
    uint64_t chain_stale_site; /* chain(): exits whose slot's site no longer held a B, left to their stub (core/dispatch.c) */
    uint64_t plan_bad;         /* plans a replay refused: a site not a B or outside its block (core/translate.c) */
    uint64_t kick_src[5];     /* exit_req set by: a request (TLBI), hv_cpu_wake, kick_all and the kicker's per-CPU kicks, hv_machine_wake, the CPU itself */        /* of them, exits to another page (TLB-checked) */
    uint64_t syncs, sync_ticks;        /* TLBI acks waited for, and host ticks spent waiting */
    uint64_t sync_len[4], sync_len_ticks[4]; /* those waits by length: under 10 us, 100 us, 1 ms, longer */
    uint64_t sync_probe[4];            /* a wait 100 us long looks at the other CPU: thread off a core, on one, mid walk, mid cache fill */
    uint64_t sync_phase[6];            /* a wait 1 ms long: the other CPU running (guest code or dispatcher), translating, in a helper,
                                          waiting for acks itself, at the flush barrier; or its thread off a core */
    uint64_t sync_boosts, sync_boost_low; /* sync waits past 1 ms that nudged the waited-for CPU's thread up in importance
                                          (HV_SYNC_BOOST), of them on a thread with no importance of its own */
    uint64_t dev_waits, dev_wait_ticks; /* device lock taken while another CPU held it */
    uint64_t tr_waits, tr_wait_ticks;   /* translation lock likewise */
    /* Translation lock waits and hold ticks by HV_TR_* owner (--stats): which path holds it and
       whether eviction, chaining, publishing or invalidation is what a CPU is waiting for. */
    uint64_t tr_waits_by[HV_TR_COUNT], tr_wait_ticks_by[HV_TR_COUNT], tr_hold_ticks[HV_TR_COUNT];
    uint64_t words_inline, words_ool, words_pool; /* translated code size by part */
    uint64_t words_ool_kind[5]; /* of words_ool: 0 exit stub, 1 sysreg/MRS helper, 2 TLB-miss slow path, 3 unused (the page-end recheck is gone: the fast check is exact), 4 group copy */
    uint64_t cold_sampled, cold_hits; /* the cache the last flush dropped: blocks sampled, and how many were wanted again */
    uint64_t refills;
    uint64_t refill_failed;   /* of refills: hv_tlb_refill returned 1 and the helper has to emulate the access */
    uint64_t ijc_light;       /* branch-cache misses resolved without the dispatcher (hv_ijc_resolve) */
    uint64_t ijc_light_raw, ijc_light_lookup; /* of ijc_light: the raw-VA path (a return-table miss) and the cache-lookup path (BR/BLR etc.) */
    uint64_t stash_saves, stash_hits, stash_entries; /* user TLB entries kept across process switches */
    uint64_t code_protects;   /* pages that became code (every CPU's TLB scanned for writable entries) */
    uint64_t tlb_miss_kind[4]; /* TLB misses: EL0 empty, EL0 other page there, EL1 empty, EL1 other page there */
    uint64_t stash_stale;     /* process switches that found the stash dropped by a TLBI meanwhile */
    uint64_t slow_why[6];
    uint64_t small_pages;     /* of the TLB misses above: the guest maps the page with a granule under 16 KB (4 KB), which the TLB cannot hold */
    struct { uint64_t mb, n; } small_at[8]; /* where (VA >> 20, bit 0 = EL1) the first 8 such regions were */     /* slow accesses by cause: MMIO, code-page write, page end, TLB miss, other, TLB entry there but mismatched */
    uint64_t slow_kind[12];   /* hv_mem_emulate calls by HV_MEM_* kind */
    uint64_t light_kind[4];
    uint64_t light_fail[4];
    uint64_t ijc_refuse[3];   /* of light_fail[0]'s odd: a stop pc or chain off, an EL mismatch with the flags, an unaligned target */
    uint64_t light_walks;
    uint64_t fast_resumes;
    uint64_t fr_fail[5];    /* SVCs and ERETs that went to their block without the dispatcher */
    uint64_t protect_kind[3]; /* a page becoming code, per CPU: not mapped writable, one entry, scan */
    uint64_t light_region[2]; /* user light fills: in the shared region (0x18..0x28 << 28), elsewhere */
    uint64_t chained_early;   /* exits chained as their block was placed */
    uint64_t wfe_waits;       /* WFEs that waited on the monitored word in place */
    uint64_t wfe_idle;        /* WFEs with nothing monitored that waited in place for an interrupt or event */
    uint64_t isr_waits;       /* ISR_EL1 reads that found nothing pending and waited as such a WFE would */
    uint64_t qos_moves;       /* this CPU's thread changing its class (HvQos) */
    uint64_t tlbi_deferred;   /* TLBIs whose remote acknowledgement this CPU deferred to its next DSB */
    uint64_t aot_queued, aot_dropped; /* pages handed to the async pre-placement worker, and pages it did not take */
    uint64_t kind_insns[16], kind_words[16]; /* --stats: inline words by instruction kind (HvInsnKind), as translated */
    uint64_t posted_kind[4];
    uint64_t race_kind[3];    /* remote drops that raced: walk under way, cache fill under way, either during the drop */
    uint64_t race_other_page; /* HV_WALK_LOG: drops not counted as raced, the walks meanwhile being of other pages */  /* TLBIs other CPUs had to do themselves: a page or small range that raced, a big range, the rest (ASID, all) */
    uint64_t range_spared;    /* big user-range TLBIs that needed no cached targets dropped */
    uint64_t code_ijc[3];     /* code changes: no cached target into the page, its VA page's targets dropped, all dropped (HV_IJC_PAGES) */
    uint64_t ijc_reset_kind[4]; /* whole branch-cache drops: user half, kernel half, one process's by TLBI ASID, one process's by a range of 64 MB or more */
    uint64_t kernel_ranges;   /* big kernel-range TLBIs, dropped by range rather than with everything */
    uint64_t tlb_range_flushes; /* and that dropped only the TLB entries in the range */     /* of hv_ijc_resolve's lookups, ones that walked for the target page */   /* hv_ijc_resolve could not: chaining off/odd target, filters full, no TLB entry, block not made yet */   /* the same for hv_ijc_resolve's fills */
    uint64_t fill_kind[4];    /* ijc fills into an empty slot, over another live salt, over the same salt, over a dead salt */
    uint64_t flush_why[8];
    uint64_t ttbr1_base_flushes, ttbr1_asid_flushes; /* TTBR1 changes: kernel-only flush (base only) and kernel-only with TCR.A1's ASID field also changed */
    uint64_t ttbr1_asid_only;  /* TTBR1 writes that changed only the ASID field under TCR.A1: no translation changed, no flush */
    uint64_t smc_kept, smc_quiet, smc_atomic; /* HV_SMC_FINE: writes to a code page that kept its blocks; pages dropped for too many such writes, and by atomics */
    uint64_t revived, revive_changed, revive_born_stale, revive_unchained; /* HV_REVIVE: stale blocks put back, lookups whose instructions had changed, blocks published stale, in-page exits unchained */
    uint64_t flush_after_switch[4];
    uint64_t flush_checked, flush_check_entries, flush_check_bad, flush_check_af; /* HV_SWITCH_FLUSH=2: flushes checked, entries walked, out of date (the flush was done), only the access flag */
    uint64_t flush_skipped;   /* TLBI all here right after a process switch, left out (HV_SWITCH_FLUSH=1) */
    uint64_t flush_skipped_late; /* of them, 20-500 us after the switch at a kernel PC seen within 20 us of one (HV_SWITCH_FLUSH=3) */ /* TLBI all here, by time since this CPU's last TTBR0 change: <2 us, <20 us, <200 us, later */
    struct { uint64_t pc, n; } flush_pc[8]; /* where TLBI all here comes from (first 8 PCs seen) */    /* whole-TLB flushes: TLBI all (local), TLBI all (shared), SCTLR, TTBR1, TCR, MAIR, range of everything, requests overflowed */
    uint64_t reset_why[8];    /* cache drops: full flush, TLBI by ASID, TLBI user VA, TLBI kernel VA, code change, user VA in every ASID (whole user half), keyed filter full, big user range */
    uint64_t why[6];          /* dispatcher entries by cause: chain fill, kick, exception/sysreg, interrupt, cached target, cache miss */
    uint64_t miss_kind[7];    /* cache misses by the branch that missed: RET, BR/BLR, B/BL, conditional, MSR, other, unknown */
    uint64_t translate_ticks, translated_insns, translated_words; /* time spent translating, guest and host code size */
    uint64_t cache_replays;   /* blocks placed from the persistent translation cache instead of being emitted */
    uint64_t unit_passes;     /* page units built (HV_UNIT): a page's other block starts translated in one pass */
    uint64_t unit_blocks;     /* blocks placed by those passes */
    uint64_t unit_links;      /* unit links patched to their target block in the same pass */
    uint64_t unit_links_skipped; /* unit links left on their fallback: the target block is in another JIT segment */
    uint64_t aot_placed;      /* blocks placed ahead of execution by HV_AOT's pass (hv_translate_precache_page) */
    uint64_t image_blocks;    /* blocks put back by the placed-code image (HV_JIT_IMAGE, core/jit_image.c) */
    uint64_t image_words;     /* JIT words they brought back with them */
    uint64_t image_skip;      /* blocks the capture left out: the file's byte budget was spent */
    uint64_t cache_spill;     /* of them, from the spill file: what making room dropped and kept */
    uint64_t replay_key_hits, replay_key_bad; /* direct (va,pa,flags) lookups answered / found but unusable: hash, plan parse or placement failed */
    uint64_t replay_content_hits, replay_content_miss; /* same-bytes (content) lookups that placed the block / found nothing */
    uint64_t replay_anchor0;  /* plans placed that were recorded before their boot's text anchor was known: indexed by raw VA, so slid kernels can only answer them through content */
    uint64_t retrans_va, retrans_vapa; /* translations of a VA (and VA+PA) translated before: diagnostics */
    uint64_t helper[16];      /* by HV_OP_* */
    uint64_t tlb_flushes, fetch_walks, exceptions, interrupts;
    uint64_t wc_hits, wc_misses; /* walk-cache answers: a hit skips read_desc entirely (mmu.c hv_mmu_walk); a miss walked the tables (faults are not cached, so a miss that faults counts here too) */
    uint64_t dtlb_hits, dtlb_fills; /* device-translation cache: non-RAM mappings (MMIO) answered without a page-table walk */
    uint64_t wc_replaced;        /* inserts with no empty way and no spent half: that set was full, so capacity (or the spaces sharing it), not a drop, is what the miss cost */
    uint64_t wc_check_bad;       /* HV_WC_CHECK: hits whose answer the tables no longer give (the hit was walked again and differed) */
    uint64_t wfi, wfi_ticks;  /* WFI exits, host ticks spent asleep */
} HvStats;

#define HV_MAX_CPUS 8
_Static_assert(HV_MAX_CPUS <= UINT8_MAX, "block maker must hold every CPU index plus one");
#define HV_WHINT_MANY (1ull << 63) /* whint: more than three; else up to three TLB codes + 1, HV_WHINT_BITS bits each */
#define HV_WHINT_BITS 21 /* a TLB code is 18 bits since HV_TLB_BITS went to 16 (262143 max, +1); three fields and MANY fit in 64 */

/* What each CPU has to itself and keeps across hv_cpu_reset (tests copy HvCpu
   structs around, so it lives here, by CPU index): its indirect-branch cache and
   the filters for dropping entries from it, the front cache of blocks, its
   interrupt lines and its wakeup. */
/* A process's user TLB entries, put aside when it is switched out (TTBR0 now
   names another address space) and put back when it comes back, as a TLB
   tagged by ASID keeps them. Any TLBI that could touch the address space
   (here or from another CPU) bumps gen; a stash whose gen moved is dropped. */
#define HV_STASHES 8
#define HV_STASH_CAP 1024
/* Two hash bits per saved page: a single-page TLBI tests the stash's filter
   before scanning its entries, which are otherwise walked for every page the
   guest invalidates (tens of thousands a second on macOS 27). False positives
   only cost a scan; a cleared entry leaves its bits behind, harmlessly. */
#define HV_STASH_PF_WORDS 128
typedef struct HvTlbStash {
    uint64_t ttbr0;      /* the address space (0: empty); read by other CPUs */
    uint32_t gen;        /* bumped by TLBIs (atomic) */
    uint32_t saved_gen;  /* gen when the entries were saved */
    uint32_t n;
    uint64_t used;       /* for replacing the least recently saved */
    uint32_t *slot;      /* hv_tlb_code, as user_fills */
    HvTlbEntry *ent;
} HvTlbStash;

/* The device translation cache (mmu.c): non-RAM (MMIO) mappings, which the main TLB cannot hold
   because its entry is a host addend. A page-table walk of a device page costs several dependent
   descriptor reads; the xHCI poll loop in the 2026-12-26 log walked one MMIO page ~2M times a
   second. Same key and invalidation as the walk cache (address space, VA, TCR/MAIR/SCTLR state,
   per-space and half generations) plus the leaf descriptor re-read. */
#define HV_DEV_TLB_ENTRIES 8
typedef struct HvDeviceTlbEntry {
    uint64_t va_base, space, pa_base, desc_pa, desc, state;
    uint32_t bgen;
    uint8_t valid, half, shift, attr, ap, ap_table, uxn, pxn, level;
} HvDeviceTlbEntry;

typedef struct HvPerCpu {
    /* Interrupt lines into this CPU, driven by the GIC. First and together:
       translated code reads both with one load (HvCpu.lines_ptr). */
    int irq_line, fiq_line;
    HvDeviceTlbEntry dev_tlb[HV_DEV_TLB_ENTRIES];
    uint32_t dev_tlb_clock;
    uint64_t *ijc;           /* indirect-branch cache tables (cpu->ijc points here) */
    uint64_t ijc_pages[2][1024]; /* hashed bitmap of the user pages any process cached targets in (for all-ASID TLBIs) */
    /* Hashed bitmap of (page, salt) pairs with cached targets: a TLBI for one
       address space drops its entries only if that address space cached
       something in the page. A new salt makes old bits meaningless, so this is
       only cleared (with the whole cache) when it gets an eighth full. */
    uint64_t ijc_keyed[1 << 14];
    uint32_t ijc_keyed_count;
    uint32_t ijc_tables_used; /* bit per flags value whose table was ever filled */
    /* Exactly which (user id, user page) pairs have cached targets: a hash set,
       so unmapping a big range of one address space drops only its code pages'
       entries instead of the whole address space's. Emptied with the user half. */
    uint64_t *ucode;
    uint32_t ucode_count;
    /* Per user id: which 32 MB chunks of its VA (hashed into 256) have cached
       targets, so a TLBI for a big range elsewhere (data, nearly always) drops nothing. */
    uint64_t (*cid_chunks)[4];
    uint64_t last_fill[2];
    /* Per half, hashed by (page ^ salt): which 256-byte pieces of the page have
       cached targets, so dropping a page clears 64 entries per piece instead of
       all 4096. A slot two keys wanted is spoiled (key ~0: scan it all); only
       this CPU empties one again, after clearing its page. */
    struct { uint64_t key, bits; } ijc_hint[2][4096];   /* page ^ salt of the last fill in each half: its filter bits are set already */
    uint64_t recent[16];      /* debugging: the last blocks the dispatcher entered (pc | el) */
    struct { uint64_t from, to, spsr; uint32_t kind, el; } elchg[16]; /* debugging: last exception entries (kind = type) and ERETs (kind 9) */
    uint32_t nelchg;
    uint64_t nrecent;
    /* Direct-mapped cache in front of the hash, with the VA beside the block so
       a slot holding another block is passed over without reading it. `key` is
       the exec tag the CPU's TLB held for the block's page when it was entered:
       while the TLB still holds that tag the page is the one the block was made
       from, so the dispatcher enters it without fetching the page to prove it
       (front_hit, dispatch.c). HV_TLB_INVALID when the TLB had no entry for
       it (a 4 KB mapping, which the TLB does not take). */
    struct { uint64_t va; struct HvBlock *b; uint64_t key; uint32_t epoch; } jc[1 << HV_JC_BITS];
    uint32_t jc_epoch;          /* bumped to empty the front cache (an eviction's begin and end): an entry
                                   stamped under an older one is skipped, so the 2 MB are never swept */
    /* WFI sleeps on this; device threads, the GIC and other CPUs signal it. */
    pthread_mutex_t wake_mu;
    pthread_cond_t wake_cv;
    int wake_pending;
    int sleeping;                /* HV_SLEEP_*: only a CPU asleep needs a wake to reach the kernel */
    /* Work other CPUs ask of this one (only the owner may touch its TLB and
       branch cache while it runs). Posting bumps req_seq; the owner does the
       work at its next dispatcher entry and publishes ack_seq. */
    pthread_mutex_t req_mu;
    uint32_t req_flags;          /* HV_REQ_* */
    uint32_t nreq;
    struct { uint32_t op1, crn, crm, op2; uint64_t xt; } req[64]; /* TLBIs to apply */
    uint32_t nijc_page;
    uint64_t ijc_page[16];       /* code changed: cached targets to forget (hv_ijc_drop_code_page), queued as req */
    uint64_t req_seq, ack_seq;
    /* active: inside the dispatcher loop (0 while parked: WFI, powered off, at a
       flush barrier). tlb_live: active and not itself waiting for acks, i.e. it
       may be using TLB entries right now. */
    int active, tlb_live;
    uint32_t ack_waiters;        /* CPUs asleep in hv_cpu_sync waiting for ack_seq to move (HV_SYNC_WAIT) */
    uint32_t sync_boost_waiters; /* CPUs holding this one's thread raised in tier (hv_cpu_sync's nudge, HV_SYNC_BOOST) */
    int sync_boost_active, sync_boost_save; /* a nudge is out: the importance the waiter that raised it read, to put back */
    uint32_t walk_seq;           /* odd while it walks page tables and fills its TLB (see hv_tlbi_drop_remote_va) */
    uint32_t walk_depth;         /* brackets open on this CPU (hv_mmu_walk brackets its own walk, so a caller's bracket nests) */
    uint64_t walk_page[8];       /* the page walk k (walk_seq 2k -> 2k+1) fills, at [k % 8]; HV_WALK_ANY: a process switch */
    uint32_t ijc_seq;            /* odd while it checks a block's mapping in its TLB and caches it (hv_ijc_fill_checked) */
    uint64_t ijc_va[8];          /* the block VA ijc fill k (ijc_seq 2k -> 2k+1) checks, at [k % 8] */
    uint32_t thread;             /* its host thread (mach_port_t), for --stats: is a CPU waited for running at all */
    uint8_t phase;               /* for --stats, what a CPU others wait on is doing: HV_PHASE_* */
    HvTlbStash stash[HV_STASHES];
    /* Each stash's page filter, beside the compact stash headers: the single-page
       TLBI loop reads the eight ttbr0 values without touching the filters, and only
       the matching address space's filter words. */
    uint64_t stash_pf[HV_STASHES][HV_STASH_PF_WORDS];
    /* MAIR attribute byte of each TLB slot and of each stashed entry (for inline AT). */
    uint8_t tlb_attr[HV_TLB_SIZE * 4];
    uint8_t stash_attr[HV_STASHES][HV_STASH_CAP];
    /* The page's HV_SMC_FINE word pair of each TLB slot (HvRam.smc), beside the entry: the
       code-page store island reads the entry's write tag first and the pair here (hv_tlb_code
       names both, and the tag's store is the release that orders the pair's write before it). */
    HvPageSmc *tlb_smc[HV_TLB_SIZE * 4];
    /* Direct ICC fast path bindings, copied into HvCpu at reset and set by hv_gicv3_create. */
    uint64_t gic_ptr, gic_cpu_idx, gic_fast_fn;
    uint64_t stash_clock;
    /* --stats counters this CPU bumps from its own thread (hv_cpu_stats), apart from the other CPUs': one shared copy
       had every CPU take the same cache lines from the others, millions of times a second on an idle iPad desktop.
       print_stats adds them up (hv_stats_total). reg_hist likewise: MRS/MSR/SYS by encoding (reads low, writes high
       32 bits), made on first use. */
    HvStats stats __attribute__((aligned(128)));
    uint64_t *reg_hist;
    /* --stats: where in the guest those MRS/MSR/SYS come from (a few hundred sites, made on first use). This CPU
       clears it when print_stats has read it (reg_site_gen), so a site that goes quiet leaves. */
    struct HvRegSite *reg_sites;
    uint32_t reg_site_gen;
    int qos_have;                /* HV_QOS_FAST or HV_QOS_SLOW: the class this CPU's thread last asked for */
    int qos_base;                /* qos_class_t this CPU's fast class (a vCPU beyond the performance cores runs lower); 0: hv_qos_base */
    /* --stats: which guest process this CPU was running at its ticks (hv_proc_sample), started afresh like reg_sites. */
    struct HvProcSample *procs;  /* written by the sampling thread (hv_proc_sample_all), read by print_stats */
    uint32_t proc_gen;
    /* The name the last of those samples read for the thread this CPU was running ("?" when its read
       chain failed, "(idle wait)" when the CPU waited in place). Written by the CPU's own thread, read
       by print_stats: a CPU pinned somewhere for a whole interval names what it is pinned in. */
    char proc_name[24];
    int in_wait;                 /* waiting in place for an event (WFE, an empty ISR_EL1 read): the guest is idle */
    uint32_t use_mark;           /* the dispatcher's entries counted (sampled: hv_jit_use, for the ring's eviction) */
    /* A low-VA EL1 block (iBootStage1/2, whose EL1 text sits at 0x700..., bit 55 clear) has cached branch targets:
       a low-VA page or range drop must clear the EL1 half of the branch cache as well as the user half. */
    int low_el1;
} HvPerCpu;

/* One guest process a CPU was found running: its proc (xnu), its name, samples, of them in the kernel, of them in a
   thread of utility QoS or lower. */
typedef struct HvProcSample {
    uint64_t proc;
    char name[24];
    uint32_t n, el1, low;
} HvProcSample;
#define HV_PROC_SLOTS 32
/* --stats: the kicker, about once a millisecond: which guest process each running CPU has (not one asleep in WFI). */
void hv_proc_sample_all(struct HvMachine *m);
/* The QoS class xnu gives a guest thread (1 maintenance .. 6 user interactive), from its effective policy and base
   priority as thread_get_ipc_propagate_attr reads them. */
int hv_guest_qos(uint32_t effective_policy, int base_pri);

/* Efficiency cores (hv_qos_check). An iPad runs a thread of the guest's CPUs on a performance core at full clock: the
   iPad logs of builds 150-156 show the process drawing 5-6 W whether the Mac used one core or six, about 4 J per
   CPU-second at one core against 0.4 on the efficiency cores at the login window. So with no input for a while and
   the CPUs lightly loaded, their threads ask for a class the host keeps on its efficiency cores; input, or more load
   than those cores carry, brings them back. */
enum { HV_QOS_FAST, HV_QOS_SLOW, HV_QOS_POINTER };
typedef struct HvQos {
    int on;                      /* 0: the CPUs keep the fast class */
    int slow;                    /* qos_class_t when slow (fast: hv_qos_base) */
    uint64_t hold, period, settle; /* ticks: input keeps them fast this long; evaluation period; how long below down */
    double up, down;             /* busy CPU threads (smoothed) above which they go fast without input, below which back */
    uint64_t input_at;           /* the last user input (hv_qos_input) */
    uint64_t grace, grace_until; /* fast for the start, whatever the load */
    uint64_t eval_at, last_eval, low_since;
    uint64_t cpu_ns[8];          /* each CPU thread's CPU time at the last evaluation */
    double busy;                 /* busy CPU threads, smoothed over about half a second */
    int want;                    /* HV_QOS_FAST or HV_QOS_SLOW: the state hv_qos_decide keeps */
    int apply;                   /* what the CPU threads take: want, or HV_QOS_POINTER while slow and the pointer moves */
    int why;                     /* while fast: 0 input (or the start), 1 load */
    uint64_t ticks[4];           /* --stats: time fast for input, fast for load, slow, in the pointer class */
    uint64_t switches;
    /* Only foreground guest work counts as load: the kicker samples the QoS of the guest thread each running CPU
       has (hv_proc_sample_all), and busy is scaled by the smoothed share of samples at fg_qos or above. */
    int fg_qos;                  /* HV_EFFICIENCY_FG_QOS: the lowest guest QoS that is foreground (0: all of it) */
    uint64_t qos_n[8];           /* samples by guest QoS: 0 not read, 1 maintenance .. 6 user interactive */
    uint64_t qos_seen[8];        /* at the last evaluation */
    double fg_w, all_w;          /* foreground and all samples per evaluation, smoothed like busy */
    double busy_fg;              /* busy times the foreground share: what the decision uses */
    /* One foreground guest thread running nearly all the time (a video decoder, a script, a compile step) is work
       someone waits for, however few CPUs are busy: it brings the CPUs back from the efficiency cores, and keeps
       them fast while it stays above thread_keep. The kicker measures each guest thread's share of a second. */
    double thread_up, thread_keep; /* HV_EFFICIENCY_THREAD_UP (0.9) / _KEEP (0.35): of one CPU */
    int held;                    /* fast for such a thread */
    uint32_t top_pm;             /* the busiest foreground guest thread in the last second, per mille (kicker) */
    uint64_t sampled_at, win_start; /* kicker: the last sampling round, the start of this second */
    struct { uint64_t thread, ticks; } thr[64]; /* kicker: foreground time per guest thread this second */
    /* Pointer moves alone (HV_EFFICIENCY_POINTER=default|utility|off; default on iOS, off on the Mac tool, where
       they are input like any other): from slow they take this middle class instead of the fast one, for the hold;
       clicks, keys, scrolling, touches and real load still make the CPUs fast. */
    int pointer_class;           /* qos_class_t, 0 when off */
    uint64_t pointer_at;         /* the last pointer move (hv_qos_pointer) */
} HvQos;
/* The state machine on its own (tests): what to want now, given busy CPU threads, the busiest foreground guest
   thread's share of a CPU and whether input is recent. */
int hv_qos_decide(HvQos *q, uint64_t now, double busy, double top, int input);
/* The class to apply (HV_QOS_*): hv_qos_decide, with a recent pointer move (pointer) taking the pointer class where
   that says slow, and counting as input once busy reaches down. */
int hv_qos_apply(HvQos *q, uint64_t now, double busy, double top, int input, int pointer);

/* One guest instruction's MRS/MSR/SYS count: reg is the encoding, with bit 16 set for a write. */
typedef struct HvRegSite {
    uint64_t pc;
    uint32_t reg;
    uint32_t n;
} HvRegSite;
#define HV_REG_SITES 256

/* How a CPU sleeps (HvPerCpu.sleeping), so a wake knows how to end it: on wake_cv (CPU_OFF, or WFI on a host
   without os_sync_wait_on_address), or in WFI on the wake_pending word itself (hv_wfi_on_address). */
enum { HV_SLEEP_NONE, HV_SLEEP_CONDVAR, HV_SLEEP_ADDRESS };
/* WFI sleeps with os_sync_wait_on_address on wake_pending (macOS 14.4, iOS 17.4; HV_WFI_CONDVAR=1: never): one system
   call to sleep and one to wake, with no mutex for the two sides to hand back and forth. */
int hv_wfi_on_address(void);
void hv_wfi_sleep_on_address(HvPerCpu *p, uint64_t ticks);

enum { HV_PHASE_RUN, HV_PHASE_TRANSLATE, HV_PHASE_HELPER, HV_PHASE_SYNC, HV_PHASE_FLUSH };
#define HV_REQ_TLB_ALL 1u   /* drop the whole TLB and branch cache */
#define HV_REQ_IJC_RESET 2u /* drop the branch cache (code changed) */

/* User mappings' translation anchors (core/anchor.c): the base of a user mapping's contiguous run
   this boot, grown only by descents that reached it. Constants here, functions in anchor.h, so
   HvMachine can hold the registry without a cycle. */
/* 24 mappings was the first cut, and the 2026-12-28 log filled all 24 in the first second and a
   half of user land (tiny segments of the early launchd/xpc processes): nothing after them -- the
   dyld shared cache, every app and framework -- was ever anchored, so the warm cache answered
   almost none of the desktop's plans across boots and every block there paid the descent again. */
#define HV_MAP_ANCHORS 2048            /* mappings this boot has anchored */
#define HV_NO_ANCHORS 256              /* runs a descent gave up on */
#define HV_ANCHOR_WALK_STEPS (1 << 20) /* a descent's cap: 16 GiB of 16 KB pages, 8 TiB of 8 MB blocks */
#define HV_ANCHOR_SPAN_MAX (16ull << 30) /* how far above its base a block may sit and still be anchored */
typedef struct HvMapAnchor {
    uint64_t base, span;               /* the confirmed extent [base, base + span) */
    uint8_t pinned;                    /* the dyld shared cache's read-only run (HV_PIN_MB: its blocks go to the pinned tier) */
} HvMapAnchor;
typedef struct HvNoAnchor {
    uint64_t base, span;               /* a run walked without finding an end or the shared cache's magic */
} HvNoAnchor;

/* One page handed to the async pre-placement worker (HV_ASYNC): the page's first block was just
   placed on cpu_index's thread, and the page's other starts are for hv_translate_page_async. */
#define HV_ASYNC_Q 512
typedef struct HvPageJob {
    uint64_t page_va, page_pa;
    uint64_t gen;                      /* ram->page_gen of its page when it was first translated */
    uint64_t skip_va;                  /* the block that brought the page here: its plan is already kept */
    uint32_t flags;                    /* the block's flags */
    uint32_t cpu_index;                /* the CPU whose thread triggered it (the block's maker id) */
} HvPageJob;

typedef struct HvMachine {
    int locks_initialized;
    HvRam ram[HV_MAX_RAM];
    int nram;
    HvRam *main_ram;     /* the largest region: guest RAM */
    HvMmio mmio[HV_MAX_MMIO];
    int nmmio;
    HvMmioHit mmio_hits[HV_MMIO_SKETCH];

    HvJitRegion jit;
    HvTransCache trans_cache;  /* persistent translation cache (phase 3: every block's plan, placed again on the next boot) */
    char *trans_cache_path;    /* where this boot saves it: read once, at init, so a settings change's unsetenv cannot pull the path out from under the stop's save (an empty "could not write" and a boot's plans lost) */
    int trans_cache_saved;     /* host/vm.c wrote it before the board unmapped the guest RAM: the image save hashes each block's page */
    HvBlock *hash[HV_BLOCK_HASH];
    HvBlock *blocks;
    int nblocks;
    uint32_t max_blocks, max_slots; /* sized from the JIT region (machine.c) */
    int flush_pending;   /* set by helpers; the dispatcher flushes once the block has left. HV_FLUSH_EVICT: only room is needed */
    /* The placed-code image (HV_JIT_IMAGE, core/jit_image.c): asked once when this boot's text
       anchor is found, done once at the next stop-the-world flush with every CPU parked.
       image_pass2: the user blocks' second pass, asked once when the dyld shared cache's anchor
       is published after that (their records need it, and it is not there yet at the text
       anchor's flush). */
    int image_asked, image_done, image_pass2;
    void *image_user; /* core/jit_image.c's retained user records (pending app blocks, if any) */

    void *gic;
    /* Devices: called between blocks every so often and while the CPU waits.
       Returns the host time (mach_absolute_time units) of the next timer event, or 0. */
    uint64_t (*tick)(struct HvMachine *m, HvCpu *cpu);
    /* Timer-only tick (no device lock or device polling): called immediately on timer MSR writes. */
    uint64_t (*timer_tick)(struct HvMachine *m, HvCpu *cpu);
    void *tick_opaque;
    /* The guest executed XNU's debugger trap (0xe7ffdeff, Debugger()/panic). The board prints the
       panic text it can find, once per machine. NULL until a board sets it. */
    void (*guest_trap)(struct HvMachine *m, uint64_t pc);
    /* The guest's kernel is about to run its first high-VA EL1 block: called once per machine,
       before that block is translated or executed, so the host can finish the device tree before
       XNU fixes its DTEnd from boot_args' deviceTreeLength (host/vm.c, host/dt_fixup.c). NULL when
       no board sets it. */
    void (*on_kernel_entry)(struct HvMachine *m);
    _Atomic int power_off_asked; /* the host pressed the virtual power button: a debugger trap from here
                                    on is a panic on the way out, not one to ride out for 64 repeats */
    /* GIC CPU interface system registers (ICC_*_EL1), reg = op0:op1:CRn:CRm:op2. */
    uint64_t (*icc_read)(struct HvMachine *m, HvCpu *cpu, uint32_t reg);
    void (*icc_write)(struct HvMachine *m, HvCpu *cpu, uint32_t reg, uint64_t v);

    /* Account compatibility (host/legacy_vmm.c): the one instruction in XNU's vmm-present sysctl
       handler whose answer the account, activation and cloud processes get replaced. Set before the
       CPUs start and never changed while they run. */
    int (*compat_match)(HvCpu *cpu, uint64_t pc);
    void (*compat_apply)(HvCpu *cpu);
    uint64_t compat_pc;          /* the verified handler site, 0 until seen */
    uint64_t text_anchor;        /* where this boot's kernel image sits: the verified handler's VA, 0 until seen. The
                                    translation cache records plans under it and replays other boots' plans rebased
                                    by the difference (core/trans_cache.h). */
    uint32_t compat_proc_comm;   /* proc's command_t offset, found in the guest, 0 until a routed caller */

    /* User mappings' translation anchors (core/anchor.h): the base of each user mapping's
       contiguous run this boot, written once under anchor_mu before nmap_anchors names it, and
       read without it on the record and lookup paths. A block is anchored when its VA falls in
       one extent; plans recorded under it replay at another boot's (or process's) addresses. */
    pthread_mutex_t anchor_mu;
    uint64_t anchor_epoch;                 /* a fresh id each hv_anchor_init, so a thread's cached extent cannot outlive its machine */
    HvMapAnchor map_anchors[HV_MAP_ANCHORS];
    uint32_t nmap_anchors;
    HvNoAnchor no_anchors[HV_NO_ANCHORS];   /* runs the descent gave up on: blocks there record raw */
    uint32_t nno_anchors, no_anchor_next;

    uint64_t stop_pc;    /* tests: leave the dispatcher when pc reaches this */
    void (*stop_hook)(HvCpu *cpu); /* debugging: call this there instead of leaving */
    uint64_t stop_pc2;   /* debugging: a second such place */
    uint32_t jit_gen;    /* full flushes so far, as blocks see them (HV_JIT_POISON checks) */
    int gen_checks;
    int trace;           /* print every block entered */
    int log;             /* 1: unknown sysregs, undefined instructions, unmapped accesses; 2: also every exception */
    int slow_mem;        /* tests: send every load and store through hv_mem_emulate */
    uint64_t switch_flush_pc[16]; /* HV_SWITCH_FLUSH=3: PCs of the TLBI VMALLE1s seen within 20 us of a TTBR0 change (xnu's pmap switch); kernel-half PCs only */
    uint64_t access_pc;  /* guest PC of the load/store being emulated, for logs */
    uint64_t watch_va;   /* debugging: log every write that touches this guest VA (0: off) */
    uint64_t watch_pa;   /* debugging: the same by physical address */
    HvStats stats, last_stats;
    uint64_t stats_start, stats_last; /* primary CPU's sampling times for this VM */
    uint64_t born_at;    /* host ticks when the machine's RAM was added (hv_vm_create): milestone lines are ms since this */
    uint32_t milestones; /* one-shot milestone lines printed so far (HV_MS_* bits) */
    uint32_t reg_site_gen;    /* bumped by print_stats once it has read every CPU's reg_sites */
    uint32_t proc_gen;        /* the same for the CPUs' procs */
    int login_screen_seen;    /* the login screen is up: SecurityAgent sampled or found on the process list since this boot (latched) */
    int login_gone;           /* the login screen is over: after the latch, three process-list walks in a row entered the list and found no SecurityAgent -- the Mac is logged in. Reset by a console lock event (henge_vm_login_reset), so a re-lock is searched for again */
    uint32_t login_absent;    /* the process-list walk's streak of absences since the latch */
    uint64_t proc_sample_ptr; /* the last proc_t a running-CPU sample read: the process-list walk's start (a live process) */
    uint64_t proc_walk_at;    /* mach_absolute_time of the last process-list walk (kept 250 ms apart) */
    uint64_t stats_last_busy; /* CPU time in nanoseconds at the previous sample */
    int chain;               /* block chaining and the indirect-branch cache are enabled */
    uint32_t *slots;         /* chainable exits' targets: JIT word offset + 1 (0: not chained) */
    uint8_t *slot_target;    /* per slot: the target guest VA (48 canonical bits, 6 bytes) an unchained exit's stub leaves with */
    uint32_t *slot_site;     /* JIT word offset + 1 (0: NULL) of the B chaining rewrites */
    uint32_t *slot_stub;     /* JIT word offset + 1 (0: NULL) of that B's stub while unchained */
    uint32_t *slot_cond;     /* JIT word offset + 1 (0: NULL) of conditional branch retargeted by chaining */
    /* Exits to another page (see put_branch_exit): the host addend the target
       page's TLB entry must hold for the exit to go straight to the chained
       block (0: a same-page exit), and once chained, the target's physical page
       (| 1) so that invalidating its code can unchain it. Doubly linked on HvRam.xhead
       through slot_xnext/slot_xprev (slot + 1, 0 at the ends) for O(1) removal on eviction. */
    uint64_t *slot_xa;
    uint32_t *slot_xpa;      /* page list entry: 0 none, else 1 | ram index << 1 | page << 4 */
    uint32_t *slot_xnext, *slot_xprev, nxchained;
    /* slot_tseg records the segment each chained slot leads into (HV_SLOT_PATCHED: its B was rewritten) and
       is what evict_scan and evict_drain read; seg_slots lists exits owned by each source segment. */
    uint8_t *slot_tseg;
    uint32_t *seg_slots[HV_JIT_SEG_SLOTS];
    uint32_t seg_slots_len[HV_JIT_SEG_SLOTS], seg_slots_cap[HV_JIT_SEG_SLOTS];
    /* Per JIT segment: the user address space (the TTBR0 value) whose code it holds, ~0 when mixed,
       a kernel block or not attributable, 0 when nothing was noted. A segment of one space goes to
       the front of the eviction order when the guest hands that space's ASID to another table
       (hv_space_retire, core/mmu.c); see hv_seg_space_note below. */
    uint64_t seg_space[HV_JIT_SEG_SLOTS];
    uint32_t slot_trash_head; /* lock-free singly linked list through slot_xnext for aborted/discarded translations */
    uint32_t nslots;         /* slots ever handed out since the last full flush (may run past max_slots) */
    /* Slots freed when a code-cache segment was taken back (their exits went with it), handed out again before
       new ones: a bit per slot, set only while every CPU is stopped and claimed atomically by slot_take
       (core/translate.c). This replaces the old slot_free array (one 32-bit entry a slot: 51 MB at a 1 GB
       code cache) with 1.7 MB. free_bits/slot_free_hint are atomic; nslot_free is the count of set bits. */
    uint64_t *free_bits;
    uint32_t free_words, nslot_free, slot_free_hint;
    /* An eviction is spread over visits, the guest running between them (hv_evict_blocks): where it has got to, and
       its pace. The first visit does everything that keeps a CPU from entering the segment; the visits after it scan
       the slots' target tags for the exits chained into it (evict_scan), send those back to their stubs
       (evict_unchain), and then free the segment's own exits' slots (evict_drain). The ring keeps the writer out of
       the segment until all of that is done (hv_jit_evict_done), which is what makes those parts sliceable. Only the
       CPU in stop_the_world writes these; the dispatcher reads evict_state and evict_resume_at to ask for the next
       visit. */
    int evict_state;             /* 0: none, 1: between the unchaining visits, 2: between the slot visits */
    uint32_t evict_seg;          /* the segment being taken back */
    uint32_t evict_scan_at;      /* next slot whose target tag the scan has to read */
    uint32_t evict_scan_n;       /* the slots that scan owns (nslots when it began) */
    int evict_scan_done;         /* the scan read them all: evict_inc_n is the work list's length from here */
    uint32_t evict_n;            /* entries the scan has found (its list, before evict_bucket groups it) */
    uint32_t evict_inc_at;       /* next entry of that list the unchain has to undo */
    uint32_t evict_inc_n;        /* entries in it (0 until the scan is done) */
    uint32_t evict_slots_at;     /* next entry of seg_slots[evict_seg] to free */
    uint32_t evict_slots_n;      /* the entries this eviction owns (later ones are new code in the segment) */
    uint32_t evict_late_at;      /* next slot of the final late sweep (after the segment's own slots are free) */
    uint32_t evict_late_seen;    /* slots the final sweep unchained (diagnostics) */
    uint32_t evict_late_untagged; /* of those, slots whose tag did not name the segment (diagnostics) */
    uint64_t evict_resume_at;    /* host time the next visit is due */
    uint32_t evict_slice_us;     /* host microseconds one visit may spend on slots (0: no limit) */
    uint32_t evict_gap_us;       /* how long the guest runs between visits (0: at once) */
    uint32_t evict_slice_slots;  /* slots one visit may free or sweep (0: no limit; the tests force many visits with it) */
    uint8_t evict_sweep;         /* this eviction's last visit also sweeps every slot for a value whose tag went
                                    (HV_EVICT_SWEEP, or HV_JIT_POISON): a correctness net, off by default */
    int evict_poison;            /* poison the segment at the end (HV_JIT_POISON, and not one the ring reuses at once) */
    int evict_hurry;             /* the writer found no room (hv_translate's `evict`): the guest cannot place a block until
                                    the segment is handed over, so the slices' gaps have nothing to let run. Set by the
                                    translator, read by hv_evict_blocks, cleared when the segment is handed over. */
    int evict_background;        /* the dispatcher runs the scan with the guest running (evict_unchain_now); 0: the caller
                                    drives it inline, as the tests do (hv_evict_blocks). Set by run_loop. */
    /* Fixed-size chunks inside m->blocks assigned per JIT segment so eviction only drops one segment's chunks. */
    uint32_t block_chunk, nblock_chunks, free_chunk_head;
    uint16_t *chunk_len, *chunk_seg;
    uint32_t *chunk_next;
    /* Per block (index in m->blocks): the JIT word offset of its cold part (the pool follows it),
       ~0 for a flat block (HV_K2) and for one not yet placed. Set by placement, read by the
       placed-code image's capture (core/jit_image.c); the hot part is b->code itself. */
    uint32_t *block_cold;
    /* Per JIT segment: the exits chained into it from other segments, appended when the slot's
       target tag is set (hv_slot_target_insert, the only tag-setter, which names the site's
       segment beside the target's) and consumed by that segment's eviction: evict_begin steals
       the whole array (the segment starts a fresh one in the swap), evict_scan reads it instead
       of walking every slot's tag byte, and the unchain's re-check skips an entry whose tag an
       invalidation cleared meanwhile. Appends never stop (the flat scan is the fallback), so the
       knob can turn mid-boot (HV_EVICT_INC); a push that could not grow marks the segment, whose
       next eviction takes the flat scan and recovers everything from the tags. */
    HvSlotInc slot_inc[HV_JIT_SEG_SLOTS];
    uint8_t slot_inc_failed[HV_JIT_SEG_SLOTS];
    uint32_t *evict_inc_held;        /* the stolen array the running eviction reads */
    uint32_t evict_inc_held_cap;
    uint8_t evict_inc_list;          /* this eviction reads the stolen list, not the flat walk */
    uint32_t seg_chunk_head[HV_JIT_SEG_SLOTS], seg_chunk_tail[HV_JIT_SEG_SLOTS];
    HvCpu *cpu;              /* CPU 0: the one that polls devices */
    HvCpu *cpus[HV_MAX_CPUS]; /* every CPU, so device and invalidation code can ask them to leave */
    int ncpus;
    HvPerCpu percpu[HV_MAX_CPUS];
    /* With more than one CPU, only the holder of this runs guest code (a fair
       ticket lock, handed over at every kick and while a CPU sleeps). */
    int big_lock_on;
    /* Devices, the GIC and the ICC registers: one CPU at a time (recursive). */
    pthread_mutex_t dev_mu;
    /* Translating and inserting blocks, the JIT region and the slots. */
    pthread_mutex_t tr_mu;
    uint32_t tr_owner;           /* --stats: HV_TR_* id of tr_mu's current holder (0 none/other) */
    uint64_t tr_hold_t0;         /* --stats: host ticks when tr_mu was last taken */
    /* One eviction's visits, between the guest's blocks (hv_evict_blocks): the scan, the chains and the slot
       reclaim. Not the translation lock: publishing and chaining never wait for an eviction's walk, and the
       walk itself takes the translation lock only per slot (evict_unchain), never for a whole slice. */
    pthread_mutex_t evict_mu;
    /* Stopping every CPU to flush all translations. */
    pthread_mutex_t stw_mu;
    pthread_cond_t stw_cv;
    int stw_active;
    pthread_mutex_t big_mu;
    pthread_cond_t big_cv;
    uint64_t big_next, big_serving;
    void (*cpu_became_active)(void); /* host timer thread may be parked with every guest CPU idle */
    int stats_interval;  /* seconds between --stats lines, 0 = off */
    /* --profile: host PCs of the CPU thread sampled every millisecond, drained by the stats line. */
    uint64_t *prof;
    uint32_t prof_head, prof_tail;
    /* The host counter when the machine started: every CPU's CNTVOFF, so the guest's virtual counter (its
       mach_absolute_time) starts near 0 as on a Mac or under Virtualization.framework. With the host's own
       count (days of uptime) macOS 12 took the user as idle for that long and put itself to sleep while
       still starting up: its window server never drew. */
    uint64_t cntvoff;
    HvQos qos;           /* efficiency cores: see HvQos */
    /* Async page pre-placement (HV_ASYNC, core/translate.c's hv_translate_page_async): a page's
       other block starts are queued when the page is first translated and placed by a worker
       thread instead of on the translating CPU's thread, so a translation stall stays off the
       path the guest waits on. A bounded FIFO: the enqueue fails (and the caller does the pass
       inline) when the worker is behind; a job the worker no longer needs is dropped. */
    pthread_mutex_t async_mu;
    pthread_cond_t async_cv;
    pthread_t async_thread;
    int async_started, async_stop;
    uint32_t async_head, async_tail, async_n; /* ring of HV_ASYNC_Q jobs, and jobs being processed */
    uint32_t async_busy;                      /* a worker has a job in hand (drain waits for it) */
    struct HvPageJob async_q[HV_ASYNC_Q];
} HvMachine;

/* Where a CPU's own thread counts for --stats: its HvPerCpu copy (CPUs made without one, in some tests: the machine's). */
static inline HvStats *hv_cpu_stats(HvCpu *cpu) {
    return cpu->pc_state ? &cpu->pc_state->stats : &cpu->m->stats;
}

/* The machine's counters plus every CPU's own (the keyed tables small_at and flush_pc are the machine's alone). */
/* Write the persistent translation cache to `path` now (see trans_cache.h). A no-op that returns
   -1 when no dump path was given to this machine: recording only runs when one was. */
int hv_machine_trans_cache_save(HvMachine *m, const char *path, int save_image);
/* The cache's fingerprint for this boot (the emitter's stamp, the knobs that change what it
   writes, the block shape and the guest's id): what the placed-code image is checked against. */
uint64_t hv_machine_cache_fingerprint(HvMachine *m);
void hv_stats_total(const HvMachine *m, HvStats *out);
/* Blocks entered so far, every CPU's. */
uint64_t hv_stats_blocks(const HvMachine *m);

static inline uint32_t hv_block_hash(uint64_t va, uint64_t pa, uint32_t flags) {
    /* A dead block stays in the bucket it was put in, so its retired flag bit is not part of the hash. */
    uint64_t h = (va >> 2) ^ (pa >> 2) * 0x9e3779b97f4a7c15ull ^ (flags & ~(uint32_t)HV_BLOCK_DEAD);
    return (uint32_t)(h ^ (h >> 29)) & (HV_BLOCK_HASH - 1);
}

/* Lock-free: blocks are only added (release store) until a flush or an eviction, which stop every CPU. */
static inline HvBlock *hv_block_find(HvMachine *m, uint32_t h, uint64_t va, uint64_t pa, uint32_t flags, uint32_t gen) {
    for (HvBlock *b = __atomic_load_n(&m->hash[h], __ATOMIC_ACQUIRE); b; b = __atomic_load_n(&b->next, __ATOMIC_ACQUIRE))
        if (b->va == va && b->pa == pa && b->flags == flags && b->gen == gen) return b;
    return NULL;
}

int hv_machine_init(HvMachine *m, size_t jit_bytes);
/* The same with JIT memory the host provides (iOS: the region a debugger granted and its writable alias). */
int hv_machine_init_jit(HvMachine *m, void *rx, void *rw, size_t jit_bytes);
void hv_machine_free(HvMachine *m);
/* Replay the persistent translation cache into the JIT: re-translate the blocks
   whose page_gen and jit_gen still match. Best-effort; called at init. */
int hv_machine_add_ram(HvMachine *m, uint64_t pa, uint64_t size, void *host, int readonly);
int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name);

/* One-shot milestone lines, ms since the machine's first RAM region (core/machine.c): which bit of
   m->milestones marks it and its name. The dispatcher reports kernel entry (the first high-VA EL1
   block, iBoot's exit) and the first user (EL0) code; a boot's log then has comparable phase
   timestamps whatever the OS, CPU count or cache state. */
enum { HV_MS_KERNEL = 0, HV_MS_USER = 1 };
void hv_machine_milestone(HvMachine *m, unsigned bit, const char *name);

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa);
/* Patch macOS 27's iBootStage1 (mBoot-20457) assert that usable RAM is at least 2 GB
   (iBoot Panic b52410ccdddf740:497): its image sits at 0x7006c000 in the RAM at ram_base
   (0x70000000); when ram_size is under the 2 GB + 10 MB the check demands, the conditional
   branch at 0x7007adc0 is replaced with a NOP. Returns 1 when it patched, 0 when the image
   is not the one this knows (only mBoot-20457 is matched; earlier releases' iBoot is left
   alone). */
int hv_iboot_stage1_patch(uint8_t *ram, uint64_t ram_size, uint64_t ram_base);
/* macOS 27's iBootStage2 (mBoot-20457) at 2 GB: the 2 GB usable-RAM check (both stages
   assert usable RAM is at least 2 GB with `lsr x8, x0, #31 ; cbz x8, <panic>`, patched
   anywhere in the 16 KB firmware page at page_pa), the region allocator's free-span base
   (moved into the unused [0xD1400000, 0xE0A00000) hole, where the allocator's fixed-region
   scan caps the top) and the kernelcache reservation (480 MB cut to 128 MB), so the
   allocator does not panic with iBoot Panic 12fee2c9d9c358a:703. Each matching
   instruction sequence in the page being translated is patched once. Only mBoot-20457
   iBoot images and guest RAM under 2 GB + 10 MB are patched. Returns how many patches
   were applied. */
int hv_iboot_patch_low_ram_page(uint8_t *ram, uint64_t ram_size, uint64_t ram_base, uint64_t page_pa);
/* Diagnostics: the block whose code starts at or before host address pc (nearest), or NULL. */
HvBlock *hv_block_at(HvMachine *m, const uint32_t *pc);
void hv_reset_block_chunks(HvMachine *m);

static inline uint32_t hv_jit_seg_of(const HvMachine *m, const uint32_t *p) {
    if (!m->jit.seg_words && !m->jit.pin_words) return 0u;
    if (!p || p < m->jit.base) return 0u;
    size_t off = (size_t)(p - m->jit.base);
    if (off < hv_jit_ring_words(&m->jit)) {
        if (!m->jit.seg_words) return 0u;
        size_t seg = off / m->jit.seg_words;
        return seg < HV_JIT_MAX_SEGS ? (uint32_t)seg : 0u;
    }
    if (off < (size_t)m->jit.capacity) return (uint32_t)HV_JIT_PIN_SEG;
    return 0u;
}

/* Note the address space a block placed in `code`'s segment belongs to: `space` is the TTBR0 value
   of its user address space, ~0 when the caller cannot attribute it (a kernel block, a restore, a
   worker thread). The first one takes the segment; a different one makes it mixed (never retired
   early). Only a segment that held one space's code all along is put at the front of the eviction
   order when that space is dropped: a short-lived process's code then does not keep a full lap of
   the ring ahead of the code the guest is running. Shortcut: segments of a process that shares one
   with another process stay mixed, and are evicted by the ring's LRU as before. */
static inline void hv_seg_space_note(HvMachine *m, const uint32_t *code, uint64_t space) {
    uint32_t seg = hv_jit_seg_of(m, code);
    if (seg >= HV_JIT_MAX_SEGS) return; /* pinned: never evicted */
    uint64_t cur = __atomic_load_n(&m->seg_space[seg], __ATOMIC_RELAXED);
    if (cur == space) return;
    if (cur == 0 && space &&
        __atomic_compare_exchange_n(&m->seg_space[seg], &cur, space, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    __atomic_store_n(&m->seg_space[seg], ~0ull, __ATOMIC_RELAXED);
}

/* The guest is done with the address space `space` (its ASID now names another table): the ring
   segments holding its code become the first eviction candidates (seg_used 0), so the ring takes
   them back before the older code the guest is still running. */
static inline void hv_space_retire(HvMachine *m, uint64_t space) {
    if (!m || !space) return;
    for (uint32_t seg = 0; seg < m->jit.nseg && seg < HV_JIT_MAX_SEGS; seg++)
        if (__atomic_load_n(&m->seg_space[seg], __ATOMIC_RELAXED) == space) {
            __atomic_store_n(&m->jit.seg_used[seg], 0, __ATOMIC_RELAXED);
            __atomic_store_n(&m->seg_space[seg], 0, __ATOMIC_RELAXED);
        }
}

/* A pointer in the code cache as a 32-bit slot word: the region offset plus one, 0 for none. hv_slot_dec gives the
   pointer back with no bounds check, so a value that is not in the region would be dereferenced wherever the low 32
   bits fall -- hv_invalidate_code and evict's unchain both write through what this hands them. The region is under
   4 GiB by construction (3 << 20 blocks of at most 96 words); a pointer outside it is a bug at the place that set the
   slot, so it is caught there (and in a debug build it stops) instead of at the write. */
/* JIT word offsets (+1), for slot targets and site/stub/cond pointers alike. */
static inline uint32_t hv_slot_enc(const HvMachine *m, const uint32_t *p) {
    if (!p) return 0u;
    if (p < m->jit.base || (uint64_t)(p - m->jit.base) >= (uint64_t)m->jit.capacity) {
        fprintf(stderr, "hengevm: slot pointer %p is outside the code cache (rx %p, %llu words)\n", (const void *)p,
                (const void *)m->jit.base, (unsigned long long)m->jit.capacity);
        return 0u;
    }
    return (uint32_t)(p - m->jit.base) + 1u;
}

static inline uint32_t *hv_slot_dec(const HvMachine *m, uint32_t enc) {
    return enc ? m->jit.base + (enc - 1u) : NULL;
}

enum { HV_SLOT_PATCHED = 0x80 };
_Static_assert(HV_JIT_MAX_SEGS < HV_SLOT_PATCHED, "target segment must fit with the patch flag");

static inline uint64_t hv_slot_target_get(const HvMachine *m, uint32_t idx) {
    const uint8_t *p = m->slot_target + (size_t)idx * 6;
    uint64_t v = (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 |
                 (uint64_t)p[3] << 24 | (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40;
    return (uint64_t)((int64_t)(v << 16) >> 16);
}

static inline void hv_slot_target_set(HvMachine *m, uint32_t idx, uint64_t va) {
    uint8_t *p = m->slot_target + (size_t)idx * 6;
    for (int i = 0; i < 6; i++) p[i] = (uint8_t)(va >> (8 * i));
}

void hv_slot_inc_push(HvMachine *m, uint32_t seg, uint32_t idx);

/* Whether a chain into segment seg must not be made now: an eviction of it is under way -- its
   blocks are out of the hash, and the scan that would find this exit is about to run or has run
   (evict_begin holds the translation lock from phase 0 to the state flip, so a commit that waits
   on that lock sees the eviction here). Left chained, the exit's site B points at code the ring
   refills when the eviction is done, where the old address is another block's middle -- the
   2026-12-29 field log's crash. The placement's early chain checks this before it patches, and
   the commit undoes a patch that was made before the eviction began
   (hv_slot_chain_undo_evict, core/translate.c). */
static inline int hv_evict_chain_refused(const HvMachine *m, uint32_t seg) {
    return m->evict_state && seg == m->evict_seg;
}
int hv_slot_chain_undo_evict(HvMachine *m, uint32_t target_seg, uint32_t idx);

static inline void hv_slot_target_insert(HvMachine *m, uint32_t seg, uint32_t site_seg, uint32_t idx, int patched) {
    __atomic_store_n(&m->slot_tseg[idx], (uint8_t)((seg + 1u) | (patched ? HV_SLOT_PATCHED : 0)), __ATOMIC_RELEASE);
    /* The segment's incoming list: a slot whose site is elsewhere must be found again when this
       segment is taken back (evict_scan's list walk). An own slot -- site and target in one
       segment -- is not listed: its slot is in seg_slots[seg], which the drain frees with the
       segment. Appends never stop, whatever the scan knob says, so the scan's mode can turn
       mid-boot; a failed grow marks the segment for the flat scan (which reads the tags). */
    if (seg != site_seg) hv_slot_inc_push(m, seg, idx);
}

static inline void hv_slot_target_remove(HvMachine *m, uint32_t idx) {
    if (!(m->slot_tseg[idx] & ~HV_SLOT_PATCHED)) return;
    __atomic_store_n(&m->slot_tseg[idx], 0, __ATOMIC_RELEASE);
}

/* Page list entry: which RAM region and page a slot is chained into, 32 bits instead of the
   page's physical address. Page numbers below 2^28 cover 4 TB per region. */
static inline uint32_t hv_xpa_enc(const HvMachine *m, const HvRam *ram, uint64_t pg) {
    return 1u | (uint32_t)(ram - m->ram) << 1 | (uint32_t)pg << 4;
}

static inline void hv_slot_xlist_insert(HvMachine *m, HvRam *ram, uint64_t pg, uint32_t idx) {
    uint32_t old_head = ram->xhead[pg];
    m->slot_xnext[idx] = old_head;
    m->slot_xprev[idx] = 0;
    if (old_head) m->slot_xprev[old_head - 1] = idx + 1u;
    ram->xhead[pg] = idx + 1u;
    m->nxchained++;
}

static inline void hv_slot_xlist_unlink(HvMachine *m, uint32_t idx) {
    uint32_t xpa = m->slot_xpa[idx];
    if (!xpa) return;
    uint32_t ri = (xpa >> 1) & 7u;
    uint64_t pg = xpa >> 4;
    if (ri < (uint32_t)m->nram && pg < m->ram[ri].npages) {
        HvRam *ram = &m->ram[ri];
        uint32_t prev = m->slot_xprev[idx], next = m->slot_xnext[idx];
        if (prev) m->slot_xnext[prev - 1] = next;
        else if (ram->xhead[pg] == idx + 1u) ram->xhead[pg] = next;
        if (next) m->slot_xprev[next - 1] = prev;
        m->nxchained--;
    }
    m->slot_xpa[idx] = 0;
    m->slot_xnext[idx] = 0;
    m->slot_xprev[idx] = 0;
}

static inline void hv_slot_trash_push(HvMachine *m, uint32_t idx) {
    uint32_t h = __atomic_load_n(&m->slot_trash_head, __ATOMIC_RELAXED);
    do {
        m->slot_xnext[idx] = h;
    } while (!__atomic_compare_exchange_n(&m->slot_trash_head, &h, idx + 1u, 1, __ATOMIC_RELEASE, __ATOMIC_RELAXED));
}

/* Drop the translations made from the RAM page holding pa (it was written, or the guest invalidated it). */
void hv_invalidate_code(HvMachine *m, uint64_t pa);
void hv_ret_clear(HvCpu *cpu);
/* The same effect the cheap way, for an eviction: the kernel half gets a new salt and the user half
   a new global generation, which re-keys every tag (a tag is VA ^ ret_salt) without touching the
   8 MB of tables. A lookup under the new salt misses every entry of the old one; the tables refill
   as returns happen. Where a generation is near running out, hv_ret_clear runs instead. */
void hv_ret_evict_clear(HvCpu *cpu);
int hv_ic_ivau_drops(void);
/* Settings that say how to translate or wait, to compare ways of doing it in one running guest
   ("knob NAME VALUE" in HV_INPUT_FILE; a new way starts from an empty code cache). Each starts
   from the environment variable named in hv_knob_names. */
enum { HV_K_NO_RAS, HV_K_SUPERBLOCKS, HV_K_GROUPS, HV_K_WFI_SPIN, HV_K_FLUSH, HV_K_TEST1, HV_K_TEST2, HV_K_TEST3, HV_K_TLBT, HV_K_JITCAP, HV_K_SYNCWAIT, HV_K_SWITCHFLUSH, HV_K_RANGEDROP, HV_K_MOVIMM, HV_K_PREDSTAT, HV_K_WALKLOG, HV_K_HOIST, HV_K_IJCPAGES, HV_K_DNSPROXY, HV_K_JITSEGS, HV_K_FLUSHALL, HV_K_SMCFINE, HV_K_REVIVE, HV_K_EVICTOWN, HV_K_VTDEC, HV_K_ANCHORS, HV_K_PRECACHE, HV_K_SMCISLAND, HV_K_UNIT, HV_K_AOT, HV_K_ASYNC, HV_K_TLBIDEFER, HV_K_IMAGE, HV_K_EVICTINC, HV_K_OUTLINE, HV_K_COUNT };
extern int hv_knob[HV_K_COUNT];
int hv_knob_set(HvMachine *m, const char *name, int value);
/* Debugging (HV_WATCH): which pages keep losing their translations. */
extern uint32_t *hv_smc_counts;
extern uint64_t *hv_smc_last;
extern uint64_t hv_smc_pages, hv_smc_cpu, hv_smc_dma;
/* A device wrote guest memory directly: translations made from it are out of date. Any thread. */
void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t len);
/* A guest write inside one page with translated code (HV_SMC_FINE): 1 when the page's blocks were dropped. */
struct HvRam;
int hv_code_written(HvMachine *m, struct HvRam *r, uint64_t pa, uint64_t len, int after);
/* The 64ths of a page that len bytes at byte `in` of it touch (HV_SMC_FINE). */
static inline uint64_t hv_code_bits(uint64_t in, uint64_t len) {
    unsigned g0 = (unsigned)(in >> (HV_TLB_PAGE_BITS - 6)), g1 = (unsigned)((in + len - 1) >> (HV_TLB_PAGE_BITS - 6));
    if (g1 > 63) g1 = 63;
    return (g1 - g0 >= 63 ? ~0ull : (2ull << (g1 - g0)) - 1) << g0;
}
/* HV_CODE_CHECK (debugging): a page just became code; and, with every CPU parked, which code pages changed since
   without their translations being dropped. */
void hv_code_check_note(HvRam *ram, uint64_t pg);
/* The same walk, answering how many noted pages moved. */
uint64_t hv_code_check_all(HvMachine *m);
/* A 16 KB page's hash: the value the note stores and the check compares against. Runtime-only
   (the array is never written to a file), so its shape is free to change -- the host's CRC32 unit,
   four interleaved chains (core/machine.c has the measured numbers). */
uint64_t hv_code_hash_page(const uint8_t *page);
HvMmio *hv_mmio_lookup(HvMachine *m, uint64_t pa);
/* Host pointer for `len` bytes of guest RAM at pa, or NULL. */
void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t len);

/* Physical accesses from C (page-table walks, devices doing DMA, slow paths). */
int hv_phys_read(HvMachine *m, uint64_t pa, void *buf, unsigned len);
int hv_phys_write(HvMachine *m, uint64_t pa, const void *buf, unsigned len);

void hv_cpu_reset(HvCpu *cpu, HvMachine *m); /* CPU 0 */
void hv_cpu_reset_index(HvCpu *cpu, HvMachine *m, uint32_t index);
/* The translation lock, with an HV_TR_* owner id for the --stats hold/wait attribution. */
void hv_tr_lock(HvMachine *m, int owner);
void hv_tr_unlock(HvMachine *m);
/* The CPU this thread runs (NULL outside the dispatcher: tests, devices). */
extern __thread HvCpu *hv_self;
void hv_dev_lock(HvMachine *m);
void hv_dev_unlock(HvMachine *m);
/* Ask another CPU to apply a TLBI (or HV_REQ_* work); returns the sequence to wait for. */
uint64_t hv_cpu_post_tlbi(HvCpu *target, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt);
uint64_t hv_cpu_post(HvCpu *target, uint32_t flags);
uint64_t hv_cpu_post_ijc_page(HvCpu *target, uint64_t v);
/* On cpu's own thread: code changed in a page cached as branch targets at VA page v (| 2), or v = 1 (none):
   forget the return predictions and those targets (mmu.c). */
void hv_ijc_drop_code_page(HvCpu *cpu, uint64_t v);
/* Wait until target has done everything up to seq (or is parked, and will before it runs). */
void hv_cpu_sync(HvCpu *self, HvCpu *target, uint64_t seq);
/* Defer a posted TLBI's wait to this CPU's next guest DSB (HV_TLBI_DEFER): records it and bumps
   cpu->tlbi_pend, which the translated DSB tests inline. With the knob off, waits now. If the list
   is full it is drained first, so the oldest waits finish slightly earlier, never later. */
void hv_tlbi_defer_sync(HvCpu *self, HvCpu *target, uint64_t seq);
/* Wait for every deferred TLBI acknowledgement, then clear the list. On cpu's own thread. */
void hv_tlbi_sync_pending(HvCpu *cpu);
/* Async page pre-placement (HV_ASYNC): queue a page for the worker, or say no (1) when the queue is
   full or no worker runs, in which case the caller does the pass inline. hv_page_async_drain waits
   for every queued job to finish (tests, and a machine about to be freed does it by stopping it). */
int hv_page_async_enqueue(HvMachine *m, const HvPageJob *job);
void hv_page_async_drain(HvMachine *m);
/* The worker's body for one job (core/translate.c): the page-unit or pre-decode pass on the page as
   it is now, or nothing when the page was written since or the machine no longer wants it. */
void hv_translate_page_async(HvMachine *m, const HvPageJob *job);
/* The owner: do what other CPUs asked. */
void hv_cpu_process_requests(HvCpu *cpu);
void hv_cpu_ack_wake(HvCpu *cpu);
void hv_big_lock(HvMachine *m);
void hv_big_unlock(HvMachine *m);
/* Let a waiting CPU run (the lock is held again on return). */
void hv_big_yield(HvMachine *m);
/* Make every CPU leave its block at the next exit. */
void hv_machine_kick_all(HvMachine *m);
/* The same exit request, one CPU (the 1 ms kicker keeps CPU 0's device-poll floor
   while the other CPUs need only a QoS and accounting visit). */
void hv_machine_kick_cpu(HvMachine *m, int i);
/* Publish a terminal reason, then wake all CPUs, including CPU_OFF waits.
   A later host stop must not overwrite the guest's shutdown/panic reason. */
void hv_machine_halt(HvMachine *m, enum HvHaltReason reason);
/* The host asked the guest to power off (the virtual power button). From here a debugger trap is a
   panic during an asked-for shutdown -- the user already said stop -- so the panic give-up ends it in
   repeats, not dozens (exception.c). */
void hv_machine_power_off_asked(HvMachine *m);
/* Wake one CPU out of WFI (and make it leave its block). */
void hv_cpu_wake(HvCpu *cpu);
/* Efficiency cores (HvQos): the class the host gave the CPU threads (hv_vm_cpu_qos sets it before they start), user
   input (any thread), and each CPU thread's own look at whether to change class (it may only change its own). */
extern int hv_qos_base;
uint64_t mach_absolute_time(void);
void hv_qos_input(HvMachine *m);
void hv_qos_pointer(HvMachine *m); /* a pointer move: hv_qos_input unless HV_EFFICIENCY_POINTER */
void hv_qos_follow(HvCpu *cpu, uint64_t now);
static inline void hv_qos_check(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    if (!m->qos.on || !cpu->pc_state) return;
    uint64_t now = mach_absolute_time();
    if (now >= __atomic_load_n(&m->qos.eval_at, __ATOMIC_RELAXED) ||
        __atomic_load_n(&m->qos.apply, __ATOMIC_RELAXED) != cpu->pc_state->qos_have)
        hv_qos_follow(cpu, now);
}
/* CPU thread: an ISR_EL1 read found nothing pending; wait as a WFE with nothing monitored would (dispatch.c). */
void hv_isr_poll_wait(HvCpu *cpu);
/* Make it leave its block at the next checked exit, without waking it from WFI. */
void hv_cpu_kick(HvCpu *cpu);

/* From any thread: device work is waiting for the CPU thread's tick. Makes a
   running block leave and ends a WFI sleep. */
void hv_machine_wake(HvMachine *m);

#endif

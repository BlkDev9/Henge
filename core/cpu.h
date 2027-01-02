#ifndef HENGEVM_CPU_H
#define HENGEVM_CPU_H

#include <stddef.h>
#include <stdint.h>

struct HvMachine;

enum HvHaltReason {
    HV_HALT_NONE, HV_HALT_SHUTDOWN, HV_HALT_RESET, HV_HALT_HOST, HV_HALT_PANIC,
    HV_HALT_SAVE /* stopped to be saved (instant resume): it can run on, or be saved and resumed later */
};

/* One software TLB entry. host = guest VA + addend. The exec tag is the guest
   VA of the 16 KB page. The read and write tags are that minus HV_TLB_ADJ, so
   translated code checks "same page, and the access ends in it" with one
   subtract, an adjustment and a shift: VA - tag = offset + ADJ, + bytes - 1 - ADJ
   must be below 16 KB. (Only an access that crosses into the next page takes
   the slow path.) Invalid tags are HV_TLB_INVALID, which no address minus it
   brings near 0. A write tag may also be HV_TLB_WRITE_CODE: a writable mapping
   whose page has translated code, so every write takes the slow path (the
   inline check reads it as a tag for a page no guest maps); the entry still
   maps the page, whose read tag is valid, and C paths use that.

   read_tag and write_tag each sit next to addend so the inline memory path
   loads a tag and the addend with one LDP: read_tag at 0, addend at 8,
   write_tag at 16, exec_tag at 24. */
typedef struct HvTlbEntry {
    uint64_t read_tag;  /*  0 */
    int64_t addend;     /*  8 */
    uint64_t write_tag; /* 16 */
    uint64_t exec_tag;  /* 24 */
} HvTlbEntry;

/* exec_tag is the page's VA and its addend in one word: a block chained across pages checks
   the mapping is what it was with one comparison. Given the addend it gives the VA back. */
static inline uint64_t hv_exec_key(uint64_t page_va, int64_t addend) {
    return page_va ^ ((uint64_t)addend >> 20 | (uint64_t)addend << 44);
}

#define HV_TLB_PAGE_BITS 14
#define HV_TLB_ADJ 7 /* 8-byte accesses, the commonest, need no adjustment: bytes - 1 == HV_TLB_ADJ */
#define HV_TLB_INVALID 0x8080808080808080ull /* what memset(0x80) leaves */
/* The write tag of a writable mapping whose page has translated code: the page VA is 0x8080808080808000, which
   the inline check's one subtract/shift sees as a different page, so every write takes the slow path. It is
   page-aligned once HV_TLB_ADJ is added back, as an ordinary tag is, and distinct from HV_TLB_INVALID: the entry
   is a hit for the address in C, only not one the inline write check may take. */
#define HV_TLB_WRITE_CODE (0x8080808080808000ull - HV_TLB_ADJ)
#define HV_TLB_BITS 16 /* 65536 entries per EL: 1 GB of 16 KB pages (the warm iPad profile still saw 61-193K/s EL1 conflict misses at 512 MB) */
#define HV_TLB_SIZE (1u << HV_TLB_BITS)
/* Whether this entry has the code-page write sentinel for va's page (whose read tag must be valid: a writable
   mapping is readable, and tlb_fill and the protect paths keep the two together). */
static inline int hv_tlb_write_code_for(const HvTlbEntry *e, uint64_t va) {
    return e->write_tag == HV_TLB_WRITE_CODE && e->read_tag != HV_TLB_INVALID &&
           e->read_tag + HV_TLB_ADJ == (va & ~((1ull << HV_TLB_PAGE_BITS) - 1));
}
#define HV_IJC_TABLES 16
/* Entries in one flags value's return table. 32768 (512 KB a table; 8 MB for all 16) is four
   times the old 8192: the 2026-12-27 log of a busy warm boot showed ~979K light branch-cache
   fills/s, and a return address's slot is its call site's position mod the table size, so
   call sites 32 KB apart in the kernel collided constantly. The table sits at the start of
   HvCpu (0x1000) and the TLB after it (0x801000) so both stay inside the 16 MB reach of the
   translated code's ADD #imm, LSL #12. */
#define HV_RET_BITS 15
#define HV_RET_TAB_BYTES ((1u << HV_RET_BITS) * 16)
#define HV_CPU_RET_TAB 0x1000 /* right after the fixed header, before the TLB */

/* The walk cache: what a page-table walk last found for a page, so a TLB or fetch miss whose slots
   no longer hold the page does not walk four levels again. Keyed by the address space (for a process,
   its TTBR0 value: the table base with the ASID that names it, as the TLB stash is), the page, and a
   hash of TCR/MAIR/SCTLR.WXN, so a change to what a walk reads misses by itself and needs no flush;
   per-page and range TLBIs drop the pages they name, a whole-regime flush bumps the half's
   generation, and a TLBI by ASID bumps only the space it names, so a process switch keeps a
   space's walks no shorter than the stash keeps its TLB entries. A hit reads the leaf descriptor
   again and answers only if it still says what the walk read, so a descriptor changed behind the
   cache's back (xnu clearing an access flag or invalidating a PTE, no TLBI) is walked again; a
   table above the leaf is still HV_WC_CHECK's to find. Set-associative: a collision costs a walk,
   never a wrong answer. */
#define HV_WC_BITS 14 /* 16384 sets of 4 ways: 65536 entries, 4 MB per CPU (the 2026-12-27 27 log still had 59-149K/s inserts into a full 8192-set cache; the tree PLRU in HvCpu.wc_lru replaces the global clock's random way) */
#define HV_WC_SETS (1u << HV_WC_BITS)
#define HV_WC_WAYS 4
typedef struct HvWalkCacheEntry {
    uint64_t tag;      /* page VA ^ (its address space * a prime), | 1: a cleared way is 0 */
    uint64_t pa;       /* the mapping's physical base: the address's bits below its size come from the VA */
    uint64_t state;    /* hash of TCR, MAIR and SCTLR.WXN, as the walk read them */
    uint64_t desc_pa;  /* where the leaf descriptor was read: a hit reads it again */
    uint64_t desc;     /* the leaf descriptor as the walk read it: a hit must find this again */
    uint32_t gen;      /* wc_gen[half] when it was made: a whole-regime drop bumps it */
    uint32_t bgen;     /* wc_bgen[hash of its space] when made: dropping that space bumps that slot only */
    uint8_t attr;      /* its MAIR attribute byte */
    uint8_t perms;     /* descriptor AP bits 0..1, the tables' APTable 2..3, UXN 4, PXN 5 */
    uint8_t level;     /* the level it was found at, for HV_FSC_PERMISSION */
    uint8_t shift;     /* its size is 1 << (12 + shift): 0 a 4 KB page, 2 a 16 KB one, 16 a 32 MB block */
    uint32_t pad[3];   /* to 64 bytes: two ways in a 128-byte cache line, a set two lines */
} HvWalkCacheEntry;
_Static_assert(sizeof(HvWalkCacheEntry) == 64, "tag, pa, state, leaf descriptor, two generations and the permission bytes, padded to a half-line");

/* Guest CPU state. While a translated block runs, host x28 points here and the
   guest's x0..x17, x19..x27, x29 and x30 live in the same host registers.
   Guest x18, x28 and SP stay in this struct: Darwin reserves host x18, and the
   translator owns host x28 and the host SP. */
typedef struct HvCpu {
    /* Fixed layout: translated code and host/enter.S address these by offset. */
    uint64_t x[31];          /* 0x000 */
    uint64_t sp;             /* 0x0f8: the guest SP for the current EL and SPSel */
    uint64_t pc;             /* 0x100 */
    uint64_t nzcv;           /* 0x108: N, Z, C, V in bits 31..28 */
    uint64_t exit_routine;   /* 0x110: host address blocks branch to when they leave */
    uint64_t spill[4];       /* 0x118: host scratch registers saved around a rewrite */
    uint32_t exit_reason;    /* 0x138 */
    uint32_t exit_insn;      /* 0x13c */
    __uint128_t v[32];       /* 0x140 */
    uint64_t fpcr;           /* 0x340 */
    uint64_t fpsr;           /* 0x348 */
    uint64_t helper_routine; /* 0x350: hv_helper_entry */
    uint64_t helper_ret;     /* 0x358: where hv_helper_entry returns into the block */
    /* System registers translated code reads and writes directly. */
    uint64_t tpidr_el0;      /* 0x360 */
    uint64_t tpidrro_el0;    /* 0x368 */
    uint64_t tpidr_el1;      /* 0x370 */
    uint64_t elr_el1;        /* 0x378 */
    uint64_t spsr_el1;       /* 0x380 */
    uint64_t sp_el0;         /* 0x388: banked SP_EL0 while SPSel is 1 */
    uint64_t daif;           /* 0x390: D, A, I, F in bits 9..6, as in SPSR */
    uint64_t sp_el1;         /* 0x398: banked SP_EL1 while SPSel is 0 */
    uint64_t pstate_extra;   /* 0x3a0: PAN (bit 22), UAO (23), SSBS (12), DIT (24), TCO (25) */
    uint64_t sctlr_el1;      /* 0x3a8 */
    uint64_t esr_el1;        /* 0x3b0 */
    uint64_t far_el1;        /* 0x3b8 */
    uint32_t exit_req;       /* 0x3c0: set (by another thread too) to make chained blocks leave */
    uint32_t el0_cnt;        /* 0x3c4: CNTKCTL_EL1 bits 1..0 (EL0VCTEN, EL0PCTEN), for translated counter reads */
    uint64_t last_stub;      /* 0x3c8: slot of the unchained exit just taken, or 0 */
    uint64_t ijc;            /* 0x3d0: indirect-branch cache, HV_IJC_TABLES tables of {tag, entry} */
    uint64_t ijc_salt[2];    /* 0x3d8: tags are VA ^ salt, [0] for user (EL0) tables, [1] kernel (see hv_ijc_* in mmu.c) */
    uint64_t miss_site;      /* 0x3e8: --stats: guest PC of the branch whose cache lookup just missed */
    uint64_t excl_addr;      /* 0x3f0: exclusive monitor: guest VA, or ~0 when clear */
    uint32_t excl_size;      /* 0x3f8: bytes the LDXR read */
    uint32_t spsel;          /* 0x3fc: SPSel (translated MSR SPSel writes it) */
    uint64_t excl_val[2];    /* 0x400: what it read (a pair's two halves) */
    uint64_t host_sp;        /* 0x410: the host's stack while blocks run: they keep the guest SP in the SP register */
    uint64_t lines_ptr;      /* 0x418: &pc_state->irq_line (irq, then fiq: one 8-byte load sees both) */
    uint64_t helper_thunk;   /* 0x420: hv_helper_thunk (blocks reach it through a register: it may be out of BL range) */
    uint64_t chain_thunk;    /* 0x428: hv_chain_thunk */
    uint64_t ijc_thunk;      /* 0x430: hv_ijc_thunk */
    uint64_t refill_ret;     /* 0x438: where it goes back to */
    uint64_t ijc_tab[16];    /* 0x440: each flags value's branch-cache table (ijc + flags * table size) */
    uint64_t gaddend[4];     /* 0x4c0: host addends of the pages groups of accesses on one base register were checked in (translate_mem) */
    uint64_t xjump_thunk;    /* 0x4e0: hv_xjump_thunk */
    uint64_t tcr_el1;        /* 0x4e8: here, in reach of one load, for translated MRS (xnu reads it ~17K times a second at login) */
    uint64_t par_el1;        /* 0x4f0: likewise, read after each AT */
    uint64_t cntvoff;        /* 0x4f8: the virtual counter is the host's less this (m->cntvoff), read inline */
    /* 0x500: what tags in the return tables (ret_tab) are xored with, [0] user, [1] kernel.
       A new value empties that half of the tables without touching them. User salts are
       (process id << 48) | (generation << 32) | (global generation): the process id is the
       current ASID's cid (ijc_salt[0]'s top 16 bits), so a process switch keeps each process's
       returns and switching back finds them again; the generation is bumped (bits 47..32) when
       a user page or range is flushed, and the global one (bits 31..0) when every address space
       is flushed at once. Kernel salts keep their counter in bits 63..48. */
    uint64_t ret_salt[2] __attribute__((aligned(128)));
    uint64_t helper_came_from; /* 0x510: where hv_helper_entry was called from, to tell if it goes back there */
    uint64_t memslow_thunk;  /* 0x518: hv_memslow_thunk (shared TLB-miss slow path) */
    /* 0x520..0x578: 12 inline-accessible sysregs fitting in the alignment gap before the timer
       registers; then 0x580..0x590: the generic timer registers read inline (translate.c). */
    uint64_t ttbr0_el1;      /* 0x520 */
    uint64_t ttbr1_el1;      /* 0x528 */
    uint64_t contextidr_el1; /* 0x530 */
    uint64_t vbar_el1;       /* 0x538 */
    uint64_t mair_el1;       /* 0x540 */
    uint64_t cpacr_el1;      /* 0x548 */
    uint64_t cntkctl_el1;    /* 0x550 */
    uint64_t actlr_el1;      /* 0x558 */
    uint64_t mdscr_el1;      /* 0x560 */
    uint64_t amair_el1;      /* 0x568 */
    uint64_t mpidr;          /* 0x570 */
    uint64_t cntv_cval;      /* 0x578 */
    uint64_t cntv_ctl;       /* 0x580: generic timer registers read inline at EL1 (translate.c) */
    uint64_t cntp_ctl;       /* 0x588 */
    uint64_t cntp_cval;      /* 0x590 */
    /* Where the machine keeps its exit slots and their target guest VAs: chain stubs carry a 32-bit
       slot number and hv_chain_thunk resolves both through these (host/enter.S addresses them). */
    uint64_t slots_base;     /* 0x598: m->slots (32-bit JIT word offsets + 1) */
    uint64_t targets_base;   /* 0x5a0: m->slot_target (6 bytes per slot) */
    uint64_t nogroup_once;   /* 0x5a8: guest PC + 1 of the block to translate once without groups after a group's permanent miss (0: none) */
    uint64_t jit_base;       /* 0x5b0: m->jit.base, for decoding a slot's word offset */
    uint64_t ijc_exit_thunk; /* 0x5b8: hv_ijc_exit_thunk (exit_req taken before the lookup) */
    uint64_t ijc_raw_thunk;  /* 0x5c0: hv_ijc_raw_thunk (cold return miss, raw-VA mode) */
    /* Inline AT helpers: this CPU's per-TLB-slot MAIR attribute bytes, and the main RAM
       region's host base, guest PA and size. */
    uint64_t tlb_attr_base;  /* 0x5c8: &pc_state->tlb_attr[0] */
    uint64_t main_host;      /* 0x5d0: m->main_ram->host */
    uint64_t main_pa;        /* 0x5d8: m->main_ram->pa */
    uint64_t main_size;      /* 0x5e0: m->main_ram->size */
    /* Direct ICC fast routine: HvGic, this CPU's index, and hv_gic_fast_entry. */
    uint64_t gic_ptr;        /* 0x5e8 */
    uint64_t gic_cpu_idx;    /* 0x5f0 */
    uint64_t gic_fast_fn;    /* 0x5f8 */
    /* 0x600: &pc_state->tlb_smc[0], the code-page store island's per-slot SMC word pairs (x28 is
       in reach of one ADD #imm, LSL #12; keep what comes after 16 MB away). */
    uint64_t tlb_smc_base;   /* 0x600 */
    uint64_t smc_kept_block; /* 0x608: code-page stores the island kept in the block (hv_stats_total adds it to smc_kept) */
    /* 0x610: 1 while this CPU has posted TLBIs whose acknowledgement it has deferred to its next DSB
       (hv_tlbi_defer_sync / hv_tlbi_sync_pending, core/machine.c). Translated DSB code reads it: zero does
       the plain barrier inline, nonzero takes the helper, which waits for the acknowledgements and drains
       the list (HV_OP_BARRIER). Never written by any other CPU. */
    uint64_t tlbi_pend;      /* 0x610 */
    /* 0x618..: in the gap before the return tables. The main RAM's code-page map (IC IVAU's
       code-page byte), and the shared thunk entry points translated code reaches through the
       chunk's loaders (host/enter.S): a return's lookup, a call's return-table store, an
       indirect branch's whole lookup, and the dispatcher exit whose guest PC is a site word. */
    uint64_t main_codepages; /* 0x618: m->main_ram->code_pages */
    uint64_t ret_thunk;      /* 0x620: hv_ret_thunk */
    uint64_t call_thunk;     /* 0x628: hv_call_thunk */
    uint64_t ijc0_thunk;     /* 0x630: hv_ijc0_thunk */
    uint64_t exit_pc_thunk;  /* 0x638: hv_exit_pc_thunk */
    /* 0x1000: the return tables (HV_RET_BITS entries of {tag, host address} for each flags
       value), and 0x801000: the TLB. Both are fixed offsets from x28 that translated code
       reaches with one ADD #imm, LSL #12 (the constants the emitter builds must stay below
       16 MB). */
    uint8_t ret_tab[HV_IJC_TABLES][HV_RET_TAB_BYTES] __attribute__((aligned(4096)));
    /* [0] EL0 and unprivileged accesses, [1] EL1 (and EL1 with UAO),
       [2] EL1 with PSTATE.PAN set and UAO clear, so toggling PAN flushes nothing.
       Table-major unless HV_TLBT=0: the three tables sit at 0, 2 MB and 4 MB, and
       the base is 4 KB aligned so the translated pointer adds its table offset with
       one ADD. */
    HvTlbEntry tlb[HV_TLB_SIZE * 4] __attribute__((aligned(4096))); /* four tables; where an entry is: hv_tlb_code */

    /* The rest is only touched by C. */
    struct HvMachine *m;
    uint32_t el;

    /* The exclusive monitor is excl_addr, excl_size and excl_val above: STXR is a
       compare-and-swap against the value the LDXR saw, the way QEMU does it, so
       another CPU's store in between makes it fail. */

    uint64_t afsr0_el1, afsr1_el1;
    uint64_t csselr_el1;
    uint64_t sctlr_seen;     /* MMU/FP state the current TLB contents were filled under */
    uint64_t timer_due;      /* host time this CPU's timer next fires (the dispatcher's last tick said), 0: none */
    /* TLB slots (table << HV_TLB_BITS | index) filled with user addresses since the
       last user flush, so a context switch clears those instead of scanning all
       three tables. More than HV_USER_FILLS means: scan. */
#define HV_USER_FILLS 2048
    uint32_t user_fills[HV_USER_FILLS]; /* hv_tlb_code: 18 bits since HV_TLB_BITS went to 16, so not uint16_t */
    uint32_t nuser_fills;
    /* The same for kernel entries, so a whole-TLB flush (macOS 27 asks for hundreds a second) clears
       what was filled since the last one instead of all four tables (2 MB). More than HV_KERNEL_FILLS: all. */
#define HV_KERNEL_FILLS 4096
    uint32_t kernel_fills[HV_KERNEL_FILLS];
    uint32_t nkernel_fills;
    /* ASIDs given a user id since the user half was last started over: that drop clears just these. */
#define HV_ASID_LOG 512
    uint16_t asid_log[HV_ASID_LOG];
    uint32_t nasid_log;
    /* Where a TLB slot sits in the stash the switch is saving (1-based; 0: not in
       this pass), so the stash holds each slot once: a slot refilled since the
       last switch -- the fill log names it again -- replaces the entry the stash
       already has, instead of adding a second copy. All zero between saves: the
       save clears every code it set, right after its loop. Only the CPU's own
       thread reads or writes it. */
    uint16_t stash_ix[HV_TLB_SIZE * 4];
    /* Indirect-branch cache salts live in bits 63..48, which no user VA sets and
       every kernel VA has all ones in, so each salt value names a distinct set
       of tags. User salts are per ASID (asid_cid[ASID], 0 = none yet), so a
       process switch keeps every process's entries; dropping one means giving
       its ASID a fresh id. Ids only grow until they run out, then the tables
       are cleared. */
    uint16_t asid_cid[65536];
    uint16_t cid_asid[65536]; /* --stats: the ASID a user id was given to (to tell live tags from dead ones) */
    /* The translation table base asid_cid[ASID] was given under: an ASID back with another table (xnu gives one hardware
       ASID to more than one address space, and may follow a switch between them with a whole-TLB flush rather than one
       by ASID) gets a fresh id, as the TLB stashes are keyed by the whole TTBR0. */
    uint64_t asid_base[65536];
    uint32_t next_cid, kernel_gen;
    uint64_t ttbr0_changed_at; /* --stats: host time of the last TTBR0 change */

    /* Generic timer: physical and virtual. The counter is host time scaled to 24 MHz. The control
       and compare registers are in the inline block above. */

    uint32_t index;          /* which CPU: m->percpu[index] holds its caches and interrupt lines */
    struct HvPerCpu *pc_state;
    uint64_t icount;         /* blocks entered, for tests and stats */
    _Atomic int halted;      /* HvHaltReason; published across CPU and UI threads */
    int off;                 /* PSCI: powered off (a secondary not started yet, or CPU_OFF) until CPU_ON */
    int parked_off;          /* off, and its thread is waiting (so CPU_ON may reset it) */
    /* The walk cache (HvWalkCacheEntry above). Last, past everything translated code addresses. */
    HvWalkCacheEntry wc[HV_WC_SETS][HV_WC_WAYS] __attribute__((aligned(128)));
    uint8_t wc_lru[HV_WC_SETS]; /* tree PLRU bits per set: 3 bits, one byte a set */
    uint32_t wc_gen[2];      /* bumped to drop a whole half: [0] user, [1] kernel (another CPU may bump it) */
    /* Per-address-space generation, hashed on the TTBR0 value: a TLBI by ASID, or the same TTBR0
       rewritten, bumps one slot, so a switch away keeps a space's walks and the others' survive
       both. 1024 slots, for the tens of spaces that hold walks at once (a collision is two
       spaces' walks lost together, so it costs more now than it did when every switch bumped).
       A collision costs a re-walk, never a wrong answer. */
    uint32_t wc_bgen[1024];
    uint32_t wc_armed;       /* the walk cache may answer: only tests set this now; the machine's rule is hv_wc_gate (mmu.c) */
    /* The panic dump (vmapple.c, hv_wc_dump): the last inserts, va and pa, newest at wc_log_at. */
    uint64_t wc_log[8], wc_log_pa[8];
    uint32_t wc_log_at;
    /* Return-table generation of each user process id (cid), added to the user salt's bits 47..32
       when the process is current: a TLBI of one address space bumps only that space's generation,
       so other processes' return entries stay valid (see ret_user_drop_* in mmu.c). 16 bits; at
       0xf000 the CPU clears the user half and starts again. */
    uint16_t ret_gen[65536];
    /* The same for every address space at once, added to the user salt's bits 31..0: a TLBI of
       every address space bumps this one counter instead of walking the process ids, whether it
       runs on this CPU's thread or another's. 32 bits; near 0xfffffff0 the CPU clears the user
       half and starts again. */
    uint32_t ret_gen_all;
    /* TLBIs this CPU posted to other CPUs whose completion it has deferred to the next guest DSB:
       (target, sequence) pairs, drained by hv_tlbi_sync_pending (core/machine.c). Only this CPU's
       own thread adds to or drains the list; tlbi_pend above is its count in the inline-read block. */
#define HV_PEND_SYNC 16
    struct { struct HvCpu *target; uint64_t seq; } pend_sync[HV_PEND_SYNC];
    uint32_t npend_sync;
} HvCpu;

#define HV_CPU_X(n)        ((n) * 8)
#define HV_CPU_SP          0x0f8
#define HV_CPU_PC          0x100
#define HV_CPU_NZCV        0x108
#define HV_CPU_EXIT        0x110
#define HV_CPU_SPILL(n)    (0x118 + (n) * 8)
#define HV_CPU_REASON      0x138
#define HV_CPU_V           0x140
#define HV_CPU_FPCR        0x340
#define HV_CPU_FPSR        0x348
#define HV_CPU_HELPER      0x350
#define HV_CPU_HELPER_RET  0x358
#define HV_CPU_TPIDR_EL0   0x360
#define HV_CPU_TPIDRRO_EL0 0x368
#define HV_CPU_TPIDR_EL1   0x370
#define HV_CPU_ELR_EL1     0x378
#define HV_CPU_SPSR_EL1    0x380
#define HV_CPU_SP_EL0      0x388
#define HV_CPU_DAIF        0x390
#define HV_CPU_PSTATE_EXTRA 0x3a0
#define HV_CPU_SCTLR_EL1   0x3a8
#define HV_CPU_ESR_EL1     0x3b0
#define HV_CPU_FAR_EL1     0x3b8
#define HV_CPU_EXIT_REQ    0x3c0
#define HV_CPU_EL0_CNT     0x3c4
#define HV_CPU_LAST_STUB   0x3c8
#define HV_CPU_IJC         0x3d0
#define HV_CPU_IJC_SALT    0x3d8
#define HV_CPU_MISS_SITE   0x3e8
#define HV_CPU_EXCL_ADDR   0x3f0
#define HV_CPU_EXCL_SIZE   0x3f8
#define HV_CPU_EXCL_VAL    0x400
#define HV_CPU_HOST_SP     0x410
#define HV_CPU_LINES_PTR   0x418
#define HV_CPU_HELPER_THUNK 0x420
#define HV_CPU_CHAIN_THUNK 0x428
#define HV_CPU_IJC_THUNK   0x430
#define HV_CPU_REFILL_RET  0x438
#define HV_CPU_SPSEL       0x3fc
#define HV_CPU_SP_EL1      0x398
#define HV_CPU_IJC_TAB     0x440
#define HV_CPU_TLB         0x801000 /* after the return tables */
#define HV_CPU_RET_SALT    0x500
#define HV_CPU_GADDEND     0x4c0
#define HV_CPU_XJUMP_THUNK 0x4e0
#define HV_CPU_TCR_EL1     0x4e8
#define HV_CPU_PAR_EL1     0x4f0
#define HV_CPU_CNTVOFF     0x4f8
#define HV_CPU_MEMSLOW_THUNK 0x518
#define HV_CPU_TTBR0_EL1   0x520
#define HV_CPU_TTBR1_EL1   0x528
#define HV_CPU_CONTEXTIDR_EL1 0x530
#define HV_CPU_VBAR_EL1    0x538
#define HV_CPU_MAIR_EL1    0x540
#define HV_CPU_CPACR_EL1   0x548
#define HV_CPU_CNTKCTL_EL1 0x550
#define HV_CPU_ACTLR_EL1   0x558
#define HV_CPU_MDSCR_EL1   0x560
#define HV_CPU_AMAIR_EL1   0x568
#define HV_CPU_MPIDR       0x570
#define HV_CPU_CNTV_CVAL   0x578
#define HV_CPU_CNTV_CTL    0x580
#define HV_CPU_SLOTS_BASE   0x598
#define HV_CPU_TARGETS_BASE 0x5a0
#define HV_CPU_JIT_BASE     0x5b0
#define HV_CPU_IJC_EXIT_THUNK 0x5b8
#define HV_CPU_IJC_RAW_THUNK 0x5c0
#define HV_CPU_TLB_ATTR_BASE 0x5c8
#define HV_CPU_MAIN_HOST    0x5d0
#define HV_CPU_MAIN_PA      0x5d8
#define HV_CPU_MAIN_SIZE    0x5e0
#define HV_CPU_GIC_PTR      0x5e8
#define HV_CPU_GIC_CPU_IDX  0x5f0
#define HV_CPU_GIC_FAST_FN  0x5f8
#define HV_CPU_TLB_SMC_BASE 0x600 /* &pc_state->tlb_smc[0]: the code-page store island's SMC word pairs */
#define HV_CPU_SMC_KEPT_BLOCK 0x608 /* the island's kept stores (hv_stats_total adds them to smc_kept) */
#define HV_CPU_TLBI_PEND    0x610 /* nonzero: deferred TLBI acknowledgements to wait for before a DSB completes */
#define HV_CPU_MAIN_CODEPAGES 0x618 /* main RAM's code-page map (IC IVAU's code-page byte) */
#define HV_CPU_RET_THUNK    0x620 /* hv_ret_thunk: a return's lookup, shared */
#define HV_CPU_CALL_THUNK   0x628 /* hv_call_thunk: a call's return-table store, shared */
#define HV_CPU_IJC0_THUNK   0x630 /* hv_ijc0_thunk: an indirect branch's lookup (way 0 included), shared */
#define HV_CPU_EXIT_PC_THUNK 0x638 /* hv_exit_pc_thunk: dispatcher exit with the PC in a site word */
#define HV_CPU_CNTP_CTL    0x588
#define HV_CPU_CNTP_CVAL   0x590

/* Indirect-branch cache: one table per block-flags value, HV_IJC_WAYS ways to a set.
   The table keeps 1 << HV_IJC_BITS entries of 16 bytes (4 MB a table): 8 ways in each of
   32768 sets. The 2026-12-27 log still showed ~1M light fills/s, and two ways threw a live
   target out on every collision with a third; the boot27 benchmark's 8 targets hashing to
   one set missed every branch. Way 0 stays the single tag check translated code makes; a
   miss scans the other ways in the shared thunk, and a fill puts the newest at way 0 and
   shifts the rest down, dropping way 7. Same memory as the 2-way table it replaces. */
#define HV_IJC_BITS 18
#define HV_UCODE_BITS 18
#define HV_IJC_WAYS 8
#define HV_IJC_SET_BITS (HV_IJC_BITS - 3)
#define HV_IJC_SET_BYTES (HV_IJC_WAYS * 16)
#define HV_IJC_SET_U64S (HV_IJC_WAYS * 2)
#define HV_IJC_SET_SHIFT 7 /* log2(HV_IJC_SET_BYTES), used by translated code's ADD #imm, LSL #shift */
#define HV_IJC_TABLE_BYTES ((1u << HV_IJC_BITS) * 16)
_Static_assert((1u << HV_IJC_SET_SHIFT) == HV_IJC_SET_BYTES, "the IBC set shift matches its size");
_Static_assert((1u << HV_IJC_SET_BITS) * HV_IJC_WAYS == (1u << HV_IJC_BITS), "the IBC set count matches its ways and entries");
#define HV_CPU_TLB_EL      32 /* between a slot's tables */

_Static_assert(offsetof(HvCpu, sp) == HV_CPU_SP, "HvCpu layout");
_Static_assert(offsetof(HvCpu, pc) == HV_CPU_PC, "HvCpu layout");
_Static_assert(offsetof(HvCpu, nzcv) == HV_CPU_NZCV, "HvCpu layout");
_Static_assert(offsetof(HvCpu, exit_routine) == HV_CPU_EXIT, "HvCpu layout");
_Static_assert(offsetof(HvCpu, spill) == HV_CPU_SPILL(0), "HvCpu layout");
_Static_assert(offsetof(HvCpu, exit_reason) == HV_CPU_REASON, "HvCpu layout");
_Static_assert(offsetof(HvCpu, v) == HV_CPU_V, "HvCpu layout");
_Static_assert(offsetof(HvCpu, fpcr) == HV_CPU_FPCR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, fpsr) == HV_CPU_FPSR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, helper_routine) == HV_CPU_HELPER, "HvCpu layout");
_Static_assert(offsetof(HvCpu, helper_ret) == HV_CPU_HELPER_RET, "HvCpu layout");
_Static_assert(offsetof(HvCpu, tlb) == HV_CPU_TLB, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ret_salt) == HV_CPU_RET_SALT, "HvCpu layout");
_Static_assert(offsetof(HvCpu, tcr_el1) == HV_CPU_TCR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cntvoff) == HV_CPU_CNTVOFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, memslow_thunk) == HV_CPU_MEMSLOW_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ttbr0_el1) == HV_CPU_TTBR0_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ttbr1_el1) == HV_CPU_TTBR1_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, contextidr_el1) == HV_CPU_CONTEXTIDR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, vbar_el1) == HV_CPU_VBAR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, mair_el1) == HV_CPU_MAIR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cpacr_el1) == HV_CPU_CPACR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cntkctl_el1) == HV_CPU_CNTKCTL_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, actlr_el1) == HV_CPU_ACTLR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, mdscr_el1) == HV_CPU_MDSCR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, amair_el1) == HV_CPU_AMAIR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, mpidr) == HV_CPU_MPIDR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cntv_cval) == HV_CPU_CNTV_CVAL, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cntv_ctl) == HV_CPU_CNTV_CTL, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cntp_ctl) == HV_CPU_CNTP_CTL, "HvCpu layout");
_Static_assert(offsetof(HvCpu, cntp_cval) == HV_CPU_CNTP_CVAL, "HvCpu layout");
_Static_assert(offsetof(HvCpu, par_el1) == HV_CPU_PAR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ret_tab) == HV_CPU_RET_TAB, "HvCpu layout");
_Static_assert(offsetof(HvCpu, slots_base) == HV_CPU_SLOTS_BASE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, targets_base) == HV_CPU_TARGETS_BASE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, tlb_attr_base) == HV_CPU_TLB_ATTR_BASE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, main_host) == HV_CPU_MAIN_HOST, "HvCpu layout");
_Static_assert(offsetof(HvCpu, main_pa) == HV_CPU_MAIN_PA, "HvCpu layout");
_Static_assert(offsetof(HvCpu, main_size) == HV_CPU_MAIN_SIZE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, gic_ptr) == HV_CPU_GIC_PTR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, gic_cpu_idx) == HV_CPU_GIC_CPU_IDX, "HvCpu layout");
_Static_assert(offsetof(HvCpu, gic_fast_fn) == HV_CPU_GIC_FAST_FN, "HvCpu layout");
_Static_assert(offsetof(HvCpu, jit_base) == HV_CPU_JIT_BASE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ijc_exit_thunk) == HV_CPU_IJC_EXIT_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ijc_raw_thunk) == HV_CPU_IJC_RAW_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, gaddend) == HV_CPU_GADDEND, "HvCpu layout");
_Static_assert(offsetof(HvCpu, xjump_thunk) == HV_CPU_XJUMP_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, tpidr_el0) == HV_CPU_TPIDR_EL0, "HvCpu layout");
_Static_assert(offsetof(HvCpu, daif) == HV_CPU_DAIF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, far_el1) == HV_CPU_FAR_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, exit_req) == HV_CPU_EXIT_REQ, "HvCpu layout");
_Static_assert(offsetof(HvCpu, last_stub) == HV_CPU_LAST_STUB, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ijc_salt) == HV_CPU_IJC_SALT, "HvCpu layout");
_Static_assert(offsetof(HvCpu, excl_addr) == HV_CPU_EXCL_ADDR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, el0_cnt) == HV_CPU_EL0_CNT, "HvCpu layout");
_Static_assert(offsetof(HvCpu, excl_size) == HV_CPU_EXCL_SIZE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, excl_val) == HV_CPU_EXCL_VAL, "HvCpu layout");
_Static_assert(offsetof(HvCpu, host_sp) == HV_CPU_HOST_SP, "HvCpu layout");
_Static_assert(offsetof(HvCpu, lines_ptr) == HV_CPU_LINES_PTR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, helper_thunk) == HV_CPU_HELPER_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, chain_thunk) == HV_CPU_CHAIN_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ijc_thunk) == HV_CPU_IJC_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, spsel) == HV_CPU_SPSEL, "HvCpu layout");
_Static_assert(offsetof(HvCpu, sp_el1) == HV_CPU_SP_EL1, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ijc_tab) == HV_CPU_IJC_TAB, "HvCpu layout");
_Static_assert(HV_IJC_TABLES == 16, "ijc_tab has one pointer per table");
_Static_assert(sizeof(HvTlbEntry) == 32, "TLB entries are indexed with lsl #5");
_Static_assert(offsetof(HvTlbEntry, addend) == 8 && offsetof(HvTlbEntry, write_tag) == 16 &&
               offsetof(HvTlbEntry, exec_tag) == 24, "TLB entry field layout used by translated code");
_Static_assert(HV_CPU_TLB % 4096 == 0, "TLB base is added to its table offset with one ADD #imm, LSL #12");
_Static_assert(offsetof(HvCpu, tlb_smc_base) == HV_CPU_TLB_SMC_BASE, "HvCpu layout");
_Static_assert(offsetof(HvCpu, smc_kept_block) == HV_CPU_SMC_KEPT_BLOCK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, tlbi_pend) == HV_CPU_TLBI_PEND, "HvCpu layout");
_Static_assert(offsetof(HvCpu, main_codepages) == HV_CPU_MAIN_CODEPAGES, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ret_thunk) == HV_CPU_RET_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, call_thunk) == HV_CPU_CALL_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, ijc0_thunk) == HV_CPU_IJC0_THUNK, "HvCpu layout");
_Static_assert(offsetof(HvCpu, exit_pc_thunk) == HV_CPU_EXIT_PC_THUNK, "HvCpu layout");

/* Why the last block returned to the dispatcher. */
enum {
    HV_EXIT_NONE = 0,
    HV_EXIT_BRANCH,      /* reached the end of a block; pc holds the next guest PC */
    HV_EXIT_SYSREG,      /* a system register write changed state blocks depend on */
    HV_EXIT_EXCEPTION,   /* an exception was taken; pc is the vector */
    HV_EXIT_WFI,
    HV_EXIT_UNDEF,
    HV_EXIT_UNSUPPORTED, /* the translator cannot handle this instruction yet */
    HV_EXIT_HALT,        /* PSCI off, or a test asked to stop */
    HV_EXIT_FLUSH,       /* translated code was invalidated (IC, self-modifying code) */
    HV_EXIT_FAULT_LOOP,  /* fetching the exception vector itself faulted: the guest is dead */
    HV_EXIT_NO_RAM,      /* the system took a page of guest RAM back; a read of it faulted */
};

/* PSTATE bits as laid out in SPSR. */
#define HV_PSTATE_M_EL1H 0x5u
#define HV_PSTATE_DAIF   (0xfu << 6)
#define HV_PSTATE_I      (1u << 7)
#define HV_PSTATE_F      (1u << 6)
#define HV_PSTATE_PAN    (1u << 22)
#define HV_PSTATE_UAO    (1u << 23)

/* Which TLB table accesses at this EL use (EL0 for LDTR/STTR). UAO cancels
   PAN's restriction of EL1 accesses to EL0 pages, so it also uses table 1. */
static inline int hv_tlb_table(const HvCpu *cpu, int el) {
    return el == 0 ? 0 : ((cpu->pstate_extra & HV_PSTATE_PAN) && !(cpu->pstate_extra & HV_PSTATE_UAO)) ? 2 : 1;
}

/* Where slot `slot` of TLB table `table` is in cpu->tlb. The old layout keeps a slot's four tables side by side, so a
   lookup's 128-byte cache line holds one useful entry; table-major (HV_TLBT) keeps each table's entries together, so
   the line holds those of four neighbouring pages. Changed only during a stop-the-world flush, which empties every TLB
   (dispatch.c), and translated code is emitted for the layout in force (put_tlb_slot). */
extern int hv_tlb_tmajor;
/* Whether a walk miss asks the walk cache first (mmu.c, HvWalkCacheEntry): HV_WC=0 turns it off. */
extern int hv_wc_on;
static inline uint32_t hv_tlb_code(uint32_t slot, int table) {
    return hv_tlb_tmajor ? (uint32_t)table << HV_TLB_BITS | slot : slot << 2 | (uint32_t)table;
}
static inline HvTlbEntry *hv_tlb_ent(HvCpu *cpu, uint32_t slot, int table) { return &cpu->tlb[hv_tlb_code(slot, table)]; }

#endif

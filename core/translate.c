#include "translate.h"
#include "trans_cache.h"

#include <stddef.h>
#include <string.h>
#include <stdlib.h>

#include "chain_layout.h"
#include "anchor.h"
#include "classify.h"
#include "gic_layout.h"
#include "memop.h"
#include "mmu.h"
#include "operands.h"
#include "sysreg.h"

/* A block has two parts. The hot part is the code that runs every time: the translated
   instructions. The cold part is what hardly ever does: exits not chained yet, memory slow
   paths, branch-cache misses, and the literal pool. In a region of 1 MB (the reach of the
   short branches between them) hot parts grow from the bottom and cold parts from the top,
   so code that runs sits together. What runs is a small part of what a translation holds,
   and macOS runs so much code, so thinly, that how much fits in the CPU's caches and branch
   tables is a large part of how fast it goes. HV_K2=1: one part, in the order written.

   Each part is built in a static buffer and copied into the JIT region once. Branches between
   them are put right when it is known where they went (rel, hv_translate_place). */

#define MAX_WORDS 16384
#define MAX_LITS 2048
#define MAX_FIXES (4 * MAX_LITS) /* one fix per literal use: dedup shares the pool entry, not the fix, and the out-of-line tails add more */
#define MAX_OOL 1024
#define WORDS_PER_INSN_MAX 96 /* stop the block before the buffer could overflow */
#define MAX_RELS 8192
#define JIT_CHUNK_WORDS (256u * 1024) /* 1 MB: CBZ, B.cond and LDR (literal) reach both ways from anywhere in it */
#define CHUNK_TRAMP_WORDS 28u /* shared loaders at the start of every 1 MB chunk (see chunk_tramp) */

enum { FIX_LDR, FIX_ADR };
/* A cross-part branch's record (HvTransCacheRel.from_cold): which part its branch is in and
   where it goes. A branch to one of the chunk's shared loaders is a trampoline link: its
   target is that loader's word in chunk_tramp. */
enum {
    REL_HOT_TO_COLD = 0, REL_COLD_TO_HOT = 1, REL_POOL_PATCH = 2, REL_TRAMP_COLD = 3, REL_TRAMP_HOT = 4,
    TRAMP_CHAIN = 0, TRAMP_MEMSLOW = 6, TRAMP_HELPER = 8, TRAMP_IJC_MISS = 10, TRAMP_IJC_EXIT = 12,
    TRAMP_XJUMP = 14, TRAMP_IJC_RAW = 16, TRAMP_EXIT = 18, TRAMP_RET = 20, TRAMP_CALL = 22, TRAMP_IJC0 = 24,
    TRAMP_EXIT_PC = 26,
};
/* HV_OUTLINE's parts (the knob is a mask, 0 turns them all off): which of the hot sequences every
   block of a kind carries branch to a shared thunk instead of carrying their own copy. */
enum { OUT_RET = 1, OUT_CALL = 2, OUT_IJC = 4, OUT_EXIT = 8 };

typedef struct {
    uint32_t at, kind, idx;
    uint8_t cold; /* the instruction is in the cold part */
} LitFix;

enum { OOL_EXIT, OOL_SLOW, OOL_SYS, OOL_MRS, OOL_MSR, OOL_MSR_BRANCH, OOL_MSR_JOIN, OOL_GROUP };

typedef struct {
    uint32_t at;        /* the branch that jumps here */
    uint32_t join;      /* slow paths come back here */
    uint64_t pc;        /* exit target, or the guest PC of the slow-path instruction; OOL_GROUP: the group index */
    uint32_t insn;
    uint8_t kind;
    uint8_t nrestore;
    uint8_t restore[4]; /* scratch registers to reload from cpu->spill first */
    /* Loads and stores: the refill's way back re-runs the access from `retry`,
       where the fast check runs again and passes what it refused to fill.
       Groups: addr holds the host register with base+lo for the refill helper, and retry the
       start of the first access's translation (the hot whole-range check). */
    uint8_t addr, t, u, bytes;
    uint64_t site;      /* guest PC of the instruction that branches out of line (OOL_GROUP: group's first PC) */
    uint32_t retry;     /* loads and stores: where their translation starts, to run again after a refill */
    uint32_t rflags;    /* hv_tlb_refill's flags for it (packed into the helper record) */
    uint8_t plain;      /* exits: an ordinary branch (see put_branch_exit); 2: one whose exit_req check is done already */
    uint8_t reload;     /* loads and stores: register + 1 whose load from the HvCpu the hot part left out (0: none) */
    uint32_t reload_slot; /* its HvCpu offset: the refill's way back loads it before running the access again */
    uint32_t ask;       /* exits: the hoisted check's B to it, + 1, in the cold part (0: none; see put_hoisted_check) */
    /* HV_SMC_ISLAND (stores): the code-page store island's own store instruction, with the island's
       registers baked in (0: none), and which of its value registers to load from the HvCpu first. */
    uint32_t island;
    uint8_t vreg, vreg2;    /* the island's value registers */
    uint32_t vslot, vslot2; /* their HvCpu slots, + 1 (0: the register holds the value already) */
} Ool;

/* Loads and stores on one base register, close together in a block: the first
   checks the TLB for their whole range. Consecutive accesses can keep the
   checked host address in x6. Other groups keep the page's host addend in
   cpu->gaddend[slot] across intervening instructions; if the whole-range check
   misses, calls a C helper (HV_OP_GROUP) that fills the TLB for the range and
   retries the check; a permanent miss (cross-page, fault, device) leaves to the
   dispatcher at the group's first access, which translates one plain block
   without groups. See plan_groups. */
#define MAX_GROUPS 16
#define GROUP_SLOTS 4
#define GROUP_SPAN 4096   /* bytes one group may cover */
#define GROUP_INSNS 128   /* and instructions (the block limit) */
typedef struct {
    int32_t lo, hi;       /* bytes touched, relative to the base at the first access */
    uint8_t store, base, slot, live, consecutive;
    uint16_t first, last;
} Group;

typedef struct {
    uint32_t hot[MAX_WORDS], cold[MAX_WORDS];
    uint32_t *w;        /* the part being written */
    uint32_t n;         /* its words so far */
    uint32_t other_n;   /* the other part's */
    int in_cold;        /* writing what belongs in the cold part */
    int flat;           /* HV_K2: all in one, in the order written */
    HvTransCacheRel rel[MAX_RELS]; /* a branch in one part to a word in the other */
    uint32_t nrel;
    uint32_t nhot, ncold; /* the finished block's parts in words, ncold with the pool */
    uint64_t pool[MAX_LITS];
    /* What each pool value is, marked where the emitter puts it, so the cache can move exactly the
       values that follow the block's own slide and leave the rest alone. A value's number says
       nothing about that: a guest address can fall inside a host mapping's range, and a constant can
       sit next to a symbol. POD_PC: a guest address computed from the block's PC (ADR/ADRP, a
       literal load's address, an exit's or call's target) -- it moves by the slide the
       block itself moved, because it is what the same instruction computes at the new PC. POD_PC48:
       a compact record whose low 48 bits are a canonical guest address and whose top 16 bits hold
       flags, an op word or refill parameters (an exit site's or xjump's data, a helper record): its
       low 48 bits slide and the top 16 stay as written. POD_FIXED:
       a constant that never moves (a sysreg value, the commpage's offset, the op word of a helper
       info). POD_KEY: hv_exec_key of a target page and its host addend, a TLB tag built for the
       recording boot; after a slide the check it feeds misses and the exit takes its slow path. */
    uint8_t pkind[MAX_LITS];
    uint32_t npool;
    /* Direct-mapped cache of literal pool entries already emitted in this block: identical values
       with the same kind share one entry (and one LDR literal). Stamped by block so it needs no
       clearing; stores the pool index + 1. */
    uint32_t dedup_idx[256], dedup_stamp[256], dedup_tag;
    LitFix fix[MAX_FIXES];
    uint32_t nfix;
    Ool ool[MAX_OOL];
    uint32_t nool;
    HvTransCacheSite site[MAX_OOL]; /* chainable exits: their slot, the B chaining patches, its stub, where to; the hot part's conditional branch to it if chaining may patch that too */
    uint32_t site_tseg[MAX_OOL];   /* the segment an early chain patched into, and its epoch then: an */
    uint32_t site_tepoch[MAX_OOL]; /* eviction of that segment before the commit must undo the patch */
    uint8_t site_tvalid[MAX_OOL];
    int site_direct;    /* the exit just written needs nothing done before its B: no check, no restores */
    uint32_t nsite;
    uint32_t place_seg;
    uint32_t place_gen;        /* the full-flush generation the last placement was made in */
    uint32_t place_epoch;      /* the ring segment's epoch then (0: pinned tier or no ring) */
    uint32_t place_cold_off; /* the last placement's cold part, as a JIT word offset (~0: flat, none) */
    uint32_t pool_at;    /* where the literal pool is, in the cold part */
    uint32_t flags;
    int place_pinned;    /* the last placement went to the pinned tier */
    int unit;            /* emitting for a page unit (HV_UNIT): same-page exits whose target is one of the unit's starts are direct links */
    const uint8_t *unit_map; /* the unit page's block-start map: bit i set for the instruction i of the 16 KB page */
    int slow_mem;
    uint64_t page;       /* guest VA of the 16 KB page the block is in */
    int no_ijc;          /* indirect branches always go to the dispatcher (breakpoints, tests' stop PC) */
    HvMachine *m;
    HvCpu *cpu;          /* the CPU synchronously emitting this block (0 when no CPU did) */
    uint64_t cur_pc;     /* guest PC of the instruction being translated (or whose out-of-line exit is) */
    /* Grouped accesses (Group). */
    Group grp[MAX_GROUPS];
    uint32_t ngrp;
    int8_t gid[HV_MAX_BLOCK_INSNS];     /* the group an instruction is in, or -1 */
    uint8_t grole[HV_MAX_BLOCK_INSNS];  /* 1: its first access, 2: a later one */
    int32_t goff[HV_MAX_BLOCK_INSNS];   /* the access's address minus the base at the group's first */
    uint32_t after[HV_MAX_BLOCK_INSNS]; /* where each instruction's translation ends */
    uint32_t cur_i;
    uint32_t copy_live;                 /* guest x6, x7 or x15 still in its own host register after copied instructions */
    /* The hoisted check's asked path (put_hoisted_check) jumps to the exits' own slow code, which is emitted after
       it: ask_fall/ask_taken are the Bs' offsets + 1 (0: none), and exit_at (+ 1) is where put_branch_exit put the
       slow code of the exit it just emitted, in the cold part when exit_at_cold (the one part when flat). */
    uint32_t ask_fall, ask_taken, exit_at;
    uint8_t exit_at_cold;
    uint32_t mem_live;                  /* copy_live as the load or store being translated found it */
    int nogroup;                        /* translating plain (copies, or the retry when they do not fit) */
    int replaying;                      /* filling this from a cached plan: placement must not record it again */
    int nocache;                        /* a guest address sits in the words with nothing the cache can slide (see put_xjump) */
    int u_live, u_prev;                 /* slot + 1 when x15 holds that group's addend after the last instruction */
    int overflow;
} Emit;

static __thread Emit E; /* each CPU translates on its own thread, outside the translation lock */

/* Whether code placed by the last placement can no longer be published where it is: a full flush
   has reset the region since (the generation moved), or the ring segment it went into has been
   taken back (its epoch moved at the eviction's start and again at a reset) or is being taken
   back now. The async page pass places outside the translation lock; an eviction or full flush
   can begin and even finish before its publish, and a block published into a segment the writer
   is refilling points into another block's middle (the 2026-12-30 field log's crash). */
static int placed_stale(HvMachine *m, uint32_t seg, uint32_t gen, uint32_t epoch) {
    if (gen != (uint32_t)__atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)) return 1;
    if (seg == HV_JIT_PIN_SEG || !m->jit.seg_words) return 0;
    if (seg >= HV_JIT_MAX_SEGS) return 1;
    if (epoch != m->jit.seg_epoch[seg]) return 1;
    if (m->evict_state && seg == m->evict_seg) return 1;
    return 0;
}

/* HV_UNIT: the page unit being translated on this thread (its 512-byte block-start map, or NULL), and the
   links its blocks' placements made, patched once every block of the unit has been placed (hv_translate_unit_links). */
static __thread const uint8_t *unit_map_tls;
#define UNIT_MAX_LINKS 4096u
static __thread struct { uint32_t *word; uint64_t target; uint32_t seg, gen, epoch; } unit_links[UNIT_MAX_LINKS];
static __thread uint32_t n_unit_links;

void hv_translate_unit_context(const uint8_t *map) { unit_map_tls = map; }
static uint32_t hv_translate_unit_links(void) { return n_unit_links; }
static int hv_translate_unit_link_get(HvMachine *m, uint32_t i, uint32_t **word, uint64_t *target) {
    if (i >= n_unit_links) { *word = NULL; *target = 0; return 0; }
    __typeof__(unit_links[0]) *l = &unit_links[i];
    if (placed_stale(m, l->seg, l->gen, l->epoch)) { *word = NULL; *target = 0; return 0; }
    *word = l->word;
    *target = l->target;
    return 1;
}
static void hv_translate_unit_links_clear(void) { n_unit_links = 0; }

/* ---- encodings ---- */

#define STR_X(t, n, off) (0xf9000000u | ((uint32_t)(off) / 8) << 10 | (n) << 5 | (t))
#define LDR_X(t, n, off) (0xf9400000u | ((uint32_t)(off) / 8) << 10 | (n) << 5 | (t))
#define STP_X(t1, t2, n, off) (0xa9000000u | ((((uint32_t)(off) / 8) & 0x7f) << 15) | (t2) << 10 | (n) << 5 | (t1))
#define LDP_X(t1, t2, n, off) (0xa9400000u | ((((uint32_t)(off) / 8) & 0x7f) << 15) | (t2) << 10 | (n) << 5 | (t1))
#define BR_X(n) (0xd61f0000u | (n) << 5)
#define BLR_X(n) (0xd63f0000u | (n) << 5)
#define SBFM_X(d, n, immr, imms) (0x93400000u | (immr) << 16 | (imms) << 10 | (n) << 5 | (d))
#define UBFM_X(d, n, immr, imms) (0xd3400000u | (immr) << 16 | (imms) << 10 | (n) << 5 | (d))
#define BFM_X(d, n, immr, imms) (0xb3400000u | (immr) << 16 | (imms) << 10 | (n) << 5 | (d))
#define B_OP 0x14000000u
#define MOV_X(d, m) (0xaa0003e0u | (m) << 16 | (d))
#define ADD_SP_TO(d) (0x910003e0u | (d)) /* add xd, sp, #0: what mov from SP is (an ORR would read XZR) */
#define ADD_LSL(d, n, m, sh) (0x8b000000u | (m) << 16 | (sh) << 10 | (n) << 5 | (d))
#define SUB_X(d, n, m) (0xcb000000u | (m) << 16 | (n) << 5 | (d))
#define ADD_EXT(d, n, m, opt, sh) (0x8b200000u | (m) << 16 | (opt) << 13 | (sh) << 10 | (n) << 5 | (d))
/* cmp xn, xm; ands xzr, xn, xm: the flag-setting subtract and AND to XZR. */
#define CMP_X(n, m) (0xeb000000u | (m) << 16 | (n) << 5 | 31)
#define ANDS_XZR(n, m) (0xea000000u | (m) << 16 | (n) << 5 | 31)
/* lsr by a register (the folded SMC mask test: the mask shifted by g0). */
#define LSRV_X(d, n, m) (0x9ac02400u | (m) << 16 | (n) << 5 | (d))
/* b.ne; tbnz xt, #bit (bit < 32 reads the register's low half, which is what an in-page offset needs). */
#define BNE_X(off) (0x54000001u | (uint32_t)((off) & 0x7ffff) << 5)
#define TBNZ_X(t, bit, off) (0x37000000u | (uint32_t)((bit) & 31) << 19 | (uint32_t)((off) & 0x3fff) << 5 | (t))
/* mrs/msr nzcv: the island's CMP/ANDS set the host flags, which are the guest's, so it saves them
   in the HvCpu's nzcv slot on entry and restores them before it leaves, either way. */
#define MRS_NZCV(t) (0xd53b4200u | (t))
#define MSR_NZCV(t) (0xd51b4200u | (t))
/* ldar xt, [xn]: the island's SMC pair loads, acquire as hv_code_written's SEQ_CST loads. */
#define LDAR_X(t, n) (0xc8dffc00u | (n) << 5 | (t))

static void put(Emit *e, uint32_t w);

/* T = address of the TLB entry for the page of the address in register va, for table `table`
   (0 EL0, 1 EL1, 2 EL1 with PAN), in the layout in force (hv_tlb_tmajor, cpu.h). Returns the
   offset to add to T for a load of the entry's fields: 0 in table-major, where T already
   holds the table's base (HV_CPU_TLB is 4 KB aligned, so its offset and the table's are one
   ADD #imm, LSL #12), and table * 32 in the old slot-major layout, where the entry is in the
   slot's 128-byte block. The translated load uses LDP to fetch the tag and addend together. */
static uint32_t put_tlb_slot(Emit *e, int T, int va, int table) {
    put(e, UBFM_X(T, va, HV_TLB_PAGE_BITS, HV_TLB_PAGE_BITS + HV_TLB_BITS - 1));
    if (hv_tlb_tmajor) {
        put(e, ADD_LSL(T, 28, T, 5));
        uint32_t off = HV_CPU_TLB + (uint32_t)table * (HV_TLB_SIZE * (uint32_t)sizeof(HvTlbEntry));
        put(e, 0x91400000u | (off >> 12) << 10 | (uint32_t)T << 5 | (uint32_t)T); /* add T, T, #off, lsl #12 */
        return 0;
    }
    put(e, ADD_LSL(T, 28, T, 7));
    put(e, 0x91400000u | (HV_CPU_TLB >> 12) << 10 | (uint32_t)T << 5 | (uint32_t)T); /* add T, T, #HV_CPU_TLB, lsl #12 */
    return (uint32_t)table * HV_CPU_TLB_EL;
}
#define CBNZ_X(t) (0xb5000000u | (t))
#define CBZ_X(t) (0xb4000000u | (t))

/* T = &pc_state->tlb_smc[hv_tlb_code(slot, table)] for the page of the address in register va,
   with the array's base in register base. Same layout split as put_tlb_slot. */
static void put_smc_slot(Emit *e, int T, int base, int va, int table) {
    put(e, UBFM_X(T, va, HV_TLB_PAGE_BITS, HV_TLB_PAGE_BITS + HV_TLB_BITS - 1));
    if (hv_tlb_tmajor) {
        put(e, ADD_LSL(T, 31, T, 3)); /* slot * 8 */
        put(e, ADD_LSL(T, base, T, 0));
        put(e, 0x91400000u | (uint32_t)(table * 0x80000) >> 12 << 10 | (uint32_t)T << 5 | (uint32_t)T); /* add T, T, #table*0x80000, lsl #12 */
    } else {
        put(e, ADD_LSL(T, 31, T, 5)); /* slot * 32 (hv_tlb_code's slot << 2 | table) */
        put(e, ADD_LSL(T, base, T, 0));
        put(e, 0x91000000u | (uint32_t)(table * 8) << 10 | (uint32_t)T << 5 | (uint32_t)T);
    }
}

static void patch_branch(uint32_t *w, int64_t off);

static inline int64_t sext(uint64_t v, int bits) {
    return (int64_t)(v << (64 - bits)) >> (64 - bits);
}

static void put(Emit *e, uint32_t w) {
    if (e->n < MAX_WORDS) e->w[e->n] = w;
    e->n++;
}

/* Write the cold part for a while. */
static void cold_on(Emit *e) {
    e->in_cold = 1;
    if (e->flat) return;
    uint32_t n = e->n;
    e->n = e->other_n, e->other_n = n;
    e->w = e->cold;
}

static void cold_off(Emit *e) {
    e->in_cold = 0;
    if (e->flat) return;
    uint32_t n = e->n;
    e->n = e->other_n, e->other_n = n;
    e->w = e->hot;
}

/* The branch at `at` in one part goes to `target` in that part or the other. */
static void plink(Emit *e, uint32_t at, int from_cold, uint32_t target, int to_cold) {
    if (e->flat || from_cold == to_cold) {
        uint32_t *w = e->flat || !from_cold ? e->hot : e->cold;
        patch_branch(&w[at], (int64_t)target - at);
        return;
    }
    if (e->nrel < MAX_RELS) {
        e->rel[e->nrel].at = at, e->rel[e->nrel].target = target, e->rel[e->nrel].from_cold = (uint8_t)from_cold;
        e->nrel++;
    } else {
        e->overflow = 1;
    }
}

/* To the next word to be written. */
static void link_here(Emit *e, uint32_t at, int from_cold) {
    plink(e, at, from_cold, e->n, e->in_cold);
}

/* xR = value with MOVZ or MOVN and then MOVKs, if that takes at most max instructions. */
static int put_mov_imm(Emit *e, int reg, uint64_t value, int max) {
    int zeros = 0, ones = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t h = (uint16_t)(value >> 16 * i);
        zeros += h == 0, ones += h == 0xffff;
    }
    int inverted = ones > zeros; /* kernel addresses: start from all ones */
    int n = 4 - (inverted ? ones : zeros);
    if ((n ? n : 1) > max) return 0;
    uint16_t skip = inverted ? 0xffff : 0;
    int first = 1;
    for (uint32_t i = 0; i < 4; i++) {
        uint16_t h = (uint16_t)(value >> 16 * i);
        if (h == skip) continue;
        if (first) put(e, (inverted ? 0x92800000u : 0xd2800000u) | i << 21 | (uint32_t)(inverted ? (uint16_t)~h : h) << 5 | (uint32_t)reg);
        else put(e, 0xf2800000u | i << 21 | (uint32_t)h << 5 | (uint32_t)reg); /* movk */
        first = 0;
    }
    if (first) put(e, (inverted ? 0x92800000u : 0xd2800000u) | (uint32_t)reg); /* 0 or all ones */
    return 1;
}

/* ldr xR, =value. The pool sits after the cold code, so a hot block's literal is a load from a line the data
   cache rarely holds (5% of translated-code samples on the Mac): values that take at most three MOVZ/MOVN/MOVK
   (nearly all addresses, user and kernel) can be built in the register instead, in as many words: HV_MOVIMM=1
   (off: no measured gain on the Mac mix, 2026-11-08; on the lab desktop's benchmark, 2026-11-30, 20-70% slower, one
   JavaScriptCore run 11x). */
enum { POD_FIXED = 0, POD_PC, POD_KEY, POD_PC48, POD_HELPER, POD_DESC, POD_DESC_PATCH };

/* A literal use of a pool entry, for the fix-up pass to patch into the pool. Counted on its own:
   dedup shares a pool entry between several LDRs, so the fixes no longer share the pool's bound. */
static void add_fix(Emit *e, uint32_t at, uint32_t kind, uint32_t idx, uint8_t cold) {
    if (e->nfix < MAX_FIXES) e->fix[e->nfix++] = (LitFix){at, kind, idx, cold};
    else e->overflow = 1; /* unreachable with HV_MAX_BLOCK_INSNS blocks; fails the block rather than overrun the buffer */
}

/* Whether a guest address survives the compact 48-bit records (slot_target, PC48 pool words)
   unchanged. The exit paths test targets with this before handing one to a 48-bit field. */
static int fits48(uint64_t v) {
    return (uint64_t)((int64_t)(v << 16) >> 16) == v;
}

static void put_lit_kind(Emit *e, int reg, uint64_t value, uint8_t kind) {
    if (hv_knob[HV_K_MOVIMM] && put_mov_imm(e, reg, value, 3)) return;
    /* A constant that never moves and fits one MOVZ/MOVN is one word inline where the pool would
       cost its entry (two words) plus an LDR: smaller, and safe to record (POD_FIXED never
       slides). Only POD_FIXED: a PC-built address or a host pointer must stay in the pool for the
       cache to move it. */
    if (kind == POD_FIXED && put_mov_imm(e, reg, value, 1)) return;
    if (e->npool >= MAX_LITS) { /* pool full: build the constant in the register (and the block is not cached: nothing to slide) */
        put_mov_imm(e, reg, value, 4);
        e->nocache = 1;
        return;
    }
    uint32_t h = (uint32_t)(value ^ (value >> 32) ^ (uint32_t)kind * 0x9e3779b9u) & 255u;
    uint32_t i;
    if (e->dedup_stamp[h] == e->dedup_tag && e->dedup_idx[h]) {
        i = e->dedup_idx[h] - 1u;
        if (e->pool[i] == value && e->pkind[i] == kind) {
            add_fix(e, e->n, FIX_LDR, i, (uint8_t)(e->in_cold && !e->flat));
            put(e, 0x58000000u | reg);
            return;
        }
    }
    i = e->npool++;
    e->pool[i] = value;
    e->pkind[i] = kind;
    add_fix(e, e->n, FIX_LDR, i, (uint8_t)(e->in_cold && !e->flat));
    e->dedup_idx[h] = i + 1u;
    e->dedup_stamp[h] = e->dedup_tag;
    put(e, 0x58000000u | reg);
}

/* A guest address computed from this block's PC (a branch target, an exit's PC, the address a
   PC-relative instruction builds): the value the same instruction yields at whatever PC the block
   is placed at. The cache moves it by the block's slide on replay. */
static void put_lit(Emit *e, int reg, uint64_t value) { put_lit_kind(e, reg, value, POD_PC); }

/* A constant: a sysreg value, the commpage offset, an op word. It does not move. */
static void put_lit_fixed(Emit *e, int reg, uint64_t value) { put_lit_kind(e, reg, value, POD_FIXED); }

/* The exec TLB key of a target page and its host addend: built for the recording boot's mapping and
   TLB slot, and not an address that slides. It stays as written on replay; the check it feeds then
   misses and takes its slow exit path, which is correct at any slide. */
static void put_lit_key(Emit *e, int reg, uint64_t value) { put_lit_kind(e, reg, value, POD_KEY); }

/* adr xR, <pool entry> */

static void put_ool(Emit *e, Ool o) {
    o.at = e->n - 1; /* the branch just emitted */
    o.site = e->cur_pc;
    o.ask = e->ask_taken; /* the hoisted check's B to this exit, if it is that one (put_hoisted_check) */
    e->ask_taken = 0;
    e->ool[e->nool++] = o;
}

/* Guest x0/x1 are saved, x0 = target = cpu->pc. Jumps to the target block
   through the indirect-branch cache for this block's flags if it is there and
   nobody asked the CPU to leave, else leaves for the dispatcher (which fills
   the cache). A hit reloads guest x0 and x1, which the hash used as scratch,
   and enters the block directly: no block has a prologue. Tags are VA ^ salt;
   the salt changes when mappings or code do. */
/* Jump to the guest VA in host x15 through the indirect-branch cache for this
   block's flags. Guest x0/x1 stay in their registers on the hit path, and
   nothing is stored: the target block just runs. A miss (or exit_req) saves
   x0/x1 and pc and leaves for the dispatcher, which fills the cache. */
/* A per-site one-word value in the literal pool for the shared indirect-branch thunk: low 48 bits
   the guest PC (canonical guests fit in 48 bits), bits 48..53 the block's flags. The thunk shifts
   the flags out and sign-extends the PC; the word is POD_PC48 so replay slides only the low 48. */
static uint32_t put_site_data(Emit *e, uint32_t flags, uint64_t cur_pc) {
    uint32_t info = e->npool;
    e->pool[info] = (cur_pc & 0xffffffffffffull) | (uint64_t)(flags & 0x3f) << 48;
    e->pkind[info] = POD_PC48;
    e->npool++;
    return info;
}

/* adr reg, <pool entry info> */
static void put_adr_pool(Emit *e, int reg, uint32_t info) {
    add_fix(e, e->n, FIX_ADR, info, (uint8_t)(e->in_cold && !e->flat));
    put(e, 0x10000000u | (uint32_t)(reg & 31));
}

/* A branch at `at` in the part being written goes to a shared loader at word offset `target`
   in its chunk's trampoline block (chunk_tramp). Placement patches the relative branch once
   it knows which chunk the block landed in; the loader keeps every register the call site
   left live and only reads the thunk's host address from the HvCpu. */
static void add_tramp_rel(Emit *e, uint32_t at, uint32_t target) {
    if (e->nrel >= MAX_RELS) {
        e->overflow = 1;
        return;
    }
    int cold = !e->flat && e->in_cold;
    e->rel[e->nrel++] = (HvTransCacheRel){.at = at, .target = target,
                                          .from_cold = (uint8_t)(cold ? REL_TRAMP_COLD : REL_TRAMP_HOT)};
}

static void put_ijc_jump_reg(Emit *e, int check, int src) {
    if (e->no_ijc) {
        put(e, STP_X(0, 1, 28, 0));
        put(e, MOV_X(0, src));
        put(e, STR_X(0, 28, HV_CPU_PC));
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_EXIT);
        return;
    }
    uint32_t info = put_site_data(e, e->flags, e->cur_pc);
    if ((hv_knob[HV_K_OUTLINE] & OUT_IJC)) {
        /* The whole lookup (exit_req test, way 0 and the rest) is the shared hv_ijc0_thunk: the
           block carries the target in x15, the site word's address in x7 and one B. */
        if (src != 15) put(e, MOV_X(15, src));
        put_adr_pool(e, 7, info);
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_IJC0);
        (void)check; /* the shared thunk tests exit_req itself */
        return;
    }
    int p0 = e->in_cold;
    uint32_t to_exit = 0;
    if (check) {
        put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6); /* ldr w6, [x28, #exit_req] */
        to_exit = e->n;
        put(e, 0x35000000u | 6);                            /* cbnz w6, exit (src still the VA) */
    }
    /* The tag, VA ^ salt, also picks the set (hv_ijc_index), so each address
       space's copy of shared library code gets its own slots. */
    uint32_t salt = HV_CPU_IJC_SALT + 8 * (e->flags & HV_BLOCK_EL1);
    put(e, LDR_X(6, 28, salt));
    put(e, 0xca000000u | 6 << 16 | (uint32_t)src << 5 | 15); /* eor x15, src, x6: the tag */
    put(e, 0xca400000u | 15 << 16 | 16 << 10 | 15 << 5 | 7); /* eor x7, x15, x15, lsr #16 */
    put(e, 0xca400000u | 15 << 16 | 46 << 10 | 7 << 5 | 7);  /* eor x7, x7, x15, lsr #46 */
    put(e, UBFM_X(7, 7, 2, 2 + HV_IJC_SET_BITS - 1));       /* ubfx x7, x7, #2, #set bits: the set */
    put(e, LDR_X(6, 28, HV_CPU_IJC_TAB + 8 * (e->flags & (HV_IJC_TABLES - 1))));
    put(e, ADD_LSL(6, 6, 7, HV_IJC_SET_SHIFT));
    put(e, LDP_X(7, 6, 6, 0));                              /* way 0: x7 = tag, x6 = target in one load */
    put(e, 0xca000000u | 15 << 16 | 7 << 5 | 7);            /* eor x7, x7, x15 */
    uint32_t to_way1 = e->n;
    put(e, CBNZ_X(7));
    put(e, BR_X(6));                                        /* hit: x0, x1 are the guest's */
    if (!p0) cold_on(e);
    link_here(e, to_way1, p0);
    /* Cache miss: way 0's load overwrote the set pointer in x6, so recompute it from the
       tag in x15; the shared thunk checks ways 1..7, resolves or exits, and saves guest
       x30 first. x7 is free. */
    put(e, 0xca400000u | 15 << 16 | 16 << 10 | 15 << 5 | 7); /* eor x7, x15, x15, lsr #16 */
    put(e, 0xca400000u | 15 << 16 | 46 << 10 | 7 << 5 | 7);  /* eor x7, x7, x15, lsr #46 */
    put(e, UBFM_X(7, 7, 2, 2 + HV_IJC_SET_BITS - 1));
    put(e, LDR_X(6, 28, HV_CPU_IJC_TAB + 8 * (e->flags & (HV_IJC_TABLES - 1))));
    put(e, ADD_LSL(6, 6, 7, HV_IJC_SET_SHIFT));
    put(e, STR_X(30, 28, HV_CPU_X(30)));
    put_adr_pool(e, 30, info);
    {
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_IJC_MISS);
    }
    if (check) {
        /* exit_req seen before the lookup: leave at the target VA in x15, in mode 1. */
        link_here(e, to_exit, p0);
        if (src != 15) put(e, MOV_X(15, src));
        put_adr_pool(e, 7, info);
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_IJC_EXIT);
    }
    if (!p0) cold_off(e);
}

static void put_ijc_jump(Emit *e, int check) { put_ijc_jump_reg(e, check, 15); }

/* A direct branch to another page through hv_xjump_thunk (the cache lookup in
   one shared copy): a BR, so the CPU's own stack of return addresses gets nothing it
   would use on the guest's next return. check: test exit_req first. */
static void put_xjump(Emit *e, uint64_t target, int check) {
    if (e->no_ijc) {
        put_lit(e, 15, target);
        put_ijc_jump(e, 1);
        return;
    }
    if (!fits48(target)) { /* the packed site word keeps 48 bits of the target: leave 64 bits for this one */
        put_lit(e, 15, target);
        put_ijc_jump(e, check);
        return;
    }
    uint64_t data = (target & 0xffffffffffffull) | (uint64_t)(e->flags & 0x3f) << 48 | (uint64_t)(check != 0) << 54;
    if (e->npool + 1 <= MAX_LITS && e->nfix < MAX_FIXES) {
        /* The site's packed word goes in the literal pool, with the cold code: the thunk only reads
           it, so the hot part keeps just the three instructions. */
        uint32_t info = e->npool;
        e->pool[info] = data;
        e->pkind[info] = POD_PC48;
        e->npool++;
        add_fix(e, e->n, FIX_ADR, info, (uint8_t)(e->in_cold && !e->flat));
        put(e, 0x10000007u);             /* adr x7, data */
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_XJUMP);
        return;
    }
    if (!(e->n & 1)) put(e, 0xd503201f); /* nop: the data after the br starts 8-byte aligned */
    put(e, 0x10000007u | 3u << 5);       /* adr x7, data */
    {
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_XJUMP);
    }
    put(e, (uint32_t)data);
    put(e, (uint32_t)(data >> 32));
    /* The target sits in the words, with no pool entry or site the cache could slide: such a block
       is not recorded rather than replayed from another boot with this boot's targets around it. */
    e->nocache = 1;
}

/* Leave the block with pc = target. */
static void put_exit(Emit *e, uint64_t target) {
    put(e, STP_X(0, 1, 28, 0));
    if ((hv_knob[HV_K_OUTLINE] & OUT_EXIT) && fits48(target)) {
        /* The PC is a site word the shared exit loader stores before it takes the exit routine. */
        uint32_t info = put_site_data(e, 0, target);
        put_adr_pool(e, 7, info);
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_EXIT_PC);
        return;
    }
    put_lit(e, 0, target);
    put(e, STR_X(0, 28, HV_CPU_PC));
    uint32_t at = e->n;
    put(e, B_OP);
    add_tramp_rel(e, at, TRAMP_EXIT);
}

/* A direct branch to target. Within the block's own 16 KB page the exit is
   chainable: it jumps to the block whose entry the dispatcher stored in this
   exit's slot (plain data, so chaining never rewrites code), as long as nobody
   has asked the CPU to leave. The hit path touches only the free scratch
   registers, so guest x0/x1 stay live and the target needs no prologue. An
   empty slot leaves with its address in last_stub so the dispatcher can fill
   it. A same-page target always has the same physical mapping as this block,
   so the chain stays correct across page-table changes. Other pages go through
   the indirect-branch cache. */
/* plain: an ordinary branch, not an exit that synchronises (ISB, a system
   register write, an interrupt let through). One going forward (to a higher
   address than the branch) skips the exit_req check: blocks only run forward
   that way, so any loop of chained blocks still has a checked edge, and a CPU
   asked to leave reaches one soon. */
static int check_exits_always(void) {
    static int v = -1; /* HV_EXIT_CHECKS: check on every exit (debugging) */
    if (v < 0) v = getenv("HV_EXIT_CHECKS") != NULL;
    return v;
}

/* A direct branch to another page can chain too, if a check that the target
   page is still mapped where it was comes first: its TLB entry (the slot is
   known now, as the VA is) must allow fetching and hold the host addend the
   page had when this block was translated. The block the dispatcher chains
   it to must be in that physical page (chain() in dispatch.c). The addend is
   looked up now, in the translating CPU's page tables; 0 if it cannot be.
   Put_branch_exit gives it to the emitted check, and placement gives it to the
   slot again for a plan replayed from the cache, whose sites hold no addend of
   their own (and whose slot was some other exit's). */
static uint64_t cross_addend(HvMachine *m, uint32_t flags, uint64_t target) {
    static int off = -1; /* HV_NO_XCHAIN: exits to other pages always look the target up */
    if (off < 0) off = getenv("HV_NO_XCHAIN") != NULL;
    HvCpu *cpu = hv_self;
    if (off || !cpu || !m->chain) return 0;
    /* This CPU's TLB first: an entry there is the mapping now. */
    int table = !(flags & HV_BLOCK_EL1) ? 0 : (flags & HV_BLOCK_PAN) ? 2 : 1;
    const HvTlbEntry *te = hv_tlb_ent(cpu, (target >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    uint64_t tpage = target & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    if (te->exec_tag == hv_exec_key(tpage, te->addend)) return (uint64_t)te->addend;
    HvWalk w;
    hv_mmu_walk(cpu, target, HV_ACC_EXEC, (flags & HV_BLOCK_EL1) ? 1 : 0, &w);
    if (w.fsc || w.block_size < (1ull << HV_TLB_PAGE_BITS)) return 0;
    uint64_t page_pa = w.pa & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    HvRam *ram = hv_ram_lookup(m, page_pa);
    if (!ram || page_pa + (1ull << HV_TLB_PAGE_BITS) - ram->pa > ram->size) return 0;
    return (uint64_t)(uintptr_t)(ram->host + (page_pa - ram->pa)) - (target & ~((1ull << HV_TLB_PAGE_BITS) - 1));
}

static int use_xjump(void) {
    static int v = -1; /* HV_INLINE_XJUMP: each direct branch to another page has its own cache lookup */
    if (v < 0) v = getenv("HV_INLINE_XJUMP") == NULL;
    return v;
}

/* One exit slot, from the ones the last eviction freed or a new one. ~0u when there are none, which
   means the exit is written without chaining. Translations run in parallel: freed slots are bits in
   m->free_bits, claimed with an atomic clear of the bit (nslot_free is the hint that there are any);
   new slots are handed out by an atomic bump of nslots. A long run with no eviction or flush cannot
   take the counters round past 2^32 and hand out a slot in use. */
static uint32_t slot_take(HvMachine *m) {
    if (__atomic_load_n(&m->nslot_free, __ATOMIC_ACQUIRE) > 0) {
        uint32_t words = m->free_words;
        uint32_t hint = __atomic_load_n(&m->slot_free_hint, __ATOMIC_RELAXED);
        for (uint32_t k = 0; k < words; k++) {
            uint32_t w = (hint + k) % words;
            uint64_t bits = __atomic_load_n(&m->free_bits[w], __ATOMIC_ACQUIRE);
            while (bits) {
                uint32_t b = (uint32_t)__builtin_ctzll(bits);
                uint64_t expect = bits;
                if (__atomic_compare_exchange_n(&m->free_bits[w], &expect, bits & ~(UINT64_C(1) << b), 1,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                    uint32_t idx = w * 64 + b;
                    if (idx >= m->max_slots) { /* cannot happen: bits are set only below max_slots */
                        bits = expect & ~(UINT64_C(1) << b);
                        continue;
                    }
                    __atomic_store_n(&m->slot_free_hint, w, __ATOMIC_RELAXED);
                    __atomic_fetch_sub(&m->nslot_free, 1, __ATOMIC_RELAXED);
                    return idx;
                }
                bits = expect;
            }
            if (__atomic_load_n(&m->nslot_free, __ATOMIC_RELAXED) == 0) break;
        }
    }
    if (__atomic_load_n(&m->nslots, __ATOMIC_RELAXED) < m->max_slots) {
        uint32_t slot = __atomic_fetch_add(&m->nslots, 1, __ATOMIC_RELAXED);
        return slot < m->max_slots ? slot : ~0u;
    }
    return ~0u;
}

static void put_exit_to(Emit *e, uint64_t va); /* to the dispatcher at va, guest x0/x1 kept (defined below) */

static void put_branch_exit(Emit *e, uint64_t target, int plain) {
    /* plain 2: the exit of a conditional branch whose hot part hoisted the exit_req test (put_hoisted_check).
       The hoisted test is skipped only on the *hot* side; the same slow code is what the hoisted check's asked
       path (cold) jumps to when a request *is* pending, so this exit must still test exit_req itself -- a
       chained exit with no test would take the guest's branch into the target block and go on running, which is
       the state a request (an interrupt, a stop-the-world flush) exists to end. So only a plain 1 exits the test
       here; a hoisted exit is emitted as if it were an ordinary one. */
    int check = !(plain == 1 && (target > e->cur_pc) && !check_exits_always());
    int p0 = e->in_cold;
    e->site_direct = 0;
    uint32_t slot_index = ~0u;
    int same_page = (target & ~((1ull << HV_TLB_PAGE_BITS) - 1)) == e->page;
    uint64_t xa = same_page ? 0 : cross_addend(e->m, e->flags, target);
    /* A page unit (HV_UNIT): a same-page exit whose target is one of the unit's block starts is a unit link --
       a direct B patched once the unit's blocks are placed, with a cold fallback that exits at the target (the
       code the emitted words carry, so a plan replayed outside a unit still runs). No slot, no stub. */
    int unit_link = 0;
    if (e->unit && same_page && e->unit_map && fits48(target) && e->nsite < MAX_OOL &&
        target != e->m->stop_pc && target != e->m->stop_pc2) {
        uint32_t oi = (uint32_t)((target & ((1ull << HV_TLB_PAGE_BITS) - 1)) >> 2);
        unit_link = (e->unit_map[oi >> 3] >> (oi & 7)) & 1;
    }
    if (unit_link) {
        uint32_t to_exit = ~0u;
        if (check) {
            put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 15); /* ldr w15, [x28, #exit_req] */
            to_exit = e->n;
            put(e, 0x35000000u | 15);                                         /* cbnz w15, slow */
        }
        uint32_t site_at = e->n;
        put(e, B_OP); /* the link word: placement's linker patches it to the target block; until then it goes to the fallback */
        int was_cold = e->in_cold;
        if (!was_cold) cold_on(e);
        link_here(e, site_at, was_cold);
        if (check) link_here(e, to_exit, was_cold);
        /* The fallback runs every time a link is left unpatched (its target block is in another
           JIT segment, or the linker did not reach it). Exiting straight to the dispatcher here
           put every execution of such a branch through the dispatcher and refilled the branch
           cache with a target that was already cached (the 2027-01-02 default-knobs log: 3.8M
           entries/s at boot, 95-98% `cached target`, `chain fill` 0%). Look the target up in the
           indirect-branch cache instead, as a slot-less branch does: a hit enters the block
           directly and only a real miss reaches the dispatcher. */
        put_xjump(e, target, 1);
        if (!was_cold) cold_off(e);
        if (e->nsite < MAX_OOL) {
            HvTransCacheSite *s = &e->site[e->nsite++];
            memset(s, 0, sizeof *s);
            s->slot = HV_TC_SITE_UNIT;
            s->flags = (uint8_t)e->flags;
            s->target = target;
            s->at = (uint16_t)site_at;
            s->cold = (uint8_t)(was_cold && !e->flat);
            e->site_direct = 0;
        }
        return;
    }
    /* Only an exit the block keeps a site for (nsite) gets a slot: placing records where its code is, which is how
       an eviction knows the slot is free again once that code is gone. */
    if ((same_page || xa) && e->nsite < MAX_OOL && fits48(target)) slot_index = slot_take(e->m); /* else out of slots until an eviction or flush, or not a canonical-48 VA (slot_target keeps 48 bits): no chaining */
    if (slot_index == ~0u) {
        /* Another page may be remapped under us, so look it up by VA instead of chaining. */
        e->exit_at = e->n + 1; /* where an asked exit jumps (see put_hoisted_check) */
        e->exit_at_cold = (uint8_t)(e->in_cold && !e->flat);
        /* Test exit_req here as well, whatever `check` was: a hoisted branch's asked path
           (put_hoisted_check) jumps to this code, and a slot-less forward exit has no chained stub
           whose thunk would test it. */
        if (!same_page && use_xjump()) put_xjump(e, target, 1);
        else {
            put_lit(e, 15, target);
            put_ijc_jump(e, 1);
        }
        return;
    }
    uint32_t *slot = &e->m->slots[slot_index];
    *slot = 0;
    hv_slot_target_set(e->m, slot_index, target);
    e->m->slot_site[slot_index] = 0; /* until placed: what it held is a dropped block's */
    e->m->slot_stub[slot_index] = 0;
    e->m->slot_cond[slot_index] = 0;
    e->m->slot_xa[slot_index] = xa;
    e->m->slot_xpa[slot_index] = 0;
    e->m->slot_xnext[slot_index] = 0;
    e->m->slot_xprev[slot_index] = 0;
    e->m->slot_tseg[slot_index] = 0;
    uint32_t to_exit = ~0u;
    if (check) {
        put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 15); /* ldr w15, [x28, #exit_req] */
        to_exit = e->n;
        put(e, 0x35000000u | 15);                                         /* cbnz w15, slow (patched below) */
    }
    uint32_t to_miss = ~0u;
    if (xa) {
        /* The target page's fetch tag: its VA and addend, against what they were. */
        int table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
        uint32_t code = hv_tlb_code((uint32_t)(target >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
        uint32_t off = HV_CPU_TLB + code * (uint32_t)sizeof(HvTlbEntry) + (uint32_t)offsetof(HvTlbEntry, exec_tag);
        if (hv_tlb_tmajor) {
            put(e, 0x91400000u | (off >> 12) << 10 | 28 << 5 | 7); /* add x7, x28, #off >> 12, lsl #12 */
            put(e, LDR_X(7, 7, off & 0xfff));
        } else {
            /* Slot-major's last 4 KB lies at 0x1000000 from x28, past one ADD's 16 MB reach: the
               table base and the rest go in two. */
            uint32_t rel = code * (uint32_t)sizeof(HvTlbEntry) + (uint32_t)offsetof(HvTlbEntry, exec_tag);
            put(e, 0x91400000u | (HV_CPU_TLB >> 12) << 10 | 28 << 5 | 7);
            put(e, 0x91400000u | (rel >> 12) << 10 | 7 << 5 | 7);
            put(e, LDR_X(7, 7, rel & 0xfff));
        }
        put_lit_key(e, 15, hv_exec_key(target & ~((1ull << HV_TLB_PAGE_BITS) - 1), (int64_t)xa));
        put(e, 0xca000000u | 15 << 16 | 7 << 5 | 7);            /* eor x7, x7, x15 */
        to_miss = e->n;
        put(e, CBNZ_X(7));                                      /* not mapped so now: the branch cache */
    }
    /* Chaining rewrites this B to go straight to the target block (one aligned
       B may be rewritten while other CPUs run it); until then, or when the
       target is out of B's range, it goes to the stub, into hv_chain_thunk. */
    uint32_t site_at = e->n;
    put(e, B_OP | 1);
    if (!p0) cold_on(e);
    link_here(e, site_at, p0);
    /* Where an asked exit jumps to (put_hoisted_check): the stub's first instruction, which checks exit_req. */
    e->exit_at = e->n + 1;
    e->exit_at_cold = (uint8_t)(e->in_cold && !e->flat);
    if (e->nsite < MAX_OOL) {
        e->site[e->nsite].slot = slot_index;
        e->site[e->nsite].flags = e->flags;
        e->site[e->nsite].target = target;
        e->site[e->nsite].at = site_at;
        e->site[e->nsite].cold = (uint8_t)(p0 && !e->flat);
        e->site[e->nsite].stub = e->n;
        e->site[e->nsite].has_cond = 0;
        e->site[e->nsite].patched = 0;
        e->site[e->nsite++].stub_cold = (uint8_t)(e->in_cold && !e->flat);
        e->site_direct = !check && !xa;
    }
    if (check) link_here(e, to_exit, p0);
    /* The stub saves guest x30 and calls the chunk's shared trampoline; the slot number word
       follows the bl and placement writes it there (a slot number means nothing in a cached plan:
       replay hands the exit a new one). The stub is three words and carries no host or guest
       address; the trampoline gets the slot number into x7 and selects one of the chain thunk's
       entries from its low bits, so different exits get different indirect host branches. */
    put(e, STR_X(30, 28, HV_CPU_X(30)));
    put(e, 0x94000000u); /* bl <chunk trampoline>: patched by placement */
    put(e, 0);           /* slot number: written by placement */
    if (xa) {
        link_here(e, to_miss, p0);
        if (use_xjump()) put_xjump(e, target, 0); /* exit_req was checked above if it had to be */
        else {
            put_lit(e, 15, target);
            put_ijc_jump(e, 0);
        }
    }
    if (!p0) cold_off(e);
}

/* Call hv_helper(cpu, info) and continue unless it leaves. */
/* Call hv_helper: guest x30 saved, a blr to hv_helper_thunk with x6 = its packed helper record,
   then the guest instruction word inline (x30 points at it on entry; x0 reloaded on return and
   the block resumes after it). Host x6 and x15 are clobbered. */
static void put_helper(Emit *e, uint64_t pc, uint32_t insn, uint32_t op);

/* A memory slow path whose thunk may refill the TLB and resume at `retry`:
   the record's refill flag and fields carry hv_tlb_refill's flags (bits 52..57) and how far
   back retry is from the instruction word after the blr (bits 58..62, in words). */
static void put_helper_refill(Emit *e, uint64_t pc, uint32_t insn, uint32_t rflags, uint32_t retry) {
    put_helper(e, pc, insn, HV_OP_MEM);
    uint32_t resume = e->n - 1; /* the inline instruction word, where x30 points after the blr */
    uint32_t back = resume - retry;
    if (back && back < (1u << 5) && rflags < (1u << 6))
        e->pool[e->npool - 1] |= UINT64_C(1) << 63 | (uint64_t)rflags << 52 | (uint64_t)back << 58;
}

/* The return address is where it goes back to, so the thunk's RET goes where the CPU expects
   and leaves its stack of return addresses as it was. The helper record is one compact pool word
   (low 48 bits: pc, bits 48..51: op); the instruction word follows the blr inline. */
static void put_helper(Emit *e, uint64_t pc, uint32_t insn, uint32_t op) {
    uint32_t info = e->npool;
    e->pool[info] = (pc & 0xffffffffffffull) | (uint64_t)(op & 0xf) << 48;
    e->pkind[info] = POD_HELPER;
    e->npool++;
    put(e, STR_X(30, 28, HV_CPU_X(30)));
    add_fix(e, e->n, FIX_ADR, info, (uint8_t)(e->in_cold && !e->flat));
    put(e, 0x10000006u); /* adr x6, info */
    {
        uint32_t at = e->n;
        put(e, 0x94000000u); /* bl chunk helper loader: patched by placement */
        add_tramp_rel(e, at, TRAMP_HELPER);
    }
    put(e, insn);        /* the instruction word, read through x30 and skipped on return */
}

/* d = n + imm for |imm| < 2^24; n and d are general registers, never SP. */
static void put_add_imm(Emit *e, int d, int n, int64_t imm) {
    if (imm == 0) {
        if (d != n) put(e, MOV_X(d, n));
        return;
    }
    uint32_t op = imm < 0 ? 0xd1000000u : 0x91000000u;
    uint64_t a = imm < 0 ? (uint64_t)-imm : (uint64_t)imm;
    if (a < 4096) {
        put(e, op | (uint32_t)a << 10 | n << 5 | d);
        return;
    }
    put(e, op | 1u << 22 | (uint32_t)(a >> 12) << 10 | n << 5 | d);
    if (a & 0xfff) put(e, op | (uint32_t)(a & 0xfff) << 10 | d << 5 | d);
}

/* ---- scratch registers ---- */

/* Host registers that can be borrowed: any guest-allocated one, saved in cpu->spill. */
/* Host x6, x7 and x15 hold no guest register (guest x6, x7, x15 live in the
   HvCpu, like x18 and x28: they are the least used in compiled code), so they
   are free scratch: picked first and never spilled. */
static const uint8_t candidates[] = {6, 7, 15, 9, 10, 11, 12, 13, 14, 0, 1, 2, 3, 4, 5, 8,
                                     16, 17, 19, 20, 21, 22, 23, 24, 25, 26, 27, 29, 30};

static int is_free(int reg) {
    return reg == 6 || reg == 7 || reg == 15;
}

static int pick(uint32_t *used) {
    for (unsigned i = 0; i < sizeof candidates; i++) {
        int r = candidates[i];
        if (!(*used & (1u << r))) {
            *used |= 1u << r;
            return r;
        }
    }
    return -1;
}

/* Free scratch registers need no saving; the rest go to cpu->spill in order. */
static int need_spill(const uint8_t *regs, int n, uint8_t *out) {
    int k = 0;
    for (int i = 0; i < n; i++)
        if (!is_free(regs[i])) out[k++] = regs[i];
    return k;
}

static void spill(Emit *e, const uint8_t *regs, int n) {
    uint8_t r[4];
    n = need_spill(regs, n, r);
    int i = 0;
    for (; i + 1 < n; i += 2) put(e, STP_X(r[i], r[i + 1], 28, HV_CPU_SPILL(i)));
    if (i < n) put(e, STR_X(r[i], 28, HV_CPU_SPILL(i)));
}

static void unspill(Emit *e, const uint8_t *regs, int n) {
    uint8_t r[4];
    n = need_spill(regs, n, r);
    int i = 0;
    for (; i + 1 < n; i += 2) put(e, LDP_X(r[i], r[i + 1], 28, HV_CPU_SPILL(i)));
    if (i < n) put(e, LDR_X(r[i], 28, HV_CPU_SPILL(i)));
}

/* Where a register the translator does not keep in a host register lives. */
static int is_stolen(int reg) {
    return reg == 18 || reg == 28 || is_free(reg);
}

static uint32_t slot_of(int reg) {
    return reg == 31 ? HV_CPU_SP : HV_CPU_X(reg);
}

/* ---- instruction groups ---- */

/* Returns 1 if it emitted a scratch register's rewrite (so host x15 may have been used), 0 when
   the instruction was copied as it is (no guest register the translator keeps elsewhere). */
static int translate_copy(Emit *e, uint32_t insn) {
    uint32_t fields = hv_gpr_fields(insn);
    if (!fields) {
        put(e, insn);
        return 0;
    }
    int stolen[4] = {-1, -1, -1, -1}; /* per field: the guest register to rename, or -1 */
    uint32_t used = 0;
    int any = 0;
    for (int f = 0; f < 4; f++) {
        if (!(fields & (1u << f))) continue;
        int r = hv_field_reg(insn, f);
        used |= 1u << r;
        if (is_stolen(r)) { /* guest SP is the host SP while blocks run: copied as it is */
            stolen[f] = r;
            any = 1;
        }
    }
    if (!any) {
        put(e, insn);
        return 0;
    }
    /* One scratch per distinct stolen register; x6, x7 and x15 use their own host register. */
    int guest_of[4] = {-1, -1, -1, -1}, scratch_of[4];
    uint8_t regs[4];
    int n = 0;
    for (int f = 0; f < 4; f++) {
        if (stolen[f] < 0) continue;
        int k = 0;
        while (k < n && guest_of[k] != stolen[f]) k++;
        if (k == n) {
            guest_of[n] = stolen[f];
            scratch_of[n] = is_free(stolen[f]) ? stolen[f] : pick(&used);
            regs[n] = scratch_of[n];
            n++;
        }
    }
    spill(e, regs, n);
    /* All copied forms only write Rd but for MOVK and BFM (BFI, BFXIL), so what is in Rd alone
       needs no loading first. */
    int rd_read = (insn & 0x7f800000) == 0x72800000 || (insn & 0x7f800000) == 0x33000000 || hv_knob[HV_K_TEST3];
    for (int k = 0; k < n; k++) {
        int read = 0;
        for (int f = 0; f < 4; f++)
            if (stolen[f] == guest_of[k] && (f || rd_read)) read = 1;
        uint32_t bit = 1u << scratch_of[k];
        int own = scratch_of[k] == guest_of[k];
        if (read && !(own && (e->copy_live & bit))) put(e, LDR_X(scratch_of[k], 28, slot_of(guest_of[k])));
        /* A stand-in for x18 or x28 may borrow one of these same scratch registers. */
        if (own) e->copy_live |= bit;
        else e->copy_live &= ~bit;
    }
    uint32_t out = insn;
    for (int f = 0; f < 4; f++) {
        if (stolen[f] < 0) continue;
        int k = 0;
        while (guest_of[k] != stolen[f]) k++;
        out = hv_field_set(out, f, scratch_of[k]);
    }
    put(e, out);
    if (stolen[0] >= 0) { /* Rd was renamed: every copied form with an Rd field writes it */
        int k = 0;
        while (guest_of[k] != stolen[0]) k++;
        put(e, STR_X(scratch_of[k], 28, slot_of(stolen[0])));
    }
    unspill(e, regs, n);
    return 1;
}

/* Write a translation-time value to guest register rd (31 is XZR here). `kind` is what the value
   is (POD_*): a constant that does not move, or a guest address built from the block's PC. */
static void put_const_kind(Emit *e, int rd, uint64_t value, uint8_t kind) {
    if (rd == 31) return;
    if (!is_stolen(rd)) {
        put_lit_kind(e, rd, value, kind);
        return;
    }
    uint8_t s = 15; /* free scratch: the spill below is empty */
    spill(e, &s, 1);
    put_lit_kind(e, s, value, kind);
    put(e, STR_X(s, 28, slot_of(rd)));
    unspill(e, &s, 1);
}

/* A constant the guest is given (a sysreg value, 0 or 1): it does not move. */
static void put_const_to(Emit *e, int rd, uint64_t value) { put_const_kind(e, rd, value, POD_FIXED); }

static void translate_pcrel(Emit *e, uint32_t insn, uint64_t pc) {
    int64_t imm = sext(((insn >> 5) & 0x7ffff) << 2 | ((insn >> 29) & 3), 21);
    uint64_t value = (insn >> 31) ? (pc & ~0xfffull) + ((uint64_t)imm << 12) : pc + imm;
    put_const_kind(e, insn & 0x1f, value, POD_PC);
}

/* Bits 54..48 take bit 55's value. Guest pointers are never signed, so for a
   canonical pointer this changes nothing; it only clears a stray PAC field. */
static void put_strip(Emit *e, int r) {
    if (r == 31) return;
    uint32_t used = 1u << r;
    if (!is_stolen(r)) {
        uint8_t t = pick(&used);
        spill(e, &t, 1);
        put(e, SBFM_X(t, r, 55, 55));
        put(e, BFM_X(r, t, 16, 6));
        unspill(e, &t, 1);
        return;
    }
    uint8_t regs[2];
    regs[0] = pick(&used);
    regs[1] = pick(&used);
    spill(e, regs, 2);
    put(e, LDR_X(regs[0], 28, slot_of(r)));
    put(e, SBFM_X(regs[1], regs[0], 55, 55));
    put(e, BFM_X(regs[0], regs[1], 16, 6));
    put(e, STR_X(regs[0], 28, slot_of(r)));
    unspill(e, regs, 2);
}

static void translate_pac(Emit *e, uint32_t insn) {
    if ((insn & 0xfffff01f) == 0xd503201f) { /* hint space */
        uint32_t imm = ((insn >> 8) & 0xf) << 3 | ((insn >> 5) & 7);
        if (imm == 7 || imm >= 28) put_strip(e, 30);       /* XPACLRI, AUTIASP and friends */
        else if (imm == 12 || imm == 14) put_strip(e, 17); /* AUTIA1716, AUTIB1716 */
        return;                                            /* PAC*: no-op */
    }
    int rd = insn & 0x1f;
    if ((insn & 0xffe0fc00) == 0x9ac03000) { /* PACGA: a fixed code keeps sign/verify pairs consistent */
        if (rd == 31) return;
        if (is_stolen(rd)) put(e, STR_X(31, 28, slot_of(rd)));
        else put(e, 0xd2800000u | rd); /* movz xd, #0 */
        return;
    }
    uint32_t opcode = (insn >> 10) & 0x3f;
    if (opcode >= 16 || (opcode & 4)) put_strip(e, rd); /* XPAC*, AUT* */
}

/* HV_SUPERBLOCKS=1: a conditional branch does not end its block; the block goes
   on with the instruction after it (the taken side leaves out of line). */
static int superblocks(void) {
    return hv_knob[HV_K_SUPERBLOCKS];
}

/* The block may go on past a conditional branch at pc: the next instruction is
   in the same page and the block is not at its length limit. */
static int go_on(Emit *e, uint64_t pc) {
    return ((pc + 4) & ~((1ull << HV_TLB_PAGE_BITS) - 1)) == e->page && e->cur_i + 1 < HV_MAX_BLOCK_INSNS;
}

/* Calls and returns the way the host's CPU can predict them. It keeps a stack of return
   addresses of its own, filled by its BL and used by its RET, and those are right nearly
   always, even in code run for the first time. A return reached through a register-indirect
   branch gets none of that, and a mispredicted branch costs some twenty instructions' time.
   So a guest call is a host BL, whose return address (H: the code for what follows the call)
   goes in a table by the guest's return address; a guest return that finds its own address
   there is a host RET to H. Otherwise the indirect-branch cache, as ever.

   A table and not a stack, so calls and returns don't wait for each other: a stack's top has
   to go through memory from each to the next. One table per block-flags value, so what H
   assumes about the CPU's state still holds; tags are VA ^ ret_salt, which changes whenever
   what is in the table may have gone out of date (see ret_new in mmu.c). Host x6, x7 and x15
   are free at a call and a return, and x30 is about to be set. The slot is taken from the
   return address in the register, as put_return does, not from the ret the emitter was given:
   a plan replayed at a slid VA (a user mapping moved between boots) has the runtime address
   in the register while the emitter's ret is the recording boot's.

       bl   L
    H: (exit to the block after the call)
    L: ldr  x6, =return address
       ubfx x7, x6, #2, #bits
       add  x7, x28, x7, lsl #4
       add  x7, x7, #tab, lsl #12
       str  x30, [x7, #8]
       mov  x30, x6
       ldr  x6, [x28, #salt]
       eor  x6, x6, x30
       str  x6, [x7, #0]
   when x15 is free, the pair goes in one 16-byte store instead: mov x15, x30 / ldr x30,
   =return address / ... / stp x6, x15, [x7]. */
static int use_ras(const Emit *e) {
    return !hv_knob[HV_K_NO_RAS] && !e->no_ijc; /* HV_NO_RAS: every return through the indirect-branch cache */
}

static void put_call(Emit *e, uint64_t ret, int x15_live) {
    if ((hv_knob[HV_K_OUTLINE] & OUT_CALL) && !x15_live && fits48(ret) && e->npool + 1 <= MAX_LITS && e->nfix < MAX_FIXES) {
        /* The return-table store is the shared hv_call_thunk: the block carries the guest return
           address and its flags in a POD_PC48 word (x7) and the continuation's address (x15), and
           the bl's return address is H, the ret-exit B put_branch_exit writes next. */
        uint32_t info = e->npool;
        e->pool[info] = (ret & 0xffffffffffffull) | (uint64_t)(e->flags & 0x3f) << 48;
        e->pkind[info] = POD_PC48;
        e->npool++;
        put_adr_pool(e, 7, info);             /* adr x7, =data */
        put(e, LDR_X(7, 7, 0));               /* ldr x7, [x7] */
        uint32_t to_cont = e->n;
        put(e, 0x1000000fu);                  /* adr x15, continuation (patched below) */
        uint32_t at = e->n;
        put(e, 0x94000000u);                  /* bl <chunk call loader>: patched by placement */
        add_tramp_rel(e, at, TRAMP_CALL);
        put_branch_exit(e, ret, 1);
        patch_branch(&e->w[to_cont], (int64_t)e->n - to_cont);
        return;
    }
    uint32_t tab = HV_CPU_RET_TAB + (e->flags & (HV_IJC_TABLES - 1)) * HV_RET_TAB_BYTES;
    uint32_t to_l = e->n;
    put(e, 0x94000000u); /* bl L */
    put_branch_exit(e, ret, 1);
    patch_branch(&e->w[to_l], (int64_t)e->n - to_l);
    if (!x15_live) {
        /* x15 is free: save H in it and write {tag, H} with one 16-byte store (x7 is the entry's
           exact address, so the STP offset is 0). */
        put(e, MOV_X(15, 30));                                            /* x15 = H */
        put_lit(e, 30, ret);                                              /* x30 = guest return address */
        put(e, UBFM_X(7, 30, 2, 2 + HV_RET_BITS - 1));                    /* ubfx x7, x30, #2, #bits */
        put(e, ADD_LSL(7, 28, 7, 4));
        put(e, 0x91400000u | (tab >> 12) << 10 | 7 << 5 | 7);             /* add x7, x7, #tab, lsl #12 */
        put(e, LDR_X(6, 28, HV_CPU_RET_SALT + 8 * (e->flags & HV_BLOCK_EL1)));
        put(e, 0xca000000u | 30 << 16 | 6 << 5 | 6);                      /* eor x6, x6, x30 */
        put(e, STP_X(6, 15, 7, 0));
        return;
    }
    put_lit(e, 6, ret);                                                   /* x6 = guest return address */
    put(e, UBFM_X(7, 6, 2, 2 + HV_RET_BITS - 1));                         /* ubfx x7, x6, #2, #bits */
    put(e, ADD_LSL(7, 28, 7, 4));
    put(e, 0x91400000u | (tab >> 12) << 10 | 7 << 5 | 7);                 /* add x7, x7, #tab, lsl #12 */
    put(e, STR_X(30, 7, 8));
    put(e, MOV_X(30, 6));
    put(e, LDR_X(6, 28, HV_CPU_RET_SALT + 8 * (e->flags & HV_BLOCK_EL1)));
    put(e, 0xca000000u | 30 << 16 | 6 << 5 | 6);                          /* eor x6, x6, x30 */
    put(e, STR_X(6, 7, 0));
}

/* The other half: a return. A miss goes through the shared indirect-branch thunk in its raw-VA mode:
   x15 = the target VA, x6 = 0, x30 points at the site's packed {flags, pc} pool word, and guest x30 is
   saved in HvCpu. This used to inline a second full indirect-branch cache lookup and its miss path in
   every RET block. */
static void put_return(Emit *e) {
    if ((hv_knob[HV_K_OUTLINE] & OUT_RET)) {
        /* The whole lookup is the shared hv_ret_thunk (x7 = the site word, x30 = the guest LR);
           its miss path is the same raw-VA return lookup that follows inline. */
        uint32_t info = put_site_data(e, e->flags, e->cur_pc);
        put_adr_pool(e, 7, info);
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_RET);
        return;
    }
    uint32_t tab = HV_CPU_RET_TAB + (e->flags & (HV_IJC_TABLES - 1)) * HV_RET_TAB_BYTES;
    put(e, 0x91400000u | (tab >> 12) << 10 | 28 << 5 | 7);                /* add x7, x28, #tab, lsl #12 (parallel with ubfx) */
    put(e, UBFM_X(6, 30, 2, 2 + HV_RET_BITS - 1));                        /* ubfx x6, x30, #2, #bits */
    put(e, ADD_LSL(7, 7, 6, 4));
    put(e, 0xa9400000u | 6 << 10 | 7 << 5 | 15);                          /* ldp x15, x6, [x7] */
    put(e, LDR_X(7, 28, HV_CPU_RET_SALT + 8 * (e->flags & HV_BLOCK_EL1)));
    put(e, 0xca000000u | 30 << 16 | 7 << 5 | 7);                          /* eor x7, x7, x30 */
    put(e, 0xca000000u | 7 << 16 | 15 << 5 | 15);                         /* eor x15, x15, x7 */
    uint32_t to_miss = e->n;
    put(e, CBNZ_X(15));
    put(e, 0xd65f0000u | 6 << 5);                                         /* ret x6 */
    int p0 = e->in_cold;
    if (!p0) cold_on(e);
    link_here(e, to_miss, p0);
    uint32_t info = put_site_data(e, e->flags, e->cur_pc);
    put(e, MOV_X(15, 30));                                                /* target VA */
    put_adr_pool(e, 7, info);
    {
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_IJC_RAW);
    }
    if (!p0) cold_off(e);
}

/* HV_HOIST_CHECK: a conditional branch back (a loop's) tests exit_req before it, in the hot part, where the test is
   one load and a branch not taken; its exit then needs none, so chaining takes the guest's branch straight to the
   target block, one taken branch an iteration (as forward ones are) where the exit's own test made it two. bare:
   the branch instruction with no offset, x15 free. */
static int hoist_check(Emit *e, uint64_t target, uint64_t pc) {
    return hv_knob[HV_K_HOIST] && target <= pc && !check_exits_always() && !e->no_ijc && !e->unit;
}

static void put_exit_to(Emit *e, uint64_t va) { /* to the dispatcher at va, guest x0/x1 kept */
    put(e, STP_X(0, 1, 28, 0));
    if ((hv_knob[HV_K_OUTLINE] & OUT_EXIT) && fits48(va)) {
        uint32_t info = put_site_data(e, 0, va);
        put_adr_pool(e, 7, info);
        uint32_t at = e->n;
        put(e, B_OP);
        add_tramp_rel(e, at, TRAMP_EXIT_PC);
        return;
    }
    put_lit(e, 0, va);
    put(e, STR_X(0, 28, HV_CPU_PC));
    uint32_t at = e->n;
    put(e, B_OP);
    add_tramp_rel(e, at, TRAMP_EXIT);
}

/* Asked to leave: the branch's condition again, and out to the dispatcher at whichever PC it picks. The two exits
   the branch already has (the block's fall-through at pc + 4 and its out-of-line taken one, see translate_branch)
   are where it goes: their slow code checks exit_req itself (the stub's thunk leaves at the target it holds, or
   the fallback looks the target up and leaves with it), so the asked path is one conditional and two Bs instead
   of two exits written out again -- 3 words where 11 words and 4 of pool stood. cont: the block goes on past the
   branch (superblocks), so nothing else leaves at pc + 4 and the exit to the dispatcher is written here. */
static void put_hoisted_check(Emit *e, uint32_t bare, uint64_t target, uint64_t pc, int cont) {
    (void)target;
    put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 15); /* ldr w15, [x28, #exit_req] */
    uint32_t to_req = e->n;
    put(e, 0x35000000u | 15);                                         /* cbnz w15, asked (below) */
    int p0 = e->in_cold;
    if (!p0) cold_on(e);
    link_here(e, to_req, p0);
    uint32_t to_taken = e->n;
    put(e, bare);                                                     /* the guest's condition: taken? */
    e->ask_fall = 0;
    if (cont) put_exit_to(e, pc + 4);
    else {
        e->ask_fall = e->n + 1;
        put(e, B_OP);                                                 /* to the exit at pc + 4 (see translate_branch) */
    }
    patch_branch(&e->w[to_taken], (int64_t)e->n - to_taken);
    e->ask_taken = e->n + 1;
    put(e, B_OP);                                                     /* to the exit at target (see emit_ool) */
    if (!p0) cold_off(e);
}

/* The asked path's B at ask (+ 1) goes to the exit's slow code, which put_branch_exit just emitted (exit_at). */
static void ask_jump(Emit *e, uint32_t ask) {
    plink(e, ask - 1, 1, e->exit_at - 1, e->exit_at_cold);
}

/* Ends the block (returns 1), or 0 for a conditional branch the block goes on past. */
static int translate_branch(Emit *e, uint32_t insn, uint64_t pc) {
    if ((insn & 0x7c000000) == 0x14000000) { /* B, BL */
        uint64_t target = pc + (uint64_t)(sext(insn & 0x3ffffff, 26) * 4);
        if (insn >> 31) {
            if (use_ras(e)) put_call(e, pc + 4, 0);
            else put_const_kind(e, 30, pc + 4, POD_PC);
        }
        put_branch_exit(e, target, 1);
        return 1;
    }
    if ((insn & 0xff000000) == 0x54000000) { /* B.cond, BC.cond */
        uint64_t target = pc + (uint64_t)(sext((insn >> 5) & 0x7ffff, 19) * 4);
        uint32_t cond = insn & 0xf;
        if (cond >= 14) {
            put_branch_exit(e, target, 1);
            return 1;
        }
        int hoist = hoist_check(e, target, pc);
        int cont = superblocks() && go_on(e, pc);
        if (hoist) put_hoisted_check(e, 0x54000000u | cond, target, pc, cont);
        put(e, 0x54000000u | cond);
        put_ool(e, (Ool){.kind = OOL_EXIT, .pc = target, .plain = (uint8_t)(hoist ? 2 : 1)});
        if (cont) return 0;
        put_branch_exit(e, pc + 4, 1);
        if (hoist && e->ask_fall) ask_jump(e, e->ask_fall), e->ask_fall = 0;
        return 1;
    }
    /* CBZ/CBNZ (imm19) and TBZ/TBNZ (imm14) */
    int tb = (insn & 0x7e000000) == 0x36000000;
    uint64_t target = pc + (uint64_t)(tb ? sext((insn >> 5) & 0x3fff, 14) * 4 : sext((insn >> 5) & 0x7ffff, 19) * 4);
    uint32_t bare = tb ? insn & ~(0x3fffu << 5) : insn & ~(0x7ffffu << 5);
    int rt = insn & 0x1f;
    if (!is_stolen(rt)) {
        int hoist = hoist_check(e, target, pc);
        int cont = superblocks() && go_on(e, pc);
        if (hoist) put_hoisted_check(e, bare, target, pc, cont);
        put(e, bare);
        put_ool(e, (Ool){.kind = OOL_EXIT, .pc = target, .plain = (uint8_t)(hoist ? 2 : 1)});
        if (cont) return 0;
        put_branch_exit(e, pc + 4, 1);
        if (hoist && e->ask_fall) ask_jump(e, e->ask_fall), e->ask_fall = 0;
        return 1;
    }
    uint8_t s = 15; /* free scratch: the spill below is empty */
    spill(e, &s, 1);
    put(e, LDR_X(s, 28, slot_of(rt)));
    put(e, (bare & ~0x1fu) | s);
    put_ool(e, (Ool){.kind = OOL_EXIT, .pc = target, .nrestore = 1, .restore = {s}, .plain = 1});
    unspill(e, &s, 1);
    if (superblocks() && go_on(e, pc)) return 0;
    put_branch_exit(e, pc + 4, 1);
    return 1;
}

/* BR, BLR, RET and their PAC forms. Ends the block. The target is looked up
   inline in the indirect-branch cache for this block's flags: a hit jumps
   straight to the target block's first entry (which reloads guest x1 and x0);
   a miss leaves for the dispatcher, which fills the cache. Tags are VA ^ salt,
   and the salt changes whenever mappings or code change. */
static void translate_branch_reg(Emit *e, uint32_t insn, uint64_t pc) {
    uint32_t opc = (insn >> 21) & 3;
    int rn = (insn >> 5) & 0x1f;
    if (opc == 2 && ((insn >> 11) & 0x1f) == 1) rn = 30; /* RETAA, RETAB: the Rn field is all ones, the target is x30 */
    if (opc == 2 && rn == 30 && use_ras(e)) { /* RET, the usual way out of a function */
        put_return(e);
        return;
    }
    int src = 15;
    if (is_stolen(rn)) put(e, LDR_X(15, 28, slot_of(rn)));
    else if (opc == 1 && rn == 30) put(e, MOV_X(15, 30));   /* BLR x30: save before put_call overwrites x30 */
    else src = rn;                                          /* 31 is XZR here; skip hot mov x15, rn */
    if (opc == 1) {                                         /* BLR: after reading Rn */
        if (use_ras(e)) put_call(e, pc + 4, src == 15);
        else put_lit(e, 30, pc + 4);
    }
    put_ijc_jump_reg(e, 1, src);
}

/* Loads and stores. A, T and U are borrowed host registers: A holds the guest
   address and then the host address, T and U index the TLB and then stand in
   for x18/x28 operands. A miss goes out of line to hv_mem_emulate, which does
   the whole instruction (writeback included) and comes back to the join. */
static void translate_mem(Emit *e, uint32_t insn, uint64_t pc);
static void put_load_field(Emit *e, int rt, uint32_t off);
static void put_store_field(Emit *e, int rt, uint32_t off);

/* LDXR/LDAXR and STXR/STLXR (not the pairs), the way QEMU does them: LDXR is
   an ordinary load that records the address, size and value; STXR, if the
   address still matches, is a compare-and-swap of that value (CASAL, through
   the ordinary fast path), and succeeds if memory still held it. Another CPU's
   store in between makes it fail, and so does an exception (which clears the
   address), as on hardware; only an ABA change goes unnoticed. */
static void translate_excl(Emit *e, uint32_t insn, uint64_t pc) {
    uint32_t size = insn >> 30;
    int rn = (insn >> 5) & 0x1f, rt = insn & 0x1f, rs = (insn >> 16) & 0x1f;
    int load = (insn >> 22) & 1;
    if (!load && (rs == 31 || rs == rt || rs == rn)) { /* the status register is the CAS's compare value: keep these in C */
        put_helper(e, pc, insn, HV_OP_MEM);
        return;
    }
    int a = rn;
    if (rn == 31) {
        put(e, ADD_SP_TO(15));
        a = 15;
    } else if (is_stolen(rn)) {
        put(e, LDR_X(15, 28, slot_of(rn)));
        a = 15;
    }
    if (load) {
        put(e, STR_X(a, 28, HV_CPU_EXCL_ADDR));
        put(e, 0x52800006u | (1u << size) << 5);                /* movz w6, #bytes */
        put(e, 0xb9000000u | (HV_CPU_EXCL_SIZE / 4) << 10 | 28 << 5 | 6); /* str w6, [x28, #excl_size] */
        if ((insn >> 15) & 1) /* LDAXR: keep the acquire (other CPUs' stores must be seen in order) */
            translate_mem(e, size << 30 | 0x08dffc00u | (uint32_t)rn << 5 | (uint32_t)rt, pc); /* ldar{b,h} rt, [rn] */
        else
            translate_mem(e, size << 30 | 0x39400000u | (uint32_t)rn << 5 | (uint32_t)rt, pc); /* ldr{b,h} rt, [rn] */
        put_store_field(e, rt, HV_CPU_EXCL_VAL);
        return;
    }
    put(e, LDR_X(6, 28, HV_CPU_EXCL_ADDR));
    put(e, 0xca000000u | (uint32_t)a << 16 | 6 << 5 | 6); /* eor x6, x6, xa */
    uint32_t to_fail = e->n;
    put(e, CBNZ_X(6));
    put(e, 0x92800006u);                                   /* movn x6, #0: the monitor clears either way */
    put(e, STR_X(6, 28, HV_CPU_EXCL_ADDR));
    put_load_field(e, rs, HV_CPU_EXCL_VAL);                /* rs = the value LDXR saw */
    translate_mem(e, size << 30 | 0x08e0fc00u | (uint32_t)rs << 16 | (uint32_t)rn << 5 | (uint32_t)rt, pc); /* casal */
    /* rs now holds what memory held: success if that is what LDXR saw. */
    if (is_stolen(rs)) put(e, LDR_X(7, 28, slot_of(rs)));
    else put(e, MOV_X(7, rs));
    put(e, LDR_X(6, 28, HV_CPU_EXCL_VAL));
    put(e, 0xca000000u | 7 << 16 | 6 << 5 | 6);            /* eor x6, x6, x7 */
    uint32_t to_lost = e->n;
    put(e, CBNZ_X(6));
    put_const_to(e, rs, 0);
    uint32_t to_done = e->n;
    put(e, B_OP);
    patch_branch(&e->w[to_fail], (int64_t)e->n - to_fail);
    put(e, 0x92800006u);
    put(e, STR_X(6, 28, HV_CPU_EXCL_ADDR));
    patch_branch(&e->w[to_lost], (int64_t)e->n - to_lost);
    put_const_to(e, rs, 1);
    patch_branch(&e->w[to_done], (int64_t)e->n - to_done);
}

/* HV_LIVE_BASE=0: load every x6/x7/x15 base from the HvCpu as before (A/B). */
static int getenv_live_off(void) {
    static int off = -1;
    if (off < 0) off = getenv("HV_LIVE_BASE") && !atoi(getenv("HV_LIVE_BASE"));
    return off;
}

static void translate_mem(Emit *e, uint32_t insn, uint64_t pc) {
    uint32_t mem_live = e->mem_live;
    e->mem_live = 0; /* consumed: translate_excl's own accesses come after it has used x6 and x15 */
    HvMemOp op;
    if (hv_mem_decode(insn, &op) != 0) {
        put_helper(e, pc, insn, HV_OP_UNDEF);
        return;
    }
    static int c_excl = -1; /* HV_C_EXCL: keep every exclusive on the C path (debugging) */
    if (c_excl < 0) c_excl = getenv("HV_C_EXCL") != NULL;
    if (op.kind == HV_MEM_EXCL && op.bytes == 1u << op.size && !e->slow_mem && !c_excl) {
        translate_excl(e, insn, pc);
        return;
    }
    /* CASP on the host address, as the guest wrote it, when its two pairs are guest registers that live
       in their own host registers (pairs must be even and consecutive: no stand-ins). macOS 27 runs tens of
       thousands a second, and each took the helper. */
    int casp = op.kind == HV_MEM_CASP;
    if (casp && (is_stolen(op.rs) || is_stolen(op.rs + 1) || is_stolen(op.rt) || is_stolen((op.rt + 1) & 31))) casp = -1;
    if (e->slow_mem || op.kind == HV_MEM_EXCL || casp < 0) {
        put_helper(e, pc, insn, HV_OP_MEM);
        return;
    }
    if (casp) op.align = 1; /* a misaligned one goes to the helper, which raises the alignment fault */
    int literal = op.mode == HV_ADDR_LITERAL;
    int vec_kind = op.kind == HV_MEM_VEC_MULTI || op.kind == HV_MEM_VEC_SINGLE;
    int pair = op.kind == HV_MEM_PAIR;
    int rmw = op.kind == HV_MEM_CAS || op.kind == HV_MEM_ATOMIC || casp;
    int rm_used = op.mode == HV_ADDR_REG || (vec_kind && op.mode == HV_ADDR_POST && op.rm != 31);

    uint32_t used = 0;
    if (!literal) used |= 1u << op.rn;
    if (!op.vec) used |= 1u << op.rt | (pair ? 1u << op.rt2 : 0);
    if (rm_used) used |= 1u << op.rm;
    if (rmw) used |= 1u << op.rs;
    if (casp) used |= 1u << (op.rs + 1) | 1u << op.rt | 1u << ((op.rt + 1) & 31);
    /* Guest x6, x7 and x15 live in the HvCpu: their host registers are as free as ever. */
    if (!hv_knob[HV_K_TEST3]) used &= ~(1u << 6 | 1u << 7 | 1u << 15);
    uint8_t s[3];
    for (int i = 0; i < 3; i++) s[i] = pick(&used);
    /* A base of x6, x7 or x15 that the instructions copied just before left in its own host register (copy_live): that
       register is A, as it is, with no load from the HvCpu (a store and its reload on the way to every address); the
       refill's way back loads it (emit_ool), and the helper reads the HvCpu. Grouped accesses never have such a base. */
    int live_base = !literal && op.rn != 31 && is_free(op.rn) && (mem_live & (1u << op.rn)) && is_free(s[0]) &&
                    is_free(s[1]) && is_free(s[2]) && !hv_knob[HV_K_TEST3] && !getenv_live_off();
    if (live_base) {
        uint8_t p[3] = {s[0], s[1], s[2]};
        int o = 1;
        s[0] = (uint8_t)op.rn;
        for (int i = 0; i < 3; i++) if (p[i] != op.rn) s[o++] = p[i];
    }
    int A = s[0], T = s[1], U = s[2];
    uint32_t retry = e->n; /* a refilled TLB miss runs the access again from here */
    spill(e, s, 3);

    /* Grouped (see Group): plan_groups only puts plain single and pair accesses
       with an immediate offset on SP or an ordinary register here. */
    int role = 0;
    Group *grp = NULL;
    if (!e->nogroup && e->cur_i < HV_MAX_BLOCK_INSNS && e->gid[e->cur_i] >= 0 && e->grp[e->gid[e->cur_i]].live) {
        role = e->grole[e->cur_i];
        grp = &e->grp[e->gid[e->cur_i]];
    }
    int g_el = op.unpriv || !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    /* In the normal allocation x6 is free scratch for every group member. */
    int consecutive = grp && grp->consecutive && !hv_knob[HV_K_TEST3];
    if (role == 1) {
        /* The whole range: A = base + lo, then the usual check for hi - lo bytes. */
        int64_t lo = grp->lo, len = grp->hi - grp->lo;
        int ch = A; /* the register the check reads: base + lo */
        if (op.rn == 31) {
            if (lo) put_add_imm(e, A, 31, lo); /* ADD/SUB (immediate) read SP as register 31 */
            else put(e, ADD_SP_TO(A));
        } else if (lo) {
            put_add_imm(e, A, op.rn, lo);
        } else {
            ch = op.rn;
        }
        uint32_t gtlb = put_tlb_slot(e, T, ch, g_el);
        /* Tag in T, addend in U: one LDP, and the check's scratch is T so U keeps the
           addend for the group's later accesses (u_live). */
        if (grp->store) put(e, LDP_X(U, T, T, gtlb + 8));
        else put(e, LDP_X(T, U, T, gtlb));
        put(e, SUB_X(T, ch, T));
        put_add_imm(e, T, T, len - 1 - HV_TLB_ADJ); /* the exact end, like a single access */
        put(e, UBFM_X(T, T, HV_TLB_PAGE_BITS, 63));
        put(e, CBNZ_X(T));
        put_ool(e, (Ool){.kind = OOL_GROUP, .pc = (uint64_t)(grp - e->grp), .nrestore = 3, .restore = {A, T, U},
                         .addr = (uint8_t)ch, .retry = retry});
        if (!consecutive) put(e, STR_X(U, 28, HV_CPU_GADDEND + 8 * grp->slot));
        put(e, ADD_LSL(A, ch, U, 0)); /* host address of base + lo */
    } else if (role == 2 && !consecutive) {
        if (!(e->u_prev == grp->slot + 1 && U == 15)) put(e, LDR_X(U, 28, HV_CPU_GADDEND + 8 * grp->slot));
        put(e, op.rn == 31 ? ADD_EXT(A, 31, U, 3, 0) : ADD_LSL(A, op.rn, U, 0)); /* host address of the base */
    }
    /* Grouped: A + gimm is the host address (the access encodes gimm when it can). */
    int64_t gimm = 0;
    if (consecutive) gimm = e->goff[e->cur_i] - grp->lo; /* includes earlier base writebacks */
    else if (role) gimm = (op.mode == HV_ADDR_POST ? 0 : op.imm) - (role == 1 ? grp->lo : 0);

    /* Effective address into A, or used where it is: a guest base register with nothing added. */
    int sp_base = !literal && op.rn == 31; /* the guest SP, which is the host SP while blocks run */
    int base_stolen = !literal && (sp_base || is_stolen(op.rn));
    int direct = !literal && !base_stolen &&
                 (op.mode == HV_ADDR_POST || ((op.mode == HV_ADDR_OFFSET || op.mode == HV_ADDR_PRE) && op.imm == 0));
    int addr = direct ? op.rn : A;
    int base = op.rn;
    if (role) {
        /* the address is in A already */
    } else if (literal) {
        put_lit(e, A, pc + op.imm);
    } else {
        if (base_stolen) {
            if (!live_base || role) put(e, sp_base ? ADD_SP_TO(A) : LDR_X(A, 28, slot_of(op.rn)));
            base = A;
        }
        switch (op.mode) {
        case HV_ADDR_OFFSET:
        case HV_ADDR_PRE:
            if (!direct) put_add_imm(e, A, base, op.imm);
            break;
        case HV_ADDR_REG: {
            int rm = op.rm;
            if (is_stolen(rm)) {
                put(e, LDR_X(T, 28, slot_of(rm)));
                rm = T;
            }
            put(e, ADD_EXT(A, base, rm, op.ext, op.shift));
            break;
        }
        default:
            if (!direct && base != A) put(e, MOV_X(A, base));
            break;
        }
    }

    /* TLB: index from the first byte; the tag check (see HvTlbEntry) also
       makes an access that runs into the next page miss. Uses no flags. */
    int el_idx = g_el;
    uint32_t slow = ~0u;
    if (!role) {
    uint32_t tlb = put_tlb_slot(e, T, addr, el_idx);
    /* Tag in T, addend in U, fetched together: T's check overwrites the tag and U keeps
       the addend for the access below, as the old separate load did. */
    if (op.store) put(e, LDP_X(U, T, T, tlb + 8));
    else put(e, LDP_X(T, U, T, tlb));
    put(e, SUB_X(T, addr, T));
    if (op.align && op.bytes > 1) {
        /* and T, T, #~(0x3fff & ~(bytes-1)) after taking the adjustment back off:
           zero only if same page and aligned */
        uint32_t k = __builtin_ctz(op.bytes);
        put(e, 0xd1000000u | HV_TLB_ADJ << 10 | T << 5 | T); /* sub T, T, #ADJ */
        put(e, 0x92400000u | 50u << 16 | (49u + k) << 10 | T << 5 | T);
    } else {
        /* The exact end: inpage + bytes - 1. For a small access the correction is
           negative (put_add_imm subtracts); it is what lets an access in a page's
           last bytes pass here instead of in the helper, where they were up to
           873K a second on the device (henge.log 2026-12-14). */
        put_add_imm(e, T, T, (int64_t)op.bytes - 1 - HV_TLB_ADJ);
        put(e, UBFM_X(T, T, HV_TLB_PAGE_BITS, 63));
    }
    put(e, CBNZ_X(T));
    /* Writeback forms change their base, and the retry recomputes it, so those and vector forms
       go straight to the helper. RMW forms (atomics, CAS, the CAS behind an exclusive) keep a
       fixed base and access, so a refill retries them like a plain load or store. */
    int can_refill = !vec_kind && op.mode != HV_ADDR_PRE && op.mode != HV_ADDR_POST && op.bytes <= 64 && !e->slow_mem &&
                     (op.bytes & (op.bytes - 1)) == 0;
    /* hv_tlb_refill's flags: bit 0 write, bits 2..1 the table, bits 5..3 log2(bytes). */
    uint32_t rflags = can_refill ? (uint32_t)(op.store ? 1 : 0) | (uint32_t)el_idx << 1 | (uint32_t)__builtin_ctz(op.bytes) << 3 : 0;
    put_ool(e, (Ool){.kind = OOL_SLOW, .pc = pc, .insn = insn, .nrestore = 3, .restore = {A, T, U},
                     .addr = (uint8_t)addr,
                     .t = (uint8_t)T, .u = (uint8_t)U, .bytes = (uint8_t)(can_refill ? op.bytes : 0),
                     .retry = retry, .rflags = rflags,
                     .reload = (uint8_t)(live_base && !role ? A + 1 : 0), .reload_slot = slot_of(op.rn)});
    slow = e->nool - 1;
    }
    /* Single loads and stores take [addr, addend] directly; the rest want the host address in A. */
    int reg_offset = op.kind == HV_MEM_SINGLE || op.kind == HV_MEM_LITERAL || op.kind == HV_MEM_LDRA;
    if (!reg_offset && !role) put(e, ADD_LSL(A, addr, U, 0));
    int64_t temporary_offset = 0;
    if (role) {
        int64_t scale = 1ll << op.size;
        int fits = pair ? gimm % scale == 0 && gimm / scale >= -64 && gimm / scale < 64
                        : (gimm >= 0 && gimm % scale == 0 && gimm / scale < 4096) || (gimm >= -256 && gimm < 256);
        if (!fits) {
            if (consecutive && e->cur_i < grp->last) temporary_offset = gimm;
            put_add_imm(e, A, A, gimm);
            gimm = 0;
        }
    }

    /* Stand-ins for x18/x28 operands: Rt (or Rs for RMW) in T, the other in U. */
    int rt = op.rt, rt2 = op.rt2, rs = op.rs;
    int rt_stolen = !op.vec && is_stolen(op.rt);
    int rt2_stolen = pair && !op.vec && is_stolen(op.rt2);
    int rs_stolen = rmw && is_stolen(op.rs);
    if (rmw) {
        if (rs_stolen) rs = T;
        if (rt_stolen) rt = (op.rt == op.rs) ? T : U;
    } else {
        if (rt_stolen) rt = T;
        if (rt2_stolen) rt2 = (op.rt2 == op.rt) ? T : U;
    }
    if (rs_stolen) put(e, LDR_X(rs, 28, slot_of(op.rs)));
    /* Only RMW forms have an Rs; elsewhere bits 20..16 are immediate bits. */
    int plain_load = op.load && !rmw && !hv_knob[HV_K_TEST3]; /* it only overwrites them */
    if (rt_stolen && !plain_load && !(rmw && rs_stolen && rt == rs)) put(e, LDR_X(rt, 28, slot_of(op.rt)));
    if (rt2_stolen && rt2 != rt && !plain_load) put(e, LDR_X(rt2, 28, slot_of(op.rt2)));

    uint32_t out;
    switch (op.kind) {
    case HV_MEM_PAIR: {
        uint32_t opc = op.vec ? op.size - 2u : (op.sign ? 1u : op.size == 3 ? 2u : 0u);
        out = opc << 30 | 0x29000000u | (uint32_t)op.vec << 26 | (uint32_t)op.load << 22 | rt2 << 10 | A << 5 | rt;
        if (role) out |= ((uint32_t)(gimm >> op.size) & 0x7f) << 15;
        break;
    }
    case HV_MEM_SINGLE:
    case HV_MEM_LITERAL:
    case HV_MEM_LDRA: {
        uint32_t size, opc;
        if (op.vec) {
            size = op.size == 4 ? 0 : op.size;
            opc = (op.size == 4 ? 2u : 0u) | op.load;
        } else {
            size = op.size;
            opc = op.store ? 0 : op.sign == 64 ? 2 : op.sign == 32 ? 3 : 1;
        }
        if (role && gimm >= 0 && gimm % (1ll << op.size) == 0 && (gimm >> op.size) < 4096) /* [A, #gimm] */
            out = size << 30 | 0x39000000u | (uint32_t)op.vec << 26 | opc << 22 | (uint32_t)(gimm >> op.size) << 10 | (uint32_t)A << 5 | rt;
        else if (role) /* LDUR/STUR [A, #gimm] */
            out = size << 30 | 0x38000000u | (uint32_t)op.vec << 26 | opc << 22 | ((uint32_t)gimm & 0x1ff) << 12 | (uint32_t)A << 5 | rt;
        else /* LDR/STR (register), LSL #0: [addr, U] */
            out = size << 30 | 0x38206800u | (uint32_t)op.vec << 26 | opc << 22 | (uint32_t)U << 16 | (uint32_t)addr << 5 | rt;
        break;
    }
    case HV_MEM_VEC_MULTI:
    case HV_MEM_VEC_SINGLE:
        out = (insn & ~(1u << 23) & ~(0x1fu << 16) & ~(0x1fu << 5)) | A << 5;
        break;
    default: /* ORDERED, CAS, ATOMIC: same instruction on the host address */
        out = (insn & ~(0x1fu << 5) & ~0x1fu) | A << 5 | rt;
        if ((insn & 0x3f200c00) == 0x19000000) out &= ~(0x1ffu << 12); /* LDAPUR/STLUR: drop imm9 */
        if (rmw) out = (out & ~(0x1fu << 16)) | rs << 16;
        break;
    }
    put(e, out);

    /* HV_SMC_ISLAND: a plain store into a code page whose write the SMC check keeps (hv_code_written)
       answers in the block, in the code-page store island (emit_smc_island), instead of leaving for
       the helper every time. The island needs its own registers (x6, x7 and x15), so the address must
       be one it need not rebuild: a direct store whose base the hot check still holds (an ordinary
       register, no writeback). The store instruction is re-baked for the island's registers: a stolen
       value loads from the HvCpu into x6 (x7 for a pair's second). */
    if (op.store && slow != ~0u && !role && !e->slow_mem && !hv_knob[HV_K_TEST3] &&
        hv_knob[HV_K_SMCISLAND] && hv_knob[HV_K_SMCFINE] > 0 &&
        !e->m->watch_va && !e->m->watch_pa &&
        (op.kind == HV_MEM_SINGLE || op.kind == HV_MEM_PAIR) && !op.vec && !op.align &&
        op.mode == HV_ADDR_OFFSET && op.imm == 0 && !base_stolen) {
        Ool *o = &e->ool[slow];
        uint32_t isl = out;
        if (op.kind == HV_MEM_SINGLE) {
            if (rt_stolen) isl = (isl & ~0x1fu) | 6u;
        } else {
            isl = (isl & ~(0x1fu << 5)) | 15u << 5;  /* the island's base: x15, addr + addend */
            if (rt_stolen) isl = (isl & ~0x1fu) | 6u;
            if (rt2_stolen) isl = (isl & ~(0x1fu << 10)) | 7u << 10;
        }
        o->island = isl;
        o->vreg = 6;
        o->vslot = rt_stolen ? slot_of(op.rt) + 1 : 0;
        o->vreg2 = 7;
        o->vslot2 = op.kind == HV_MEM_PAIR && rt2_stolen ? slot_of(op.rt2) + 1 : 0;
    }

    if (rmw) {
        if (rs_stolen && op.kind == HV_MEM_CAS) put(e, STR_X(rs, 28, slot_of(op.rs)));
        if (rt_stolen && op.kind == HV_MEM_ATOMIC) put(e, STR_X(rt, 28, slot_of(op.rt)));
    } else if (op.load) {
        if (rt_stolen) put(e, STR_X(rt, 28, slot_of(op.rt)));
        if (rt2_stolen) put(e, STR_X(rt2, 28, slot_of(op.rt2)));
    }

    /* Keep x6 at the group's low address if the offset needed its own ADD. */
    if (temporary_offset) put_add_imm(e, A, A, -temporary_offset);

    /* Base writeback. */
    if (op.mode == HV_ADDR_PRE || op.mode == HV_ADDR_POST) {
        int b = op.rn;
        if (base_stolen && !sp_base) {
            put(e, LDR_X(T, 28, slot_of(op.rn)));
            b = T;
        }
        if (vec_kind && op.rm != 31) {
            int rm = op.rm;
            if (is_stolen(rm)) {
                put(e, LDR_X(U, 28, slot_of(rm)));
                rm = U;
            }
            put(e, sp_base ? ADD_EXT(31, 31, rm, 3, 0) : ADD_LSL(b, b, rm, 0)); /* add sp, sp, rm, uxtx */
        } else {
            put_add_imm(e, b, b, op.imm); /* the immediate forms take SP as it is */
        }
        if (base_stolen && !sp_base) put(e, STR_X(T, 28, slot_of(op.rn)));
    }
    unspill(e, s, 3);
    if (slow != ~0u) e->ool[slow].join = e->n;
    /* Stand-ins for x18/x28 and writeback may have used U. */
    if (role && !consecutive && U == 15 && !rt2_stolen && !(rt_stolen && rt == U) && op.mode == HV_ADDR_OFFSET) e->u_live = grp->slot + 1;
}

/* AT S1E1R/W and S1E0R/W: when the CPU's TLB already holds the page for the access
   and EL asked about, PAR_EL1 can be built from its addend and MAIR attribute without
   the helper's page-table walk. A miss, a smaller/other RAM region, or a page whose
   entry has no tag for this access takes the SYS helper (OOL_SYS), which fills PAR_EL1
   and returns to the block's continuation. */
static void translate_at(Emit *e, uint32_t insn, uint64_t pc, uint32_t op2) {
    int write = (int)(op2 & 1);
    int table = op2 >= 2 ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    int rt = insn & 0x1f;
    uint32_t used = 1u << rt;
    uint8_t s[4];
    for (int i = 0; i < 4; i++) s[i] = (uint8_t)pick(&used);
    int A = s[0], T = s[1], U = s[2], V = s[3];
    spill(e, s, 4);
    if (rt == 31) put(e, 0xd2800000u | (uint32_t)A);                         /* movz xA, #0 */
    else if (is_stolen(rt)) put(e, LDR_X(A, 28, slot_of(rt)));
    else put(e, MOV_X(A, rt));
    /* V = the slot's index into pc_state->tlb_attr (hv_tlb_code(slot, table), in the
       TLB layout this translation is for). */
    put(e, UBFM_X(V, A, HV_TLB_PAGE_BITS, HV_TLB_PAGE_BITS + HV_TLB_BITS - 1));
    if (hv_tlb_tmajor) {
        if (table) put(e, 0x91400000u | (uint32_t)(table * 8) << 10 | (uint32_t)V << 5 | V); /* add V, V, #table*32768 */
    } else {
        put(e, 0xd2800000u | ((uint32_t)table << 5) | (uint32_t)T);          /* movz xT, #table */
        put(e, ADD_LSL(V, T, V, 2));                                         /* V = table + slot*4 */
    }
    uint32_t tlb = put_tlb_slot(e, T, A, table);
    put(e, LDR_X(U, T, tlb + (write ? offsetof(HvTlbEntry, write_tag) : offsetof(HvTlbEntry, read_tag))));
    put(e, SUB_X(U, A, U));
    put(e, UBFM_X(U, U, HV_TLB_PAGE_BITS, 63));
    uint32_t miss_tag = e->n;
    put(e, CBNZ_X(U));
    put(e, LDR_X(U, T, tlb + offsetof(HvTlbEntry, addend)));
    put(e, ADD_LSL(A, A, U, 0));                                             /* host address */
    put(e, LDR_X(U, 28, HV_CPU_MAIN_HOST));
    put(e, SUB_X(A, A, U));                                                  /* offset in main RAM */
    put(e, LDR_X(U, 28, HV_CPU_MAIN_SIZE));
    put(e, SUB_X(U, U, A));
    put(e, 0xd1000000u | 1u << 10 | (uint32_t)U << 5 | U);
    put(e, UBFM_X(U, U, 63, 63));                                            /* 1 iff offset >= size */
    uint32_t miss_range = e->n;
    put(e, CBNZ_X(U));
    put(e, LDR_X(U, 28, HV_CPU_MAIN_PA));
    put(e, ADD_LSL(A, A, U, 0));                                             /* guest PA */
    put(e, UBFM_X(A, A, 12, 47));                                            /* PAR: PA[47:12] */
    put(e, UBFM_X(A, A, 52, 51));
    put(e, LDR_X(U, 28, HV_CPU_TLB_ATTR_BASE));
    put(e, 0x38606800u | (uint32_t)V << 16 | (uint32_t)U << 5 | U);          /* ldrb wU, [xU, xV] */
    put(e, UBFM_X(U, U, 8, 7));                                              /* attr << 56 */
    put(e, 0xaa000000u | (uint32_t)U << 16 | (uint32_t)A << 5 | A);          /* orr A, A, U */
    put(e, 0xd2800000u | 0x980u << 5 | (uint32_t)T);                         /* movz T, #0x980 */
    put(e, 0xaa000000u | (uint32_t)T << 16 | (uint32_t)A << 5 | A);          /* orr A, A, T */
    put(e, STR_X(A, 28, HV_CPU_PAR_EL1));
    unspill(e, s, 4);
    uint32_t over = e->n;
    put(e, B_OP);
    uint32_t slow = e->n;
    patch_branch(&e->w[miss_tag], (int64_t)slow - miss_tag);
    patch_branch(&e->w[miss_range], (int64_t)slow - miss_range);
    put(e, B_OP);
    uint32_t oi = e->nool;
    put_ool(e, (Ool){.kind = OOL_SYS, .pc = pc, .insn = insn, .nrestore = 4, .restore = {A, T, U, V}});
    uint32_t join = e->n;
    patch_branch(&e->w[over], (int64_t)join - over);
    e->ool[oi].join = join;
}

/* DC ZVA: zero the 64-byte block holding Xt, on the host's own copy when the
   TLB maps it writable (xnu's bzero does this a million times a second).
   The host's DC ZVA block is 64 bytes too (checked at translation time);
   a miss, a code page or a device takes the SYS helper. */
static int host_zva_is_64(void) {
    static int known = -1;
    if (known < 0) {
        uint64_t dczid;
        __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
        known = (dczid & 0x1f) == 4;
    }
    return known;
}

/* IC IVAU at EL1 (xnu: 100K+ a second), without the helper when the page holds
   no translated code: look the address up like a load, find its host page, and
   check the main RAM's code-page flags. A TLB miss, another RAM region or a
   code page take the helper, which invalidates. */
static void translate_ic_ivau(Emit *e, uint32_t insn, uint64_t pc) {
    HvRam *ram = e->m->main_ram;
    int rt = insn & 0x1f;
    uint32_t used = 1u << rt;
    uint8_t s[3];
    for (int i = 0; i < 3; i++) s[i] = pick(&used);
    int A = s[0], T = s[1], U = s[2];
    spill(e, s, 3);
    if (is_stolen(rt)) put(e, LDR_X(A, 28, slot_of(rt)));
    else put(e, MOV_X(A, rt)); /* rt 31 is XZR here */
    int el_idx = (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t tlb = put_tlb_slot(e, T, A, el_idx);
    put(e, LDR_X(U, T, tlb + offsetof(HvTlbEntry, read_tag))); /* read tag */
    put(e, SUB_X(U, A, U));
    put(e, UBFM_X(U, U, HV_TLB_PAGE_BITS, 63));
    put(e, CBNZ_X(U));
    put_ool(e, (Ool){.kind = OOL_SYS, .pc = pc, .insn = insn, .nrestore = 3, .restore = {A, T, U}});
    uint32_t o1 = e->nool - 1;
    put(e, LDR_X(U, T, tlb + offsetof(HvTlbEntry, addend)));
    put(e, ADD_LSL(A, A, U, 0));                                   /* host address */
    put(e, LDR_X(U, 28, HV_CPU_MAIN_HOST));
    put(e, SUB_X(A, A, U));
    put(e, UBFM_X(A, A, HV_TLB_PAGE_BITS, 63));                    /* page index in the main RAM */
    put(e, UBFM_X(U, A, ram->pages_log2, 63));
    put(e, CBNZ_X(U));                                             /* not in it */
    put_ool(e, (Ool){.kind = OOL_SYS, .pc = pc, .insn = insn, .nrestore = 3, .restore = {A, T, U}});
    uint32_t o2 = e->nool - 1;
    put(e, LDR_X(U, 28, HV_CPU_MAIN_CODEPAGES));
    put(e, 0x38606800u | (uint32_t)A << 16 | (uint32_t)U << 5 | (uint32_t)U); /* ldrb wU, [xU, xA] */
    put(e, CBNZ_X(U) & ~(1u << 31));                               /* cbnz wU: code there */
    put_ool(e, (Ool){.kind = OOL_SYS, .pc = pc, .insn = insn, .nrestore = 3, .restore = {A, T, U}});
    uint32_t o3 = e->nool - 1;
    unspill(e, s, 3);
    e->ool[o1].join = e->ool[o2].join = e->ool[o3].join = e->n;
}

static void translate_dc_zva(Emit *e, uint32_t insn, uint64_t pc) {
    int rt = insn & 0x1f;
    uint32_t used = 1u << rt;
    uint8_t s[3];
    for (int i = 0; i < 3; i++) s[i] = pick(&used);
    int A = s[0], T = s[1], U = s[2];
    spill(e, s, 3);
    if (is_stolen(rt)) put(e, LDR_X(A, 28, slot_of(rt)));
    else put(e, MOV_X(A, rt)); /* rt 31 is XZR here */
    put(e, 0x92400000u | 58u << 16 | 57u << 10 | A << 5 | A); /* and A, A, #~63 */
    int el_idx = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
    uint32_t tlb = put_tlb_slot(e, T, A, el_idx);
    put(e, LDR_X(U, T, tlb + offsetof(HvTlbEntry, write_tag))); /* write tag */
    put(e, SUB_X(U, A, U));
    put(e, UBFM_X(U, U, HV_TLB_PAGE_BITS, 63));
    put(e, CBNZ_X(U));
    put_ool(e, (Ool){.kind = OOL_SYS, .pc = pc, .insn = insn, .nrestore = 3, .restore = {A, T, U}});
    uint32_t slow = e->nool - 1;
    put(e, LDR_X(U, T, tlb + offsetof(HvTlbEntry, addend)));
    put(e, ADD_LSL(A, A, U, 0));
    put(e, 0xd50b7420u | A); /* dc zva, A */
    unspill(e, s, 3);
    e->ool[slow].join = e->n;
}

/* System registers that are plain storage, or host registers that already
   hold the guest's value: MRS/MSR to these need no helper and do not end the
   block. Anything with side effects (DAIF, SPSel writes, the MMU, timers, GIC)
   still goes through the helper. Returns 1 if handled. */
#define SR(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

static void put_load_field(Emit *e, int rt, uint32_t off) {
    if (rt == 31) return;
    if (!is_stolen(rt)) {
        put(e, LDR_X(rt, 28, off));
        return;
    }
    uint8_t s = 15; /* free scratch: the spill below is empty */
    spill(e, &s, 1);
    put(e, LDR_X(s, 28, off));
    put(e, STR_X(s, 28, slot_of(rt)));
    unspill(e, &s, 1);
}

static void put_store_field(Emit *e, int rt, uint32_t off) {
    if (!is_stolen(rt)) {
        put(e, STR_X(rt, 28, off)); /* 31 stores XZR */
        return;
    }
    uint8_t s = 15; /* free scratch: the spill below is empty */
    spill(e, &s, 1);
    put(e, LDR_X(s, 28, slot_of(rt)));
    put(e, STR_X(s, 28, off));
    unspill(e, &s, 1);
}

/* Store the value in host x6 into guest register rt (31 is XZR). */
static void put_result_x6(Emit *e, int rt) {
    if (rt == 31) return;
    if (is_stolen(rt)) put(e, STR_X(6, 28, slot_of(rt)));
    else put(e, MOV_X(rt, 6));
}

/* MRS/MSR of NZCV, FPCR, FPSR: the host registers are the guest's. */
static void put_native_sysreg(Emit *e, uint32_t insn, int read) {
    int rt = insn & 0x1f;
    if (!is_stolen(rt)) {
        put(e, insn);
        return;
    }
    uint8_t s = 15; /* free scratch: the spill below is empty */
    spill(e, &s, 1);
    if (read) {
        put(e, (insn & ~0x1fu) | s);
        put(e, STR_X(s, 28, slot_of(rt)));
    } else {
        put(e, LDR_X(s, 28, slot_of(rt)));
        put(e, (insn & ~0x1fu) | s);
    }
    unspill(e, &s, 1);
}

/* MRS/MSR of a PSTATE bit kept in cpu->pstate_extra at the same position as in the register. */
static void put_pstate_bit(Emit *e, int rt, int bit, int read) {
    uint32_t used = 1u << rt;
    uint8_t s[3];
    for (int i = 0; i < 3; i++) s[i] = pick(&used);
    int t = s[0], u = s[1], v = s[2];
    spill(e, s, 3);
    put(e, LDR_X(t, 28, HV_CPU_PSTATE_EXTRA));
    if (read) {
        put(e, UBFM_X(t, t, bit, bit));                       /* ubfx t, t, #bit, #1 */
        put(e, UBFM_X(t, t, (64 - bit) & 63, 63 - bit));      /* lsl t, t, #bit */
        if (rt != 31) put(e, is_stolen(rt) ? STR_X(t, 28, slot_of(rt)) : MOV_X(rt, t));
    } else {
        int r = rt;
        if (rt == 31) {
            put(e, 0xd2800000u | v);                          /* movz v, #0 */
            r = v;
        } else if (is_stolen(rt)) {
            put(e, LDR_X(v, 28, slot_of(rt)));
            r = v;
        }
        put(e, 0xca000000u | (uint32_t)r << 16 | (uint32_t)t << 5 | (uint32_t)u); /* eor u, t, r */
        put(e, UBFM_X(u, u, bit, bit));                       /* the bit that differs */
        put(e, 0xca000000u | (uint32_t)u << 16 | (uint32_t)bit << 10 | (uint32_t)t << 5 | (uint32_t)t); /* eor t, t, u, lsl #bit */
        put(e, STR_X(t, 28, HV_CPU_PSTATE_EXTRA));
    }
    unspill(e, s, 3);
}

/* A plain 64-bit register kept in the HvCpu that is often written with the value it
   already has (TTBR0/TTBR1_EL1 on context switches): compare and stay inline when it
   matches, otherwise call the helper out of line. The TTBR0 slow path leaves with a
   chainable exit, like the generic MSR path; TTBR1's exits through the dispatcher. */
static void translate_msr_if_changed(Emit *e, uint32_t insn, uint64_t pc, uint32_t off, uint8_t ool_kind) {
    int rt = insn & 0x1f;
    uint32_t used = (rt < 31 && !is_stolen(rt)) ? (1u << rt) : 0;
    uint8_t s[2] = {(uint8_t)pick(&used), 0};
    int need2 = rt != 31 && is_stolen(rt);
    if (need2) s[1] = (uint8_t)pick(&used);
    spill(e, s, need2 ? 2 : 1);
    put(e, LDR_X(s[0], 28, off));
    if (rt != 31) {
        int r = rt;
        if (need2) {
            put(e, LDR_X(s[1], 28, slot_of(rt)));
            r = s[1];
        }
        put(e, 0xca000000u | (uint32_t)r << 16 | (uint32_t)s[0] << 5 | s[0]);
    }
    put(e, CBNZ_X(s[0]));
    put_ool(e, (Ool){.kind = ool_kind, .pc = pc, .insn = insn, .nrestore = (uint8_t)(need2 ? 2 : 1), .restore = {s[0], s[1]}});
    unspill(e, s, need2 ? 2 : 1);
}

/* The commonest PSTATE writes, at EL1, without the helper. DAIF: a masked
   interrupt let through is taken before the next instruction (leave if either
   line is up; the dispatcher sorts out masking). SPSel: the guest SP is the
   host SP, so the switch swaps it with the banked one, then continues through
   the new flags' branch cache. PAN: the bit, then likewise. Returns 0 if not
   handled, 1 if the block carries on, 2 if it ended. */
static int translate_msr_inline(Emit *e, uint32_t insn, uint64_t pc) {
    if (e->m->log >= 3) return 0;
    int el1 = (e->flags & HV_BLOCK_EL1) != 0;
    int imm_form = ((insn >> 19) & 3) == 0;
    uint32_t field = ((insn >> 16) & 7) << 3 | ((insn >> 5) & 7), imm = (insn >> 8) & 0xf;
    uint32_t reg = (insn >> 5) & 0xffff;
    int daif_reg = !imm_form && reg == (3u << 14 | 3u << 11 | 4u << 7 | 2u << 3 | 1u); /* MSR DAIF, Xt */
    int daif = (imm_form && (field == 036 || field == 037)) || daif_reg;
    if (!el1 && !daif) return 0; /* EL0 reaches only DAIFSet/DAIFClr and DAIF, and only with SCTLR_EL1.UMA */
    if (!e->no_ijc && daif) {
        if (!el1) {
            /* EL0 may write DAIF only when SCTLR_EL1.UMA is set; the helper raises the
               undefined instruction otherwise. */
            put(e, LDR_X(6, 28, HV_CPU_SCTLR_EL1));
            put(e, 0x36000000u | (9u << 19) | 6u);                                   /* tbz x6, #9, ool */
            put_ool(e, (Ool){.kind = OOL_MSR, .pc = pc, .insn = insn});
        }
        if (daif_reg) {
            int rt = insn & 0x1f;
            if (rt == 31) put(e, 0xd2800006u);                                        /* movz x6, #0 */
            else if (is_stolen(rt)) put(e, LDR_X(6, 28, slot_of(rt)));
            else put(e, MOV_X(6, rt));
            put(e, 0x92400000u | 58u << 16 | 3u << 10 | 6 << 5 | 6);                 /* and x6, x6, #0x3c0 */
        } else {
            put(e, LDR_X(6, 28, HV_CPU_DAIF));
            put(e, 0xd2800007u | (imm << 6) << 5);                                   /* movz x7, #imm << 6 */
            put(e, (field == 036 ? 0xaa000000u : 0x8a200000u) | 7 << 16 | 6 << 5 | 6); /* orr / bic x6, x6, x7 */
        }
        put(e, STR_X(6, 28, HV_CPU_DAIF));
        if (field != 036 || daif_reg) { /* it may have unmasked something */
            put(e, LDR_X(7, 28, HV_CPU_LINES_PTR));
            put(e, LDR_X(7, 7, 0));                                                  /* irq and fiq lines */
            put(e, CBNZ_X(7));
            put_ool(e, (Ool){.kind = OOL_EXIT, .pc = pc + 4});
        }
        return 1;
    }
    if (!el1) return 0;
    if (!imm_form && reg == SR(3, 0, 1, 0, 0)) {
        /* SCTLR_EL1 writes usually only flip PAC enables (EnIA/IB/DA/DB); only M/DZE/WXN/E0E/EE/UCI
           need the helper (the block flags and the TLB depend on them). */
        int rt = insn & 0x1f;
        uint32_t used = (rt < 31 && !is_stolen(rt)) ? (1u << rt) : 0;
        uint8_t s[3];
        for (int i = 0; i < 3; i++) s[i] = (uint8_t)pick(&used);
        uint8_t V = s[0], C = s[1], M = s[2];
        spill(e, s, 3);
        int r = rt;
        if (rt != 31 && is_stolen(rt)) {
            put(e, LDR_X(V, 28, slot_of(rt)));
            r = V;
        }
        put(e, 0xb2790400u | (uint32_t)r << 5 | V);             /* orr V, r_or_xzr, #0x180 */
        put(e, 0x927af800u | (uint32_t)V << 5 | V);             /* and V, V, #~0x20 */
        put(e, LDR_X(C, 28, HV_CPU_SCTLR_EL1));
        put(e, 0xca000000u | (uint32_t)V << 16 | (uint32_t)C << 5 | C); /* eor C, C, V */
        put(e, 0xd2880020u | M);                                /* movz M, #0x4001: M, DZE */
        put(e, 0xf2a0e100u | M);                                /* movk M, #0x0708, lsl #16: WXN, E0E, EE, UCI */
        put(e, 0x8a000000u | (uint32_t)M << 16 | (uint32_t)C << 5 | C); /* and C, C, M */
        put(e, CBNZ_X(C));
        put_ool(e, (Ool){.kind = OOL_MSR, .pc = pc, .insn = insn, .nrestore = 3, .restore = {V, C, M}});
        put(e, STR_X(V, 28, HV_CPU_SCTLR_EL1));
        unspill(e, s, 3);
        return 1;
    }
    if (!imm_form && reg == SR(3, 0, 2, 0, 1)) {
        /* TTBR1_EL1 is frequently rewritten unchanged on context switches: trap only if it changes. */
        translate_msr_if_changed(e, insn, pc, HV_CPU_TTBR1_EL1, OOL_MSR);
        return 1;
    }
    if (!imm_form && reg == SR(3, 0, 2, 0, 0)) {
        /* TTBR0_EL1 likewise: a same-value write is no process switch, so stay inline; a
           changed one takes the helper and a chainable exit, as the generic MSR path did. */
        translate_msr_if_changed(e, insn, pc, HV_CPU_TTBR0_EL1, OOL_MSR_BRANCH);
        return 1;
    }
    if (e->no_ijc) return 0;
    if (!imm_form && reg == (3u << 14 | 0u << 11 | 4u << 7 | 2u << 3 | 0u)) { /* MSR SPSel, Xt: bit 0 picks, at run time */
        int rt = insn & 0x1f;
        uint32_t flags = e->flags, to_set = 0;
        if (rt != 31) {
            if (is_stolen(rt)) put(e, LDR_X(7, 28, slot_of(rt)));
            else put(e, MOV_X(7, rt));
            to_set = e->n;
            put(e, 0x37000007u);                                                     /* tbnz x7, #0, set (patched) */
        }
        for (uint32_t on = 0; on < (rt == 31 ? 1u : 2u); on++) {
            if (on) patch_branch(&e->w[to_set], (int64_t)e->n - to_set);
            if (!!(flags & HV_BLOCK_SPX) != on) {
                put(e, ADD_SP_TO(6));
                put(e, STR_X(6, 28, on ? HV_CPU_SP_EL0 : HV_CPU_SP_EL1));
                put(e, LDR_X(6, 28, on ? HV_CPU_SP_EL1 : HV_CPU_SP_EL0));
                put(e, 0x910000dfu);                                                 /* mov sp, x6 */
                put(e, on ? 0x52800026u : 0x52800006u);
                put(e, 0xb9000000u | (HV_CPU_SPSEL / 4) << 10 | 28 << 5 | 6);
            }
            put_lit(e, 15, pc + 4);
            e->flags = on ? flags | HV_BLOCK_SPX : flags & ~HV_BLOCK_SPX;
            put_ijc_jump(e, 1);
            e->flags = flags;
        }
        return 2;
    }
    if (imm_form && field == 005) { /* SPSel, #imm */
        uint32_t flags = e->flags, on = imm & 1;
        if (!!(flags & HV_BLOCK_SPX) == on) return 1; /* already so: nothing changes */
        put(e, ADD_SP_TO(6));                                                        /* mov x6, sp */
        put(e, STR_X(6, 28, on ? HV_CPU_SP_EL0 : HV_CPU_SP_EL1));                    /* the one in use goes to its bank */
        put(e, LDR_X(6, 28, on ? HV_CPU_SP_EL1 : HV_CPU_SP_EL0));
        put(e, 0x910000dfu);                                                         /* mov sp, x6 */
        put(e, on ? 0x52800026u : 0x52800006u);                                      /* movz w6, #on */
        put(e, 0xb9000000u | (HV_CPU_SPSEL / 4) << 10 | 28 << 5 | 6);                /* str w6, [x28, #spsel] */
        put_lit(e, 15, pc + 4);
        e->flags = on ? flags | HV_BLOCK_SPX : flags & ~HV_BLOCK_SPX;
        put_ijc_jump(e, 1);
        e->flags = flags;
        return 2;
    }
    if (imm_form && field == 004) { /* PAN, #imm: effective only while UAO is clear */
        uint32_t flags = e->flags, on = imm & 1;
        if (on && (flags & HV_BLOCK_PAN)) return 1; /* raw and effective PAN already set */
        put(e, LDR_X(6, 28, HV_CPU_PSTATE_EXTRA));
        put(e, 0xd2a00807u);                                                         /* movz x7, #0x40, lsl #16: PAN */
        put(e, (on ? 0xaa000000u : 0x8a200000u) | 7 << 16 | 6 << 5 | 6);
        put(e, STR_X(6, 28, HV_CPU_PSTATE_EXTRA));
        if (!on) {
            if (!(flags & HV_BLOCK_PAN)) return 1; /* effective PAN already clear; raw bit cleared */
            put_lit(e, 15, pc + 4);
            e->flags = flags & ~HV_BLOCK_PAN;
            put_ijc_jump(e, 1);
            e->flags = flags;
            return 2;
        }
        /* Setting raw PAN while effective PAN is clear: UAO decides whether the next block
           uses the PAN TLB table. x6 still holds pstate_extra, so test its UAO bit. */
        uint32_t to_cont = e->n;
        put(e, 0x37000000u | (23u << 19) | 6u);                                     /* tbnz x6, #23, cont (patched) */
        put_lit(e, 15, pc + 4);
        e->flags = flags | HV_BLOCK_PAN;
        put_ijc_jump(e, 1);
        e->flags = flags;
        patch_branch(&e->w[to_cont], (int64_t)e->n - to_cont);
        return 1; /* with UAO set, effective PAN stays clear and the block carries on */
    }
    if (imm_form && field == 003) { /* UAO, #imm: changes whether PAN is effective */
        uint32_t flags = e->flags, on = imm & 1;
        put(e, LDR_X(6, 28, HV_CPU_PSTATE_EXTRA));
        put(e, 0xd2a01007u);                                                         /* movz x7, #0x80, lsl #16: UAO */
        put(e, (on ? 0xaa000000u : 0x8a200000u) | 7 << 16 | 6 << 5 | 6);
        put(e, STR_X(6, 28, HV_CPU_PSTATE_EXTRA));
        if (on) {
            if (!(flags & HV_BLOCK_PAN)) return 1; /* effective PAN was already clear */
            put_lit(e, 15, pc + 4);
            e->flags = flags & ~HV_BLOCK_PAN;
            put_ijc_jump(e, 1);
            e->flags = flags;
            return 2;
        }
        if (flags & HV_BLOCK_PAN) return 1; /* UAO was already clear (or PAN is already effective) */
        /* Clearing UAO makes raw PAN effective: test its bit (x6 still holds pstate_extra). */
        uint32_t to_cont = e->n;
        put(e, 0x36000000u | (22u << 19) | 6u);                                     /* tbz x6, #22, cont (patched) */
        put_lit(e, 15, pc + 4);
        e->flags = flags | HV_BLOCK_PAN;
        put_ijc_jump(e, 1);
        e->flags = flags;
        patch_branch(&e->w[to_cont], (int64_t)e->n - to_cont);
        return 1; /* raw PAN clear: effective PAN stays clear and the block carries on */
    }
    return 0;
}

/* The guest's physical counter is the host's mach_absolute_time: the counter
   register the commpage names plus the commpage's offset, read the way libsystem
   does; its virtual counter is that less the CPU's CNTVOFF (the count when the
   machine started). EL0 reads check CNTKCTL_EL1's enables and trap through the
   helper when they are off. */
#define COMMPAGE_TIMEBASE_OFFSET 0xfffffc088ull
#define COMMPAGE_TIMEBASE_TYPE   0xfffffc090ull
static int counter_type(void) {
    static int type = -1;
    if (type < 0) type = *(volatile uint8_t *)(uintptr_t)COMMPAGE_TIMEBASE_TYPE;
    return type;
}

/* The host's counter into r (r is neither x6 nor x7; x6 is the literal's pointer). 0 when the
   commpage names no counter (type 0: the kernel's own path). */
static int put_counter(Emit *e, int r) {
    int type = counter_type();
    if (type == 0) return 0;
    if (type == 1) put(e, 0xd5033fdfu);                                  /* isb; then CNTVCT_EL0 */
    put(e, (type == 1 ? 0xd53be040u : type == 2 ? 0xd53be0c0u : 0xd53cfac0u) | (uint32_t)r);
    put_lit_fixed(e, 6, COMMPAGE_TIMEBASE_OFFSET);
    put(e, LDR_X(6, 6, 0));
    put(e, ADD_LSL(r, r, 6, 0));
    return 1;
}

/* MRS of the generic timer's registers at EL1, the arithmetic read_reg does (sysreg.c): the
   control's ISTATUS (bit 2) is set when enabled and now >= cval, TVAL is cval - now (32 bits),
   and CVAL is the compare value itself. The host's counter is read inline (put_counter). */
static int translate_timer_read(Emit *e, uint32_t reg, int rt) {
    if (rt == 31) return 1;
    int r = is_stolen(rt) ? 15 : rt; /* r is neither x6 nor x7 */
    if (!put_counter(e, r)) return 0;
    int physical = reg == SR(3, 3, 14, 2, 0) || reg == SR(3, 3, 14, 2, 1) || reg == SR(3, 3, 14, 2, 2);
    int ctl = reg == SR(3, 3, 14, 3, 1) || reg == SR(3, 3, 14, 2, 1);
    int tval = reg == SR(3, 3, 14, 3, 0) || reg == SR(3, 3, 14, 2, 0);
    if (tval) {
        put(e, LDR_X(6, 28, physical ? HV_CPU_CNTP_CVAL : HV_CPU_CNTV_CVAL));
        put(e, SUB_X(r, 6, r));                                    /* cval - now */
        if (!physical) {
            put(e, LDR_X(7, 28, HV_CPU_CNTVOFF));
            put(e, ADD_LSL(r, r, 7, 0));                           /* + cntvoff: cval - CNTVCT */
        }
        put(e, UBFM_X(r, r, 0, 31));                               /* the 32-bit write zero-extends */
    } else if (ctl) {
        if (!physical) {
            put(e, LDR_X(7, 28, HV_CPU_CNTVOFF));
            put(e, SUB_X(r, r, 7));                                   /* the virtual counter */
        }
        put(e, LDR_X(6, 28, physical ? HV_CPU_CNTP_CTL : HV_CPU_CNTV_CTL));
        put(e, UBFM_X(6, 6, 0, 1));                                /* ctl & 3 */
        put(e, LDR_X(7, 28, physical ? HV_CPU_CNTP_CVAL : HV_CPU_CNTV_CVAL));
        /* ISTATUS: enabled and now >= cval, without touching the host's NZCV -- which is the guest's NZCV
           while a block runs, and this is a read like any other (SUB/CMP with an S here silently changed a
           condition the guest was about to branch on). A carry out of `cval - now` is now > cval (unsigned)
           and `cval - now - 1` then reaches the borrow, i.e. now >= cval, with only ADD/SUB/AND/ORR/UBFM. */
        put(e, SUB_X(7, 7, r));                                    /* cval - now */
        put(e, 0xd1000000u | 1u << 10 | 7u << 5 | 7);             /* sub x7, x7, #1: no borrow iff now < cval */
        put(e, UBFM_X(7, 7, 63, 63));                                  /* the borrow bit: 1 iff now >= cval */
        put(e, 0x8a000000u | 6u << 16 | 7u << 5 | 7);                 /* and x7, x7, x6: enabled too */
        put(e, UBFM_X(7, 7, 62, 61));                               /* lsl x7, x7, #2 */
        put(e, 0xaa000000u | 7u << 16 | 6u << 5 | 6);                 /* orr x6, x6, x7 */
        put(e, MOV_X(r, 6));
    } else {
        put(e, LDR_X(r, 28, physical ? HV_CPU_CNTP_CVAL : HV_CPU_CNTV_CVAL));
    }
    if (r != rt) put(e, STR_X(r, 28, slot_of(rt)));
    return 1;
}

static int translate_counter(Emit *e, uint32_t insn, uint64_t pc, int physical) {
    if (counter_type() == 0) return 0; /* the kernel's own path: leave it to the helper */
    int rt = insn & 0x1f;
    if (rt == 31) return 1;
    if (!(e->flags & HV_BLOCK_EL1)) {
        put(e, 0xb9400000u | (HV_CPU_EL0_CNT / 4) << 10 | 28 << 5 | 6); /* ldr w6, [x28, #el0_cnt] */
        put(e, 0x36000000u | (physical ? 0u : 1u) << 19 | 6);         /* tbz w6, #enable, helper (patched) */
        put_ool(e, (Ool){.kind = OOL_MRS, .pc = pc, .insn = insn});
    }
    uint32_t slow = e->nool - 1;
    int el0 = !(e->flags & HV_BLOCK_EL1);
    int r = is_stolen(rt) ? 15 : rt;
    put_counter(e, r);
    if (!physical) {
        put(e, LDR_X(6, 28, HV_CPU_CNTVOFF));
        put(e, SUB_X(r, r, 6));
    }
    if (r != rt) put(e, STR_X(r, 28, slot_of(rt)));
    if (el0) e->ool[slow].join = e->n;
    return 1;
}

/* CNTV_TVAL_EL0 write at EL1 on the common path that needs no helper: the timer
   was not fired and the new deadline is not reached yet, so the PPI line stays
   down, and if the timer is enabled the new deadline is not earlier than the old
   one, so cpu->timer_due stays a valid earlier bound for the dispatcher's next
   tick. A disabled/masked timer's write needs only the cval too. Anything else
   (an asserted line to drop, an earlier re-arm, or no host counter offset) goes
   through the helper, which updates the GIC line and timer_due. */
static int translate_timer_tval_write(Emit *e, uint32_t insn, uint64_t pc) {
    if (counter_type() == 0) return 0; /* no commpage counter: leave it to the helper */
    int rt = insn & 0x1f;
    if (rt == 31) put(e, 0xd2800007u);                              /* movz x7, #0 */
    else if (is_stolen(rt)) put(e, LDR_X(7, 28, slot_of(rt)));      /* guest x6/x7/x15/x18/x28 live in the HvCpu */
    else put(e, MOV_X(7, rt));
    put(e, SBFM_X(7, 7, 0, 31));                                    /* sxtw x7, w7: the 32-bit write sign-extends */
    put_counter(e, 15);                                             /* x15 = host counter; x6 is its literal pointer */
    put(e, LDR_X(6, 28, HV_CPU_CNTVOFF));
    put(e, SUB_X(15, 15, 6));                                       /* vnow = host counter - cntvoff */
    put(e, ADD_LSL(7, 15, 7, 0));                                   /* new cval = vnow + sxtw(Xt) */
    put(e, LDR_X(6, 28, HV_CPU_CNTV_CTL));
    put(e, 0xd1000000u | 1u << 10 | 6u << 5 | 6u);                  /* sub x6, x6, #1: 0 iff ctl (0..3) is enabled */
    uint32_t disabled = e->n;
    put(e, CBNZ_X(6));                                              /* disabled or masked: no line change */
    uint32_t slow[4];
    int nslow = 0;
    /* Enabled: neither the old nor the new deadline may have been reached. */
    put(e, LDR_X(6, 28, HV_CPU_CNTV_CVAL));
    put(e, SUB_X(6, 6, 15));
    put(e, 0xd1000000u | 1u << 10 | 6u << 5 | 6u);
    put(e, UBFM_X(6, 6, 63, 63));                                   /* 1 iff vnow >= old cval */
    slow[nslow++] = e->n;
    put(e, CBNZ_X(6));
    put(e, SUB_X(6, 7, 15));
    put(e, 0xd1000000u | 1u << 10 | 6u << 5 | 6u);
    put(e, UBFM_X(6, 6, 63, 63));                                   /* 1 iff vnow >= new cval */
    slow[nslow++] = e->n;
    put(e, CBNZ_X(6));
    /* And the new deadline must not be earlier than the old: timer_due stays an earlier bound. */
    put(e, LDR_X(6, 28, HV_CPU_CNTV_CVAL));
    put(e, SUB_X(6, 6, 7));
    put(e, 0xd1000000u | 1u << 10 | 6u << 5 | 6u);
    put(e, UBFM_X(6, 6, 63, 63));                                   /* 1 iff new cval >= old cval */
    slow[nslow++] = e->n;
    put(e, CBZ_X(6));
    uint32_t over = e->n;
    put(e, B_OP);                                                   /* passed: over the slow call */
    uint32_t slow_entry = e->n;
    for (int i = 0; i < nslow; i++) patch_branch(&e->w[slow[i]], (int64_t)slow_entry - slow[i]);
    put(e, B_OP);
    put_ool(e, (Ool){.kind = OOL_MSR, .pc = pc, .insn = insn});
    uint32_t done = e->n;
    patch_branch(&e->w[over], (int64_t)done - over);
    patch_branch(&e->w[disabled], (int64_t)done - disabled);
    put(e, STR_X(7, 28, HV_CPU_CNTV_CVAL));
    return 1;
}

/* ICC_IAR1_EL1/ICC_IAR0_EL1: no line up (IRQ for IAR1, FIQ for IAR0) reads
   spurious, as hv_sysreg_mrs does without the GIC lock; a pending interrupt
   is acknowledged by hv_gic_fast_entry without the C helper. */
static int translate_icc_iar(Emit *e, uint32_t insn, uint64_t pc, int grp) {
    int rt = insn & 0x1f;
    put(e, LDR_X(6, 28, HV_CPU_LINES_PTR));
    put(e, grp ? 0xb94000c6u : 0xb94004c6u); /* ldr w6, [x6, #0/#4] */
    uint32_t to_spurious = e->n;
    put(e, 0x34000006u); /* cbz w6, spurious */
    put(e, LDR_X(15, 28, HV_CPU_GIC_FAST_FN));
    uint32_t to_slow1 = e->n;
    put(e, CBZ_X(15));   /* no GIC: the helper */
    put(e, STR_X(30, 28, HV_CPU_X(30)));
    put(e, 0xd2800000u | (uint32_t)(grp ? HV_GIC_OP_IAR1 : HV_GIC_OP_IAR0) << 5 | 6u); /* movz x6, #op */
    put(e, BLR_X(15));
    put(e, LDR_X(30, 28, HV_CPU_X(30)));
    put(e, 0x910004c7u); /* add x7, x6, #1: 0 iff hv_gic_fast_entry asked for the helper */
    uint32_t to_slow2 = e->n;
    put(e, CBZ_X(7));
    put_result_x6(e, rt);
    uint32_t to_join = e->n;
    put(e, B_OP);
    uint32_t slow = e->n;
    patch_branch(&e->w[to_slow1], (int64_t)slow - to_slow1);
    patch_branch(&e->w[to_slow2], (int64_t)slow - to_slow2);
    put(e, B_OP);
    put_ool(e, (Ool){.kind = OOL_MRS, .pc = pc, .insn = insn});
    patch_branch(&e->w[to_spurious], (int64_t)e->n - to_spurious);
    put_const_to(e, rt, 1023);
    uint32_t join = e->n;
    patch_branch(&e->w[to_join], (int64_t)join - to_join);
    e->ool[e->nool - 1].join = join;
    return 1;
}

/* ICC_EOIR1_EL1/ICC_EOIR0_EL1: a spurious EOI (1023) touches no GIC state;
   an in-range one drops its priority and recomputes the lines in
   hv_gic_fast_entry. */
static int translate_icc_eoir(Emit *e, uint32_t insn, uint64_t pc, int grp) {
    int r = insn & 0x1f;
    if (r == 31) put(e, 0xd2800006u); /* movz x6, #0 */
    else if (is_stolen(r)) put(e, LDR_X(6, 28, slot_of(r)));
    else put(e, MOV_X(6, r));
    put(e, UBFM_X(6, 6, 0, 23));                                    /* ubfx x6, x6, #0, #23 */
    put(e, 0xd1000000u | 1023u << 10 | 6u << 5 | 7u);               /* sub x7, x6, #1023 */
    uint32_t to_join = e->n;
    put(e, CBZ_X(7));                                               /* spurious: join */
    put(e, LDR_X(15, 28, HV_CPU_GIC_FAST_FN));
    uint32_t to_slow1 = e->n;
    put(e, CBZ_X(15));
    put(e, STR_X(30, 28, HV_CPU_X(30)));
    put(e, MOV_X(7, 6));
    put(e, 0xd2800000u | (uint32_t)(grp ? HV_GIC_OP_EOIR1 : HV_GIC_OP_EOIR0) << 5 | 6u); /* movz x6, #op */
    put(e, BLR_X(15));
    put(e, LDR_X(30, 28, HV_CPU_X(30)));
    put(e, 0x910004c7u); /* add x7, x6, #1 */
    uint32_t to_slow2 = e->n;
    put(e, CBZ_X(7));
    uint32_t over = e->n;
    put(e, B_OP);
    uint32_t slow = e->n;
    patch_branch(&e->w[to_slow1], (int64_t)slow - to_slow1);
    patch_branch(&e->w[to_slow2], (int64_t)slow - to_slow2);
    put(e, B_OP);
    put_ool(e, (Ool){.kind = OOL_MSR_JOIN, .pc = pc, .insn = insn});
    uint32_t join = e->n;
    patch_branch(&e->w[to_join], (int64_t)join - to_join);
    patch_branch(&e->w[over], (int64_t)join - over);
    e->ool[e->nool - 1].join = join;
    put_branch_exit(e, pc + 4, 0);
    return 2;
}

/* Returns 0 if not handled, 1 if handled and the block carries on, 2 if handled and the
   block ended (the exit has been emitted). */
static int translate_sysreg_inline(Emit *e, uint32_t insn, uint64_t pc) {
    if (((insn >> 19) & 3) == 0 || e->m->log >= 3) return 0; /* MSR (immediate) or sysreg trace */
    int read = (insn >> 21) & 1, rt = insn & 0x1f;
    uint32_t reg = (insn >> 5) & 0xffff;
    int el1 = (e->flags & HV_BLOCK_EL1) != 0, spx = (e->flags & HV_BLOCK_SPX) != 0;
    int fp_ok = !(e->flags & HV_BLOCK_FPOFF);
    switch (reg) {
    case SR(3, 3, 14, 0, 2): /* CNTVCT_EL0 */
    case SR(3, 3, 14, 0, 6): /* CNTVCTSS_EL0 */
    case SR(3, 3, 14, 0, 1): /* CNTPCT_EL0 */
    case SR(3, 3, 14, 0, 5): /* CNTPCTSS_EL0 */
        if (!read) return 0;
        return translate_counter(e, insn, pc, reg == SR(3, 3, 14, 0, 1) || reg == SR(3, 3, 14, 0, 5));
    case SR(3, 3, 14, 3, 0): /* CNTV_TVAL_EL0 */
        if (!el1) return 0; /* EL0 is gated by CNTKCTL and leaves them to the helper */
        if (!read) return translate_timer_tval_write(e, insn, pc);
        return translate_timer_read(e, reg, rt);
    case SR(3, 3, 14, 3, 1): /* CNTV_CTL_EL0 */
    case SR(3, 3, 14, 2, 0): /* CNTP_TVAL_EL0 */
    case SR(3, 3, 14, 2, 1): /* CNTP_CTL_EL0 */
    case SR(3, 3, 14, 2, 2): /* CNTP_CVAL_EL0 */
        if (!read || !el1) return 0; /* other writes and EL0 leave them to the helper */
        return translate_timer_read(e, reg, rt);
    case SR(3, 3, 4, 2, 0): /* NZCV */
        put_native_sysreg(e, insn, read);
        return 1;
    case SR(3, 3, 4, 4, 0): /* FPCR */
    case SR(3, 3, 4, 4, 1): /* FPSR */
        if (!fp_ok) return 0; /* traps: leave it to the helper */
        put_native_sysreg(e, insn, read);
        return 1;
    case SR(3, 3, 13, 0, 2): /* TPIDR_EL0 */
        if (read) put_load_field(e, rt, HV_CPU_TPIDR_EL0);
        else put_store_field(e, rt, HV_CPU_TPIDR_EL0);
        return 1;
    case SR(3, 3, 13, 0, 3): /* TPIDRRO_EL0: EL0 may only read it */
        if (read) put_load_field(e, rt, HV_CPU_TPIDRRO_EL0);
        else if (el1) put_store_field(e, rt, HV_CPU_TPIDRRO_EL0);
        else return 0;
        return 1;
    case SR(3, 0, 13, 0, 4): /* TPIDR_EL1 */
    case SR(3, 0, 13, 0, 1): /* CONTEXTIDR_EL1 */
    case SR(3, 0, 4, 0, 1):  /* ELR_EL1 */
    case SR(3, 0, 4, 0, 0):  /* SPSR_EL1 */
    case SR(3, 0, 5, 2, 0):  /* ESR_EL1 */
    case SR(3, 0, 6, 0, 0):  /* FAR_EL1 */
    case SR(3, 0, 7, 4, 0):  /* PAR_EL1 */
    case SR(3, 0, 1, 0, 1):  /* ACTLR_EL1 */
    case SR(3, 0, 10, 3, 0): /* AMAIR_EL1 */
    case SR(2, 0, 0, 2, 2): { /* MDSCR_EL1 */
        if (!el1) return 0;
        uint32_t off = reg == SR(3, 0, 13, 0, 4) ? HV_CPU_TPIDR_EL1
                     : reg == SR(3, 0, 13, 0, 1) ? HV_CPU_CONTEXTIDR_EL1
                     : reg == SR(3, 0, 4, 0, 1)  ? HV_CPU_ELR_EL1
                     : reg == SR(3, 0, 4, 0, 0)  ? HV_CPU_SPSR_EL1
                     : reg == SR(3, 0, 5, 2, 0)  ? HV_CPU_ESR_EL1
                     : reg == SR(3, 0, 6, 0, 0)  ? HV_CPU_FAR_EL1
                     : reg == SR(3, 0, 7, 4, 0)  ? HV_CPU_PAR_EL1
                     : reg == SR(3, 0, 1, 0, 1)  ? HV_CPU_ACTLR_EL1
                     : reg == SR(3, 0, 10, 3, 0) ? HV_CPU_AMAIR_EL1
                                                 : HV_CPU_MDSCR_EL1;
        if (read) put_load_field(e, rt, off);
        else put_store_field(e, rt, off);
        return 1;
    }
    case SR(3, 0, 12, 0, 0): /* VBAR_EL1 (writes clear low 11 bits) */
        if (!el1) return 0;
        if (read) put_load_field(e, rt, HV_CPU_VBAR_EL1);
        else if (rt == 31) put_store_field(e, 31, HV_CPU_VBAR_EL1);
        else {
            uint8_t s = 15;
            spill(e, &s, 1);
            int r = rt;
            if (is_stolen(rt)) {
                put(e, LDR_X(s, 28, slot_of(rt)));
                r = s;
            }
            put(e, 0x9275d000u | (uint32_t)r << 5 | s); /* and s, r, #~0x7ff */
            put(e, STR_X(s, 28, HV_CPU_VBAR_EL1));
            unspill(e, &s, 1);
        }
        return 1;
    case SR(3, 0, 14, 1, 0): /* CNTKCTL_EL1 (also mirrors EL0 enables in el0_cnt) */
        if (!el1) return 0;
        if (read) put_load_field(e, rt, HV_CPU_CNTKCTL_EL1);
        else {
            put_store_field(e, rt, HV_CPU_CNTKCTL_EL1);
            if (rt == 31) {
                put(e, 0xb9000000u | (HV_CPU_EL0_CNT / 4) << 10 | 28u << 5 | 31u);
            } else {
                uint8_t s = 15;
                spill(e, &s, 1);
                int r = rt;
                if (is_stolen(rt)) {
                    put(e, LDR_X(s, 28, slot_of(rt)));
                    r = s;
                }
                put(e, 0x12000400u | (uint32_t)r << 5 | s); /* and w15, wR, #3 */
                put(e, 0xb9000000u | (HV_CPU_EL0_CNT / 4) << 10 | 28u << 5 | s);
                unspill(e, &s, 1);
            }
        }
        return 1;
    /* Plain storage, seen often in a phone's --stats (macOS 27.2, per second): TTBR0_EL1 reads 8.4K (its writes
       switch address spaces and stay in the helper), CONTEXTIDR_EL1 writes 7.4K (each also ended its block; it is
       inlined with the EL1 group above), DCZID_EL0 reads 2.4K and is the constant 4. Both fields fit one LDR/STR's
       unsigned offset (0x520 and 0x530 against 32760), so no far-field base register is needed. */
    case SR(3, 0, 1, 0, 0):  /* SCTLR_EL1 (writes use translate_msr_inline) */
    case SR(3, 0, 2, 0, 0):  /* TTBR0_EL1 (writes switch process) */
    case SR(3, 0, 2, 0, 1):  /* TTBR1_EL1 (writes use translate_msr_inline) */
    case SR(3, 0, 2, 0, 2):  /* TCR_EL1 (writes flush TLB) */
    case SR(3, 0, 10, 2, 0): /* MAIR_EL1 (writes flush TLB) */
    case SR(3, 0, 1, 0, 2):  /* CPACR_EL1 (writes change block FP flags) */
    case SR(3, 0, 0, 0, 5):  /* MPIDR_EL1 */
    case SR(3, 3, 14, 3, 2): { /* CNTV_CVAL_EL0 (EL0 gated by CNTKCTL, writes arm timer) */
        if (!read || !el1) return 0;
        uint32_t off = reg == SR(3, 0, 1, 0, 0)  ? HV_CPU_SCTLR_EL1
                     : reg == SR(3, 0, 2, 0, 0)  ? HV_CPU_TTBR0_EL1
                     : reg == SR(3, 0, 2, 0, 1)  ? HV_CPU_TTBR1_EL1
                     : reg == SR(3, 0, 2, 0, 2)  ? HV_CPU_TCR_EL1
                     : reg == SR(3, 0, 10, 2, 0) ? HV_CPU_MAIR_EL1
                     : reg == SR(3, 0, 1, 0, 2)  ? HV_CPU_CPACR_EL1
                     : reg == SR(3, 0, 0, 0, 5)  ? HV_CPU_MPIDR
                                                 : HV_CPU_CNTV_CVAL;
        put_load_field(e, rt, off);
        return 1;
    }
    case SR(3, 0, 0, 0, 0): /* MIDR_EL1 */
        if (!read || !el1) return 0;
        put_const_to(e, rt, HV_MIDR);
        return 1;
    case SR(2, 0, 1, 1, 4): /* OSLSR_EL1 */
        if (!read || !el1) return 0;
        put_const_to(e, rt, 0x8);
        return 1;
    case SR(3, 3, 0, 0, 7): /* DCZID_EL0 */
        if (!read) return 0;
        put_const_to(e, rt, 4);
        return 1;
    case SR(3, 3, 0, 0, 1): /* CTR_EL0 */
        if (!read) return 0;
        if (!el1) {
            put(e, LDR_X(6, 28, HV_CPU_SCTLR_EL1));
            put(e, 0x36000000u | (15u << 19) | 6); /* tbz x6, #15, ool (UCT) */
            put_ool(e, (Ool){.kind = OOL_MRS, .pc = pc, .insn = insn});
            uint32_t slow = e->nool - 1;
            put_const_to(e, rt, hv_ctr_el0());
            e->ool[slow].join = e->n;
        } else {
            put_const_to(e, rt, hv_ctr_el0());
        }
        return 1;
    case SR(3, 3, 14, 0, 0): /* CNTFRQ_EL0 */
        if (!read) return 0;
        if (!el1) {
            put(e, 0xb9400000u | (HV_CPU_EL0_CNT / 4) << 10 | 28 << 5 | 6); /* ldr w6, [x28, #el0_cnt] */
            put(e, 0x34000006u);                                             /* cbz w6, ool */
            put_ool(e, (Ool){.kind = OOL_MRS, .pc = pc, .insn = insn});
            uint32_t slow = e->nool - 1;
            put_const_to(e, rt, HV_CNTFRQ);
            e->ool[slow].join = e->n;
        } else {
            put_const_to(e, rt, HV_CNTFRQ);
        }
        return 1;
    case SR(3, 0, 4, 2, 3): /* PAN: its value comes from pstate_extra; blocks carry the effective state */
        if (!read || !el1) return 0;
        put_pstate_bit(e, rt, 22, 1);
        return 1;
    case SR(3, 0, 4, 2, 4): /* UAO: reads inline; a write leaves the block for the dispatcher's flags */
        if (!el1) return 0;
        if (read) {
            put_pstate_bit(e, rt, 23, 1);
            return 1;
        }
        put_pstate_bit(e, rt, 23, 0);
        put_exit(e, pc + 4);
        return 2;
    case SR(3, 0, 4, 1, 0): /* SP_EL0: only while it is banked (SPSel = 1) */
        if (!el1 || !spx) return 0;
        if (read) put_load_field(e, rt, HV_CPU_SP_EL0);
        else put_store_field(e, rt, HV_CPU_SP_EL0);
        return 1;
    case SR(3, 3, 4, 2, 1): /* DAIF: EL1, or EL0 with SCTLR_EL1.UMA (the helper raises UNDEF otherwise) */
        if (!read) return 0;
        if (el1) {
            put_load_field(e, rt, HV_CPU_DAIF);
            return 1;
        }
        put(e, LDR_X(6, 28, HV_CPU_SCTLR_EL1));
        put(e, 0x36000000u | (9u << 19) | 6u); /* tbz x6, #9, ool */
        put_ool(e, (Ool){.kind = OOL_MRS, .pc = pc, .insn = insn});
        {
            uint32_t slow = e->nool - 1;
            put_load_field(e, rt, HV_CPU_DAIF);
            e->ool[slow].join = e->n;
        }
        return 1;
    case SR(3, 0, 12, 11, 5): { /* ICC_SGI1R_EL1 write: hv_gic_fast_entry latches the SGI when every
                                   target's line is already up; otherwise the helper does the delivery. */
        if (read || !el1 || e->no_ijc) return 0;
        int r = insn & 0x1f;
        if (r == 31) put(e, 0xd2800000u | 7u); /* movz x7, #0 */
        else if (is_stolen(r)) put(e, LDR_X(7, 28, slot_of(r)));
        else put(e, MOV_X(7, r));
        put(e, LDR_X(15, 28, HV_CPU_GIC_FAST_FN));
        uint32_t to_slow1 = e->n;
        put(e, CBZ_X(15));
        put(e, STR_X(30, 28, HV_CPU_X(30)));
        put(e, 0xd2800000u | (uint32_t)HV_GIC_OP_SGI << 5 | 6u); /* movz x6, #HV_GIC_OP_SGI */
        put(e, BLR_X(15));
        put(e, LDR_X(30, 28, HV_CPU_X(30)));
        put(e, 0x910004c7u); /* add x7, x6, #1: 0 iff the helper is needed */
        uint32_t to_slow2 = e->n;
        put(e, CBZ_X(7));
        uint32_t over = e->n;
        put(e, B_OP);
        uint32_t slow = e->n;
        patch_branch(&e->w[to_slow1], (int64_t)slow - to_slow1);
        patch_branch(&e->w[to_slow2], (int64_t)slow - to_slow2);
        put(e, B_OP);
        put_ool(e, (Ool){.kind = OOL_MSR_JOIN, .pc = pc, .insn = insn});
        uint32_t join = e->n;
        patch_branch(&e->w[over], (int64_t)join - over);
        e->ool[e->nool - 1].join = join;
        put_branch_exit(e, pc + 4, 0);
        return 2;
    }
    case SR(3, 0, 12, 12, 0): /* ICC_IAR1_EL1 */
    case SR(3, 0, 12, 8, 0):  /* ICC_IAR0_EL1 */
        if (!read || !el1) return 0;
        return translate_icc_iar(e, insn, pc, reg == SR(3, 0, 12, 12, 0));
    case SR(3, 0, 12, 12, 1): /* ICC_EOIR1_EL1 */
    case SR(3, 0, 12, 8, 1):  /* ICC_EOIR0_EL1 */
        if (read || !el1 || e->no_ijc) return 0;
        return translate_icc_eoir(e, insn, pc, reg == SR(3, 0, 12, 12, 1));
    case SR(3, 0, 4, 2, 0): /* SPSel */
        if (!read || !el1) return 0;
        put_const_to(e, rt, (uint64_t)spx);
        return 1;
    case SR(3, 0, 4, 2, 2): /* CurrentEL */
        if (!read || !el1) return 0;
        put_const_to(e, rt, 4);
        return 1;
    case SR(3, 3, 4, 2, 5): /* DIT: one bit of PSTATE, nothing depends on it here */
    case SR(3, 3, 4, 2, 6): /* SSBS */
        put_pstate_bit(e, rt, reg == SR(3, 3, 4, 2, 5) ? 24 : 12, read);
        return 1;
    default:
        break;
    }
    if (el1) {
        uint32_t op0 = reg >> 14, op1 = (reg >> 11) & 7, crn = (reg >> 7) & 15, crm = (reg >> 3) & 15;
        /* PAuth keys (CRn 2, CRm 1..3), Debug (op0 2: MDSCR/OSLSR handled above), PMU (op0 3, CRn 9), Apple impdef (op0 3, CRn 15). */
        int pauth = op0 == 3 && op1 == 0 && crn == 2 && crm >= 1 && crm <= 3;
        int debug = op0 == 2;
        int pmu = op0 == 3 && crn == 9;
        int impdef = op0 == 3 && crn == 15 && !e->m->log;
        if (pauth || debug || pmu || impdef) {
            if (read) put_const_to(e, rt, 0);
            return 1;
        }
    }
    return 0;
}

static int is_fp_insn(uint32_t insn) {
    uint32_t op0 = (insn >> 25) & 0xf;
    if ((op0 & 0x7) == 0x7) return 1;                        /* SIMD and FP data processing */
    if ((op0 & 0x5) == 0x4 && ((insn >> 26) & 1)) return 1;  /* SIMD and FP loads and stores */
    return 0;
}

/* Returns 1 if the instruction ends the block. */
static int translate_one(Emit *e, uint32_t insn, uint64_t pc) {
    /* Account compatibility: this one instruction (CSET w8, ne) is the verified vmm-present sysctl
       handler's guarded answer. The machine's matcher decides, for this exact PC only, and nothing
       is changed if the handler's shape and key string are not the vmm-present ones. */
    if (insn == 0x1a9f07e8 && (e->flags & HV_BLOCK_EL1) && e->cpu && e->m->compat_match &&
        e->m->compat_match(e->cpu, pc)) {
        put_helper(e, pc, insn, HV_OP_COMPAT);
        return 0;
    }
    HvInsnKind kind = hv_classify(insn);
    e->mem_live = e->copy_live;
    if (kind != HV_INSN_COPY) e->copy_live = 0;
    if ((e->flags & HV_BLOCK_FPOFF) && kind != HV_INSN_UNDEFINED && is_fp_insn(insn)) {
        put_helper(e, pc, insn, HV_OP_FPTRAP);
        return 1;
    }
    switch (kind) {
    case HV_INSN_COPY:
        if (insn == 0xd503201fu || (insn & 0xfffffc1fu) == 0xd503241fu) { /* NOP, BTI: no state */
            e->u_live = e->u_prev; /* emits nothing: host x15 still holds the group's addend */
            return 0;
        }
        if (!translate_copy(e, insn)) e->u_live = e->u_prev; /* a plain copy leaves host x15 alone */
        return 0;
    case HV_INSN_PCREL:
        translate_pcrel(e, insn, pc);
        return 0;
    case HV_INSN_BRANCH:
        return translate_branch(e, insn, pc);
    case HV_INSN_BRANCH_REG:
        translate_branch_reg(e, insn, pc);
        return 1;
    case HV_INSN_PAC:
        translate_pac(e, insn);
        return 0;
    case HV_INSN_PREFETCH:
        e->u_live = e->u_prev; /* emits nothing */
        return 0;
    case HV_INSN_LOAD_LITERAL:
    case HV_INSN_MEMORY:
        translate_mem(e, insn, pc);
        return 0;
    case HV_INSN_SYSREG: {
        int sr = translate_sysreg_inline(e, insn, pc);
        if (sr) return sr - 1; /* 1: carries on, 2: the block ended */
        if (((insn >> 21) & 1) && ((insn >> 19) & 3)) { /* MRS */
            put_helper(e, pc, insn, HV_OP_MRS);
            return 0;
        }
        {
            int r = translate_msr_inline(e, insn, pc);
            if (r) return r - 1; /* 1: carries on, 2: the block ended */
        }
        put_helper(e, pc, insn, HV_OP_MSR); /* state blocks depend on may change */
        if (((insn >> 19) & 3) == 0 && (e->flags & HV_BLOCK_EL1)) {
            /* MSR SPSel, #imm at EL1: the flags of the next block are known, so
               go to it through that flags' indirect-branch cache instead of the dispatcher. */
            uint32_t op1 = (insn >> 16) & 7, op2 = (insn >> 5) & 7, imm = (insn >> 8) & 1;
            uint32_t bit = op1 == 0 && op2 == 5 ? HV_BLOCK_SPX : 0;
            if (bit) {
                uint32_t flags = e->flags;
                put_lit(e, 15, pc + 4);
                e->flags = imm ? flags | bit : flags & ~bit;
                put_ijc_jump(e, 1);
                e->flags = flags;
                return 1;
            }
        }
        {
            /* Writes blocks are translated against (the flags: FP enable, PAN,
               SPSel) or that change translation leave for the dispatcher. The
               rest carry on: DAIF writes inside the block (the helper asks to
               leave if an interrupt is now due), others through a chainable exit,
               which still notices exit_req. */
            uint32_t reg = (insn >> 5) & 0xffff;
#define SR(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))
            int imm_form = ((insn >> 19) & 3) == 0;
            uint32_t field = ((insn >> 16) & 7) << 3 | ((insn >> 5) & 7);
            if ((imm_form && (field == 036 || field == 037)) || (!imm_form && reg == SR(3, 3, 4, 2, 1))) {
                /* An interrupt this let through is taken before the next instruction. */
                put(e, 0xb9400000u | (HV_CPU_EXIT_REQ / 4) << 10 | 28 << 5 | 6); /* ldr w6, [x28, #exit_req] */
                put(e, 0x35000000u | 6);                                         /* cbnz w6, out of line */
                put_ool(e, (Ool){.kind = OOL_EXIT, .pc = pc + 4});
                return 0;
            }
            if (!imm_form && reg == SR(3, 0, 4, 2, 0) && (e->flags & HV_BLOCK_EL1) && !e->no_ijc) {
                /* MSR SPSel, Xt at EL1: bit 0 of Xt picks the next block's flags, so pick the
                   cache at run time (the immediate form knows it now). */
                int rt = insn & 0x1f, r = rt;
                if (rt != 31 && is_stolen(rt)) {
                    put(e, LDR_X(15, 28, slot_of(rt)));
                    r = 15;
                }
                uint32_t flags = e->flags, to_set = 0;
                if (rt != 31) {
                    to_set = e->n;
                    put(e, 0x37000000u | (uint32_t)r); /* tbnz xr, #0, set (patched below) */
                }
                for (int set = 0; set < (rt == 31 ? 1 : 2); set++) {
                    if (set) patch_branch(&e->w[to_set], (int64_t)e->n - to_set);
                    put_lit(e, 15, pc + 4);
                    e->flags = set ? flags | HV_BLOCK_SPX : flags & ~HV_BLOCK_SPX;
                    put_ijc_jump(e, 1);
                    e->flags = flags;
                }
                return 1;
            }
            /* TTBR0 (a process switch) and SCTLR carry on too: the indirect-branch
               cache reads the new salt at run time, and a change that matters to
               chained exits sets exit_req. */
            if (!imm_form && reg != SR(3, 0, 1, 0, 2) && reg != SR(3, 0, 4, 2, 3) && reg != SR(3, 0, 4, 2, 4) &&
                reg != SR(3, 0, 4, 2, 0) && reg != SR(3, 0, 2, 0, 1) && reg != SR(3, 0, 2, 0, 2) && !e->no_ijc) {
                put_branch_exit(e, pc + 4, 0);
                return 1;
            }
#undef SR
        }
        put_exit(e, pc + 4);
        return 1;
    }
    case HV_INSN_SYS: {
        uint32_t crn = (insn >> 12) & 0xf, crm = (insn >> 8) & 0xf, op1 = (insn >> 16) & 7, op2 = (insn >> 5) & 7;
        /* Data-cache maintenance by VA or set/way: memory here is coherent, so
           there is nothing to do. DC ZVA writes memory and AT translates, so
           those still go to the helper. */
        int dc_zva = op1 == 3 && crm == 4 && op2 == 1;
        int at = crm == 8 || crm == 9;
        /* At EL0, DC ZVA needs SCTLR_EL1.DZE and the other cache maintenance needs UCI: when
           either is off, the helper raises the undefined instruction the guest takes. */
        int zva_ok = (e->flags & HV_BLOCK_EL1) || (e->flags & HV_BLOCK_DZE);
        int cm_ok = (e->flags & HV_BLOCK_EL1) || (e->flags & HV_BLOCK_UCI);
        if (crn == 7 && cm_ok && crm != 1 && crm != 5 && !dc_zva && !at) return 0;
        if (dc_zva && zva_ok && !e->slow_mem && host_zva_is_64()) {
            translate_dc_zva(e, insn, pc);
            return 0;
        }
        if (crn == 7 && cm_ok && op1 == 3 && crm == 5 && op2 == 1 && !hv_ic_ivau_drops()) return 0; /* IC IVAU: nothing to do, see there */
        if (crn == 7 && op1 == 3 && crm == 5 && op2 == 1 && (e->flags & HV_BLOCK_EL1) && !e->slow_mem && e->m->main_ram) {
            translate_ic_ivau(e, insn, pc);
            return 0;
        }
        if (crn == 7 && op1 == 0 && crm == 8 && op2 <= 3 && (e->flags & HV_BLOCK_EL1)) {
            translate_at(e, insn, pc, op2);
            return 0;
        }
        put_helper(e, pc, insn, HV_OP_SYS);
        /* DC and AT continue, and so does IC IVAU: invalidating code sets exit_req,
           so the block leaves at its next exit if it mattered. So do TLBIs: the
           helper leaves itself when one may cover the page this block runs from
           (see hv_helper). IC IALLU leaves. */
        if (crn == 7 && ((crm != 1 && crm != 5) || (op1 == 3 && crm == 5 && op2 == 1))) return 0;
        static int tlbi_leaves = -1; /* HV_TLBI_LEAVES: every TLBI ends its block, as before */
        if (tlbi_leaves < 0) tlbi_leaves = getenv("HV_TLBI_LEAVES") != NULL;
        if (crn == 8 && !e->no_ijc && !tlbi_leaves) return 0;
        put_exit(e, pc + 4);
        return 1;
    }
    case HV_INSN_BARRIER: {
        uint32_t op2 = (insn >> 5) & 7;
        if (op2 == 2) { /* CLREX: nothing left on the monitor */
            put(e, 0x92800006u);                                  /* movn x6, #0 */
            put(e, STR_X(6, 28, HV_CPU_EXCL_ADDR));
            return 0;
        }
        if (op2 == 6) { /* ISB: later instructions must see earlier system register writes */
            /* Writes that change how blocks are translated already left. What is
               left to synchronise is code invalidation, which sets exit_req: the
               chainable exit checks it. */
            if (e->no_ijc) put_exit(e, pc + 4);
            else put_branch_exit(e, pc + 4, 0);
            return 1;
        }
        if (op2 == 4) {
            /* DSB: completes once any broadcast TLBI this CPU posted has been acknowledged on the
               other CPUs (HV_TLBI_DEFER). Nothing pending is the common case: one load and one test
               inline, then the guest's own DSB. Pending takes the out-of-line helper HV_OP_BARRIER,
               which waits and issues the barrier. */
            put(e, LDR_X(15, 28, HV_CPU_TLBI_PEND));
            uint32_t br = e->n;
            put(e, 0x35000000u | 15u); /* cbnz w15, slow */
            put(e, insn);              /* fast: the DSB itself */
            uint32_t over = e->n;
            put(e, B_OP);
            uint32_t slow = e->n;
            patch_branch(&e->w[br], (int64_t)slow - br);
            put_helper(e, pc, insn, HV_OP_BARRIER);
            patch_branch(&e->w[over], (int64_t)e->n - over);
            return 0;
        }
        put(e, insn); /* DMB, SB */
        return 0;
    }
    case HV_INSN_WAIT:
        if (((insn >> 5) & 7) == 3 || ((insn >> 12) & 0xf) == 1) {
            put_helper(e, pc, insn, HV_OP_WFI); /* WFI, WFIT, WFET: the helper always leaves the block */
            return 1;
        }
        /* WFE: waiting for another CPU; the helper waits for the monitored word, then the block goes on */
        put_helper(e, pc, insn, HV_OP_WFE);
        if (e->no_ijc) put_exit(e, pc + 4);
        else put_branch_exit(e, pc + 4, 0); /* checks exit_req: the wait may have ended for a request */
        return 1;
    case HV_INSN_EXCEPTION:
        put_helper(e, pc, insn, HV_OP_EXCEPTION);
        if ((insn & 0xffe0001f) == 0xd4000002 && (e->flags & HV_BLOCK_EL1)) return 0; /* HVC returns like a call */
        put_exit(e, pc + 4);
        return 1;
    case HV_INSN_ERET:
        put_helper(e, pc, insn, HV_OP_ERET);
        put_exit(e, pc + 4);
        return 1;
    case HV_INSN_UNDEFINED:
        put_helper(e, pc, insn, HV_OP_UNDEF);
        put_exit(e, pc + 4);
        return 1;
    }
    return 1;
}

static void patch_branch(uint32_t *w, int64_t off) {
    uint32_t op = *w;
    if ((op & 0x7c000000) == B_OP) *w = (op & 0xfc000000) | (off & 0x3ffffff);
    else if ((op & 0x7e000000) == 0x36000000) *w = (op & ~(0x3fffu << 5)) | (uint32_t)(off & 0x3fff) << 5;
    else *w = (op & ~(0x7ffffu << 5)) | (uint32_t)(off & 0x7ffff) << 5; /* B.cond, CBZ, LDR literal */
}

/* The hot-part branch at `at` to the next cold word. TBZ and TBNZ reach only 32 KB, so they
   go through one word at the end of the hot part. */
static uint32_t link_site(Emit *e, uint32_t at) {
    if (!e->flat && (e->hot[at] & 0x7e000000) == 0x36000000) {
        uint32_t v = e->other_n++;
        if (v < MAX_WORDS) e->hot[v] = B_OP;
        patch_branch(&e->hot[at], (int64_t)v - at);
        at = v;
    }
    link_here(e, at, 0);
    return at;
}

/* The code-page store island (HV_SMC_ISLAND): the SMC check hv_code_written makes before and
   after a kept write, executed in the block instead of in the helper. Entered from the hot part's
   failed write tag check (the branch at o->at): the entry's tag is the code-page sentinel, and the
   write lands inside the page, on no noted part, with no translation of the page under way. Then
   the store runs here, the pair is read again (bits appeared, or a translation started: the helper
   drops), and the block goes on at o->join. Every other way out falls through to the refill stub
   that follows, which sorts the access out as it always did. The island leaves x6, x7 and x15
   whatever it likes (guest x6, x7 and x15 live in the HvCpu, and A/T/U are this access's own
   scratch: the join is after the hot part's unspill, which restores them).
   The pair loads are LDAR, so a translator's xlating++ before the page's code was read is seen
   here as hv_code_written sees it; the writer (protect_write_tag, tlb_fill) puts the pair in
   place before the tag's release store, so an island that accepts the tag cannot read a stale
   pair. The re-read after the store closes the race the before check opened: a translator that
   counted itself after it either read the code after the store (its block is of the new code) or
   is still counted here and takes the drop. Returns the failure branches in br[] (pointed at the
   stub by the caller, which may emit the refill's way-back word between the two). */
static int emit_smc_island(Emit *e, const Ool *o, uint32_t *br) {
    int table = (o->rflags >> 1) & 3;
    int pair = o->bytes == 16;
    uint32_t tlb = put_tlb_slot(e, 7, o->addr, table); /* x7: the entry */
    int nb = 0;
    put(e, MRS_NZCV(15));
    put(e, STR_X(15, 28, HV_CPU_NZCV));
    put(e, LDR_X(15, 7, tlb + offsetof(HvTlbEntry, write_tag)));
    put_lit_fixed(e, 6, HV_TLB_WRITE_CODE);
    put(e, CMP_X(15, 6));
    br[nb++] = e->n;
    put(e, BNE_X(0));                                   /* not the sentinel: the ordinary miss */
    /* The slot may hold another page's code-page entry (a TLB conflict): the sentinel alone does not
       say it maps this access's page. Check the read tag as the hot path does: its page and the
       access's end must agree, or this is the ordinary miss (refill slot, then come back). */
    put(e, LDR_X(15, 7, tlb + offsetof(HvTlbEntry, read_tag)));
    put(e, SUB_X(15, o->addr, 15));
    put_add_imm(e, 15, 15, (int64_t)o->bytes - 1 - HV_TLB_ADJ);
    put(e, UBFM_X(15, 15, HV_TLB_PAGE_BITS, 63));
    br[nb++] = e->n;
    put(e, CBNZ_X(15));                                 /* another page's entry in this slot */
    /* x15 = &pc_state->tlb_smc[0], x6 = the page's word pair */
    put(e, LDR_X(15, 28, HV_CPU_TLB_SMC_BASE));
    put_smc_slot(e, 6, 15, o->addr, table);
    put(e, LDR_X(6, 6, 0));
    put(e, LDAR_X(15, 6));                              /* mask */
    put_add_imm(e, 6, 6, 8);
    put(e, LDAR_X(6, 6));                               /* translations under way */
    br[nb++] = e->n;
    put(e, CBNZ_X(6));
    /* the folded part test: (mask >> g0) & (1 | 2 * (the write ends in the next 256 bytes)) */
    put(e, UBFM_X(6, o->addr, 8, 13));                  /* g0 */
    put(e, LSRV_X(15, 15, 6));                          /* mask >>= g0 */
    put(e, UBFM_X(6, o->addr, 0, 13));                  /* the offset in the page */
    put_add_imm(e, 6, 6, (int64_t)o->bytes - 1);
    br[nb++] = e->n;
    put(e, TBNZ_X(6, 14, 0));                           /* the write crosses into the next page */
    put(e, UBFM_X(6, 6, 8, 8));                         /* the part the write ends in */
    put(e, ADD_LSL(6, 31, 6, 1));
    put_add_imm(e, 6, 6, 1);
    put(e, ANDS_XZR(15, 6));
    br[nb++] = e->n;
    put(e, BNE_X(0));                                   /* the write lands on noted code */
    /* the store, with the island's own registers */
    put(e, LDR_X(15, 7, tlb + offsetof(HvTlbEntry, addend)));
    if (o->vslot) put(e, LDR_X(o->vreg, 28, o->vslot - 1));
    if (o->vslot2) put(e, LDR_X(o->vreg2, 28, o->vslot2 - 1));
    if (pair) put(e, ADD_LSL(15, o->addr, 15, 0));      /* the pair's host address */
    put(e, o->island);
    /* the pair again: bits appeared, or a translation started under the store */
    put(e, LDR_X(15, 28, HV_CPU_TLB_SMC_BASE));
    put_smc_slot(e, 6, 15, o->addr, table);
    put(e, LDR_X(6, 6, 0));
    put(e, LDAR_X(15, 6));
    put_add_imm(e, 6, 6, 8);
    put(e, LDAR_X(6, 6));
    put(e, UBFM_X(7, o->addr, 8, 13));                  /* g0 */
    put(e, LSRV_X(15, 15, 7));
    put(e, UBFM_X(7, o->addr, 0, 13));
    put_add_imm(e, 7, 7, (int64_t)o->bytes - 1);
    put(e, UBFM_X(7, 7, 8, 8));
    put(e, ADD_LSL(7, 31, 7, 1));
    put_add_imm(e, 7, 7, 1);
    put(e, ANDS_XZR(15, 7));
    br[nb++] = e->n;
    put(e, BNE_X(0));
    br[nb++] = e->n;
    put(e, CBNZ_X(6));
    /* kept: count it, the guest's flags back, then on with the block */
    put(e, LDR_X(15, 28, HV_CPU_SMC_KEPT_BLOCK));
    put_add_imm(e, 15, 15, 1);
    put(e, STR_X(15, 28, HV_CPU_SMC_KEPT_BLOCK));
    put(e, LDR_X(15, 28, HV_CPU_NZCV));
    put(e, MSR_NZCV(15));
    put(e, B_OP);
    plink(e, e->n - 1, 1, o->join, 0);
    return nb;                                          /* the caller points br[] at the stub's flag restore */
}

/* Written in the cold part; everything it branches back to is in the hot one. */
static void emit_ool(Emit *e) {
    for (uint32_t i = 0; i < e->nool; i++) {
        Ool *o = &e->ool[i];
        int refill = o->kind == OOL_SLOW && o->bytes;
        uint32_t retry = o->retry;
        /* Which part of the out-of-line tail this entry is: --stats says what to attack next. */
        uint32_t before = e->n;
        int why = o->kind == OOL_EXIT ? 0 : o->kind == OOL_GROUP ? 4 : refill ? 2 : 1;
#define TALLY_WORDS() do { if (e->m->stats_interval) e->m->stats.words_ool_kind[why] += e->n - before; } while (0)
        /* The shared TLB-miss slow path: a compact descriptor (two pool entries) and a three or four
           word stub that jumps to hv_memslow_thunk. Only for the common shape -- no live-base reload,
           scratch registers are the free ones (so no unspill), and the join is within 63 hot words of
           the retry -- with the legacy inline tail kept for the rest. */
        uint32_t jdist = o->join >= o->retry ? o->join - o->retry : 64u;
        int shared = refill && !hv_knob[HV_K_TEST3] && o->reload == 0 && jdist < 64u &&
                     e->npool + 2 + (o->island ? 1u : 0u) <= MAX_LITS && e->nfix + 1 + (o->island ? 1u : 0u) <= MAX_FIXES &&
                     e->nrel + 2 <= MAX_RELS;
        uint32_t site_at;
        uint32_t isl_fail[8];
        int nisl = 0;
        if (o->island) {
            /* The code-page store island: the hot part's failed check comes here; its failures
               fall through to the refill path below (shared stub, or the legacy one behind the
               refill's way-back word). */
            site_at = link_site(e, o->at);
            nisl = emit_smc_island(e, o, isl_fail);
        }
        if (!shared && refill && (!e->flat || o->reload)) { /* the refill's way back counts words, so a word near it to go on from */
            retry = e->n;
            if (o->reload) put(e, LDR_X(o->reload - 1, 28, o->reload_slot)); /* the base the hot part did not load */
            put(e, B_OP);
            plink(e, e->n - 1, 1, o->retry, 0);
        }
        if (o->island) {
            uint32_t stub = e->n; /* the island's failures go to the stub, never to the way-back word */
            for (int i = 0; i < nisl; i++) patch_branch(&e->w[isl_fail[i]], (int64_t)stub - isl_fail[i]);
            /* The guest's flags back before the stub saves them for its helper. */
            put(e, LDR_X(15, 28, HV_CPU_NZCV));
            put(e, MSR_NZCV(15));
        } else {
            site_at = link_site(e, o->at);
        }
        if (shared) {
            uint32_t desc = e->npool;
            e->pool[desc] = (o->pc & 0xffffffffffffull) | ((uint64_t)HV_OP_MEM << 48) |
                            ((uint64_t)o->rflags << 52) | ((uint64_t)jdist << 58);
            e->pkind[desc] = POD_DESC;
            e->pool[desc + 1] = (uint64_t)o->insn << 32;   /* low 32 bits patched with the retry offset */
            e->pkind[desc + 1] = POD_DESC_PATCH;
            e->npool += 2;
            if (o->addr != 6) put(e, MOV_X(6, o->addr));
            put_adr_pool(e, 7, desc);
            {
                uint32_t at = e->n;
                put(e, B_OP);
                add_tramp_rel(e, at, TRAMP_MEMSLOW);
            }
            e->rel[e->nrel].at = desc + 1;
            e->rel[e->nrel].target = o->retry;
            e->rel[e->nrel].from_cold = REL_POOL_PATCH;
            e->nrel++;
            TALLY_WORDS();
            continue;
        }
        if (o->kind == OOL_GROUP) {
            Group *g = &e->grp[o->pc];
            uint32_t len = (uint32_t)(g->hi - g->lo);
            uint32_t table = !(e->flags & HV_BLOCK_EL1) ? 0 : (e->flags & HV_BLOCK_PAN) ? 2 : 1;
            uint32_t params = (len - 1u) | table << 12 | (uint32_t)(g->store ? 1 : 0) << 14;
            put(e, MOV_X(7, o->addr)); /* base + lo for the helper; x7 is free scratch */
            unspill(e, o->restore, o->nrestore);
            put_helper(e, o->site, params, HV_OP_GROUP); /* its record's pc is the group's first guest PC */
            uint32_t to_retry = e->n;
            put(e, B_OP); /* helper returns here when the refill made the whole-range check pass */
            plink(e, to_retry, 1, o->retry, 0);
            TALLY_WORDS();
            continue;
        }
        if (refill) {
            /* A TLB miss: hv_helper_thunk tries the light refill first (x7 = the
               address; x7 is never a guest register) and, if it filled the TLB,
               comes back to run the access again; else it is the usual helper. */
            put(e, MOV_X(7, o->addr));
            unspill(e, o->restore, o->nrestore);
            put_helper_refill(e, o->pc, o->insn, o->rflags, retry);
            put(e, B_OP);
            plink(e, e->n - 1, 1, o->join, 0);
            TALLY_WORDS();
            continue;
        }
        unspill(e, o->restore, o->nrestore);
        if (o->kind == OOL_EXIT) {
            e->cur_pc = o->site;
            put_branch_exit(e, o->pc, o->plain); /* branches, and exits for interrupts let through */
            if (o->ask) ask_jump(e, o->ask); /* the hoisted check's asked path leaves through this exit too */
            /* With nothing to do on the way, chaining can take the hot part's own branch there:
               a taken branch that goes where it means to, like the guest's, in place of two. */
            if (e->site_direct && !o->nrestore && (e->flat || (e->hot[site_at] & 0x7e000000) != 0x36000000)) {
                e->site[e->nsite - 1].has_cond = 1;
                e->site[e->nsite - 1].cond_at = site_at;
            }
        } else if (o->kind == OOL_MSR || o->kind == OOL_MSR_BRANCH) {
            put_helper(e, o->pc, o->insn, HV_OP_MSR);
            if (o->kind == OOL_MSR_BRANCH) {
                e->cur_pc = o->pc;
                put_branch_exit(e, o->pc + 4, 0);
            } else {
                put_exit(e, o->pc + 4);
            }
        } else {
            uint32_t op = o->kind == OOL_SYS ? HV_OP_SYS : o->kind == OOL_MRS ? HV_OP_MRS
                        : o->kind == OOL_MSR_JOIN ? HV_OP_MSR : HV_OP_MEM;
            put_helper(e, o->pc, o->insn, op);
            put(e, B_OP);
            plink(e, e->n - 1, 1, o->join, 0);
        }
        TALLY_WORDS();
    }
#undef TALLY_WORDS
}

/* Find the groups (see Group) in the instructions a block may hold. Only
   instructions whose effect on general registers is plain are walked through:
   ALU and SIMD (writing at most Rd), PC-relative, PAC, prefetches and other
   loads and stores; anything else ends every group. */
static int group_op(const HvMemOp *op) {
    return (op->kind == HV_MEM_SINGLE || op->kind == HV_MEM_PAIR) && !op->align && !op->unpriv &&
           (op->mode == HV_ADDR_OFFSET || op->mode == HV_ADDR_PRE || op->mode == HV_ADDR_POST) &&
           (op->rn == 31 || !is_stolen(op->rn)) && op->bytes <= 64;
}

static void plan_groups(Emit *e, const uint32_t *code, uint32_t max, uint64_t va) {
    e->ngrp = 0;
    if (e->nogroup) return; /* no group is consulted: gid is not read */
    memset(e->gid, -1, sizeof e->gid);
    if (e->slow_mem) return;
    int cur[32];
    int64_t delta[32];
    for (int r = 0; r < 32; r++) cur[r] = -1, delta[r] = 0;
#define KILL(r) (cur[(r) & 31] = -1)
    for (uint32_t i = 0; i < max && i < HV_MAX_BLOCK_INSNS; i++) {
        uint32_t insn = code[i];
        if (i > 0 && (va + 4ull * i == e->m->stop_pc || va + 4ull * i == e->m->stop_pc2)) break;
        HvInsnKind kind = hv_classify(insn);
        if ((e->flags & HV_BLOCK_FPOFF) && kind != HV_INSN_UNDEFINED && is_fp_insn(insn)) break;
        if (kind == HV_INSN_COPY && (insn & 0xfffff01fu) == 0xd503201fu) continue; /* hints (NOP, BTI): no register */
        if (kind == HV_INSN_COPY) {
            /* Flag-only instructions where Rd=31 is XZR (CMP/CMN/TST/CCMP/CCMN) never modify SP. */
            int flags_only_xzr = ((insn & 0x3f80001fu) == 0x3100001fu) || /* ADDS/SUBS imm XZR */
                                 ((insn & 0x3f00001fu) == 0x2b00001fu) || /* ADDS/SUBS reg XZR */
                                 ((insn & 0x7f80001fu) == 0x7200001fu) || /* ANDS imm XZR */
                                 ((insn & 0x7f00001fu) == 0x6a00001fu) || /* ANDS/BICS reg XZR */
                                 ((insn & 0x3fe00000u) == 0x3a400000u);   /* CCMP/CCMN */
            if (flags_only_xzr) continue;
            /* 64-bit ADD/SUB Xd, Xd, #imm (including SP prologue/epilogue adjustments): keep the group alive. */
            if ((insn & 0xbf800000u) == 0x91000000u) {
                int rd = insn & 31, rn = (insn >> 5) & 31;
                if (rd == rn && cur[rd] >= 0) {
                    int64_t imm = (int64_t)((insn >> 10) & 0xfff) << (((insn >> 22) & 1) ? 12 : 0);
                    if ((insn >> 30) & 1) imm = -imm;
                    int64_t next_d = delta[rd] + imm;
                    if (next_d >= -GROUP_SPAN && next_d <= GROUP_SPAN) {
                        delta[rd] = next_d;
                        continue;
                    }
                }
            }
            KILL(insn);
            continue;
        }
        if (kind == HV_INSN_PCREL || kind == HV_INSN_LOAD_LITERAL) {
            KILL(insn);
            continue;
        }
        if (kind == HV_INSN_PAC) {
            KILL(insn), KILL(30), KILL(17), KILL(16);
            continue;
        }
        if (kind == HV_INSN_PREFETCH) continue;
        if (kind == HV_INSN_BRANCH) {
            /* A conditional branch leaves every GPR as it was, and superblocks go on past it
               (go_on): the group keeps going. An unconditional branch, call or return ends the
               block, and nothing after it is translated anyway. */
            int cond = ((insn & 0xff000000u) == 0x54000000u && (insn & 0xfu) < 14) ||
                       (insn & 0x7e000000u) == 0x34000000u || (insn & 0x7e000000u) == 0x36000000u;
            if (cond) continue;
            break;
        }
        if (kind != HV_INSN_MEMORY) break;
        HvMemOp op;
        if (hv_mem_decode(insn, &op) != 0) break;
        if (group_op(&op)) {
            int b = op.rn;
            int64_t off = delta[b] + (op.mode == HV_ADDR_POST ? 0 : op.imm);
            Group *g = cur[b] >= 0 ? &e->grp[cur[b]] : NULL;
            if (g) {
                int64_t lo = off < g->lo ? off : g->lo, hi = off + op.bytes > g->hi ? off + op.bytes : g->hi;
                if (hi - lo > GROUP_SPAN || i - g->first > GROUP_INSNS) g = NULL;
                else {
                    g->consecutive &= i == g->last + 1u;
                    g->lo = (int32_t)lo, g->hi = (int32_t)hi, g->last = (uint16_t)i, g->store |= op.store;
                    e->gid[i] = (int8_t)cur[b], e->grole[i] = 2, e->goff[i] = (int32_t)off;
                }
            }
            if (!g && e->ngrp < MAX_GROUPS) {
                cur[b] = (int)e->ngrp;
                delta[b] = 0;
                off = op.mode == HV_ADDR_POST ? 0 : op.imm;
                e->grp[e->ngrp++] = (Group){.lo = (int32_t)off, .hi = (int32_t)(off + op.bytes), .store = op.store,
                                            .base = (uint8_t)b, .consecutive = 1, .first = (uint16_t)i, .last = (uint16_t)i};
                e->gid[i] = (int8_t)cur[b], e->grole[i] = 1, e->goff[i] = (int32_t)off;
            } else if (!g) {
                cur[b] = -1;
            }
            if (op.mode == HV_ADDR_PRE || op.mode == HV_ADDR_POST) delta[b] += op.imm;
            if (op.load && !op.vec) {
                KILL(op.rt);
                if (op.kind == HV_MEM_PAIR) KILL(op.rt2);
            }
            continue;
        }
        /* Another load or store: what it may write. */
        if (op.load && !op.vec) KILL(op.rt), KILL(op.rt2);
        KILL(op.rs);
        if (op.kind == HV_MEM_CASP) KILL(op.rs + 1); /* CASP writes the old memory pair to Ws and Ws+1 */
        if (op.mode == HV_ADDR_PRE || op.mode == HV_ADDR_POST || op.mode == HV_ADDR_REG) KILL(op.rn);
        if (op.kind == HV_MEM_VEC_MULTI || op.kind == HV_MEM_VEC_SINGLE) KILL(op.rn);
    }
#undef KILL
    /* A group needs a second access; then a slot of its own while it lives. */
    uint16_t slot_free[GROUP_SLOTS] = {0};
    for (uint32_t k = 0; k < e->ngrp; k++) {
        Group *g = &e->grp[k];
        g->live = 0;
        if (g->last == g->first) continue;
        for (int s = 0; s < GROUP_SLOTS; s++)
            if (slot_free[s] <= g->first) {
                g->slot = (uint8_t)s, g->live = 1;
                slot_free[s] = (uint16_t)(g->last + 1);
                break;
            }
    }
}

static int hv_translate_emit_mode(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail, int force_nogroup);
static int translate_emit(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail, int nogroup);

/* What the cache's whole-file fingerprint carries about the emitter itself. __TIMESTAMP__ is this
   file's modification time, baked into the build: a build whose emitter changed refuses the file
   instead of replaying words the code no longer agrees with -- which is what a hand-bumped
   HV_TRANS_CACHE_FORMAT only does when somebody remembers. Across reboots of one install the value
   is the same, which is the case a cache has to survive; a rebuild writes a new cache. */
const char *hv_translate_emitter_stamp(void) { return __TIMESTAMP__; }

int hv_translate_emit(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail) {
    return hv_translate_emit_mode(m, b, code, avail, 0);
}

int hv_translate_emit_nogroup(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail) {
    return hv_translate_emit_mode(m, b, code, avail, 1);
}

static int hv_translate_emit_mode(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail, int force_nogroup) {
    /* Decoding again: whatever the buffer held, it is no longer a plan from the cache. */
    E.replaying = 0;
    /* HV_GROUPS=1: group accesses (off by default: measured no faster, and the
       plain copies make the code about 15% bigger, so the JIT region fills sooner). */
    if (hv_knob[HV_K_GROUPS] && !force_nogroup) {
        if (translate_emit(m, b, code, avail, 0) == 0) return 0;
        hv_translate_discard_slots(m);
    }
    if (translate_emit(m, b, code, avail, 1) == 0) return 0;
    hv_translate_discard_slots(m);
    return -1;
}

int hv_translate_block_pins(HvMachine *m, uint64_t va, uint32_t flags) {
    if (!m->jit.pin_words) return 0;
    if ((flags & HV_BLOCK_EL1) && ((va >> 55) & 1)) return 1; /* the kernel's high-VA text: never rewritten */
    if (!(flags & HV_BLOCK_EL1) && hv_anchor_pinned(m, va)) return 1; /* the dyld shared cache's read-only run */
    return 0;
}

int hv_translate_placed_pinned(void) { return E.place_pinned; }

static int translate_emit(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail, int nogroup) {
    Emit *e = &E;
    e->n = e->other_n = e->npool = e->nfix = e->nool = e->nsite = e->nrel = 0;
    if (++e->dedup_tag == 0) {
        memset(e->dedup_stamp, 0, sizeof e->dedup_stamp);
        e->dedup_tag = 1;
    }
    e->w = e->hot;
    e->in_cold = 0;
    e->flat = hv_knob[HV_K_TEST2];
    e->overflow = 0;
    e->nocache = 0;
    e->flags = b->flags;
    e->slow_mem = m->slow_mem || hv_knob[HV_K_PREDSTAT]; /* HV_PREDSTAT (measuring): every access through hv_mem_emulate */
    e->page = b->va & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    e->no_ijc = !m->chain;
    e->m = m;
    e->cpu = (b->maker & 0x7fu) && (b->maker & 0x7fu) <= HV_MAX_CPUS ? m->cpus[(b->maker & 0x7fu) - 1] : NULL;
    e->nogroup = nogroup;
    e->u_live = e->u_prev = 0;
    e->copy_live = 0;
    e->ask_fall = e->ask_taken = e->exit_at = 0;
    e->exit_at_cold = 0;
    e->place_pinned = 0;
    e->unit = unit_map_tls != NULL;
    e->unit_map = unit_map_tls;

    /* No prologue: hv_enter, chained exits and the indirect-branch cache all
       enter with guest x0 and x1 live. */
    uint32_t max = avail < HV_MAX_BLOCK_INSNS ? avail : HV_MAX_BLOCK_INSNS;
    plan_groups(e, code, max, b->va);
    uint32_t i = 0;
    int ended = 0;
    while (i < max && !ended) {
        uint64_t pc = b->va + 4ull * i;
        if (i > 0 && (pc == m->stop_pc || pc == m->stop_pc2)) break; /* so the dispatcher sees stop_pc at a block start */
        e->cur_pc = pc;
        e->cur_i = i;
        e->u_prev = e->u_live, e->u_live = 0;
        uint32_t n0 = e->n;
        uint32_t a = code[i];
        int rd = a & 31;
        if ((a & 0x1f000000u) == 0x10000000u && rd != 31 && i + 1 < max &&
            b->va + 4ull * (i + 1) != m->stop_pc && b->va + 4ull * (i + 1) != m->stop_pc2) {
            uint32_t b2 = code[i + 1];
            if ((b2 & 0xff800000u) == 0x91000000u && (b2 & 31) == rd && ((b2 >> 5) & 31) == rd) {
                /* ADR/ADRP Xd; ADD Xd, Xd, #imm{, lsl #12}: the final address once, with no
                   intermediate value a guest could observe. */
                int64_t imm = sext(((a >> 5) & 0x7ffff) << 2 | ((a >> 29) & 3), 21);
                uint64_t value = (a >> 31) ? (pc & ~0xfffull) + ((uint64_t)imm << 12) : pc + imm;
                value += (uint64_t)((b2 >> 10) & 0xfff) << (12 * ((b2 >> 22) & 1));
                e->mem_live = e->copy_live;
                e->copy_live = 0;
                put_const_kind(e, rd, value, POD_PC);
                if (m->stats_interval) {
                    HvInsnKind k = hv_classify(a);
                    m->stats.kind_insns[k & 15]++;
                    m->stats.kind_words[k & 15] += e->n - n0;
                    k = hv_classify(b2);
                    m->stats.kind_insns[k & 15]++;
                }
                e->after[i] = e->after[i + 1] = e->n;
                i += 2;
                if (e->n + WORDS_PER_INSN_MAX * 2 > MAX_WORDS || e->other_n + WORDS_PER_INSN_MAX * 2 > MAX_WORDS || e->npool + 8 > MAX_LITS || e->nfix + 8 > MAX_FIXES || e->nool + 4 > MAX_OOL || e->nrel + 256 > MAX_RELS) break;
                continue;
            }
        }
        ended = translate_one(e, a, pc);
        if (m->stats_interval) {
            HvInsnKind k = hv_classify(a);
            m->stats.kind_insns[k & 15]++;
            m->stats.kind_words[k & 15] += e->n - n0;
        }
        e->after[i] = e->n;
        i++;
        if (e->n + WORDS_PER_INSN_MAX * 2 > MAX_WORDS || e->other_n + WORDS_PER_INSN_MAX * 2 > MAX_WORDS || e->npool + 8 > MAX_LITS || e->nfix + 8 > MAX_FIXES || e->nool + 4 > MAX_OOL || e->nrel + 256 > MAX_RELS) break;
    }
    if (!ended) put_branch_exit(e, b->va + 4ull * i, 1);
    b->ninsns = i;
    uint32_t inline_words = e->n;
    cold_on(e);
    emit_ool(e);

    /* Pool after the cold code, 8-byte aligned; both parts start 8-byte aligned. */
    if (e->n & 1) put(e, 0xd503201f);
    uint32_t pool_at = e->n;
    uint32_t ncold = e->n + e->npool * 2;
    cold_off(e);
    if (e->n & 1) put(e, 0xd503201f);
    if (e->flat) e->ncold = 0, e->nhot = ncold;
    else e->ncold = ncold, e->nhot = e->n;
    if (e->nhot > MAX_WORDS || e->ncold > MAX_WORDS || e->overflow) return -1;

    for (uint32_t k = 0; k < e->nfix; k++) {
        LitFix *f = &e->fix[k];
        plink(e, f->at, f->cold, pool_at + f->idx * 2, !e->flat);
    }

    e->pool_at = pool_at;
    if (m->stats_interval) {
        /* Count the actual allocation, including group copies, TBZ hops and alignment. */
        m->stats.words_inline += inline_words;
        m->stats.words_ool += e->nhot + e->ncold - inline_words - e->npool * 2;
        m->stats.words_pool += e->npool * 2;
    }
    return 0;
}

uint32_t hv_translate_last_words(void) { return E.flat ? E.pool_at : E.nhot; } /* hot words (no pool) of this thread's last block */

/* A B, B.cond, CBZ or CBNZ now going off words away, if it reaches. 1 if it does. A word that is none of those is
   left alone and 0 is returned: the callers rewrite the branch a slot names after finding it by an offset that
   slot keeps (slot_cond), and a stale one -- a slot handed out again after a flush, or a plan replayed into it --
   can name a word that is not a branch at all. Rewriting its bits 23:5 as if it were one, which is what this did
   for every word it was given, turns an instruction of some other block into a different one, and a pool literal
   there into neither: the guest takes an illegal instruction in code that was never meant to change. TBZ/TBNZ are
   not accepted either -- their immediate is 14 bits at 18:5 and its own field sits at 23:19 -- and nothing asks
   for one: a site's conditional branch is a B.cond, CBZ or CBNZ (put_branch_exit's has_cond), and a TBZ hop goes
   through an alignment word that is a plain B (link_site). */
int hv_branch_retarget(uint32_t *w, int64_t off) {
    uint32_t op = *w;
    if ((op & 0x7c000000) == B_OP) {
        if (off < -(1 << 25) || off >= (1 << 25)) return 0;
        *w = (op & 0xfc000000) | (off & 0x3ffffff);
        return 1;
    }
    if ((op & 0x7e000000) == 0x34000000 || (op & 0xff000010) == 0x54000000) { /* CBZ/CBNZ, B.cond */
        if (off < -(1 << 18) || off >= (1 << 18)) return 0;
        *w = (op & ~(0x7ffffu << 5)) | (uint32_t)(off & 0x7ffff) << 5;
        return 1;
    }
    return 0;
}

/* The shared loaders at the start of every 1 MB chunk: each block's out-of-line paths and
   its chain stubs reach them with one B (the chunk is within +-128 MB of everything placed in
   it), instead of loading every thunk pointer from the HvCpu and branching through a
   register. Each loader reads the pointer the HvCpu holds and branches to it, leaving every
   register the call site had live untouched (a BL's x30 already points where the caller
   expects; a B leaves guest x30 as it was). The first words are the chain stub's trampoline
   (its BL lands at word 0 and selects one of the chain thunk's entries in x6). */
static const uint32_t chunk_tramp[CHUNK_TRAMP_WORDS] = {
    0xb94003c7u, /* ldr w7, [x30]: the stub's slot number word */
    LDR_X(15, 28, HV_CPU_CHAIN_THUNK),
    UBFM_X(6, 7, 0, 3), /* ubfx x6, x7, #0, #4: the chain thunk entry */
    ADD_LSL(15, 15, 6, HV_CHAIN_ENTRY_SHIFT),
    BR_X(15),
    0xd503201f, /* nop: keep the chunk's hot part 8-byte aligned */
    /* TRAMP_MEMSLOW: the shared TLB-miss stub (x7 = descriptor, x6 = address) */
    LDR_X(15, 28, HV_CPU_MEMSLOW_THUNK), BR_X(15),
    /* TRAMP_HELPER: a helper call's BL (x6 = record, x30 = the instruction word after it) */
    LDR_X(15, 28, HV_CPU_HELPER_THUNK), BR_X(15),
    /* TRAMP_IJC_MISS: the indirect-branch cache's way-1 miss (x6 = set, x15 = tag) */
    LDR_X(7, 28, HV_CPU_IJC_THUNK), BR_X(7),
    /* TRAMP_IJC_EXIT: exit_req seen before the lookup (x7 = site data, w6 = 1) */
    LDR_X(6, 28, HV_CPU_IJC_EXIT_THUNK), BR_X(6),
    /* TRAMP_XJUMP: a direct cross-page branch's shared lookup (x7 = site data) */
    LDR_X(15, 28, HV_CPU_XJUMP_THUNK), BR_X(15),
    /* TRAMP_IJC_RAW: a return's raw-VA lookup (x7 = site data, x15 = target) */
    LDR_X(6, 28, HV_CPU_IJC_RAW_THUNK), BR_X(6),
    /* TRAMP_EXIT: back to the dispatcher (x0 = pc) */
    LDR_X(1, 28, HV_CPU_EXIT), BR_X(1),
    /* TRAMP_RET: a return's lookup (x7 = site word, x30 = guest LR) */
    LDR_X(15, 28, HV_CPU_RET_THUNK), BR_X(15),
    /* TRAMP_CALL: a call's return-table store (x7 = data, x15 = continuation, x30 = H) */
    LDR_X(6, 28, HV_CPU_CALL_THUNK), BR_X(6),
    /* TRAMP_IJC0: an indirect branch's lookup, way 0 included (x7 = site word's address, x15 = target VA) */
    LDR_X(6, 28, HV_CPU_IJC0_THUNK), BR_X(6),
    /* TRAMP_EXIT_PC: the dispatcher with the PC in a site word (x7 = its address) */
    LDR_X(15, 28, HV_CPU_EXIT_PC_THUNK), BR_X(15),
};
static __thread struct {
    HvMachine *m;
    uint64_t gen;
    uint32_t *hot, *cold, *tramp;
    uint32_t seg, epoch;  /* the ring segment it is in, and that segment's epoch then (taken back since: gone) */
} chunk;
static __thread struct {
    HvMachine *m;
    uint64_t gen;
    uint32_t *hot, *cold, *tramp;
} chunk_pin;

/* Space for a block: the pinned tier when pin (HV_PIN_MB: the kernel and the shared cache never turn over), the
   ring otherwise. Each has its own thread-local chunk with its chunk trampoline, so a pinned block's cold paths
   and stubs stay with it for the session. */
static int chunk_take(HvMachine *m, uint32_t hot, uint32_t cold, uint32_t **hot_at, uint32_t **cold_at, uint32_t **tramp_at, int pin) {
    uint64_t gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST);
    if (!pin) {
        if (chunk.m != m || chunk.gen != gen || !chunk.hot || (size_t)(chunk.cold - chunk.hot) < (size_t)hot + cold ||
            (m->jit.seg_words && m->jit.seg_epoch[chunk.seg] != chunk.epoch)) {
            size_t want = JIT_CHUNK_WORDS;
            if (want > m->jit.capacity) want = m->jit.capacity;
            if (m->jit.seg_words && want > m->jit.seg_words) want = m->jit.seg_words;
            if (want < CHUNK_TRAMP_WORDS + (size_t)hot + cold) want = (size_t)hot + cold + CHUNK_TRAMP_WORDS;
            uint32_t *p = hv_jit_reserve(&m->jit, want);
            if (!p) {
                chunk.hot = NULL;
                return -1;
            }
            chunk.m = m, chunk.gen = gen, chunk.hot = p + CHUNK_TRAMP_WORDS, chunk.cold = p + ((want + 1) & ~(size_t)1);
            chunk.tramp = p;
            hv_jit_write(&m->jit, p, chunk_tramp, sizeof chunk_tramp);
            hv_jit_finish(&m->jit, p, CHUNK_TRAMP_WORDS);
            if (m->jit.seg_words) {
                chunk.seg = (uint32_t)((size_t)(p - m->jit.base) / m->jit.seg_words);
                chunk.epoch = m->jit.seg_epoch[chunk.seg];
            }
        }
        *hot_at = chunk.hot;
        chunk.hot += hot;
        chunk.cold -= cold;
        *cold_at = chunk.cold;
        if (tramp_at) *tramp_at = chunk.tramp;
        return 0;
    }
    if (chunk_pin.m != m || chunk_pin.gen != gen || !chunk_pin.hot || (size_t)(chunk_pin.cold - chunk_pin.hot) < (size_t)hot + cold) {
        size_t want = JIT_CHUNK_WORDS;
        if (want > hv_jit_pin_words(&m->jit)) want = hv_jit_pin_words(&m->jit);
        if (want == 0) return -1;
        if (want < CHUNK_TRAMP_WORDS + (size_t)hot + cold) want = (size_t)hot + cold + CHUNK_TRAMP_WORDS;
        uint32_t *p = hv_jit_reserve_pin(&m->jit, want);
        if (!p) {
            chunk_pin.hot = NULL;
            return -1;
        }
        chunk_pin.m = m, chunk_pin.gen = gen, chunk_pin.hot = p + CHUNK_TRAMP_WORDS, chunk_pin.cold = p + ((want + 1) & ~(size_t)1);
        chunk_pin.tramp = p;
        hv_jit_write(&m->jit, p, chunk_tramp, sizeof chunk_tramp);
        hv_jit_finish(&m->jit, p, CHUNK_TRAMP_WORDS);
    }
    *hot_at = chunk_pin.hot;
    chunk_pin.hot += hot;
    chunk_pin.cold -= cold;
    *cold_at = chunk_pin.cold;
    if (tramp_at) *tramp_at = chunk_pin.tramp;
    return 0;
}

/* Phase 3, the writing half: keep what placement is about to place. The words go in as emitted,
   before any link is patched into them, so what is stored does not depend on where the block
   landed; the pool's host pointers are stored as offsets from the RAM region they point into, so
   nothing in the file is an address of this process. A block with a pool value the format has no
   way to move (an address inside the JIT region) is not cached at all rather than cached wrong. */
static void record_plan(HvMachine *m, HvBlock *b) {
    Emit *e = &E;
    HvTransCache *c = &m->trans_cache;
    if (!c->recording || e->replaying || !c->arena) return;
    /* HV_MOVIMM builds constants and PC-derived addresses in the block's own words (no pool entry),
       where a replay could neither slide them nor rebuild a host pointer: no plan under this knob. */
    if (hv_knob[HV_K_MOVIMM]) return;
    /* A full table is not the end of recording when there is a spill: add_plan makes room, which
       appends what it drops before it drops it. Without one a full table just stops, as it did. */
    if (!b->ninsns || (c->count >= c->capacity && !c->spill)) return;
    /* The policy is hv_trans_cache_admit's (core/trans_cache.c): a cold cache records first-seen plans
       into the arena; a warm one records them while the arena is below its warm threshold
       (HV_TRANS_WARM_PCT, 90% by default) and past that only blocks that came back once
       (hv_trans_cache_hot). A plan the gate sends past the arena goes to the spill while the boot's
       cold budget lasts (hv_trans_cache_spill_put) and is dropped once that is spent. The budget
       bounds a boot's flash writes: without it a macOS boot appends ~4M blocks -- 2.4 GB -- to the
       ring. A cache is warm only when a file covered at least half the arena, or making room has run;
       a file that supplied a handful of plans is a cold boot with somewhere to start. The gate reads
       live bytes (arena_live), not the arena's high-water mark: with a free list the arena keeps its
       holes, so what the plans still occupy is the only thing "room" can mean. */
    int admit = hv_trans_cache_admit(c, b->va, b->pa, b->flags);
    if (admit == 2) return;
    int spill_only = admit == 1;
    const uint32_t *guest = hv_phys_ptr(m, b->pa, (size_t)b->ninsns * 4);
    if (!guest || e->npool > HV_TRANS_CACHE_MAX_POOL || e->nocache) return;
    /* The fingerprint over the first words the replay lookup will see: the same page's bytes,
       up to four words or the page end, taken from the block's physical page. It is part of the
       content and spill keys, so plans of other code pages at the same in-page offset (one-page
       anchors) do not share their chains. */
    uint32_t block_fp = 0;
    uint32_t fp_words = ((1u << HV_TLB_PAGE_BITS) - (uint32_t)(b->va & ((1u << HV_TLB_PAGE_BITS) - 1))) / 4;
    if (fp_words > 4) fp_words = 4;
    const uint32_t *fp_code = fp_words ? hv_phys_ptr(m, b->pa, (size_t)fp_words * 4) : NULL;
    if (!fp_code) {
        fp_code = guest;
        fp_words = b->ninsns < fp_words ? b->ninsns : fp_words;
    }
    if (fp_words) block_fp = hv_trans_cache_code_fp(fp_code, fp_words);
    /* A plan that calls the account-compatibility helper is not replayed: compat_match (the
       verified handler site, decided per boot from the guest's code and policy) chose it, and a
       replay does not ask again. */
    for (uint32_t k = 0; k < e->npool; k++)
        if (e->pkind[k] == POD_HELPER && ((e->pool[k] >> 48) & 0xfu) == HV_OP_COMPAT) return;
    uint8_t kinds[HV_TRANS_CACHE_MAX_POOL];
    uint64_t values[HV_TRANS_CACHE_MAX_POOL];
    for (uint32_t k = 0; k < e->npool; k++) {
        uintptr_t at = (uintptr_t)e->pool[k];
        uint8_t kind;
        values[k] = e->pool[k];
        switch (e->pkind[k]) {
        case POD_PC:
            /* An address computed from the block's own PC: it slides with the block (use_plan). */
            kind = HV_TC_POOL_PC;
            break;
        case POD_PC48:
        case POD_HELPER:
        case POD_DESC:
            /* A packed record with a canonical guest address in its low 48 bits: only those move. */
            kind = HV_TC_POOL_PC48;
            break;
        case POD_DESC_PATCH:
            /* The shared TLB-miss descriptor's second word: retry offset (patched at placement) and guest
               instruction word (a constant). */
            kind = HV_TC_POOL_PLAIN;
            break;
        case POD_KEY:
            /* A TLB exec tag of a guest page and the recording run's host mapping: not an address that
               slides. On replay the check it feeds misses and the exit takes its slow path. */
            kind = HV_TC_POOL_EXEC_KEY;
            break;
        default:
            /* A constant: never moved. */
            kind = HV_TC_POOL_PLAIN;
            if (m->jit.base && at >= (uintptr_t)m->jit.base &&
                at < (uintptr_t)m->jit.base + (size_t)m->jit.capacity * 4)
                return; /* a host address the format cannot state (and one not marked as one) */
            break;
        }
        kinds[k] = kind;
    }
    HvTransCachePlan p = { .nhot = e->nhot, .ncold = e->ncold, .pool_at = e->pool_at, .npool = e->npool,
                           .nrel = e->nrel, .nsite = e->nsite, .flat = (uint8_t)e->flat,
                           .hot = e->hot, .cold = e->cold, .pool = values, .kinds = kinds,
                           .rel = e->rel, .site = e->site };
    HvTransCacheEntry entry = { .va = b->va, .pa = b->pa, .flags = b->flags, .ninsns = b->ninsns,
                                .hash = hv_trans_cache_hash(guest, (size_t)b->ninsns * 4),
                                /* The text anchor for the kernel image's blocks, a user mapping's own
                                   base for an anchored EL0 one (core/anchor.c), 0 for the rest --
                                   what the lookup's invariant is, and what a replay slides the plan by. */
                                .anchor = hv_map_anchor_lookup(m, b->va, !(b->flags & HV_BLOCK_EL1)) };
    hv_trans_cache_entry_set_fp(&entry, block_fp);
    if (spill_only) hv_trans_cache_spill_put(c, &entry, &p);
    else hv_trans_cache_add_plan(c, &entry, &p);
}

/* Where a chainable exit's stub keeps the 32-bit slot number placement writes into it:
   after the stub's str and bl. The stub's target VA is in m->slot_target, which placement fills too. */
static uint32_t *stub_data(Emit *e, uint32_t stub, int cold) {
    return (cold ? e->cold : e->hot) + stub + 2u;
}

int hv_translate_place(HvMachine *m, HvBlock *b) {
    Emit *e = &E;
    int replayed = e->replaying; /* a plan from the cache: its sites carry no cross-page addend of their own */
    record_plan(m, b);
    /* One placement consumes the plan flag: after this the buffer is either placed or abandoned,
       and placement has patched its words, so they must never be written to the cache again. */
    e->replaying = 0;
    /* The async page pass places outside the CPUs stop_the_world parks: without the translation lock
       its reservation and code writes can straddle evict_next's epoch bump, the full flush's ring
       reset, or evict_done's handover, and land in a segment the writer has already refilled under
       another live block. A CPU's placement is safe because stop_the_world waits for it to park
       (after its publish). record_plan stays outside the lock so the cache's own lock work does
       not hold off a stop. */
    int locked = hv_self == NULL;
    if (locked) hv_tr_lock(m, HV_TR_PUBLISH);
    uint32_t pad = hv_knob[HV_K_TEST1] & ~1u; /* HV_K1: words of nothing after each block's hot part, to see what density is worth */
    uint32_t *dst, *cold, *tramp = NULL;
    int pin = hv_translate_block_pins(m, b->va, b->flags) && !(b->maker & HV_MAKER_NOGROUP);
    /* The generation and segment epoch this placement goes into, taken before the chunk is chosen:
       a publish later checks them to know whether an eviction or flush has taken the code away. */
    uint32_t place_gen = (uint32_t)__atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST);
    if (chunk_take(m, e->nhot + pad, e->ncold, &dst, &cold, &tramp, pin) != 0) {
        if (!pin || chunk_take(m, e->nhot + pad, e->ncold, &dst, &cold, &tramp, 0) != 0) {
            if (locked) hv_tr_unlock(m);
            return -1;
        }
        pin = 0;
    }
    e->place_pinned = pin;
    e->place_seg = pin ? HV_JIT_PIN_SEG : (m->jit.seg_words ? chunk.seg : 0u);
    e->place_gen = place_gen;
    e->place_epoch = (!pin && m->jit.seg_words) ? chunk.epoch : 0u;
    e->place_cold_off = e->flat ? ~0u : (uint32_t)((size_t)(cold - m->jit.base));
    for (uint32_t k = 0; k < e->nrel; k++) {
        uint32_t at = e->rel[k].at, target = e->rel[k].target;
        uint8_t kind = e->rel[k].from_cold;
        if (kind == REL_POOL_PATCH) {
            /* A shared TLB-miss slow-path descriptor: patch its low 32 bits with the retry site's word
               offset from jit.base. The high 32 bits hold the guest instruction, left as emitted. */
            if (at < e->npool) {
                uint64_t off = (uint64_t)((dst + target) - m->jit.base);
                e->pool[at] = (e->pool[at] & ~0xffffffffull) | (uint32_t)off;
            }
        } else if (kind >= REL_TRAMP_COLD) {
            /* A branch in the block to one of its chunk's shared loaders: the loader's address is
               the chunk base plus its word offset (TRAMP_*), within B's reach. */
            int cold_part = kind == REL_TRAMP_COLD;
            uint32_t *w = cold_part ? e->cold : e->hot;
            patch_branch(&w[at], (tramp + target) - ((cold_part ? cold : dst) + at));
        } else if (kind) patch_branch(&e->cold[at], (dst + target) - (cold + at));
        else patch_branch(&e->hot[at], (cold + target) - (dst + at));
    }
    /* The cross-page addend each exit chains with, which put_branch_exit gave the slot as the block was emitted:
       a replayed plan's site has none of its own (nothing in the file is a host address), and the slot it is handed
       may be one another exit had before a flush or an eviction (its stale addend is still in the slot, or 0 from a
       fresh one). Left like that, chain() refuses every exit of a replayed block for ever -- the stale addend
       almost never matches the page the target is in now -- so every entry of the block goes through the dispatcher
       (entries 100% chain fill, an IJC fill each, in the 2026-12-18 log of macOS 27's scheduler). Placement gives
       it again, as it does the slot's other state: 0 when the target is in the block's own page (the same mapping
       as the block's, nothing to check), else looked up now, as put_branch_exit looks it up (1 when the target
       page is not mapped yet: no addend, and not the block's own page either). A fresh translation's
       slots already hold what its emit found, so only a replay looks them up again. */
    const uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
    const uint64_t block_page = b->va & ~page_mask;
    if (replayed) {
        for (uint32_t k = 0; k < e->nsite; k++) {
            if (e->site[k].slot == HV_TC_SITE_UNIT) continue;
            uint64_t t = e->site[k].target;
            uint64_t xa = 0;
            if ((t & ~page_mask) != block_page) {
                xa = cross_addend(m, e->site[k].flags, t);
                /* The target page is mapped nowhere yet: the addend is not known, and 0 would say the target is
                   in this block's own page -- the early chain below and chain() would then take the block for
                   that page and jump to whatever body it names. 1 is no addend (every one is 16 KB aligned);
                   chain() takes 1 as "no addend to check", the exit's baked TLB check gating its site. */
                if (!xa) xa = 1u;
            }
            m->slot_xa[e->site[k].slot] = xa;
        }
    }
    /* Exits in the page to blocks that exist already (or back to this one's
       start) are chained now, in the copy about to be written: no trip through
       the dispatcher to do it. As chain() does for the rest.

       Only while the page still holds what it held when this block read it: a guest write during the translation
       bumps page_gen and drops every block of the page, but the blocks dropped are still in the hash with the old gen,
       so hv_block_find below would hand one back and this would patch a B into a body whose page has since been
       rewritten -- after the invalidation that would have unchained it, and with nothing recorded on the page's list
       (commit_slots gets `fresh` = 0 for exactly this case), so nothing would ever undo it. The stale body either
       runs instructions the page no longer holds or is put back by lookup() under a new generation, and the B then
       leads into the middle of a block. The same condition is what makes the exits below listable. */
    int page_current = b->ram && __atomic_load_n(&b->ram->page_gen[hv_block_pg(b)], __ATOMIC_SEQ_CST) == b->gen;
    memset(e->site_tvalid, 0, e->nsite);
    for (uint32_t k = 0; k < e->nsite && !m->trace && page_current; k++) { /* tracing logs every block entry */
        if (e->site[k].slot == HV_TC_SITE_UNIT) continue; /* a unit link: patched by the unit's linker */
        uint32_t slot = e->site[k].slot;
        uint64_t t = e->site[k].target;
        if (m->slot_xa[slot] || e->site[k].flags != b->flags || t == m->stop_pc || t == m->stop_pc2) continue; /* the dispatcher stops there */
        const uint32_t *code = NULL;
        if (t == b->va) code = dst;
        else {
            uint64_t pa = (b->pa & ~page_mask) | (t & page_mask);
            HvBlock *tb = hv_block_find(m, hv_block_hash(t, pa, b->flags), t, pa, b->flags, b->gen);
            /* Only to this CPU's own blocks: one another CPU just wrote must be
               entered through an isb first (the dispatcher, a light lookup). And only to a block its own page still
               backs, though that is page_current's job here: the check is kept per target because a block that is
               stale for any other reason is exactly what must not be chained to. */
            if (tb && (tb->maker & 0x7fu) == (b->maker & 0x7fu) && tb->ram && __atomic_load_n(&tb->ram->page_gen[hv_block_pg(tb)], __ATOMIC_SEQ_CST) == tb->gen)
                code = tb->code;
            /* A pinned block's exit must not chain into a ring block: the ring segment taken back would leave
               its B pointing into overwritten code (the pinned block itself is never evicted). */
            if (code && e->place_pinned && hv_jit_seg_of(m, code) != HV_JIT_PIN_SEG) code = NULL;
        }
        if (!code) continue;
        /* The target's segment is being taken back: its blocks are out of the hash and its code is
           on its way to the ring's refill, so the exit keeps its stub. The commit re-checks this
           under the translation lock and undoes a patch that was made before the eviction began. */
        if (hv_evict_chain_refused(m, hv_jit_seg_of(m, code))) continue;
        uint32_t tseg = hv_jit_seg_of(m, code);
        e->site_tseg[k] = tseg;
        e->site_tepoch[k] = (tseg != HV_JIT_PIN_SEG && m->jit.seg_words && tseg < HV_JIT_MAX_SEGS)
                                 ? m->jit.seg_epoch[tseg] : 0u;
        e->site_tvalid[k] = 1;
        m->slots[slot] = hv_slot_enc(m, code);
        uint32_t at = e->site[k].at;
        int64_t off = code - ((e->site[k].cold ? cold : dst) + at);
        /* As chain(): a direct B only to a target that cannot outlive the site (the pinned tier, or
           this block's own segment); another segment's chain stays in the slot. */
        int may_patch = tseg == HV_JIT_PIN_SEG || tseg == e->place_seg;
        if (may_patch && off >= -(1 << 25) && off < (1 << 25)) {
            (e->site[k].cold ? e->cold : e->hot)[at] = 0x14000000u | (uint32_t)(off & 0x3ffffff);
            e->site[k].patched = 1;
        }
        if (may_patch && e->site[k].has_cond && hv_branch_retarget(&e->hot[e->site[k].cond_at], code - (dst + e->site[k].cond_at)))
            e->site[k].patched = 1;
        if (m->stats_interval) m->stats.chained_early++;
    }
    /* The slot number each stub carries, which the emitter left zero: a slot number means nothing
       across boots, and a replayed block is placed with a slot replay took for it, not the one its
       plan was recorded with. Written into the copy that is about to go to the JIT, with the slot's
       target guest VA in the side array the chain thunk reads it from. site.target is this boot's
       (use_plan moved it by the slide), so the thunk leaves with the right address for a replayed
       block too. */
    for (uint32_t k = 0; k < e->nsite; k++) {
        if (e->site[k].slot == HV_TC_SITE_UNIT) continue;
        uint32_t idx = e->site[k].slot, stub = e->site[k].stub;
        int is_cold = e->site[k].stub_cold;
        uint32_t *part = is_cold ? e->cold : e->hot, *part_dst = is_cold ? cold : dst;
        int64_t off = (int64_t)(tramp - (part_dst + stub + 1));
        part[stub + 1] = 0x94000000u | ((uint32_t)off & 0x3ffffffu);
        *stub_data(e, stub, is_cold) = idx;
        hv_slot_target_set(m, idx, e->site[k].target);
    }
    if (e->flat) {
        hv_jit_write(&m->jit, dst, e->hot, e->pool_at * 4);
        hv_jit_write(&m->jit, dst + e->pool_at, e->pool, e->npool * 8);
    } else {
        hv_jit_write(&m->jit, dst, e->hot, e->nhot * 4);
        hv_jit_write(&m->jit, cold, e->cold, e->pool_at * 4);
        hv_jit_write(&m->jit, cold + e->pool_at, e->pool, e->npool * 8);
    }
    /* The async page pass holds the translation lock through this placement so its reservation
       and writes cannot straddle an eviction or flush. The instruction-cache pass is not part of
       that reservation: the block is not in the hash until its publish (preplace_publish checks
       the placement's generation again), so finishing it after the unlock keeps the barrier out
       of the critical section from which the 2026-12-31 log showed `publish` held 5-6.6% of a
       CPU while a placement ran. A CPU's placement (locked == 0) was never under the lock here. */
    if (locked) hv_tr_unlock(m);
    hv_jit_finish2(&m->jit, dst, e->nhot, e->flat ? NULL : cold, e->flat ? 0 : e->ncold); /* one wait for both parts */
    b->code = dst;
    for (uint32_t k = 0; k < e->nsite; k++) {
        if (e->site[k].slot == HV_TC_SITE_UNIT) {
            /* A page unit's direct branch: remember its word and target for the unit's linker. */
            if (unit_map_tls && n_unit_links < UNIT_MAX_LINKS) {
                unit_links[n_unit_links].word = (e->site[k].cold ? cold : dst) + e->site[k].at;
                unit_links[n_unit_links].target = e->site[k].target;
                unit_links[n_unit_links].seg = e->place_seg;
                unit_links[n_unit_links].gen = e->place_gen;
                unit_links[n_unit_links].epoch = e->place_epoch;
                n_unit_links++;
            }
            continue;
        }
        m->slot_site[e->site[k].slot] = hv_slot_enc(m, (e->site[k].cold ? cold : dst) + e->site[k].at);
        m->slot_stub[e->site[k].slot] = hv_slot_enc(m, (e->site[k].stub_cold ? cold : dst) + e->site[k].stub);
        m->slot_cond[e->site[k].slot] = e->site[k].has_cond ? hv_slot_enc(m, dst + e->site[k].cond_at) : 0u;
    }
    return 0;
}

/* -- The page pre-decode pass. A block's own plan answers only the entry point it was made from;
   every other way into the same code -- a return, an indirect branch, a call from elsewhere --
   starts a block at another address, which is what the desktop spends its translation on (the
   2026-12-27 log: 25-95K blocks/s during desktop use, the code cache ring turning over every
   few tens of seconds). Those starts are predictable: a return lands after a call, an indirect
   branch leaves after itself, a direct branch targets one place. So when a user page is first
   translated, decode its other plausible starts and record their plans without placing them, so
   the block is answered from the cache when it is really wanted -- this boot (a return after the
   ring took its block back) and, for a mapping that has an anchor, the next boot and the next
   process too.

   The recording goes through the ordinary gate (record_plan): the arena is not filled with
   predictions, because each key is marked seen once first (hv_trans_cache_hot) -- the gate takes
   the plan while the arena is below its warm threshold, and past it only when the block really
   executes (the mark's second sighting). Runs once per page: the caller passes it only when it
   had just marked the page as carrying code. Nothing is placed, so no JIT region, no exits and
   no chains: the slots the emitter took for the plans' exits go straight back. */
/* Discard the slots a placement took when it is dropped before publication. A full flush restarted
   the slot numbers from zero, and the image restore or a new block may own these indices now, so a
   placement from before it leaves them alone; an eviction frees only slots its committed blocks
   owned, so a placement's own slots are still its to clear. Called under the translation lock. */
static void discard_placed_slots(HvMachine *m) {
    Emit *e = &E;
    if (e->place_gen != (uint32_t)__atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)) {
        e->nsite = 0;
        return;
    }
    hv_translate_discard_slots(m);
}

/* Publish a block whose words hv_translate_place already put in the JIT region, as a plain block
   of this CPU's: a pre-placed block's exits chain normally (no page-unit links are part of it).
   This is the dispatcher's publish tail (core/dispatch.c) with the room and duplicate checks
   hv_translate_unit_try runs its own pass under. Returns 1 when the block is in the hash, 0 when
   it is not (another CPU's, a flush under way, no room for its record). */
static int preplace_publish(HvMachine *m, HvRam *ram, uint64_t pg, HvBlock *nb, uint32_t gen) {
    uint32_t hh = hv_block_hash(nb->va, nb->pa, nb->flags);
    uint32_t seg = hv_translate_placed_seg();
    hv_tr_lock(m, HV_TR_PUBLISH);
    if (m->flush_pending || __atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) != gen ||
        hv_translate_placed_stale(m)) {
        discard_placed_slots(m);
        hv_tr_unlock(m);
        return 0;
    }
    if (hv_block_find(m, hh, nb->va, nb->pa, nb->flags, gen)) {
        hv_translate_discard_slots(m);   /* another CPU placed it: its space stays used until its segment is taken back */
        hv_tr_unlock(m);
        return 0;
    }
    uint32_t tc = m->seg_chunk_tail[seg];
    if ((tc == ~0u || m->chunk_len[tc] >= m->block_chunk) && m->free_chunk_head == ~0u) {
        hv_translate_discard_slots(m);   /* no room for the record: the code stays where placement put it, unreferenced */
        hv_tr_unlock(m);
        return 0;
    }
    if (hv_translate_commit_slots(m, NULL, pg) != 0) {
        hv_translate_discard_slots(m);
        hv_tr_unlock(m);
        return 0;
    }
    HvBlock *dst = hv_alloc_block_in_seg(m, seg);
    if (dst) {
        *dst = *nb;
        m->block_cold[dst - m->blocks] = hv_translate_placed_cold(); /* the placed-code image reads it (core/jit_image.c) */
        hv_seg_space_note(m, dst->code, (nb->flags & HV_BLOCK_EL1) || !hv_self ? ~0ull : hv_space_key(hv_self));
        m->nblocks++;
        m->stats.translations++;
        m->stats.aot_placed++;
        dst->next = m->hash[hh];
        if (dst->next) dst->next->hash_prev = (uint32_t)(dst - m->blocks) + 1;
        __atomic_store_n(&m->hash[hh], dst, __ATOMIC_RELEASE);
    }
    hv_tr_unlock(m);
    return dst != NULL;
}

/* The pass itself, on whichever thread runs it (the translating CPU's, or the async worker's with
   the CPU's index for the maker id): it touches only the machine, the page's RAM and thread-local
   emitter state, so a worker thread does it exactly as a CPU thread does. */
static void precache_page_impl(HvMachine *m, uint32_t cpu_index, uint64_t page_va, uint64_t page_pa, uint32_t flags,
                               uint64_t gen, const uint32_t *w, uint64_t skip_va) {
    HvTransCache *c = &m->trans_cache;
    int aot = hv_knob[HV_K_AOT] != 0;
    if (!w) return;
    if (!aot && (!hv_knob[HV_K_PRECACHE] || !c->recording || !c->arena || !c->entries)) return;
    HvRam *ram = hv_ram_lookup(m, page_pa);
    if (!ram || page_pa - ram->pa + (1ull << HV_TLB_PAGE_BITS) > ram->size) return;
    uint64_t pg = (page_pa - ram->pa) >> HV_TLB_PAGE_BITS;
    /* Candidates: the page's own start, every in-page branch target, and the word after every
       call and indirect branch. The scan is the guest's own words, as the fetch read them. */
    uint32_t cands[64];
    uint32_t ncands = 0;
    cands[ncands++] = 0;
    enum { PAGE_INSNS = 1u << (HV_TLB_PAGE_BITS - 2) };   /* a 16 KB page is 4096 words */
    for (uint32_t i = 0; i < PAGE_INSNS && ncands < 64; i++) {
        uint32_t a = w[i];
        uint32_t t = ~0u;
        if ((a & 0x7c000000u) == 0x14000000u) {                      /* B / BL */
            int64_t imm = ((int64_t)(a & 0x3ffffffu) << 38) >> 36;    /* sign-extend 26, *4 */
            int64_t to = (int64_t)i + (imm >> 2);
            if (to >= 0 && to < (int64_t)PAGE_INSNS && (uint32_t)to != i && ncands < 64)
                cands[ncands++] = (uint32_t)to;
            t = i + 1;                                               /* after BL: the return site */
        } else if ((a & 0xff000010u) == 0x54000000u || (a & 0x7e000000u) == 0x34000000u) {
            int64_t imm = ((int64_t)((a >> 5) & 0x7ffffu) << 45) >> 43; /* sign-extend 19, *4 */
            int64_t to = (int64_t)i + (imm >> 2);
            if (to >= 0 && to < (int64_t)PAGE_INSNS && (uint32_t)to != i)
                if (ncands < 63) cands[ncands++] = (uint32_t)to;
        } else if ((a & 0x7e000000u) == 0x36000000u) {               /* TBZ / TBNZ */
            int64_t imm = ((int64_t)((a >> 5) & 0x3fffu) << 50) >> 48; /* sign-extend 14, *4 */
            int64_t to = (int64_t)i + (imm >> 2);
            if (to >= 0 && to < (int64_t)PAGE_INSNS && (uint32_t)to != i && ncands < 64)
                cands[ncands++] = (uint32_t)to;
        } else if ((a & 0xfffffc1fu) == 0xd61f0000u || (a & 0xfffffc1fu) == 0xd63f0000u ||
                   (a & 0xfffffc1fu) == 0xd65f0000u) {               /* BR / BLR / RET */
            t = i + 1;
        }
        if (t < PAGE_INSNS && ncands < 64) cands[ncands++] = t;
    }
    uint64_t anchor = hv_map_anchor_lookup(m, page_va, 1);
    if (!anchor && !aot)
        return;   /* an unanchored mapping's page: its starts replay within this boot only;
                     the volume is not worth the arena on a guess the anchor cannot carry */
    for (uint32_t k = 0; k < ncands; k++) {
        uint32_t i = cands[k];
        uint64_t va = page_va + 4ull * i;
        if (va == skip_va) continue;   /* the block that brought us here: its plan was just recorded */
        if (va == m->stop_pc || va == m->stop_pc2) continue; /* the dispatcher stops there, never a block */
        uint32_t avail = PAGE_INSNS - i;
        uint64_t cpa = page_pa + 4ull * i;
        if (aot) {
            /* HV_AOT: place this start now, from the cache's plan where there is one, so the block
               is in the hash before the guest asks for it -- the page-unit pass's job where that
               pass does not run (a mapping without an anchor, a trace or a verbose run, a region
               whose unit array was not made). The pass arrives at most once per page generation
               and flags (dispatch's new_code_page), so it costs what placing these starts later
               would, paid once and earlier. */
            if (hv_block_find(m, hv_block_hash(va, cpa, flags), va, cpa, flags, (uint32_t)gen)) continue;
            HvBlock nb = { .va = va, .pa = cpa, .flags = flags, .gen = gen, .ram = ram,
                           .maker = (uint8_t)(cpu_index + 1),
                           .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST) };
            __atomic_add_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
            int rp = hv_translate_replay(m, &nb, w + i, avail);
            if (rp < 0 || (rp > 0 && hv_translate_emit(m, &nb, w + i, avail) != 0)) {
                __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
                hv_translate_discard_slots(m);
                continue;
            }
            __atomic_or_fetch(&ram->smc[pg].mask, hv_code_bits(4ull * i, 4ull * (nb.ninsns ? nb.ninsns : 1)), __ATOMIC_SEQ_CST);
            __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
            if (__atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) != gen) { hv_translate_discard_slots(m); break; }
            if (hv_translate_place(m, &nb) != 0) { hv_translate_discard_slots(m); continue; }
            preplace_publish(m, ram, pg, &nb, gen);
            continue;
        }
        HvBlock nb = { .va = va, .pa = cpa, .flags = flags, .gen = gen, .ram = ram,
                       .maker = (uint8_t)(cpu_index + 1),
                       .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST) };
        __atomic_add_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
        if (hv_trans_cache_find_key(c, nb.va, nb.pa, nb.flags, anchor, NULL) < 0 &&
            hv_translate_emit(m, &nb, w + i, avail) == 0) {
            /* Mark the key as seen once: the gate takes the plan now if the arena is below its
               warm threshold, and takes it even past the threshold when the block really runs. */
            hv_trans_cache_hot(c, nb.va, nb.pa, nb.flags);
            record_plan(m, &nb);
        }
        hv_translate_discard_slots(m);   /* the exits' slots go back: nothing was placed */
        __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
    }
}


/* The page pass for a caller that holds the page's bytes (core/dispatch.c's translating thread). */
void hv_translate_precache_page(HvCpu *cpu, uint64_t page_va, uint64_t page_pa, uint32_t flags,
                                uint64_t gen, void *host, uint64_t skip_va) {
    precache_page_impl(cpu->m, cpu->index, page_va, page_pa, flags, gen, (const uint32_t *)host, skip_va);
}

/* -- Page units (HV_UNIT). A user page's first translation translates the page's other plausible
   block starts in one go -- the same starts hv_translate_precache_page records plans for: the page's
   own start, every in-page branch target and the word after every call and indirect branch -- and
   places them in the ring (or the pinned tier for the shared cache), each a plain translation whose
   same-page exits to the unit's own starts are direct B links (put_branch_exit's unit_link, patched
   here once every block has its address). The blocks are published together, so a return, an indirect
   branch or another process's entry into the same code finds the translation already placed instead
   of a page of cold misses; the slot arrays and the dispatcher's chaining are not needed for any edge
   inside the unit (a link carries its exit_req check where a chained exit's stub would).
   Runs on the translating CPU's thread after the first block was published, under the page's xlat
   count (the caller's), so a write landing during the pass drops the page and the pass's blocks are
   stale; nothing of it is published then. Returns 0 when the pass ran, -1 when skipped. */
static int hv_translate_unit_try_impl(HvMachine *m, uint32_t cpu_index, uint64_t page_va, uint64_t page_pa,
                                      uint32_t flags, uint64_t gen, uint64_t first_va);

int hv_translate_unit_try(HvCpu *cpu, uint64_t page_va, uint64_t page_pa, uint32_t flags, uint64_t gen, HvBlock *first) {
    if (!cpu || !cpu->m) return -1;
    return hv_translate_unit_try_impl(cpu->m, cpu->index, page_va, page_pa, flags, gen, first ? first->va : ~0ull);
}

/* The pass itself: only the machine, the page and thread-local emitter/unit state are touched, so the
   async worker runs it exactly as a translating CPU thread does (first_va is the block that brought
   the page here, ~0 when none). */
static int hv_translate_unit_try_impl(HvMachine *m, uint32_t cpu_index, uint64_t page_va, uint64_t page_pa,
                                      uint32_t flags, uint64_t gen, uint64_t first_va) {
    if (!m || !hv_knob[HV_K_UNIT] || !m->main_ram) return -1;
    if (m->trace || m->log >= 2) return -1;
    uint8_t map[(1u << (HV_TLB_PAGE_BITS - 2)) / 8];
    memset(map, 0, sizeof map);
    const uint32_t PAGE_INSNS = 1u << (HV_TLB_PAGE_BITS - 2);
    uint32_t cands[64];
    uint32_t ncands = 0;
    cands[ncands++] = 0;
    if (first_va != ~0ull) {
        uint32_t fi = (uint32_t)((first_va - page_va) >> 2);
        if (fi < PAGE_INSNS && ncands < 64) cands[ncands++] = fi; /* the block that brought us here: a unit start too */
    }
    HvRam *ram = hv_ram_lookup(m, page_pa);
    if (!ram || !ram->unit || page_pa - ram->pa + (1ull << HV_TLB_PAGE_BITS) > ram->size) return -1;
    uint64_t pg = (page_pa - ram->pa) >> HV_TLB_PAGE_BITS;
    uint64_t stamp = ((uint64_t)(gen & 0xffffffffu) << 32) | ((uint64_t)(flags & 0x3fu) << 24) |
                     ((uint64_t)__atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST) & 0xffffffu) | 1ull;
    uint64_t seen = __atomic_load_n(&ram->unit[pg], __ATOMIC_ACQUIRE);
    if (seen == stamp) return -1;
    /* One pass per page generation and flags, even when the translating CPU and the worker race for
       it: only the thread that moves the stamp from what it read runs the pass. */
    if (!__atomic_compare_exchange_n(&ram->unit[pg], &seen, stamp, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return -1;
    const uint32_t *w = (const uint32_t *)(ram->host + (page_pa - ram->pa));
    if (__atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) != gen) return -1;
    for (uint32_t i = 0; i < PAGE_INSNS && ncands < 64; i++) {
        uint32_t a = w[i];
        uint32_t t = ~0u;
        if ((a & 0x7c000000u) == 0x14000000u) {                      /* B / BL */
            int64_t imm = ((int64_t)(a & 0x3ffffffu) << 38) >> 36;
            int64_t to = (int64_t)i + (imm >> 2);
            if (to >= 0 && to < (int64_t)PAGE_INSNS && (uint32_t)to != i && ncands < 64)
                cands[ncands++] = (uint32_t)to;
            t = i + 1;
        } else if ((a & 0xff000010u) == 0x54000000u || (a & 0x7e000000u) == 0x34000000u) {
            int64_t imm = ((int64_t)((a >> 5) & 0x7ffffu) << 45) >> 43;
            int64_t to = (int64_t)i + (imm >> 2);
            if (to >= 0 && to < (int64_t)PAGE_INSNS && (uint32_t)to != i && ncands < 63) cands[ncands++] = (uint32_t)to;
        } else if ((a & 0x7e000000u) == 0x36000000u) {               /* TBZ / TBNZ */
            int64_t imm = ((int64_t)((a >> 5) & 0x3fffu) << 50) >> 48;
            int64_t to = (int64_t)i + (imm >> 2);
            if (to >= 0 && to < (int64_t)PAGE_INSNS && (uint32_t)to != i && ncands < 64) cands[ncands++] = (uint32_t)to;
        } else if ((a & 0xfffffc1fu) == 0xd61f0000u || (a & 0xfffffc1fu) == 0xd63f0000u ||
                   (a & 0xfffffc1fu) == 0xd65f0000u) {               /* BR / BLR / RET */
            t = i + 1;
        }
        if (t < PAGE_INSNS && ncands < 64) cands[ncands++] = t;
    }
    /* The map of starts: bit i set for every candidate. An exit whose target is not a start (a branch
       into the middle of a block, or a target outside the candidates' cap) stays an ordinary exit. */
    for (uint32_t k = 0; k < ncands; k++) map[cands[k] >> 3] |= (uint8_t)(1u << (cands[k] & 7));
    enum { UNIT_MAX_BLOCKS = 64 };
    HvBlock nb[UNIT_MAX_BLOCKS];
    uint32_t nplaced = 0, npub = 0;
    uint32_t maker = (uint32_t)((uint8_t)(cpu_index + 1) | HV_MAKER_UNIT);
    n_unit_links = 0;
    hv_translate_unit_context(map);
    for (uint32_t k = 0; k < ncands; k++) {
        uint32_t i = cands[k];
        uint64_t va = page_va + 4ull * i;
        if (va == m->stop_pc || va == m->stop_pc2) continue; /* the dispatcher stops there, never a block */
        uint32_t avail = PAGE_INSNS - i;
        /* A block already made for this start (the one that brought us here, or another CPU's) is kept:
           only its missing starts are translated. */
        uint32_t hh = hv_block_hash(va, page_pa + 4ull * i, flags);
        int have = 0;
        for (uint32_t q = 0; q < nplaced; q++)
            if (nb[q].va == va) { have = 1; break; }
        if (!have && hv_block_find(m, hh, va, page_pa + 4ull * i, flags, (uint32_t)gen)) have = 1;
        if (have) continue;
        memset(&nb[nplaced], 0, sizeof nb[nplaced]);
        nb[nplaced].va = va;
        nb[nplaced].pa = page_pa + 4ull * i;
        nb[nplaced].flags = (uint16_t)flags;
        nb[nplaced].gen = (uint32_t)gen;
        nb[nplaced].ram = ram;
        nb[nplaced].maker = (uint8_t)maker;
        nb[nplaced].jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
        int rp = hv_translate_replay(m, &nb[nplaced], w + i, avail);
        if (rp < 0 || (rp > 0 && hv_translate_emit(m, &nb[nplaced], w + i, avail) != 0)) {
            __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
            hv_translate_discard_slots(m);
            continue;
        }
        __atomic_or_fetch(&ram->smc[pg].mask, hv_code_bits(4ull * i, 4ull * (nb[nplaced].ninsns ? nb[nplaced].ninsns : 1)), __ATOMIC_SEQ_CST);
        __atomic_sub_fetch(&ram->smc[pg].xlat, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) != gen) { hv_translate_discard_slots(m); break; }
        uint32_t links_before = n_unit_links;
        if (hv_translate_place(m, &nb[nplaced]) != 0) { hv_translate_discard_slots(m); continue; }
        uint32_t seg = hv_translate_placed_seg();
        /* Publish this block at once (under the translation lock, as lookup does): its unit links all
           point at cold fallbacks until the unit's linker runs, so a CPU that finds it early runs its
           exits to the dispatcher correctly instead of a half-patched link. */
        hv_tr_lock(m, HV_TR_PUBLISH);
        if (m->flush_pending || __atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) != gen ||
            hv_translate_placed_stale(m)) {
            discard_placed_slots(m);
            n_unit_links = links_before;
            hv_tr_unlock(m);
            break;
        }
        if (!hv_block_find(m, hh, va, page_pa + 4ull * i, flags, (uint32_t)gen)) {
            uint32_t tc = m->seg_chunk_tail[seg];
            int room = !((tc == ~0u || m->chunk_len[tc] >= m->block_chunk) && m->free_chunk_head == ~0u);
            if (room && hv_translate_commit_slots(m, NULL, pg) == 0) {
                HvBlock *dstb = hv_alloc_block_in_seg(m, seg);
                if (dstb) {
                    *dstb = nb[nplaced];
                    m->block_cold[dstb - m->blocks] = hv_translate_placed_cold(); /* the placed-code image reads it (core/jit_image.c) */
                    hv_seg_space_note(m, dstb->code, (dstb->flags & HV_BLOCK_EL1) || !hv_self ? ~0ull : hv_space_key(hv_self));
                    m->nblocks++;
                    m->stats.translations++;
                    dstb->next = m->hash[hh];
                    if (dstb->next) dstb->next->hash_prev = (uint32_t)(dstb - m->blocks) + 1;
                    __atomic_store_n(&m->hash[hh], dstb, __ATOMIC_RELEASE);
                    npub++;
                }
            } else {
                /* No room for the block record: its code stays where placement put it, unreferenced. */
            }
        } else {
            hv_translate_commit_slots(m, NULL, pg);
        }
        hv_tr_unlock(m);
        nplaced++;
        if (nplaced >= UNIT_MAX_BLOCKS) break;
    }
    hv_translate_unit_context(NULL);
    if (!npub) { hv_translate_unit_links_clear(); return 0; }
    if (__atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST) == gen && !m->flush_pending) {
        hv_tr_lock(m, HV_TR_PUBLISH);
        /* Patch the unit's direct links (the words put_branch_exit's unit_link left as B to their
           fallback): each goes to the target block of the unit when the block is there and in B's
           reach; a link with no target keeps its fallback (which exits at the target). One instruction
           cache pass for all of them. */
        uint32_t nlinks = hv_translate_unit_links();
        static __thread uint32_t *words[UNIT_MAX_LINKS];
        uint32_t nw = 0;
        for (uint32_t l = 0; l < nlinks; l++) {
            uint32_t *word = NULL;
            uint64_t target = 0;
            if (!hv_translate_unit_link_get(m, l, &word, &target) || !word) continue;
            uint64_t tpa = (page_pa & ~((1ull << HV_TLB_PAGE_BITS) - 1)) | (target & ((1ull << HV_TLB_PAGE_BITS) - 1));
            HvBlock *tb = hv_block_find(m, hv_block_hash(target, tpa, flags), target, tpa, flags, (uint32_t)gen);
            if (!tb || !tb->code) continue;
            /* A unit link is a plain B with no slot to unchain it, so it may only lead to a block of
               the link's own JIT segment (the pinned tier counts as one: it is never taken back). A
               link into any other segment would still branch into that segment's freed code once
               the ring takes the segment back and a newer block that owns the link survives; such
               a link keeps its cold fallback, which exits to the dispatcher at the target. */
            if (hv_jit_seg_of(m, tb->code) != hv_jit_seg_of(m, word)) { m->stats.unit_links_skipped++; continue; }
            int64_t off = tb->code - word;
            if (off < -(1 << 25) || off >= (1 << 25)) continue;
            uint32_t insn = 0x14000000u | (uint32_t)(off & 0x3ffffff);
            hv_jit_write(&m->jit, word, &insn, 4);
            if (nw < UNIT_MAX_LINKS) words[nw++] = word;
        }
        if (nw) hv_jit_finish_words(&m->jit, words, nw);
        hv_tr_unlock(m);
        m->stats.unit_passes++;
        m->stats.unit_blocks += nplaced;
        m->stats.unit_links += nw;
    }
    hv_translate_unit_links_clear();
    return 0;
}

/* The async worker's job (HV_ASYNC, core/machine.c): same pass the translating CPU would have run in
   core/dispatch.c's tail -- the page unit when it applies, else the pre-decode pass -- on the page
   as it is now. The page may have been written or unmapped while the job waited: its page generation
   is checked and each pass re-checks it as it goes; a dropped job costs only a stale plan at worst.
   hv_self is NULL on this thread, so cross_addend() answers 0 for a cross-page exit: the block is
   emitted with the unknown-addend check (the same path a replay of it takes), which is correct and
   only gives up the baked in-page exit check on those starts. */
void hv_translate_page_async(HvMachine *m, const HvPageJob *job) {
    if (!m || !job) return;
    if (job->flags & HV_BLOCK_EL1) return; /* user pages only: an EL1 maker id would reach compat_match from a non-CPU thread */
    HvRam *ram = hv_ram_lookup(m, job->page_pa);
    if (!ram || job->page_pa - ram->pa + (1ull << HV_TLB_PAGE_BITS) > ram->size) return;
    uint64_t pg = (job->page_pa - ram->pa) >> HV_TLB_PAGE_BITS;
    if (__atomic_load_n(&ram->page_gen[pg], __ATOMIC_ACQUIRE) != job->gen) return;
    const uint32_t *w = (const uint32_t *)(ram->host + (job->page_pa - ram->pa));
    int unit_ran = 0;
    if (hv_knob[HV_K_UNIT] && ram->unit && !m->trace && m->log < 2)
        unit_ran = hv_translate_unit_try_impl(m, job->cpu_index, job->page_va, job->page_pa, job->flags, job->gen, job->skip_va) == 0;
    if (!unit_ran && m->trans_cache.recording)
        precache_page_impl(m, job->cpu_index, job->page_va, job->page_pa, job->flags, job->gen, w, job->skip_va);
}

uint32_t hv_translate_placed_seg(void) { return E.place_seg; }
int hv_translate_placed_stale(HvMachine *m) { return placed_stale(m, E.place_seg, E.place_gen, E.place_epoch); }
/* The last placement's cold part as a JIT word offset (~0: flat, none): what the placed-code image's
   capture records beside the block (core/jit_image.c), whose restore writes it back. Read before
   the next placement on this thread. */
uint32_t hv_translate_placed_cold(void) { return E.place_cold_off; }

/* One exit slot, for the placed-code image's restore: the same allocation placement's emit takes
   (~0 when there are none, which leaves the block to its plan). */
uint32_t hv_translate_take_slot(HvMachine *m) { return slot_take(m); }

/* The host addend a cross-page exit chains with, as placement computes it for a replayed plan
   (core/translate.c): what the restore's slots carry for exits to another page. */
uint64_t hv_translate_cross_addend(HvMachine *m, uint32_t flags, uint64_t target) {
    return cross_addend(m, flags, target);
}

/* The shared chunk trampoline and its length (core/translate.c): the words a chunk starts with,
   which the placed-code image's restore writes at each chunk it puts blocks back into. */
const uint32_t *hv_chunk_tramp(void) { return chunk_tramp; }
size_t hv_chunk_tramp_count(void) { return CHUNK_TRAMP_WORDS; }

void hv_translate_discard_slots(HvMachine *m) {
    Emit *e = &E;
    for (uint32_t k = 0; k < e->nsite; k++) {
        if (e->site[k].slot == HV_TC_SITE_UNIT) continue;
        uint32_t idx = e->site[k].slot;
        m->slots[idx] = 0;
        hv_slot_target_set(m, idx, 0);
        m->slot_site[idx] = 0;
        m->slot_stub[idx] = 0;
        m->slot_cond[idx] = 0;
        m->slot_xa[idx] = 0;
        m->slot_xpa[idx] = 0;
        m->slot_tseg[idx] = 0;
        hv_slot_trash_push(m, idx);
    }
    e->nsite = 0;
}

/* Undo an early chain's patch (the site's B back to its stub, the hot part's conditional back to
   the site, the slot unnamed): the exit goes through its stub, as an unchained exit already does.
   Nothing is tagged and nothing joins the segment's incoming list, so no later eviction looks for
   a branch that no longer exists. Called under the translation lock. Return 1 when it undid
   something. */
static int slot_chain_undo(HvMachine *m, uint32_t idx) {
    uint32_t *site = hv_slot_dec(m, m->slot_site[idx]), *stub = hv_slot_dec(m, m->slot_stub[idx]);
    uint32_t *cond = hv_slot_dec(m, m->slot_cond[idx]);
    if (site && stub) {
        uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
        if (*site != insn && hv_site_is_branch(site)) {
            hv_jit_write(&m->jit, site, &insn, 4);
            hv_jit_finish_branch(&m->jit, site);
        }
        if (cond) {
            uint32_t back = *cond;
            if (hv_branch_retarget(&back, site - cond) && back != *cond) {
                hv_jit_write(&m->jit, cond, &back, 4);
                hv_jit_finish(&m->jit, cond, 1);
            }
        }
    }
    m->slots[idx] = 0;
    m->slot_xa[idx] = 0;
    return 1;
}

/* The commit-side half of the placement guard (hv_evict_chain_refused, core/machine.h): the early
   chain patched the exit's B to a block in the segment being taken back before the eviction began,
   and the publish's wait on the translation lock (evict_begin holds it while it drops the segment's
   blocks and flips its state) delivered the commit after the scan. The commit re-checks under the
   lock and undoes the patch instead of tagging it in. */
int hv_slot_chain_undo_evict(HvMachine *m, uint32_t target_seg, uint32_t idx) {
    if (!hv_evict_chain_refused(m, target_seg)) return 0;
    return slot_chain_undo(m, idx);
}

/* ram: HV_REVIVE, the block's page; its exits chained as placed are all within that page, so they go on its list. */
int hv_translate_commit_slots(HvMachine *m, HvRam *ram, uint64_t pg) {
    Emit *e = &E;
    if (!e->nsite) return 0;
    uint32_t seg = e->place_seg;
    if (m->seg_slots_len[seg] + e->nsite > m->seg_slots_cap[seg]) {
        uint32_t cap = m->seg_slots_cap[seg] ? m->seg_slots_cap[seg] * 2u : 4096u;
        while (cap < m->seg_slots_len[seg] + e->nsite) cap *= 2u;
        uint32_t *arr = realloc(m->seg_slots[seg], (size_t)cap * sizeof *arr);
        if (!arr) return -1;
        m->seg_slots[seg] = arr;
        m->seg_slots_cap[seg] = cap;
    }
    for (uint32_t k = 0; k < e->nsite; k++) {
        if (e->site[k].slot == HV_TC_SITE_UNIT) continue; /* a unit link: no slot to register */
        uint32_t idx = e->site[k].slot;
        m->seg_slots[seg][m->seg_slots_len[seg]++] = idx;
        if (m->slots[idx]) {
            uint32_t target_seg = hv_jit_seg_of(m, hv_slot_dec(m, m->slots[idx]));
            /* The early chain's patch can predate the eviction of the segment it points into: the
               publish waits on the translation lock (evict_begin holds it while it drops the
               segment's blocks and flips its state), and a commit that arrives after it sees the
               eviction in flight. The patch is undone instead of tagged in. The async worker can
               also place, lose its CPU, and commit only after the target segment's eviction has
               finished (its epoch moved): check that too. */
            int undo = hv_evict_chain_refused(m, target_seg);
            if (!undo && e->site_tvalid[k] && e->site_tseg[k] == target_seg &&
                target_seg != HV_JIT_PIN_SEG && m->jit.seg_words && target_seg < HV_JIT_MAX_SEGS &&
                e->site_tepoch[k] != m->jit.seg_epoch[target_seg]) undo = 1;
            if (undo) { slot_chain_undo(m, idx); continue; }
            hv_slot_target_insert(m, target_seg, e->place_seg, idx, e->site[k].patched);
            /* Listed only when this slot's own B really was rewritten to a block by this placement: hv_invalidate_code
               takes a listed slot back to its stub, which is where an unpatched exit already goes, so writing that
               would only be a no-op -- except over a B that the dispatcher chained later, on an exit that is
               unpatched now precisely because its page was written before it was ever chained. Such a slot is listed
               by chain() on whichever page it then chains into, and is not this page's to undo. */
            if (ram && e->site[k].patched && !m->slot_xa[idx]) {
                m->slot_xpa[idx] = hv_xpa_enc(m, ram, pg);
                hv_slot_xlist_insert(m, ram, pg, idx);
            }
        }
    }
    e->nsite = 0;
    return 0;
}

int hv_translate_block(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail) {
    if (hv_translate_emit(m, b, code, avail) != 0) return -1;
    return hv_translate_place(m, b);
}

_Static_assert(HV_TRANS_CACHE_MAX_WORDS == MAX_WORDS && HV_TRANS_CACHE_MAX_POOL == MAX_LITS &&
               HV_TRANS_CACHE_MAX_RELS == MAX_RELS && HV_TRANS_CACHE_MAX_SITES == MAX_OOL,
               "the cache's limits are the emitter's buffers");

/* Phase 3, the reading half: fill the emitter's buffers from a cached plan instead of decoding and
   emitting again. The caller matched the block's bytes (their hash), VA and flags against the
   entry (the physical page may differ), so a plan can never place code for a page that holds
   something else, and a block is only replayed at the virtual address it was translated for.

   This does not place anything: the caller places what is in the buffer exactly as it places a
   fresh translation. It used to place here as well, and the caller placed the same words a second
   time -- two copies of every replayed block in the JIT region (a region that already fills in
   minutes), and the second placement's record_plan then wrote the first placement's patched words
   into the cache: a chain into another block's host address, which the next boot would replay and
   jump to. Returns 0 when the buffer now holds the plan, 1 when nothing is cached for it. */
/* One plan into the emitter's buffers, wherever it came from: the arena this boot holds, or the spill
   file that keeps what making room dropped. Both are placed by exactly the same code.
   `from_pa` is the physical page the plan was made in: the block's own page for the exact lookups,
   an entry's page for the content lookup, whose page holds the same bytes. A pool value that was a
   host pointer naming a page (the code map's entry of one, a byte of the region) is moved by the page
   delta for a content hit: the same byte of the same code at the new page. A value that names another
   page than the plan's cannot be moved that way -- it is not this plan at the new page -- and refuses
   the hit. The region's base and its code map name no page: every page shares them, so they stay as
   they are (the code finds the page from the base it already holds). */
static int use_plan(HvMachine *m, HvBlock *b, const HvTransCachePlan *p, uint32_t ninsns, uint64_t from_pa,
                    uint64_t slide) {
    Emit *e = &E;
    /* `slide` is how far this block's PC moved: this block's VA less the VA the plan was recorded
       at (0 for the boot's own plans and for a plan answered at the VA it was recorded at). Using
       the VAs themselves rather than the two boots' mapping anchors keeps the slide exact when a
       user mapping's anchor base changes as its pages fault in. The bytes' hash decided that these
       bytes sit here now, so every guest address the emitter built from a PC -- a branch target,
       an exit's PC, what an ADR/ADRP or a literal load builds -- is the value the same
       instruction computes at this PC, which is the old value plus the slide. Nothing else moves:
       a constant stays a constant, and a TLB exec key (HV_TC_POOL_EXEC_KEY) was built for the
       recording run's mapping and TLB slot, so its check simply misses and the exit takes its slow
       path. Host pointers are rebuilt from this run's mappings, and the exit slots' targets (in
       the site records, and the words the stub data keeps for the chain thunk) are rewritten by
       placement. */
    const uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
    const int moved = b->pa != from_pa;
    const uint64_t delta = b->pa - from_pa; /* both pages are aligned: in-page offsets stay as they were */
    /* The pool as the file keeps it: a constant as written, a PC-built guest address moved by the
       slide, a host pointer rebuilt into this process's mappings (a region this machine does not
       have means the plan is not for it). */
    for (uint32_t k = 0; k < p->npool; k++) {
        uint8_t kind = p->kinds[k];
        if (kind == HV_TC_POOL_PLAIN || kind == HV_TC_POOL_EXEC_KEY) {
            e->pool[k] = p->pool[k];
            continue;
        }
        if (kind == HV_TC_POOL_PC) {
            e->pool[k] = p->pool[k] + slide;
            continue;
        }
        if (kind == HV_TC_POOL_PC48) {
            uint64_t v = p->pool[k];
            e->pool[k] = (v & ~0xffffffffffffull) | ((v + slide) & 0xffffffffffffull);
            continue;
        }
        uint32_t region = (kind & 0x80u) ? (uint32_t)(kind & HV_TC_POOL_RAM_MASK) : (uint32_t)(kind - 1u);
        if (region >= (uint32_t)m->nram) return 1;
        const HvRam *r = &m->ram[region];
        if (!r->host) return 1;
        uint64_t off = p->pool[k];
        if (moved) {
            /* The page this plan is placed in is another one, in the same region (the delta is the
               region's). A code map is one byte a page, so its offset is a page index: 0 is the
               region's array itself, and the RAM region's base is 0 as well. Both are the same
               pointer at every page of the region (the code works the page out from the base: the
               host address of the access less the base), so neither moves with the page. Any other
               value names one page, and this plan can only move when that page is the one it was
               made from (a code map's entry is its page, a RAM value its byte). */
            if (b->pa < r->pa || b->pa - r->pa >= r->size) return 1;
            if (off == 0) {
                e->pool[k] = (uint64_t)(uintptr_t)((kind & 0x80u) ? r->code_pages : r->host);
                continue;
            }
            if (!(kind & 0x80u)) {
                if (((r->pa + off) & ~page_mask) != (from_pa & ~page_mask)) return 1;
                off += delta;
            } else {
                if (r->pa + (off << HV_TLB_PAGE_BITS) != from_pa) return 1;
                off += delta >> HV_TLB_PAGE_BITS;
            }
        }
        e->pool[k] = (kind & 0x80u) ? (uint64_t)(uintptr_t)(r->code_pages + off)
                                    : (uint64_t)(uintptr_t)(r->host + off);
    }
    memcpy(e->hot, p->hot, (size_t)p->nhot * 4);
    memcpy(e->cold, p->cold, (size_t)p->pool_at * 4);
    memcpy(e->rel, p->rel, (size_t)p->nrel * sizeof *e->rel);
    e->nhot = p->nhot;
    e->ncold = p->ncold;
    e->pool_at = p->pool_at;
    e->npool = p->npool;
    e->nrel = p->nrel;
    e->nsite = p->nsite;
    e->flat = p->flat;
    if (p->nsite) memcpy(e->site, p->site, (size_t)p->nsite * sizeof *e->site);
    if (slide)
        /* The exits chain to the blocks the branch targets name: those blocks slid with this one,
           so their addresses move by the same slide. */
        for (uint32_t k = 0; k < p->nsite; k++) e->site[k].target += slide;
    /* What the file's records say must fit the words it holds: a site is a word of one part and the word it names is
       the exit's B (`put_branch_exit` writes `B_OP | 1`, and a plan is recorded before anything is patched, so the
       site never holds anything else); its stub is a word too and its conditional branch is one chaining retargets
       (hv_site_is_branch, hv_branch_retarget's kinds); and a cross-part link is a word of the part it is in. A
       record that does not fit is not this block's to place: chaining or the link patch would write through it, so
       the block is decoded again and the rest of the plan is not tried. */
    for (uint32_t k = 0; k < e->nrel; k++) {
        const HvTransCacheRel *r = &e->rel[k];
        uint32_t lim = e->nhot;
        if (r->from_cold == REL_POOL_PATCH) {
            if (r->at < e->npool) continue;   /* a pool entry of the block's descriptor */
        } else if (r->from_cold > REL_TRAMP_HOT) {
            /* not a link kind this build makes: refused below */
        } else if (r->from_cold == REL_TRAMP_COLD) {
            lim = e->pool_at;
        } else if (r->from_cold == REL_TRAMP_HOT || r->from_cold == REL_HOT_TO_COLD) {
            lim = e->nhot;
        } else {
            lim = e->pool_at;
        }
        if (r->from_cold <= REL_TRAMP_HOT && r->from_cold != REL_POOL_PATCH && r->at < lim) continue;
        if (m->stats.plan_bad++ < 4)
            fprintf(stderr, "hengevm: trans cache: plan at va %llx: link %u at %u (cold %u) to %u, out of hot %u, cold %u; decoded again\n",
                    (unsigned long long)b->va, k, r->at, (unsigned)r->from_cold, r->target, e->nhot, e->pool_at);
        return 1;
    }
    for (uint32_t k = 0; k < e->nsite; k++) {
        const HvTransCacheSite *s = &e->site[k];
        uint32_t code_words = s->cold ? e->pool_at : e->nhot, stub_words = s->stub_cold ? e->pool_at : e->nhot;
        if (s->slot == HV_TC_SITE_UNIT) {
            /* A page unit's direct branch: the word it names is its B (to the fallback until the unit's
               linker patches it), and there is no stub or conditional word to check. */
            int bad = s->at >= code_words;
            if (!bad) bad = !hv_site_is_branch(&(s->cold ? e->cold : e->hot)[s->at]);
            if (!bad) continue;
            if (m->stats.plan_bad++ < 4)
                fprintf(stderr, "hengevm: trans cache: plan at va %llx: unit site %u at %u cold %u out of hot %u, cold %u or not a branch; decoded again\n",
                        (unsigned long long)b->va, k, s->at, (unsigned)s->cold, e->nhot, e->pool_at);
            return 1;
        }
        int bad = s->at >= code_words || stub_words < 3u || s->stub > stub_words - 3u ||
                  (s->has_cond && s->cond_at >= e->nhot);
        uint32_t word = bad ? 0 : (s->cold ? e->cold : e->hot)[s->at], cond = bad ? 0 : s->has_cond ? e->hot[s->cond_at] : 0;
        uint32_t cand = cond;
        if (!bad) bad = !hv_site_is_branch(&word);
        if (!bad && s->has_cond) bad = !hv_branch_retarget(&cand, 0);
        if (!bad) continue;
        if (m->stats.plan_bad++ < 4)
            fprintf(stderr, "hengevm: trans cache: plan at va %llx: site %u at %u cold %u stub %u cold %u cond %u has %u target %llx: word %08x, cond word %08x; out of hot %u, cold %u or not a branch; decoded again\n",
                    (unsigned long long)b->va, k, s->at, (unsigned)s->cold, s->stub, (unsigned)s->stub_cold,
                    (unsigned)s->cond_at, (unsigned)s->has_cond, (unsigned long long)s->target, word, cond, e->nhot, e->pool_at);
        return 1;
    }
    b->ninsns = ninsns;
    return 0;
}

static int replay_fill(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail) {
    HvTransCache *c = &m->trans_cache;
    /* The anchor the block is looked up under. A user mapping's anchor can be a run whose base
       changes from boot to boot as pages fault in, so the slide a replay moves a plan by is the
       block's current VA less the VA the plan was recorded at -- exact wherever the mapping or
       the anchor moved. */
    uint64_t anchor = hv_map_anchor_lookup(m, b->va, !(b->flags & HV_BLOCK_EL1));
    int idx = hv_trans_cache_find_key(c, b->va, b->pa, b->flags, anchor, NULL);
    if (idx >= 0) {
        m->stats.replay_key_hits++;
        const HvTransCacheEntry *entry = &c->entries[idx];
        if (entry->plan_len && entry->ninsns && entry->ninsns <= avail && entry->ninsns <= HV_MAX_BLOCK_INSNS &&
            hv_trans_cache_hash(code, (size_t)entry->ninsns * 4) == entry->hash) {
            HvTransCachePlan p;
            if (hv_trans_cache_plan(c, (size_t)idx, &p) == 0 &&
                use_plan(m, b, &p, entry->ninsns, b->pa, b->va - entry->va) == 0) {
                /* Something asked for these bytes again: what makes room keeps this plan. */
                hv_trans_cache_set_used(c, (size_t)idx, 1);
                if (!entry->anchor) m->stats.replay_anchor0++;
                return 0;
            }
        }
        m->stats.replay_key_bad++;
    }
    /* The same VA and the same bytes, in another physical page: the plan holds no physical address,
       so it still applies with its RAM pointers moved to the new page (use_plan). */
    {
        uint32_t ninsns = 0;
        int cidx = hv_trans_cache_find_content(c, b->va, b->flags, code, avail, &ninsns, anchor, NULL);
        if (cidx >= 0 && cidx != idx) {
            HvTransCachePlan p;
            if (hv_trans_cache_plan(c, (size_t)cidx, &p) == 0 &&
                use_plan(m, b, &p, ninsns, c->entries[cidx].pa, b->va - c->entries[cidx].va) == 0) {
                hv_trans_cache_set_used(c, (size_t)cidx, 1);
                m->stats.replay_content_hits++;
                if (!c->entries[cidx].anchor) m->stats.replay_anchor0++;
                return 0;
            }
        }
        m->stats.replay_content_miss++;
    }
    /* Making room dropped it from the arena -- which the ring does to every block it takes back -- so
       the spill file is asked before anything is decoded. A hit places the plan the block already had,
       and puts it back in the arena: the arena is a FIFO of the boot and the spill is 2 GB it consults
       in the dark, so without this a block replayed a thousand times from the file was a walk of the
       ring, a hash, a parse and a copy every one of those thousand times, and the hot set of a session
       never collected anywhere the replay path reads first. */
    {
        HvTransCachePlan p;
        HvTransCacheEntry rec;
        uint32_t ninsns = 0;
        if (hv_trans_cache_spill_replay(c, b->va, b->pa, b->flags, 0, code, avail, &p, &ninsns, &rec, anchor) == 0 &&
            use_plan(m, b, &p, ninsns, b->pa, b->va - rec.va) == 0) {
            /* The record's own entry is the key the arena has to answer under, and its hash is of the
               same bytes: a promotion that cannot go in (already there, no room) costs nothing. */
            if (c->promote) hv_trans_cache_promote_locked(c, &rec, &p);
            c->spill_hits++;
            if (m->stats_interval) m->stats.cache_spill++;
            return 0;
        }
        /* The spill keeps plans by (VA, flags) and the bytes' hash, so the physical page is not part
           of the question there either: the record's own page moves the plan's RAM pointers. */
        uint64_t spa = 0;
        /* The locked form here would take c->lock again under hv_translate_replay's own hold:
           the first block of a boot with a spill file never came back from it. */
        if (hv_trans_cache_spill_replay_content_locked(c, b->va, b->flags, code, avail, &p, &ninsns, &spa, &rec, anchor) == 0 &&
            use_plan(m, b, &p, ninsns, spa, b->va - rec.va) == 0) {
            if (c->promote) hv_trans_cache_promote_locked(c, &rec, &p);
            c->spill_hits++;
            if (m->stats_interval) m->stats.cache_spill++;
            return 0;
        }
    }
    return 1;
}

int hv_translate_replay(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail) {
    HvTransCache *c = &m->trans_cache;
    if (avail == 0 || ((!c->count || !c->arena) && !c->spill)) return 1;
    /* The hash memo is one block's: the buffer `code` points into is this thread's, and only these
       bytes are hashed while the replay below runs, so a value computed for the last block must not be
       handed back -- and nothing outside a replay is served from it at all. */
    hv_trans_cache_hash_memo_arm();
    /* The index, the entries and the arena are read together: an eviction on another CPU compacts
       the arena, and a plan read across that move would be two halves of different plans. */
    pthread_mutex_lock(&c->lock);
    int rc = replay_fill(m, b, code, avail);
    pthread_mutex_unlock(&c->lock);
    hv_trans_cache_hash_memo_reset();
    if (rc != 0) return 1;
    Emit *e = &E;
    for (uint32_t k = 0; k < e->nsite; k++) {
        if (e->site[k].slot == HV_TC_SITE_UNIT) continue; /* a unit link needs no slot */
        uint32_t slot = slot_take(m);
        if (slot == ~0u) {
            /* A stub names a slot in its data, and placement can only name one it was given: with
               no slot left this plan still has a stub for nothing, so translate the block fresh
               instead (that path writes those exits without chaining when the slots are gone). */
            e->nsite = k;
            hv_translate_discard_slots(m);
            e->replaying = 0;
            return 1;
        }
        e->site[k].slot = slot;
        e->site[k].patched = 0; /* placement chains it again if it can now */
        /* A slot from the free list is clean; one handed out again after a flush is not -- a flush drops
           the blocks without clearing the slot arrays, so a chain or a page's list entry it left would read
           as this exit's (the block was never a hit on it, its slot pointer is stale). Everything put_branch_exit
           zeroes for an exit of its own is zeroed here for the same reason and in the same order: slot_site,
           slot_stub and slot_cond are what chain() and the eviction write a branch through, and placement does not
           give them back until the block is about to be written. Left from the slot's last owner they name code the
           ring has since refilled, so a chain() that found this slot empty meanwhile would rewrite a word of
           whatever block sits there now. */
        m->slots[slot] = 0;
        hv_slot_target_set(m, slot, 0);
        m->slot_site[slot] = 0;
        m->slot_stub[slot] = 0;
        m->slot_cond[slot] = 0;
        m->slot_xa[slot] = 0;
        m->slot_tseg[slot] = 0;
        m->slot_xpa[slot] = 0;
        m->slot_xnext[slot] = 0;
        m->slot_xprev[slot] = 0;
    }
    e->replaying = 1;
    return 0;
}

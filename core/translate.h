#ifndef HENGEVM_TRANSLATE_H
#define HENGEVM_TRANSLATE_H

#include <stdint.h>

#include "machine.h"

/* A helper call as hv_helper sees it: decoded from the block's compact 64-bit helper record
   (low 48 bits: the instruction's guest PC; high 16 bits: op and refill parameters) and the
   instruction word that follows the call's blr in the block's code. */
typedef struct HvHelperInfo {
    uint64_t pc;
    uint32_t insn;
    uint32_t op;
    uint64_t extra;    /* x7 at the call site: the group's base+lo for HV_OP_GROUP */
} HvHelperInfo;

enum {
    HV_OP_MEM = 1,     /* a load or store the fast path did not handle: emulate it whole */
    HV_OP_MRS,
    HV_OP_MSR,         /* MSR (register) or MSR (immediate); always leaves the block */
    HV_OP_SYS,         /* DC, IC, TLBI, AT */
    HV_OP_EXCEPTION,   /* SVC, HVC, SMC, BRK, HLT */
    HV_OP_ERET,
    HV_OP_UNDEF,
    HV_OP_FPTRAP,      /* FP/SIMD while CPACR_EL1.FPEN traps it */
    HV_OP_CLREX,
    HV_OP_WFI,
    HV_OP_WFE,         /* waits for the exclusive monitor's word to change (or a request); the block carries on */
    HV_OP_COMPAT,      /* the verified account-compatibility instruction (machine.compat_apply) */
    HV_OP_GROUP,       /* a grouped access's whole-range TLB miss: fill, or leave plain once */
    HV_OP_BARRIER,     /* DSB with deferred remote TLBI acknowledgements to wait for (hv_tlbi_sync_pending) */
};

#define HV_MAX_BLOCK_INSNS 128
_Static_assert(HV_MAX_BLOCK_INSNS <= UINT8_MAX, "block instruction count must fit in ninsns");

/* Translates guest code starting at b->va (b->pa, b->flags filled in) into the
   machine's JIT region. `code` is the host copy of the guest instructions and
   `avail` how many may be read before the end of the guest page.
   Returns -1 if the JIT region is full. */
int hv_translate_block(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
/* The same in two steps, so CPUs translate in parallel: emit into this
   thread's buffer (no lock needed), then place it in the JIT region (under the
   translation lock). place returns -1 if the region is full. */
int hv_translate_emit(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
int hv_translate_emit_nogroup(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
int hv_translate_place(HvMachine *m, HvBlock *b);
uint32_t hv_translate_placed_seg(void);
/* Whether the last placement's code is still valid where it was placed: a full flush has reset
   the region, or the ring segment has been (or is being) taken back. The async page pass checks
   this under the translation lock before publishing, since an eviction or flush can take the
   segment away while the pass is still placing (core/translate.c). */
int hv_translate_placed_stale(HvMachine *m);
/* The last placement's cold part as a JIT word offset (~0: flat, none), read before the next
   placement on this thread: the placed-code image's capture records it beside the block. */
uint32_t hv_translate_placed_cold(void);
/* Placement's helpers, for the placed-code image's restore (core/jit_image.c): an exit slot, the
   host addend a cross-page exit chains with, and the shared chunk trampoline every chunk starts
   with (its length in words beside it). */
uint32_t hv_translate_take_slot(HvMachine *m);
uint64_t hv_translate_cross_addend(HvMachine *m, uint32_t flags, uint64_t target);
const uint32_t *hv_chunk_tramp(void);
size_t hv_chunk_tramp_count(void);
/* The page pre-decode pass ("compile locally"): after a user page's first block was placed, decode
   the page's other plausible block starts -- the page's own start, every branch target within the
   page, and the word after every call and indirect branch -- and record their plans without
   placing them. Each key is marked seen once first (hv_trans_cache_hot), so a warm cache records
   the plan when the block really executes, and a boot or process that starts a block at one of
   these addresses is answered from the cache instead of decoding again. `page_va`/`page_pa` name
   the 16 KB page, `host` its bytes in guest RAM; `skip_va` is the block just translated. */
void hv_translate_precache_page(HvCpu *cpu, uint64_t page_va, uint64_t page_pa, uint32_t flags,
                                uint64_t gen, void *host, uint64_t skip_va);
/* Place the block from a cached plan instead of decoding it again (core/trans_cache.h). 0: placed;
       1: nothing cached for these bytes, VA and flags (translate it); -1: no room, as place. */
int hv_translate_replay(HvMachine *m, HvBlock *b, const uint32_t *code, uint32_t avail);
void hv_translate_discard_slots(HvMachine *m);
int hv_translate_commit_slots(HvMachine *m, HvRam *ram, uint64_t pg);
/* Allocate a block slot in seg (exposed for replay/population paths). */
HvBlock *hv_alloc_block_in_seg(HvMachine *m, uint32_t seg);
/* Whether the block being placed (or replayed) goes to the pinned tier: EL1 high-VA code (the kernel
   and its kexts) and the dyld shared cache's read-only run (core/anchor.c). Only when the region has a
   pinned tier (HV_PIN_MB) and the block is not a one-shot plain translation. */
int hv_translate_block_pins(HvMachine *m, uint64_t va, uint32_t flags);
/* A block placed into the pinned tier does not chain into one in the ring: the ring's segment taken back
   would leave its B pointing into overwritten code. */
int hv_translate_placed_pinned(void);
/* -- Page units (HV_UNIT). A user page's first translation translates the page's other block starts
   in the same pass (each a plain translation whose same-page exits to the unit's own starts are direct
   links, patched when every block of the unit has been placed, to targets in the link's own JIT
   segment only: a unit link has no slot to unchain it, so one across segments would outlive the
   target's segment), and publishes them. Called from lookup()
   once the page just became code, with the block it just placed. Returns 0 when the pass ran, -1 when
   it did not (already attempted for this generation and flags, or no page bytes). */
int hv_translate_unit_try(HvCpu *cpu, uint64_t page_va, uint64_t page_pa, uint32_t flags, uint64_t gen, HvBlock *first);
/* The page unit's direct links, patched by the unit's linker (in the pass itself). */
void hv_translate_unit_context(const uint8_t *map);
uint32_t hv_translate_last_words(void);
/* The emitter as a value to put in the cache's fingerprint: the stamp of this file's own source, so
   a build whose emitter changed never replays a plan a different emitter made. */
const char *hv_translate_emitter_stamp(void);

int hv_branch_retarget(uint32_t *w, int64_t off);

/* An exit's site always holds a B: put_branch_exit emits B_OP there, and only chaining rewrites that word (0x14000000
   with the offset). A word at the address a slot's site names that is not one means the slot no longer describes an
   exit of the code it points at -- it was handed out again (a flush restarts the slot numbers, a replay takes a slot
   another exit had before) and the ring has since placed other code over the old site -- so the callers skip it:
   writing a branch there would land in the middle of a block that is running. */
static inline int hv_site_is_branch(const uint32_t *w) { return w && (*w & 0x7c000000u) == 0x14000000u; }

#endif

#include "../core/chain_layout.h"
#include "../core/gic_layout.h"

// Entering and leaving translated code.
//
// hv_enter(HvCpu *cpu, void *block) saves the host's callee-saved registers,
// loads the guest registers, and jumps to the block. Blocks have no prologue:
// x0 and x1 are already guest values, so a chained block can jump straight in.
// The block leaves through cpu->exit_routine, which is hv_exit below: by then
// the block has stored guest x0, x1 and pc into the HvCpu.
//
// Host x6, x7 and x15 are free scratch: guest x6, x7 and x15 live in the HvCpu
// (they are the least used guest registers), so the translator never spills
// them and hv_exit does not save them.
//
// hv_helper_entry is how a block calls C without leaving: the block stores
// guest x30 and does `blr` to hv_helper_thunk with x6 pointing at its compact
// helper record in the pool; the guest instruction word follows the blr, where
// x30 points. Everything else is saved here, hv_helper(cpu, record, insn, x7) runs
// on the host stack, and either every guest register is reloaded and the block
// resumes (it then reloads x0 itself and skips the instruction word), or the
// helper asked to leave and we go out through hv_exit.

#define CPU_NZCV 0x108
#define CPU_V 0x140
#define CPU_FPCR 0x340
#define CPU_FPSR 0x348
#define CPU_HELPER_RET 0x358
#define CPU_HELPER_FROM 0x510
#define CPU_SP 0xf8
#define CPU_HOST_SP 0x410
#define CPU_PC 0x100
#define CPU_EXIT 0x110
#define CPU_EXIT_REQ 0x3c0
#define CPU_LAST_STUB 0x3c8
#define CPU_REFILL_RET 0x438
#define CPU_IJC_THUNK 0x430
#define CPU_IJC_SALT 0x3d8
#define CPU_IJC_TAB 0x440
#define CPU_RET_SALT 0x500
#define CPU_MISS_SITE 0x3e8
#define CPU_SLOTS_BASE 0x598
#define CPU_TARGETS_BASE 0x5a0
#define CPU_JIT_BASE 0x5b0
#define CPU_MEMSLOW 0x518
#define CPU_IJC_EXIT_THUNK 0x5b8
#define CPU_IJC_RAW_THUNK 0x5c0
#define IJC_BITS 18
#define IJC_WAYS 8
/* A set is IJC_WAYS {tag, code} pairs (128 bytes): its hash field is the low IJC_SET_BITS of
   (tag ^ tag >> 16 ^ tag >> 46) >> 2, as hv_ijc_set computes it, and its byte offset the field
   shifted by IJC_SET_SHIFT. The xjump thunk below used the old two-way layout (17 bits, lsl #5)
   after the cache went to eight ways in 32768 sets: every lookup it made was at the wrong set,
   missed, and resolved through hv_ijc_resolve. */
#define IJC_SET_BITS (IJC_BITS - 3)
#define IJC_SET_SHIFT 7

    .text
    .p2align 2
    .globl _hv_enter
    .globl _hv_exit
    .globl _hv_helper_entry
    .globl _hv_helper_thunk
    .globl _hv_memslow_thunk
    .globl _hv_chain_thunk
    .globl _hv_ijc_thunk
    .globl _hv_ijc_exit_thunk
    .globl _hv_ijc_raw_thunk
    .globl _hv_xjump_thunk
    .globl _hv_ret_thunk
    .globl _hv_call_thunk
    .globl _hv_ijc0_thunk
    .globl _hv_exit_pc_thunk
    .globl _hv_fp_enter
    .globl _hv_fp_leave
    .globl _hv_gic_fast_entry

// Not x6, x7, x15: guest x6, x7 and x15 live in the HvCpu, the host registers are scratch.
.macro SAVE_X2_X29
    stp x2, x3, [x28, #16]
    stp x4, x5, [x28, #32]
    stp x8, x9, [x28, #64]
    stp x10, x11, [x28, #80]
    stp x12, x13, [x28, #96]
    str x14, [x28, #112]
    stp x16, x17, [x28, #128]
    stp x19, x20, [x28, #152]
    stp x21, x22, [x28, #168]
    stp x23, x24, [x28, #184]
    stp x25, x26, [x28, #200]
    str x27, [x28, #216]
    str x29, [x28, #232]
.endm

// Uses x0 as a temporary, so x0 must already be saved.
.macro SAVE_FLAGS_FP
    mrs x0, nzcv
    str x0, [x28, #CPU_NZCV]
    stp q0, q1, [x28, #320]
    stp q2, q3, [x28, #352]
    stp q4, q5, [x28, #384]
    stp q6, q7, [x28, #416]
    stp q8, q9, [x28, #448]
    stp q10, q11, [x28, #480]
    stp q12, q13, [x28, #512]
    stp q14, q15, [x28, #544]
    stp q16, q17, [x28, #576]
    stp q18, q19, [x28, #608]
    stp q20, q21, [x28, #640]
    stp q22, q23, [x28, #672]
    stp q24, q25, [x28, #704]
    stp q26, q27, [x28, #736]
    stp q28, q29, [x28, #768]
    stp q30, q31, [x28, #800]
.endm

// Uses x0 and x1 as temporaries. FPCR and FPSR are not here: reading or writing
// them stalls the pipeline, so the guest's values simply stay in the host
// registers for as long as hv_run runs (see hv_fp_enter/hv_fp_leave).
.macro LOAD_FLAGS_FP
    ldp q0, q1, [x28, #320]
    ldp q2, q3, [x28, #352]
    ldp q4, q5, [x28, #384]
    ldp q6, q7, [x28, #416]
    ldp q8, q9, [x28, #448]
    ldp q10, q11, [x28, #480]
    ldp q12, q13, [x28, #512]
    ldp q14, q15, [x28, #544]
    ldp q16, q17, [x28, #576]
    ldp q18, q19, [x28, #608]
    ldp q20, q21, [x28, #640]
    ldp q22, q23, [x28, #672]
    ldp q24, q25, [x28, #704]
    ldp q26, q27, [x28, #736]
    ldp q28, q29, [x28, #768]
    ldp q30, q31, [x28, #800]
    ldr x0, [x28, #CPU_NZCV]
    msr nzcv, x0
.endm

.macro LOAD_X1_X30
    ldr x1, [x28, #8]
    ldp x2, x3, [x28, #16]
    ldp x4, x5, [x28, #32]
    ldp x8, x9, [x28, #64]
    ldp x10, x11, [x28, #80]
    ldp x12, x13, [x28, #96]
    ldr x14, [x28, #112]
    ldp x16, x17, [x28, #128]
    ldp x19, x20, [x28, #152]
    ldp x21, x22, [x28, #168]
    ldp x23, x24, [x28, #184]
    ldp x25, x26, [x28, #200]
    ldr x27, [x28, #216]
    ldp x29, x30, [x28, #232]
.endm

_hv_enter:
    stp x29, x30, [sp, #-176]!
    stp x19, x20, [sp, #16]
    stp x21, x22, [sp, #32]
    stp x23, x24, [sp, #48]
    stp x25, x26, [sp, #64]
    stp x27, x28, [sp, #80]
    stp d8, d9, [sp, #96]
    stp d10, d11, [sp, #112]
    stp d12, d13, [sp, #128]
    stp d14, d15, [sp, #144]
    str x1, [sp, #160]

    mov x28, x0
    LOAD_FLAGS_FP
    LOAD_X1_X30
    ldr x15, [sp, #160]
    // From here the SP register holds the guest's SP (a guest address: nothing
    // may push onto it). The host's is kept in the HvCpu until the block leaves.
    mov x0, sp
    str x0, [x28, #CPU_HOST_SP]
    ldr x0, [x28, #CPU_SP]
    mov sp, x0
    ldr x0, [x28, #0]
    // Another CPU may have just written the block: its writes and cache
    // invalidation are done, but this core must not run what it fetched before.
    isb
    br x15

_hv_exit:
    // x0, x1 and pc are already in the HvCpu. Back to the host's stack first.
    mov x0, sp
    str x0, [x28, #CPU_SP]
    ldr x0, [x28, #CPU_HOST_SP]
    mov sp, x0
    SAVE_X2_X29
    str x30, [x28, #240]
    SAVE_FLAGS_FP
Lrestore_host:
    ldp d14, d15, [sp, #144]
    ldp d12, d13, [sp, #128]
    ldp d10, d11, [sp, #112]
    ldp d8, d9, [sp, #96]
    ldp x27, x28, [sp, #80]
    ldp x25, x26, [sp, #64]
    ldp x23, x24, [sp, #48]
    ldp x21, x22, [sp, #32]
    ldp x19, x20, [sp, #16]
    ldp x29, x30, [sp], #176
    ret

_hv_helper_entry:
    // Guest x0, x1 and x30 are saved; x0 = the block's helper record (in the pool),
    // x30 = the guest instruction word that follows the call's blr.
    str x30, [x28, #CPU_HELPER_RET]
    str x30, [x28, #CPU_HELPER_FROM]
    mov x1, x0
    SAVE_X2_X29
    // The guest's SP into the HvCpu (C reads and changes it: exceptions, SPSel), the host's stack back.
    mov x2, sp
    str x2, [x28, #CPU_SP]
    ldr x2, [x28, #CPU_HOST_SP]
    mov sp, x2
    SAVE_FLAGS_FP
    ldr x1, [x1]
    ldr w2, [x30]
    mov x3, x7                     // the call site's free x7: a group's base+lo for HV_OP_GROUP
    mov x0, x28
    bl _hv_helper
    cbnz w0, Lrestore_host
    ldr x15, [x28, #CPU_HELPER_RET]
    ldr x0, [x28, #CPU_HELPER_FROM]
    eor x15, x15, x0
    LOAD_FLAGS_FP
    LOAD_X1_X30
    ldr x0, [x28, #CPU_SP]
    mov sp, x0
    // Back into the block, or (after an SVC or ERET) to the start of the next
    // one, which wants guest x0 live as well; host x15 is scratch.
    cbnz x15, 1f
    ldr x15, [x28, #CPU_HELPER_RET]
    add x15, x15, #4             // past the instruction word that follows the blr
    ldr x0, [x28]
    ret x15
1:  ldr x15, [x28, #CPU_HELPER_RET]
    ldr x0, [x28]
    isb                           // the next block may be one another CPU just wrote (see hv_enter)
    ret x15

// Shared tails of translated code, so each call site is a few words (the
// helper's record follows its adr and the instruction word follows its blr;
// blocks reach these through HvCpu, not BL, since the JIT region may be
// further away than a BL goes).
//
// hv_helper_thunk: a helper call. The site did `str x30, [x28, #x30]`, `adr x6, record`
// and `blr`; x6 points at the compact helper record in the pool, and the instruction
// word that follows the blr is where x30 points (the block resumes after it). A record
// with bit 63 set is a memory slow path that tries the light TLB refill (hv_tlb_refill)
// with x7 = the address before the helper: bits 52..57 hold its flags and bits 58..62
// how many words back the retry is. Everything that goes back to the block goes by
// RET, popping what the BLR pushed on the CPU's own stack of return addresses.
_hv_helper_thunk:
    ldr x15, [x6]
    tbnz x15, #63, 4f
    stp x0, x1, [x28]
    mov x0, x6
    b _hv_helper_entry
4:  ubfx x15, x15, #52, #6
    str x30, [x28, #CPU_REFILL_RET]
    str x6, [x28, #0x130]         // spill[3]: free in a slow path, its registers are back
    stp x0, x1, [x28]
    stp x2, x3, [x28, #16]
    stp x4, x5, [x28, #32]
    stp x8, x9, [x28, #64]
    stp x10, x11, [x28, #80]
    stp x12, x13, [x28, #96]
    str x14, [x28, #112]
    stp x16, x17, [x28, #128]
    mov w2, w15
    mrs x15, nzcv
    str x15, [x28, #CPU_NZCV]
    mov x15, sp
    str x15, [x28, #CPU_SP]
    ldr x15, [x28, #CPU_HOST_SP]
    mov sp, x15
    mov x0, x28
    mov x1, x7
    bl _hv_tlb_refill
    mov x7, x0
    ldr x0, [x28, #CPU_SP]
    mov sp, x0
    ldr x0, [x28, #CPU_NZCV]
    msr nzcv, x0
    ldp x0, x1, [x28]
    ldp x2, x3, [x28, #16]
    ldp x4, x5, [x28, #32]
    ldp x8, x9, [x28, #64]
    ldp x10, x11, [x28, #80]
    ldp x12, x13, [x28, #96]
    ldr x14, [x28, #112]
    ldp x16, x17, [x28, #128]
    ldr x30, [x28, #CPU_REFILL_RET]
    ldr x6, [x28, #0x130]
    cbnz x7, 3f
    // Filled: back to the start of the access, `back` words before x30 (the word
    // that follows the blr).
    ldr x15, [x6]
    ubfx x15, x15, #58, #5
    sub x6, x30, x15, lsl #2
    ldr x30, [x28, #240]
    ret x6
3:  stp x0, x1, [x28]
    mov x0, x6
    b _hv_helper_entry

// hv_memslow_thunk: the shared TLB-miss slow path. The cold stub sets x6 = the guest access address
// and x7 = its descriptor (two 8-byte pool entries, patched at placement), and branches here with
// x30 still the guest's (BR, so guest x30 is live and saved here). Descriptor entry 0 holds the
// guest PC (low 48 bits), the helper op HV_OP_MEM in bits 48..51, hv_tlb_refill's flags in bits
// 52..57 and the join-minus-retry distance in words in bits 58..63; entry 1 holds the retry offset
// from m->jit.base in its low 32 bits (written by placement) and the guest instruction in its high
// 32 bits. The light refill is tried first; if it fills the TLB this jumps straight to the retry
// site, else it calls hv_helper (which may resume a different block through helper_ret) and jumps
// to the join site. Host x6/x7/x15 are scratch; spill[0..2] are free in a slow path.
    .globl _hv_memslow_thunk
    .p2align 2
_hv_memslow_thunk:
    str x30, [x28, #240]         // save guest x30
    str x6, [x28, #0x128]        // spill[2] = the access address
    ldr x15, [x7]
    str x15, [x28, #0x118]       // spill[0] = descriptor entry 0
    ldr x15, [x7, #8]
    str x15, [x28, #0x120]       // spill[1] = descriptor entry 1 (retry offset | insn << 32)
    stp x0, x1, [x28]
    stp x2, x3, [x28, #16]
    stp x4, x5, [x28, #32]
    stp x8, x9, [x28, #64]
    stp x10, x11, [x28, #80]
    stp x12, x13, [x28, #96]
    str x14, [x28, #112]
    stp x16, x17, [x28, #128]
    mrs x15, nzcv
    str x15, [x28, #CPU_NZCV]
    mov x15, sp
    str x15, [x28, #CPU_SP]
    ldr x15, [x28, #CPU_HOST_SP]
    mov sp, x15
    ldr x15, [x28, #0x118]
    ubfx x2, x15, #52, #6        // hv_tlb_refill flags
    ldr x1, [x28, #0x128]        // guest address
    mov x0, x28
    bl _hv_tlb_refill
    mov x7, x0                   // 0: filled; nonzero: not a fillable RAM mapping
    cbnz w7, Lmemslow_fast       // a device page? try the fast GPR load before the full helper
Lmemslow_restore:
    ldr x15, [x28, #CPU_SP]
    mov sp, x15
    ldp x0, x1, [x28]
    ldp x2, x3, [x28, #16]
    ldp x4, x5, [x28, #32]
    ldp x8, x9, [x28, #64]
    ldp x10, x11, [x28, #80]
    ldp x12, x13, [x28, #96]
    ldr x14, [x28, #112]
    ldp x16, x17, [x28, #128]
    ldr x30, [x28, #240]
    ldr x15, [x28, #CPU_NZCV]
    msr nzcv, x15
    cbz x7, 8f                   // 0: refilled, retry the access (CBZ does not touch NZCV)
    tbz x7, #1, Lmemslow_helper  // 1: the helper; 2 (bit 1 set): the fast device load completed
    // 2: go to the join site (the load's value is already in the HvCpu)
    ldr x6, [x28, #CPU_JIT_BASE]
    ldr w7, [x28, #0x120]
    ubfx w7, w7, #0, #30
    ldr x15, [x28, #0x118]
    ubfx x15, x15, #58, #6
    add x7, x7, x15
    add x6, x6, x7, lsl #2
    br x6
8:  ldr x15, [x28, #CPU_JIT_BASE]
    ldr w6, [x28, #0x120]        // retry offset in words from jit.base
    add x6, x15, w6, uxtw #2
    br x6
Lmemslow_fast:
    // The guest's GPRs are still saved in the HvCpu (nothing has restored them yet) and no SIMD
    // state has been touched: hv_mem_fast_device is general-registers-only and calls only the
    // device's own SIMD-safe fast_read. Returns 0 handled, 1 for the helper.
    mov x0, x28
    ldr x1, [x28, #0x128]        // guest address
    ldr x15, [x28, #0x118]
    ubfx x2, x15, #52, #6        // hv_tlb_refill flags (write, table, log2 bytes)
    ldr x3, [x28, #0x120]
    lsr x3, x3, #32              // the guest instruction
    lsl x4, x15, #16
    asr x4, x4, #16              // the guest PC, sign-extended from the record's 48 bits
    bl _hv_mem_fast_device
    mov x7, #2
    sub x7, x7, x0               // 0 handled -> 2 (join); 1 not handled -> 1 (helper)
    b Lmemslow_restore
Lmemslow_helper:
    // Full helper path: guest x0/x1 were restored above; save everything and call hv_helper.
    stp x0, x1, [x28]
    SAVE_X2_X29
    mov x15, sp
    str x15, [x28, #CPU_SP]
    ldr x15, [x28, #CPU_HOST_SP]
    mov sp, x15
    SAVE_FLAGS_FP
    ldr x1, [x28, #0x118]        // packed helper record (pc | HV_OP_MEM << 48)
    ldr x15, [x28, #0x120]
    lsr x2, x15, #32             // guest instruction
    ldr x3, [x28, #0x128]        // extra = the access address
    mov x0, x28
    str xzr, [x28, #CPU_HELPER_RET] // 0: continue at join unless fast_resume names a block
    bl _hv_helper
    cbnz w0, Lrestore_host
    ldr x15, [x28, #CPU_HELPER_RET]
    LOAD_FLAGS_FP
    LOAD_X1_X30
    ldr x0, [x28, #CPU_SP]
    mov sp, x0
    ldr x0, [x28]
    cbnz x15, Lmemslow_block
    ldr x6, [x28, #CPU_JIT_BASE]
    ldr w7, [x28, #0x120]        // retry offset in words
    ubfx x7, x7, #0, #30
    ldr x15, [x28, #0x118]
    ubfx x15, x15, #58, #6       // distance to the join site
    add x7, x7, x15
    add x6, x6, x7, lsl #2
    br x6
Lmemslow_block:
    isb                          // the next block may be one another CPU just wrote
    br x15

// hv_chain_thunk: a chainable exit's slow side. x7 is the stub's 32-bit slot number and the
// stub has saved guest x30 at [x28, #240]. Follows the slot when chained beyond the stub's B
// (out of range), else leaves for the dispatcher, naming the slot (last_stub) unless an exit
// was asked for. The target guest VA is in the machine's per-slot side array.
    .p2align HV_CHAIN_ENTRY_SHIFT
_hv_chain_thunk:
    .rept HV_CHAIN_ENTRIES
    ldr x6, [x28, #CPU_SLOTS_BASE]
    add x6, x6, x7, lsl #2
    ldr w15, [x28, #CPU_EXIT_REQ]
    cbnz w15, Lchain_exit
    ldr w15, [x6]
    cbz w15, Lchain_miss
    ldr x30, [x28, #CPU_JIT_BASE]
    sub w15, w15, #1
    add x15, x30, w15, uxtw #2
    ldr x30, [x28, #240]
    br x15
    .p2align HV_CHAIN_ENTRY_SHIFT
    .endr
Lchain_miss:
    str x6, [x28, #CPU_LAST_STUB]
Lchain_exit:
    stp x0, x1, [x28]
    ldr x15, [x28, #CPU_TARGETS_BASE]
    add x15, x15, x7, lsl #2
    add x15, x15, x7, lsl #1      // slot_target is 6 bytes per slot
    ldr w0, [x15]
    ldrh w15, [x15, #4]
    orr x0, x0, x15, lsl #32
    sbfx x0, x0, #0, #48          // sign-extend the canonical 48-bit guest VA
    str x0, [x28, #CPU_PC]
    ldr x30, [x28, #240]
    ldr x1, [x28, #CPU_EXIT]
    br x1

// The cold inline-cache exit and raw-return tails share their setup here: x7 is the
// site's packed data pointer (ADR in the pool), x6 is free to branch to the thunk,
// guest x30 is saved, x30 becomes the data pointer and x7 the indirect-branch thunk.
_hv_ijc_exit_thunk:
    str x30, [x28, #240]
    mov w6, #1
    mov x30, x7
    ldr x7, [x28, #CPU_IJC_THUNK]
    br x7
_hv_ijc_raw_thunk:
    str x30, [x28, #240]
    mov w6, #0
    mov x30, x7
    ldr x7, [x28, #CPU_IJC_THUNK]
    br x7

// hv_ijc_thunk: the shared indirect-branch/return lookup. Every entry has x28 = HvCpu, x30 = the
// site's packed {flags: top 16 bits, pc: low 48} pool word, x15 = the raw target VA (raw/exit modes),
// and guest x0/x1/x2.. live; guest x30 is already saved at [x28, #240]. Modes by x6:
//   0: raw target VA in x15. If exit_req is set leave at once; else resolve it.
//   1: leave at once at the raw target VA in x15 (the inline cache check saw exit_req).
//   other: a cache miss; x6 = the set pointer and x15 = the tag. Way 1 is tried here, then the
//          target VA is recovered and resolved.
// No instruction here touches NZCV before the resolve path saves it: the guest's flags are live in
// the host register at a block's branch.
// Resolution goes through hv_ijc_resolve: its code jumps straight to the target block, or on a miss
// exits to the dispatcher with pc = target VA and miss_site = the site's PC. No caller return.
// A way of the indirect-branch cache's set beyond way 0 (which translated code checked):
// x6 is the set, x15 the tag; a hit returns the block code in x7 with guest x30 restored.
.macro IJC_CHECK_WAY off
    ldr x7, [x6, #\off]
    eor x7, x7, x15
    cbnz x7, .Lijc_next\@
    ldr x7, [x6, #(\off + 8)]
    ldr x30, [x28, #240]
    br x7
.Lijc_next\@:
.endm

_hv_ijc_thunk:
    cbz x6, Lijc_raw
    sub x7, x6, #1
    cbz x7, Lijc_exit_only
    IJC_CHECK_WAY 16
    IJC_CHECK_WAY 32
    IJC_CHECK_WAY 48
    IJC_CHECK_WAY 64
    IJC_CHECK_WAY 80
    IJC_CHECK_WAY 96
    IJC_CHECK_WAY 112
Lijc_tag_miss:
    ldr x7, [x30]
    lsr x7, x7, #48
    and x7, x7, #1
    lsl x7, x7, #3
    add x7, x7, x28
    ldr x7, [x7, #CPU_IJC_SALT]
    eor x7, x15, x7
    mov w6, #0                    // a cache-lookup miss (not a raw return lookup)
    b Lijc_resolve
Lijc_raw:
    ldr w7, [x28, #CPU_EXIT_REQ]
    cbnz w7, Lijc_exit_only
    mov x7, x15
    mov w6, #1                    // raw-VA mode: a return table miss or a direct branch
Lijc_resolve:
    str x30, [x28, #CPU_REFILL_RET]
    str x7, [x28, #0x130]   // spill[3]: free at a block's end, where these lookups are
    stp x0, x1, [x28, #0]
    stp x2, x3, [x28, #16]
    stp x4, x5, [x28, #32]
    stp x8, x9, [x28, #64]
    stp x10, x11, [x28, #80]
    stp x12, x13, [x28, #96]
    str x14, [x28, #112]
    stp x16, x17, [x28, #128]
    mrs x15, nzcv
    str x15, [x28, #CPU_NZCV]
    mov x15, sp
    str x15, [x28, #CPU_SP]
    ldr x15, [x28, #CPU_HOST_SP]
    mov sp, x15
    mov x0, x28
    mov x1, x7
    ldr x15, [x28, #CPU_REFILL_RET]
    ldr x2, [x15]
    lsr x2, x2, #48
    mov w3, w6                    // raw mode flag, after guest x3 was saved above
    bl _hv_ijc_resolve
    mov x6, x0
    ldr x0, [x28, #CPU_SP]
    mov sp, x0
    ldr x0, [x28, #CPU_NZCV]
    msr nzcv, x0
    ldp x0, x1, [x28, #0]
    ldp x2, x3, [x28, #16]
    ldp x4, x5, [x28, #32]
    ldp x8, x9, [x28, #64]
    ldp x10, x11, [x28, #80]
    ldp x12, x13, [x28, #96]
    ldr x14, [x28, #112]
    ldp x16, x17, [x28, #128]
    ldr x7, [x28, #0x130]
    ldr x30, [x28, #240]
    cbz x6, Lijc_exit
    isb                           // a block found in the hash may be one another CPU just wrote
    br x6
Lijc_exit_only:
    mov x7, x15
    str x30, [x28, #CPU_REFILL_RET]
    ldr x30, [x28, #240]
Lijc_exit:
    ldr x15, [x28, #CPU_REFILL_RET]
    ldr x15, [x15]
    lsl x15, x15, #16
    asr x15, x15, #16
    str x15, [x28, #CPU_MISS_SITE]
    stp x0, x1, [x28, #0]
    mov x0, x7
    str x0, [x28, #CPU_PC]
    ldr x1, [x28, #CPU_EXIT]
    br x1

// hv_xjump_thunk: a direct branch to another page that is not chained, looked
// up in the indirect-branch cache here instead of in the block (one copy of the
// lookup for all of them). x7 = the site's packed data word: low 48 bits the
// target VA, bits 48..53 the block flags, bit 54: check exit_req first. x30 is
// still the guest's. A cache miss tries hv_ijc_resolve, then leaves for the
// dispatcher.
_hv_xjump_thunk:
    ldr x15, [x7]
    tbz x15, #54, 2f
    ldr w6, [x28, #CPU_EXIT_REQ]
    cbnz w6, 3f
2:  str x7, [x28, #CPU_REFILL_RET]
    lsr x6, x15, #48
    and x7, x6, #1
    add x7, x28, x7, lsl #3
    ldr x7, [x7, #CPU_IJC_SALT]
    and x6, x6, #15
    add x6, x28, x6, lsl #3
    ldr x6, [x6, #CPU_IJC_TAB]    // this flags value's table
    lsl x15, x15, #16
    asr x15, x15, #16
    eor x7, x15, x7               // the tag
    eor x15, x7, x7, lsr #16
    eor x15, x15, x7, lsr #46
    ubfx x15, x15, #2, #IJC_SET_BITS
    add x6, x6, x15, lsl #IJC_SET_SHIFT   // the set: eight ways
    ldr x15, [x6]
    eor x15, x15, x7
    cbnz x15, 6f
    ldr x6, [x6, #8]
    br x6
6:  // the other ways of the set: x15 is the tag compare's scratch
    .macro XJ_CHECK_WAY off
    ldr x15, [x6, #\off]
    eor x15, x15, x7
    cbnz x15, .Lxj_next\@
    ldr x6, [x6, #(\off + 8)]
    br x6
.Lxj_next\@:
    .endm
    XJ_CHECK_WAY 16
    XJ_CHECK_WAY 32
    XJ_CHECK_WAY 48
    XJ_CHECK_WAY 64
    XJ_CHECK_WAY 80
    XJ_CHECK_WAY 96
    XJ_CHECK_WAY 112
    .purgem XJ_CHECK_WAY
1:  // a miss: as hv_ijc_thunk, then leave if the block is not made yet
    ldr x7, [x28, #CPU_REFILL_RET]
    str x30, [x28, #240]
    stp x0, x1, [x28, #0]
    stp x2, x3, [x28, #16]
    stp x4, x5, [x28, #32]
    stp x8, x9, [x28, #64]
    stp x10, x11, [x28, #80]
    stp x12, x13, [x28, #96]
    str x14, [x28, #112]
    stp x16, x17, [x28, #128]
    mrs x15, nzcv
    str x15, [x28, #CPU_NZCV]
    mov x15, sp
    str x15, [x28, #CPU_SP]
    ldr x15, [x28, #CPU_HOST_SP]
    mov sp, x15
    mov x0, x28
    ldr x1, [x7]
    lsr x2, x1, #48
    and w2, w2, #0x3f
    lsl x1, x1, #16
    asr x1, x1, #16
    mov w3, #0                    // a cache-lookup miss
    bl _hv_ijc_resolve
    mov x6, x0
    ldr x0, [x28, #CPU_SP]
    mov sp, x0
    ldr x0, [x28, #CPU_NZCV]
    msr nzcv, x0
    ldp x0, x1, [x28, #0]
    ldp x2, x3, [x28, #16]
    ldp x4, x5, [x28, #32]
    ldp x8, x9, [x28, #64]
    ldp x10, x11, [x28, #80]
    ldp x12, x13, [x28, #96]
    ldr x14, [x28, #112]
    ldp x16, x17, [x28, #128]
    ldr x30, [x28, #240]
    ldr x7, [x28, #CPU_REFILL_RET]
    cbz x6, 3f
    isb                           // as in hv_ijc_thunk
    br x6
3:  stp x0, x1, [x28]             // leave with pc = the target (and the guest's x30: hv_exit saves it)
    ldr x0, [x7]
    lsl x0, x0, #16
    asr x0, x0, #16
    str x0, [x28, #CPU_PC]
    str xzr, [x28, #CPU_MISS_SITE]
    ldr x1, [x28, #CPU_EXIT]
    br x1

// hv_ret_thunk: a return's lookup, shared by every block that returns (put_return's outlined
// form, HV_OUTLINE). x7 is the site's packed {flags: top 16 bits, pc: low 48} pool word, x30 the
// guest's LR (the return target VA), x28 the CPU. A hit takes the return table's host address and
// does the guest's RET as a host RET to it (the caller's BL left that address on the return-address
// stack) with guest x30 untouched; a miss tails into the raw-VA lookup with x15 = the target VA.
// No instruction before the miss branch writes NZCV: the guest's flags are live in the host
// register at a return.
    .p2align 2
_hv_ret_thunk:
    str x7, [x28, #0x130]        // spill[3]: the site word (free at a block's end)
    ldr x15, [x7]
    lsr x15, x15, #48            // flags
    and x6, x15, #15
    add x6, x28, x6, lsl #19     // + table * HV_RET_TAB_BYTES (512 KB)
    add x6, x6, #1, lsl #12      // + HV_CPU_RET_TAB (0x1000)
    ubfx x7, x30, #2, #15        // the entry index (HV_RET_BITS)
    add x6, x6, x7, lsl #4
    and x15, x15, #1
    add x15, x28, x15, lsl #3
    ldr x15, [x15, #CPU_RET_SALT]
    eor x15, x15, x30            // the tag: salt ^ VA
    ldr x7, [x6]
    eor x7, x7, x15
    cbnz x7, Lret_miss
    ldr x6, [x6, #8]
    ret x6
Lret_miss:
    ldr x7, [x28, #0x130]
    mov x15, x30
    b _hv_ijc_raw_thunk

// hv_call_thunk: a call's return-table store, shared (put_call's outlined form). The block does
// adr x7,=data; ldr x7,[x7]; adr x15,continuation; bl <chunk call loader>. The BL's return address
// (x30) is H, the block's ret-exit word: the return table maps the guest return address to it and
// the CPU's RAS keeps it. The data word holds the guest return address (low 48 bits) and the
// block's flags (bits 48..53). The thunk stores {salt ^ VA, H} in this flags value's return table,
// makes guest x30 the return address, and branches to the continuation with guest x0..x5 and the
// NZCV untouched.
    .p2align 2
_hv_call_thunk:
    str x30, [x28, #0x128]       // H (spill[2]: free at a block's end)
    str x15, [x28, #0x130]       // the continuation
    lsr x15, x7, #48             // flags
    and x6, x15, #15
    add x6, x28, x6, lsl #19
    add x6, x6, #1, lsl #12
    and x15, x15, #1
    add x15, x28, x15, lsl #3
    ldr x15, [x15, #CPU_RET_SALT]
    lsl x7, x7, #16
    asr x7, x7, #16              // the guest return address
    eor x15, x15, x7             // the tag
    ubfx x30, x7, #2, #15
    add x6, x6, x30, lsl #4
    ldr x30, [x28, #0x128]       // H
    stp x15, x30, [x6]
    ldr x15, [x28, #0x130]
    mov x30, x7                  // guest LR = the return address
    br x15

// hv_ijc0_thunk: an indirect branch's lookup (BR/BLR), shared, way 0 included (put_ijc_jump_reg's
// outlined form). x15 = the target VA, x7 = the site's packed {flags, pc} word's address, x28 the
// CPU, guest x30 live. A hit branches straight to the target block with guest x30 back; a miss
// tails into hv_ijc_thunk's way 1..7 scan with the set pointer in x6 and the tag in x15; an asked
// exit leaves at the target through hv_ijc_thunk's exit-only mode. No instruction here writes NZCV
// before the miss branch: the guest's flags are live in the host register at a branch.
    .p2align 2
_hv_ijc0_thunk:
    str x30, [x28, #240]         // guest x30, as hv_ijc_thunk expects it
    ldr w6, [x28, #CPU_EXIT_REQ]
    cbnz w6, Lijc0_exit
    ldr x6, [x7]
    lsr x30, x6, #48             // flags (x30 is a temp now)
    and x6, x30, #1
    add x6, x28, x6, lsl #3
    ldr x6, [x6, #CPU_IJC_SALT]
    eor x15, x15, x6             // the tag
    eor x6, x15, x15, lsr #16
    eor x6, x6, x15, lsr #46
    ubfx x6, x6, #2, #IJC_SET_BITS
    and x30, x30, #15
    add x30, x28, x30, lsl #3
    ldr x30, [x30, #CPU_IJC_TAB]
    add x6, x30, x6, lsl #IJC_SET_SHIFT
    ldr x30, [x6]                // way 0's tag
    eor x30, x30, x15
    cbnz x30, Lijc0_miss
    ldr x6, [x6, #8]
    ldr x30, [x28, #240]
    br x6
Lijc0_exit:
    mov x30, x7                  // the site word's address, as hv_ijc_thunk's exit mode takes it
    mov w6, #1
    ldr x7, [x28, #CPU_IJC_THUNK]
    br x7
Lijc0_miss:
    mov x30, x7
    b _hv_ijc_thunk

// hv_exit_pc_thunk: a dispatcher exit whose guest PC is in a site word (put_exit's outlined form;
// put_exit_to's too). Guest x0 and x1 are already saved; x7 is the site word's address; the low
// 48 bits, sign-extended, go to the HvCpu's pc and the CPU's exit routine is taken.
    .p2align 2
_hv_exit_pc_thunk:
    ldr x15, [x7]
    lsl x15, x15, #16
    asr x15, x15, #16
    str x15, [x28, #CPU_PC]
    ldr x1, [x28, #CPU_EXIT]
    br x1

// hv_gic_fast_entry: ICC_IAR0/1_EL1 and ICC_EOIR0/1_EL1 without the C helper,
// for private and shared interrupts and both groups. Called from translated
// code with x28 = HvCpu, x6 = op (HV_GIC_OP_*), x7 = the EOIR INTID, and
// guest x30 saved in the HvCpu by the caller. Returns the result in x6 (IAR:
// the INTID or 1023; EOIR: 0), or ~0 to ask for the C helper. Guest x6, x7 and
// x15 are scratch (their values live in the HvCpu); x9..x12 are saved to
// spill[0..3] and x13/x14 to their HvCpu slots, which hold no live value while
// the guest registers are in host registers. The same holds for the x8, x16,
// x17, x19 and x20 slots, used as scratch and for return addresses of the
// internal routines. Nothing here sets NZCV: the guest's flags are live in
// the host register.

// Scan one spi_on word for enabled SPIs and update the packed best-SPI keys in
// x12 (group 1) and x13 (group 0). x9 is this CPU's index, x14 the candidate
// INTID, x15 the GIC and x10 this CPU's HvGicCpu. Clobbers x6, x7 and x11.
.macro GIC_SPI_SCAN_WORD off, base, mask
    ldr x11, [x15, #\off]
.if \mask
    and x11, x11, #\mask
.endif
.Lgsw_loop\@:
    cbz x11, .Lgsw_done\@
    rbit x6, x11
    clz x6, x6
    sub x7, x11, #1
    and x11, x11, x7
    add x14, x6, #\base
    add x6, x15, x14
    ldrb w7, [x6, #GIC_ENABLED_OFF]
    cbz w7, .Lgsw_loop\@
    ldrb w7, [x6, #GIC_ACTIVE_OFF]
    cbnz w7, .Lgsw_loop\@
    ldrb w7, [x6, #GIC_LATCH_OFF]
    cbnz w7, .Lgsw_pending\@
    ldrb w7, [x6, #GIC_LEVEL_OFF]
    cbz w7, .Lgsw_loop\@
    add x6, x6, #0x1000
    ldrb w7, [x6, #(GIC_EDGE_OFF - 0x1000)]
    cbnz w7, .Lgsw_loop\@
.Lgsw_pending\@:
    add x6, x15, x14, lsl #3
    add x6, x6, #0x1000
    ldr x6, [x6, #(GIC_ROUTE_OFF - 0x1000)]
    tbnz x6, #31, .Lgsw_irm\@
    ubfx w6, w6, #0, #8
    ldr x7, [x15, #GIC_NCPUS_OFF]
    ldr w7, [x7]
    sub x7, x6, x7
    tbnz x7, #63, .Lgsw_target\@
    mov w6, #0
.Lgsw_target\@:
    sub x7, x6, x9
    cbnz x7, .Lgsw_loop\@
    b .Lgsw_eligible\@
.Lgsw_irm\@:
    cbnz x9, .Lgsw_loop\@
.Lgsw_eligible\@:
    add x7, x15, x14
    ldrb w7, [x7, #GIC_GROUP_OFF]
    add x6, x15, x14
    add x6, x6, #0x1000
    ldrb w6, [x6, #(GIC_PRIORITY_OFF - 0x1000)]
    lsl w6, w6, #16
    orr w6, w6, w14
    cbnz w7, .Lgsw_g1\@
    cbz x13, .Lgsw_set0\@
    sub x7, x13, x6
    tbnz x7, #63, .Lgsw_loop\@
    cbz x7, .Lgsw_loop\@
.Lgsw_set0\@:
    mov x13, x6
    b .Lgsw_loop\@
.Lgsw_g1\@:
    cbz x12, .Lgsw_set1\@
    sub x7, x12, x6
    tbnz x7, #63, .Lgsw_loop\@
    cbz x7, .Lgsw_loop\@
.Lgsw_set1\@:
    mov x12, x6
    b .Lgsw_loop\@
.Lgsw_done\@:
.endm

_hv_gic_fast_entry:
    stp x9, x10, [x28, #CPU_SPILL0]
    stp x11, x12, [x28, #CPU_SPILL2]
    str x13, [x28, #CPU_X13_OFF]
    str x14, [x28, #CPU_X14_OFF]
    str x30, [x28, #CPU_X8_OFF]
    ldr x15, [x28, #CPU_GIC_PTR]
    cbz x15, Lgic_fallback_nolock
    // try-lock the GIC's spin lock (gicv3.c uses the same word); give up after
    // a bounded spin and let the C helper lock and yield
    mov w9, #128
Lgic_try_lock:
    ldaxr w10, [x15]
    cbnz w10, Lgic_lock_busy
    mov w11, #1
    stlxr w12, w11, [x15]
    cbnz w12, Lgic_lock_busy
    b Lgic_locked
Lgic_lock_busy:
    clrex
    sub w9, w9, #1
    cbz w9, Lgic_fallback_nolock
    yield
    b Lgic_try_lock
Lgic_locked:
    // x10 = &gic->cpu[this CPU]
    ldr x9, [x28, #CPU_GIC_CPU_IDX]
    add x10, x15, #GIC_CPU_OFF
    movz w11, #GIC_CPU_SIZE
    madd x10, x9, x11, x10
    sub w11, w6, #1
    cbz w11, Lgic_iar
    sub w11, w6, #2
    cbz w11, Lgic_eoir1
    sub w11, w6, #3
    cbz w11, Lgic_sgi
    sub w11, w6, #4
    cbz w11, Lgic_iar0
    sub w11, w6, #5
    cbz w11, Lgic_eoir1
    b Lgic_fallback_unlock

    // ---- ICC_IAR1_EL1 / ICC_IAR0_EL1 ----
Lgic_iar:
    bl Lgic_hppi
    add x9, x6, #1
    cbz x9, Lgic_iar_spurious     // no unmasked pending interrupt
    sub w9, w13, #1
    cbnz w9, Lgic_iar_spurious    // the best interrupt is group 0
    b Lgic_iar_common
Lgic_iar0:
    bl Lgic_hppi
    add x9, x6, #1
    cbz x9, Lgic_iar_spurious     // no unmasked pending interrupt
    cbnz w13, Lgic_iar_spurious   // the best interrupt is group 1
Lgic_iar_common:
    str x6, [x28, #CPU_X20_OFF]
    lsr w9, w6, #5
    cbz w9, Lgic_iar_priv
    // shared SPI: active = 1, latch = 0
    add x9, x15, x6
    add x11, x9, #GIC_ACTIVE_OFF
    mov w12, #1
    strb w12, [x11]
    add x11, x9, #GIC_LATCH_OFF
    strb wzr, [x11]
    b Lgic_iar_after_state
Lgic_iar_priv:
    mov w9, #1
    lsl w9, w9, w6
    ldr w11, [x10, #GCF_ACTIVE]
    orr w11, w11, w9
    str w11, [x10, #GCF_ACTIVE]
    ldr w11, [x10, #GCF_LATCH]
    bic w11, w11, w9
    str w11, [x10, #GCF_LATCH]
Lgic_iar_after_state:
    // push the priority stack, unless it is full (then the top stays current)
    ldr w9, [x10, #GCF_DEPTH]
    lsr w11, w9, #5
    cbnz w11, Lgic_iar_stack_full
    add x11, x10, x9, lsl #2
    add x11, x11, #GCF_STACK
    lsl w12, w7, #16
    orr w12, w12, w6
    lsl w13, w13, #24
    orr w12, w12, w13
    str w12, [x11]
    add w9, w9, #1
    str w9, [x10, #GCF_DEPTH]
    str w7, [x10, #GCF_RUNNING]
    b Lgic_iar_running_done
Lgic_iar_stack_full:
    add x11, x10, #(GCF_STACK + 31 * 4)
    ldrb w7, [x11, #2]
    str w7, [x10, #GCF_RUNNING]
Lgic_iar_running_done:
    ldr x6, [x28, #CPU_X20_OFF]
    lsr w9, w6, #5
    cbz w9, Lgic_iar_need_line
    bl Lgic_refresh_spi
Lgic_iar_need_line:
    bl Lgic_update_lines
    ldr x6, [x28, #CPU_X20_OFF]
    b Lgic_return_unlock
Lgic_iar_spurious:
    mov w6, #1023
    b Lgic_return_unlock

    // ---- ICC_EOIR1_EL1 / ICC_EOIR0_EL1 ----
Lgic_eoir1:
    sub x11, x7, #GIC_NUM_IRQS
    tbnz x11, #63, Lgic_eoir_in_range
    mov w6, #0                     // invalid INTID: C returns without touching state
    b Lgic_return_unlock
Lgic_eoir_in_range:
    sub x11, x7, #32
    tbnz x11, #63, Lgic_eoir_private
    // shared SPI: if it deactivates, a retargeted SPI must go through the C
    // helper (which refreshes and updates the other CPU's line and wakes it)
    ldr w11, [x10, #GCF_ICC_CTLR]
    tbnz w11, #1, Lgic_eoir_shared_ok
    add x6, x15, x7, lsl #3
    add x6, x6, #0x1000
    ldr x6, [x6, #(GIC_ROUTE_OFF - 0x1000)]
    tbnz x6, #31, Lgic_eoir_target0
    ubfx w6, w6, #0, #8
    ldr x11, [x15, #GIC_NCPUS_OFF]
    ldr w11, [x11]
    sub x11, x6, x11
    tbnz x11, #63, Lgic_eoir_target
    mov w6, #0
Lgic_eoir_target:
    ldr x9, [x28, #CPU_GIC_CPU_IDX]
    sub x11, x6, x9
    cbnz x11, Lgic_fallback_unlock
    b Lgic_eoir_shared_ok
Lgic_eoir_target0:
    ldr x9, [x28, #CPU_GIC_CPU_IDX]
    cbnz x9, Lgic_fallback_unlock
Lgic_eoir_shared_ok:
    mov w6, #1
    b Lgic_eoir_pop
Lgic_eoir_private:
    mov w6, #0
Lgic_eoir_pop:
    ldr w11, [x10, #GCF_DEPTH]
    cbz w11, Lgic_eoir_idle
    sub w11, w11, #1
    str w11, [x10, #GCF_DEPTH]
    cbz w11, Lgic_eoir_idle
    sub w12, w11, #1
    add x9, x10, x12, lsl #2
    add x9, x9, #GCF_STACK
    ldrb w11, [x9, #2]
    str w11, [x10, #GCF_RUNNING]
    b Lgic_eoir_deact
Lgic_eoir_idle:
    mov w11, #0x100
    str w11, [x10, #GCF_RUNNING]
Lgic_eoir_deact:
    ldr w11, [x10, #GCF_ICC_CTLR]
    tbnz w11, #1, Lgic_eoir_line  // EOImode=1: priority drop only
    cbz w6, Lgic_eoir_deact_priv
    // shared SPI deactivation: active[id] = 0, then refresh this CPU's bests
    add x9, x15, x7
    add x9, x9, #GIC_ACTIVE_OFF
    strb wzr, [x9]
    bl Lgic_refresh_spi
    b Lgic_eoir_line
Lgic_eoir_deact_priv:
    mov w9, #1
    lsl w9, w9, w7
    ldr w11, [x10, #GCF_ACTIVE]
    bic w11, w11, w9
    str w11, [x10, #GCF_ACTIVE]
Lgic_eoir_line:
    bl Lgic_update_lines
    // x6, x7 = new IRQ and FIQ lines; an unmasked one asks the block to leave
    ldr x11, [x28, #CPU_DAIF]
    cbz w6, Lgic_eoir_fiq_check
    tbnz x11, #7, Lgic_eoir_fiq_check
    mov w12, #1
    str w12, [x28, #CPU_EXIT_REQ]
Lgic_eoir_fiq_check:
    cbz w7, Lgic_eoir_ok
    tbnz x11, #6, Lgic_eoir_ok
    mov w12, #1
    str w12, [x28, #CPU_EXIT_REQ]
Lgic_eoir_ok:
    mov w6, #0
    b Lgic_return_unlock

    // ---- ICC_SGI1R_EL1 (x7 = the value) ----
    // Fast path when every hit CPU's group line is already asserted: just set
    // the SGI latch bits (C skips update_cpu_line in the same case) and then
    // the irq_check every MSR does. A down line or missing HvCpu falls back.
Lgic_sgi:
    mov x6, #0                     // hitmask of CPUs
    ldr x10, [x15, #GIC_NCPUS_OFF]
    ldr w10, [x10]
    ldr x12, [x15, #GIC_CPUS_OFF]
    mov x9, #0
    cbz x10, .Lsgi_scan_done
.Lsgi_loop:
    ldr x11, [x12, x9, lsl #3]
    cbz x11, .Lsgi_mp_t
    ldr x11, [x11, #CPU_MPIDR_OFF]
    and x11, x11, #0xffffff
    b .Lsgi_have_mp
.Lsgi_mp_t:
    mov x11, x9
.Lsgi_have_mp:
    tbnz x7, #40, .Lsgi_irm
    // non-IRM: Aff2:1:0 == mp[23:8], RS == mp[7:4], target list bit mp[3:0]
    ubfx x14, x7, #16, #8
    ubfx x13, x7, #32, #8
    lsl x13, x13, #8
    orr x14, x14, x13
    ubfx x13, x7, #48, #8
    lsl x13, x13, #16
    orr x14, x14, x13
    lsr x13, x11, #8
    sub x13, x14, x13
    cbnz x13, .Lsgi_next
    ubfx x14, x7, #44, #4
    ubfx x13, x11, #4, #4
    sub x13, x14, x13
    cbnz x13, .Lsgi_next
    and x13, x11, #0xf
    lsr x14, x7, x13
    and x14, x14, #1
    cbz x14, .Lsgi_next
    b .Lsgi_hit
.Lsgi_irm:
    ldr x14, [x28, #CPU_GIC_CPU_IDX]
    sub x14, x9, x14
    cbz x14, .Lsgi_next
.Lsgi_hit:
    add x13, x15, #GIC_CPU_OFF
    movz w14, #GIC_CPU_SIZE
    madd x13, x9, x14, x13
    ubfx x11, x7, #24, #4          // SGI INTID
    ldr w13, [x13, #GCF_GROUP1]
    lsr w13, w13, w11
    and w13, w13, #1
    ldr x14, [x12, x9, lsl #3]
    cbz x14, Lgic_fallback_unlock
    ldr x14, [x14, #CPU_LINES_PTR]
    cbnz w13, .Lsgi_line_irq
    ldr w13, [x14, #4]
    cbz w13, Lgic_fallback_unlock
    b .Lsgi_hit_ok
.Lsgi_line_irq:
    ldr w13, [x14]
    cbz w13, Lgic_fallback_unlock
.Lsgi_hit_ok:
    mov w14, #1
    lsl w14, w14, w9
    orr x6, x6, x14
.Lsgi_next:
    add x9, x9, #1
    sub x10, x10, #1
    cbnz x10, .Lsgi_loop
.Lsgi_scan_done:
    cbz x6, .Lsgi_irq_check
.Lsgi_latch:
    rbit x9, x6
    clz x9, x9
    sub x11, x6, #1
    and x6, x6, x11
    add x13, x15, #GIC_CPU_OFF
    movz w14, #GIC_CPU_SIZE
    madd x13, x9, x14, x13
    ubfx x11, x7, #24, #4
    mov w14, #1
    lsl w14, w14, w11
    ldr w11, [x13, #GCF_LATCH]
    orr w11, w11, w14
    str w11, [x13, #GCF_LATCH]
    cbnz x6, .Lsgi_latch
.Lsgi_irq_check:
    // the irq_check every MSR does: an unmasked current-CPU line asks to leave
    ldr x11, [x28, #CPU_LINES_PTR]
    ldr w12, [x11]
    ldr w13, [x11, #4]
    ldr x14, [x28, #CPU_DAIF]
    cbz w12, .Lsgi_fiq_check
    tbnz x14, #7, .Lsgi_fiq_check
    mov w10, #1
    str w10, [x28, #CPU_EXIT_REQ]
.Lsgi_fiq_check:
    cbz w13, .Lsgi_ok
    tbnz x14, #6, .Lsgi_ok
    mov w10, #1
    str w10, [x28, #CPU_EXIT_REQ]
.Lsgi_ok:
    mov w6, #0
    b Lgic_return_unlock

// hppi(g, c, masked): x6 = best INTID or -1, x7 = priority (0x100 if none),
// x13 = its group (0/1, -1 if none). Uses x15 (HvGic), x10 (this CPU's
// HvGicCpu) and the CPU's cached best shared SPIs. Saves x30 in the x16 slot;
// clobbers x6, x7, x9, x11, x12, x13 and x14.
Lgic_hppi:
    str x30, [x28, #CPU_X16_OFF]
    // allowed private group mask: the enabled groups' bits
    mov w9, #0
    ldr w11, [x10, #GCF_GROUP1]
    ldr w6, [x15, #GIC_CTLR_OFF]
    tbz w6, #1, .Lh_g1_off
    ldr x6, [x10, #GCF_IGRPEN1]
    tbz w6, #0, .Lh_g1_off
    mov w9, w11
.Lh_g1_off:
    ldr w6, [x15, #GIC_CTLR_OFF]
    tbz w6, #0, .Lh_g0_off
    ldr x6, [x10, #GCF_IGRPEN0]
    tbz w6, #0, .Lh_g0_off
    mvn w7, w11
    orr w9, w9, w7
.Lh_g0_off:
    ldr w11, [x10, #GCF_ENABLED]
    ldr w7, [x10, #GCF_ACTIVE]
    bic w11, w11, w7
    ldr w7, [x10, #GCF_LATCH]
    ldr w6, [x10, #GCF_LEVEL]
    ldr w14, [x10, #GCF_EDGE]
    bic w6, w6, w14
    orr w7, w7, w6
    and w11, w11, w7
    and w11, w11, w9
    mov w12, #0x100
    mov w13, #0
    cbz w11, .Lh_after_private
.Lh_scan:
    rbit w6, w11
    clz w6, w6
    add x7, x10, x6
    ldrb w7, [x7, #GCF_PRIORITY]
    sub x14, x12, x7
    tbnz x14, #63, .Lh_scan_next
    cbz x14, .Lh_scan_next
    mov x12, x7
    mov x13, x6
.Lh_scan_next:
    sub w6, w11, #1
    and w11, w11, w6
    cbnz w11, .Lh_scan
.Lh_after_private:
    // best shared SPI of each enabled group, from the per-CPU cache keys
    mov w9, #-1
    mov w11, #0
    ldr w6, [x15, #GIC_CTLR_OFF]
    tbz w6, #1, .Lh_spi0_check
    ldr x6, [x10, #GCF_IGRPEN1]
    tbz w6, #0, .Lh_spi0_check
    ldr w6, [x10, #GCF_SPI_BEST]
    cbz w6, .Lh_spi0_check
    mov w9, w6
    mov w11, #1
.Lh_spi0_check:
    ldr w6, [x15, #GIC_CTLR_OFF]
    tbz w6, #0, .Lh_shared_done
    ldr x6, [x10, #GCF_IGRPEN0]
    tbz w6, #0, .Lh_shared_done
    ldr w7, [x10, #GCF_SPI_BEST0]
    cbz w7, .Lh_shared_done
    sub x6, x9, x7
    cbz x6, .Lh_shared_done
    tbnz x6, #63, .Lh_shared_done
    mov x9, x7
    mov w11, #0
.Lh_shared_done:
    add w6, w9, #1
    cbz w6, .Lh_no_shared       // no shared candidate
    ubfx w6, w9, #16, #8         // shared priority
    sub x7, x12, #0x100
    cbz x7, .Lh_choose_shared    // no private candidate
    sub x7, x12, x6
    tbnz x7, #63, .Lh_choose_private
    cbz x7, .Lh_choose_private   // a tie stays with the private interrupt
.Lh_choose_shared:
    and w6, w9, #0xffff
    ubfx w7, w9, #16, #8
    mov w13, w11
    b .Lh_mask
.Lh_choose_private:
    mov x6, x13
    mov x7, x12
    ldr w11, [x10, #GCF_GROUP1]
    lsr w11, w11, w6
    and w13, w11, #1
    b .Lh_mask
.Lh_no_shared:
    sub x7, x12, #0x100
    cbz x7, .Lh_none
    b .Lh_choose_private
.Lh_mask:
    ldr w11, [x10, #GCF_PMR]
    sub x14, x7, x11
    tbz x14, #63, .Lh_none
    ldr w11, [x10, #GCF_RUNNING]
    sub x14, x7, x11
    tbz x14, #63, .Lh_none
    b .Lh_ret
.Lh_none:
    movn x6, #0
    mov x7, #0x100
    movn x13, #0
.Lh_ret:
    ldr x30, [x28, #CPU_X16_OFF]
    ret

// Recompute both interrupt lines for this CPU from hppi, write them and ask
// the CPU to leave if a line just rose on a multi-CPU machine (the C
// update_cpu_line's wake of itself). Returns x6 = irq_line, x7 = fiq_line.
// Preserves x10, x15 and x28; saves x30 in the x17 slot.
Lgic_update_lines:
    str x30, [x28, #CPU_X17_OFF]
    bl Lgic_hppi
    mov w12, #0
    mov w14, #0
    add x9, x6, #1
    cbz x9, .Lul_apply
    sub w9, w13, #1
    cbnz w9, .Lul_fiq
    mov w12, #1
    b .Lul_apply
.Lul_fiq:
    mov w14, #1
.Lul_apply:
    ldr x11, [x28, #CPU_LINES_PTR]
    ldr w9, [x11]
    ldr w6, [x11, #4]
    bic w7, w12, w9
    bic w6, w14, w6
    orr w7, w7, w6
    str w12, [x11]
    str w14, [x11, #4]
    cbz w7, .Lul_done
    ldr x9, [x15, #GIC_NCPUS_OFF]
    ldr w9, [x9]
    lsr w9, w9, #1
    cbz w9, .Lul_done
    mov w9, #1
    str w9, [x28, #CPU_EXIT_REQ]
.Lul_done:
    mov w6, w12
    mov w7, w14
    ldr x30, [x28, #CPU_X17_OFF]
    ret

// Refresh this CPU's cached best shared SPI keys (k->spi_best, k->spi_best0)
// from the shared SPI state, as gicv3.c's refresh_spi_best_cpu does. x15 and
// x10 are preserved; saves x30 in the x19 slot; clobbers x6, x7, x9 and
// x11..x14.
Lgic_refresh_spi:
    str x30, [x28, #CPU_X19_OFF]
    mov x12, #0
    mov x13, #0
    ldr x9, [x28, #CPU_GIC_CPU_IDX]
    GIC_SPI_SCAN_WORD GIC_SPI_ON_OFF, 0, 0xffffffff00000000
    GIC_SPI_SCAN_WORD GIC_SPI_ON_OFF + 8, 64, 0
    GIC_SPI_SCAN_WORD GIC_SPI_ON_OFF + 16, 128, 0
    GIC_SPI_SCAN_WORD GIC_SPI_ON_OFF + 24, 192, 0
    GIC_SPI_SCAN_WORD GIC_SPI_ON_OFF + 32, 256, 0x00000000ffffffff
    str x12, [x10, #GCF_SPI_BEST]
    str x13, [x10, #GCF_SPI_BEST0]
    ldr x30, [x28, #CPU_X19_OFF]
    ret

Lgic_fallback_nolock:
    movn x6, #0
    b Lgic_restore
Lgic_fallback_unlock:
    stlr wzr, [x15]
    movn x6, #0
    b Lgic_restore
Lgic_return_unlock:
    stlr wzr, [x15]
Lgic_restore:
    ldr x30, [x28, #CPU_X8_OFF]
    ldp x9, x10, [x28, #CPU_SPILL0]
    ldp x11, x12, [x28, #CPU_SPILL2]
    ldr x13, [x28, #CPU_X13_OFF]
    ldr x14, [x28, #CPU_X14_OFF]
    ret

// hv_fp_enter(cpu): the guest's FPCR and FPSR into the host registers.
_hv_fp_enter:
    ldr x1, [x0, #CPU_FPCR]
    msr fpcr, x1
    ldr x1, [x0, #CPU_FPSR]
    msr fpsr, x1
    ret

// hv_fp_leave(cpu): and back into the HvCpu.
_hv_fp_leave:
    mrs x1, fpcr
    str x1, [x0, #CPU_FPCR]
    mrs x1, fpsr
    str x1, [x0, #CPU_FPSR]
    ret

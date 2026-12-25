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
#define CPU_MISS_SITE 0x3e8
#define CPU_SLOTS_BASE 0x598
#define CPU_TARGETS_BASE 0x5a0
#define CPU_JIT_BASE 0x5b0
#define CPU_IJC_EXIT_THUNK 0x5b8
#define CPU_IJC_RAW_THUNK 0x5c0
#define IJC_BITS 18

    .text
    .p2align 2
    .globl _hv_enter
    .globl _hv_exit
    .globl _hv_helper_entry
    .globl _hv_helper_thunk
    .globl _hv_chain_thunk
    .globl _hv_ijc_thunk
    .globl _hv_ijc_exit_thunk
    .globl _hv_ijc_raw_thunk
    .globl _hv_xjump_thunk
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
_hv_ijc_thunk:
    cbz x6, Lijc_raw
    sub x7, x6, #1
    cbz x7, Lijc_exit_only
    ldr x7, [x6, #16]
    eor x7, x7, x15
    cbnz x7, Lijc_tag_miss
    ldr x6, [x6, #24]
    ldr x30, [x28, #240]
    br x6
Lijc_tag_miss:
    ldr x7, [x30]
    lsr x7, x7, #48
    and x7, x7, #1
    lsl x7, x7, #3
    add x7, x7, x28
    ldr x7, [x7, #CPU_IJC_SALT]
    eor x7, x15, x7
    b Lijc_resolve
Lijc_raw:
    ldr w7, [x28, #CPU_EXIT_REQ]
    cbnz w7, Lijc_exit_only
    mov x7, x15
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
    ubfx x15, x15, #2, #(IJC_BITS - 1)
    add x6, x6, x15, lsl #5       // the set: two entries
    ldr x15, [x6]
    eor x15, x15, x7
    cbnz x15, 6f
    ldr x6, [x6, #8]
    br x6
6:  ldr x15, [x6, #16]
    eor x15, x15, x7
    cbnz x15, 1f
    ldr x6, [x6, #24]
    br x6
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

// hv_gic_fast_entry: private ICC_IAR1_EL1/ICC_EOIR1_EL1 without the C helper.
// Called from translated code with x28 = HvCpu, x6 = op (HV_GIC_OP_*), x7 =
// the EOIR1 INTID, and guest x30 saved in the HvCpu by the caller. Returns
// the result in x6 (IAR1: the INTID or 1023; EOIR1: 0), or ~0 to ask for the
// C helper. Guest x6, x7 and x15 are scratch (their values live in the HvCpu);
// x9..x12 are saved to spill[0..3] and x13/x14 to their HvCpu slots, which
// hold no live value while the guest registers are in host registers. The
// same holds for x8 and x29's slots, used for x30 around the internal call.
// Nothing here sets NZCV: the guest's flags are live in the host register.
_hv_gic_fast_entry:
    stp x9, x10, [x28, #CPU_SPILL0]
    stp x11, x12, [x28, #CPU_SPILL2]
    str x13, [x28, #CPU_X13_OFF]
    str x14, [x28, #CPU_X14_OFF]
    ldr x15, [x28, #CPU_GIC_PTR]
    cbz x15, Lgic_fallback_nolock
    // try-lock the GIC's spin lock (gicv3.c uses the same word)
    ldaxr w9, [x15]
    cbnz w9, Lgic_lock_busy
    mov w10, #1
    stlxr w11, w10, [x15]
    cbnz w11, Lgic_lock_busy
    // x10 = &gic->cpu[this CPU]
    ldr x9, [x28, #CPU_GIC_CPU_IDX]
    add x10, x15, #GIC_CPU_OFF
    movz w11, #GIC_CPU_SIZE
    madd x10, x9, x11, x10
    // depth >= 32, group-0 work, or a FIQ line: the C helper handles it
    ldr w9, [x10, #GCF_DEPTH]
    lsr w9, w9, #5
    cbnz w9, Lgic_fallback_unlock
    ldr w9, [x10, #GCF_LATCH]
    ldr w11, [x10, #GCF_LEVEL]
    ldr w12, [x10, #GCF_EDGE]
    bic w11, w11, w12
    orr w9, w9, w11                 // w9 = pending private (latch | level & ~edge)
    ldr w12, [x10, #GCF_GROUP1]
    bic w11, w9, w12
    cbnz w11, Lgic_fallback_unlock  // any pending group-0 private interrupt
    ldr x11, [x10, #GCF_SPI_BEST0]
    cbnz x11, Lgic_fallback_unlock  // a pending group-0 shared interrupt
    ldr x11, [x28, #CPU_LINES_PTR]
    ldr x11, [x11]                  // irq_line low, fiq_line high
    lsr x11, x11, #32
    cbnz x11, Lgic_fallback_unlock  // the FIQ line is up
    sub w11, w6, #1
    cbnz w11, Lgic_eoir1

    // ---- ICC_IAR1_EL1 ----
Lgic_iar:
    ldr w11, [x15, #GIC_CTLR_OFF]
    tbz w11, #1, Lgic_iar_spurious
    ldr x11, [x10, #GCF_IGRPEN1]
    tbz w11, #0, Lgic_iar_spurious
    ldr w11, [x10, #GCF_ENABLED]
    ldr w13, [x10, #GCF_ACTIVE]
    bic w11, w11, w13
    and w11, w11, w9
    and w11, w11, w12
    mov w14, #0x100                 // best priority, 0x100: none
    mov w13, #0                     // best INTID
    cbz w11, Lgic_iar_after_private
Lgic_iar_scan:
    rbit w9, w11
    clz w9, w9                      // lowest set bit (lowest INTID on a tie)
    add x6, x10, x9
    ldrb w6, [x6, #GCF_PRIORITY]
    sub x7, x14, x6
    tbnz x7, #63, Lgic_iar_scan_next
    cbz x7, Lgic_iar_scan_next
    mov x14, x6
    mov x13, x9
Lgic_iar_scan_next:
    sub w6, w11, #1
    and w11, w11, w6
    cbnz w11, Lgic_iar_scan
Lgic_iar_after_private:
    ldr x11, [x10, #GCF_SPI_BEST]
    cbz x11, Lgic_iar_private_best
    ubfx x12, x11, #16, #8
    sub x11, x14, x12
    cbz x11, Lgic_iar_private_best
    tbz x11, #63, Lgic_fallback_unlock // a shared SPI outranks the private best
Lgic_iar_private_best:
    sub x11, x14, #0x100
    cbz x11, Lgic_iar_spurious
    ldr w11, [x10, #GCF_PMR]
    sub x12, x14, x11
    tbz x12, #63, Lgic_iar_spurious
    ldr w11, [x10, #GCF_RUNNING]
    sub x12, x14, x11
    tbz x12, #63, Lgic_iar_spurious
    // acknowledge: active, clear latch, push the stack, running = prio
    mov w9, #1
    lsl w9, w9, w13
    ldr w11, [x10, #GCF_ACTIVE]
    orr w11, w11, w9
    str w11, [x10, #GCF_ACTIVE]
    ldr w11, [x10, #GCF_LATCH]
    bic w11, w11, w9
    str w11, [x10, #GCF_LATCH]
    ldr w11, [x10, #GCF_DEPTH]
    add x9, x10, x11, lsl #2
    add x9, x9, #GCF_STACK
    lsl w12, w14, #16
    orr w12, w12, w13
    orr w12, w12, #0x1000000        // group 1
    str w12, [x9]
    add w11, w11, #1
    str w11, [x10, #GCF_DEPTH]
    str w14, [x10, #GCF_RUNNING]
    str x30, [x28, #CPU_X8_OFF]
    bl Lgic_update_line             // x14 = new irq_line
    ldr x30, [x28, #CPU_X8_OFF]
    mov w6, w13
    b Lgic_return_unlock
Lgic_iar_spurious:
    mov w6, #1023
    b Lgic_return_unlock

    // ---- ICC_EOIR1_EL1 ----
Lgic_eoir1:
    lsr w11, w7, #5
    cbnz w11, Lgic_fallback_unlock  // shared or invalid INTID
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
    mov w9, #1
    lsl w9, w9, w7
    ldr w11, [x10, #GCF_ACTIVE]
    bic w11, w11, w9
    str w11, [x10, #GCF_ACTIVE]
Lgic_eoir_line:
    str x30, [x28, #CPU_X8_OFF]
    bl Lgic_update_line             // x14 = new irq_line
    ldr x30, [x28, #CPU_X8_OFF]
    cbz w14, Lgic_eoir_done
    ldr x11, [x28, #CPU_DAIF]
    tbnz x11, #7, Lgic_eoir_done   // DAIF.I masked
    mov w11, #1
    str w11, [x28, #CPU_EXIT_REQ]
Lgic_eoir_done:
    mov w6, #0
    b Lgic_return_unlock

// recompute this CPU's IRQ line after a private ack/EOI (group 0 is known
// absent): x14 = line. Preserves x10, x13 and x15; clobbers x6, x7, x9,
// x11, x12 and x14, and saves x30 in the guest x29 slot.
Lgic_update_line:
    str x30, [x28, #CPU_X29_OFF]
    ldr w11, [x15, #GIC_CTLR_OFF]
    tbz w11, #1, Lgul_off
    ldr x11, [x10, #GCF_IGRPEN1]
    tbz w11, #0, Lgul_off
    ldr w11, [x10, #GCF_LATCH]
    ldr w12, [x10, #GCF_LEVEL]
    ldr w9, [x10, #GCF_EDGE]
    bic w12, w12, w9
    orr w11, w11, w12               // pending private
    ldr w12, [x10, #GCF_ENABLED]
    ldr w9, [x10, #GCF_ACTIVE]
    bic w12, w12, w9
    and w11, w11, w12
    ldr w12, [x10, #GCF_GROUP1]
    and w11, w11, w12
    mov w14, #0x100
    cbz w11, Lgul_spi
Lgul_scan:
    rbit w9, w11
    clz w9, w9
    add x6, x10, x9
    ldrb w6, [x6, #GCF_PRIORITY]
    sub x7, x14, x6
    tbnz x7, #63, Lgul_next
    cbz x7, Lgul_next
    mov x14, x6
Lgul_next:
    sub w6, w11, #1
    and w11, w11, w6
    cbnz w11, Lgul_scan
Lgul_spi:
    ldr x11, [x10, #GCF_SPI_BEST]
    cbz x11, Lgul_check
    ubfx x12, x11, #16, #8
    sub x11, x14, x12
    tbnz x11, #63, Lgul_check
    mov x14, x12
Lgul_check:
    sub x11, x14, #0x100
    cbz x11, Lgul_off
    ldr w11, [x10, #GCF_PMR]
    sub x12, x14, x11
    tbz x12, #63, Lgul_off
    ldr w11, [x10, #GCF_RUNNING]
    sub x12, x14, x11
    tbz x12, #63, Lgul_off
    mov w14, #1
    b Lgul_store
Lgul_off:
    mov w14, #0
Lgul_store:
    ldr x11, [x28, #CPU_LINES_PTR]
    str w14, [x11]
    ldr x30, [x28, #CPU_X29_OFF]
    ret

Lgic_lock_busy:
    clrex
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

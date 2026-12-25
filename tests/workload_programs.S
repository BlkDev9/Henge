// Simulated kernel work from a real macOS install profile: zeroing a code page
// with DC ZVA, same-value TTBR0 writes, timer TVAL reprogramming, page TLBIs
// and AT translations. test_workload.c runs these and an install-like mix,
// checking the inline fast paths and reporting time and helper counts.
#include "harness.h"

    .text
    .p2align 14
    .globl _workload_programs_begin
    .globl _workload_programs_finish
_workload_programs_begin:

// Two instructions copied into a writable page: running this once gets the page
// translated, so the page carries code when DC ZVA clears it.
    .p2align 2
    .globl _workload_leaf
_workload_leaf:
    mov x0, #7
    ret

// x0 = a buffer of 16 writable code pages, each holding the leaf: call each page's
// leaf so it becomes translated code, then clear each whole 16 KB page with DC ZVA.
PROGRAM workload_dczva_code
    mov x20, #0
    mov x21, x0
    mov x22, #16
1:  blr x21
    mov x20, x0
    mov x2, x21
    add x3, x21, #0x4000
2:  dc zva, x2
    add x2, x2, #64
    cmp x2, x3
    b.ne 2b
    add x21, x21, #0x4000
    subs x22, x22, #1
    b.ne 1b
    mov x0, x20
END workload_dczva_code

// A process switch's TTBR0 write with the value it already has, as xnu rewrites it
// on many context switches.
PROGRAM workload_ttbr0_same
    mrs x1, ttbr0_el1
    mov x2, #262144
1:  msr ttbr0_el1, x1
    subs x2, x2, #1
    b.ne 1b
    mrs x0, ttbr0_el1
END workload_ttbr0_same

// Timer reprogramming while the virtual timer is enabled and its deadline is only
// moved later: the inline TVAL quick path, with only the two CTL writes in helpers.
PROGRAM workload_timer_tval
    mov x2, #0x100000
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    mov x2, #0x200000
    mov x3, #0x2000
    mov x4, #65536
1:  msr cntv_tval_el0, x2
    add x2, x2, x3
    subs x4, x4, #1
    b.ne 1b
    mrs x0, cntv_cval_el0
    msr cntv_ctl_el0, xzr
END workload_timer_tval

// The single-page invalidation xnu sends on unmaps.
PROGRAM workload_tlbi
    movz x15, #0x55, lsl #48
    mov x2, #32768
1:  tlbi vale1is, x15
    add x15, x15, #16
    subs x2, x2, #1
    b.ne 1b
    mov x0, #0
END workload_tlbi

// Address translations xnu asks through AT S1E1R when the page is not in the TLB:
// every one takes the helper, as a miss must.
PROGRAM workload_at
    mov x1, #0x1000
    mov x2, #32768
1:  at s1e1r, x1
    add x1, x1, #0x1000
    subs x2, x2, #1
    b.ne 1b
    mov x0, #0
END workload_at

// The same AT S1E1R/W on a page whose TLB entry is already there: the inline
// PAR_EL1 path, no helper. Returns PAR_EL1 after the loop.
PROGRAM workload_at_hot
    mov x1, x0
    ldr x2, [x1]                // fill the TLB entry for this page
    mov x3, #32768
1:  at s1e1r, x1
    at s1e1w, x1
    subs x3, x3, #1
    b.ne 1b
    mrs x0, par_el1
END workload_at_hot

// A short install-like mix over a 2 MB buffer: four DC ZVA blocks per iteration,
// one same-value TTBR0 write, one later timer deadline, one page TLBI and one AT.
PROGRAM workload_install_mix
    mov x10, x0
    mov x2, #0x100000
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    mrs x14, ttbr0_el1
    movz x15, #0x55, lsl #48
    mov x12, #0x200000
    mov x13, #0x4000
    mov x11, #8192
1:  dc zva, x10
    add x10, x10, #64
    dc zva, x10
    add x10, x10, #64
    dc zva, x10
    add x10, x10, #64
    dc zva, x10
    add x10, x10, #64
    msr ttbr0_el1, x14
    msr cntv_tval_el0, x12
    add x12, x12, x13
    tlbi vale1is, x15
    at s1e1r, x10
    subs x11, x11, #1
    b.ne 1b
    msr cntv_ctl_el0, xzr
    mov x0, #0
END workload_install_mix

    .p2align 14
_workload_programs_finish:

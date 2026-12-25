// Guest programs for the device tests (JIT only, EL1, MMU off, on the vmapple map).
#include "harness.h"

    .arch armv8.4-a
    .text
    .p2align 14
    .globl _devices_programs_begin
    .globl _devices_programs_finish
_devices_programs_begin:

// IRQ at 0x280 acknowledges, masks the timer, and EOIs. Anything else records
// ESR in x23 and skips the instruction.
    .p2align 11
dvectors:
    .rept 5
    .p2align 7
    mrs x23, esr_el1
    mrs x24, elr_el1
    add x24, x24, #4
    msr elr_el1, x24
    eret
    .endr
    .p2align 7
    mrs x20, icc_iar1_el1
    add x21, x21, #1
    mov x22, #3              // enable + IMASK: the line drops
    msr cntv_ctl_el0, x22
    msr icc_eoir1_el1, x20
    eret
    .rept 10
    .p2align 7
    mrs x23, esr_el1
    mrs x24, elr_el1
    add x24, x24, #4
    msr elr_el1, x24
    eret
    .endr

// Bring up the GIC the way a kernel does, arm the virtual timer for 1 ms,
// and sleep in WFI until its interrupt (PPI 27) arrives.
PROGRAM p_timer_irq
    adr x9, dvectors
    msr vbar_el1, x9
    mov x20, #0
    mov x21, #0
    mov x23, #0
    movz x0, #0x1000, lsl #16       // GICD
    mov w2, #3
    str w2, [x0]                    // GICD_CTLR: EnableGrp0, EnableGrp1
    movz x1, #0x1001, lsl #16       // GICR RD_base
    str wzr, [x1, #0x14]            // GICR_WAKER: wake up
1:  ldr w2, [x1, #0x14]
    tbnz w2, #2, 1b                 // wait for ChildrenAsleep to clear
    add x1, x1, #0x10000            // SGI_base
    mov w2, #(1 << 27)
    str w2, [x1, #0x80]             // IGROUPR0: PPI 27 is group 1
    str w2, [x1, #0x100]            // ISENABLER0
    mov w2, #0x80
    strb w2, [x1, #0x41b]           // IPRIORITYR27
    mov x2, #0xff
    msr icc_pmr_el1, x2
    mov x2, #1
    msr icc_igrpen1_el1, x2
    mov x2, #24000                  // 1 ms at 24 MHz
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    mrs x10, cntvct_el0
    mov x13, #500                   // give up after about half a second of wakeups
    msr daifclr, #2
2:  wfi
    cbnz x21, 3f
    subs x13, x13, #1
    b.ne 2b
3:
    mrs x11, cntvct_el0
    msr daifset, #2
    mrs x12, icc_rpr_el1            // idle again after EOI
    mov x14, #1023
    msr icc_eoir1_el1, x14          // spurious EOI: inline fast path
    mrs x14, icc_iar1_el1           // no pending interrupt: spurious read fast path
END p_timer_irq

// The GIC as p_timer_irq brings it up, for the virtual timer's PPI 27 alone.
.macro timer_ppi_setup
    adr x9, dvectors
    msr vbar_el1, x9
    mov x23, #0
    movz x0, #0x1000, lsl #16       // GICD
    mov w2, #3
    str w2, [x0]
    movz x1, #0x1001, lsl #16       // GICR RD_base
    str wzr, [x1, #0x14]
1:  ldr w2, [x1, #0x14]
    tbnz w2, #2, 1b
    add x1, x1, #0x10000            // SGI_base
    mov w2, #(1 << 27)
    str w2, [x1, #0x80]
    str w2, [x1, #0x100]
    mov w2, #0x80
    strb w2, [x1, #0x41b]
    mov x2, #0xff
    msr icc_pmr_el1, x2
    mov x2, #1
    msr icc_igrpen1_el1, x2
.endm

// CNTV_TVAL write at EL1: the disabled and future-extending writes take the inline
// fast path; the expired re-arm changes the PPI state and takes the helper.
PROGRAM p_timer_tval
    mov x2, #0x100000
    msr cntv_tval_el0, x2       // timer off: inline
    mrs x3, cntv_cval_el0
    mov x2, #1
    msr cntv_ctl_el0, x2        // helper: enables, timer still in the future
    mov x2, #0x200000
    msr cntv_tval_el0, x2       // enabled, extends the deadline: inline
    mrs x4, cntv_cval_el0
    mov x2, #0
    msr cntv_tval_el0, x2       // expired re-arm: helper (the line drops)
    mrs x5, cntv_cval_el0
    msr cntv_ctl_el0, xzr       // helper: timer off
END p_timer_tval

// xnu's idle wait when its next timer is too close to sleep for: interrupts
// masked, polling ISR_EL1 in a loop of chained blocks that never reaches the
// dispatcher. The timer must show up there by itself. Gives up after ~100 ms.
PROGRAM p_timer_poll
    timer_ppi_setup
    mrs x10, cntvct_el0             // before the timer counts from now
    mov x2, #24000                  // 1 ms
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    movz x3, #0x24, lsl #16         // ~100 ms
2:  mrs x0, isr_el1
    cbnz x0, 3f
    mrs x11, cntvct_el0
    sub x4, x11, x10
    cmp x4, x3
    b.lo 2b
3:  mrs x11, cntvct_el0
    mrs x15, icc_hppir1_el1         // which interrupt it is
    msr cntv_ctl_el0, xzr           // timer off: the line drops
    mrs x12, isr_el1
END p_timer_poll

// The same wait with WFE in it, as xnu's wfe_to_deadline_or_interrupt has, and
// an event stream slower than the timer (EVNTI 15: one event per 2.7 ms). With
// nothing monitored the WFE waits for the timer instead of looping. x14 counts WFEs.
PROGRAM p_timer_wfe
    timer_ppi_setup
    mov x2, #(15 << 4 | 4)          // EVNTI 15, EVNTEN
    msr cntkctl_el1, x2
    mrs x10, cntvct_el0
    mov x2, #24000
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    movz x3, #0x24, lsl #16
    mov x14, #0
2:  mrs x0, isr_el1
    cbnz x0, 3f
    wfe
    add x14, x14, #1
    mrs x11, cntvct_el0
    sub x4, x11, x10
    cmp x4, x3
    b.lo 2b
3:  mrs x11, cntvct_el0
    msr cntv_ctl_el0, xzr
    msr cntkctl_el1, xzr
END p_timer_wfe

// xnu's wait with WFE turned off (cpu_idle's poll on this platform): ISR_EL1
// alone, with an event stream slower than the timer (EVNTI 15). A read that
// finds nothing pending waits as a WFE would, so the loop polls a few times, not
// thousands. x14 counts the polls.
PROGRAM p_isr_poll_wait
    timer_ppi_setup
    mov x2, #(15 << 4 | 4)          // EVNTI 15, EVNTEN
    msr cntkctl_el1, x2
    mrs x10, cntvct_el0
    mov x2, #24000
    msr cntv_tval_el0, x2
    mov x2, #1
    msr cntv_ctl_el0, x2
    movz x3, #0x24, lsl #16
    mov x14, #0
2:  add x14, x14, #1
    mrs x0, isr_el1
    cbnz x0, 3f
    mrs x11, cntvct_el0
    sub x4, x11, x10
    cmp x4, x3
    b.lo 2b
3:  mrs x11, cntvct_el0
    msr cntv_ctl_el0, xzr
    msr cntkctl_el1, xzr
END p_isr_poll_wait

// A thousand WFEs with nothing monitored, no interrupt and no event stream (as
// in early boot): each must still come back about as soon as an event would.
PROGRAM p_wfe_stream
    msr cntkctl_el1, xzr
    mrs x10, cntvct_el0
    mov x13, #1000
2:  wfe
    subs x13, x13, #1
    b.ne 2b
    mrs x11, cntvct_el0
END p_wfe_stream

PROGRAM p_uart
    movz x0, #0x2001, lsl #16       // PL011
    adr x1, uart_msg
1:  ldrb w2, [x1], #1
    cbz w2, 2f
3:  ldr w3, [x0, #0x18]             // FR: wait while TXFF
    tbnz w3, #5, 3b
    str w2, [x0]
    b 1b
2:  ldr w4, [x0, #0xfe0]            // PeriphID0
END p_uart

// Spurious ICC accesses take the inline fast paths (no helper).
PROGRAM p_icc_spurious
    mov x2, #1023
    msr icc_eoir1_el1, x2
    mrs x3, icc_iar1_el1
END p_icc_spurious

// One private acknowledge or EOI for the fast-path scenarios (state is set up by the host).
PROGRAM p_icc_iar1
    mrs x2, icc_iar1_el1
    mov x3, x2
END p_icc_iar1

PROGRAM p_icc_eoir1
    msr icc_eoir1_el1, x0
    mov x3, x0
END p_icc_eoir1

PROGRAM p_icc_iar0
    mrs x2, icc_iar0_el1
    mov x3, x2
END p_icc_iar0

PROGRAM p_icc_eoir0
    msr icc_eoir0_el1, x0
    mov x3, x0
END p_icc_eoir0

// SGI delivery to a CPU whose IRQ line is already up (from the pended PPI 27):
// the SGI fast path only latches it, then both interrupts are acknowledged and
// EOI'd through the fast paths. Only the two setup MSRs take the helper.
PROGRAM p_icc_sgi
    movz x0, #0x1000, lsl #16
    mov w2, #2
    str w2, [x0]                    // GICD_CTLR: EnableGrp1
    movz x1, #0x1001, lsl #16
    str wzr, [x1, #0x14]            // GICR_WAKER: awake
    add x1, x1, #0x10000
    mov w2, #-1
    str w2, [x1, #0x180]            // ICENABLER0
    str w2, [x1, #0x280]            // ICPENDR0
    str w2, [x1, #0x380]            // ICACTIVER0
    mov w2, #(1 << 5)
    movk w2, #(1 << 11), lsl #16    // bits 5 (SGI 5) and 27 (PPI 27)
    str w2, [x1, #0x80]             // IGROUPR0: SGI 5 and PPI 27 group 1
    str w2, [x1, #0x100]            // ISENABLER0
    mov w2, #0x80
    strb w2, [x1, #0x405]           // IPRIORITYR5
    mov w2, #0x90
    strb w2, [x1, #0x41b]           // IPRIORITYR27
    mov x2, #0xff
    msr icc_pmr_el1, x2             // helper: 1 MSR
    mov x2, #1
    msr icc_igrpen1_el1, x2         // helper: 2 MSR
    mov w2, #(1 << 27)
    str w2, [x1, #0x200]            // pend PPI 27: the IRQ line is now up
    movz x3, #0x500, lsl #16        // SGI 5, target CPU 0
    orr x3, x3, #1
    msr icc_sgi1r_el1, x3           // fast: latch only, 0 MSR helpers
    ldr w6, [x1, #0x200]            // both latches set
    mrs x4, icc_iar1_el1            // SGI 5 (priority 0x80) first
    msr icc_eoir1_el1, x4
    mrs x5, icc_iar1_el1            // then PPI 27
    msr icc_eoir1_el1, x5
END p_icc_sgi

// One ICC_SGI1R_EL1 write from x0, for the host-set SGI scenarios.
PROGRAM p_icc_sgi_write
    msr icc_sgi1r_el1, x0
    mov x3, x0
END p_icc_sgi_write

// A private (PPI 27) interrupt acknowledged and EOI'd in a loop: both go
// through hv_gic_fast_entry, so only the two setup MSRs take the helper.
PROGRAM p_icc_private
    movz x0, #0x1000, lsl #16       // GICD
    mov w2, #2
    str w2, [x0]                    // GICD_CTLR: EnableGrp1
    movz x1, #0x1001, lsl #16       // GICR RD_base
    str wzr, [x1, #0x14]            // GICR_WAKER: awake
    add x1, x1, #0x10000            // SGI_base
    mov w2, #-1
    str w2, [x1, #0x180]            // ICENABLER0
    str w2, [x1, #0x280]            // ICPENDR0
    str w2, [x1, #0x380]            // ICACTIVER0
    mov w2, #(1 << 27)
    str w2, [x1, #0x80]             // IGROUPR0: PPI 27 group 1
    str w2, [x1, #0x100]            // ISENABLER0
    mov w2, #0x80
    strb w2, [x1, #0x41b]           // IPRIORITYR27
    mov x2, #0xff
    msr icc_pmr_el1, x2             // helper: 1 MSR
    mov x2, #1
    msr icc_igrpen1_el1, x2         // helper: 2 MSR
    mov w3, #(1 << 27)
    mov x10, #4096
    mov x11, #0
    mov x12, #0
1:  str w3, [x1, #0x200]            // GICR_ISPENDR0: pend PPI 27
    mrs x11, icc_iar1_el1           // fast path: 27, 0 MRS helpers
    add x12, x12, x11
    msr icc_eoir1_el1, x11          // fast path: EOI, 0 MSR helpers
    subs x10, x10, #1
    b.ne 1b
    mov x0, x11
    mov x1, x12
END p_icc_private

// A private group-0 (PPI 27, FIQ line) interrupt acknowledged and EOI'd in a
// loop: both go through hv_gic_fast_entry, so only the two setup MSRs take
// the helper.
PROGRAM p_icc_private0
    movz x0, #0x1000, lsl #16       // GICD
    mov w2, #1
    str w2, [x0]                    // GICD_CTLR: EnableGrp0
    movz x1, #0x1001, lsl #16       // GICR RD_base
    str wzr, [x1, #0x14]            // GICR_WAKER: awake
    add x1, x1, #0x10000            // SGI_base
    mov w2, #-1
    str w2, [x1, #0x180]            // ICENABLER0
    str w2, [x1, #0x280]            // ICPENDR0
    str w2, [x1, #0x380]            // ICACTIVER0
    str wzr, [x1, #0x80]            // IGROUPR0: all group 0
    mov w2, #(1 << 27)
    str w2, [x1, #0x100]            // ISENABLER0
    mov w2, #0x80
    strb w2, [x1, #0x41b]           // IPRIORITYR27
    mov x2, #0xff
    msr icc_pmr_el1, x2             // helper: 1 MSR
    mov x2, #1
    msr icc_igrpen0_el1, x2         // helper: 2 MSR
    mov w3, #(1 << 27)
    mov x10, #4096
    mov x11, #0
    mov x12, #0
1:  str w3, [x1, #0x200]            // GICR_ISPENDR0: pend PPI 27
    mrs x11, icc_iar0_el1           // fast path: 27, 0 MRS helpers
    add x12, x12, x11
    msr icc_eoir0_el1, x11          // fast path: EOI, 0 MSR helpers
    subs x10, x10, #1
    b.ne 1b
    mov x0, x11
    mov x1, x12
END p_icc_private0

uart_msg:
    .asciz "hello from the guest\n"

// Minimal EL1h IRQ vector for the fast-path exit_req check: acknowledge and EOI
// the pending interrupt, then return to the interrupted instruction.
    .p2align 11
    .globl _p_icc_vectors
_p_icc_vectors:
    .space 0x280
    mrs x20, icc_iar1_el1
    msr icc_eoir1_el1, x20
    eret

    .p2align 14
_devices_programs_finish:

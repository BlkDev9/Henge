/* Simulated macOS-install kernel workload: the hot patterns a real guest profile
   shows, with helper counts and times so the inline fast paths can be checked and
   compared across builds. All programs run through the JIT; none runs natively
   (TTBR0_EL1 writes would switch the host's own tables). */
#include "harness.h"

#include <mach/mach_time.h>
#include <stdlib.h>

#include "translate.h"

DECLARE_PROGRAM(workload_dczva_code);
DECLARE_PROGRAM(workload_ttbr0_same);
DECLARE_PROGRAM(workload_timer_tval);
DECLARE_PROGRAM(workload_tlbi);
DECLARE_PROGRAM(workload_at);
DECLARE_PROGRAM(workload_at_hot);
DECLARE_PROGRAM(workload_install_mix);
extern const char workload_programs_begin[], workload_programs_finish[];
extern const char workload_leaf[]; /* two guest instructions copied to the code page */

static HvMachine m;
static uint8_t *stack_buf, *data_buf, *code_page;
static int failures, checks;

static void check(const char *work, const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("  FAIL %s: %s = %llu, expected %llu\n", work, what, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static void restore_code_page(void) {
    for (int pg = 0; pg < 16; pg++) memcpy(code_page + pg * 16384, workload_leaf, 8);
}

static void fill_data(void) {
    memset(data_buf, 0xa5, 2 * 1024 * 1024);
}

typedef struct {
    double ms;
    uint64_t mrs, msr, sys;
} Measurement;

/* Warm the translated blocks, count helpers on a run with --stats accounting on,
   then time a run without it. `pre` puts back memory the program destroys. */
static int measure(const TestProgram *p, const char *name, uint64_t seed, uint64_t x0, void (*pre)(void),
                   HvCpu *out, Measurement *res) {
    static HvCpu init;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, seed, (uint64_t)(uintptr_t)stack_buf + 32768);
    init.x[0] = x0;
    m.stats_interval = 1000000;
    if (pre) pre();
    if (run_jit(&m, p, &init, out, NULL)) {
        m.stats_interval = 0;
        return 1;
    }
    HvStats before, after;
    hv_stats_total(&m, &before);
    if (pre) pre();
    if (run_jit(&m, p, &init, out, NULL)) {
        m.stats_interval = 0;
        return 1;
    }
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    res->mrs = after.helper[HV_OP_MRS] - before.helper[HV_OP_MRS];
    res->msr = after.helper[HV_OP_MSR] - before.helper[HV_OP_MSR];
    res->sys = after.helper[HV_OP_SYS] - before.helper[HV_OP_SYS];
    if (pre) pre();
    double t0 = now_ms();
    if (run_jit(&m, p, &init, out, NULL)) return 1;
    res->ms = now_ms() - t0;
    printf("%-20s %7.3f ms  (%llu MSR, %llu MRS, %llu SYS helpers)\n", name, res->ms,
           (unsigned long long)res->msr, (unsigned long long)res->mrs, (unsigned long long)res->sys);
    return 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (hv_machine_init(&m, 4 << 20) != 0) return 1;
    m.chain = 1;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)workload_programs_begin,
                       (size_t)(workload_programs_finish - workload_programs_begin), (void *)workload_programs_begin, 1);
    stack_buf = aligned_alloc(16384, 65536);
    data_buf = aligned_alloc(16384, 2 * 1024 * 1024);
    code_page = aligned_alloc(16384, 16 * 16384);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack_buf, 65536, stack_buf, 0);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)data_buf, 2 * 1024 * 1024, data_buf, 0);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)code_page, 16 * 16384, code_page, 0);
    static HvCpu out;
    Measurement r;

    static const TestProgram dczva = TEST_PROGRAM(workload_dczva_code), ttbr0 = TEST_PROGRAM(workload_ttbr0_same);
    static const TestProgram tval = TEST_PROGRAM(workload_timer_tval), tlbi = TEST_PROGRAM(workload_tlbi);
    static const TestProgram at = TEST_PROGRAM(workload_at), mix = TEST_PROGRAM(workload_install_mix);
    static const TestProgram at_hot = TEST_PROGRAM(workload_at_hot);

    /* Clearing 16 translated code pages: the first block of each drops its code and
       refills the write tag, so the other 255 DC ZVA blocks per page need no helper
       (4096 SYS helpers before the fix). */
    if (!measure(&dczva, "dczva code pages", 11, (uint64_t)(uintptr_t)code_page, restore_code_page, &out, &r)) {
        check("dczva code pages", "leaf result", out.x[0], 7);
        int zero = 1;
        for (int i = 0; i < 16 * 16384; i++) if (code_page[i]) { zero = 0; break; }
        check("dczva code pages", "pages cleared", zero, 1);
        check("dczva code pages", "SYS helpers", r.sys, 16);
    } else {
        failures++;
    }

    /* Same-value TTBR0 writes stay inline (0 MSR helpers; 262144 before the fix). */
    if (!measure(&ttbr0, "ttbr0 unchanged", 12, 0, NULL, &out, &r)) {
        check("ttbr0 unchanged", "MSR helpers", r.msr, 0);
        check("ttbr0 unchanged", "value kept", out.x[0], out.ttbr0_el1);
    } else {
        failures++;
    }

    /* Enabled timer deadline extensions stay inline (2 MSR helpers, both CTL writes;
       65538 before the fix). */
    if (!measure(&tval, "timer tval", 13, 0, NULL, &out, &r)) {
        check("timer tval", "MSR helpers", r.msr, 2);
        check("timer tval", "CTL off at end", out.cntv_ctl, 0);
        check("timer tval", "cval read", out.x[0], out.cntv_cval);
    } else {
        failures++;
    }

    /* Single-page TLBIs are one SYS helper each, and AT translations likewise. */
    if (!measure(&tlbi, "tlbi vale1is", 14, 0, NULL, &out, &r)) check("tlbi vale1is", "SYS helpers", r.sys, 32768);
    else failures++;
    if (!measure(&at, "at s1e1r", 15, 0, NULL, &out, &r)) check("at s1e1r", "SYS helpers", r.sys, 32768);
    else failures++;
    /* A page already in the TLB builds PAR_EL1 inline on both read and write ATs. */
    if (!measure(&at_hot, "at s1e1r/w (hit)", 17, (uint64_t)(uintptr_t)data_buf, NULL, &out, &r)) {
        check("at hot", "SYS helpers", r.sys, 0);
        uint64_t want_par = ((uint64_t)(uintptr_t)data_buf & 0x0000fffffffff000ull) | 0x980ull;
        check("at hot", "PAR_EL1", out.x[0], want_par);
    } else {
        failures++;
    }

    /* The install mix: zeroing 128 data pages stays inline after each page's first
       TLB refill (128 SYS helpers), the 8192 TTBR0 and 8192 TVAL writes add no MSR
       helpers, and AT hits inline except on each fresh page: 8192 TLBI + 128 DC ZVA
       + 128 AT helpers = 8448 SYS (16512 before the AT inline path), with only the
       two CTL writes in MSR helpers (16386 before the TTBR0/TVAL fixes). */
    if (!measure(&mix, "install mix", 16, (uint64_t)(uintptr_t)data_buf, fill_data, &out, &r)) {
        int zero = 1;
        for (int i = 0; i < 2 * 1024 * 1024; i++) if (data_buf[i]) { zero = 0; break; }
        check("install mix", "buffer cleared", zero, 1);
        check("install mix", "MSR helpers", r.msr, 2);
        check("install mix", "SYS helpers", r.sys, 8448);
        check("install mix", "timer off at end", out.cntv_ctl, 0);
    } else {
        failures++;
    }

    printf("workload: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

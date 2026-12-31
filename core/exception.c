#include "exception.h"

#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "dispatch.h"
#include "mmu.h"

/* Only EL0 and EL1 exist for the guest; HengeVM plays EL2 (PSCI over HVC, as
   QEMU's vmapple machine sets up) and there is no EL3. */

#define PSTATE_EXTRA_MASK ((1ull << 22) | (1ull << 23) | (1ull << 12) | (1ull << 24) | (1ull << 25))

uint64_t hv_pstate_get(HvCpu *cpu) {
    return (cpu->nzcv & 0xf0000000) | (cpu->daif & HV_PSTATE_DAIF) | (cpu->pstate_extra & PSTATE_EXTRA_MASK) |
           (uint64_t)cpu->el << 2 | (cpu->el ? cpu->spsel : 0);
}

void hv_sp_switch(HvCpu *cpu, uint32_t el, uint32_t spsel) {
    if (cpu->el == 0 || cpu->spsel == 0) cpu->sp_el0 = cpu->sp;
    else cpu->sp_el1 = cpu->sp;
    cpu->el = el;
    cpu->spsel = el ? spsel : 0;
    cpu->sp = cpu->spsel ? cpu->sp_el1 : cpu->sp_el0;
}

static void set_extra(HvCpu *cpu, uint64_t extra) {
    /* PAN selects a different TLB table (hv_tlb_table), so nothing to flush. */
    cpu->pstate_extra = extra;
}

void hv_pstate_set(HvCpu *cpu, uint64_t spsr) {
    uint32_t m = spsr & 0x1f;
    uint32_t el = (m >> 2) & 3;
    if ((m & 0x10) || el > 1) el = 1; /* AArch32 and EL2/EL3 do not exist: an illegal return, kept at EL1 */
    cpu->nzcv = spsr & 0xf0000000;
    cpu->daif = spsr & HV_PSTATE_DAIF;
    set_extra(cpu, spsr & PSTATE_EXTRA_MASK);
    hv_sp_switch(cpu, el, m & 1);
}

void hv_take_exception(HvCpu *cpu, int type, uint32_t esr, uint64_t far, int set_far, uint64_t ret) {
    if (type == HV_EXC_SYNC) hv_cpu_stats(cpu)->exceptions++;
    else hv_cpu_stats(cpu)->interrupts++;
    uint64_t spsr = hv_pstate_get(cpu);
    {
        HvPerCpu *p = &cpu->m->percpu[cpu->index];
        uint32_t k = p->nelchg++ & 15;
        p->elchg[k].from = ret, p->elchg[k].spsr = spsr, p->elchg[k].kind = (uint32_t)type, p->elchg[k].el = cpu->el;
        p->elchg[k].to = esr;
    }
    if (cpu->m->trace || cpu->m->log >= 2)
        fprintf(stderr, "exception type %d esr %08x far %llx from pc %llx el%u\n", type, esr, (unsigned long long)far,
                (unsigned long long)ret, cpu->el);
    uint64_t offset = cpu->el == 0 ? 0x400 : cpu->spsel ? 0x200 : 0x000;
    cpu->spsr_el1 = spsr;
    cpu->elr_el1 = ret;
    if (type == HV_EXC_SYNC || type == HV_EXC_SERROR) cpu->esr_el1 = esr;
    if (set_far) cpu->far_el1 = far;
    hv_sp_switch(cpu, 1, 1);
    cpu->daif = HV_PSTATE_DAIF;
    uint64_t extra = cpu->pstate_extra;
    if (!((cpu->sctlr_el1 >> 23) & 1)) extra |= HV_PSTATE_PAN; /* SCTLR_EL1.SPAN == 0 */
    extra &= ~(1ull << 12);
    if ((cpu->sctlr_el1 >> 44) & 1) extra |= 1ull << 12;      /* SSBS from DSSBS */
    set_extra(cpu, extra);
    cpu->excl_addr = ~0ull;
    cpu->pc = (cpu->vbar_el1 & ~0x7ffull) + offset + (uint64_t)type * 0x80;
    cpu->exit_reason = HV_EXIT_EXCEPTION;
}

void hv_raise_sync(HvCpu *cpu, uint32_t ec, uint32_t iss, uint64_t far, uint64_t pc) {
    int set_far = ec == HV_EC_PC_ALIGN || ec == HV_EC_IABT_LOWER || ec == HV_EC_IABT_SAME ||
                  ec == HV_EC_DABT_LOWER || ec == HV_EC_DABT_SAME;
    hv_take_exception(cpu, HV_EXC_SYNC, ec << 26 | 1u << 25 | (iss & 0x1ffffff), far, set_far, pc);
}

/* A guest that faults the same undefined instruction over and over (a vector built from a bad
   ERET, a kill instruction it keeps returning to) faults in a tight loop, and this report used to
   come out every time, backtrace and all. On the device that wrote a gigabyte of henge.log in a
   few seconds: log writes blocked in the app, the boot stopped making progress, and the space and
   the time the translation cache's own file needed to be written and read were gone with it. The
   first few strikes are what bring-up needs; after that the count stands in, one line per
   HV_UNDEF_EVERY, so the loop is still in the log without being the whole log. */
#define HV_UNDEF_LOUD  4u
#define HV_UNDEF_EVERY (1u << 20)

void hv_raise_undef(HvCpu *cpu, uint64_t pc) {
    static int reported;      /* el0-in-kernel backtraces: the first few only */
    static uint64_t undefs;   /* every undefined instruction at log level */
    if (cpu->el == 0 && ((pc >> 55) & 1) && reported++ < 3) hv_debug_el0_in_kernel(cpu, "undef");
    if (cpu->m->log) {
        uint64_t n = ++undefs;
        if (n <= HV_UNDEF_LOUD) {
            uint32_t insn = 0;
            uint64_t pa;
            if (!hv_mmu_access(cpu, pc, HV_ACC_EXEC, cpu->el, &pa)) hv_phys_read(cpu->m, pa, &insn, 4);
            fprintf(stderr, "undefined: pc %llx insn %08x el%u\n", (unsigned long long)pc, insn, cpu->el);
            if (cpu->el == 1) { /* a kernel assert: its backtrace, from the frame pointers (lr first) */
                fprintf(stderr, "  backtrace: lr %llx", (unsigned long long)(cpu->x[30] | 0xffffff8000000000ull));
                uint64_t fp = cpu->x[29];
                for (int i = 0; i < 24 && fp; i++) {
                    uint64_t fr[2], fpa;
                    if (hv_mmu_access(cpu, fp, HV_ACC_READ, 1, &fpa) || hv_phys_read(cpu->m, fpa, fr, 16)) break;
                    uint64_t ret = fr[1] | 0xffffff8000000000ull; /* strip the PAC bits */
                    fprintf(stderr, " %llx", (unsigned long long)ret);
                    if (fr[0] <= fp) break;
                    fp = fr[0];
                }
                /* The trap's registers and the first words at sp, while the guest's context is
                   still untouched (the exception is taken after this report). A kernel panic
                   that names no value -- "non-sensical crypto hash method" -- is decided by
                   one of these: the bad method is in a register or on the stack right here,
                   and a dump says where it came from where the panic text alone cannot. */
                fprintf(stderr, "\n  regs:");
                for (int i = 0; i <= 30; i++) {
                    if (i && (i & 7) == 0) fprintf(stderr, "\n   ");
                    fprintf(stderr, " x%d=%llx", i, (unsigned long long)cpu->x[i]);
                }
                fprintf(stderr, " sp=%llx\n", (unsigned long long)cpu->sp);
                /* 64 words, not 24: a panic's varargs that spilled to the stack sit deeper than
                   the first 192 bytes -- "zone_require failed: address not in a zone (addr: %p)
                   @%s:%d" dumped its addr in x3 but its file and line never showed, and both the
                   addr's own frame and the ones under it carry them. */
                uint64_t stack_words[64];
                unsigned nstack = 0;
                fprintf(stderr, "  stack at sp:");
                for (int i = 0; i < 64; i++) {
                    uint64_t va = cpu->sp + (uint64_t)i * 8, spa;
                    uint64_t v;
                    if (hv_mmu_access(cpu, va, HV_ACC_READ, 1, &spa) || hv_phys_read(cpu->m, spa, &v, 8)) {
                        fprintf(stderr, " --");
                        break;
                    }
                    stack_words[nstack++] = v;
                    fprintf(stderr, " %llx", (unsigned long long)v);
                }
                fprintf(stderr, "\n");
                /* The panic's formatted argument: a panic that names a value -- "non-sensical
                   crypto hash method: <name>" -- holds the name in a register or in the buffer
                   one points at, and the text there says which value was out of range where
                   the registers alone cannot. Kernel pointers only; each stops at its NUL or
                   at the first byte that is not text. */
                {
                    /* x3 sits at sp + 0x198 in both fresh dumps of this panic: a stack slot
                       by the panic's argument area, where a formatted name would live. x4-x7
                       are a panic's next varargs -- zone_require's "@%s:%d" puts its file
                       there when the call passes it in registers. */
                    static const int text_regs[] = {1, 2, 3, 19, 4, 5, 6, 7};
                    for (unsigned t = 0; t < sizeof text_regs / sizeof *text_regs; t++) {
                        uint64_t va = cpu->x[text_regs[t]];
                        if (va < 0xfffffe0000000000ull || va >= 0xfffffff000000000ull) continue;
                        char text[65];
                        unsigned n = 0;
                        while (n < 64) {
                            uint64_t pa;
                            uint8_t c;
                            if (hv_mmu_access(cpu, va + n, HV_ACC_READ, 1, &pa) || hv_phys_read(cpu->m, pa, &c, 1)) break;
                            if (c == 0) break;
                            if (c < 32 || c >= 127) { n = 0; break; }
                            text[n++] = (char)c;
                        }
                        text[n] = 0;
                        if (n >= 4) {
                            fprintf(stderr, "  text at x%d %llx: \"%s\"\n", text_regs[t], (unsigned long long)va, text);
                            continue;
                        }
                        /* An empty or short name is a fact too: this panic has printed with
                           nothing after its colon ("hash method: "), which a zeroed buffer
                           also gives, so the bytes say zeroed memory against a short name.
                           And a kernel-shaped pointer nothing can read from is its own kind
                           of answer. */
                        unsigned char raw[16];
                        unsigned rn = 0;
                        while (rn < 16) {
                            uint64_t pa;
                            if (hv_mmu_access(cpu, va + rn, HV_ACC_READ, 1, &pa) || hv_phys_read(cpu->m, pa, &raw[rn], 1)) break;
                            rn++;
                        }
                        if (!rn) fprintf(stderr, "  text at x%d %llx: nothing readable there\n", text_regs[t], (unsigned long long)va);
                        else {
                            fprintf(stderr, "  text at x%d %llx: %u bytes:", text_regs[t], (unsigned long long)va, rn);
                            for (unsigned k = 0; k < rn; k++) fprintf(stderr, " %02x", raw[k]);
                            fprintf(stderr, "\n");
                        }
                    }
                }
                /* The stack's own pointers that read as text: a panic's varargs that spilled past
                   the registers -- the "@%s:%d" of zone_require's call dumped its addr in a
                   register but never its file and line -- are on this stack as kernel pointers to
                   strings. Each kernel-shaped word is read for one; the first six that hold four
                   printable bytes or more are printed with where they sat, so the file name and
                   the call site's line land in the log the same way the format string does. */
                {
                    unsigned said = 0;
                    for (unsigned w = 0; w < nstack && said < 6; w++) {
                        uint64_t va = stack_words[w];
                        if (va < 0xfffffe0000000000ull || va >= 0xfffffff000000000ull) continue;
                        char text[49];
                        unsigned n = 0;
                        while (n < 48) {
                            uint64_t pa;
                            uint8_t c;
                            if (hv_mmu_access(cpu, va + n, HV_ACC_READ, 1, &pa) || hv_phys_read(cpu->m, pa, &c, 1)) break;
                            if (c == 0) break;
                            if (c < 32 || c >= 127) { n = 0; break; }
                            text[n++] = (char)c;
                        }
                        text[n] = 0;
                        if (n < 4) continue;
                        /* The format string itself is one of these (it is x2's, printed above);
                           saying it again on the stack says where the call's frame put it. */
                        fprintf(stderr, "  text at sp+%u %llx: \"%s\"\n", w * 8, (unsigned long long)va, text);
                        said++;
                    }
                }
                fprintf(stderr, "  vbar %llx\n", (unsigned long long)cpu->vbar_el1);
            }
        } else if ((n & (HV_UNDEF_EVERY - 1)) == 0) {
            fprintf(stderr, "undefined: %llu so far, the last at pc %llx el%u (the first %u printed in full)\n",
                    (unsigned long long)n, (unsigned long long)pc, cpu->el, HV_UNDEF_LOUD);
        }
    }
    hv_raise_sync(cpu, HV_EC_UNKNOWN, 0, 0, pc);
}

void hv_raise_abort(HvCpu *cpu, int insn, uint64_t va, uint32_t fsc, int wnr, int s1ptw, uint64_t pc) {
    uint32_t ec = insn ? (cpu->el ? HV_EC_IABT_SAME : HV_EC_IABT_LOWER)
                       : (cpu->el ? HV_EC_DABT_SAME : HV_EC_DABT_LOWER);
    uint32_t iss = fsc | (uint32_t)(wnr && !insn) << 6 | (uint32_t)s1ptw << 7;
    hv_raise_sync(cpu, ec, iss, va, pc);
}

void hv_eret(HvCpu *cpu) {
    if (cpu->m) {
        HvPerCpu *p = &cpu->m->percpu[cpu->index];
        uint32_t k = p->nelchg++ & 15;
        p->elchg[k].from = cpu->pc, p->elchg[k].to = cpu->elr_el1, p->elchg[k].spsr = cpu->spsr_el1;
        p->elchg[k].kind = 9, p->elchg[k].el = cpu->el;
    }
    cpu->pc = cpu->elr_el1;
    hv_pstate_set(cpu, cpu->spsr_el1);
    cpu->excl_addr = ~0ull;
}

static HvCpu *cpu_by_mpidr(HvMachine *m, uint64_t mpidr) {
    uint64_t want = mpidr & 0xff00ffffffull;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && (m->cpus[i]->mpidr & 0xff00ffffffull) == want) return m->cpus[i];
    /* A firmware naming CPUs by linear index (the flat config before the cluster split) still
       reaches the right vCPU: the split keeps Aff0 as the index and only adds Aff1 on E cores. */
    uint64_t aff = mpidr & 0xffffffull;
    if ((aff & 0xff00) == 0 && aff < (uint64_t)m->ncpus && m->cpus[aff]) return m->cpus[aff];
    return NULL;
}

/* PSCI 1.0. */
static uint64_t psci(HvCpu *cpu, uint64_t fn) {
    static int log = -1;
    if (log < 0) log = getenv("HV_PSCI_LOG") != NULL;
    if (log && ((uint32_t)fn >> 24 == 0x84 || (uint32_t)fn >> 24 == 0xc4))
        fprintf(stderr, "psci %#llx x1 %#llx x2 %#llx x3 %#llx pc %llx\n", (unsigned long long)fn, (unsigned long long)cpu->x[1],
                (unsigned long long)cpu->x[2], (unsigned long long)cpu->x[3], (unsigned long long)cpu->pc);
    switch ((uint32_t)fn) {
    case 0x84000000: return 0x10000;                         /* PSCI_VERSION: 1.0 */
    case 0x84000006: return 2;                               /* MIGRATE_INFO_TYPE: no trusted OS */
    case 0x84000008:                                         /* SYSTEM_OFF */
    case 0x84000009:                                         /* SYSTEM_RESET */
        if (cpu->m->log)
            fprintf(stderr, "hengevm: guest requested %s on cpu %u\n",
                    (uint32_t)fn == 0x84000008 ? "shutdown" : "restart", cpu->index);
        hv_machine_halt(cpu->m, (uint32_t)fn == 0x84000008 ? HV_HALT_SHUTDOWN : HV_HALT_RESET);
        return 0;
    case 0x8400000a: {                                       /* PSCI_FEATURES */
        uint32_t q = (uint32_t)cpu->x[1];
        if (q == 0x84000000 || q == 0x84000002 || q == 0x84000006 || q == 0x84000008 || q == 0x84000009 ||
            q == 0x8400000a || q == 0xc4000003 || q == 0x84000003 || q == 0xc4000004 || q == 0x84000004)
            return 0;
        return (uint64_t)-1;
    }
    case 0x84000002:                                         /* CPU_OFF: until another CPU_ON */
        cpu->off = 1;
        return 0;
    case 0x84000003: case 0xc4000003: {                      /* CPU_ON: target, entry point, context id */
        HvCpu *t = cpu_by_mpidr(cpu->m, cpu->x[1]);
        if (!t) return (uint64_t)-2;                         /* INVALID_PARAMETERS */
        if (!t->off) return (uint64_t)-4;                    /* ALREADY_ON */
        while (!__atomic_load_n(&t->parked_off, __ATOMIC_SEQ_CST)) {
            if (cpu->halted || t->halted) return (uint64_t)-3; /* DENIED: machine is stopping */
            sched_yield(); /* still on its way out of CPU_OFF */
        }
        uint64_t mpidr = t->mpidr, entry = cpu->x[2], context = cpu->x[3];
        if ((uint32_t)fn == 0x84000003) entry = (uint32_t)entry, context = (uint32_t)context;
        /* As at reset: EL1h, MMU and caches off, everything masked. Its thread
           waits on wake_mu, so it cannot see the CPU half reset. */
        pthread_mutex_lock(&t->pc_state->wake_mu);
        HvPerCpu *pcs = t->pc_state;
        if (cpu->halted || t->halted) {
            pthread_mutex_unlock(&pcs->wake_mu);
            return (uint64_t)-3;
        }
        hv_cpu_reset_index(t, cpu->m, t->index);
        t->mpidr = mpidr;
        t->pc = entry;
        t->x[0] = context;
        t->parked_off = 1;
        __atomic_store_n(&t->off, 0, __ATOMIC_RELEASE);
        pcs->wake_pending = 1;
        pthread_cond_signal(&pcs->wake_cv);
        pthread_mutex_unlock(&pcs->wake_mu);
        return 0;
    }
    case 0x84000004: case 0xc4000004: {                      /* AFFINITY_INFO: 0 on, 1 off */
        HvCpu *t = cpu_by_mpidr(cpu->m, cpu->x[1]);
        if (!t) return (uint64_t)-2;
        return t->off ? 1 : 0;
    }
    /* vmapple's paravirtualized PAC (XNU osfmk/arm64/hv_hvc.h): the guest
       cannot program PAC keys itself, so the hypervisor does. HengeVM never
       signs pointers, so there is nothing to program; each call only has to
       succeed (XNU spins on a nonzero x0). */
    case 0xc1000000: /* VMAPPLE_PAC_SET_INITIAL_STATE */
    case 0xc1000002: /* VMAPPLE_PAC_SET_A_KEYS */
    case 0xc1000003: /* VMAPPLE_PAC_SET_B_KEYS */
    case 0xc1000004: /* VMAPPLE_PAC_SET_EL0_DIVERSIFIER */
    case 0xc1000005: /* VMAPPLE_PAC_SET_EL0_DIVERSIFIER_AT_EL1 */
    case 0xc1000006: /* VMAPPLE_PAC_SET_G_KEY */
    case 0xc10000f0: /* VMAPPLE_PAC_NOP */
        return 0;
    case 0xc1000001: /* VMAPPLE_PAC_GET_DEFAULT_KEYS: x2 = default ROP id, x3 = default JOP id */
        cpu->x[2] = 0x524f50; /* the values only name keys, and no key is ever used */
        cpu->x[3] = 0x4a4f50;
        return 0;
    default:
        if (cpu->m->log) fprintf(stderr, "hengevm: unknown hypervisor call %#llx (x1 %#llx) at el%u\n",
                                 (unsigned long long)fn, (unsigned long long)cpu->x[1], cpu->el);
        return (uint64_t)-1;                                 /* NOT_SUPPORTED */
    }
}

/* Bring-up aid: x0-x3, and any string they point to (read with the current EL's mapping). */
void hv_debug_args(HvCpu *cpu) {
    for (int i = 0; i < 4; i++) fprintf(stderr, " x%d=%llx", i, (unsigned long long)cpu->x[i]);
    fprintf(stderr, "\n");
    for (int i = 0; i < 4; i++) {
        char str[161];
        int n = 0;
        for (; n < 160; n++) {
            uint64_t pa;
            if (hv_mmu_access(cpu, cpu->x[i] + n, HV_ACC_READ, cpu->el, &pa) || hv_phys_read(cpu->m, pa, &str[n], 1) ||
                str[n] < 9 || (unsigned char)str[n] > 126)
                break;
        }
        str[n] = 0;
        if (n >= 4) fprintf(stderr, "    x%d -> \"%s\"\n", i, str);
    }
}

/* XNU's Debugger() (osfmk/kern/debug.c) executes .long 0xe7ffdeff; 0xe7ffdefe is the ARM32-ancestor
   spelling. On Apple silicon both raise an unknown-reason exception, which XNU's own vector turns
   into kdp_trap -> handle_debugger_trap. So this is a guest panic or an explicit Debugger() call,
   never a gap in the decoder. The interpreter's exception path has the word in hand; the translated
    path reaches the same word as an undef op and dispatch hands it over, so the counting, the
    panic-text scan and the give-up apply to whichever way the guest got here. A panic that cannot
    finish re-executes the trap at the same pc for
   ever -- the Mac then never powers off, which is what a shutdown that hits it looks like. Count
   them and stop the machine after HV_GUEST_TRAP_GIVE_UP, so the UI shows a guest panic instead of
   a Mac that hangs. During a shutdown the host asked for (the power button, hence power_off_asked)
   the trap can only be a panic on the way out -- the user already said stop -- so the give-up comes
   after a few repeats: each one is a whole panic re-entry through a guest that is already dying, and
   64 of them read on screen as a shutdown that never ends (on Sonoma, 2026-12-12: "asked macOS to shut
   down", then the trap repeated at one pc while the card spun). */
#define HV_GUEST_TRAP          0xe7ffdeffu
#define HV_GUEST_TRAP_ARM32    0xe7ffdefeu
#define HV_GUEST_TRAP_GIVE_UP  64u
#define HV_GUEST_TRAP_POWER_OFF_GIVE_UP 4u
static uint64_t trap_pc;
static unsigned trap_hits;

int hv_guest_debugger_trap(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    if (insn != HV_GUEST_TRAP && insn != HV_GUEST_TRAP_ARM32) return 0;
    unsigned n = 1;
    if (__atomic_load_n(&trap_pc, __ATOMIC_RELAXED) == pc) n = __atomic_fetch_add(&trap_hits, 1, __ATOMIC_RELAXED) + 1;
    else {
        __atomic_store_n(&trap_pc, pc, __ATOMIC_RELAXED);
        __atomic_store_n(&trap_hits, 1, __ATOMIC_RELAXED);
    }
    if (n == 1) {
        if (cpu->m->log)
            fprintf(stderr, "hengevm: guest ran XNU's debugger trap (insn %08x) at pc %llx el%u: a panic or Debugger()\n",
                    insn, (unsigned long long)pc, cpu->el);
        if (cpu->m->guest_trap) cpu->m->guest_trap(cpu->m, pc);
    }
    if (n >= HV_GUEST_TRAP_GIVE_UP ||
        (atomic_load(&cpu->m->power_off_asked) && n >= HV_GUEST_TRAP_POWER_OFF_GIVE_UP)) {
        fprintf(stderr, "hengevm: guest trap repeated %u times at pc %llx: it cannot finish the panic, stopping it\n",
                n, (unsigned long long)pc);
        hv_machine_halt(cpu->m, HV_HALT_PANIC);
        cpu->exit_reason = HV_EXIT_HALT;
        return 1; /* no exception: the CPU leaves the block */
    }
    hv_raise_undef(cpu, pc); /* XNU's vector gets it, as on Apple silicon (EC 0, unknown reason) */
    return 1;
}

int hv_exception_insn(HvCpu *cpu, uint32_t insn, uint64_t pc) {
    uint32_t imm16 = (insn >> 5) & 0xffff;
    uint32_t opc = (insn >> 21) & 7, ll = insn & 3;
    if (opc == 0 && ll == 1 && cpu->m->log >= 3) {
        fprintf(stderr, "svc #%x at %llx el%u:", imm16, (unsigned long long)pc, cpu->el);
        hv_debug_args(cpu);
    }
    if (opc == 0 && ll == 1) { /* SVC: ELR is the next instruction */
        hv_take_exception(cpu, HV_EXC_SYNC, HV_EC_SVC64 << 26 | 1u << 25 | imm16, 0, 0, pc + 4);
        return 1;
    }
    if (opc == 0 && ll == 2 && cpu->el == 1) { /* HVC: the hypervisor's PSCI and vmapple's PAC calls */
        cpu->x[0] = psci(cpu, cpu->x[0]);
        if (!cpu->halted && !cpu->off) return 0; /* like a call: the block carries on (xnu makes one per context switch) */
        cpu->pc = pc + 4;
        cpu->exit_reason = cpu->halted ? HV_EXIT_HALT : HV_EXIT_BRANCH; /* CPU_OFF: the dispatcher parks it */
        return 1;
    }
    if (opc == 1 && ll == 0) { /* BRK */
        hv_take_exception(cpu, HV_EXC_SYNC, HV_EC_BRK << 26 | 1u << 25 | imm16, 0, 0, pc);
        return 1;
    }
    if (hv_guest_debugger_trap(cpu, insn, pc)) return 1;
    /* SMC with no EL3, HVC from EL0, HLT without halting debug, DCPS: undefined. */
    hv_raise_undef(cpu, pc);
    return 1;
}

int hv_check_interrupts(HvCpu *cpu) {
    HvMachine *m = cpu->m;
    HvPerCpu *p = cpu->pc_state;
    (void)m;
    if (p->fiq_line && !(cpu->daif & HV_PSTATE_F)) {
        hv_take_exception(cpu, HV_EXC_FIQ, 0, 0, 0, cpu->pc);
        return 1;
    }
    if (p->irq_line && !(cpu->daif & HV_PSTATE_I)) {
        hv_take_exception(cpu, HV_EXC_IRQ, 0, 0, 0, cpu->pc);
        return 1;
    }
    return 0;
}

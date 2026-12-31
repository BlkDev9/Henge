#include "gicv3.h"

#include <sched.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "gic_layout.h"

/* Register layout follows the GICv3 architecture specification (IHI 0069);
   behaviour is checked against QEMU's hw/intc/arm_gicv3*. */

#define GICD_CTLR_EN_GRP0 1u
#define GICD_CTLR_EN_GRP1 2u
#define GICD_CTLR_ARE     (1u << 4)
#define GICD_CTLR_DS      (1u << 6)
#define SPURIOUS 1023
#define IDLE_PRIORITY 0x100

#define R(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))

_Static_assert(offsetof(HvGic, mu) == GIC_LOCK_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, m) == GIC_M_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, cpus) == GIC_CPUS_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, percpu) == GIC_PERCU_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, ncpus) == GIC_NCPUS_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, ctlr) == GIC_CTLR_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, cpu) == GIC_CPU_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, group) == GIC_GROUP_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, enabled) == GIC_ENABLED_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, latch) == GIC_LATCH_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, level) == GIC_LEVEL_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, active) == GIC_ACTIVE_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, priority) == GIC_PRIORITY_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, edge) == GIC_EDGE_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, route) == GIC_ROUTE_OFF, "HvGic layout");
_Static_assert(offsetof(HvGic, spi_on) == GIC_SPI_ON_OFF, "HvGic layout");
_Static_assert(sizeof(HvGic) == GIC_SPI_ON_OFF + GIC_SPI_ON_WORDS * 8, "HvGic size");
_Static_assert(HV_GIC_NUM_IRQS == GIC_NUM_IRQS, "GIC INTID count");
_Static_assert(sizeof(HvGicCpu) == GIC_CPU_SIZE, "HvGicCpu size");
_Static_assert(offsetof(HvGicCpu, enabled) == GCF_ENABLED, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, active) == GCF_ACTIVE, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, latch) == GCF_LATCH, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, level) == GCF_LEVEL, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, edge) == GCF_EDGE, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, group1) == GCF_GROUP1, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, pmr) == GCF_PMR, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, icc_ctlr) == GCF_ICC_CTLR, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, running) == GCF_RUNNING, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, depth) == GCF_DEPTH, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, priority) == GCF_PRIORITY, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, spi_best) == GCF_SPI_BEST, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, spi_best0) == GCF_SPI_BEST0, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, stack) == GCF_STACK, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, grpmod) == GCF_GRPMOD, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, waker) == GCF_WAKER, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, igrpen0) == GCF_IGRPEN0, "HvGicCpu layout");
_Static_assert(offsetof(HvGicCpu, igrpen1) == GCF_IGRPEN1, "HvGicCpu layout");
_Static_assert(sizeof(HvGicActive) == 4, "HvGicActive size");
_Static_assert(offsetof(HvCpu, gic_ptr) == CPU_GIC_PTR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, gic_cpu_idx) == CPU_GIC_CPU_IDX, "HvCpu layout");
_Static_assert(offsetof(HvCpu, gic_fast_fn) == CPU_GIC_FAST_FN, "HvCpu layout");
_Static_assert(offsetof(HvCpu, lines_ptr) == CPU_LINES_PTR, "HvCpu layout");
_Static_assert(offsetof(HvCpu, exit_req) == CPU_EXIT_REQ, "HvCpu layout");
_Static_assert(offsetof(HvCpu, daif) == CPU_DAIF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, spill) == CPU_SPILL0, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[8]) == CPU_X8_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[13]) == CPU_X13_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[14]) == CPU_X14_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[16]) == CPU_X16_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[17]) == CPU_X17_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[19]) == CPU_X19_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[20]) == CPU_X20_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, mpidr) == CPU_MPIDR_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[29]) == CPU_X29_OFF, "HvCpu layout");
_Static_assert(offsetof(HvCpu, x[30]) == CPU_X30_OFF, "HvCpu layout");

static int ncpus(HvGic *g) {
    return g->m->ncpus ? g->m->ncpus : 1;
}

static inline uint32_t bit32(int i) { return 1u << i; }

static int pending(HvGic *g, int c, int i) {
    if (i < 32) {
        HvGicCpu *k = &g->cpu[c];
        return ((k->latch >> i) & 1) || (!((k->edge >> i) & 1) && ((k->level >> i) & 1));
    }
    return g->latch[i] || (!g->edge[i] && g->level[i]);
}

static int group_of(HvGic *g, int c, int i) {
    return i < 32 ? (int)((g->cpu[c].group1 >> i) & 1) : g->group[i];
}

static int group_enabled(HvGic *g, int c, int grp) {
    return grp ? (g->ctlr & GICD_CTLR_EN_GRP1) && (g->cpu[c].igrpen1 & 1)
               : (g->ctlr & GICD_CTLR_EN_GRP0) && (g->cpu[c].igrpen0 & 1);
}

static int running_priority(HvGic *g, int c) {
    return (int)g->cpu[c].running;
}

/* Which CPU an SPI goes to: IROUTER's Aff1/Aff0 as the CPU's MPIDR reports them, or CPU 0 for
   "any" (IRM). A flat Aff0 (the old one-cluster encoding) still names CPU c. */
static int target_of(HvGic *g, int i) {
    uint64_t r = g->route[i];
    if ((r >> 31) & 1) return 0;
    uint32_t aff = (uint32_t)(r & 0xffffff);
    for (int c = 0; c < ncpus(g); c++) {
        uint64_t mp = g->m->cpus[c] ? g->m->cpus[c]->mpidr & 0xffffff : (uint64_t)c;
        if (mp == aff) return c;
    }
    int c = (int)(r & 0xff);
    return c < ncpus(g) ? c : 0;
}

/* CPU c's highest-priority pending interrupt; with `masked`, only one PMR and the running priority let through. */
static int hppi(HvGic *g, int c, int masked) {
    int best = SPURIOUS, best_prio = 0x100;
    HvGicCpu *k = &g->cpu[c];
    uint32_t cand = k->enabled & ~k->active & (k->latch | (k->level & ~k->edge));
    while (cand) {
        int i = __builtin_ctz(cand);
        cand &= cand - 1;
        if (!group_enabled(g, c, (int)((k->group1 >> i) & 1))) continue;
        if (k->priority[i] < best_prio) {
            best = i;
            best_prio = k->priority[i];
        }
    }
    /* Only a few of the 256 shared lines are enabled. */
    for (int w = 0; w < (HV_GIC_NUM_IRQS + 63) / 64; w++)
        for (uint64_t bits = g->spi_on[w]; bits; bits &= bits - 1) {
            int i = w * 64 + __builtin_ctzll(bits);
            if (i < 32 || i >= HV_GIC_NUM_IRQS) continue;
            if (!g->enabled[i] || g->active[i] || !pending(g, c, i)) continue;
            if (target_of(g, i) != c) continue;
            if (!group_enabled(g, c, g->group[i])) continue;
            if (g->priority[i] < best_prio) {
                best = i;
                best_prio = g->priority[i];
            }
        }
    if (best == SPURIOUS) return SPURIOUS;
    if (masked && (best_prio >= (int)(k->pmr & 0xff) || best_prio >= running_priority(g, c))) return SPURIOUS;
    return best;
}

/* Best pending shared SPI for a CPU in one group, packed for the direct ICC fast
   routine: (priority << 16) | INTID, 0 when none (INTIDs are 32 and up, so a
   priority of 0 still has a nonzero key). */
static uint64_t spi_best_for(HvGic *g, int c, int grp) {
    int best = -1, best_prio = 0x100;
    for (int w = 0; w < (HV_GIC_NUM_IRQS + 63) / 64; w++)
        for (uint64_t bits = g->spi_on[w]; bits; bits &= bits - 1) {
            int i = w * 64 + __builtin_ctzll(bits);
            if (i < 32 || i >= HV_GIC_NUM_IRQS) continue;
            if (!g->enabled[i] || g->active[i] || g->group[i] != grp) continue;
            if (!pending(g, c, i) || target_of(g, i) != c) continue;
            if (g->priority[i] < best_prio) {
                best_prio = g->priority[i];
                best = i;
            }
        }
    return best < 0 ? 0 : (uint64_t)best | (uint64_t)best_prio << 16;
}

static void refresh_spi_best_cpu(HvGic *g, int c) {
    if (c < 0 || c >= HV_MAX_CPUS) return;
    g->cpu[c].spi_best = spi_best_for(g, c, 1);
    g->cpu[c].spi_best0 = spi_best_for(g, c, 0);
}

static void refresh_spi_bests(HvGic *g) {
    for (int c = 0; c < ncpus(g); c++) refresh_spi_best_cpu(g, c);
}

/* The GIC lock is a small spin lock rather than a pthread mutex: the direct ICC
   fast routine in host/enter.S try-locks the same word without a C call. Critical
   sections are short and never block. The field is accessed atomically through
   the __atomic builtins and the assembly's ldaxr/stlxr/stlr. */
static void gic_lock(HvGic *g) {
    unsigned spins = 0;
    for (;;) {
        if (!__atomic_exchange_n(&g->mu, 1, __ATOMIC_ACQUIRE)) return;
        while (__atomic_load_n(&g->mu, __ATOMIC_RELAXED)) {
            if (++spins < 128) __asm__ volatile("yield" ::: "memory");
            else { sched_yield(); spins = 0; }
        }
    }
}

/* CPUs whose line this thread raised under the GIC's lock. Waking one can mean a system call (it
   may be asleep in WFI), so it happens once the lock is let go: every other CPU's acknowledge,
   EOI, IPI and timer change waited behind it before, and the iPad sent tens of thousands of IPIs
   a second. Every way in that can raise a line unlocks through gic_unlock. */
static _Thread_local uint32_t wake_after_unlock;

static void gic_unlock(HvGic *g) {
    uint32_t w = wake_after_unlock;
    wake_after_unlock = 0;
    __atomic_store_n(&g->mu, 0, __ATOMIC_RELEASE);
    for (; w; w &= w - 1) hv_cpu_wake(g->m->cpus[__builtin_ctz(w)]);
}

static void update_cpu_line(HvGic *g, int c) {
    int i = hppi(g, c, 1);
    int grp = i != SPURIOUS ? group_of(g, c, i) : -1;
    int irq = grp == 1, fiq = grp == 0;
    HvPerCpu *p = &g->m->percpu[c];
    int raised = (irq && !p->irq_line) || (fiq && !p->fiq_line);
    p->irq_line = irq;
    p->fiq_line = fiq;
    if (raised && g->m->cpus[c] && g->m->ncpus > 1) wake_after_unlock |= 1u << c; /* it may be asleep in WFI, or running */
}

static void update_all_lines(HvGic *g) {
    refresh_spi_bests(g);
    for (int c = 0; c < ncpus(g); c++) update_cpu_line(g, c);
}

static void hv_gicv3_set_irq_body(HvGic *g, int intid, int level) {
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return;
    level = level != 0;
    if (g->level[intid] == level) return; /* nothing changed: skip the rescan */
    if (g->edge[intid] && level) g->latch[intid] = 1;
    g->level[intid] = (uint8_t)level;
    /* An SPI reaches only the CPU it routes to: the others' lines and best-SPI caches cannot change. */
    int c = target_of(g, intid);
    refresh_spi_best_cpu(g, c);
    update_cpu_line(g, c);
}

static void hv_gicv3_set_ppi_body(HvGic *g, int c, int intid, int level) {
    if (intid < 16 || intid >= 32 || c >= HV_MAX_CPUS) return;
    HvGicCpu *k = &g->cpu[c];
    level = level != 0;
    uint32_t lv = __atomic_load_n(&k->level, __ATOMIC_RELAXED);
    if (((lv >> intid) & 1) == (uint32_t)level) return; /* the timer re-asserts every tick */
    if (((k->edge >> intid) & 1) && level) k->latch |= bit32(intid);
    if (level) lv |= bit32(intid);
    else lv &= ~bit32(intid);
    __atomic_store_n(&k->level, lv, __ATOMIC_RELEASE);
    /* A private interrupt reaches only its own CPU: the others' lines cannot change. xnu's idle path moves
       its timer line up and down hundreds of thousands of times a second under load, each time under the
       lock every CPU's acknowledge, EOI and IPI share. */
    update_cpu_line(g, c);
}

static void hv_gicv3_pend_body(HvGic *g, int intid) {
    if (intid < 32 || intid >= HV_GIC_NUM_IRQS) return;
    g->latch[intid] = 1;
    int c = target_of(g, intid);
    refresh_spi_best_cpu(g, c);
    update_cpu_line(g, c);
}

/* ---- the CPU interface ---- */

static uint64_t acknowledge(HvGic *g, int c, int grp) {
    int i = hppi(g, c, 1);
    if (i == SPURIOUS || group_of(g, c, i) != grp) return SPURIOUS;
    HvGicCpu *k = &g->cpu[c];
    uint32_t b = bit32(i);
    int prio;
    if (i < 32) {
        k->active |= b;
        k->latch &= ~b;
        prio = k->priority[i];
    } else {
        g->active[i] = 1;
        g->latch[i] = 0;
        prio = g->priority[i];
        refresh_spi_best_cpu(g, c);
    }
    if (k->depth < 32) k->stack[k->depth++] = (HvGicActive){(uint16_t)i, (uint8_t)prio, (uint8_t)grp};
    if (k->depth) k->running = (uint32_t)k->stack[k->depth - 1].prio;
    update_cpu_line(g, c); /* an acknowledged SPI was already routed to c */
    return (uint64_t)i;
}

static void end_of_interrupt(HvGic *g, int c, int intid) {
    if (intid >= HV_GIC_NUM_IRQS) return;
    HvGicCpu *k = &g->cpu[c];
    if (k->depth) k->depth--; /* priority drop: the most recent acknowledge */
    k->running = k->depth ? (uint32_t)k->stack[k->depth - 1].prio : IDLE_PRIORITY;
    int deact = !(k->icc_ctlr & 2);
    if (deact) {
        if (intid < 32) k->active &= ~bit32(intid);
        else g->active[intid] = 0;
    }
    if (intid >= 32 && deact) {
        int target = target_of(g, intid); /* the guest can reroute an active SPI */
        refresh_spi_best_cpu(g, c);
        if (target != c) refresh_spi_best_cpu(g, target);
        update_cpu_line(g, c);
        if (target != c) update_cpu_line(g, target);
        return;
    }
    update_cpu_line(g, c);
}

static uint64_t icc_read_body(HvGic *g, HvCpu *cpu, uint32_t reg) {
    int c = (int)cpu->index;
    HvGicCpu *k = &g->cpu[c];
    int h;
    switch (reg) {
    case R(3, 0, 4, 6, 0): return k->pmr;
    case R(3, 0, 12, 12, 0): return acknowledge(g, c, 1);              /* IAR1 */
    case R(3, 0, 12, 8, 0): return acknowledge(g, c, 0);               /* IAR0 */
    case R(3, 0, 12, 12, 2):                                           /* HPPIR1 */
        h = hppi(g, c, 0);
        return h != SPURIOUS && group_of(g, c, h) == 1 ? (uint64_t)h : SPURIOUS;
    case R(3, 0, 12, 8, 2):                                            /* HPPIR0 */
        h = hppi(g, c, 0);
        return h != SPURIOUS && group_of(g, c, h) == 0 ? (uint64_t)h : SPURIOUS;
    case R(3, 0, 12, 11, 3): return running_priority(g, c) == IDLE_PRIORITY ? 0xff : (uint64_t)running_priority(g, c); /* RPR */
    case R(3, 0, 12, 8, 3): return k->bpr0;
    case R(3, 0, 12, 12, 3): return k->bpr1;
    case R(3, 0, 12, 12, 4): return (uint64_t)k->icc_ctlr | 7u << 8 | 1u << 14;  /* CTLR: 8 priority bits, 16-bit IDs, SEIS 0, RSS */
    case R(3, 0, 12, 12, 5): return 7;                                 /* SRE: system registers only */
    case R(3, 0, 12, 12, 6): return k->igrpen0;
    case R(3, 0, 12, 12, 7): return k->igrpen1;
    case R(3, 0, 12, 8, 4): return (uint32_t)k->ap0r;
    case R(3, 0, 12, 9, 0): return (uint32_t)k->ap1r;
    default: return 0;                                                 /* AP*R1-3 and the rest */
    }
}

static void icc_write_body(HvGic *g, HvCpu *cpu, uint32_t reg, uint64_t v) {
    int c = (int)cpu->index;
    HvGicCpu *k = &g->cpu[c];
    switch (reg) {
    case R(3, 0, 4, 6, 0): k->pmr = (uint32_t)(v & 0xff); break;
    case R(3, 0, 12, 12, 1): case R(3, 0, 12, 8, 1): end_of_interrupt(g, c, (int)(v & 0xffffff)); return; /* EOIR1/0 */
    case R(3, 0, 12, 11, 1): {                                         /* DIR */
        int id = (int)(v & 0xffffff);
        if (id < HV_GIC_NUM_IRQS) {
            if (id < 32) k->active &= ~bit32(id);
            else {
                g->active[id] = 0;
                refresh_spi_best_cpu(g, c);
                refresh_spi_best_cpu(g, target_of(g, id));
            }
            update_cpu_line(g, id < 32 ? c : target_of(g, id));
        }
        return;
    }
    case R(3, 0, 12, 8, 3): k->bpr0 = v & 7; break;
    case R(3, 0, 12, 12, 3): k->bpr1 = v & 7; break;
    case R(3, 0, 12, 12, 4): k->icc_ctlr = (uint32_t)(v & 3); break;   /* CBPR, EOImode */
    case R(3, 0, 12, 12, 6): k->igrpen0 = v & 1; break;
    case R(3, 0, 12, 12, 7): k->igrpen1 = v & 1; break;
    case R(3, 0, 12, 8, 4): k->ap0r = (uint32_t)v; break;
    case R(3, 0, 12, 9, 0): k->ap1r = (uint32_t)v; break;
    case R(3, 0, 12, 11, 5): case R(3, 0, 12, 11, 6): case R(3, 0, 12, 11, 7): { /* SGI1R, ASGI1R, SGI0R */
        int intid = (int)(v >> 24) & 0xf;
        int irm = (int)((v >> 40) & 1);
        uint64_t aff = (v >> 16 & 0xff) | (v >> 32 & 0xff) << 8 | (v >> 48 & 0xff) << 16; /* Aff1, Aff2, Aff3 */
        uint32_t rs = (uint32_t)((v >> 44) & 0xf);
        for (int t = 0; t < ncpus(g); t++) {
            uint64_t mp = g->m->cpus[t] ? g->m->cpus[t]->mpidr & 0xffffff : (uint64_t)t;
            int hit = irm ? t != c : aff == (mp >> 8) && rs == (mp & 0xff) >> 4 && ((v >> (mp & 0xf)) & 1);
            if (hit) {
                HvGicCpu *kt = &g->cpu[t];
                kt->latch |= bit32(intid);
                /* A line already up stays up: another pending interrupt of the same group
                   cannot lower it, and its hppi scan would only find the one already in it. */
                if (!(((kt->group1 >> intid) & 1) ? g->m->percpu[t].irq_line : g->m->percpu[t].fiq_line))
                    update_cpu_line(g, t);
            }
        }
        return;
    }
    default: return;
    }
    update_cpu_line(g, c);
}

/* ---- MMIO: bitmap, byte and route registers shared by GICD and GICR ---- */

/* Registers indexed by INTID, starting at `first` for this frame, as CPU c sees them. */
static uint32_t bank_read(HvGic *g, int c, uint32_t off, int first, int count) {
    uint32_t v = 0;
    int base;
    if (off >= 0x400 && off < 0x800) { /* IPRIORITYR: one byte each */
        base = first + (int)(off - 0x400);
        for (int b = 0; b < 4; b++) {
            int i = base + b;
            if (base + b - first >= count) continue;
            uint32_t p = i < 32 ? g->cpu[c].priority[i] : g->priority[i];
            v |= p << (b * 8);
        }
        return v;
    }
    if (off >= 0xc00 && off < 0xd00) { /* ICFGR: two bits each */
        base = first + (int)(off - 0xc00) * 4;
        for (int b = 0; b < 16; b++) {
            int i = base + b;
            if (i - first >= count) continue;
            int edge = i < 32 ? (int)((g->cpu[c].edge >> i) & 1) : g->edge[i];
            if (edge) v |= 2u << (b * 2);
        }
        return v;
    }
    uint32_t reg = off & ~0x7fu, idx = (off & 0x7f) / 4;
    base = first + (int)idx * 32;
    for (int b = 0; b < 32; b++) {
        int i = base + b;
        if (i - first >= count) break;
        int bit = 0;
        if (reg == 0x080) bit = group_of(g, c, i);
        else if (reg == 0x100 || reg == 0x180) bit = i < 32 ? (int)((g->cpu[c].enabled >> i) & 1) : g->enabled[i];
        else if (reg == 0x200 || reg == 0x280) bit = pending(g, c, i);
        else if (reg == 0x300 || reg == 0x380) bit = i < 32 ? (int)((g->cpu[c].active >> i) & 1) : g->active[i];
        else if (reg == 0xd00) bit = i < 32 ? g->cpu[c].grpmod[i] : g->grpmod[i];
        v |= (uint32_t)bit << b;
    }
    return v;
}

/* mask has ones in the bytes that were written. */
static void bank_write(HvGic *g, int c, uint32_t off, uint32_t v, uint32_t mask, int first, int count, int sgi_ppi) {
    int base;
    if (off >= 0x400 && off < 0x800) {
        base = first + (int)(off - 0x400);
        for (int b = 0; b < 4; b++) {
            int i = base + b;
            if (!((mask >> (b * 8)) & 0xff) || i - first >= count) continue;
            if (i < 32) g->cpu[c].priority[i] = (uint8_t)(v >> (b * 8));
            else g->priority[i] = (uint8_t)(v >> (b * 8));
        }
        return;
    }
    if (off >= 0xc00 && off < 0xd00) {
        base = first + (int)(off - 0xc00) * 4;
        for (int b = 0; b < 16; b++) {
            int i = base + b;
            if (i - first >= count || !((mask >> (b * 2)) & 3)) continue;
            if (sgi_ppi && i < 16) continue; /* SGIs are always edge */
            int e = (int)((v >> (b * 2 + 1)) & 1);
            if (i < 32) {
                if (e) g->cpu[c].edge |= bit32(i);
                else g->cpu[c].edge &= ~bit32(i);
            } else {
                g->edge[i] = (uint8_t)e;
            }
        }
        return;
    }
    uint32_t reg = off & ~0x7fu, idx = (off & 0x7f) / 4;
    base = first + (int)idx * 32;
    HvGicCpu *k = &g->cpu[c];
    for (int b = 0; b < 32; b++) {
        int i = base + b;
        if (i - first >= count) break;
        if (!((mask >> b) & 1)) continue;
        int bit = (v >> b) & 1;
        switch (reg) {
        case 0x080:
            if (i < 32) { if (bit) k->group1 |= bit32(i); else k->group1 &= ~bit32(i); }
            else g->group[i] = (uint8_t)bit;
            break;
        case 0x100:
            if (bit) {
                if (i < 32) k->enabled |= bit32(i);
                else { g->enabled[i] = 1; g->spi_on[i / 64] |= 1ull << (i % 64); }
            }
            break;
        case 0x180:
            if (bit) {
                if (i < 32) k->enabled &= ~bit32(i);
                else { g->enabled[i] = 0; g->spi_on[i / 64] &= ~(1ull << (i % 64)); }
            }
            break;
        case 0x200:
            if (bit) { if (i < 32) k->latch |= bit32(i); else g->latch[i] = 1; }
            break;
        case 0x280:
            if (bit) { if (i < 32) k->latch &= ~bit32(i); else g->latch[i] = 0; }
            break;
        case 0x300:
            if (bit) { if (i < 32) k->active |= bit32(i); else g->active[i] = 1; }
            break;
        case 0x380:
            if (bit) { if (i < 32) k->active &= ~bit32(i); else g->active[i] = 0; }
            break;
        case 0xd00:
            if (i < 32) k->grpmod[i] = (uint8_t)bit;
            else g->grpmod[i] = (uint8_t)bit;
            break;
        default: break;
        }
    }
}

static uint32_t size_mask(uint64_t off, unsigned size) {
    uint32_t m = size >= 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
    return m << ((off & 3) * 8);
}

/* Registers for INTIDs 0-31. In the distributor they are reserved (ARE is set);
   the redistributor's SGI frame has only these. */
static int bank0(uint32_t a) {
    if (a >= 0x400 && a < 0x800) return a < 0x420;
    if (a >= 0xc00 && a < 0xd00) return a < 0xc08;
    return (a & 0x7f) < 4;
}

static uint64_t dist_read_body(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    if (off >= 0x6100 && off < 0x6000 + 8 * HV_GIC_NUM_IRQS) { /* IROUTER<n>, n >= 32 */
        uint64_t v = g->route[(off - 0x6000) / 8];
        return size == 8 ? v : (uint32_t)(v >> ((off & 4) * 8));
    }
    uint32_t word, a = (uint32_t)off & ~3u;
    switch (a) {
    case 0x0000: word = g->ctlr | GICD_CTLR_ARE | GICD_CTLR_DS; break;
    case 0x0004: word = (HV_GIC_NUM_IRQS / 32 - 1) | 15u << 19; break; /* ITLinesNumber, 16 ID bits */
    case 0x0008: word = 0x0300043b; break;                             /* IIDR: Arm, GICv3 */
    case 0xffe8: word = 0x3b; break;                                   /* PIDR2: ArchRev 3 */
    default:
        word = a >= 0x80 && a < 0x1000 && !bank0(a) ? bank_read(g, 0, a, 0, HV_GIC_NUM_IRQS) : 0;
        break;
    }
    return (word >> ((off & 3) * 8)) & (size >= 4 ? 0xffffffffu : (1u << (size * 8)) - 1);
}

static void dist_write_body(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    if (off >= 0x6100 && off < 0x6000 + 8 * HV_GIC_NUM_IRQS) {
        int id = (int)((off - 0x6000) / 8);
        uint64_t *r = &g->route[id];
        int old = target_of(g, id);
        if (size == 8) *r = v;
        else if (off & 4) *r = (*r & 0xffffffffull) | v << 32;
        else *r = (*r & ~0xffffffffull) | (uint32_t)v;
        int target = target_of(g, id);
        if (old != target) {
            refresh_spi_best_cpu(g, old);
            refresh_spi_best_cpu(g, target);
            update_cpu_line(g, old);
            update_cpu_line(g, target);
        }
        return;
    }
    uint32_t a = (uint32_t)off & ~3u, mask = size_mask(off, size);
    uint32_t word = (uint32_t)(v << ((off & 3) * 8));
    if (a == 0) {
        g->ctlr = (g->ctlr & ~mask) | (word & mask & (GICD_CTLR_EN_GRP0 | GICD_CTLR_EN_GRP1));
    } else if (a >= 0x80 && a < 0x1000) {
        if (!bank0(a)) bank_write(g, 0, a, word, mask, 0, HV_GIC_NUM_IRQS, 0);
    }
    update_all_lines(g);
}

/* One redistributor per CPU, 128 KB apart: RD_base at 0, SGI_base at 0x10000. */
static uint64_t redist_read_body(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    uint64_t v = 0;
    int c = (int)(off >> 17);
    off &= 0x1ffff;
    if (c >= ncpus(g)) return 0;
    if (off < 0x10000) {
        uint64_t mp = g->m->cpus[c] ? g->m->cpus[c]->mpidr : (uint64_t)c;
        switch (off & ~7ull) {
        case 0x0000: v = (uint64_t)0x0300043b << 32; break;            /* CTLR 0, IIDR */
        case 0x0008: /* TYPER: affinity, processor number, Last on the final frame */
            v = (mp & 0xffffff) << 32 | (uint64_t)c << 8 | (c == ncpus(g) - 1 ? 1u << 4 : 0);
            break;
        case 0x0010: v = (uint64_t)g->cpu[c].waker << 32; break;        /* STATUSR, WAKER */
        case 0xffe8: v = 0x3b; break;
        default: break;
        }
        v >>= (off & 7) * 8;
    } else {
        uint32_t a = (uint32_t)(off - 0x10000) & ~3u;
        if (a >= 0x80 && a < 0x1000 && bank0(a))
            v = bank_read(g, c, a, 0, 32) >> ((off & 3) * 8);
    }
    return size == 8 ? v : v & ((1ull << (size * 8)) - 1);
}

static void redist_write_body(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    int c = (int)(off >> 17);
    off &= 0x1ffff;
    if (c >= ncpus(g)) return;
    if (off < 0x10000) {
        if ((off & ~3ull) == 0x14) {
            /* WAKER: clearing ProcessorSleep wakes it; ChildrenAsleep follows at once. */
            uint32_t sleep = (v >> (8 * (off & 3))) & 2;
            g->cpu[c].waker = sleep ? 6 : 0;
        }
        return;
    }
    uint32_t a = (uint32_t)(off - 0x10000) & ~3u, mask = size_mask(off, size);
    uint32_t word = (uint32_t)(v << ((off & 3) * 8));
    if (a >= 0x80 && a < 0x1000 && bank0(a)) bank_write(g, c, a, word, mask, 0, 32, 1);
    update_cpu_line(g, c);
}

/* Every way in takes the GIC's own lock.
   Devices call in holding the device lock; the CPUs' ICC registers and timers do not need it. */
void hv_gicv3_update(HvGic *g) {
    gic_lock(g);
    update_all_lines(g);
    gic_unlock(g);
}

void hv_gicv3_set_irq(HvGic *g, int intid, int level) {
    gic_lock(g);
    hv_gicv3_set_irq_body(g, intid, level);
    gic_unlock(g);
}

void hv_gicv3_set_ppi(HvGic *g, int c, int intid, int level) {
    /* The timer re-asserts its level at every tick, and only CPU c sets its own
       PPIs: an unchanged level needs no lock (the GIC's is shared by all). */
    if (intid >= 16 && intid < 32 && c < HV_MAX_CPUS &&
        (int)((__atomic_load_n(&g->cpu[c].level, __ATOMIC_RELAXED) >> intid) & 1) == (level != 0))
        return;
    gic_lock(g);
    hv_gicv3_set_ppi_body(g, c, intid, level);
    gic_unlock(g);
}

void hv_gicv3_pend(HvGic *g, int intid) {
    gic_lock(g);
    hv_gicv3_pend_body(g, intid);
    gic_unlock(g);
}

static uint64_t icc_read(HvMachine *m, HvCpu *cpu, uint32_t reg) {
    /* Nothing is asserted for this CPU, so IAR1/IAR0 can only read spurious -- and xnu reads IAR once more after
       every handler. The line is set under the GIC lock by whoever raises or clears an interrupt, so a stale 0 only
       costs this read: the line stays asserted and the interrupt is taken again. */
    if (reg == R(3, 0, 12, 12, 0) &&
        (!cpu->pc_state || !__atomic_load_n(&cpu->pc_state->irq_line, __ATOMIC_RELAXED)))
        return SPURIOUS; /* IAR1: Group 1 is the IRQ line */
    if (reg == R(3, 0, 12, 8, 0) &&
        (!cpu->pc_state || !__atomic_load_n(&cpu->pc_state->fiq_line, __ATOMIC_RELAXED)))
        return SPURIOUS; /* IAR0: Group 0 is the FIQ line */
    HvGic *g = m->gic;
    gic_lock(g);
    uint64_t v_ = icc_read_body(g, cpu, reg);
    gic_unlock(g);
    return v_;
}

static void icc_write(HvMachine *m, HvCpu *cpu, uint32_t reg, uint64_t v) {
    /* A spurious EOI (1023) touches nothing: xnu writes one whenever a handler found no interrupt. */
    if ((reg == R(3, 0, 12, 12, 1) || reg == R(3, 0, 12, 8, 1)) && (v & 0xffffff) >= HV_GIC_NUM_IRQS) return;
    HvGic *g = m->gic;
    gic_lock(g);
    icc_write_body(g, cpu, reg, v);
    gic_unlock(g);
}

static uint64_t dist_read(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    gic_lock(g);
    uint64_t v_ = dist_read_body(opaque, off, size);
    gic_unlock(g);
    return v_;
}

static void dist_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    gic_lock(g);
    dist_write_body(opaque, off, v, size);
    gic_unlock(g);
}

static uint64_t redist_read(void *opaque, uint64_t off, unsigned size) {
    HvGic *g = opaque;
    gic_lock(g);
    uint64_t v_ = redist_read_body(opaque, off, size);
    gic_unlock(g);
    return v_;
}

static void redist_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvGic *g = opaque;
    gic_lock(g);
    redist_write_body(opaque, off, v, size);
    gic_unlock(g);
}

HvGic *hv_gicv3_create(HvMachine *m, uint64_t dist_pa, uint64_t redist_pa) {
    HvGic *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->m = m;
    g->cpus = m->cpus;
    g->percpu = m->percpu;
    g->ncpus = &m->ncpus;
    for (int c = 0; c < HV_MAX_CPUS; c++) {
        g->cpu[c].waker = 6; /* ProcessorSleep and ChildrenAsleep until the guest wakes it */
        g->cpu[c].edge = 0xffffu; /* SGIs are always edge */
        g->cpu[c].running = IDLE_PRIORITY;
        m->percpu[c].gic_ptr = (uint64_t)(uintptr_t)g;
        m->percpu[c].gic_cpu_idx = (uint64_t)c;
        m->percpu[c].gic_fast_fn = (uint64_t)(uintptr_t)hv_gic_fast_entry;
        if (m->cpus[c]) {
            m->cpus[c]->gic_ptr = (uint64_t)(uintptr_t)g;
            m->cpus[c]->gic_cpu_idx = (uint64_t)c;
            m->cpus[c]->gic_fast_fn = (uint64_t)(uintptr_t)hv_gic_fast_entry;
        }
    }
    m->gic = g;
    m->icc_read = icc_read;
    m->icc_write = icc_write;
    hv_machine_add_mmio(m, dist_pa, 0x10000, g, dist_read, dist_write, "gicv3-dist");
    m->mmio[m->nmmio - 1].self_locked = 1;
    hv_machine_add_mmio(m, redist_pa, 0x400000, g, redist_read, redist_write, "gicv3-redist");
    m->mmio[m->nmmio - 1].self_locked = 1;
    return g;
}

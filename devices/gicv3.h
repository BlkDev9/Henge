#ifndef HENGEVM_GICV3_H
#define HENGEVM_GICV3_H

#include <stdint.h>

#include "machine.h"

/* GICv3 with one security state (DS=1), no LPIs or ITS: the distributor, one
   redistributor per CPU, and each CPU's ICC_* system registers. INTIDs 0-15
   are SGIs, 16-31 PPIs (both banked per CPU), 32 and up SPIs. */
#define HV_GIC_NUM_IRQS (256 + 32) /* vmapple: 256 SPIs */

typedef struct HvGicActive {
    uint16_t intid;
    uint8_t prio, group;
} HvGicActive;

/* One CPU's redistributor (its SGIs and PPIs) and CPU interface. The private
   interrupt state is bitmask-per-field; each bit is one INTID 0..31. */
typedef struct HvGicCpu {
    uint32_t enabled;            /* 0x00: enabled */
    uint32_t active;             /* 0x04: active */
    uint32_t latch;              /* 0x08: edge or software pending */
    uint32_t level;              /* 0x0c: input line high */
    uint32_t edge;               /* 0x10: edge-triggered (SGI always) */
    uint32_t group1;             /* 0x14: group 1 (else group 0) */
    uint32_t pmr;                /* 0x18: ICC_PMR_EL1 low 8 bits */
    uint32_t icc_ctlr;           /* 0x1c: ICC_CTLR_EL1 (EOImode is bit 1) */
    uint32_t running;            /* 0x20: running priority (0x100 idle) */
    uint32_t depth;              /* 0x24: active priority stack depth */
    uint8_t priority[32];        /* 0x28: per-INTID priority */
    uint64_t spi_best;           /* 0x48: (priority << 16) | INTID of the best pending group-1 SPI, 0 none */
    uint64_t spi_best0;          /* 0x50: the same for group 0 */
    HvGicActive stack[32];       /* 0x58: acknowledged, not yet priority-dropped */
    uint8_t grpmod[32];          /* 0xd8: GICR_GRPMODR0, MMIO only */
    uint32_t waker;              /* 0xf8: GICR_WAKER */
    uint32_t pad0;
    uint64_t bpr0, bpr1;         /* 0x100, 0x108 */
    uint64_t igrpen0, igrpen1;   /* 0x110, 0x118 */
    uint64_t sre, ap0r, ap1r;    /* 0x120, 0x128, 0x130 */
    uint64_t pad_end;            /* to 0x140 */
} HvGicCpu;

typedef struct HvGic {
    /* Fields before ctlr are runtime only and not part of a snapshot. */
    uint32_t mu;                 /* 0x00: the GIC lock (atomic; see gicv3.c) */
    uint32_t pad0;
    HvMachine *m;                /* 0x08 */
    HvCpu **cpus;                /* 0x10: &m->cpus[0] */
    HvPerCpu *percpu;            /* 0x18: &m->percpu[0] */
    int *ncpus;                  /* 0x20: &m->ncpus */
    uint32_t ctlr;               /* 0x28: GICD_CTLR (snapshot starts here) */
    uint32_t pad1;
    HvGicCpu cpu[HV_MAX_CPUS];   /* 0x30 */
    /* SPIs (INTIDs 32 and up; entries below 32 are unused: see HvGicCpu) */
    uint8_t group[HV_GIC_NUM_IRQS];
    uint8_t grpmod[HV_GIC_NUM_IRQS];
    uint8_t enabled[HV_GIC_NUM_IRQS];
    uint8_t latch[HV_GIC_NUM_IRQS];  /* edge or software pending */
    uint8_t level[HV_GIC_NUM_IRQS];  /* input line */
    uint8_t active[HV_GIC_NUM_IRQS];
    uint8_t priority[HV_GIC_NUM_IRQS];
    uint8_t edge[HV_GIC_NUM_IRQS];   /* ICFGR: 1 = edge-triggered */
    uint64_t route[HV_GIC_NUM_IRQS];
    uint64_t spi_on[(HV_GIC_NUM_IRQS + 63) / 64]; /* SPIs that may be enabled (a superset: hppi checks each) */
} HvGic;

HvGic *hv_gicv3_create(HvMachine *m, uint64_t dist_pa, uint64_t redist_pa);
/* Drive an SPI's input line (32+). */
void hv_gicv3_set_irq(HvGic *g, int intid, int level);
/* Drive one CPU's PPI (16-31). */
void hv_gicv3_set_ppi(HvGic *g, int cpu, int intid, int level);
/* Make an SPI pending, as an MSI write does. */
void hv_gicv3_pend(HvGic *g, int intid);
/* Recompute every CPU's IRQ and FIQ inputs (waking any that just got one). */
void hv_gicv3_update(HvGic *g);

/* The direct ICC fast routine in host/enter.S (private IAR1/EOIR1 without the C helper). */
void hv_gic_fast_entry(void);

#endif

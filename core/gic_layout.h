#ifndef HENGEVM_GIC_LAYOUT_H
#define HENGEVM_GIC_LAYOUT_H

/* Fixed offsets of the HvGic/HvGicCpu fast-path state and HvCpu fields, shared
   with the direct ICC fast routine in host/enter.S. gicv3.c asserts every one
   against the C structs, so a layout change fails to compile until updated here. */

/* HvGic */
#define GIC_LOCK_OFF        0x00  /* _Atomic uint32_t mu */
#define GIC_M_OFF           0x08  /* HvMachine *m */
#define GIC_CPUS_OFF        0x10  /* HvCpu **cpus */
#define GIC_PERCU_OFF       0x18  /* HvPerCpu *percpu */
#define GIC_NCPUS_OFF       0x20  /* int *ncpus */
#define GIC_CTLR_OFF        0x28  /* uint32_t ctlr */
#define GIC_CPU_OFF         0x30  /* HvGicCpu cpu[HV_MAX_CPUS] */
#define GIC_CPU_SIZE        0x140

/* HvGicCpu */
#define GCF_ENABLED         0x00
#define GCF_ACTIVE          0x04
#define GCF_LATCH           0x08
#define GCF_LEVEL           0x0c
#define GCF_EDGE            0x10
#define GCF_GROUP1          0x14
#define GCF_PMR             0x18
#define GCF_ICC_CTLR        0x1c
#define GCF_RUNNING         0x20
#define GCF_DEPTH           0x24
#define GCF_PRIORITY        0x28
#define GCF_SPI_BEST        0x48
#define GCF_SPI_BEST0       0x50
#define GCF_STACK           0x58  /* HvGicActive stack[32], 4 bytes each */
#define GCF_GRPMOD          0xd8
#define GCF_WAKER           0xf8
#define GCF_BPR0            0x100
#define GCF_BPR1            0x108
#define GCF_IGRPEN0         0x110
#define GCF_IGRPEN1         0x118
#define GCF_SRE             0x120
#define GCF_AP0R            0x128
#define GCF_AP1R            0x130
#define GCF_SIZE            0x140

/* HvCpu fields the fast routine reads. */
#define CPU_GIC_PTR         0x5e8
#define CPU_GIC_CPU_IDX     0x5f0
#define CPU_GIC_FAST_FN     0x5f8
#define CPU_LINES_PTR       0x418
#define CPU_EXIT_REQ        0x3c0
#define CPU_DAIF            0x390
#define CPU_SPILL0          0x118
#define CPU_SPILL2          0x128
#define CPU_X8_OFF          0x40
#define CPU_X13_OFF         0x68
#define CPU_X14_OFF         0x70
#define CPU_X29_OFF         0xe8
#define CPU_X30_OFF         0xf0

/* Direct ICC fast-routine operations (x6 on entry, x7 argument). */
#define HV_GIC_OP_IAR1      1
#define HV_GIC_OP_EOIR1     2

#endif

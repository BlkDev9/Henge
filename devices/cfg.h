#ifndef HENGEVM_CFG_H
#define HENGEVM_CFG_H

#include <stdint.h>

#include "machine.h"

/* The vmapple configuration region: 64 KB of RAM the boot ROM reads, laid
   out as QEMU's hw/vmapple/cfg.c describes it. */
typedef struct HvCfgParams {
    uint32_t nr_cpus;
    int omit_sound_device;
    uint64_t ecid;
    uint64_t ram_size;
    uint32_t run_installer1, run_installer2;
    uint32_t rnd;
    uint8_t mac_en0[6], mac_en1[6], mac_wifi0[6], mac_bt0[6];
    /* NULL or empty serial: derived from the ECID (devices/serial.c), not QEMU's "1234". model
       and soc_name fall back to QEMU's defaults. */
    const char *serial, *model, *soc_name;
    uint64_t seed;  /* nonzero: `rnd` gives a reproducible sequence (for debugging) */
    /* nonzero: CPUs 0..perf_cpus-1 are the performance cluster (Aff1 0), the rest the efficiency
       cluster (Aff1 1). 0 leaves every CPU in one cluster, as the guest always saw it. */
    uint32_t perf_cpus;
} HvCfgParams;

/* The MPIDR affinity (and device-tree reg) a vCPU reports: Aff0 stays the CPU index, so firmware
   and every flat tree see the same CPU number, and a split's efficiency CPUs add Aff1 = 1. */
static inline uint32_t hv_cpu_affinity(uint32_t i, uint32_t perf_cpus) {
    return perf_cpus && i >= perf_cpus ? (0x100u | i) : i;
}

/* Returns the host copy of the region (64 KB). */
uint8_t *hv_cfg_create(HvMachine *m, uint64_t pa, const HvCfgParams *p);

#endif

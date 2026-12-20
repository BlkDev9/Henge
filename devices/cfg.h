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
       and soc_name fall back to QEMU's defaults. model_number is the "Mod#" syscfg slot the
       firmware resolves the tree's model-number from: the part number System Information shows.
       NULL: QEMU's "D/A" placeholder, as before. */
    const char *serial, *model, *soc_name, *model_number;
    uint64_t seed;  /* nonzero: `rnd` gives a reproducible sequence (for debugging) */
    /* The file to back guest RAM with when it is asked for (host/vm.c derives it from
       the disk's path). Empty and no HV_RAM_FILE: RAM stays anonymous. */
    const char *ram_file;
} HvCfgParams;

/* Returns the host copy of the region (64 KB). */
uint8_t *hv_cfg_create(HvMachine *m, uint64_t pa, const HvCfgParams *p);

#endif

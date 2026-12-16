#ifndef HENGEVM_VTDEC_H
#define HENGEVM_VTDEC_H

#include <stdint.h>

#include "pcie.h"
#include "virtio.h"

/* VideoToolbox's paravirtual path: the device macOS's AppleVideoToolboxParavirtualization.kext
   binds to (PCI 106b:1a03). Where the guest's VideoToolbox finds the service that kext
   publishes, it sends its decode sessions to the host instead of decoding in software — the
   software decode that keeps macOS 27's full-screen backgrounds on the CPU forever. The messages
   are the `vtpv` protocol of reims-vgpu's `reims-vgpu-video` (its `paravirt` module):
   `VideoToolboxParavirtualizationSupport.framework` hands them to the kext, which carries them
   over a virtio device of Apple's. That transport (its queues, device config and how a message
   sits in a queue) is not documented yet.

   HV_VTDEC (Engine settings, off): creates this device as a probe, a virtio device with Apple's
   PCI ID. Its driver is Apple's own, so it says what the transport is: HV_VTDEC_LOG logs every
   device config read and write, every queue notification and the first bytes of each element
   offered, which the probe completes with no bytes written. HV_VTDEC_QUEUES (1-4, default 2)
   sets how many queues the device offers, HV_VTDEC_FEATURES (default 0) the virtio feature bits
   it offers, and HV_VTDEC_CONFIG ("offset=value,...") its device config words. The host's
   hardware decoder is devices/vtdec_decode.c (tests/test_vtdec.c). */

typedef struct HvVtdec {
    HvVirtio vio;
    int log;
    uint32_t reads, writes, notifies, logged;
} HvVtdec;

/* The device on bus, when HV_VTDEC is on (the knob is read: hv_knob[HV_K_VTDEC]); NULL when
   the bus is full or memory ran out. */
HvVtdec *hv_vtdec_create(HvMachine *m, HvPcie *bus);
void hv_vtdec_destroy(HvVtdec *d);

#endif

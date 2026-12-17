#ifndef HENGEVM_VTDEC_H
#define HENGEVM_VTDEC_H

#include <stdint.h>

#include "pcie.h"
#include "virtio.h"

/* VideoToolbox's paravirtual path: the device macOS's AppleVideoToolboxParavirtualization.kext
   binds to (PCI 106b:1a03). Where the guest's VideoToolbox finds the service that kext publishes,
   it sends its decode sessions to the host instead of decoding in software — the software decode
   that keeps macOS 27's full-screen backgrounds on the CPU forever. The messages are the `vtpv`
   protocol of reims-vgpu's `reims-vgpu-video` (its `paravirt` module, devices/vtdec_wire.h); the
   transport is Apple's own, read off the probe's log:

   Queue 0 carries the requests: one element per message, its readable segments the message bytes,
   and one writable segment of 4 bytes, the synchronous status the driver's send returns. The
   replies go back as messages of their own, which the host writes into receive buffers the guest
   offers on queue 1 (each about 16 KiB) without kicking — the host reads that queue whenever it
   has something to send, as Apple's does. A reply a receive buffer does not take yet waits (a
   request's element is answered at once, so the guest's send never stalls on it). The first
   milestone answers the lists and refuses every create, so the guest sees the truth (no decoders
   here yet) and stops its create-destroy retry storm; the sessions (devices/vtdec_decode.c) come
   next.

   HV_VTDEC (Engine settings, off) creates the device: a virtio device with Apple's PCI ID.
   HV_VTDEC_LOG logs every device config read and write, every queue notification, each element
   offered and every answer, the first 1000 lines. HV_VTDEC_PROBE=1 makes it a probe again: it
   logs what arrives and answers nothing. HV_VTDEC_QUEUES (1-4, default 2) sets how many queues
   the device offers, HV_VTDEC_FEATURES (default 0) the virtio feature bits it offers, and
   HV_VTDEC_CONFIG ("offset=value,...") its device config words.    HV_VTDEC_LE writes the 4-byte status slot little-endian (the protocol's other integers are big-endian; the log says whether
   the guest took the answer). HV_VTDEC_LIST makes decs and dcap name the decoders the host
   decodes, though their sessions do not open yet; it is on by default (HV_VTDEC_LIST=0 turns it off). The host's hardware decoder is
   devices/vtdec_decode.c (tests/test_vtdec.c). */

typedef struct HvVtdec {
    HvVirtio vio;
    int log;
    uint32_t reads, writes, notifies, logged;
    int probe;     /* HV_VTDEC_PROBE: log what arrives, answer nothing (the first device) */
    int status_le; /* HV_VTDEC_LE: the 4-byte status slot little-endian, not big-endian */
    int advertise; /* HV_VTDEC_LIST: decs and dcap name the decoders the host decodes */
    uint8_t *pend; /* a reply waiting for a receive buffer of queue 1 */
    uint64_t next_req_id; /* counter for host-initiated requests */
    uint32_t pend_len, pend_cap;
    int said_rx; /* the no-receive-buffers line said once */
         uint64_t answered, refused, replies, delivered;
     /* host decoder engine, one for both codecs (devices/vtdec_decode.c) */
     void *decode; /* HvVtdecDecode *, kept as void * so the header needs no include */
     /* sessions the guest has opened, by 16-byte UUID */
#define HV_VTDEC_MAX_SESSIONS 64
     struct { int used; uint8_t uuid[16]; int codec; int started; uint32_t width, height;
              int pending; /* 0 idle, 1 awaiting Dbuf reply */ uint32_t req_id;
              uint8_t buf_uuid[16]; int has_buf; uint8_t *sbf; uint32_t sbf_len;
              int64_t frame_id; uint32_t info_flags; int async; uint32_t surface;
              /* lent surface memory from the Dbuf reply's writable segments */
#define HV_VTDEC_MAX_SURF 8
              uint64_t surf_pa[HV_VTDEC_MAX_SURF]; uint32_t surf_len[HV_VTDEC_MAX_SURF]; int nsurf; } sessions[HV_VTDEC_MAX_SESSIONS];
 } HvVtdec;

/* The device on bus, when HV_VTDEC is on (the knob is read: hv_knob[HV_K_VTDEC]); NULL when
   the bus is full or memory ran out. */
HvVtdec *hv_vtdec_create(HvMachine *m, HvPcie *bus);
void hv_vtdec_destroy(HvVtdec *d);
/* send a host-initiated message to the guest on queue 1; returns 1 if sent now */
int hv_vtdec_send(HvVtdec *d, const uint8_t *msg, uint32_t len);

#endif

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
   has something to send, as Apple's does. A reply waits in the outbox while the guest has offered
   no receive buffer (a request's element is answered at once, so the guest's send never stalls on
   it). A message that lends the guest's surface (a `Dbuf` answer, a `dtil`) names it in the
   leading 48-byte `subs` atom before the header: up to five big-endian u64 IOSurface IDs, the
   first nonzero one the picture's. That ID is the PVG mapper's mapping id (the guest's Metal
   driver maps its IOSurfaces under their IOSurface IDs, devices/pvg_metal.m), so the host reads
   the surface's guest pages and layout from the mapper's descriptor (devices/pvg_lite.c,
   devices/vtdec.c) and writes the decoded picture into those pages before the status goes
   back. The element's 4-byte slot is the status; where a message lends no surface the mapper
   has (or with the device off), the picture is written into the element's writable segments
   past the slot when it has any. The decoded picture is in `x420` (10-bit two-plane 4:2:0,
   video range), and is converted when the guest's IOSurface has another format (the still
   wallpaper's tiles are `444f`, 8-bit two-plane 4:4:4 full range).

   HV_VTDEC (Engine settings, on) creates the device: a virtio device with Apple's PCI ID. While it
   runs, the guest's VideoToolbox decodes through it: a create of a codec the host's hardware decoder
   takes opens a session, its format description is accepted, each frame is decoded with the host's
   hardware decoder (devices/vtdec_decode.c), written into the guest's surface the frame's buffer
   was lent in and emitted (`Demt`), and a frame that fails (or a create of a codec the host has no
   hardware decoder for, refused in its `,err`) fails (`Demt` with kVTVideoDecoderBadDataErr) with
   its buffer given back (`Dfub`). Only with the device off does the guest keep its software path.

   HV_VTDEC_LOG logs every device config read and write, every queue notification, each message
   offered with its parameters, each answer and each reply's delivery, the first 1000 lines.
   HV_VTDEC_TRACE logs all of that uncapped, with every parameter's payload as bytes and every
   queue's state at each kick: the run that says how a reply reaches the guest. HV_VTDEC_PROBE=1
   makes it a probe again: it logs what arrives and answers nothing. Those switches (and HV_VTDEC_LE)
   are on when set and not "0": the engine settings write every switch to the environment, the off
   ones too, as "0". HV_VTDEC_QUEUES (1-4, default 2) sets how many queues the device offers,
   HV_VTDEC_FEATURES (default 0) the virtio feature bits it offers, and HV_VTDEC_CONFIG
   ("offset=value,...") its device config words. HV_VTDEC_LE writes the 4-byte status slot
   little-endian (the protocol's other integers are big-endian; the log says whether the guest took the
   answer). HV_VTDEC_LIST makes decs and dcap name the decoders the host decodes; it is on by default
   (HV_VTDEC_LIST=0 turns it off). The host's hardware decoder is devices/vtdec_decode.c
   (tests/test_vtdec.c). */

/* Sessions the guest has opened, by 16-byte UUID. */
#define HV_VTDEC_MAX_SESSIONS 64
typedef struct HvVtdecSession {
    int used;
    uint8_t uuid[16];
    int codec;    /* HV_VTDEC_H264 or HV_VTDEC_HEVC */
    int started;  /* a format description was accepted */
    uint32_t width, height;
    int pending;  /* 1: waiting for the guest's reply to our Dbuf */
    uint32_t req_id;
    uint8_t buf_uuid[16];
    int has_buf;
    int64_t frame_id;
    uint32_t info_flags;
    uint8_t *fd;  /* the format description a `dsta` carried (`=fds`), for the log and a reopen */
    uint32_t fd_len;
    uint8_t *sbf; /* the sample buffer a `dfrm` carried (`=sbf`), kept for its decode */
    uint32_t sbf_len;
    /* Frames that came while the one before still waited for its buffer: the guest's
       VideoToolbox keeps several decodes in flight (each `dfrm` is answered at once), so each
       waits here, in the session's order, with its sample buffer, frame and info flags, until
       the buffer request before it is answered. The queue grows with the frames that come, up
       to HV_VTDEC_LATER_BYTES of sample buffers: a frame dropped here is a frame the hardware
       decoder never saw, and every frame after it that references it then fails
       (kVTVideoDecoderMalfunctionErr, -12909: the 0.3.5 (101) log of 2026-12-22 dropped 775 of
       856 frames on a queue of 8 and failed the 67 that followed). A sample buffer is
       kilobytes, not a picture, so the room is there. Past it the newest frame fails at once
       (`Demt` with kVTVideoDecoderBadDataErr, no buffer), so the guest's decode returns rather
       than wait for a buffer the host cannot ask for yet, and a session cannot hold the
       guest's whole stream. */
#define HV_VTDEC_LATER_BYTES (32u << 20)
    struct {
        uint8_t *sbf;
        uint32_t sbf_len;
        int64_t frame_id;
        uint32_t info_flags;
        uint8_t reply_buf[128]; /* a synchronous frame's answer held behind the frame */
        uint32_t reply_len;     /* 0: answered immediately */
    } *later;
    int nlater, later_cap;
    size_t later_bytes;
    /* How long a `Dbuf` waits for the guest's answer (the reference host's BUFFER_REPLY_WAIT,
       reims-vgpu's paravirt decoder): past it the frame fails (`Demt` with kVTParameterErr, no
       buffer) rather than wait for an answer that may never come, and an answer that arrives
       then is a buffer no frame takes: named unused (`Dfub`), its surface let go of. */
#define HV_VTDEC_DBUF_WAIT_MS 1100u
    /* A synchronous frame's answer, held back: a frame sent without
       kVTDecodeFrame_EnableAsynchronousDecompression is answered only once it is emitted (the
       reference host's order), so the guest's VideoToolbox sees the decoded frame before its
       decode call returns. Built at the `dfrm`, sent after the frame's `Demt` (or its failure);
       an asynchronous frame is answered at once, its callback coming with the emit. */
    uint8_t reply_buf[128];
    uint32_t reply_len; /* 0: no answer held back */
    /* The surface the frame in flight lent (its `subs` atom's IOSurface ID): let go of with
       `rels` once the frame's `Demt` is out, as the reference host releases every surface it
       borrowed after emitting the frame. The guest's kext holds each surface it lends until
       the host lets go of it, so one never released is one the guest's buffer pool never sees
       again. */
    uint64_t lent;
    /* Monotonic ms when the `Dbuf` went out, for HV_VTDEC_DBUF_WAIT_MS. */
    uint64_t dbuf_at;
    /* The tile session a `dsts` opened (the still wallpaper's HEIC grid goes through this
       path): the format description it took, and its size, to decode `dtil`'s samples. */
    int tiles;
    uint8_t *tiles_fd;
    uint32_t tiles_fd_len;
} HvVtdecSession;

/* The guest's surface a message lends (the first nonzero IOSurface ID of its `subs` atom),
   as the PVG mapper describes it: its format, size, allocation and planes. `plane` is in
   pixels/samples across and from the surface's first pixel (after `first` bytes in the mapped
   surface). The ops resolve the mapper's page list into `pages` (the guest's 16 KB pages) and
   write rows into them (devices/vtdec.c's hv_vtdec_set_pvg, devices/vtdec_wire.c's
   hv_vtdec_write_lent). */
typedef struct HvVtdecSurfacePlane {
    uint64_t offset; /* bytes from the surface's first pixel (after `first`) */
    uint64_t row;    /* bytes from one row to the next */
    uint32_t width, height;
} HvVtdecSurfacePlane;

typedef struct HvVtdecSurface {
    uint32_t fourcc; /* the IOSurface's pixel format */
    uint32_t width, height;
    uint32_t planes; /* planes `plane` holds: 0, 1 or 2 */
    uint64_t first;  /* bytes from the mapped surface's first byte to its pixels */
    uint64_t length; /* bytes the mapper's pages cover (a multiple of 16 KB) */
    uint64_t npages; /* length >> 14 */
    uint32_t page_list; /* the mapper descriptor's page list word (bit 0 set) */
    HvVtdecSurfacePlane plane[2];
    uint32_t *pages; /* the guest's page entries (the ops' own, resolved by open) */
    void *opaque;    /* the ops' own */
} HvVtdecSurface;

typedef struct HvVtdecLent {
    void *ctx;
    /* 1 and the surface where the mapper has it, 0 where it does not. */
    int (*open)(void *ctx, uint64_t id, HvVtdecSurface *out);
    /* Writes `len` bytes at `offset` from the mapped surface's first byte: 1 written. */
    int (*write)(void *ctx, const HvVtdecSurface *s, uint64_t offset, const void *src, uint64_t len);
    void (*close)(void *ctx, HvVtdecSurface *s);
    /* The picture is entirely written into `id`'s pages. A surface whose pixels the host keeps a copy of
       (a two-plane one, which Metal makes over an IOSurface only: devices/pvg_metal.m's sync_iosurface) is
       stale from now on, and the copy is otherwise left to a change check at draw time that is throttled
       (HV_PVG_PAGE_CHECK_MS), which a tile decoded and drawn once inside that interval escapes: the guest
       then samples planes that are still zero, and a zero YCbCr plane is green. Optional. */
    void (*wrote)(void *ctx, uint64_t id);
} HvVtdecLent;

typedef struct HvVtdec {
    HvVirtio vio;
    int log;
    int trace;      /* HV_VTDEC_TRACE: the log uncapped, with payloads and queue states */
    uint32_t reads, writes, notifies, logged;
    int probe;      /* HV_VTDEC_PROBE: log what arrives, answer nothing (the first device) */
    int status_le;  /* HV_VTDEC_LE: the 4-byte status slot little-endian, not big-endian */
    int advertise;  /* HV_VTDEC_LIST: decs and dcap name the decoders the host decodes */
    int tiles_on;   /* HV_VTDEC_TILES: dsts opens tile sessions (TDrs) and dtil decodes tiles; 0: dsts
                       is refused (kVTUnimplementedErr) and the guest decodes the HEIC in software */
    uint64_t next_req_id; /* counter for host-initiated requests */
    int said_rx; /* the no-receive-buffers line said once */
    uint64_t answered, refused, replies, delivered;
    uint64_t sent;        /* messages a receive buffer took */
    uint64_t dropped_out; /* messages the outbox had no room for */
    uint64_t small_rx;    /* receive buffers too small for the message (given back empty) */
    uint64_t fragments;   /* fragments kept toward a whole message */
    /* the driver's last request and the status it was answered with, so the next message says
       whether the answer was taken (the same ask again: no; a close after a nonzero status: it
       read it as an error) */
    uint8_t last_type[4];
    uint64_t last_reply_id;
    int32_t last_status;
    int have_last;
    uint64_t retried;           /* the same request and identifier after a nonzero status */
    uint64_t closed_after_error; /* a close right after a nonzero status */
    /* messages waiting for a receive buffer of queue 1, oldest first */
#define HV_VTDEC_OUTBOX 32
    struct { uint8_t *b; uint32_t len; } out[HV_VTDEC_OUTBOX];
    uint32_t out_head, out_n;
    /* a fragmented message's bytes so far (the guest splits a sample buffer's) */
    uint8_t *frag;
    uint32_t frag_len, frag_cap;
    /* host decoder engine, one for both codecs (devices/vtdec_decode.c) */
    void *decode; /* HvVtdecDecode *, kept as void * so the header needs no include */
    /* the element whose message is being answered (devices/vtdec.c's handle_message): its
       writable segments past the 4-byte slot are the surface a message lends where its `subs`
       atom names none the mapper has, and the picture is written there instead; NULL where
       none is (the tests' calls, a message that lent none) */
    HvVirtqElem *elem;
    /* the PVG mapper's surfaces (the guest's lent IOSurfaces, by their IDs): the picture
       goes into the mapper's pages (devices/vtdec.c's hv_vtdec_set_pvg) */
    HvVtdecLent lent;
    /* sessions the guest has opened, by 16-byte UUID */
    HvVtdecSession sessions[HV_VTDEC_MAX_SESSIONS];
    uint64_t decoded, decode_failed; /* frames the host's hardware decoder returned, and frames it failed */
} HvVtdec;

/* The device on bus, when HV_VTDEC is on (the knob is read: hv_knob[HV_K_VTDEC]); NULL when
   the bus is full or memory ran out. */
HvVtdec *hv_vtdec_create(HvMachine *m, HvPcie *bus);
void hv_vtdec_destroy(HvVtdec *d);
/* The guest surfaces a message lends are the PVG mapper's: every message's leading `subs`
   atom names them by IOSurface ID, which is the mapper's mapping id. The device reads their
   descriptors and pages through pvg (devices/vtdec.c; NULL where there is none). */
void hv_vtdec_set_pvg(HvVtdec *d, void *pvg);
/* The format of the guest surface a message lends (its IOSurface fourcc): 1 and *fourcc when
   the mapper has its descriptor, 0 otherwise. The decoder engine asks the hardware for that
   output format first (devices/vtdec_decode.h). */
int hv_vtdec_lent_format(HvVtdec *d, uint64_t surface, uint32_t *fourcc);
/* a host-initiated message to the guest on queue 1 (a reply or a request of ours): 1 if a receive
   buffer took it now, 0 if it waits in the outbox for the next one */
int hv_vtdec_send(HvVtdec *d, const uint8_t *msg, uint32_t len);
/* a line from the message layer (the decode), logged as the device's are, under the same cap */
void hv_vtdec_log(HvVtdec *d, const char *fmt, ...);
/* Monotonic milliseconds, for the `Dbuf` wait. */
uint64_t hv_vtdec_now_ms(void);
/* Fails every session's frame whose `Dbuf` has waited past HV_VTDEC_DBUF_WAIT_MS (`Demt` with
   kVTParameterErr, no buffer, the frame's held-back answer after it). There is no timer thread:
   the device calls this at each queue notification (devices/vtdec.c), the kicks being the clock. */
void hv_vtdec_wire_timeout(HvVtdec *d);

#endif

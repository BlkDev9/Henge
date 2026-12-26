#ifndef HENGEVM_VTDEC_WIRE_H
#define HENGEVM_VTDEC_WIRE_H

#include <stdint.h>

#include "vtdec.h"
#include "vtdec_decode.h"
#include "vtdec_plist.h"

/* The vtpv wire protocol, as reims-vgpu's reims-vgpu-video lays it out (its paravirt module:
   message.rs, lists.rs, plist.rs, image_description.rs, sample_buffer.rs, decoder.rs, host.rs) and
   as the guest's AppleVideoToolboxParavirtualization kext sends it (the probe's log): a 48-byte
   header atom — big-endian u32 size 48, "vtpv", the type, the flags, the session's UUID, the reply
   identifier, 8 reserved bytes — followed by sibling parameter atoms, each big-endian u32 size,
   "para", the key, the value type, the value. Flags: 0x1 the guest expects a reply, 0x2 a request
   that expects the guest's, 0x4 a reply to the guest, 0x8 the guest's reply to a request of ours,
   0x10 another fragment follows. A message may carry other atoms before its header; the reader
   skips them, and so the fragments of one message concatenated read as one message with extra
   atoms in it.

   Big-endian are the header, every atom size and the scalars of the parameters. NOT big-endian are
   the inside of a serialized sample buffer (`=sbf`) and the fields of the ImageDescription behind
   `=fds`'s 86-byte header: those are the guest's native order (little-endian), as CoreMedia writes
   them, so `,sbf` and `,fds` are logged as bytes and read field by field where they are needed.

   The protocol's version is 6, what the guest's driver asks for and every list and create reply
   carries. */

#define VT_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) << 24 | (uint32_t)(uint8_t)(b) << 16 | (uint32_t)(uint8_t)(c) << 8 | \
     (uint32_t)(uint8_t)(d))

#define VT_MSG_MAGIC VT_FOURCC('v', 't', 'p', 'v')
#define VT_PARAM_MAGIC VT_FOURCC('p', 'a', 'r', 'a')
#define VT_HEADER_SIZE 48u
#define VT_PARAM_HEADER_SIZE 16u
#define VT_FD_HEADER_SIZE 86u
#define VT_FLAG_GUEST_EXPECTS_REPLY 0x1u
#define VT_FLAG_HOST_EXPECTS_REPLY 0x2u
#define VT_FLAG_REPLY_TO_GUEST 0x4u
#define VT_FLAG_REPLY_TO_HOST 0x8u
#define VT_FLAG_MORE_FRAGMENTS 0x10u

#define HV_VTDEC_PROTOCOL_VERSION 6u

/* Parameter keys. */
#define VT_K_VER VT_FOURCC(',', 'v', 'e', 'r')
#define VT_K_COD VT_FOURCC(',', 'c', 'o', 'd')
#define VT_K_DEC VT_FOURCC(',', 'd', 'e', 'c')
#define VT_K_DCA VT_FOURCC(',', 'd', 'c', 'a')
#define VT_K_ENC VT_FOURCC(',', 'e', 'n', 'c')
#define VT_K_MEP VT_FOURCC(',', 'm', 'e', 'p')
#define VT_K_ERR VT_FOURCC(',', 'e', 'r', 'r')
#define VT_K_HIN VT_FOURCC(',', 'h', 'i', 'n')
#define VT_K_CAN VT_FOURCC(',', 'c', 'a', 'n')
#define VT_K_FDS VT_FOURCC(',', 'f', 'd', 's')
#define VT_K_SBF VT_FOURCC(',', 's', 'b', 'f')
#define VT_K_FRM VT_FOURCC(',', 'f', 'r', 'm')
#define VT_K_INF VT_FOURCC(',', 'i', 'n', 'f')
#define VT_K_DFL VT_FOURCC(',', 'd', 'f', 'l')
#define VT_K_UUI VT_FOURCC(',', 'u', 'u', 'i')
#define VT_K_UIP VT_FOURCC(',', 'u', 'i', '+')
#define VT_K_PBA VT_FOURCC(',', 'p', 'b', 'a')
#define VT_K_BLU VT_FOURCC(',', 'b', 'l', 'u')
#define VT_K_TIL VT_FOURCC(',', 't', 'i', 'l')
#define VT_K_KEY VT_FOURCC(',', 'k', 'e', 'y')
#define VT_K_VAL VT_FOURCC(',', 'v', 'a', 'l')
#define VT_K_SUP VT_FOURCC(',', 's', 'u', 'p')
#define VT_K_PRO VT_FOURCC(',', 'p', 'r', 'o')
#define VT_K_CID VT_FOURCC(',', 'c', 'i', 'd')
#define VT_K_GIN VT_FOURCC(',', 'g', 'i', 'n')
/* A tile session's: dtil's region of the picture, TDrs's asks, TDem's tile. */
#define VT_K_TCO VT_FOURCC(',', 't', 'c', 'o')
#define VT_K_TCD VT_FOURCC(',', 't', 'c', 'd')
/* `,opb`: the guest's output point of a tile (its key is spelled `opb`, not `obp` -- read
   under the wrong name every tile was placed at (0, 0) of the surface). */
#define VT_K_OBP VT_FOURCC(',', 'o', 'p', 'b')
#define VT_K_UIU VT_FOURCC(',', 'u', 'i', 'u')
#define VT_K_CBA VT_FOURCC(',', 'c', 'b', 'a')
#define VT_K_TRD VT_FOURCC(',', 't', 'r', 'd')

/* Value types. */
#define VT_T_U32 VT_FOURCC('=', 'u', '3', '2')
#define VT_T_S32 VT_FOURCC('=', 's', '3', '2')
#define VT_T_S64 VT_FOURCC('=', 's', '6', '4')
#define VT_T_TIM VT_FOURCC('=', 't', 'i', 'm')
#define VT_T_WXH VT_FOURCC('=', 'w', 'x', 'h')
#define VT_T_32P VT_FOURCC('=', '3', '2', 'p')
#define VT_T_32S VT_FOURCC('=', '3', '2', 's')
#define VT_T_DAT VT_FOURCC('=', 'd', 'a', 't')
#define VT_T_PLS VT_FOURCC('=', 'p', 'l', 's')
#define VT_T_UUI VT_FOURCC('=', 'u', 'u', 'i')
#define VT_T_UIP VT_FOURCC('=', 'u', 'i', '+')
#define VT_T_TCU VT_FOURCC('=', 't', 'c', '+')
#define VT_T_FDS VT_FOURCC('=', 'f', 'd', 's')
#define VT_T_SBF VT_FOURCC('=', 's', 'b', 'f')

/* Message types the guest sends. */
#define VT_T_DECS VT_FOURCC('d', 'e', 'c', 's')
#define VT_T_DCAP VT_FOURCC('d', 'c', 'a', 'p')
#define VT_T_ENCS VT_FOURCC('e', 'n', 'c', 's')
#define VT_T_MEPS VT_FOURCC('m', 'e', 'p', 's')
#define VT_T_PDEC VT_FOURCC('+', 'd', 'e', 'c')
#define VT_T_PENC VT_FOURCC('+', 'e', 'n', 'c')
#define VT_T_PMEP VT_FOURCC('+', 'm', 'e', 'p')
#define VT_T_JCAP VT_FOURCC('j', 'c', 'a', 'p')
#define VT_T_JDEC VT_FOURCC('j', 'd', 'e', 'c')
#define VT_T_JENC VT_FOURCC('j', 'e', 'n', 'c')
#define VT_T_DALL VT_FOURCC('-', 'a', 'l', 'l')
#define VT_T_DDEC VT_FOURCC('-', 'd', 'e', 'c')
#define VT_T_DENC VT_FOURCC('-', 'e', 'n', 'c')
#define VT_T_DMEP VT_FOURCC('-', 'm', 'e', 'p')
#define VT_T_DUUI VT_FOURCC('-', 'u', 'u', 'i')

/* A decoder session's messages (reims-vgpu's paravirt decoder, which the guest's kext speaks). */
#define VT_T_DSTA VT_FOURCC('d', 's', 't', 'a')
#define VT_T_DSET VT_FOURCC('d', 's', 'e', 't')
#define VT_T_DCOP VT_FOURCC('d', 'c', 'o', 'p')
#define VT_T_DSUP VT_FOURCC('d', 's', 'u', 'p')
#define VT_T_DCAN VT_FOURCC('d', 'c', 'a', 'n')
#define VT_T_DFIN VT_FOURCC('d', 'f', 'i', 'n')
#define VT_T_DINV VT_FOURCC('d', 'i', 'n', 'v')
#define VT_T_DMUL VT_FOURCC('d', 'm', 'u', 'l')
#define VT_T_DSAV VT_FOURCC('d', 's', 'a', 'v')
#define VT_T_DSTS VT_FOURCC('d', 's', 't', 's')
#define VT_T_DTIL VT_FOURCC('d', 't', 'i', 'l')
#define VT_T_DTFI VT_FOURCC('d', 't', 'f', 'i')
#define VT_T_DFRM VT_FOURCC('d', 'f', 'r', 'm')

/* The host's own messages. */
#define VT_T_DPBA VT_FOURCC('D', 'p', 'b', 'a')
#define VT_T_DBUF VT_FOURCC('D', 'b', 'u', 'f')
#define VT_T_DEMT VT_FOURCC('D', 'e', 'm', 't')
#define VT_T_DFUB VT_FOURCC('D', 'f', 'u', 'b')
#define VT_T_TDRS VT_FOURCC('T', 'D', 'r', 's')
#define VT_T_TDEM VT_FOURCC('T', 'D', 'e', 'm')
/* A bare box, not a message: the surfaces the host lets go of, a big-endian size, "rels", the
   identifiers as big-endian u64s. */
#define VT_T_RELS VT_FOURCC('r', 'e', 'l', 's')

/* The statuses (the synchronous value of the guest's send, and a reply's ,err). Apple's. */
#define HV_VTDEC_NO_ERROR 0
#define HV_VTDEC_PROPERTY_NOT_SUPPORTED (-12900)
#define HV_VTDEC_PROPERTY_READ_ONLY (-12901)
#define HV_VTDEC_PARAMETER (-12902)
#define HV_VTDEC_INVALID_SESSION (-12903)
#define HV_VTDEC_COULD_NOT_FIND_VIDEO_DECODER (-12906)
#define HV_VTDEC_COULD_NOT_FIND_VIDEO_ENCODER (-12908)
#define HV_VTDEC_VIDEO_DECODER_BAD_DATA (-12909)
#define HV_VTDEC_VIDEO_DECODER_UNSUPPORTED_DATA_FORMAT (-12910)
#define HV_VTDEC_VIDEO_DECODER_MALFUNCTION (-12911)
#define HV_VTDEC_VIDEO_ENCODER_MALFUNCTION (-12912)
#define HV_VTDEC_VIDEO_DECODER_REFERENCE_MISSING (-17694)
#define HV_VTDEC_UNIMPLEMENTED (-12782)
#define HV_VTDEC_NO_JPEG_HARDWARE (-16994)
#define HV_VTDEC_MOTION_ESTIMATION_PROCESSOR_NOT_FOUND (-19350)
#define HV_VTDEC_ENCODER_SIZE_UNSUPPORTED (-19354)
#define HV_VTDEC_MALFORMED_MESSAGE (-19093)
#define HV_VTDEC_SESSION_NOT_FOUND (-19094)
#define HV_VTDEC_UNSUPPORTED_GUEST (-19960)
/* What a frame with no decoder is answered (reims-vgpu's NO_DECODER): not an OSStatus Apple
   names, the value the guest's own decoders see from a host with none. */
#define HV_VTDEC_NO_DECODER 311

typedef struct HvVtdecMsg {
    const uint8_t *type; /* four bytes */
    uint32_t flags;
    const uint8_t *uuid; /* 16 bytes */
    uint64_t reply_id;
    const uint8_t *p; /* the parameter atoms (and any further fragments' headers) */
    uint32_t p_len;
    /* The first nonzero surface ID in the leading 48-byte "subs" atom, 0 when the message
       carries none (an IOSurface ID, the PVG mapper's mapping id): the surface the message
       lends (devices/vtdec.h). */
    uint64_t surface;
} HvVtdecMsg;

/* The message's header, the first vtpv atom at or after its start. 1, or 0 without one. */
int hv_vtdec_msg_parse(HvVtdecMsg *m, const uint8_t *b, uint32_t len);
/* The message's type as a number (VT_FOURCC of its four bytes). */
uint32_t hv_vtdec_msg_type(const HvVtdecMsg *m);
/* The type's four bytes as they read, for a log line: w gets 5 bytes ("decs" and a NUL). */
const char *hv_vtdec_fourcc_str(uint32_t t, char *w);

/* A parameter: 1 found, 0 absent, -1 malformed (the key is there with another value type or a
   length that does not fit it, or the atoms stop mid-way). */
int hv_vtdec_msg_u32(const HvVtdecMsg *m, uint32_t key, uint32_t *out);
int hv_vtdec_msg_s32(const HvVtdecMsg *m, uint32_t key, int32_t *out);
/* An =pls parameter's bytes (empty means NULL): 1 found, 0 absent, -1 malformed. */
int hv_vtdec_msg_plist(const HvVtdecMsg *m, uint32_t key, const uint8_t **bytes, uint32_t *len);
int hv_vtdec_msg_s64(const HvVtdecMsg *m, uint32_t key, int64_t *out);
int hv_vtdec_msg_uuid(const HvVtdecMsg *m, uint32_t key, uint8_t *out);
/* A pair of big-endian i32: =wxh, =32p or =32s. */
int hv_vtdec_msg_pair(const HvVtdecMsg *m, uint32_t key, uint32_t type, int32_t *a, int32_t *b);
/* Every piece of `key` of type `type`, in order, joined (a fragmented =sbf or =dat): 1 with the
   bytes in out (up to cap, *got their length), 0 absent, -1 malformed or larger than cap. */
int hv_vtdec_msg_all(const HvVtdecMsg *m, uint32_t key, uint32_t type, uint8_t *out, uint32_t cap,
                     uint32_t *got);
/* Walks the parameters, calling it for each: (type, key, value type, payload, payload length).
   The log's view of a message. */
void hv_vtdec_msg_walk(const HvVtdecMsg *m,
                       void (*it)(void *ctx, uint32_t key, uint32_t type, const uint8_t *payload,
                                  uint32_t len),
                       void *ctx);

typedef struct {
    uint8_t *b;
    uint32_t cap, len;
    int err;
} HvVtdecReply;

/* The reply to m, in cap bytes of buf: the header atom, flagged a reply to the guest. */
void hv_vtdec_reply_begin(HvVtdecReply *r, const HvVtdecMsg *m, uint8_t *buf, uint32_t cap);
void hv_vtdec_reply_u32(HvVtdecReply *r, uint32_t key, uint32_t val);
void hv_vtdec_reply_s32(HvVtdecReply *r, uint32_t key, int32_t val);
void hv_vtdec_reply_s64(HvVtdecReply *r, uint32_t key, int64_t val);
void hv_vtdec_reply_uuid(HvVtdecReply *r, uint32_t key, const uint8_t *uuid);
void hv_vtdec_reply_uuid_array(HvVtdecReply *r, uint32_t key, const uint8_t *uuids, uint32_t n);
/* NULL v writes NULL (an empty =pls). */
void hv_vtdec_reply_plist(HvVtdecReply *r, uint32_t key, const HvPVal *v);
/* The message's bytes, or 0 when they did not fit. */
uint32_t hv_vtdec_reply_end(HvVtdecReply *r);

struct HvVtdec;

/* The answer to a guest message (a whole one: the device joins the fragments first) — the
   synchronous status in *status, and 1 with the reply message (up to cap bytes of out, its length
   in *out_len) when one must be delivered, 0 when the status alone answers. *guest_ver gets the
   `,ver` a create carried (0 when it carried none), so the log can say which protocol the guest
   speaks. Nothing is answered in probe mode. */
int hv_vtdec_answer(HvVtdec *d, const uint8_t *msg, uint32_t len, int32_t *status, uint8_t *out,
                    uint32_t cap, uint32_t *out_len, uint32_t *guest_ver);

/* Host-initiated message builders: the bytes written, or 0 when they did not fit. */
/* Dpba: the attributes the guest's output buffers are to have, for the stream's size. */
uint32_t hv_vtdec_build_dpba(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             uint32_t fourcc, uint32_t width, uint32_t height);
/* The row alignment Dpba asks of a frame's output buffer: 512 bytes where the picture's height
   is a multiple of 8 (its rows then fill pages at that alignment), else 4 KB. */
uint32_t hv_vtdec_frame_row_alignment(uint32_t height);
/* Where the guest's output buffer of `width` by `height` x420 pictures lies, as the guest's
   VideoToolbox lays one out from the attributes asked (Dpba's for a frame, TDrs's for a tile):
   the luma plane's and chroma plane's first bytes, the pitch of their rows, the chroma plane's
   rows and the buffer's bytes. */
typedef struct HvVtdecSurfaceLayout {
    uint32_t width, height, chroma_rows;
    uint64_t luma_at, chroma_at, pitch, length;
} HvVtdecSurfaceLayout;
void hv_vtdec_surface_layout(uint32_t width, uint32_t height, uint32_t row_alignment,
                              HvVtdecSurfaceLayout *layout);
/* A part of a picture a tile lands: `width` by `height` luma samples of the picture from
   (source_x, source_y) land at (x, y) in the surface (`,tco`, `,tcd` and `,opb`). */
typedef struct HvVtdecRegion {
    uint32_t source_x, source_y, width, height, x, y;
} HvVtdecRegion;
/* Writes `pic`'s planes into the guest's surface the element of the message being answered
   lent: its writable segments past the 4-byte status slot, laid out as `layout` says, as the
   picture is (x420). With `region`, only that part of the picture is written, at its place in
   the surface (a tile); NULL writes the whole picture, which must be the surface's size.
   Returns 1 when written, 0 when the message lent no surface or one too small (the picture
   then stays on the host). This is the fallback where the message names no surface the PVG
   mapper has. */
int hv_vtdec_write_surface(HvVirtio *v, const HvVirtqElem *e, const HvVtdecPicture *pic,
                            const HvVtdecSurfaceLayout *layout, const HvVtdecRegion *region,
                            int log);
/* Reads a PVG mapper's surface descriptor (1 KB, or 512 bytes for macOS 14's compact one)
   into `out`: 1 read, 0 where it does not read (size, allocation or planes past it). */
int hv_vtdec_surface_descriptor(const uint8_t *desc, uint32_t len, int compact,
                                 HvVtdecSurface *out);
/* Writes `pic`'s picture (or its `region`) into the guest's surface `surface` (the PVG
   mapper's mapping id) through `d->lent`: 1 written, 0 otherwise (no mapper surface, a format
   this host does not write, a region past it, or a page that is not in guest RAM). The
   picture is `x420` (10-bit two-plane 4:2:0, video range), and is converted into the
   surface's own format (the still wallpaper's tiles are `444f`, 8-bit two-plane 4:4:4 full
   range). */
int hv_vtdec_write_lent(HvVtdec *d, uint64_t surface, const HvVtdecPicture *pic,
                         const HvVtdecRegion *region, int log);
/* TDrs: a tile session's output buffer attributes (`,cba`: the format and the alignments) and
   the tiles it decodes (`,trd`: Apple's hardware decoder's measured limits). One message, built
   into buf; its length, or 0 when it does not fit. */
uint32_t hv_vtdec_build_tdrs(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             uint32_t fourcc);
/* TDem: a tile emitted, its picture in `buf_uuid` where it landed. */
uint32_t hv_vtdec_build_tdem(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req,
                             int64_t tile, int32_t status, uint32_t info, const uint8_t *buf_uuid,
                             int has_buf);
/* Dbuf: ask the guest for an output buffer for frame `frame`, reply identifier `req`. */
uint32_t hv_vtdec_build_dbuf(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req,
                             int64_t frame);
/* Demt: a frame emitted, its picture in `buf_uuid` where it landed. */
uint32_t hv_vtdec_build_demt(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req,
                             int64_t frame, int32_t status, uint32_t info, const uint8_t *buf_uuid,
                             int has_buf);
/* Dfub: the buffers `uuids` (n of them) let go of unemitted. */
uint32_t hv_vtdec_build_dfub(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             const uint8_t *uuids, uint32_t n);
/* The bare `rels` box that tells the guest these surfaces are the host's no longer. */
uint32_t hv_vtdec_build_rels(uint8_t *buf, uint32_t cap, const uint64_t *ids, uint32_t n);

/* The Annex B access unit of a session's stored sample buffer: the parameter sets of the
   format description's record (hvcC's VPS, SPS, PPS; avcC's SPS, PPS), then the sample's NAL
   units, each after a start code. A HEVC NAL unit whose TemporalId is past the record SPS's
   sub-layers (sps_max_sub_layers_minus1) is put at the highest it names. Its length, or 0 when
   the sample has no access unit. Caller frees the result. */
uint32_t hv_vtdec_annexb(const HvVtdecSession *s, uint8_t **out);

/* The guest's answer to a host request (`VT_FLAG_REPLY_TO_HOST`): 1 handled, 0 not ours. Its
   statuses: *status set from `,err` (0 when absent). */
int hv_vtdec_handle_host_reply(HvVtdec *d, const HvVtdecMsg *m, int32_t *status);

/* A session by UUID: its index, or -1. */
int hv_vtdec_session_find(HvVtdec *d, const uint8_t *uuid);

#endif

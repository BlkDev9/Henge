#ifndef HENGEVM_VTDEC_WIRE_H
#define HENGEVM_VTDEC_WIRE_H

#include <stdint.h>

#include "vtdec.h"
#include "vtdec_plist.h"

/* The vtpv wire protocol, as reims-vgpu's reims-vgpu-video lays it out (its paravirt module:
   message.rs, lists.rs, plist.rs, host.rs) and as the guest's AppleVideoToolboxParavirtualization
   kext sends it (the probe's log): a 48-byte header atom — big-endian u32 size 48, "vtpv", the
   type, the flags, the session's UUID, the reply identifier, 8 reserved bytes — followed by
   sibling parameter atoms, each big-endian u32 size, "para", the key, the value type, the value.
   Flags: 0x1 the guest expects a reply, 0x4 this is a reply to the guest. A message may carry
   other atoms before its header; the reader skips them.

   The protocol's version is 6, what the guest's driver asks for and every reply carries. */

#define VT_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) << 24 | (uint32_t)(uint8_t)(b) << 16 | (uint32_t)(uint8_t)(c) << 8 | \
     (uint32_t)(uint8_t)(d))

#define VT_MSG_MAGIC VT_FOURCC('v', 't', 'p', 'v')
#define VT_PARAM_MAGIC VT_FOURCC('p', 'a', 'r', 'a')
#define VT_HEADER_SIZE 48u
#define VT_PARAM_HEADER_SIZE 16u
#define VT_FLAG_REPLY_TO_GUEST 0x4u
#define VT_FLAG_HOST_EXPECTS_REPLY 0x2u
#define VT_FLAG_REPLY_TO_HOST 0x8u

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

/* Value types. */
#define VT_T_U32 VT_FOURCC('=', 'u', '3', '2')
#define VT_T_S32 VT_FOURCC('=', 's', '3', '2')
#define VT_T_PLS VT_FOURCC('=', 'p', 'l', 's')
#define VT_T_FDS VT_FOURCC('=', 'f', 'd', 's')
#define VT_T_SBF VT_FOURCC('=', 's', 'b', 'f')
#define VT_T_S64 VT_FOURCC('=', 's', '6', '4')
#define VT_T_UUI VT_FOURCC('=', 'u', 'u', 'i')
#define VT_T_UIP VT_FOURCC('=', 'u', 'i', '+')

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

/* session-level message types the guest sends after +dec (reims-vgpu's paravirt decoder) */
#define VT_T_DSET VT_FOURCC('d', 's', 'e', 't')
#define VT_T_DCOP VT_FOURCC('d', 'c', 'o', 'p')
#define VT_T_DSUP VT_FOURCC('d', 's', 'u', 'p')
#define VT_T_DCAN VT_FOURCC('d', 'c', 'a', 'n')
#define VT_T_DFIN VT_FOURCC('d', 'f', 'i', 'n')
#define VT_T_DMUL VT_FOURCC('d', 'm', 'u', 'l')
#define VT_T_DSAV VT_FOURCC('d', 's', 'a', 'v')
#define VT_T_DSTS VT_FOURCC('d', 's', 't', 's')
#define VT_T_DTIL VT_FOURCC('d', 't', 'i', 'l')
#define VT_T_DINV VT_FOURCC('d', 'i', 'n', 'v')
#define VT_T_DSTA VT_FOURCC('d', 's', 't', 'a')
#define VT_T_DFRM VT_FOURCC('d', 'f', 'r', 'm')
#define VT_T_DBUF VT_FOURCC('D', 'b', 'u', 'f')
#define VT_T_DEMT VT_FOURCC('D', 'e', 'm', 't')
#define VT_T_DFUB VT_FOURCC('D', 'f', 'u', 'b')
#define VT_K_REQ  VT_FOURCC(',', 'r', 'e', 'q')
#define VT_K_FRM VT_FOURCC(',', 'f', 'r', 'm')
#define VT_K_INF VT_FOURCC(',', 'i', 'n', 'f')
#define VT_K_DFL VT_FOURCC(',', 'd', 'f', 'l')
#define VT_K_UUI VT_FOURCC(',', 'u', 'u', 'i')
#define VT_K_UIP VT_FOURCC(',', 'u', 'i', '+')
#define VT_T_DINV VT_FOURCC('d', 'i', 'n', 'v')
#define VT_T_DSUP VT_FOURCC('d', 's', 'u', 'p')
#define VT_T_DCOP VT_FOURCC('d', 'c', 'o', 'p')
#define VT_T_DCAN VT_FOURCC('d', 'c', 'a', 'n')
#define VT_T_DFIN VT_FOURCC('d', 'f', 'i', 'n')
#define VT_T_DMUL VT_FOURCC('d', 'm', 'u', 'l')
#define VT_T_DSAV VT_FOURCC('d', 's', 'a', 'v')
#define VT_T_DSTS VT_FOURCC('d', 's', 't', 's')
#define VT_T_DTIL VT_FOURCC('d', 't', 'i', 'l')

/* The statuses (the synchronous value of the guest's send, and a reply's ,err). Apple's. */
#define HV_VTDEC_NO_ERROR 0
#define HV_VTDEC_PARAMETER (-12902)
#define HV_VTDEC_COULD_NOT_FIND_VIDEO_DECODER (-12906)
#define HV_VTDEC_COULD_NOT_FIND_VIDEO_ENCODER (-12908)
#define HV_VTDEC_NO_JPEG_HARDWARE (-16994)
#define HV_VTDEC_MOTION_ESTIMATION_PROCESSOR_NOT_FOUND (-19350)
#define HV_VTDEC_MALFORMED_MESSAGE (-19093)
#define HV_VTDEC_SESSION_NOT_FOUND (-19094)
#define HV_VTDEC_UNIMPLEMENTED (-12782)
#define HV_VTDEC_NO_DECODER (311)
#define HV_VTDEC_VIDEO_DECODER_BAD_DATA (-12909)
#define HV_VTDEC_UNSUPPORTED_GUEST (-19960)

typedef struct HvVtdecMsg {
    const uint8_t *type; /* four bytes */
    uint32_t flags;
    const uint8_t *uuid; /* 16 bytes */
    uint64_t reply_id;
    const uint8_t *p; /* the parameter atoms */
    uint32_t p_len;
} HvVtdecMsg;

/* The message's header, the first vtpv atom at or after its start. 1, or 0 without one. */
int hv_vtdec_msg_parse(HvVtdecMsg *m, const uint8_t *b, uint32_t len);

/* A parameter: 1 found, 0 absent, -1 malformed (the key is there with another value type or a
   length that does not fit it, or the atoms stop mid-way). */
int hv_vtdec_msg_u32(const HvVtdecMsg *m, uint32_t key, uint32_t *out);
int hv_vtdec_msg_s32(const HvVtdecMsg *m, uint32_t key, int32_t *out);
/* An =pls parameter's bytes (empty means NULL): 1 found, 0 absent, -1 malformed. */
int hv_vtdec_msg_plist(const HvVtdecMsg *m, uint32_t key, const uint8_t **bytes, uint32_t *len);
int hv_vtdec_msg_s64(const HvVtdecMsg *m, uint32_t key, int64_t *out);
int hv_vtdec_msg_uuid(const HvVtdecMsg *m, uint32_t key, uint8_t *out);

typedef struct {
    uint8_t *b;
    uint32_t cap, len;
    int err;
} HvVtdecReply;

/* The reply to m, in cap bytes of buf: the header atom, flagged a reply to the guest. */
void hv_vtdec_reply_begin(HvVtdecReply *r, const HvVtdecMsg *m, uint8_t *buf, uint32_t cap);
void hv_vtdec_reply_u32(HvVtdecReply *r, uint32_t key, uint32_t val);
void hv_vtdec_reply_s32(HvVtdecReply *r, uint32_t key, int32_t val);
/* NULL v writes NULL (an empty =pls). */
void hv_vtdec_reply_plist(HvVtdecReply *r, uint32_t key, const HvPVal *v);
void hv_vtdec_reply_s64(HvVtdecReply *r, uint32_t key, int64_t val);
void hv_vtdec_reply_uuid(HvVtdecReply *r, uint32_t key, const uint8_t *uuid);
/* The message's bytes, or 0 when they did not fit. */
uint32_t hv_vtdec_reply_end(HvVtdecReply *r);

struct HvVtdec;

/* The answer to a guest message: the synchronous status in *status, and 1 with the reply message
   (up to cap bytes of out, its length in *out_len) when one must be delivered, 0 when the status
   alone answers. Nothing is answered in probe mode (HV_VTDEC_PROBE). */
int hv_vtdec_answer(HvVtdec *d, const uint8_t *msg, uint32_t len, int truncated, int32_t *status,
                    uint8_t *out, uint32_t cap, uint32_t *out_len);

/* host-initiated message builders: returns bytes written, or 0 on overflow */
uint32_t hv_vtdec_build_dbuf(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req_id,
                             int64_t frame);
uint32_t hv_vtdec_build_demt(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req_id,
                             int64_t frame, int32_t status, uint32_t info, const uint8_t *buf_uuid,
                             int has_buf_uuid);
uint32_t hv_vtdec_build_dfub(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             const uint8_t *buf_uuid);

/* handle a guest reply to a host-initiated request; 1 if handled */
int hv_vtdec_handle_host_reply(HvVtdec *d, const HvVtdecMsg *m, int32_t *status);
/* find a session by UUID; -1 if none */
int hv_vtdec_session_find(HvVtdec *d, const uint8_t *uuid);

#endif

#include "vtdec_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vtdec_decode.h"

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint64_t be64(const uint8_t *p) {
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

/* --- sessions, keyed by the 16-byte UUID the guest names them with --- */
static int session_find(HvVtdec *d, const uint8_t *uuid) {
    if (!d) return -1;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++)
        if (d->sessions[i].used && memcmp(d->sessions[i].uuid, uuid, 16) == 0) return i;
    return -1;
}

/* session_add stands ready for the decode path: a create is refused until then, so
   nothing opens a session yet, and its mark says so to the compiler. */
__attribute__((unused)) static int session_add(HvVtdec *d, const uint8_t *uuid, int codec) {
    if (!d) return -1;
    if (session_find(d, uuid) >= 0) return 0;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) {
        if (!d->sessions[i].used) {
            d->sessions[i].used = 1;
            memcpy(d->sessions[i].uuid, uuid, 16);
            d->sessions[i].codec = codec;
            return 0;
        }
    }
    return -1;
}

static void session_remove(HvVtdec *d, const uint8_t *uuid) {
    if (!d) return;
    int i = session_find(d, uuid);
    if (i >= 0) d->sessions[i].used = 0;
}

static void session_remove_all(HvVtdec *d) {
    if (!d) return;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) d->sessions[i].used = 0;
}

int hv_vtdec_msg_parse(HvVtdecMsg *m, const uint8_t *b, uint32_t len) {
    memset(m, 0, sizeof *m);
    uint32_t at = 0;
    while (len - at >= 8) {
        uint32_t size = be32(b + at);
        if (size < 8 || size > len - at) return 0;
        if (be32(b + at + 4) == VT_MSG_MAGIC) {
            if (size < VT_HEADER_SIZE) return 0;
            m->type = b + at + 8;
            m->flags = be32(b + at + 12);
            m->uuid = b + at + 16;
            m->reply_id = be64(b + at + 32);
            m->p = b + at + size;
            m->p_len = len - (at + size);
            return 1;
        }
        at += size;
    }
    return 0;
}

static int find_param(const HvVtdecMsg *m, uint32_t key, uint32_t type, const uint8_t **payload,
                      uint32_t *payload_len) {
    uint32_t at = 0;
    while (m->p_len - at >= VT_PARAM_HEADER_SIZE) {
        uint32_t size = be32(m->p + at);
        if (size < VT_PARAM_HEADER_SIZE || size > m->p_len - at) return -1;
        if (be32(m->p + at + 4) == VT_PARAM_MAGIC && be32(m->p + at + 8) == key) {
            if (be32(m->p + at + 12) != type) return -1;
            *payload = m->p + at + VT_PARAM_HEADER_SIZE;
            *payload_len = size - VT_PARAM_HEADER_SIZE;
            return 1;
        }
        at += size;
    }
    return 0;
}

int hv_vtdec_msg_u32(const HvVtdecMsg *m, uint32_t key, uint32_t *out) {
    const uint8_t *p;
    uint32_t n;
    int r = find_param(m, key, VT_T_U32, &p, &n);
    if (r != 1) return r;
    if (n != 4) return -1;
    *out = be32(p);
    return 1;
}

int hv_vtdec_msg_s32(const HvVtdecMsg *m, uint32_t key, int32_t *out) {
    const uint8_t *p;
    uint32_t n;
    int r = find_param(m, key, VT_T_S32, &p, &n);
    if (r != 1) return r;
    if (n != 4) return -1;
    *out = (int32_t)be32(p);
    return 1;
}

int hv_vtdec_msg_plist(const HvVtdecMsg *m, uint32_t key, const uint8_t **bytes, uint32_t *len) {
    return find_param(m, key, VT_T_PLS, bytes, len);
}

/* The reply writer. */

static void put(HvVtdecReply *r, const void *p, uint32_t n) {
    if (r->err) return;
    if (n > r->cap - r->len) {
        r->err = 1;
        return;
    }
    memcpy(r->b + r->len, p, n);
    r->len += n;
}

static void put_be(HvVtdecReply *r, uint64_t v, unsigned w) {
    uint8_t b[8];
    for (unsigned i = 0; i < w; i++) b[i] = (uint8_t)(v >> (8 * (w - 1 - i)));
    put(r, b, w);
}

void hv_vtdec_reply_begin(HvVtdecReply *r, const HvVtdecMsg *m, uint8_t *buf, uint32_t cap) {
    r->b = buf, r->cap = cap, r->len = 0, r->err = 0;
    put_be(r, VT_HEADER_SIZE, 4);
    put(r, "vtpv", 4);
    put(r, m->type, 4);
    put_be(r, VT_FLAG_REPLY_TO_GUEST, 4);
    put(r, m->uuid, 16);
    put_be(r, m->reply_id, 8);
    static const uint8_t reserved[8] = {0};
    put(r, reserved, 8);
}

static void param_atom(HvVtdecReply *r, uint32_t key, uint32_t type, const void *payload,
                       uint32_t n) {
    put_be(r, VT_PARAM_HEADER_SIZE + n, 4);
    put(r, "para", 4);
    put_be(r, key, 4);
    put_be(r, type, 4);
    put(r, payload, n);
}

void hv_vtdec_reply_u32(HvVtdecReply *r, uint32_t key, uint32_t val) {
    uint8_t b[4] = {(uint8_t)(val >> 24), (uint8_t)(val >> 16), (uint8_t)(val >> 8), (uint8_t)val};
    param_atom(r, key, VT_T_U32, b, 4);
}

void hv_vtdec_reply_s32(HvVtdecReply *r, uint32_t key, int32_t val) {
    uint8_t b[4] = {(uint8_t)((uint32_t)val >> 24), (uint8_t)((uint32_t)val >> 16),
                    (uint8_t)((uint32_t)val >> 8), (uint8_t)(uint32_t)val};
    param_atom(r, key, VT_T_S32, b, 4);
}

void hv_vtdec_reply_plist(HvVtdecReply *r, uint32_t key, const HvPVal *v) {
    if (!v) {
        param_atom(r, key, VT_T_PLS, "", 0); /* an empty =pls is NULL */
        return;
    }
    uint8_t tmp[2048];
    uint32_t n = hv_p_encode(v, tmp, sizeof tmp);
    if (!n) {
        r->err = 1;
        return;
    }
    param_atom(r, key, VT_T_PLS, tmp, n);
}

uint32_t hv_vtdec_reply_end(HvVtdecReply *r) {
    return r->err ? 0 : r->len;
}

/* The answers. The decoder list holds what hv_vtdec_hardware() decodes, in the keys and shapes
   Apple's hardware decoders' entries have (reims-vgpu's lists.rs, measured on macOS 27): the
   guest registers each as paravirtualized:<ID> and asks for its capabilities by the codec. */

static const uint32_t h264_profiles[] = {66, 77, 100}; /* baseline, main, high */
static const char *const h264_keys[] = {"66", "77", "100"};
static const uint32_t hevc_profiles[] = {1, 2}; /* main, main 10 */
static const char *const hevc_keys[] = {"1", "2"};
#define H264_MAX_LEVEL 52 /* level_idc 5.2 */
#define HEVC_MAX_LEVEL 153

static HvPVal *empty_array(void) {
    return hv_p_arr(NULL, 0);
}

static HvPVal *one_string_array(const char *s) {
    const HvPVal *items[1] = {hv_p_str(s)};
    if (!items[0]) return NULL;
    return hv_p_arr(items, 1);
}

/* One entry of the decoder list. */
static HvPVal *decoder_entry(const char *id, const char *name, const char *codec,
                             const char *const *keys, const uint32_t *profiles, uint32_t n,
                             int64_t level) {
    HvPEntry *details = malloc(n * sizeof *details);
    const HvPVal **ints = malloc(n * sizeof *ints);
    if (!details || !ints) {
        free(details), free(ints);
        return NULL;
    }
    for (uint32_t i = 0; i < n; i++) {
        HvPEntry d = {"VTMaxDecodeLevel", hv_p_int(level)};
        details[i].k = keys[i];
        details[i].v = hv_p_dict(&d, 1);
        ints[i] = hv_p_int(profiles[i]);
    }
    HvPVal *codec_type = one_string_array(codec);
    if (!codec_type) {
        free(details), free(ints);
        return NULL;
    }
    HvPEntry caps[2] = {
        {"VTPerProfileDetails", hv_p_dict(details, n)},
        {"VTSupportedProfileArray", hv_p_arr(ints, n)},
    };
    HvPEntry top[6] = {
        {"CMClassImplementationID", hv_p_str(id)},
        {"CMClassImplementationName", hv_p_str(name)},
        {"IsPreferredInternalPlugin", hv_p_bool(0)},
        {"VTCodecType", codec_type},
        {"VTRating", hv_p_int(400)},
        {"VTDecoderCapabilities", hv_p_dict(caps, 2)},
    };
    free(details), free(ints);
    return hv_p_dict(top, 6);
}

/* The decoder list: empty while the host's sessions answer nothing (HV_VTDEC_LIST lists the
   decoders the host decodes, whose sessions do not open yet). */
static HvPVal *decoder_list(HvVtdec *d) {
    HvPVal *list = empty_array();
    if (!list || !d->advertise) return list;
    const HvPVal *entries[2];
    uint32_t n = 0;
    int hw = hv_vtdec_hardware();
    if (hw & (1 << HV_VTDEC_H264)) {
        HvPVal *e = decoder_entry("henge.videodecoder.avc", "Henge Decoder - AVC", "avc1",
                                  h264_keys, h264_profiles, 3, H264_MAX_LEVEL);
        if (e) entries[n++] = e;
    }
    if (hw & (1 << HV_VTDEC_HEVC)) {
        HvPVal *e = decoder_entry("henge.videodecoder.hevc", "Henge Decoder - HEVC", "hvc1",
                                  hevc_keys, hevc_profiles, 2, HEVC_MAX_LEVEL);
        if (e) entries[n++] = e;
    }
    if (!n) return list;
    const HvPVal **all = malloc(n * sizeof *all);
    if (!all) {
        for (uint32_t i = 0; i < n; i++) hv_p_free((HvPVal *)entries[i]);
        return list;
    }
    memcpy(all, entries, n * sizeof *all);
    HvPVal *made = hv_p_arr(all, n);
    if (!made) {
        for (uint32_t i = 0; i < n; i++) hv_p_free((HvPVal *)entries[i]);
        free(all);
        return list;
    }
    free(all);
    hv_p_free(list);
    return made;
}

/* What dcap answers for a codec: per profile, that it decodes in hardware and its levels. */
static HvPVal *capabilities(const char *const *keys, const uint32_t *profiles, uint32_t n,
                            int64_t level) {
    HvPEntry *support = malloc(n * sizeof *support);
    const HvPVal **ints = malloc(n * sizeof *ints);
    if (!support || !ints) {
        free(support), free(ints);
        return NULL;
    }
    for (uint32_t i = 0; i < n; i++) {
        HvPEntry s[3] = {
            {"VTIsHardwareAccelerated", hv_p_bool(1)},
            {"VTMaxDecodeLevel", hv_p_int(level)},
            {"VTMaxPlaybackLevel", hv_p_int(level)},
        };
        support[i].k = keys[i];
        support[i].v = hv_p_dict(s, 3);
        ints[i] = hv_p_int(profiles[i]);
    }
    HvPEntry top[3] = {
        {"VTIsHDRAllowedOnDevice", hv_p_bool(1)},
        {"VTPerProfileSupport", hv_p_dict(support, n)},
        {"VTSupportedProfiles", hv_p_arr(ints, n)},
    };
    free(support), free(ints);
    return hv_p_dict(top, 3);
}

static HvPVal *capabilities_for(HvVtdec *d, uint32_t codec) {
    if (!d->advertise) return NULL;
    int hw = hv_vtdec_hardware();
    if (codec == VT_FOURCC('a', 'v', 'c', '1') && (hw & (1 << HV_VTDEC_H264)))
        return capabilities(h264_keys, h264_profiles, 3, H264_MAX_LEVEL);
    if (codec == VT_FOURCC('h', 'v', 'c', '1') && (hw & (1 << HV_VTDEC_HEVC)))
        return capabilities(hevc_keys, hevc_profiles, 2, HEVC_MAX_LEVEL);
    return NULL;
}

/* ,hin: what the host is, as Apple's host says its build. */
static HvPVal *host_info(void) {
    HvPEntry e[1] = {{"VTHostBuildVersion", hv_p_str("Henge")}};
    return hv_p_dict(e, 1);
}

/* A request's reply built and its length read back, or 0 with *status the guest sees for a reply
   that could not be built. */
static uint32_t built(HvVtdecReply *r, int32_t *status) {
    uint32_t n = hv_vtdec_reply_end(r);
    if (!n) *status = HV_VTDEC_PARAMETER;
    return n;
}

static int answer_list(HvVtdec *d, const HvVtdecMsg *m, uint32_t key, int32_t *status, uint8_t *out,
                       uint32_t cap, uint32_t *out_len) {
    uint32_t ver;
    if (hv_vtdec_msg_u32(m, VT_K_VER, &ver) < 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    if (key == VT_K_DEC) {
        HvPVal *list = decoder_list(d);
        if (!list) {
            *status = HV_VTDEC_PARAMETER;
            return 0;
        }
        hv_vtdec_reply_plist(&r, key, list);
        hv_p_free(list);
    } else {
        HvPVal *empty = empty_array();
        if (!empty) {
            *status = HV_VTDEC_PARAMETER;
            return 0;
        }
        hv_vtdec_reply_plist(&r, key, empty);
        hv_p_free(empty);
    }
    hv_vtdec_reply_u32(&r, VT_K_VER, HV_VTDEC_PROTOCOL_VERSION);
    *out_len = built(&r, status);
    return *out_len != 0;
}

static int answer_dcap(HvVtdec *d, const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    int32_t cod;
    if (hv_vtdec_msg_s32(m, VT_K_COD, &cod) < 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    HvPVal *caps = capabilities_for(d, cod ? (uint32_t)cod : 0);
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    hv_vtdec_reply_plist(&r, VT_K_DCA, caps);
    hv_p_free(caps);
    hv_vtdec_reply_u32(&r, VT_K_VER, HV_VTDEC_PROTOCOL_VERSION);
    *out_len = built(&r, status);
    return *out_len != 0;
}

static int answer_meps(const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    uint32_t ver = 0;
    if (hv_vtdec_msg_u32(m, VT_K_VER, &ver) < 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (ver < HV_VTDEC_PROTOCOL_VERSION) {
        *status = HV_VTDEC_UNSUPPORTED_GUEST;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    HvPVal *empty = empty_array();
    if (!empty) {
        *status = HV_VTDEC_PARAMETER;
        return 0;
    }
    hv_vtdec_reply_plist(&r, VT_K_MEP, empty);
    hv_p_free(empty);
    hv_vtdec_reply_u32(&r, VT_K_VER, HV_VTDEC_PROTOCOL_VERSION);
    *out_len = built(&r, status);
    return *out_len != 0;
}

/* A create: no session can be opened yet, so every one is refused in its reply's ,err, as a host
   with no backend refuses it (the guest then keeps its software path). */
static int answer_create(const HvVtdecMsg *m, int32_t err, int needs_codec, int32_t *status,
                         uint8_t *out, uint32_t cap, uint32_t *out_len) {
    int32_t cod = 0;
    uint32_t ver;
    if (needs_codec && hv_vtdec_msg_s32(m, VT_K_COD, &cod) < 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (hv_vtdec_msg_u32(m, VT_K_VER, &ver) < 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (needs_codec && cod == 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    hv_vtdec_reply_s32(&r, VT_K_ERR, err);
    hv_vtdec_reply_u32(&r, VT_K_VER, HV_VTDEC_PROTOCOL_VERSION);
    HvPVal *hin = host_info();
    if (!hin) {
        *status = HV_VTDEC_PARAMETER;
        return 0;
    }
    hv_vtdec_reply_plist(&r, VT_K_HIN, hin);
    hv_p_free(hin);
    *out_len = built(&r, status);
    return *out_len != 0;
}

static int answer_jpeg(const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_JPEG_HARDWARE);
    *out_len = built(&r, status);
    return *out_len != 0;
}

int hv_vtdec_answer(HvVtdec *d, const uint8_t *msg, uint32_t len, int truncated, int32_t *status,
                    uint8_t *out, uint32_t cap, uint32_t *out_len) {
    *status = HV_VTDEC_NO_ERROR;
    *out_len = 0;
    if (d->probe) return 0; /* the probe answers nothing: it logs */
    (void)truncated;        /* a message too big for the reader is a session's, answered below */
    HvVtdecMsg m;
    if (!hv_vtdec_msg_parse(&m, msg, len)) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    uint32_t t = (uint32_t)m.type[0] << 24 | (uint32_t)m.type[1] << 16 | (uint32_t)m.type[2] << 8 |
                 (uint32_t)m.type[3];
    switch (t) {
    case VT_T_DECS:
        return answer_list(d, &m, VT_K_DEC, status, out, cap, out_len);
    case VT_T_ENCS:
        return answer_list(d, &m, VT_K_ENC, status, out, cap, out_len);
    case VT_T_DCAP:
        return answer_dcap(d, &m, status, out, cap, out_len);
    case VT_T_MEPS:
        return answer_meps(&m, status, out, cap, out_len);
    case VT_T_PDEC:
        /* No decode path yet: a session opened here was promised decodes that every ask
           then lost (SESSION_NOT_FOUND), and the Mac's video layers blended their stale
           frames — the ghosting the loupe showed over the desktop's video wallpaper. A
           create refused in its ,err sends the guest back to its software path, which
           decodes, until the device can carry a decode ask. */
        return answer_create(&m, HV_VTDEC_COULD_NOT_FIND_VIDEO_DECODER, 1, status, out, cap, out_len);
    case VT_T_PENC:
        return answer_create(&m, HV_VTDEC_COULD_NOT_FIND_VIDEO_ENCODER, 1, status, out, cap, out_len);
    case VT_T_PMEP:
        return answer_create(&m, HV_VTDEC_MOTION_ESTIMATION_PROCESSOR_NOT_FOUND, 0, status, out, cap,
                             out_len);
    case VT_T_JCAP:
    case VT_T_JDEC:
    case VT_T_JENC:
        return answer_jpeg(&m, status, out, cap, out_len);
    case VT_T_DALL:
        session_remove_all(d);
        /* a close: no session to close, the status alone answers */
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    case VT_T_DDEC:
        session_remove(d, m.uuid);
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    case VT_T_DENC:
    case VT_T_DMEP:
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    case VT_T_DUUI:
        session_remove(d, m.uuid);
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    default:
        /* a session's message: no session was ever opened, every create being refused */
        *status = HV_VTDEC_SESSION_NOT_FOUND;
        return 0;
    }
}

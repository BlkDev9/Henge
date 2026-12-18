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
int hv_vtdec_session_find(HvVtdec *d, const uint8_t *uuid) {
    if (!d) return -1;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++)
        if (d->sessions[i].used && memcmp(d->sessions[i].uuid, uuid, 16) == 0) return i;
    return -1;
}

/* session_add stands ready for the decode path: a create is refused until then, so
   nothing opens a session yet, and its mark says so to the compiler. */
__attribute__((unused)) static int session_add(HvVtdec *d, const uint8_t *uuid, int codec) {
    if (!d) return -1;
    if (hv_vtdec_session_find(d, uuid) >= 0) return 0;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) {
        if (!d->sessions[i].used) {
            d->sessions[i].used = 1;
            memcpy(d->sessions[i].uuid, uuid, 16);
            d->sessions[i].codec = codec;
            d->sessions[i].started = 0;
            d->sessions[i].width = 0;
            d->sessions[i].height = 0;
            d->sessions[i].pending = 0;
            d->sessions[i].req_id = 0;
            d->sessions[i].has_buf = 0;
            d->sessions[i].sbf = NULL;
            d->sessions[i].sbf_len = 0;
            d->sessions[i].frame_id = 0;
            d->sessions[i].info_flags = 0;
            d->sessions[i].async = 0;
            d->sessions[i].nsurf = 0;
            return 0;
        }
    }
    return -1;
}

static void session_remove(HvVtdec *d, const uint8_t *uuid) {
    if (!d) return;
    int i = hv_vtdec_session_find(d, uuid);
    if (i >= 0) {
        free(d->sessions[i].sbf);
        d->sessions[i].sbf = NULL;
        d->sessions[i].sbf_len = 0;
        d->sessions[i].used = 0;
    }
}

static void session_remove_all(HvVtdec *d) {
    if (!d) return;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) {
        free(d->sessions[i].sbf);
        d->sessions[i].sbf = NULL;
        d->sessions[i].sbf_len = 0;
        d->sessions[i].used = 0;
    }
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

int hv_vtdec_msg_s64(const HvVtdecMsg *m, uint32_t key, int64_t *out) {
    const uint8_t *p;
    uint32_t n;
    int r = find_param(m, key, VT_T_S64, &p, &n);
    if (r != 1) return r;
    if (n != 8) return -1;
    *out = (int64_t)be64(p);
    return 1;
}

int hv_vtdec_msg_uuid(const HvVtdecMsg *m, uint32_t key, uint8_t *out) {
    const uint8_t *p;
    uint32_t n;
    int r = find_param(m, key, VT_T_UUI, &p, &n);
    if (r != 1) return r;
    if (n != 16) return -1;
    memcpy(out, p, 16);
    return 1;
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

void hv_vtdec_reply_s64(HvVtdecReply *r, uint32_t key, int64_t val) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)((uint64_t)val >> (8 * (7 - i)));
    param_atom(r, key, VT_T_S64, b, 8);
}

void hv_vtdec_reply_uuid(HvVtdecReply *r, uint32_t key, const uint8_t *uuid) {
    static const uint8_t zero_uuid[16] = {0};
    param_atom(r, key, VT_T_UUI, uuid ? uuid : zero_uuid, 16);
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
    /* session-level messages: handled only where a session with this UUID exists, otherwise
       session-not-found as before. None of these decodes into a guest surface yet (surface
       lending is not implemented), so a frame is answered no-decoder and the tiles and the
       unsupported requests are answered unimplemented. */
    case VT_T_DSTA: {
        int si = hv_vtdec_session_find(d, m.uuid);
        if (si < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        /* parse the ,fds format description (QuickTime ImageDescription): codec at +4,
           width at +30, height at +32, as big-endian */
        const uint8_t *fds = NULL;
        uint32_t fds_len = 0;
        /* read ,fds directly from the message's atoms */
        uint32_t at = 0;
        while (m.p_len - at >= VT_PARAM_HEADER_SIZE) {
            uint32_t size = be32(m.p + at);
            if (size < VT_PARAM_HEADER_SIZE || size > m.p_len - at) break;
            if (be32(m.p + at + 4) == VT_PARAM_MAGIC && be32(m.p + at + 8) == VT_K_FDS &&
                be32(m.p + at + 12) == VT_T_FDS) {
                fds = m.p + at + VT_PARAM_HEADER_SIZE;
                fds_len = size - VT_PARAM_HEADER_SIZE;
                break;
            }
            at += size;
        }
        if (fds && fds_len >= 34) {
            uint32_t codec = (uint32_t)fds[4] << 24 | (uint32_t)fds[5] << 16 |
                             (uint32_t)fds[6] << 8 | (uint32_t)fds[7];
            uint32_t w = (uint32_t)fds[30] << 8 | (uint32_t)fds[31];
            uint32_t h = (uint32_t)fds[32] << 8 | (uint32_t)fds[33];
            d->sessions[si].codec = (int)codec; /* stored as fourcc-ish; decode uses 0/1, so map below */
            /* map codec fourcc to HV_VTDEC_H264/HEVC */
            if (codec == VT_FOURCC('a', 'v', 'c', '1') || codec == VT_FOURCC('a', 'v', 'c', '3'))
                d->sessions[si].codec = HV_VTDEC_H264;
            else if (codec == VT_FOURCC('h', 'v', 'c', '1') || codec == VT_FOURCC('h', 'e', 'v', '1'))
                d->sessions[si].codec = HV_VTDEC_HEVC;
            if (w) d->sessions[si].width = w;
            if (h) d->sessions[si].height = h;
        }
        d->sessions[si].started = 1;
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DINV: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        session_remove(d, m.uuid);
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DFIN: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DSET: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DCOP: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DSUP: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DCAN: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        hv_vtdec_reply_s32(&r, VT_K_CAN, 1);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DFRM: {
        int si = hv_vtdec_session_find(d, m.uuid);
        if (si < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        if (!d->sessions[si].started || !d->sessions[si].width || !d->sessions[si].height) {
            HvVtdecReply r;
            hv_vtdec_reply_begin(&r, &m, out, cap);
            hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_DECODER);
            *out_len = built(&r, status);
            return *out_len != 0;
        }
        /* find ,sbf (sample buffer) payload */
        const uint8_t *sbf = NULL;
        uint32_t sbf_len = 0;
        uint32_t at = 0;
        while (m.p_len - at >= VT_PARAM_HEADER_SIZE) {
            uint32_t size = be32(m.p + at);
            if (size < VT_PARAM_HEADER_SIZE || size > m.p_len - at) break;
            if (be32(m.p + at + 4) == VT_PARAM_MAGIC && be32(m.p + at + 8) == VT_K_SBF &&
                be32(m.p + at + 12) == VT_T_SBF) {
                sbf = m.p + at + VT_PARAM_HEADER_SIZE;
                sbf_len = size - VT_PARAM_HEADER_SIZE;
                break;
            }
            at += size;
        }
        if (!sbf || !sbf_len) {
            HvVtdecReply r;
            hv_vtdec_reply_begin(&r, &m, out, cap);
            hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_VIDEO_DECODER_BAD_DATA);
            *out_len = built(&r, status);
            return *out_len != 0;
        }
        /* read ,frm and ,dfl */
        int64_t frm = 0;
        (void)hv_vtdec_msg_s64(&m, VT_K_FRM, &frm);
        uint32_t dfl = 0;
        (void)hv_vtdec_msg_u32(&m, VT_K_DFL, &dfl);
        int async = (dfl & 1) ? 1 : 0;
        /* store sbf copy */
        uint8_t *copy = malloc(sbf_len);
        if (!copy) {
            HvVtdecReply r;
            hv_vtdec_reply_begin(&r, &m, out, cap);
            hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_PARAMETER);
            *out_len = built(&r, status);
            return *out_len != 0;
        }
        memcpy(copy, sbf, sbf_len);
        d->sessions[si].sbf = copy;
        d->sessions[si].sbf_len = sbf_len;
        d->sessions[si].frame_id = frm;
        d->sessions[si].info_flags = async ? 1u : 0u; /* VTDecodeInfo_Asynchronous */
        d->sessions[si].async = async;
        d->sessions[si].has_buf = 0;
        d->sessions[si].pending = 1;
        d->sessions[si].req_id = (uint32_t)(++d->next_req_id);
        if (d->next_req_id == 0) d->next_req_id = 1;
        uint64_t req_id = d->sessions[si].req_id;
        /* send Dbuf host-initiated */
        uint8_t dbuf[256];
        uint32_t dbuf_len = hv_vtdec_build_dbuf(dbuf, sizeof dbuf, d->sessions[si].uuid, req_id,
                                                frm);
        if (dbuf_len) hv_vtdec_send(d, dbuf, dbuf_len);
        /* reply to dfrm */
        HvVtdecReply r2;
        hv_vtdec_reply_begin(&r2, &m, out, cap);
        hv_vtdec_reply_s32(&r2, VT_K_ERR, HV_VTDEC_NO_ERROR);
        hv_vtdec_reply_u32(&r2, VT_K_INF, d->sessions[si].info_flags);
        *out_len = built(&r2, status);
        return *out_len != 0;
    }
    case VT_T_DMUL:
    case VT_T_DSAV:
    case VT_T_DSTS:
    case VT_T_DTIL: {
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_UNIMPLEMENTED);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    default:
        /* a session's message: no session was ever opened, every create being refused */
        *status = HV_VTDEC_SESSION_NOT_FOUND;
        return 0;
    }
}

/* --- host-initiated message builders --- */

static void be32put(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void be64put(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * (7 - i)));
}

static uint32_t build_header(uint8_t *buf, uint32_t cap, const char *type, uint32_t flags,
                             const uint8_t *uuid, uint64_t reply_id) {
    if (cap < VT_HEADER_SIZE) return 0;
    be32put(buf, VT_HEADER_SIZE);
    memcpy(buf + 4, "vtpv", 4);
    memcpy(buf + 8, type, 4);
    be32put(buf + 12, flags);
    memcpy(buf + 16, uuid, 16);
    be64put(buf + 32, reply_id);
    memset(buf + 40, 0, 8);
    return VT_HEADER_SIZE;
}

static uint32_t append_param_s64(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key, int64_t val) {
    if (at + 24 > cap) return 0;
    be32put(buf + at, 24);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_S64);
    be64put(buf + at + 16, (uint64_t)val);
    return 24;
}

static uint32_t append_param_s32(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key, int32_t val) {
    if (at + 20 > cap) return 0;
    be32put(buf + at, 20);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_S32);
    be32put(buf + at + 16, (uint32_t)val);
    return 20;
}

static uint32_t append_param_u32(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key, uint32_t val) {
    if (at + 20 > cap) return 0;
    be32put(buf + at, 20);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_U32);
    be32put(buf + at + 16, val);
    return 20;
}

static uint32_t append_param_uuid(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key, const uint8_t *uuid) {
    if (at + 32 > cap) return 0;
    be32put(buf + at, 32);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_UUI);
    memcpy(buf + at + 16, uuid, 16);
    return 32;
}

uint32_t hv_vtdec_build_dbuf(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req_id,
                             int64_t frame) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    uint32_t at = build_header(buf, cap, "Dbuf", VT_FLAG_HOST_EXPECTS_REPLY, session_uuid, req_id);
    if (!at) return 0;
    uint32_t n = append_param_s64(buf, cap, at, VT_K_FRM, frame);
    if (!n) return 0;
    return at + n;
}

uint32_t hv_vtdec_build_demt(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req_id,
                             int64_t frame, int32_t status, uint32_t info, const uint8_t *buf_uuid,
                             int has_buf_uuid) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    uint32_t at = build_header(buf, cap, "Demt", VT_FLAG_HOST_EXPECTS_REPLY, session_uuid, req_id);
    if (!at) return 0;
    uint32_t n = append_param_s64(buf, cap, at, VT_K_FRM, frame);
    if (!n) return 0; at += n;
    n = append_param_s32(buf, cap, at, VT_K_ERR, status);
    if (!n) return 0; at += n;
    n = append_param_u32(buf, cap, at, VT_K_INF, info);
    if (!n) return 0; at += n;
    if (has_buf_uuid && buf_uuid) {
        n = append_param_uuid(buf, cap, at, VT_K_UUI, buf_uuid);
        if (!n) return 0; at += n;
    }
    return at;
}

uint32_t hv_vtdec_build_dfub(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             const uint8_t *buf_uuid) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    uint32_t at = build_header(buf, cap, "Dfub", 0, session_uuid, 0);
    if (!at) return 0;
    uint32_t n = append_param_uuid(buf, cap, at, VT_K_UUI, buf_uuid);
    if (!n) return 0;
    return at + n;
}

int hv_vtdec_handle_host_reply(HvVtdec *d, const HvVtdecMsg *m, int32_t *status) {
    *status = HV_VTDEC_NO_ERROR;
    if (!d || !m) return 0;
    uint32_t t = (uint32_t)m->type[0] << 24 | (uint32_t)m->type[1] << 16 |
                 (uint32_t)m->type[2] << 8 | (uint32_t)m->type[3];
    int si = hv_vtdec_session_find(d, m->uuid);
    if (si < 0) return 0;
    if (t == VT_T_DBUF) {
        /* guest reply to our Dbuf request */
        if (!d->sessions[si].pending) return 1;
        if (d->sessions[si].req_id != (uint32_t)m->reply_id) return 1;
        int32_t err = 0;
        int got_err = hv_vtdec_msg_s32(m, VT_K_ERR, &err);
        uint8_t buf_uuid[16];
        int got_uuid = hv_vtdec_msg_uuid(m, VT_K_UUI, buf_uuid);
        int has_buf = (got_err == 1 && err == 0 && got_uuid == 1);
        if (has_buf) {
            memcpy(d->sessions[si].buf_uuid, buf_uuid, 16);
            d->sessions[si].has_buf = 1;
        }
        /* decode if buffer lent and sbf present */
        int decode_ok = 0;
        int32_t dec_err = HV_VTDEC_NO_ERROR;
        if (has_buf && d->sessions[si].sbf && d->sessions[si].sbf_len) {
            size_t bytes = (size_t)d->sessions[si].width * d->sessions[si].height * 4;
            uint8_t *outbuf = NULL;
            int free_buf = 0;
            if (d->sessions[si].nsurf > 0 && d->sessions[si].surf_len[0] >= bytes) {
                outbuf = hv_phys_ptr(d->vio.m, d->sessions[si].surf_pa[0], d->sessions[si].surf_len[0]);
            }
            if (!outbuf) {
                outbuf = malloc(bytes);
                free_buf = 1;
            }
            if (outbuf) {
                char e[256] = "";
                int codec = d->sessions[si].codec == HV_VTDEC_HEVC ? HV_VTDEC_HEVC : HV_VTDEC_H264;
                int r = hv_vtdec_decode_frame((HvVtdecDecode *)d->decode, codec,
                                             d->sessions[si].sbf, d->sessions[si].sbf_len,
                                             outbuf, d->sessions[si].width, d->sessions[si].height,
                                             (size_t)d->sessions[si].width * 4, e, sizeof e);
                if (free_buf) free(outbuf);
                if (r == 0) decode_ok = 1;
                else dec_err = HV_VTDEC_VIDEO_DECODER_BAD_DATA;
            } else {
                dec_err = HV_VTDEC_PARAMETER;
            }
        } else if (has_buf) {
            dec_err = HV_VTDEC_NO_DECODER;
        } else {
            dec_err = (got_err == 1) ? err : HV_VTDEC_PARAMETER;
        }
        int64_t frame = d->sessions[si].frame_id;
        uint32_t info = d->sessions[si].info_flags;
        /* send Demt */
        uint64_t demt_req = ++d->next_req_id;
        if (d->next_req_id == 0) d->next_req_id = 1;
        uint8_t demt[512];
        uint32_t demt_len = hv_vtdec_build_demt(demt, sizeof demt, d->sessions[si].uuid, demt_req,
                                                frame, decode_ok ? HV_VTDEC_NO_ERROR : dec_err,
                                                info, d->sessions[si].buf_uuid, decode_ok && has_buf);
        if (demt_len) hv_vtdec_send(d, demt, demt_len);
        /* if not landed and buffer lent, free unused */
        if (!decode_ok && has_buf) {
            uint8_t dfub[256];
            uint32_t dfub_len = hv_vtdec_build_dfub(dfub, sizeof dfub, d->sessions[si].uuid,
                                                     d->sessions[si].buf_uuid);
            if (dfub_len) hv_vtdec_send(d, dfub, dfub_len);
        }
        /* clear pending */
        free(d->sessions[si].sbf);
        d->sessions[si].sbf = NULL;
        d->sessions[si].sbf_len = 0;
        d->sessions[si].pending = 0;
        d->sessions[si].has_buf = 0;
        return 1;
    }
    if (t == VT_T_DEMT) {
        /* guest ack to our Demt; nothing to do */
        return 1;
    }
    return 0;
}

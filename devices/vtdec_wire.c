#include "vtdec_wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "vtdec_decode.h"

uint64_t hv_vtdec_now_ms(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000ull;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint64_t be64(const uint8_t *p) {
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

static uint32_t be16(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

static void be32put(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void be64put(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * (7 - i)));
}

const char *hv_vtdec_fourcc_str(uint32_t t, char *w) {
    w[0] = (char)(t >> 24), w[1] = (char)(t >> 16), w[2] = (char)(t >> 8), w[3] = (char)t, w[4] = 0;
    return w;
}

uint32_t hv_vtdec_msg_type(const HvVtdecMsg *m) {
    return (uint32_t)m->type[0] << 24 | (uint32_t)m->type[1] << 16 | (uint32_t)m->type[2] << 8 |
           (uint32_t)m->type[3];
}

/* --- sessions, keyed by the 16-byte UUID the guest names them with --- */

int hv_vtdec_session_find(HvVtdec *d, const uint8_t *uuid) {
    if (!d || !uuid) return -1;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++)
        if (d->sessions[i].used && memcmp(d->sessions[i].uuid, uuid, 16) == 0) return i;
    return -1;
}

/* Lets go of the session's waiting frames: the one whose buffer is out, and those behind it.
   The frame in flight's held-back answer still goes: its decode call is to return, as it did
   when the answer went at once (the frame it names is dropped either way; the guest learns
   that from no callback, as before). */
static void session_drop_frames(HvVtdec *d, HvVtdecSession *s) {
    if (d && !d->probe) {
        if (s->reply_len) hv_vtdec_send(d, s->reply_buf, s->reply_len);
        for (int k = 0; k < s->nlater; k++)
            if (s->later[k].reply_len) hv_vtdec_send(d, s->later[k].reply_buf, s->later[k].reply_len);
    }
    s->reply_len = 0;
    s->lent = 0;
    s->dbuf_at = 0;
    s->pending = 0;
    s->has_buf = 0;
    memset(s->buf_uuid, 0, sizeof s->buf_uuid);
    s->req_id = 0;
    s->frame_id = 0;
    s->info_flags = 0;
    free(s->sbf);
    s->sbf = NULL;
    s->sbf_len = 0;
    for (int k = 0; k < s->nlater; k++) free(s->later[k].sbf);
    free(s->later);
    s->later = NULL;
    s->nlater = 0;
    s->later_cap = 0;
    s->later_bytes = 0;
}

/* Room for one more waiting frame: the queue made bigger when it is full. A frame kept here is
   one the hardware decoder still gets, and a frame dropped here is one it never saw, which is
   what left the frames after it failing (devices/vtdec.h's HV_VTDEC_LATER_BYTES). */
static int later_room(HvVtdecSession *s) {
    if (s->nlater < s->later_cap) return 1;
    int cap = s->later_cap ? s->later_cap * 2 : 16;
    void *p = realloc(s->later, (size_t)cap * sizeof *s->later);
    if (!p) return 0;
    s->later = p;
    s->later_cap = cap;
    return 1;
}

/* Starts the oldest frame waiting behind the session's current one: moves its sample buffer,
   frame metadata and held reply into the session's live fields, asks the guest for its output
   buffer (`Dbuf`), and arms the wait. */
static void session_start_next(HvVtdec *d, HvVtdecSession *s) {
    if (!d || !s || s->nlater <= 0) return;
    s->sbf = s->later[0].sbf;
    s->sbf_len = s->later[0].sbf_len;
    s->frame_id = s->later[0].frame_id;
    s->info_flags = s->later[0].info_flags;
    memcpy(s->reply_buf, s->later[0].reply_buf, sizeof s->reply_buf);
    s->reply_len = s->later[0].reply_len;
    for (int k = 1; k < s->nlater; k++) s->later[k - 1] = s->later[k];
    s->nlater--;
    s->later_bytes -= s->sbf_len;
    s->lent = 0;
    s->has_buf = 0;
    memset(s->buf_uuid, 0, sizeof s->buf_uuid);
    uint64_t next = ++d->next_req_id;
    if (!d->next_req_id) d->next_req_id = 1;
    s->req_id = (uint32_t)next;
    s->pending = 1;
    s->dbuf_at = hv_vtdec_now_ms();
    uint8_t dbuf[256];
    uint32_t dn = hv_vtdec_build_dbuf(dbuf, sizeof dbuf, s->uuid, next, s->frame_id);
    if (dn) hv_vtdec_send(d, dbuf, dn);
}

static void session_clear(HvVtdec *d, int i) {
    hv_vtdec_decode_forget((HvVtdecDecode *)d->decode, i);
    free(d->sessions[i].fd);
    d->sessions[i].fd = NULL;
    d->sessions[i].fd_len = 0;
    free(d->sessions[i].tiles_fd);
    d->sessions[i].tiles_fd = NULL;
    d->sessions[i].tiles_fd_len = 0;
    session_drop_frames(d, &d->sessions[i]);
    memset(&d->sessions[i], 0, sizeof d->sessions[i]);
}

/* a fresh session for uuid and codec: its index, -1 when the table is full */
static int session_add(HvVtdec *d, const uint8_t *uuid, int codec) {
    if (!d) return -1;
    if (hv_vtdec_session_find(d, uuid) >= 0) return 0;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) {
        if (!d->sessions[i].used) {
            session_clear(d, i);
            d->sessions[i].used = 1;
            memcpy(d->sessions[i].uuid, uuid, 16);
            d->sessions[i].codec = codec;
            return i;
        }
    }
    return -1;
}

static void session_remove(HvVtdec *d, const uint8_t *uuid) {
    if (!d) return;
    int i = hv_vtdec_session_find(d, uuid);
    if (i >= 0) session_clear(d, i);
}

static void session_remove_all(HvVtdec *d) {
    if (!d) return;
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++)
        if (d->sessions[i].used) session_clear(d, i);
}

/* --- reading the guest's messages --- */

int hv_vtdec_msg_parse(HvVtdecMsg *m, const uint8_t *b, uint32_t len) {
    memset(m, 0, sizeof *m);
    if (!b) return 0;
    uint32_t at = 0;
    while (len - at >= 8) { /* at never passes len: every step is checked against len - at */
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
        /* The guest's send lends up to five IOSurfaces in a 48-byte "subs" atom before the
           header: each a big-endian u64 IOSurface ID (the PVG mapper's mapping id), the rest
           zero. The first nonzero one is the surface the message lends. */
        if (be32(b + at + 4) == VT_FOURCC('s', 'u', 'b', 's') && size >= 16) {
            uint32_t n = (size - 8) / 8;
            if (n > 5) n = 5;
            for (uint32_t i = 0; i < n; i++) {
                uint64_t id = be64(b + at + 8 + 8 * i);
                if (id) {
                    m->surface = id;
                    break;
                }
            }
        }
        at += size;
    }
    return 0;
}

/* The first parameter atom with key and type: 1 and its payload, 0 absent, -1 malformed. The walk
   is size-driven, so it passes over any further fragment's header atom and goes on into that
   fragment's parameters. */
static int find_param(const HvVtdecMsg *m, uint32_t key, uint32_t type, const uint8_t **payload,
                      uint32_t *payload_len) {
    if (!m->p) return 0;
    uint32_t at = 0;
    while (m->p_len - at >= 8) {
        uint32_t size = be32(m->p + at);
        if (size < 8 || size > m->p_len - at) return -1;
        if (be32(m->p + at + 4) == VT_PARAM_MAGIC) {
            if (size < VT_PARAM_HEADER_SIZE) return -1;
            if (be32(m->p + at + 8) == key) {
                if (be32(m->p + at + 12) != type) return -1;
                *payload = m->p + at + VT_PARAM_HEADER_SIZE;
                *payload_len = size - VT_PARAM_HEADER_SIZE;
                return 1;
            }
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

int hv_vtdec_msg_plist(const HvVtdecMsg *m, uint32_t key, const uint8_t **bytes, uint32_t *len) {
    return find_param(m, key, VT_T_PLS, bytes, len);
}

int hv_vtdec_msg_pair(const HvVtdecMsg *m, uint32_t key, uint32_t type, int32_t *a, int32_t *b) {
    const uint8_t *p;
    uint32_t n;
    int r = find_param(m, key, type, &p, &n);
    if (r != 1) return r;
    if (n != 8) return -1;
    *a = (int32_t)be32(p);
    *b = (int32_t)be32(p + 4);
    return 1;
}

int hv_vtdec_msg_all(const HvVtdecMsg *m, uint32_t key, uint32_t type, uint8_t *out, uint32_t cap,
                     uint32_t *got) {
    *got = 0;
    if (!m->p) return 0;
    int found = 0;
    uint32_t at = 0;
    while (m->p_len - at >= 8) {
        uint32_t size = be32(m->p + at);
        if (size < 8 || size > m->p_len - at) return -1;
        if (be32(m->p + at + 4) == VT_PARAM_MAGIC && size >= VT_PARAM_HEADER_SIZE &&
            be32(m->p + at + 8) == key) {
            if (be32(m->p + at + 12) != type) return -1;
            uint32_t piece = size - VT_PARAM_HEADER_SIZE;
            if (piece > cap - *got) return -1; /* bigger than the caller's buffer */
            memcpy(out + *got, m->p + at + VT_PARAM_HEADER_SIZE, piece);
            *got += piece;
            found = 1;
        }
        at += size;
    }
    return found;
}

void hv_vtdec_msg_walk(const HvVtdecMsg *m,
                       void (*it)(void *ctx, uint32_t key, uint32_t type, const uint8_t *payload,
                                  uint32_t len),
                       void *ctx) {
    if (!m->p) return;
    uint32_t at = 0;
    while (m->p_len - at >= 8) {
        uint32_t size = be32(m->p + at);
        if (size < 8 || size > m->p_len - at) return;
        if (be32(m->p + at + 4) == VT_PARAM_MAGIC && size >= VT_PARAM_HEADER_SIZE)
            it(ctx, be32(m->p + at + 8), be32(m->p + at + 12), m->p + at + VT_PARAM_HEADER_SIZE,
               size - VT_PARAM_HEADER_SIZE);
        at += size;
    }
}

uint32_t hv_vtdec_msg_len(const HvVtdecMsg *m, uint32_t key, uint32_t type, int *found) {
    *found = 0;
    uint32_t total = 0;
    if (!m->p) return 0;
    uint32_t at = 0;
    while (m->p_len - at >= 8) {
        uint32_t size = be32(m->p + at);
        if (size < 8 || size > m->p_len - at) return 0;
        if (be32(m->p + at + 4) == VT_PARAM_MAGIC && size >= VT_PARAM_HEADER_SIZE &&
            be32(m->p + at + 8) == key) {
            if (be32(m->p + at + 12) != type) return 0;
            total += size - VT_PARAM_HEADER_SIZE;
            *found = 1;
        }
        at += size;
    }
    return total;
}

/* --- writing the replies --- */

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

void hv_vtdec_reply_s64(HvVtdecReply *r, uint32_t key, int64_t val) {
    uint8_t b[8];
    be64put(b, (uint64_t)val);
    param_atom(r, key, VT_T_S64, b, 8);
}

void hv_vtdec_reply_uuid(HvVtdecReply *r, uint32_t key, const uint8_t *uuid) {
    static const uint8_t zero_uuid[16] = {0};
    param_atom(r, key, VT_T_UUI, uuid ? uuid : zero_uuid, 16);
}

void hv_vtdec_reply_uuid_array(HvVtdecReply *r, uint32_t key, const uint8_t *uuids, uint32_t n) {
    if (n > 255) n = 255;
    uint8_t b[16 * 255];
    if (n) memcpy(b, uuids, 16u * n);
    param_atom(r, key, VT_T_UIP, b, 16u * n);
}

void hv_vtdec_reply_plist(HvVtdecReply *r, uint32_t key, const HvPVal *v) {
    if (!v) {
        param_atom(r, key, VT_T_PLS, "", 0); /* an empty =pls is NULL */
        return;
    }
    uint8_t tmp[8192];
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

/* --- the message builders --- */

static uint32_t build_header(uint8_t *buf, uint32_t cap, const char *type, uint32_t flags,
                             const uint8_t *uuid, uint64_t reply_id) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    be32put(buf, VT_HEADER_SIZE);
    memcpy(buf + 4, "vtpv", 4);
    memcpy(buf + 8, type, 4);
    be32put(buf + 12, flags);
    if (uuid) memcpy(buf + 16, uuid, 16);
    else memset(buf + 16, 0, 16);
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

static uint32_t append_param_uuid(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key,
                                  const uint8_t *uuid) {
    if (at + 32 > cap) return 0;
    be32put(buf + at, 32);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_UUI);
    memcpy(buf + at + 16, uuid, 16);
    return 32;
}

static uint32_t append_param_uuid_array(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key,
                                        const uint8_t *uuids, uint32_t n) {
    uint32_t bytes = 16u * n;
    if (at + VT_PARAM_HEADER_SIZE + bytes > cap) return 0;
    be32put(buf + at, VT_PARAM_HEADER_SIZE + bytes);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_UIP);
    if (bytes) memcpy(buf + at + VT_PARAM_HEADER_SIZE, uuids, bytes);
    return VT_PARAM_HEADER_SIZE + bytes;
}

static uint32_t append_param_plist(uint8_t *buf, uint32_t cap, uint32_t at, uint32_t key,
                                   const HvPVal *v) {
    uint8_t tmp[2048];
    uint32_t n = 0;
    if (v) {
        n = hv_p_encode(v, tmp, sizeof tmp);
        if (!n) return 0;
    }
    if (at + VT_PARAM_HEADER_SIZE + n > cap) return 0;
    be32put(buf + at, VT_PARAM_HEADER_SIZE + n);
    memcpy(buf + at + 4, "para", 4);
    be32put(buf + at + 8, key);
    be32put(buf + at + 12, VT_T_PLS);
    if (n) memcpy(buf + at + VT_PARAM_HEADER_SIZE, tmp, n);
    return VT_PARAM_HEADER_SIZE + n;
}

/* TDrs: the attributes a tile session's output buffers are to have (`,cba`: the format the tiles
   land in, the row and plane alignments reims-vgpu measured — 512-byte rows, 4 KB planes — and
   the same IOSurface backing Dpba asks for), and the tiles the session decodes (`,trd`: Apple's
   hardware decoder's measured limits, from reims-vgpu: 8-pixel and 64-byte alignment, pictures
   16x16 to 16384x16384). */
uint32_t hv_vtdec_build_tdrs(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             uint32_t fourcc) {
    if (!buf || cap < VT_HEADER_SIZE || !session_uuid) return 0;
    uint32_t at = build_header(buf, cap, "TDrs", 0, session_uuid, 0);
    if (!at) return 0;
    const HvPVal *formats[1] = {hv_p_int((int64_t)fourcc)};
    HvPVal *format_array = hv_p_arr(formats, 1);
    HvPEntry cba_entries[5] = {
        {"PixelFormatType", format_array},
        {"IOSurfaceProperties", hv_p_dict(NULL, 0)},
        {"BytesPerRowAlignment", hv_p_int(512)},
        {"PlaneAlignment", hv_p_int(4096)},
        {"PreferRealTimeCacheModeIfEveryoneDoes", hv_p_bool(1)},
    };
    HvPVal *cba = hv_p_dict(cba_entries, 5);
    uint32_t n = cba ? append_param_plist(buf, cap, at, VT_K_CBA, cba) : 0;
    hv_p_free(cba);
    if (!n) return 0;
    at += n;
    HvPEntry trd_entries[10] = {
        {"MaximumCanvasRowBytes", hv_p_int(32768)},
        {"MaximumTileHeight", hv_p_int(16384)},
        {"MaximumTileWidth", hv_p_int(16384)},
        {"MinimumDecodableHeight", hv_p_int(16)},
        {"MinimumDecodableWidth", hv_p_int(16)},
        {"MinimumTileHeight", hv_p_int(16)},
        {"MinimumTileWidth", hv_p_int(16)},
        {"TileByteAlignment", hv_p_int(64)},
        {"TileHeightPixelAlignment", hv_p_int(8)},
        {"TileWidthPixelAlignment", hv_p_int(8)},
    };
    HvPVal *trd = hv_p_dict(trd_entries, 10);
    n = trd ? append_param_plist(buf, cap, at, VT_K_TRD, trd) : 0;
    hv_p_free(trd);
    return n ? at + n : 0;
}

/* TDem: a tile emitted, its picture in `buf_uuid` where it landed. */
uint32_t hv_vtdec_build_tdem(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req,
                             int64_t tile, int32_t status, uint32_t info, const uint8_t *buf_uuid,
                             int has_buf) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    uint32_t at = build_header(buf, cap, "TDem", VT_FLAG_HOST_EXPECTS_REPLY, session_uuid, req);
    if (!at) return 0;
    uint32_t n = append_param_s64(buf, cap, at, VT_K_TIL, tile);
    if (!n) return 0;
    at += n;
    n = append_param_s32(buf, cap, at, VT_K_ERR, status);
    if (!n) return 0;
    at += n;
    n = append_param_u32(buf, cap, at, VT_K_INF, info);
    if (!n) return 0;
    at += n;
    if (has_buf && buf_uuid) {
        n = append_param_uuid(buf, cap, at, VT_K_UUI, buf_uuid);
        if (!n) return 0;
        at += n;
    }
    return at;
}

/* --- where the guest's output buffer is --- */

/* Rounds `v` up to a multiple of `a` (a power of two). */
static uint64_t round_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

uint32_t hv_vtdec_frame_row_alignment(uint32_t height) {
    return height % 8 == 0 ? 512 : 4096;
}

/* The row alignment keeps the rows of a whole picture a multiple of a page where its height is
   a multiple of 8 at 512 bytes, and 4 KB does for every height: the rows Dpba asks. The luma
   plane starts the buffer's second page (4 KB), the chroma plane right after the luma's rows,
   and the buffer's bytes are rounded up to a page. Measured in an arm64 macOS 26 guest
   (reims-vgpu's `paravirt` module: `output_row_alignment` and its `lent_planes`). */
void hv_vtdec_surface_layout(uint32_t width, uint32_t height, uint32_t row_alignment,
                              HvVtdecSurfaceLayout *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    uint64_t row = row_alignment ? row_alignment : 4096;
    out->width = width;
    out->height = height;
    out->pitch = round_up((uint64_t)width * 2, row);
    out->luma_at = 4096;
    out->chroma_at = out->luma_at + round_up(out->pitch * height, 4096);
    out->chroma_rows = (height + 1) / 2;
    out->length = round_up(out->chroma_at + out->pitch * out->chroma_rows, 4096);
}

/* A tile's region: 1 when its `,tco`, `,tcd` and `,opb` read as one (even source origin, the
   output point on the 8-pixel alignment, not empty), as reims-vgpu's tile_region takes it; 0
   when they do not. */
static int tile_region(const int32_t origin[2], const int32_t size[2], const int32_t at[2],
                        HvVtdecRegion *out) {
    memset(out, 0, sizeof *out);
    for (int i = 0; i < 2; i++)
        if (origin[i] < 0 || size[i] <= 0 || at[i] < 0) return 0;
    if (((origin[0] | origin[1]) & 1) || (at[0] & 7) || (at[1] & 7)) return 0;
    out->source_x = (uint32_t)origin[0], out->source_y = (uint32_t)origin[1];
    out->width = (uint32_t)size[0], out->height = (uint32_t)size[1];
    out->x = (uint32_t)at[0], out->y = (uint32_t)at[1];
    return 1;
}

/* Writes `pic`'s planes into the surface the guest lent with the message's element: the
   element's writable segments past the 4-byte status slot, in the order the surface's bytes
   lie in them. Each row is one hv_virtq_write, so the surface's runs may be split anywhere.
   Nothing past layout->length is written; a plane's rows past what the surface holds stop the
   write (0). */
int hv_vtdec_write_surface(HvVirtio *v, const HvVirtqElem *e, const HvVtdecPicture *pic,
                            const HvVtdecSurfaceLayout *layout, const HvVtdecRegion *region,
                            int log) {
    if (!v || !e || !pic || !layout) return 0;
    uint32_t writable = hv_virtq_writable(e);
    uint64_t lent = writable > 4 ? (uint64_t)writable - 4 : 0;
    if (!lent) {
        static int said;
        if (log && said++ < 4)
            fprintf(stderr, "vtdec: no surface came lent with it (%u writable bytes, none past the slot)\n",
                    writable);
        return 0;
    }
    uint32_t sx = region ? region->source_x : 0, sy = region ? region->source_y : 0;
    uint32_t dx = region ? region->x : 0, dy = region ? region->y : 0;
    uint32_t w = region ? region->width : pic->width, h = region ? region->height : pic->height;
    const char *why = NULL;
    if (!w || !h) why = "an empty region";
    else if (sx > pic->width || sy > pic->height || w > pic->width - sx || h > pic->height - sy)
        why = "a region past the picture";
    else if (dx > layout->width || dy > layout->height || w > layout->width - dx || h > layout->height - dy)
        why = "a region past the surface";
    else if (region && ((sx | sy | dx | dy) & 1)) why = "a region off the chroma pairs";
    if (why) {
        static int said;
        if (log && said++ < 4)
            fprintf(stderr, "vtdec: a %ux%u picture is not written into the guest's %ux%u surface: %s\n",
                    pic->width, pic->height, layout->width, layout->height, why);
        return 0;
    }
    for (int p = 0; p < 2; p++) {
        const char *name = p ? "chroma" : "luma";
        uint32_t px = p ? sx / 2 : sx, py = p ? sy / 2 : sy;
        uint32_t ox = p ? dx / 2 : dx, oy = p ? dy / 2 : dy;
        uint32_t cols = p ? (w + 1) / 2 : w, rows = p ? (h + 1) / 2 : h;
        uint32_t unit = p ? 4 : 2; /* bytes a pixel: a CbCr pair, or a 10-bit luma sample */
        uint32_t pic_cols = p ? (pic->width + 1) / 2 : pic->width;
        uint32_t pic_rows = p ? (pic->height + 1) / 2 : pic->height;
        const uint8_t *src = p ? pic->chroma : pic->luma;
        size_t src_pitch = p ? pic->chroma_pitch : pic->luma_pitch;
        uint64_t plane = p ? layout->chroma_at : layout->luma_at;
        if (px > pic_cols || py > pic_rows || cols > pic_cols - px || rows > pic_rows - py) {
            static int said;
            if (log && said++ < 4)
                fprintf(stderr, "vtdec: the picture's %s plane has no %ux%u region at (%u, %u)\n", name,
                        cols, rows, px, py);
            return 0;
        }
        for (uint32_t r = 0; r < rows; r++) {
            uint64_t at = plane + (uint64_t)(oy + r) * layout->pitch + (uint64_t)ox * unit;
            uint32_t bytes = cols * unit;
            if (at + bytes > lent) {
                static int said;
                if (log && said++ < 4)
                    fprintf(stderr, "vtdec: the lent surface of %llu bytes is short of its %s row %u at %llu (%u bytes)\n",
                            (unsigned long long)lent, name, r, (unsigned long long)at, bytes);
                return 0;
            }
            if (hv_virtq_write(v, e, (uint32_t)(4 + at), src + (size_t)(py + r) * src_pitch + (size_t)px * unit,
                               bytes) != bytes) {
                static int said;
                if (log && said++ < 4)
                    fprintf(stderr, "vtdec: %u bytes at %llu of the lent surface are not written (%s row %u)\n", bytes,
                            (unsigned long long)at, name, r);
                return 0;
            }
        }
    }
    return 1;
}

/* --- the guest's lent surface: the PVG mapper's descriptor and pages --- */

static uint32_t desc_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static uint64_t desc_u64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static uint16_t desc_u16(const uint8_t *p) {
    uint16_t v;
    memcpy(&v, p, 2);
    return v;
}

static void md_put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* A PVG mapper surface descriptor (devices/pvg_metal.m reads the same one): macOS 15 and
   later write a 1 KB descriptor — the page list at +0, the fourcc at +4, the allocation at
   +0x18, width and height at +0x20 and +0x28, the row at +0x30, the planes' count at +0x3e
   (as a byte), the first byte's offset at +0x60, then each plane from +0x80 (0x80 apart: its
   offset +8, size +0x18, width +0x20, height +0x28, row +0x30, bytes per element +0x38).
   macOS 14's driver writes a 512-byte compact descriptor instead (allocation +0x10, width
   and height << 8 at +0x14 and +0x18, row +0x1c, the count +0x24, each plane from +0x40,
   0x40 apart: its base +0x08, offset +0x0c, size +0x10, width and height << 8 at +0x14 and
   +0x18, row +0x1c, bytes per element +0x20). */
int hv_vtdec_surface_descriptor(const uint8_t *desc, uint32_t len, int compact,
                                 HvVtdecSurface *out) {
    if (!desc || !out) return 0;
    memset(out, 0, sizeof *out);
    if (len < (compact ? 0x200u : 0x400u)) return 0;
    uint32_t fourcc = desc_u32(desc + 4), list = desc_u32(desc), first = 0, planes;
    uint64_t alloc, width, height, row;
    if (compact) {
        alloc = desc_u32(desc + 0x10);
        width = desc_u32(desc + 0x14) >> 8;
        height = desc_u32(desc + 0x18) >> 8;
        row = desc_u32(desc + 0x1c);
        planes = desc_u32(desc + 0x24);
    } else {
        alloc = desc_u64(desc + 0x18);
        width = desc_u64(desc + 0x20);
        height = desc_u64(desc + 0x28);
        row = desc_u64(desc + 0x30);
        first = desc_u32(desc + 0x60);
        planes = desc[0x3e];
    }
    if (!(list & 1) || !alloc || !width || !height || width > 0x7fffffffull ||
        height > 0x7fffffffull || planes > 4)
        return 0;
    if (alloc > UINT64_MAX - first - 0x3fffull) return 0;
    uint64_t length = (alloc + first + 0x3fffull) & ~0x3fffull;
    uint64_t npages = length >> 14;
    if (!npages || npages > 4096ull * 4096ull) return 0;
    out->fourcc = fourcc;
    out->width = (uint32_t)width;
    out->height = (uint32_t)height;
    out->first = first;
    out->length = length;
    out->npages = npages;
    out->page_list = list;
    out->planes = planes > 2 ? 2 : planes;
    for (uint32_t i = 0; i < out->planes; i++) {
        uint64_t off, size, w, h, plane_row;
        if (compact) {
            const uint8_t *cp = desc + 0x40 + i * 0x40;
            uint32_t base = desc_u32(cp + 0x08);
            off = desc_u32(cp + 0x0c);
            size = desc_u32(cp + 0x10);
            w = desc_u32(cp + 0x14) >> 8;
            h = desc_u32(cp + 0x18) >> 8;
            plane_row = desc_u32(cp + 0x1c);
            /* The plane's first visible pixel: a decoder's buffers may carry extended pixels
               before the picture (the older driver's base offset). */
            if (base > off && base - off < size) size -= base - off, off = base;
        } else {
            const uint8_t *pl = desc + 0x80 + i * 0x80;
            off = desc_u64(pl + 8);
            size = desc_u64(pl + 0x18);
            w = desc_u64(pl + 0x20);
            h = desc_u64(pl + 0x28);
            plane_row = desc_u64(pl + 0x30);
        }
        (void)size;
        if (!plane_row || !w || !h || w > 0x7fffffffull || h > 0x7fffffffull) return 0;
        if (off > alloc || h > (alloc - off) / plane_row) return 0;
        out->plane[i].offset = off;
        out->plane[i].row = plane_row;
        out->plane[i].width = (uint32_t)w;
        out->plane[i].height = (uint32_t)h;
    }
    if (!out->planes && row && width && height) {
        out->plane[0].offset = 0;
        out->plane[0].row = row;
        out->plane[0].width = (uint32_t)width;
        out->plane[0].height = (uint32_t)height;
    }
    return 1;
}

/* A guest surface's two-plane format, as its IOSurface fourcc names it: the sample's bits and
   range (full or video), and the chroma's subsampling across and down (the source picture is
   4:2:0, so its chroma is duplicated where the destination has fewer chroma samples). */
typedef struct VtLentFormat {
    uint32_t fourcc;
    uint8_t bits, full, across, down;
} VtLentFormat;

static const VtLentFormat vt_lent_formats[] = {
    {VT_FOURCC('x', '4', '2', '0'), 10, 0, 2, 2}, /* x420: 10-bit 4:2:0, video range */
    {VT_FOURCC('x', 'f', '2', '0'), 10, 1, 2, 2}, /* xf20: 10-bit 4:2:0, full range */
    {VT_FOURCC('4', '2', '0', 'v'), 8, 0, 2, 2},  /* 420v: 8-bit 4:2:0, video range */
    {VT_FOURCC('4', '2', '0', 'f'), 8, 1, 2, 2},  /* 420f: 8-bit 4:2:0, full range */
    {VT_FOURCC('x', '4', '2', '2'), 10, 0, 2, 1}, /* x422: 10-bit 4:2:2, video range */
    {VT_FOURCC('x', 'f', '2', '2'), 10, 1, 2, 1}, /* xf22: 10-bit 4:2:2, full range */
    {VT_FOURCC('4', '2', '2', 'v'), 8, 0, 2, 1},  /* 422v: 8-bit 4:2:2, video range */
    {VT_FOURCC('4', '2', '2', 'f'), 8, 1, 2, 1},  /* 422f: 8-bit 4:2:2, full range */
    {VT_FOURCC('x', '4', '4', '4'), 10, 0, 1, 1}, /* x444: 10-bit 4:4:4, video range */
    {VT_FOURCC('x', 'f', '4', '4'), 10, 1, 1, 1}, /* xf44: 10-bit 4:4:4, full range */
    {VT_FOURCC('4', '4', '4', 'v'), 8, 0, 1, 1},  /* 444v: 8-bit 4:4:4, video range */
    {VT_FOURCC('4', '4', '4', 'f'), 8, 1, 1, 1},  /* 444f: 8-bit 4:4:4, full range */
};

static const VtLentFormat *vt_lent_format(uint32_t fourcc) {
    for (size_t i = 0; i < sizeof vt_lent_formats / sizeof vt_lent_formats[0]; i++)
        if (vt_lent_formats[i].fourcc == fourcc) return &vt_lent_formats[i];
    return NULL;
}

/* The 10-bit value of a little-endian 16-bit sample in `x420`: CoreVideo keeps its 10 bits in
   the high end (the low 6 zero), as the hardware decoder's buffer and our picture do. */
static uint16_t read10(const uint8_t *p) { return (uint16_t)(desc_u16(p) >> 6); }

static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

/* Rounds `num` / `den`, the sign kept (C's division truncates toward zero). */
static int round_div(int num, int den) {
    return num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den);
}

/* A 10-bit video-range sample as the destination format writes it: luma in 64..940 and
   chroma in 64..960 (512 neutral) become 8-bit video (16..235, 16..240, 128 neutral), 8-bit
   full (0..255), 10-bit video (unchanged) or 10-bit full (0..1023, 512 neutral). */
static uint16_t luma_to(const VtLentFormat *f, uint16_t v) {
    int out;
    if (f->bits == 10) out = f->full ? round_div(((int)v - 64) * 1023, 876) : (int)v;
    else out = f->full ? round_div(((int)v - 64) * 255, 876)
                       : 16 + round_div(((int)v - 64) * 219, 876);
    return (uint16_t)clamp_int(out, 0, f->bits == 10 ? 1023 : 255);
}

static uint16_t chroma_to(const VtLentFormat *f, uint16_t v) {
    int out;
    if (f->bits == 10) out = f->full ? 512 + round_div(((int)v - 512) * 1023, 896) : (int)v;
    else out = f->full ? 128 + round_div(((int)v - 512) * 255, 896)
                       : 128 + round_div(((int)v - 512) * 224, 896);
    return (uint16_t)clamp_int(out, 0, f->bits == 10 ? 1023 : 255);
}

/* A sample of the source picture's format `f` as a 10-bit video-range value: what luma_to and
   chroma_to take (luma 64..940, chroma 64..960 with 512 neutral). An x420 picture is already
   there; an 8-bit or full-range one (420f, 444f) is mapped back. */
static uint16_t luma10_of(const VtLentFormat *f, uint16_t v) {
    int out;
    if (f->bits == 10) out = f->full ? 64 + round_div((int)v * 876, 1023) : (int)v;
    else out = f->full ? 64 + round_div((int)v * 876, 255)
                       : 64 + round_div(((int)v - 16) * 876, 219);
    return (uint16_t)clamp_int(out, 64, 940);
}

static uint16_t chroma10_of(const VtLentFormat *f, uint16_t v) {
    int out;
    if (f->bits == 10) out = f->full ? 512 + round_div(((int)v - 512) * 896, 1023) : (int)v;
    else out = f->full ? 512 + round_div(((int)v - 128) * 896, 255)
                       : 512 + round_div(((int)v - 128) * 896, 224);
    return (uint16_t)clamp_int(out, 64, 960);
}

/* The luma sample at (x, y) of `pic` as a 10-bit video-range value: the log's lit count. */
static uint32_t picture_luma10(const HvVtdecPicture *pic, uint32_t x, uint32_t y) {
    const VtLentFormat *f = vt_lent_format(pic->fourcc);
    if (!f) return 0;
    const uint8_t *p = pic->luma + (size_t)y * pic->luma_pitch + (size_t)x * (f->bits == 10 ? 2 : 1);
    return luma10_of(f, f->bits == 10 ? read10(p) : *p);
}

/* Writes the picture (or its region) into the surface `s`, the guest's own layout. A picture
   already in the surface's format is copied row for row; any other format is converted (the
   wallpaper's tiles are 444f: 8-bit 4:4:4 full range, its chroma duplicated from 4:2:0; a 420f
   tile is 8-bit 4:2:0 full, its range mapped from the decoder's video range). */
static int write_lent_surface(HvVtdec *d, const HvVtdecSurface *s, uint64_t surface,
                               const HvVtdecPicture *pic, const HvVtdecRegion *region, int log) {
    const VtLentFormat *f = vt_lent_format(s->fourcc);
    static int said_format;
    if (!f) {
        char fc[5];
        hv_vtdec_fourcc_str(s->fourcc, fc);
        if (log && said_format++ < 4)
            fprintf(stderr, "vtdec: the lent surface %llu is '%s', not a format this host writes "
                            "(the picture stays on the host)\n", (unsigned long long)surface, fc);
        return 0;
    }
    const VtLentFormat *src = vt_lent_format(pic->fourcc);
    if (!src) {
        char pc[5];
        hv_vtdec_fourcc_str(pic->fourcc, pc);
        static int said_picture;
        if (log && said_picture++ < 4)
            fprintf(stderr, "vtdec: the picture is '%s', not a planar format this host writes "
                            "(the picture stays on the host)\n", pc);
        return 0;
    }
    uint32_t sx = region ? region->source_x : 0, sy = region ? region->source_y : 0;
    uint32_t dx = region ? region->x : 0, dy = region ? region->y : 0;
    uint32_t w = region ? region->width : pic->width, h = region ? region->height : pic->height;
    const char *why = NULL;
    if (!w || !h) why = "an empty region";
    else if (sx > pic->width || sy > pic->height || w > pic->width - sx || h > pic->height - sy)
        why = "a region past the picture";
    else if (dx > s->width || dy > s->height || w > s->width - dx || h > s->height - dy)
        why = "a region past the surface";
    else if (region && ((sx | sy | dx | dy) & 1)) why = "a region off the chroma pairs";
    else if (s->planes < 2) why = "a surface of fewer than two planes";
    uint32_t wc = (w + f->across - 1) / f->across, hc = (h + f->down - 1) / f->down;
    uint32_t pix = f->bits == 10 ? 2 : 1, pair = 2 * pix;
    uint32_t cx = dx / f->across, cy = dy / f->down;
    if (!why && ((dx % f->across) || (dy % f->down))) why = "a region off the chroma samples";
    if (!why && (dx + w > s->plane[0].width || dy + h > s->plane[0].height))
        why = "a region past the luma plane";
    else if (!why && (cx + wc > s->plane[1].width || cy + hc > s->plane[1].height))
        why = "a region past the chroma plane";
    else if (!why && s->plane[0].row < (uint64_t)(dx + w) * pix)
        why = "a luma row shorter than the region";
    else if (!why && s->plane[1].row < (uint64_t)(cx + wc) * pair)
        why = "a chroma row shorter than the region";
    uint32_t scw = (pic->width + src->across - 1) / src->across;
    uint32_t sch = (pic->height + src->down - 1) / src->down;
    if (!why && ((sx + w - 1) / src->across >= scw || (sy + h - 1) / src->down >= sch))
        why = "a region past the picture's chroma plane";
    if (why) {
        static int said_region;
        if (log && said_region++ < 4)
            fprintf(stderr, "vtdec: a %ux%u picture is not written into the guest's %ux%u surface "
                            "%llu: %s\n", pic->width, pic->height, s->width, s->height,
                    (unsigned long long)surface, why);
        return 0;
    }
    int direct = src->fourcc == f->fourcc;
    uint8_t *row = NULL;
    if (direct) {
        /* The same format: luma and chroma rows are copied as they are, a region at its place in
           the surface. */
        uint32_t spx = src->bits == 10 ? 2 : 1, spair = 2 * spx;
        for (uint32_t r = 0; r < h; r++) {
            const uint8_t *rsrc = pic->luma + (size_t)(sy + r) * pic->luma_pitch + (size_t)sx * spx;
            uint64_t at = s->first + s->plane[0].offset + (uint64_t)(dy + r) * s->plane[0].row +
                          (uint64_t)dx * pix;
            if (!d->lent.write(d->lent.ctx, s, at, rsrc, (uint64_t)w * pix)) goto failed;
        }
        for (uint32_t r = 0; r < hc; r++) {
            const uint8_t *crsrc = pic->chroma + (size_t)(sy / src->down + r) * pic->chroma_pitch +
                                   (size_t)(sx / src->across) * spair;
            uint64_t at = s->first + s->plane[1].offset + (uint64_t)(cy + r) * s->plane[1].row +
                          (uint64_t)cx * pair;
            if (!d->lent.write(d->lent.ctx, s, at, crsrc, (uint64_t)wc * pair)) goto failed;
        }
        return 1;
    }
    /* Converted: the tables make the pixel loop two lookups a sample. A row is built in host
       memory and written through the surface's pages. */
    uint16_t luma[1024], chroma[1024];
    for (unsigned v = 0; v < 1024; v++) {
        luma[v] = luma_to(f, (uint16_t)v);
        chroma[v] = chroma_to(f, (uint16_t)v);
    }
    uint64_t lrow = (uint64_t)w * pix, crow = (uint64_t)wc * pair, room = lrow > crow ? lrow : crow;
    row = malloc((size_t)(room ? room : 1));
    if (!row) return 0;
    uint32_t spix = src->bits == 10 ? 2 : 1;
    for (uint32_t r = 0; r < h; r++) {
        const uint8_t *rsrc = pic->luma + (size_t)(sy + r) * pic->luma_pitch + (size_t)sx * spix;
        if (f->bits == 10) {
            for (uint32_t x = 0; x < w; x++) {
                uint16_t v = src->bits == 10 ? read10(rsrc + (size_t)x * 2) : rsrc[x];
                md_put16(row + (size_t)x * 2, (uint16_t)(luma[luma10_of(src, v)] << 6));
            }
        } else {
            for (uint32_t x = 0; x < w; x++) {
                uint16_t v = src->bits == 10 ? read10(rsrc + (size_t)x * 2) : rsrc[x];
                row[x] = (uint8_t)luma[luma10_of(src, v)];
            }
        }
        uint64_t at = s->first + s->plane[0].offset + (uint64_t)(dy + r) * s->plane[0].row +
                      (uint64_t)dx * pix;
        if (!d->lent.write(d->lent.ctx, s, at, row, lrow)) goto failed;
    }
    for (uint32_t r = 0; r < hc; r++) {
        uint32_t srow = (sy + r * f->down) / src->down;
        const uint8_t *csrc = pic->chroma + (size_t)srow * pic->chroma_pitch;
        for (uint32_t x = 0; x < wc; x++) {
            uint32_t scol = (sx + x * f->across) / src->across;
            uint16_t s0, s1;
            if (src->bits == 10) {
                s0 = chroma10_of(src, read10(csrc + (size_t)scol * 4));
                s1 = chroma10_of(src, read10(csrc + (size_t)scol * 4 + 2));
            } else {
                s0 = chroma10_of(src, csrc[(size_t)scol * 2]);
                s1 = chroma10_of(src, csrc[(size_t)scol * 2 + 1]);
            }
            uint16_t cb = chroma[s0], cr = chroma[s1];
            if (f->bits == 10) {
                md_put16(row + (size_t)x * 4, (uint16_t)(cb << 6));
                md_put16(row + (size_t)x * 4 + 2, (uint16_t)(cr << 6));
            } else {
                row[(size_t)x * 2] = (uint8_t)cb;
                row[(size_t)x * 2 + 1] = (uint8_t)cr;
            }
        }
        uint64_t at = s->first + s->plane[1].offset + (uint64_t)(cy + r) * s->plane[1].row +
                      (uint64_t)cx * pair;
        if (!d->lent.write(d->lent.ctx, s, at, row, crow)) goto failed;
    }
    free(row);
    return 1;
failed: {
        static int said_write;
        if (log && said_write++ < 4)
            fprintf(stderr, "vtdec: the guest's surface %llu could not be written (a page is not in "
                            "guest RAM, or is absent)\n", (unsigned long long)surface);
        free(row);
        return 0;
    }
}
int hv_vtdec_write_lent(HvVtdec *d, uint64_t surface, const HvVtdecPicture *pic,
                         const HvVtdecRegion *region, int log) {
    if (!d || !d->lent.open || !d->lent.write || !pic || !surface) return 0;
    HvVtdecSurface s;
    memset(&s, 0, sizeof s);
    if (!d->lent.open(d->lent.ctx, surface, &s)) {
        static int said_open;
        if (log && said_open++ < 4)
            fprintf(stderr, "vtdec: the guest's surface %llu has no descriptor in the PVG mapper "
                            "(the picture stays on the host)\n", (unsigned long long)surface);
        return 0;
    }
    int written = write_lent_surface(d, &s, surface, pic, region, log);
    if (d->lent.close) d->lent.close(d->lent.ctx, &s);
    if (written && d->lent.wrote) d->lent.wrote(d->lent.ctx, surface);
    return written;
}
int hv_vtdec_lent_format(HvVtdec *d, uint64_t surface, uint32_t *fourcc) {
    if (!d || !fourcc || !surface || !d->lent.open) return 0;
    HvVtdecSurface s;
    memset(&s, 0, sizeof s);
    if (!d->lent.open(d->lent.ctx, surface, &s)) return 0;
    *fourcc = s.fourcc;
    if (d->lent.close) d->lent.close(d->lent.ctx, &s);
    return 1;
}

/* Dpba: the attributes the guest's buffers are to have. The format is the one the host's
   decoder gives its picture in — `x420`, two planes, 10-bit 4:2:0 — so a picture copied into an
   `x420` guest's surface needs no conversion, and the two-plane format is what the guest's
   windows expect. IOSurfaceProperties asks for IOSurface backing: the guest names the
   IOSurface in its `subs` atom, and the host finds its pages through the PVG mapper; the
   alignments are Apple's measured ones (reims-vgpu's output_row_alignment): 512-byte rows and
   4 KB planes for a picture whose height is a multiple of 8. */
uint32_t hv_vtdec_build_dpba(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint32_t fourcc,
                             uint32_t width, uint32_t height) {
    if (!buf || cap < VT_HEADER_SIZE || !session_uuid) return 0;
    uint32_t at = build_header(buf, cap, "Dpba", 0, session_uuid, 0);
    if (!at) return 0;
    const HvPVal *formats[1] = {hv_p_int((int64_t)fourcc)};
    HvPVal *format_array = hv_p_arr(formats, 1);
    HvPEntry surface[1] = {{"IOSurfaceProperties", hv_p_dict(NULL, 0)}};
    HvPVal *surface_dict = hv_p_dict(surface, 1);
    HvPEntry attr[6] = {
        {"PixelFormatType", format_array},
        {"Width", hv_p_int((int64_t)width)},
        {"Height", hv_p_int((int64_t)height)},
        {"IOSurfaceProperties", surface_dict},
        {"BytesPerRowAlignment", hv_p_int((int64_t)hv_vtdec_frame_row_alignment(height))},
        {"PlaneAlignment", hv_p_int(4096)},
    };
    HvPVal *attrs = hv_p_dict(attr, 6);
    uint32_t n = attrs ? append_param_plist(buf, cap, at, VT_K_PBA, attrs) : 0;
    hv_p_free(attrs); /* it owns its children: the formats, the surface dict */
    return n ? at + n : 0;
}

uint32_t hv_vtdec_build_dbuf(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req,
                             int64_t frame) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    uint32_t at = build_header(buf, cap, "Dbuf", VT_FLAG_HOST_EXPECTS_REPLY, session_uuid, req);
    if (!at) return 0;
    uint32_t n = append_param_s64(buf, cap, at, VT_K_FRM, frame);
    return n ? at + n : 0;
}

uint32_t hv_vtdec_build_demt(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid, uint64_t req,
                             int64_t frame, int32_t status, uint32_t info, const uint8_t *buf_uuid,
                             int has_buf_uuid) {
    if (!buf || cap < VT_HEADER_SIZE) return 0;
    uint32_t at = build_header(buf, cap, "Demt", VT_FLAG_HOST_EXPECTS_REPLY, session_uuid, req);
    if (!at) return 0;
    uint32_t n = append_param_s64(buf, cap, at, VT_K_FRM, frame);
    if (!n) return 0;
    at += n;
    n = append_param_s32(buf, cap, at, VT_K_ERR, status);
    if (!n) return 0;
    at += n;
    n = append_param_u32(buf, cap, at, VT_K_INF, info);
    if (!n) return 0;
    at += n;
    if (has_buf_uuid && buf_uuid) {
        n = append_param_uuid(buf, cap, at, VT_K_UUI, buf_uuid);
        if (!n) return 0;
        at += n;
    }
    return at;
}

uint32_t hv_vtdec_build_dfub(uint8_t *buf, uint32_t cap, const uint8_t *session_uuid,
                             const uint8_t *uuids, uint32_t n) {
    if (!buf || cap < VT_HEADER_SIZE || !uuids || !n) return 0;
    uint32_t at = build_header(buf, cap, "Dfub", 0, session_uuid, 0);
    if (!at) return 0;
    uint32_t got = append_param_uuid_array(buf, cap, at, VT_K_UIP, uuids, n);
    return got ? at + got : 0;
}

uint32_t hv_vtdec_build_rels(uint8_t *buf, uint32_t cap, const uint64_t *ids, uint32_t n) {
    uint32_t size = 8 + 8 * n;
    if (!buf || cap < size || !ids) return 0;
    be32put(buf, size);
    memcpy(buf + 4, "rels", 4);
    for (uint32_t i = 0; i < n; i++) be64put(buf + 8 + 8 * i, ids[i]);
    return size;
}

/* --- the answers ---
   The decoder list holds what hv_vtdec_hardware() decodes, in the keys and shapes Apple's hardware
   decoders' entries have (reims-vgpu's lists.rs, measured on macOS 27): the guest registers each as
   paravirtualized:<ID> and asks for its capabilities by the codec. A create of a codec the list
   holds opens a session and is refused in its `,err` where not, as a host with no decoder of it
   refuses it; the guest then keeps its software path for that codec. */

static const uint32_t h264_profiles[] = {66, 77, 100}; /* baseline, main, high */
static const char *const h264_keys[] = {"66", "77", "100"};
static const uint32_t hevc_profiles[] = {1, 2}; /* main, main 10 */
static const char *const hevc_keys[] = {"1", "2"};
#define H264_MAX_LEVEL 52 /* level_idc 5.2 */
#define HEVC_MAX_LEVEL 153

static HvPVal *empty_array(void) {
    return hv_p_arr(NULL, 0);
}

static HvPVal *empty_dict(void) {
    return hv_p_dict(NULL, 0);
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

/* The decoder list: what the host decodes, or nothing with HV_VTDEC_LIST=0. */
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

/* The codec a fourcc names, as the engine numbers it, or -1. */
static int codec_of(uint32_t fourcc) {
    char w[4];
    w[0] = (char)(fourcc >> 24), w[1] = (char)(fourcc >> 16), w[2] = (char)(fourcc >> 8),
    w[3] = (char)fourcc;
    if (!memcmp(w, "avc1", 4) || !memcmp(w, "avc3", 4)) return HV_VTDEC_H264;
    if (!memcmp(w, "hvc1", 4) || !memcmp(w, "hev1", 4)) return HV_VTDEC_HEVC;
    return -1;
}

/* A request's reply built and its length read back, or 0 with *status the guest sees for a reply
   that could not be built. */
static uint32_t built(HvVtdecReply *r, int32_t *status) {
    uint32_t n = hv_vtdec_reply_end(r);
    if (!n) *status = HV_VTDEC_PARAMETER;
    return n;
}

/* The bare `rels` box: `id`'s surface is the host's no longer. The guest's kext holds each
   surface it lends until the host lets go of it (the reference host releases one once the
   frame's or tile's emit is out, its answer read), so a surface never released is one the
   guest's buffer pool never sees again. */
static void send_rels(HvVtdec *d, uint64_t id) {
    if (!d || d->probe || !id) return;
    uint8_t box[24];
    uint32_t n = hv_vtdec_build_rels(box, sizeof box, &id, 1);
    if (n) hv_vtdec_send(d, box, n);
}

/* `Dfub`: the buffer `uuid` was let go of unemitted. */
static void send_dfub(HvVtdec *d, const uint8_t *session_uuid, const uint8_t *uuid) {
    if (!d || d->probe || !uuid) return;
    uint8_t dfub[256];
    uint32_t n = hv_vtdec_build_dfub(dfub, sizeof dfub, session_uuid, uuid, 1);
    if (n) hv_vtdec_send(d, dfub, n);
}

static int answer_list(HvVtdec *d, const HvVtdecMsg *m, uint32_t key, int32_t *status, uint8_t *out,
                       uint32_t cap, uint32_t *out_len) {
    uint32_t ver = 0;
    if (hv_vtdec_msg_u32(m, VT_K_VER, &ver) != 1) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    HvPVal *list = key == VT_K_DEC ? decoder_list(d) : empty_array();
    if (!list) {
        *status = HV_VTDEC_PARAMETER;
        return 0;
    }
    hv_vtdec_reply_plist(&r, key, list);
    hv_p_free(list);
    hv_vtdec_reply_u32(&r, VT_K_VER, HV_VTDEC_PROTOCOL_VERSION);
    *out_len = built(&r, status);
    return *out_len != 0;
}

static int answer_dcap(HvVtdec *d, const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    int32_t cod = 0;
    if (hv_vtdec_msg_s32(m, VT_K_COD, &cod) != 1) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    HvPVal *caps = capabilities_for(d, (uint32_t)cod);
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
    if (hv_vtdec_msg_u32(m, VT_K_VER, &ver) != 1) {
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

/* A create's reply with `err` in its ,err, then the version and the host's info, as Apple's host
   answers a create: the guest fails its create on the ,err and a zero one opens the session. */
static int answer_create(const HvVtdecMsg *m, int32_t err, int needs_codec, int32_t *status,
                         uint8_t *out, uint32_t cap, uint32_t *out_len, uint32_t *guest_ver) {
    int32_t cod = 0;
    uint32_t ver = 0;
    if (needs_codec && hv_vtdec_msg_s32(m, VT_K_COD, &cod) != 1) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (hv_vtdec_msg_u32(m, VT_K_VER, &ver) != 1) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (needs_codec && cod == 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (guest_ver) *guest_ver = ver;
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

/* `,err` alone: what a session's message is answered with where the host carries nothing out. */
static int answer_err(const HvVtdecMsg *m, int32_t err, int32_t *status, uint8_t *out, uint32_t cap,
                      uint32_t *out_len) {
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    hv_vtdec_reply_s32(&r, VT_K_ERR, err);
    *out_len = built(&r, status);
    return *out_len != 0;
}

/* A `,key` property of dcop and dset, which must be an `=pls` string: 1 with it in out, 0 absent,
   -1 not a string. */
static int property_key(const HvVtdecMsg *m, char *out, uint32_t cap) {
    const uint8_t *pls;
    uint32_t n;
    int r = hv_vtdec_msg_plist(m, VT_K_KEY, &pls, &n);
    if (r != 1) return r;
    if (!n) return 0;
    return hv_p_top_string(pls, n, out, cap) ? 1 : -1;
}

/* dsup: the properties the decoder has, each with an empty description. */
static int answer_dsup(const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    HvPEntry sup[3] = {
        {"UsingHardwareAcceleratedVideoDecoder", empty_dict()},
        {"RealTime", empty_dict()},
        {"MaximizePowerEfficiency", empty_dict()},
    };
    HvPVal *dict = hv_p_dict(sup, 3);
    if (!dict) {
        *status = HV_VTDEC_PARAMETER;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
    hv_vtdec_reply_plist(&r, VT_K_SUP, dict);
    hv_p_free(dict);
    *out_len = built(&r, status);
    return *out_len != 0;
}

/* dcop: a property's value. UsingHardwareAcceleratedVideoDecoder is true (the guest asked this
   host's paravirtual decoder, which only exists where the host decodes); the power properties
   answer false, as one never set; any other is unsupported. */
static int answer_dcop(HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    char key[128];
    int k = property_key(m, key, sizeof key);
    if (k < 0) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    int32_t err = HV_VTDEC_PROPERTY_NOT_SUPPORTED;
    HvPVal *val = NULL;
    if (k == 1 && !strcmp(key, "UsingHardwareAcceleratedVideoDecoder")) {
        err = HV_VTDEC_NO_ERROR, val = hv_p_bool(1);
    } else if (k == 1 && (!strcmp(key, "RealTime") || !strcmp(key, "MaximizePowerEfficiency"))) {
        err = HV_VTDEC_NO_ERROR, val = hv_p_bool(0);
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    hv_vtdec_reply_s32(&r, VT_K_ERR, err);
    if (val) hv_vtdec_reply_plist(&r, VT_K_VAL, val);
    hv_p_free(val);
    *out_len = built(&r, status);
    return *out_len != 0;
}

/* dset: sets a property. UsingHardwareAcceleratedVideoDecoder is read-only, any other but the
   power pair is unsupported. A `,key` that is not a string, or one the guest keeps for itself
   ("Paravirtualized"), is malformed and gets no reply. */
static int answer_dset(const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    char key[128];
    int k = property_key(m, key, sizeof key);
    if (k != 1) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    if (!strcmp(key, "Paravirtualized")) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    int32_t err = HV_VTDEC_PROPERTY_NOT_SUPPORTED;
    if (!strcmp(key, "UsingHardwareAcceleratedVideoDecoder")) err = HV_VTDEC_PROPERTY_READ_ONLY;
    else if (!strcmp(key, "RealTime") || !strcmp(key, "MaximizePowerEfficiency"))
        err = HV_VTDEC_NO_ERROR;
    return answer_err(m, err, status, out, cap, out_len);
}

/* dmul: a set of properties at once, which this host does not carry out: unimplemented, where the
   guest sent any property but its own, malformed (no reply) where it sent none. */
static int answer_dmul(const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    const uint8_t *pls;
    uint32_t n;
    if (hv_vtdec_msg_plist(m, VT_K_PRO, &pls, &n) != 1 || !n) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    return answer_err(m, HV_VTDEC_UNIMPLEMENTED, status, out, cap, out_len);
}

/* The `,fds` of a message, read: the codec at +4, the width at +32 and the height at +34 (the
   QuickTime ImageDescription's big-endian fields, after its 86-byte header). 0 when absent or too
   short to be one. */
static int read_format_description(const HvVtdecMsg *m, const uint8_t **fds, uint32_t *len,
                                   uint32_t *codec, uint32_t *w, uint32_t *h) {
    *fds = NULL, *len = 0;
    const uint8_t *p;
    uint32_t n;
    uint32_t at = 0;
    int found = 0;
    while (m->p && m->p_len - at >= 8) {
        uint32_t size = be32(m->p + at);
        if (size < 8 || size > m->p_len - at) return 0;
        if (be32(m->p + at + 4) == VT_PARAM_MAGIC && be32(m->p + at + 8) == VT_K_FDS &&
            be32(m->p + at + 12) == VT_T_FDS) {
            p = m->p + at + VT_PARAM_HEADER_SIZE;
            n = size - VT_PARAM_HEADER_SIZE;
            if (n < VT_FD_HEADER_SIZE) return 0;
            *fds = p, *len = n;
            *codec = be32(p + 4);
            *w = be16(p + 32);
            *h = be16(p + 34);
            found = 1;
            break;
        }
        at += size;
    }
    return found;
}

/* dsta: the session's format description. Taken where the host's hardware decoder decodes its
   codec; refused (unsupported data format) where it has none, or the codec is not one it knows:
   the guest's VideoToolbox then decodes the stream in software. Taken, it sends Dpba (the
   attributes its output buffers are to have) and lets the frames come. */
static int answer_dsta(HvVtdec *d, const HvVtdecMsg *m, int32_t *status, uint8_t *out, uint32_t cap,
                       uint32_t *out_len) {
    int si = hv_vtdec_session_find(d, m->uuid);
    if (si < 0) {
        *status = HV_VTDEC_SESSION_NOT_FOUND;
        return 0;
    }
    const uint8_t *fds;
    uint32_t fd_len, codec = 0, w = 0, h = 0;
    int have = read_format_description(m, &fds, &fd_len, &codec, &w, &h);
    int32_t err = HV_VTDEC_NO_ERROR;
    if (!have) {
        err = HV_VTDEC_VIDEO_DECODER_UNSUPPORTED_DATA_FORMAT;
    } else {
        int known = codec_of(codec);
        if (known < 0) {
            err = HV_VTDEC_VIDEO_DECODER_UNSUPPORTED_DATA_FORMAT;
        } else if (!(hv_vtdec_hardware() & (1 << known))) {
            err = HV_VTDEC_VIDEO_DECODER_UNSUPPORTED_DATA_FORMAT;
        } else {
            free(d->sessions[si].fd);
            d->sessions[si].fd = NULL;
            d->sessions[si].fd_len = 0;
            session_drop_frames(d, &d->sessions[si]);
            hv_vtdec_decode_forget((HvVtdecDecode *)d->decode, si);
            d->sessions[si].fd = malloc(fd_len);
            if (d->sessions[si].fd) {
                memcpy(d->sessions[si].fd, fds, fd_len);
                d->sessions[si].fd_len = fd_len;
                d->sessions[si].codec = known;
                d->sessions[si].width = w;
                d->sessions[si].height = h;
                d->sessions[si].started = 1;
                /* Dpba first: the guest makes its output buffers from it, and must have it
                   before it answers a Dbuf. It goes out ahead of the reply. x420 is the
                   two-plane format the guest's own software decoder lands this stream in (the
                   log's `VTDecoderXPCService` decodes into one), so a buffer made from it is
                   what the guest's video layers already expect. */
                uint8_t dpba[1024];
                uint32_t n = hv_vtdec_build_dpba(dpba, sizeof dpba, m->uuid,
                                                 VT_FOURCC('x', '4', '2', '0'), w, h);
                if (n) hv_vtdec_send(d, dpba, n);
            } else {
                err = HV_VTDEC_PARAMETER;
            }
        }
    }
    if (err != HV_VTDEC_NO_ERROR) d->sessions[si].started = 0;
    return answer_err(m, err, status, out, cap, out_len);
}

/* The `,sbf` of a dfrm: its bytes joined from every fragment (the device joined the messages
   first), the sample buffer's own little-endian atoms inside it. *got 1 when one came. */

/* The answer to a dfrm the host accepts: the error and info flags, built where the frame's decode
   call is to wait for it (the session's reply buffer, or a queued synchronous frame's). */
static uint32_t dfrm_held_reply(const HvVtdecMsg *m, uint8_t *buf, uint32_t cap, uint32_t inf) {
    HvVtdecReply rr;
    hv_vtdec_reply_begin(&rr, m, buf, cap);
    hv_vtdec_reply_s32(&rr, VT_K_ERR, HV_VTDEC_NO_ERROR);
    hv_vtdec_reply_u32(&rr, VT_K_INF, inf);
    return hv_vtdec_reply_end(&rr);
}

/* dfrm: a sample to decode. With no decoder started it is answered NO_DECODER and nothing else
   happens, as the reference host answers one. With one started the host asks the guest for an output
   buffer (`Dbuf`) and answers at once; the frame is emitted when the guest answers. A frame the
   guest sends while the one before still waits for its buffer is kept behind it (`later`, the guest's
   VideoToolbox keeps several decodes in flight: its `dfrm` is answered before the frame is done),
   and a frame past HV_VTDEC_LATER_BYTES of them fails at once (`Demt` with
   kVTVideoDecoderBadDataErr, no buffer). `sbf`
   is the sample buffer's bytes (the message's `,sbf`, joined from its fragments): this takes
   ownership of them. One buffer a session is asked for, so a guest's lending pool cannot run dry. */
static int answer_dfrm(HvVtdec *d, const HvVtdecMsg *m, uint8_t *sbf, uint32_t sbf_len,
                       int32_t *status, uint8_t *out, uint32_t cap, uint32_t *out_len) {
    int si = hv_vtdec_session_find(d, m->uuid);
    if (si < 0) {
        free(sbf);
        *status = HV_VTDEC_SESSION_NOT_FOUND;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    if (!d->sessions[si].started) {
        free(sbf);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_DECODER);
        hv_vtdec_reply_u32(&r, VT_K_INF, 0);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    int64_t frm = 0;
    (void)hv_vtdec_msg_s64(m, VT_K_FRM, &frm);
    uint32_t dfl = 0;
    (void)hv_vtdec_msg_u32(m, VT_K_DFL, &dfl);
    if (!sbf || !sbf_len) {
        /* a frame with no sample buffer reads as no message at all: malformed, no reply (the
           reference host counts it unread) */
        free(sbf);
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    uint32_t inf = (dfl & 1) ? 1u : 0u; /* kVTDecodeInfo_Asynchronous */
    HvVtdecSession *s = &d->sessions[si];
    if (s->sbf) {
        /* a frame is still waiting for its buffer: this one follows it in the session's order.
           The queue takes every frame that comes until it holds HV_VTDEC_LATER_BYTES of sample
           buffers: dropping one here would take it out of the hardware decoder's reference
           frames, and every frame after it would fail. */
        if (s->later_bytes + sbf_len <= HV_VTDEC_LATER_BYTES && later_room(s)) {
            int li = s->nlater;
            s->later[li].sbf = sbf;
            s->later[li].sbf_len = sbf_len;
            s->later[li].frame_id = frm;
            s->later[li].info_flags = inf;
            s->later[li].reply_len = 0;
            if (!(inf & 1))
                s->later[li].reply_len =
                    dfrm_held_reply(m, s->later[li].reply_buf, sizeof s->later[li].reply_buf, inf);
            s->nlater++;
            s->later_bytes += sbf_len;
            if (s->later[li].reply_len) {
                *status = HV_VTDEC_NO_ERROR;
                *out_len = 0;
                return 1;
            }
        } else {
            free(sbf);
            uint64_t req = ++d->next_req_id;
            if (!d->next_req_id) d->next_req_id = 1;
            uint8_t demt[512];
            uint32_t n = hv_vtdec_build_demt(demt, sizeof demt, m->uuid, req, frm,
                                             HV_VTDEC_VIDEO_DECODER_BAD_DATA, 0, NULL, 0);
            if (n) hv_vtdec_send(d, demt, n);
        }
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
        hv_vtdec_reply_u32(&r, VT_K_INF, inf);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    s->sbf = sbf;
    s->sbf_len = sbf_len;
    s->frame_id = frm;
    s->info_flags = inf;
    uint64_t req = ++d->next_req_id;
    if (!d->next_req_id) d->next_req_id = 1;
    s->req_id = (uint32_t)req;
    uint8_t dbuf[256];
    uint32_t n = hv_vtdec_build_dbuf(dbuf, sizeof dbuf, m->uuid, req, frm);
    if (n) hv_vtdec_send(d, dbuf, n);
    s->pending = 1;
    s->lent = 0;
    s->dbuf_at = hv_vtdec_now_ms();
    if (!(inf & 1)) {
        /* A synchronous frame: its answer waits for the frame's emit, as the reference host
           orders it -- the guest's VideoToolbox is to see the decoded frame's callback before
           its decode call returns, which an answer sent at once takes from it (a tile's path
           shows the order that works: its emit goes before its reply). Built now, sent after
           the frame's `Demt` or its failure. The slot still says no error: the message was
           taken, and the answer comes on queue 1. */
        s->reply_len = dfrm_held_reply(m, s->reply_buf, sizeof s->reply_buf, inf);
        if (s->reply_len) {
            *status = HV_VTDEC_NO_ERROR;
            *out_len = 0;
            return 1;
        }
        s->reply_len = 0; /* the answer did not fit: answered at once instead */
    }
    hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
    hv_vtdec_reply_u32(&r, VT_K_INF, s->info_flags);
    *out_len = built(&r, status);
    return *out_len != 0;
}

/* `have`'s format description carries the record (`hvcC`/`avcC`) of the codec it names: a tile
   stream without one has nothing the tiles' samples could be decoded with. */
static const uint8_t *image_extension(const uint8_t *fd, uint32_t len, const char *kind,
                                      uint32_t *out_len);

/* dsts: starts a tile session on the format description (the HEIC grid's path: the guest's CMPhoto
   decodes a still image's tiles, each a `dtil` into a region of an output buffer). Where the
   selected stream cannot be decoded or the knob is off, refused (kVTUnimplementedErr), and the
   guest's VideoToolbox decodes the image in software. Taken, it sends TDrs (the tile
   requirements Apple's hardware decoder names, measured in reims-vgpu) and lets the tiles come. */
static int answer_dsts(HvVtdec *d, const HvVtdecMsg *m, int32_t *status, uint8_t *out,
                       uint32_t cap, uint32_t *out_len) {
    int si = hv_vtdec_session_find(d, m->uuid);
    if (si < 0) {
        *status = HV_VTDEC_SESSION_NOT_FOUND;
        return 0;
    }
    if (!d->tiles_on) return answer_err(m, HV_VTDEC_UNIMPLEMENTED, status, out, cap, out_len);
    const uint8_t *fds;
    uint32_t fd_len, codec = 0, w = 0, h = 0;
    int have = read_format_description(m, &fds, &fd_len, &codec, &w, &h);
    int32_t err = HV_VTDEC_UNIMPLEMENTED;
    if (have) {
        int known = codec_of(codec);
        if (known >= 0 && (hv_vtdec_hardware() & (1 << known)) &&
            !image_extension(fds, fd_len, known == HV_VTDEC_H264 ? "avcC" : "hvcC", &(uint32_t){0})) {
            err = HV_VTDEC_VIDEO_DECODER_UNSUPPORTED_DATA_FORMAT;
        } else if (known >= 0 && (hv_vtdec_hardware() & (1 << known))) {
            free(d->sessions[si].tiles_fd);
            d->sessions[si].tiles_fd = NULL;
            d->sessions[si].tiles_fd_len = 0;
            d->sessions[si].tiles = 0;
            d->sessions[si].tiles_fd = malloc(fd_len);
            if (d->sessions[si].tiles_fd) {
                memcpy(d->sessions[si].tiles_fd, fds, fd_len);
                d->sessions[si].tiles_fd_len = fd_len;
                d->sessions[si].codec = known;
                d->sessions[si].width = w;
                d->sessions[si].height = h;
                d->sessions[si].tiles = 1;
                uint8_t tdrs[1024];
                uint32_t n = hv_vtdec_build_tdrs(tdrs, sizeof tdrs, m->uuid,
                                                 VT_FOURCC('x', '4', '2', '0'));
                if (n) hv_vtdec_send(d, tdrs, n);
                err = HV_VTDEC_NO_ERROR;
            } else {
                err = HV_VTDEC_PARAMETER;
            }
        }
    }
    return answer_err(m, err, status, out, cap, out_len);
}

/* dtil: one tile of a tile session: the sample buffer decodes with the host's hardware decoder
   into a picture of the stream's size, its region (`,tco`, `,tcd` and `,opb`) is written into
   the guest's surface the tile lent with the message (the element's writable segments past the
   4-byte slot, laid out as TDrs's attributes lay it out: x420, rows on 512 bytes and planes on
   4 KB pages), and it is emitted (TDem with the buffer's UUID and its status). A tile the
   guest lent no surface for, or one too small, stays on the host. The reply says noErr with
   `,inf` 0, as the reference host's does; the host's own TDem request is what reaches the
   pending outbox. */
static int answer_dtil(HvVtdec *d, const HvVtdecMsg *m, uint8_t *sbf, uint32_t sbf_len,
                       int32_t *status, uint8_t *out, uint32_t cap, uint32_t *out_len) {
    int si = hv_vtdec_session_find(d, m->uuid);
    if (si < 0) {
        free(sbf);
        *status = HV_VTDEC_SESSION_NOT_FOUND;
        return 0;
    }
    HvVtdecReply r;
    hv_vtdec_reply_begin(&r, m, out, cap);
    if (!d->sessions[si].tiles) {
        free(sbf);
        hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_DECODER);
        hv_vtdec_reply_u32(&r, VT_K_INF, 0);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    int64_t tile = 0;
    (void)hv_vtdec_msg_s64(m, VT_K_TIL, &tile);
    uint8_t buf_uuid[16];
    int has_uuid = hv_vtdec_msg_uuid(m, VT_K_UIU, buf_uuid) == 1;
    /* the tile's region: 0 when the message names none (no `,tcd`: the whole picture), 1 when
       its `,tco`, `,tcd` and `,opb` read (a point or origin left out is (0, 0), as reims-vgpu
       takes it), -1 when they do not */
    int have_region = 0;
    HvVtdecRegion region;
    memset(&region, 0, sizeof region);
    {
        int32_t origin[2] = {0, 0}, size[2] = {0, 0}, at[2] = {0, 0};
        int r0 = hv_vtdec_msg_pair(m, VT_K_TCO, VT_T_32P, &origin[0], &origin[1]);
        int r1 = hv_vtdec_msg_pair(m, VT_K_TCD, VT_T_32S, &size[0], &size[1]);
        int r2 = hv_vtdec_msg_pair(m, VT_K_OBP, VT_T_32P, &at[0], &at[1]);
        if (r0 < 0 || r1 < 0 || r2 < 0) have_region = -1;
        else if (r1 == 0) have_region = 0;
        else have_region = tile_region(origin, size, at, &region) ? 1 : -1;
    }
    HvVtdecSession *s = &d->sessions[si];
    int32_t terr = HV_VTDEC_VIDEO_DECODER_BAD_DATA;
    int picture = 0;
    if (!sbf || !sbf_len) {
        terr = HV_VTDEC_VIDEO_DECODER_BAD_DATA;
    } else if (!s->tiles_fd || !s->tiles_fd_len) {
        terr = HV_VTDEC_NO_DECODER;
    } else {
        /* the tile's access unit from the stream's record and the sample's sdat, with s->tiles_fd
           as the format description: the same builder as a frame's */
        HvVtdecSession tmp = *s;
        tmp.codec = s->codec;
        tmp.fd = s->tiles_fd;
        tmp.fd_len = s->tiles_fd_len;
        tmp.sbf = sbf;
        tmp.sbf_len = sbf_len;
        uint8_t *au = NULL;
        uint32_t au_len = hv_vtdec_annexb(&tmp, &au);
        uint32_t w = s->width, h = s->height;
        if (!au_len) {
            hv_vtdec_log(d, "a tile fails: no access unit (sample buffer %u bytes)", sbf_len);
            d->decode_failed++;
        } else if (!w || !h || w > 16384 || h > 16384) {
            hv_vtdec_log(d, "a tile fails: the stream's %ux%u picture is out of range", w, h);
            d->decode_failed++;
        } else {
            uint8_t *pixels = malloc(hv_vtdec_picture_bytes(w, h));
            if (!pixels) {
                hv_vtdec_log(d, "a tile fails: out of memory for a %ux%u picture", w, h);
                d->decode_failed++;
            } else {
                HvVtdecPicture pic;
                char derr[200] = "";
                /* the guest's surface format, so the hardware decodes into it directly when it
                   takes it (a wallpaper tile is HEVC 420f or 444f) */
                uint32_t guest_fourcc = 0;
                if (m->surface && d->lent.open)
                    (void)hv_vtdec_lent_format(d, m->surface, &guest_fourcc);
                if (hv_vtdec_decode_frame((HvVtdecDecode *)d->decode, si, s->codec, au, au_len, pixels,
                                           w, h, &pic, guest_fourcc, 1, derr, sizeof derr) != 0) {
                    hv_vtdec_log(d, "a tile fails: %s", derr);
                    d->decode_failed++;
                } else {
                    picture = 1;
                    d->decoded++;
                    int written = 0;
                    if (!d->probe) {
                        HvVtdecRegion whole;
                        memset(&whole, 0, sizeof whole);
                        whole.width = w, whole.height = h;
                        const HvVtdecRegion *where =
                            have_region == 0 ? &whole : have_region == 1 ? &region : NULL;
                        if (!where) {
                            hv_vtdec_log(d, "a tile is not written into the guest's surface: its region of the "
                                            "message does not read");
                        } else if (m->surface && d->lent.open) {
                            written = hv_vtdec_write_lent(d, m->surface, &pic, where, d->log);
                        } else if (d->elem) {
                            HvVtdecSurfaceLayout layout;
                            hv_vtdec_surface_layout(w, h, 512, &layout); /* TDrs's rows: 512 bytes */
                            written = hv_vtdec_write_surface(&d->vio, d->elem, &pic, &layout, where, d->log);
                        }
                    }
                    uint32_t lit = 0, n = 0;
                    unsigned long long sum = 0;
                    for (size_t i = 0; i < (size_t)w * h; i += 101) {
                        const uint32_t y = picture_luma10(&pic, (uint32_t)(i % w), (uint32_t)(i / w));
                        if (y > 64) lit++;
                        sum += y;
                        n++;
                    }
                    char pf[5];
                    hv_vtdec_fourcc_str(pic.fourcc, pf);
                    hv_vtdec_log(d, "decoded a %ux%u tile ('%s') from %u bytes of access unit: %u of %u "
                                    "sampled luma samples lit, sum %llu; %s",
                                 w, h, pf, au_len, lit, n, sum,
                                 written ? "the picture is written into the guest's surface"
                                         : "the picture stays on the host");
                }
                free(pixels);
            }
        }
        free(au);
    }
    if (picture) terr = HV_VTDEC_NO_ERROR;
    uint64_t req = ++d->next_req_id;
    if (!d->next_req_id) d->next_req_id = 1;
    uint8_t tdem[512];
    uint32_t tn = hv_vtdec_build_tdem(tdem, sizeof tdem, m->uuid, req, tile, terr, 0,
                                      has_uuid ? buf_uuid : NULL, picture);
    if (tn) hv_vtdec_send(d, tdem, tn);
    /* the tile's surface is the host's no longer once its emit is out (the reference host
       releases one after the emit, its answer read) */
    send_rels(d, m->surface);
    free(sbf);
    hv_vtdec_reply_s32(&r, VT_K_ERR, HV_VTDEC_NO_ERROR);
    hv_vtdec_reply_u32(&r, VT_K_INF, 0);
    *out_len = built(&r, status);
    return *out_len != 0;
}

/* --- the access unit: the sample buffer's length-prefixed NAL units, with the parameter
   sets of the format description's record (hvcC or avcC), in Annex B (the engine takes
   Annex B) --- */

static uint32_t be16at(const uint8_t *p) { return (uint32_t)p[0] << 8 | p[1]; }

/* The extension atom `kind` of a stored ImageDescription (`=fds`): its payload and length, or
   NULL. The extension atoms begin after the 86-byte header, each a big-endian size and type. */
static const uint8_t *image_extension(const uint8_t *fd, uint32_t len, const char *kind,
                                      uint32_t *out_len) {
    if (!fd || len < VT_FD_HEADER_SIZE) return NULL;
    uint32_t at = VT_FD_HEADER_SIZE;
    while (len - at >= 8) {
        uint32_t size = (uint32_t)fd[at] << 24 | (uint32_t)fd[at + 1] << 16 | (uint32_t)fd[at + 2] << 8 |
                        fd[at + 3];
        if (size < 8 || size > len - at) return NULL;
        if (!memcmp(fd + at + 4, kind, 4)) {
            *out_len = size - 8;
            return fd + at + 8;
        }
        at += size;
    }
    return NULL;
}

/* Appends 00 00 00 01 and the NAL unit. */
static int annexb_put(uint8_t *out, uint32_t *at, uint32_t cap, const uint8_t *nal, uint32_t len) {
    if (len > cap - *at || *at + 4 > cap - len) return 0;
    out[(*at)++] = 0, out[(*at)++] = 0, out[(*at)++] = 0, out[(*at)++] = 1;
    memcpy(out + *at, nal, len);
    *at += len;
    return 1;
}

/* The data atom (`sdat`) of a sample buffer serialization (the `sbuf` atoms): its payload, a
   sequence of length-prefixed NAL units, and its length. */
static const uint8_t *sbuf_data(const uint8_t *sbf, uint32_t len, uint32_t *out_len) {
    if (!sbf || len < 8 || memcmp(sbf + 4, "sbuf", 4)) return NULL;
    uint32_t at = 8;
    while (len - at >= 8) {
        uint32_t size = (uint32_t)sbf[at] << 24 | (uint32_t)sbf[at + 1] << 16 | (uint32_t)sbf[at + 2] << 8 |
                        sbf[at + 3];
        if (size < 8 || size > len - at) return NULL;
        if (!memcmp(sbf + at + 4, "sdat", 4)) {
            *out_len = size - 8;
            return sbf + at + 8;
        }
        at += size;
    }
    return NULL;
}

/* Appends `n` NAL units of a record's length-prefixed list at *p: each a `size`-byte length
   (2 in both records) and its bytes. 1 when all fitted and none was short of the record. */
static int annexb_list(uint8_t *au, uint32_t *at, uint32_t cap, const uint8_t *rec, uint32_t rec_len,
                       uint32_t *p, unsigned n, unsigned size) {
    for (unsigned i = 0; i < n; i++) {
        if (*p + size > rec_len) return 0;
        uint32_t nl = 0;
        for (unsigned k = 0; k < size; k++) nl = nl << 8 | rec[*p + k];
        *p += size;
        if (*p + nl > rec_len) nl = rec_len - *p;
        if (!annexb_put(au, at, cap, rec + *p, nl)) return 0;
        *p += nl;
    }
    return 1;
}

/* The Annex B access unit of a session's sample buffer: the format description's record
   (hvcC's VPS, SPS, PPS, or avcC's SPS, PPS) each after a start code, then the sample's NAL
   units (length-prefixed as the record says: 4 bytes in what the host's own format
   description writes). A HEVC NAL unit whose TemporalId (nuh_temporal_id_plus1 - 1) is past
   the record SPS's sub-layers (sps_max_sub_layers_minus1) is put at the highest it names.
   Its length, or 0: the sample is malformed, no access unit is in it, or the format
   description has no record. Caller frees the result. */
uint32_t hv_vtdec_annexb(const HvVtdecSession *s, uint8_t **out) {
    *out = NULL;
    if (!s) return 0;
    int h264 = s->codec == HV_VTDEC_H264;
    uint32_t rec_len = 0;
    const uint8_t *rec = image_extension(s->fd, s->fd_len, h264 ? "avcC" : "hvcC", &rec_len);
    uint32_t data_len = 0;
    const uint8_t *data = sbuf_data(s->sbf, s->sbf_len, &data_len);
    if (!rec || rec_len < (h264 ? 7u : 23u) || !data) return 0;
    /* hvcC: lengthSizeMinusOne at +21 (the two low bits), numOfArrays at +22, each array a
       type byte, its NAL count (2 bytes) and its NALs. avcC: lengthSizeMinusOne at +4 (the two
       low bits), numOfSequenceParameterSets at +5 (the five low bits), the SPS list, then
       numOfPictureParameterSets (1 byte) and the PPS list. */
    unsigned len_size = h264 ? (rec[4] & 3) + 1 : (rec[21] & 3) + 1;
    uint32_t cap = data_len + rec_len + 4096;
    uint8_t *au = malloc(cap);
    if (!au) return 0;
    uint32_t at = 0, p;
    int top = -1; /* HEVC: the record SPS's sps_max_sub_layers_minus1, or -1 without one */
    if (h264) {
        p = 5;
        unsigned nsps = rec[p++] & 0x1f;
        if (!annexb_list(au, &at, cap, rec, rec_len, &p, nsps, 2) || p >= rec_len) {
            free(au);
            return 0;
        }
        unsigned npps = rec[p++];
        if (!annexb_list(au, &at, cap, rec, rec_len, &p, npps, 2)) {
            free(au);
            return 0;
        }
    } else {
        p = 23;
        for (unsigned a = 0, arrays = rec[22]; a < arrays && p + 3 <= rec_len; a++) {
            unsigned type = rec[p] & 0x3f, n = (unsigned)be16at(rec + p + 1);
            p += 3;
            /* The SPS NAL's third byte: sps_video_parameter_set_id (4 bits),
               sps_max_sub_layers_minus1 (3 bits), sps_temporal_id_nesting_flag (1 bit). */
            if (type == 33 && top < 0 && p + 2 <= rec_len) {
                uint32_t nl = be16at(rec + p);
                if (nl >= 3 && p + 2 + nl <= rec_len) top = (rec[p + 4] >> 1) & 7;
            }
            if (!annexb_list(au, &at, cap, rec, rec_len, &p, n, 2)) {
                free(au);
                return 0;
            }
        }
    }
    for (uint32_t i = 0; i + len_size <= data_len;) {
        uint32_t nl = 0;
        for (unsigned k = 0; k < len_size; k++) nl = nl << 8 | data[i + k];
        i += len_size;
        if (!nl || i + nl > data_len) break;
        if (!annexb_put(au, &at, cap, data + i, nl)) {
            free(au);
            return 0;
        }
        /* The re-pasted log's TSA pictures carry a TemporalId past the SPS's sub-layers (5
           where the SPS names 5 sub-layers, 0..4), and its failed frames are TSA pictures:
           put the NAL header at the highest the SPS names. The next log says whether this is
           what the hardware decoder refused. */
        if (top >= 0 && nl >= 2 && (data[i + 1] & 7) > (uint32_t)(top + 1))
            au[at - nl + 1] = (uint8_t)((data[i + 1] & 0xf8) | (top + 1));
        i += nl;
    }
    if (!at) {
        free(au);
        return 0;
    }
    *out = au;
    return at;
}

int hv_vtdec_answer(HvVtdec *d, const uint8_t *msg, uint32_t len, int32_t *status, uint8_t *out,
                    uint32_t cap, uint32_t *out_len, uint32_t *guest_ver) {
    *status = HV_VTDEC_NO_ERROR;
    *out_len = 0;
    if (guest_ver) *guest_ver = 0;
    if (!d || d->probe) return 0; /* the probe answers nothing: it logs */
    HvVtdecMsg m;
    if (!hv_vtdec_msg_parse(&m, msg, len)) {
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 0;
    }
    uint32_t t = hv_vtdec_msg_type(&m);
    int32_t err = 0;
    switch (t) {
    case VT_T_DECS:
        return answer_list(d, &m, VT_K_DEC, status, out, cap, out_len);
    case VT_T_ENCS:
        return answer_list(d, &m, VT_K_ENC, status, out, cap, out_len);
    case VT_T_DCAP:
        return answer_dcap(d, &m, status, out, cap, out_len);
    case VT_T_MEPS:
        return answer_meps(&m, status, out, cap, out_len);
    case VT_T_PDEC: {
        /* A create: refused where the host has no hardware decoder of the codec (or does not know
           it), opened otherwise. Its ,err carries the answer either way. */
        int32_t cod = 0;
        uint32_t ver = 0;
        if (hv_vtdec_msg_s32(&m, VT_K_COD, &cod) != 1 || hv_vtdec_msg_u32(&m, VT_K_VER, &ver) != 1) {
            *status = HV_VTDEC_MALFORMED_MESSAGE;
            return 0;
        }
        if (cod == 0) {
            *status = HV_VTDEC_MALFORMED_MESSAGE;
            return 0;
        }
        int codec = codec_of((uint32_t)cod);
        int ok = codec >= 0 && (hv_vtdec_hardware() & (1 << codec)) != 0 &&
                 session_add(d, m.uuid, codec) >= 0;
        return answer_create(&m, ok ? HV_VTDEC_NO_ERROR : HV_VTDEC_COULD_NOT_FIND_VIDEO_DECODER, 1,
                             status, out, cap, out_len, guest_ver);
    }
    case VT_T_PENC:
        return answer_create(&m, HV_VTDEC_COULD_NOT_FIND_VIDEO_ENCODER, 1, status, out, cap,
                             out_len, guest_ver);
    case VT_T_PMEP:
        return answer_create(&m, HV_VTDEC_MOTION_ESTIMATION_PROCESSOR_NOT_FOUND, 0, status, out,
                             cap, out_len, guest_ver);
    case VT_T_JCAP:
    case VT_T_JDEC:
    case VT_T_JENC:
        return answer_jpeg(&m, status, out, cap, out_len);
    case VT_T_DALL:
        session_remove_all(d);
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    case VT_T_DDEC:
    case VT_T_DUUI:
        session_remove(d, m.uuid);
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    case VT_T_DENC:
    case VT_T_DMEP:
        *status = HV_VTDEC_NO_ERROR;
        return 0;
    /* the decoder session's own messages (reims-vgpu's paravirt decoder) */
    case VT_T_DSTA:
        return answer_dsta(d, &m, status, out, cap, out_len);
    case VT_T_DFRM: {
        /* The sample buffer's bytes: read whole, joined from its fragments (a 4K frame's is
           several hundred KiB: 310,086 in the run that settled it). The message's own size
           bounds it. */
        int found = 0;
        uint32_t need = hv_vtdec_msg_len(&m, VT_K_SBF, VT_T_SBF, &found);
        uint8_t *sbf = NULL;
        uint32_t got = 0;
        if (found && need && need < (16u << 20)) {
            sbf = malloc(need);
            if (sbf && hv_vtdec_msg_all(&m, VT_K_SBF, VT_T_SBF, sbf, need, &got) != 1) {
                free(sbf);
                sbf = NULL;
                got = 0;
            }
        }
        return answer_dfrm(d, &m, sbf, got, status, out, cap, out_len);
    }
    case VT_T_DSUP:
        return answer_dsup(&m, status, out, cap, out_len);
    case VT_T_DCOP:
        return answer_dcop(&m, status, out, cap, out_len);
    case VT_T_DSET:
        return answer_dset(&m, status, out, cap, out_len);
    case VT_T_DMUL:
        return answer_dmul(&m, status, out, cap, out_len);
    case VT_T_DFIN:
        return answer_err(&m, HV_VTDEC_NO_ERROR, status, out, cap, out_len);
    case VT_T_DINV: {
        int si = hv_vtdec_session_find(d, m.uuid);
        if (si >= 0) {
            free(d->sessions[si].fd);
            d->sessions[si].fd = NULL, d->sessions[si].fd_len = 0;
            free(d->sessions[si].tiles_fd);
            d->sessions[si].tiles_fd = NULL, d->sessions[si].tiles_fd_len = 0;
            d->sessions[si].tiles = 0;
            session_drop_frames(d, &d->sessions[si]);
            hv_vtdec_decode_forget((HvVtdecDecode *)d->decode, si);
            d->sessions[si].started = 0;
        }
        return answer_err(&m, HV_VTDEC_NO_ERROR, status, out, cap, out_len);
    }
    case VT_T_DCAN: {
        /* whether the decoder goes on with another format description: one of the same codec,
           size and record. This host decodes nothing yet, so it never does, and the guest makes a
           new session (whose create is answered the truth). `,can` alone, as the reference. */
        int si = hv_vtdec_session_find(d, m.uuid);
        if (si < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        HvVtdecReply r;
        hv_vtdec_reply_begin(&r, &m, out, cap);
        hv_vtdec_reply_s32(&r, VT_K_CAN, 0);
        *out_len = built(&r, status);
        return *out_len != 0;
    }
    case VT_T_DSTS:
        return answer_dsts(d, &m, status, out, cap, out_len);
    case VT_T_DTIL: {
        int found = 0;
        uint32_t need = hv_vtdec_msg_len(&m, VT_K_SBF, VT_T_SBF, &found);
        uint8_t *sbf = NULL;
        uint32_t got = 0;
        if (found && need && need < (16u << 20)) {
            sbf = malloc(need);
            if (!sbf || hv_vtdec_msg_all(&m, VT_K_SBF, VT_T_SBF, sbf, need, &got) != 1) {
                free(sbf);
                sbf = NULL;
                got = 0;
            }
        }
        return answer_dtil(d, &m, sbf, got, status, out, cap, out_len);
    }
    case VT_T_DTFI:
        return answer_err(&m, HV_VTDEC_NO_ERROR, status, out, cap, out_len);
    case VT_T_DSAV:
        /* the rest this host does not carry out */
        if (hv_vtdec_session_find(d, m.uuid) < 0) {
            *status = HV_VTDEC_SESSION_NOT_FOUND;
            return 0;
        }
        err = HV_VTDEC_UNIMPLEMENTED;
        return answer_err(&m, err, status, out, cap, out_len);
    default:
        /* a message this host does not know: answered unimplemented, as the reference host
           answers an unknown decoder message -- silence leaves the guest's wait for the reply
           timing out */
        return answer_err(&m, HV_VTDEC_UNIMPLEMENTED, status, out, cap, out_len);
    }
}

int hv_vtdec_handle_host_reply(HvVtdec *d, const HvVtdecMsg *m, int32_t *status) {
    *status = HV_VTDEC_NO_ERROR;
    if (!d || !m) return 0;
    uint32_t t = hv_vtdec_msg_type(m);
    int si = hv_vtdec_session_find(d, m->uuid);
    if (si < 0) return 0;
    int32_t err = 0;
    int got_err = hv_vtdec_msg_s32(m, VT_K_ERR, &err);
    if (got_err < 0) {
        /* a reply whose ,err is not one: malformed, and the request it answers is lost */
        *status = HV_VTDEC_MALFORMED_MESSAGE;
        return 1;
    }
    if (t == VT_T_DBUF) {
        uint8_t buf_uuid[16];
        int got_uuid = hv_vtdec_msg_uuid(m, VT_K_UUI, buf_uuid);
        int has_buf = got_err == 1 && err == 0 && got_uuid == 1;
        if (!d->sessions[si].pending) {
            /* The frame this buffer was asked for is answered already: its `Dbuf` went
               unanswered past HV_VTDEC_DBUF_WAIT_MS and its frame failed. The buffer is named
               unused (`Dfub`) and the surface it lent is let go of (`rels`), as the reference
               host frees a late buffer (its free_late_buffer) -- the guest's VideoToolbox has
               it back, and nothing decodes into memory the frame no longer wants. */
            if (has_buf) send_dfub(d, m->uuid, buf_uuid);
            send_rels(d, m->surface);
            return 1;
        }
        if (has_buf) {
            memcpy(d->sessions[si].buf_uuid, buf_uuid, 16);
            d->sessions[si].has_buf = 1;
            d->sessions[si].lent = m->surface;
        }
        int64_t frame = d->sessions[si].frame_id;
        uint32_t info = d->sessions[si].info_flags;
        /* The frame's picture: the host's hardware decoder (devices/vtdec_decode.c) decodes the
           sample buffer the frame carried into the guest's output buffer's format (x420), and it
           is written into the surface the guest lent with this answer: the element's writable
           segments past the 4-byte slot, laid out as Dpba's attributes lay a buffer out (the
           guest's VideoToolbox makes the buffer from them). A picture the decoder returned is
           the frame's: it is emitted into the guest's buffer (Demt with no error and the
           buffer's UUID), and the surface it lent is let go of with `rels` once the emit is
            out, as the reference host does. A frame the
           decoder fails, or no buffer the guest lent, fails (Demt with kVTVideoDecoderBadDataErr,
           which the guest shows as nothing rather than as a stale frame) and its buffer is named
           unused (Dfub). */
        int picture = 0;
        if (has_buf) {
            uint32_t w = d->sessions[si].width, h = d->sessions[si].height;
            uint8_t *au = NULL;
            uint32_t au_len = hv_vtdec_annexb(&d->sessions[si], &au);
            if (!au_len) {
                uint32_t sdat = 0;
                (void)sbuf_data(d->sessions[si].sbf, d->sessions[si].sbf_len, &sdat);
                hv_vtdec_log(d, "the frame fails: no access unit (sample buffer %u bytes, %u of NAL data, "
                                "format description %u bytes)",
                             d->sessions[si].sbf_len, sdat, d->sessions[si].fd_len);
                d->decode_failed++;
            } else if (!w || !h || w > 16384 || h > 16384) {
                hv_vtdec_log(d, "the frame fails: the stream's %ux%u picture is out of range", w, h);
                d->decode_failed++;
            } else {
                uint8_t *pixels = malloc(hv_vtdec_picture_bytes(w, h));
                if (!pixels) {
                    hv_vtdec_log(d, "the frame fails: out of memory for a %ux%u picture", w, h);
                    d->decode_failed++;
                } else {
                    HvVtdecPicture pic;
                    char derr[200] = "";
                    uint32_t guest_fourcc = 0;
                    if (m->surface && d->lent.open)
                        (void)hv_vtdec_lent_format(d, m->surface, &guest_fourcc);
                    if (hv_vtdec_decode_frame((HvVtdecDecode *)d->decode, si, d->sessions[si].codec, au, au_len,
                                               pixels, w, h, &pic, guest_fourcc, 0, derr, sizeof derr) != 0) {
                        hv_vtdec_log(d, "the frame fails: %s", derr);
                        d->decode_failed++;
                    } else {
                        picture = 1;
                        d->decoded++;
                        int written = 0;
                        if (!d->probe) {
                            if (m->surface && d->lent.open) {
                                written = hv_vtdec_write_lent(d, m->surface, &pic, NULL, d->log);
                            } else if (d->elem) {
                                HvVtdecSurfaceLayout layout;
                                hv_vtdec_surface_layout(w, h, hv_vtdec_frame_row_alignment(h), &layout);
                                written = hv_vtdec_write_surface(&d->vio, d->elem, &pic, &layout, NULL, d->log);
                            }
                        }
                        /* a picture out of the hardware decoder: its luma samples counted (every
                           101st), so the log says whether the stream came out — a blank one reads
                           0 lit */
                        uint32_t lit = 0, n = 0;
                        unsigned long long sum = 0;
                        for (size_t i = 0; i < (size_t)w * h; i += 101) {
                            const uint32_t y = picture_luma10(&pic, (uint32_t)(i % w), (uint32_t)(i / w));
                            if (y > 64) lit++;
                            sum += y;
                            n++;
                        }
                        char pf[5];
                        hv_vtdec_fourcc_str(pic.fourcc, pf);
                        hv_vtdec_log(d, "decoded a %ux%u frame ('%s') from %u bytes of access unit: %u of %u "
                                        "sampled luma samples lit, sum %llu; %s",
                                     w, h, pf, au_len, lit, n, sum,
                                     written ? "the picture is written into the guest's surface"
                                             : "the picture stays on the host");
                    }
                    free(pixels);
                }
            }
            free(au);
        }
        free(d->sessions[si].sbf);
        d->sessions[si].sbf = NULL;
        d->sessions[si].sbf_len = 0;
        uint64_t req = ++d->next_req_id;
        if (!d->next_req_id) d->next_req_id = 1;
        uint8_t demt[512];
        uint32_t n = hv_vtdec_build_demt(demt, sizeof demt, d->sessions[si].uuid, req, frame,
                                         /* no picture came out of the decoder: the frame fails, which
                                            the guest shows as nothing rather than as a stale frame.
                                            A failed frame carries no buffer's UUID. */
                                         picture ? HV_VTDEC_NO_ERROR : HV_VTDEC_VIDEO_DECODER_BAD_DATA, info,
                                         buf_uuid, picture);
        if (n) hv_vtdec_send(d, demt, n);
        if (has_buf && !picture) {
            /* the frame's buffer was lent and no picture landed in it: named unused, so the
               guest's VideoToolbox has it back rather than waiting on a frame that shows
               nothing */
            send_dfub(d, d->sessions[si].uuid, buf_uuid);
        }
        /* The surface the frame lent is the host's no longer once the emit -- and, on a
           failure, the Dfub -- is out: the reference host releases it after the emit, its
           answer read, and the guest's kext holds the surface until then. The frame's
           held-back answer goes after them, so the guest's VideoToolbox reads the emit (and
           sees the frame) before its decode call returns. */
        send_rels(d, m->surface);
        if (d->sessions[si].reply_len) {
            hv_vtdec_send(d, d->sessions[si].reply_buf, d->sessions[si].reply_len);
            d->sessions[si].reply_len = 0;
        }
        d->sessions[si].lent = 0;
        d->sessions[si].dbuf_at = 0;
        d->sessions[si].pending = 0;
        d->sessions[si].has_buf = 0;
        /* A frame the guest sent while this one waited for its buffer (its decode returned at
           once): its buffer is asked for now, and it waits for the answer as this one did. */
        if (d->sessions[si].nlater > 0) session_start_next(d, &d->sessions[si]);
        *status = HV_VTDEC_NO_ERROR;
        return 1;
    }
    if (t == VT_T_DEMT) {
        /* the guest's answer to our Demt: nothing to do */
        *status = HV_VTDEC_NO_ERROR;
        return 1;
    }
    return 0;
}

/* A `Dbuf` the guest has not answered within HV_VTDEC_DBUF_WAIT_MS: its frame fails (`Demt`
   with kVTParameterErr, no buffer, as the reference host answers one whose buffer never came),
   the frame's held-back answer goes after it, and the sample buffer is freed. An answer that
   arrives then is a buffer no frame takes: named unused (`Dfub`), its surface let go of
   (handle_host_reply's not-pending branch). There is no timer thread: the device calls this at
   each queue notification (devices/vtdec.c), the kicks being the clock. */
void hv_vtdec_wire_timeout(HvVtdec *d) {
    if (!d || d->probe) return;
    uint64_t now = hv_vtdec_now_ms();
    for (int si = 0; si < HV_VTDEC_MAX_SESSIONS; si++) {
        HvVtdecSession *s = &d->sessions[si];
        if (!s->used || !s->pending || !s->dbuf_at ||
            now - s->dbuf_at < HV_VTDEC_DBUF_WAIT_MS)
            continue;
        uint64_t req = ++d->next_req_id;
        if (!d->next_req_id) d->next_req_id = 1;
        uint8_t demt[512];
        uint32_t n = hv_vtdec_build_demt(demt, sizeof demt, s->uuid, req, s->frame_id,
                                         HV_VTDEC_PARAMETER, s->info_flags, NULL, 0);
        if (n) hv_vtdec_send(d, demt, n);
        if (s->reply_len) {
            hv_vtdec_send(d, s->reply_buf, s->reply_len);
            s->reply_len = 0;
        }
        free(s->sbf);
        s->sbf = NULL;
        s->sbf_len = 0;
        s->pending = 0;
        s->dbuf_at = 0;
        s->has_buf = 0;
        s->lent = 0;
        memset(s->buf_uuid, 0, sizeof s->buf_uuid);
        if (s->nlater > 0) session_start_next(d, s);
        hv_vtdec_log(d, "a frame fails: the guest lent no buffer within %u ms",
                     (unsigned)HV_VTDEC_DBUF_WAIT_MS);
    }
}

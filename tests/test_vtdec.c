/* devices/vtdec_decode.c: the host's hardware video decoder, the host side of VideoToolbox's
   paravirtual path (docs/architecture.md, "Video"). A frame is encoded with VideoToolbox's
   encoder on the host, an Annex B access unit is built from its parameter sets and sample, and
   the engine decodes it with the host's hardware decoder required (so the round trip only
   passes where that decoder ran). Needs a host with one; where there is none it is skipped. */
#include "vtdec_decode.h"
#include "vtdec_plist.h"
#include "vtdec_wire.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* What the device would send the guest: the wire layer's messages go out through
   devices/vtdec.c's hv_vtdec_send, which needs a machine, so the test keeps them instead. */
static uint8_t sent[8][2048];
static uint32_t sent_len[8];
static int nsent;

int hv_vtdec_send(HvVtdec *d, const uint8_t *msg, uint32_t len) {
    (void)d;
    if (nsent < 8 && len <= sizeof sent[0]) {
        memcpy(sent[nsent], msg, len);
        sent_len[nsent] = len;
        nsent++;
    }
    return 1;
}

/* What the device would log: hv_vtdec_log is devices/vtdec.c's, which needs a device, so the
   test keeps the last line — a frame's failure says why the decoder did not come back. */
static char last_log[512];

void hv_vtdec_log(HvVtdec *d, const char *fmt, ...) {
    (void)d;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(last_log, sizeof last_log, fmt, ap);
    va_end(ap);
}

/* What the device would copy into an element's writable segments: devices/virtio.c's, which
   needs a machine, so the test counts them and copies nothing (no element lends a surface in
   this test). */
uint32_t hv_virtq_writable(const HvVirtqElem *e) {
    uint32_t n = 0;
    for (int s = 0; s < e->nseg; s++)
        if (e->seg[s].write) n += e->seg[s].len;
    return n;
}

uint32_t hv_virtq_write(HvVirtio *v, const HvVirtqElem *e, uint32_t off, const void *buf, uint32_t len) {
    (void)v, (void)e, (void)off, (void)buf, (void)len;
    return 0;
}

#define W 256
#define H 128

/* devices/vtdec_wire.c: the answers to the guest's vtpv messages, and the reply writer and the
   binary property lists they are built of. */

static uint32_t be32get(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint64_t be64get(const uint8_t *p) {
    return (uint64_t)be32get(p) << 32 | be32get(p + 4);
}

static void be32set(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static void be64set(uint8_t *p, uint64_t v) {
    be32set(p, (uint32_t)(v >> 32)), be32set(p + 4, (uint32_t)v);
}

/* A request: the 48-byte header (UUID 0x11..), then the parameters. */
static void put_header(uint8_t *b, uint32_t *n, const char *type, uint32_t flags, uint64_t reply_id) {
    uint8_t *h = b + *n;
    be32set(h, 48);
    memcpy(h + 4, "vtpv", 4);
    memcpy(h + 8, type, 4);
    be32set(h + 12, flags);
    memset(h + 16, 0x11, 16);
    for (int i = 0; i < 8; i++) h[32 + i] = (uint8_t)(reply_id >> (8 * (7 - i)));
    memset(h + 40, 0, 8);
    *n += 48;
}

static void put_param(uint8_t *b, uint32_t *n, uint32_t key, const char *type, uint32_t val) {
    uint8_t *a = b + *n;
    be32set(a, 20);
    memcpy(a + 4, "para", 4);
    be32set(a + 8, key);
    memcpy(a + 12, type, 4);
    be32set(a + 16, val);
    *n += 20;
}

#define K_VER be32key(",ver")
#define K_COD be32key(",cod")
#define K_DEC be32key(",dec")
#define K_DCA be32key(",dca")
#define K_ENC be32key(",enc")
#define K_MEP be32key(",mep")
#define K_ERR be32key(",err")
#define K_HIN be32key(",hin")
#define K_CAN be32key(",can")
#define K_SUP be32key(",sup")
#define K_FRM be32key(",frm")

static uint32_t be32key(const char *s) {
    return be32get((const uint8_t *)s);
}

static void put_param_u64(uint8_t *b, uint32_t *n, uint32_t key, const char *type, uint64_t val) {
    uint8_t *a = b + *n;
    be32set(a, 24);
    memcpy(a + 4, "para", 4);
    be32set(a + 8, key);
    memcpy(a + 12, type, 4);
    for (int i = 0; i < 8; i++) a[16 + i] = (uint8_t)(val >> (8 * (7 - i)));
    *n += 24;
}

static void put_param_bytes(uint8_t *b, uint32_t *n, uint32_t key, const char *type,
                            const uint8_t *payload, uint32_t len) {
    uint8_t *a = b + *n;
    be32set(a, 16 + len);
    memcpy(a + 4, "para", 4);
    be32set(a + 8, key);
    memcpy(a + 12, type, 4);
    memcpy(a + 16, payload, len);
    *n += 16 + len;
}

static void check_wire(void) {
    HvVtdec d;
    memset(&d, 0, sizeof d);
    int32_t st;
    uint8_t out[4096];
    uint32_t rlen, gver;

    /* decs: the empty decoder list while no sessions open, the protocol version, and a reply
       that carries the request's type, UUID, reply identifier and the reply-to-guest flag */
    d.advertise = 0;
    uint8_t req[96];
    uint32_t n = 0;
    put_header(req, &n, "decs", 1, 100);
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(st == 0);
    CHECK(be32get(out) == 48 && memcmp(out + 4, "vtpv", 4) == 0);
    CHECK(memcmp(out + 8, "decs", 4) == 0 && be32get(out + 12) == 4);
    CHECK(out[16] == 0x11 && out[31] == 0x11 && be64get(out + 32) == 100);
    HvVtdecMsg m;
    CHECK(hv_vtdec_msg_parse(&m, out, rlen));
    uint32_t ver;
    CHECK(hv_vtdec_msg_u32(&m, K_VER, &ver) == 1 && ver == 6);
    const uint8_t *pls;
    uint32_t plen;
    CHECK(hv_vtdec_msg_plist(&m, K_DEC, &pls, &plen) == 1);
    CHECK(plen == 42 && memcmp(pls, "bplist00", 8) == 0); /* an empty array */

    /* with HV_VTDEC_LIST the list names the host's decoders */
    d.advertise = 1;
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen) && hv_vtdec_msg_plist(&m, K_DEC, &pls, &plen) == 1);
    CHECK(plen > 100 && memcmp(pls, "bplist00", 8) == 0);
    CHECK(memmem(pls, plen, "CMClassImplementationID", 23) && memmem(pls, plen, "avc1", 4));
    d.advertise = 0;

    /* dcap: NULL for a codec whose capabilities are not given (an empty =pls), the capabilities
       with HV_VTDEC_LIST */
    n = 0;
    put_header(req, &n, "dcap", 1, 101);
    put_param(req, &n, K_COD, "=s32", be32key("avc1"));
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(st == 0);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen) && hv_vtdec_msg_plist(&m, K_DCA, &pls, &plen) == 1);
    CHECK(plen == 0);
    d.advertise = 1;
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen) && hv_vtdec_msg_plist(&m, K_DCA, &pls, &plen) == 1);
    CHECK(plen > 100 && memmem(pls, plen, "VTIsHDRAllowedOnDevice", 22) &&
          memmem(pls, plen, "VTIsHardwareAccelerated", 23));
    d.advertise = 0;

    /* encs: no encoders, then the version */
    n = 0;
    put_header(req, &n, "encs", 1, 102);
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen));
    CHECK(hv_vtdec_msg_plist(&m, K_ENC, &pls, &plen) == 1 && plen == 42);
    CHECK(hv_vtdec_msg_u32(&m, K_VER, &ver) == 1 && ver == 6);

    /* meps: a protocol 6 guest is told there is no processor, an older one is refused with no
       reply */
    n = 0;
    put_header(req, &n, "meps", 1, 103);
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen));
    CHECK(hv_vtdec_msg_plist(&m, K_MEP, &pls, &plen) == 1 && plen == 42);
    n = 0;
    put_header(req, &n, "meps", 1, 103);
    put_param(req, &n, K_VER, "=u32", 5);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == -19960);

    /* +dec: a create opens the session where the host's hardware decoder decodes the codec
       (refused in its reply's ,err where it has none); its reply carries the version and the
       host's info either way */
    int32_t err;
    n = 0;
    put_header(req, &n, "+dec", 1, 104);
    put_param(req, &n, K_COD, "=s32", be32key("avc1"));
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(st == 0 && gver == 6);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen));
    int hw = hv_vtdec_hardware();
    int opens = (hw & (1 << HV_VTDEC_H264)) != 0;
    CHECK(hv_vtdec_msg_s32(&m, K_ERR, &err) == 1 && err == (opens ? 0 : -12906));
    CHECK(hv_vtdec_msg_u32(&m, K_VER, &ver) == 1 && ver == 6);
    CHECK(hv_vtdec_msg_plist(&m, K_HIN, &pls, &plen) == 1 && plen >= 40);
    int opened = hv_vtdec_session_find(&d, m.uuid);
    CHECK(opens ? opened >= 0 && d.sessions[opened].started == 0 : opened < 0);
    /* a create with no codec type is malformed, with no reply */
    n = 0;
    put_header(req, &n, "+dec", 1, 104);
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == -19093);

    /* +enc is refused with the encoder's error, +mep with the motion-estimation one */
    n = 0;
    put_header(req, &n, "+enc", 1, 105);
    put_param(req, &n, K_COD, "=s32", be32key("avc1"));
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen) && hv_vtdec_msg_s32(&m, K_ERR, &err) == 1 && err == -12908);
    n = 0;
    put_header(req, &n, "+mep", 1, 106);
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen) && hv_vtdec_msg_s32(&m, K_ERR, &err) == 1 && err == -19350);

    /* a JPEG request is answered with no JPEG hardware, and ,err alone */
    n = 0;
    put_header(req, &n, "jcap", 1, 107);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&m, out, rlen));
    CHECK(hv_vtdec_msg_s32(&m, K_ERR, &err) == 1 && err == -16994);
    CHECK(m.p_len == 20); /* no version, no host info */

    /* a close: the status alone, no reply */
    n = 0;
    put_header(req, &n, "-uui", 0, 0);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == 0);
    n = 0;
    put_header(req, &n, "-all", 0, 0);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == 0);

    /* a session's message: no session was ever opened */
    n = 0;
    put_header(req, &n, "dfrm", 1, 108);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == -19094);

    /* no vtpv header, and a ,ver of the wrong value type: malformed */
    memset(req, 0, 48);
    CHECK(hv_vtdec_answer(&d, req, 48, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == -19093);
    n = 0;
    put_header(req, &n, "decs", 1, 100);
    put_param(req, &n, K_VER, "=s32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 0);
    CHECK(st == -19093);

    /* the property list writer's bytes, against the reference encoder's (reims-vgpu's plist.rs):
       {a: true, n: 400, l: [-1, "x"]} */
    const HvPVal *l_items[2] = {hv_p_int(-1), hv_p_str("x")};
    HvPVal *l = hv_p_arr(l_items, 2);
    HvPEntry top[3] = {{"a", hv_p_bool(1)}, {"n", hv_p_int(400)}, {"l", l}};
    HvPVal *v = hv_p_dict(top, 3);
    static const uint8_t want[] = {
        'b', 'p', 'l', 'i', 's', 't', '0', '0',
        0xd3, 1, 2, 3, 4, 5, 6,
        0x51, 'a', 0x51, 'n', 0x51, 'l',
        0x09, 0x11, 0x01, 0x90,
        0xa2, 7, 8,
        0x13, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x51, 'x',
        8, 15, 17, 19, 21, 22, 25, 28, 37,
        0, 0, 0, 0, 0, 0, 1, 1,
        0, 0, 0, 0, 0, 0, 0, 9,
        0, 0, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 39,
    };
    uint8_t got[sizeof want];
    uint32_t g = hv_p_encode(v, got, sizeof got);
    CHECK(g == sizeof want && memcmp(got, want, g) == 0);
    CHECK(hv_p_encode(v, got, sizeof want - 1) == 0); /* it does not fit */
    /* the reader gets a string back out of it, and nothing out of anything else */
    char key[64];
    CHECK(hv_p_top_string(got, g, key, sizeof key) == 0); /* a dictionary, not a string */
    HvPVal *s = hv_p_str("RealTime");
    uint8_t sbuf[64];
    uint32_t sn = hv_p_encode(s, sbuf, sizeof sbuf);
    CHECK(sn && hv_p_top_string(sbuf, sn, key, sizeof key) == 1 && !strcmp(key, "RealTime"));
    {
        HvPEntry e[1] = {{"UsingHardwareAcceleratedVideoDecoder", hv_p_bool(1)}};
        HvPVal *dd = hv_p_dict(e, 1);
        uint8_t db[128];
        uint32_t dn = hv_p_encode(dd, db, sizeof db);
        CHECK(dn && hv_p_top_string(db, dn, key, sizeof key) == 0);
        hv_p_free(dd);
    }
    hv_p_free(s);
    hv_p_free(v);
}

/* The guest's lent surface: the leading "subs" atom names its IOSurface ID (the PVG mapper's
   mapping id), the mapper's descriptor gives its pages and layout, and the picture is
   converted into the surface's own format (the wallpaper's tiles are 444f, from x420). */
typedef struct FakeLent {
    HvVtdecSurface info;
    uint8_t mem[256];
    int opens, closes, writes;
    uint64_t wrote_id; /* the last surface the write hook was told of, and how often it was called */
    int told;
} FakeLent;

static int fake_lent_open(void *ctx, uint64_t id, HvVtdecSurface *out) {
    FakeLent *f = ctx;
    f->opens++;
    if (id != 12) return 0;
    *out = f->info;
    out->pages = NULL;
    out->opaque = f;
    return 1;
}

static int fake_lent_write(void *ctx, const HvVtdecSurface *s, uint64_t offset, const void *src,
                            uint64_t len) {
    FakeLent *f = ctx;
    (void)s;
    if (offset > sizeof f->mem || len > sizeof f->mem - offset) return 0;
    memcpy(f->mem + offset, src, (size_t)len);
    f->writes++;
    return 1;
}

static void fake_lent_close(void *ctx, HvVtdecSurface *s) {
    FakeLent *f = ctx;
    f->closes++;
    s->pages = NULL;
}

/* The host wrote the whole picture into the surface's pages: the device says so (devices/vtdec.h's wrote), which is
   what tells a surface's host copy of them that it is stale (devices/pvg_metal.m's hv_pvg_metal_surface_written). */
static void fake_lent_wrote(void *ctx, uint64_t id) {
    FakeLent *f = ctx;
    f->told++;
    f->wrote_id = id;
}

static void check_lent(void) {
    /* the leading subs atom: the first nonzero big-endian u64 is the surface lent */
    {
        uint8_t m[160];
        uint32_t n = 0;
        memset(m, 0, sizeof m);
        be32set(m + n, 48), memcpy(m + n + 4, "subs", 4);
        be64set(m + n + 8, 0);
        be64set(m + n + 16, 12);
        n += 48;
        put_header(m, &n, "dtil", 1, 7);
        HvVtdecMsg parsed;
        CHECK(hv_vtdec_msg_parse(&parsed, m, n));
        CHECK(parsed.surface == 12);
        n = 0;
        put_header(m, &n, "decs", 1, 8);
        CHECK(hv_vtdec_msg_parse(&parsed, m, n));
        CHECK(parsed.surface == 0);
    }
    /* the descriptor: 512x512 444f, two planes, 768 KB = 48 pages */
    {
        uint8_t desc[0x400];
        memset(desc, 0, sizeof desc);
        uint32_t list = 0x12345001u, fourcc = VT_FOURCC('4', '4', '4', 'f'), first = 0;
        uint64_t alloc = 0xc0000, w = 512, h = 512, row = 512;
        memcpy(desc, &list, 4), memcpy(desc + 4, &fourcc, 4);
        memcpy(desc + 0x18, &alloc, 8), memcpy(desc + 0x20, &w, 8), memcpy(desc + 0x28, &h, 8);
        memcpy(desc + 0x30, &row, 8), memcpy(desc + 0x60, &first, 4);
        desc[0x3e] = 2;
        uint64_t off0 = 0, size0 = 0x40000, w0 = 512, h0 = 512, row0 = 512;
        memcpy(desc + 0x80 + 8, &off0, 8), memcpy(desc + 0x80 + 0x18, &size0, 8);
        memcpy(desc + 0x80 + 0x20, &w0, 8), memcpy(desc + 0x80 + 0x28, &h0, 8);
        memcpy(desc + 0x80 + 0x30, &row0, 8);
        uint64_t off1 = 0x40000, size1 = 0x80000, w1 = 512, h1 = 512, row1 = 1024;
        memcpy(desc + 0x100 + 8, &off1, 8), memcpy(desc + 0x100 + 0x18, &size1, 8);
        memcpy(desc + 0x100 + 0x20, &w1, 8), memcpy(desc + 0x100 + 0x28, &h1, 8);
        memcpy(desc + 0x100 + 0x30, &row1, 8);
        HvVtdecSurface s;
        CHECK(hv_vtdec_surface_descriptor(desc, sizeof desc, 0, &s) == 1);
        CHECK(s.fourcc == VT_FOURCC('4', '4', '4', 'f'));
        CHECK(s.width == 512 && s.height == 512 && s.planes == 2);
        CHECK(s.first == 0 && s.length == 0xc0000 && s.npages == 48);
        CHECK(s.page_list == list && s.plane[0].offset == 0 && s.plane[0].row == 512);
        CHECK(s.plane[1].offset == 0x40000 && s.plane[1].row == 1024);
        CHECK(s.plane[1].width == 512 && s.plane[1].height == 512);
        uint64_t small = 0x80000;
        memcpy(desc + 0x18, &small, 8);
        CHECK(hv_vtdec_surface_descriptor(desc, sizeof desc, 0, &s) == 0);
        memcpy(desc + 0x18, &alloc, 8);
        list = 0x12345000u;
        memcpy(desc, &list, 4);
        CHECK(hv_vtdec_surface_descriptor(desc, sizeof desc, 0, &s) == 0);
    }
    /* the picture written into the guest's surface through the ops: 8x4, the left half white
       (940) and the right half black (64), neutral chroma (512), as 10-bit video-range samples
       in the high end of each 16-bit word */
    {
        uint8_t pixels[8 * 2 * 4 + 4 * 4 * 2];
        memset(pixels, 0, sizeof pixels);
        for (uint32_t y = 0; y < 4; y++)
            for (uint32_t x = 0; x < 8; x++) {
                uint16_t v = (uint16_t)((x < 4 ? 940 : 64) << 6);
                memcpy(pixels + (y * 8 + x) * 2, &v, 2);
            }
        for (uint32_t i = 0; i < 4 * 2; i++) {
            uint16_t c = (uint16_t)(512 << 6);
            memcpy(pixels + 64 + i * 4, &c, 2);
            memcpy(pixels + 64 + i * 4 + 2, &c, 2);
        }
        HvVtdecPicture pic;
        memset(&pic, 0, sizeof pic);
        pic.luma = pixels, pic.luma_pitch = 16;
        pic.chroma = pixels + 64, pic.chroma_pitch = 16;
        pic.width = 8, pic.height = 4;
        pic.fourcc = VT_FOURCC('x', '4', '2', '0');
        FakeLent f;
        memset(&f, 0, sizeof f);
        f.info.fourcc = VT_FOURCC('4', '4', '4', 'f');
        f.info.width = 8, f.info.height = 4, f.info.planes = 2;
        f.info.length = sizeof f.mem;
        f.info.plane[0].offset = 0, f.info.plane[0].row = 8;
        f.info.plane[0].width = 8, f.info.plane[0].height = 4;
        f.info.plane[1].offset = 32, f.info.plane[1].row = 16;
        f.info.plane[1].width = 8, f.info.plane[1].height = 4;
        HvVtdec *d = calloc(1, sizeof *d);
        CHECK(d != NULL);
        if (d) {
            d->lent = (HvVtdecLent){&f, fake_lent_open, fake_lent_write, fake_lent_close, fake_lent_wrote};
            CHECK(hv_vtdec_write_lent(d, 12, &pic, NULL, 0) == 1);
            CHECK(f.opens == 1 && f.closes == 1);
            CHECK(f.told == 1 && f.wrote_id == 12); /* the host copy hears of it, once the picture is in */
            int wrong = 0;
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 8; x++)
                    if (f.mem[y * 8 + x] != (x < 4 ? 255 : 0)) wrong++;
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 8; x++)
                    if (f.mem[32 + y * 16 + x * 2] != 128 || f.mem[32 + y * 16 + x * 2 + 1] != 128)
                        wrong++;
            CHECK(wrong == 0);
            CHECK(f.mem[96] == 0); /* nothing past the surface is written */
            /* a tile's region: 4x2 samples from (2, 0) at (4, 0); its chroma from source column
               1 (Cb 64 -> 0, Cr 960 -> 255) covers destination columns 4 and 5 */
            memset(f.mem, 0, sizeof f.mem);
            uint16_t cb = (uint16_t)(64 << 6), cr = (uint16_t)(960 << 6);
            memcpy(pixels + 64 + 1 * 4, &cb, 2);
            memcpy(pixels + 64 + 1 * 4 + 2, &cr, 2);
            HvVtdecRegion region = {2, 0, 4, 2, 4, 0};
            f.writes = 0;
            CHECK(hv_vtdec_write_lent(d, 12, &pic, &region, 0) == 1);
            CHECK(f.mem[4] == 255 && f.mem[5] == 255 && f.mem[6] == 0 && f.mem[7] == 0);
            CHECK(f.mem[0] == 0 && f.mem[3] == 0 && f.mem[12] == 255 && f.mem[15] == 0);
            CHECK(f.mem[40] == 0 && f.mem[41] == 255 && f.mem[42] == 0 && f.mem[43] == 255);
            CHECK(f.mem[44] == 128 && f.mem[45] == 128 && f.mem[46] == 128 && f.mem[47] == 128);
            CHECK(f.mem[32] == 0 && f.mem[48] == 0);
            /* an x420 surface holds the hardware decoder's picture as it is: copied, not converted */
            memset(f.mem, 0, sizeof f.mem);
            f.info.fourcc = VT_FOURCC('x', '4', '2', '0');
            f.info.plane[0].offset = 0, f.info.plane[0].row = 16;
            f.info.plane[0].width = 8, f.info.plane[0].height = 4;
            f.info.plane[1].offset = 64, f.info.plane[1].row = 16;
            f.info.plane[1].width = 4, f.info.plane[1].height = 2;
            CHECK(hv_vtdec_write_lent(d, 12, &pic, NULL, 0) == 1);
            CHECK(memcmp(f.mem, pixels, sizeof pixels) == 0);
            /* a 420f picture drawn into a 420f surface (a wallpaper tile's own format): copied row
               for row, luma and chroma as they are */
            uint8_t tile[8 * 4 + 4 * 2 * 2];
            for (size_t i = 0; i < sizeof tile; i++) tile[i] = (uint8_t)(i * 7 + 1);
            HvVtdecPicture p420f;
            memset(&p420f, 0, sizeof p420f);
            p420f.luma = tile, p420f.luma_pitch = 8;
            p420f.chroma = tile + 32, p420f.chroma_pitch = 8;
            p420f.width = 8, p420f.height = 4;
            p420f.fourcc = VT_FOURCC('4', '2', '0', 'f');
            memset(f.mem, 0, sizeof f.mem);
            f.info.fourcc = VT_FOURCC('4', '2', '0', 'f');
            f.info.plane[0].offset = 0, f.info.plane[0].row = 8;
            f.info.plane[0].width = 8, f.info.plane[0].height = 4;
            f.info.plane[1].offset = 32, f.info.plane[1].row = 8;
            f.info.plane[1].width = 4, f.info.plane[1].height = 2;
            CHECK(hv_vtdec_write_lent(d, 12, &p420f, NULL, 0) == 1);
            CHECK(memcmp(f.mem, tile, sizeof tile) == 0);
            CHECK(f.mem[48] == 0); /* nothing past the surface is written */
            /* another format, a surface too small, or a surface the mapper does not have: not written */
            memset(f.mem, 0, sizeof f.mem);
            f.info.fourcc = VT_FOURCC('B', 'G', 'R', 'A');
            CHECK(hv_vtdec_write_lent(d, 12, &pic, NULL, 0) == 0);
            f.info.fourcc = VT_FOURCC('4', '4', '4', 'f');
            f.info.width = 4, f.info.height = 4;
            CHECK(hv_vtdec_write_lent(d, 12, &pic, NULL, 0) == 0);
            f.info.width = 8, f.info.height = 4;
            CHECK(hv_vtdec_write_lent(d, 99, &pic, NULL, 0) == 0);
            CHECK(f.opens == 7 && f.closes == 6);
            free(d);
        }
    }
}

/* The decoder session path: the create opens (where the host has a hardware H.264 decoder, as
   the build Mac does), the format description is taken — its size read out of the
   ImageDescription, Dpba sent — and a frame asks for a buffer that no host can answer yet. */
static void check_sessions(void) {
    HvVtdec d;
    memset(&d, 0, sizeof d);
    d.advertise = 1;
    int32_t st;
    uint8_t out[4096];
    uint32_t rlen, gver;
    int32_t err;
    uint32_t n;

    /* A format description as a `dsta` carries one: the 86-byte ImageDescription with its codec
       and size, then an avcC atom. */
    static uint8_t fd[128];
    uint32_t fdlen = 0;
    memset(fd, 0, sizeof fd);
    fd[3] = 0, fd[4] = 'a', fd[5] = 'v', fd[6] = 'c', fd[7] = '1'; /* codec at +4 */
    fd[32] = 1920 >> 8, fd[33] = 1920 & 0xff; /* width at +32 */
    fd[34] = 1080 >> 8, fd[35] = 1080 & 0xff; /* height at +34 */
    fd[84] = 0, fd[85] = 0;
    fdlen = 86;
    be32set(fd + fdlen, 15), memcpy(fd + fdlen + 4, "avcC", 4); /* an extension atom */
    fd[fdlen + 8] = 1, fd[fdlen + 9] = 0x64, fd[fdlen + 10] = 0, fd[fdlen + 11] = 0x0b;
    fd[fdlen + 12] = 0xff, fd[fdlen + 13] = 0xe0, fd[fdlen + 14] = 0;
    fdlen += 15;

    uint8_t req[1024];
    HvVtdecMsg rm;
    /* the create opens the session (its request's UUID is 0x11..): ,err 0 */
    n = 0;
    put_header(req, &n, "+dec", 1, 200);
    put_param(req, &n, K_COD, "=s32", be32key("avc1"));
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &err) == 1 && err == 0);
    /* the ,cod was not a codec this host knows: refused */
    n = 0;
    put_header(req, &n, "+dec", 1, 201);
    put_param(req, &n, K_COD, "=s32", be32key("av01"));
    put_param(req, &n, K_VER, "=u32", 6);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &err) == 1 && err == -12906);

    /* the session the create opened (the test names it 0x33..): a frame before any format is
       answered no decoder */
    uint8_t uuid[16];
    memset(uuid, 0x33, sizeof uuid);
    d.sessions[0].used = 1;
    memcpy(d.sessions[0].uuid, uuid, 16);
    n = 0;
    put_header(req, &n, "dfrm", 1, 202);
    memcpy(req + 16, uuid, 16);
    put_param_u64(req, &n, K_FRM, "=s64", 1);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &err) == 1 && err == 311); /* NO_DECODER */
    n = 0;
    put_header(req, &n, "dsta", 1, 203);
    memcpy(req + 16, uuid, 16);
    {
        uint8_t *a = req + n;
        be32set(a, 16 + fdlen);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",fds"));
        memcpy(a + 12, "=fds", 4);
        memcpy(a + 16, fd, fdlen);
        n += 16 + fdlen;
    }
    /* the format description is taken: its size read out of the ImageDescription, and Dpba sent
       from the device. The answer to a frame then asks for a buffer, which the device holds. */
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &err) == 1 && err == 0);
    CHECK(d.sessions[0].started == 1);
    CHECK(d.sessions[0].width == 1920 && d.sessions[0].height == 1080);
    CHECK(d.sessions[0].fd_len == fdlen);

    /* dcan: this host decodes nothing, so no new format description is taken */
    n = 0;
    put_header(req, &n, "dcan", 1, 204);
    memcpy(req + 16, uuid, 16);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    int32_t can = -1;
    CHECK(hv_vtdec_msg_s32(&rm, K_CAN, &can) == 1 && can == 0);
    CHECK(rm.p_len == 20); /* ,can alone, no ,err */

    /* dsup, dcop and dset: the properties Apple's decoder has */
    n = 0;
    put_header(req, &n, "dsup", 1, 205);
    memcpy(req + 16, uuid, 16);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    const uint8_t *pls;
    uint32_t plen;
    CHECK(hv_vtdec_msg_plist(&rm, K_SUP, &pls, &plen) == 1);
    CHECK(plen && memmem(pls, plen, "RealTime", 8));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &err) == 1 && err == 0);
    d.sessions[0].used = 0; /* the table is the test's to leave clean */
    free(d.sessions[0].fd);
    d.sessions[0].fd = NULL;
}

/* A session past its format description: a frame asks the guest for a buffer (`Dbuf`), and the
   guest's answer fails the frame (`Demt`) and names the buffer unused (`Dfub`). Nothing is
   decoded and no guest memory is written. */
static void check_frame(void) {
    HvVtdec d;
    memset(&d, 0, sizeof d);
    d.sessions[0].used = 1;
    d.sessions[0].started = 1;
    d.sessions[0].codec = HV_VTDEC_H264;
    d.sessions[0].width = 640;
    d.sessions[0].height = 360;
    memset(d.sessions[0].uuid, 0x44, 16);
    nsent = 0;
    int32_t st;
    uint32_t rlen, gver;
    uint8_t out[2048];
    uint8_t req[256];
    uint32_t n = 0;
    put_header(req, &n, "dfrm", 1, 300);
    memset(req + 16, 0x44, 16);
    put_param_u64(req, &n, be32key(",frm"), "=s64", 7);
    /* a sample buffer: the device joins its bytes and hands them on, it reads none of them (no
       decoder runs), so a stub is enough */
    static const uint8_t stub[] = {0, 0, 0, 32, 's', 'b', 'u', 'f', 0, 0, 0, 0};
    put_param_bytes(req, &n, be32key(",sbf"), "=sbf", stub, (uint32_t)sizeof stub);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    /* a synchronous frame's answer is held back for its emit (the reference host's order): the
       element carries the slot's status alone, and the reply goes after the frame's Demt */
    CHECK(rlen == 0 && st == 0);
    CHECK(d.sessions[0].reply_len > 0 && d.sessions[0].pending == 1);
    /* the buffer request went out, and the session waits for its answer */
    CHECK(nsent == 1 && !memcmp(sent[0] + 8, "Dbuf", 4));
    CHECK(be32get(sent[0] + 12) == 2); /* HOST_EXPECTS_REPLY */
    CHECK(d.sessions[0].pending == 1);
    /* the guest's answer: a buffer's UUID, which the frame then fails with and frees */
    uint8_t reply[128];
    uint32_t rn = 0;
    put_header(reply, &rn, "Dbuf", 8, be64get(sent[0] + 32));
    memset(reply + 16, 0x44, 16);
    put_param(reply, &rn, be32key(",err"), "=s32", 0);
    {
        uint8_t *a = reply + rn;
        be32set(a, 32);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",uui"));
        memcpy(a + 12, "=uui", 4);
        memset(a + 16, 0x55, 16);
        rn += 32;
    }
    nsent = 0;
    HvVtdecMsg g;
    CHECK(hv_vtdec_msg_parse(&g, reply, rn));
    CHECK(hv_vtdec_handle_host_reply(&d, &g, &st) == 1);
    CHECK(nsent == 3);
    CHECK(!memcmp(sent[0] + 8, "Demt", 4));
    CHECK(!memcmp(sent[1] + 8, "Dfub", 4));
    /* the held-back answer, after the emit and the Dfub: the guest's VideoToolbox reads the
       frame (and the buffer's fate) before its decode call returns */
    CHECK(!memcmp(sent[2] + 8, "dfrm", 4));
    CHECK(be32get(sent[2] + 12) == 4); /* REPLY_TO_GUEST */
    CHECK(be64get(sent[2] + 32) == 300); /* the dfrm's own identifier */
    /* the frame failed rather than naming a picture: kVTVideoDecoderBadDataErr in its ,err and
       no buffer, so the guest shows nothing instead of a stale frame */
    int32_t frame_err = 0;
    HvVtdecMsg dm;
    CHECK(hv_vtdec_msg_parse(&dm, sent[0], sent_len[0]));
    CHECK(hv_vtdec_msg_s32(&dm, be32key(",err"), &frame_err) == 1 && frame_err == -12909);
    CHECK(hv_vtdec_msg_uuid(&dm, be32key(",uui"), (uint8_t[16]){0}) == 0);
    /* Dfub names the buffer in an =ui+ */
    HvVtdecMsg fm;
    uint8_t uuids[32];
    uint32_t got = 0;
    CHECK(hv_vtdec_msg_parse(&fm, sent[1], sent_len[1]));
    CHECK(hv_vtdec_msg_all(&fm, be32key(",ui+"), be32key("=ui+"), uuids, sizeof uuids, &got) == 1);
    CHECK(got == 16 && uuids[0] == 0x55);
    CHECK(d.sessions[0].pending == 0);

    /* A sample buffer that reads — its sdat atom, and an avcC record in the format description
       — builds its Annex B access unit and asks the decoder for the picture. This test's device
       has no decoder engine (d.decode is NULL), so the frame fails at the decoder, which the
       log says: the access unit was built and handed on. */
    uint8_t fd[86 + 8 + 32]; /* the test's own: the session never frees it here */
    memset(fd, 0, sizeof fd);
    fd[4] = 'a', fd[5] = 'v', fd[6] = 'c', fd[7] = '1';
    fd[32] = 640 >> 8, fd[33] = 640 & 0xff;
    fd[34] = 360 >> 8, fd[35] = 360 & 0xff;
    static const uint8_t avcc[] = {1, 0x42, 0, 0x1e, 0xff, 0xe1, 0, 4, 0x67, 0x42, 0xc0, 0x1e,
                                    0x01, 0, 3, 0x68, 0xce, 0x38};
    be32set(fd + 86, (uint32_t)(8 + sizeof avcc));
    memcpy(fd + 90, "avcC", 4);
    memcpy(fd + 94, avcc, sizeof avcc);
    d.sessions[0].fd = fd;
    d.sessions[0].fd_len = 94 + (uint32_t)sizeof avcc;
    uint8_t frame_req[256];
    uint32_t fn = 0;
    static const uint8_t slice[] = {0x65, 0x88};
    uint8_t sbf[8 + 8 + 4 + sizeof slice];
    uint32_t sn = 0;
    be32set(sbf + sn, (uint32_t)sizeof sbf), memcpy(sbf + sn + 4, "sbuf", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)(8 + 4 + sizeof slice)), memcpy(sbf + sn + 4, "sdat", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)sizeof slice), sn += 4;
    memcpy(sbf + sn, slice, sizeof slice), sn += (uint32_t)sizeof slice;
    put_header(frame_req, &fn, "dfrm", 1, 301);
    memset(frame_req + 16, 0x44, 16);
    put_param_u64(frame_req, &fn, be32key(",frm"), "=s64", 8);
    put_param_bytes(frame_req, &fn, be32key(",sbf"), "=sbf", sbf, sn);
    nsent = 0;
    CHECK(hv_vtdec_answer(&d, frame_req, fn, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(nsent == 1 && !memcmp(sent[0] + 8, "Dbuf", 4));
    rn = 0;
    put_header(reply, &rn, "Dbuf", 8, be64get(sent[0] + 32));
    memset(reply + 16, 0x44, 16);
    put_param(reply, &rn, be32key(",err"), "=s32", 0);
    {
        uint8_t *a = reply + rn;
        be32set(a, 32);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",uui"));
        memcpy(a + 12, "=uui", 4);
        memset(a + 16, 0x66, 16);
        rn += 32;
    }
    nsent = 0;
    last_log[0] = 0;
    CHECK(hv_vtdec_msg_parse(&g, reply, rn));
    CHECK(hv_vtdec_handle_host_reply(&d, &g, &st) == 1);
    CHECK(nsent == 3 && !memcmp(sent[0] + 8, "Demt", 4) && !memcmp(sent[1] + 8, "Dfub", 4) &&
          !memcmp(sent[2] + 8, "dfrm", 4)); /* the second frame's held-back answer, after its emit */
    CHECK(strstr(last_log, "no decoder engine") != NULL);
    CHECK(d.sessions[0].sbf == NULL && d.sessions[0].sbf_len == 0);

    /* Two frames the guest sends ahead — its decode returned at once, as an asynchronous one
       does: the first asks for its buffer, and the second waits behind it without a second
       request (pending stays 1, and its frame is kept), then gets the request once the first
       frame's answer has come, so no frame is dropped or taken for the other. */
    uint8_t ahead[256];
    uint32_t an = 0;
    nsent = 0;
    put_header(ahead, &an, "dfrm", 1, 302);
    memset(ahead + 16, 0x44, 16);
    put_param_u64(ahead, &an, be32key(",frm"), "=s64", 9);
    put_param_bytes(ahead, &an, be32key(",sbf"), "=sbf", sbf, sn);
    CHECK(hv_vtdec_answer(&d, ahead, an, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(nsent == 1 && !memcmp(sent[0] + 8, "Dbuf", 4));
    CHECK(d.sessions[0].pending == 1 && d.sessions[0].nlater == 0);
    uint64_t ahead_req = be64get(sent[0] + 32);
    an = 0;
    put_header(ahead, &an, "dfrm", 1, 303);
    memset(ahead + 16, 0x44, 16);
    put_param_u64(ahead, &an, be32key(",frm"), "=s64", 10);
    put_param_bytes(ahead, &an, be32key(",sbf"), "=sbf", sbf, sn);
    nsent = 0;
    CHECK(hv_vtdec_answer(&d, ahead, an, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(nsent == 0 && d.sessions[0].pending == 1 && d.sessions[0].nlater == 1);
    CHECK(d.sessions[0].frame_id == 9 && d.sessions[0].later[0].frame_id == 10);
    /* the first frame's answer: it fails (no decoder engine), and the second frame's buffer is
       asked for then, in its own frame's name */
    rn = 0;
    put_header(reply, &rn, "Dbuf", 8, ahead_req);
    memset(reply + 16, 0x44, 16);
    put_param(reply, &rn, be32key(",err"), "=s32", 0);
    {
        uint8_t *a = reply + rn;
        be32set(a, 32);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",uui"));
        memcpy(a + 12, "=uui", 4);
        memset(a + 16, 0x77, 16);
        rn += 32;
    }
    nsent = 0;
    CHECK(hv_vtdec_msg_parse(&g, reply, rn));
    CHECK(hv_vtdec_handle_host_reply(&d, &g, &st) == 1);
    CHECK(nsent == 4 && !memcmp(sent[0] + 8, "Demt", 4) && !memcmp(sent[1] + 8, "Dfub", 4) &&
          !memcmp(sent[2] + 8, "dfrm", 4) && !memcmp(sent[3] + 8, "Dbuf", 4));
    CHECK(be64get(sent[2] + 32) == 302); /* the accepted frame's held-back answer, after its emit */
    HvVtdecMsg bm;
    int64_t bframe = 0;
    CHECK(hv_vtdec_msg_parse(&bm, sent[3], sent_len[3]));
    CHECK(hv_vtdec_msg_s64(&bm, be32key(",frm"), &bframe) == 1 && bframe == 10);
    CHECK(d.sessions[0].pending == 1 && d.sessions[0].nlater == 0 && d.sessions[0].frame_id == 10);
    /* the second frame's answer: it fails too, and nothing waits behind it */
    uint64_t second_req = be64get(sent[3] + 32);
    rn = 0;
    put_header(reply, &rn, "Dbuf", 8, second_req);
    memset(reply + 16, 0x44, 16);
    put_param(reply, &rn, be32key(",err"), "=s32", 0);
    {
        uint8_t *a = reply + rn;
        be32set(a, 32);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",uui"));
        memcpy(a + 12, "=uui", 4);
        memset(a + 16, 0x88, 16);
        rn += 32;
    }
    nsent = 0;
    CHECK(hv_vtdec_msg_parse(&g, reply, rn));
    CHECK(hv_vtdec_handle_host_reply(&d, &g, &st) == 1);
    CHECK(nsent == 3 && !memcmp(sent[0] + 8, "Demt", 4) && !memcmp(sent[1] + 8, "Dfub", 4) &&
          !memcmp(sent[2] + 8, "dfrm", 4)); /* the promoted frame's held-back answer, after its emit */
    CHECK(be64get(sent[2] + 32) == 303);
    CHECK(d.sessions[0].sbf == NULL && d.sessions[0].pending == 0 && d.sessions[0].nlater == 0);
    d.sessions[0].fd = NULL, d.sessions[0].fd_len = 0;
}

/* The surface a frame's buffer lent is let go of with `rels` once the frame's emit is out; a
   `Dbuf` past its wait fails its frame (kVTParameterErr), its held-back answer after it; an
   answer that arrives then is a buffer no frame takes (Dfub, and its surface let go of); an
   unknown message is answered unimplemented, not with silence. */
static void check_release_timeout(void) {
    HvVtdec d;
    memset(&d, 0, sizeof d);
    d.sessions[0].used = 1;
    d.sessions[0].started = 1;
    d.sessions[0].codec = HV_VTDEC_H264;
    d.sessions[0].width = 640;
    d.sessions[0].height = 360;
    memset(d.sessions[0].uuid, 0x44, 16);
    int32_t st;
    uint32_t rlen, gver;
    uint8_t out[2048];
    uint8_t req[256], reply[256];
    static const uint8_t stub[] = {0, 0, 0, 32, 's', 'b', 'u', 'f', 0, 0, 0, 0};
    uint32_t n, rn;
    HvVtdecMsg g;

    /* a frame whose `Dbuf` the guest never answers: past the wait the frame fails, and the
       held-back answer goes after the failure */
    n = 0;
    put_header(req, &n, "dfrm", 1, 400);
    memset(req + 16, 0x44, 16);
    put_param_u64(req, &n, be32key(",frm"), "=s64", 1);
    put_param_bytes(req, &n, be32key(",sbf"), "=sbf", stub, (uint32_t)sizeof stub);
    nsent = 0;
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(rlen == 0 && d.sessions[0].pending == 1);
    CHECK(nsent == 1 && !memcmp(sent[0] + 8, "Dbuf", 4));
    uint64_t dbuf_req = be64get(sent[0] + 32);
    d.sessions[0].dbuf_at = hv_vtdec_now_ms() - HV_VTDEC_DBUF_WAIT_MS - 1;
    nsent = 0;
    hv_vtdec_wire_timeout(&d);
    CHECK(nsent == 2 && !memcmp(sent[0] + 8, "Demt", 4) && !memcmp(sent[1] + 8, "dfrm", 4));
    {
        HvVtdecMsg dm;
        int32_t ferr = 0;
        CHECK(hv_vtdec_msg_parse(&dm, sent[0], sent_len[0]));
        CHECK(hv_vtdec_msg_s32(&dm, be32key(",err"), &ferr) == 1 && ferr == -12902);
    }
    CHECK(be64get(sent[1] + 32) == 400); /* the held-back answer, the dfrm's identifier */
    CHECK(d.sessions[0].sbf == NULL && d.sessions[0].pending == 0);

    /* the guest's answer arrives late, and it lends a surface: a buffer no frame takes is
       named unused (Dfub), its surface let go of (rels), and nothing decodes */
    rn = 0;
    be32set(reply + rn, 48), memcpy(reply + rn + 4, "subs", 4);
    be32set(reply + rn + 8, 0), be32set(reply + rn + 12, 562); /* the lent surface 562 */
    rn += 48;
    put_header(reply, &rn, "Dbuf", 8, dbuf_req);
    memcpy(reply + 64, d.sessions[0].uuid, 16); /* the header sits past the subs atom */
    put_param(reply, &rn, be32key(",err"), "=s32", 0);
    {
        uint8_t *a = reply + rn;
        be32set(a, 32);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",uui"));
        memcpy(a + 12, "=uui", 4);
        memset(a + 16, 0x55, 16);
        rn += 32;
    }
    nsent = 0;
    CHECK(hv_vtdec_msg_parse(&g, reply, rn));
    CHECK(hv_vtdec_handle_host_reply(&d, &g, &st) == 1);
    CHECK(nsent == 2 && !memcmp(sent[0] + 8, "Dfub", 4));
    CHECK(!memcmp(sent[1] + 4, "rels", 4)); /* the bare box, not a message */
    CHECK(be64get(sent[1] + 8) == 562);

    /* a frame whose buffer's answer lends a surface: the surface goes back once the emit and
       the Dfub are out, before the frame's held-back answer */
    n = 0;
    put_header(req, &n, "dfrm", 1, 402);
    memset(req + 16, 0x44, 16);
    put_param_u64(req, &n, be32key(",frm"), "=s64", 2);
    put_param_bytes(req, &n, be32key(",sbf"), "=sbf", stub, (uint32_t)sizeof stub);
    nsent = 0;
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(rlen == 0);
    uint64_t req2 = be64get(sent[0] + 32);
    rn = 0;
    be32set(reply + rn, 48), memcpy(reply + rn + 4, "subs", 4);
    be32set(reply + rn + 8, 0), be32set(reply + rn + 12, 563);
    rn += 48;
    put_header(reply, &rn, "Dbuf", 8, req2);
    memcpy(reply + 64, d.sessions[0].uuid, 16);
    put_param(reply, &rn, be32key(",err"), "=s32", 0);
    {
        uint8_t *a = reply + rn;
        be32set(a, 32);
        memcpy(a + 4, "para", 4);
        be32set(a + 8, be32key(",uui"));
        memcpy(a + 12, "=uui", 4);
        memset(a + 16, 0x66, 16);
        rn += 32;
    }
    nsent = 0;
    CHECK(hv_vtdec_msg_parse(&g, reply, rn));
    CHECK(hv_vtdec_handle_host_reply(&d, &g, &st) == 1);
    CHECK(nsent == 4);
    CHECK(!memcmp(sent[0] + 8, "Demt", 4) && !memcmp(sent[1] + 8, "Dfub", 4));
    CHECK(!memcmp(sent[2] + 4, "rels", 4) && be64get(sent[2] + 8) == 563);
    CHECK(!memcmp(sent[3] + 8, "dfrm", 4) && be64get(sent[3] + 32) == 402);
    CHECK(d.sessions[0].lent == 0 && d.sessions[0].pending == 0);

    /* a message the host does not know: answered unimplemented, not with silence */
    n = 0;
    put_header(req, &n, "dzzz", 1, 403);
    memset(req + 16, 0x44, 16);
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    {
        HvVtdecMsg um;
        int32_t uerr = 0;
        CHECK(hv_vtdec_msg_parse(&um, out, rlen));
        CHECK(hv_vtdec_msg_s32(&um, be32key(",err"), &uerr) == 1 && uerr == -12782);
    }
}

/* The Annex B access unit from a stored sample buffer and the format description's record:
   the record's parameter sets, then the sample's NAL units, each after a start code. */
static void check_annexb(void) {
    HvVtdecSession s;
    memset(&s, 0, sizeof s);
    uint8_t fd[86 + 8 + 64];
    uint8_t sbf[8 + 8 + 4 + 16];
    uint8_t rec[64];
    uint32_t rn = 0;

    /* hvcC: 23 bytes of header, one array (a VPS), one NAL unit of 4 bytes; then the sample's
       own NAL unit, length-prefixed with 4 bytes as the record says */
    memset(rec, 0, sizeof rec);
    rec[21] = 3; /* lengthSizeMinusOne: 4 */
    rec[22] = 1; /* numOfArrays */
    rec[23] = 32, rec[24] = 0, rec[25] = 1; /* array of one VPS */
    rec[26] = 0, rec[27] = 4;
    rec[28] = 0x40, rec[29] = 0x01, rec[30] = 0x0c, rec[31] = 0x01;
    rn = 32;
    memset(fd, 0, sizeof fd);
    be32set(fd + 86, 8 + rn);
    memcpy(fd + 90, "hvcC", 4);
    memcpy(fd + 94, rec, rn);
    s.fd = fd, s.fd_len = 94 + rn;
    static const uint8_t nal[] = {0x26, 0x01, 0xaa, 0xbb, 0xcc};
    uint32_t sn = 0;
    be32set(sbf + sn, (uint32_t)(8 + 8 + 4 + sizeof nal)), memcpy(sbf + sn + 4, "sbuf", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)(8 + 4 + sizeof nal)), memcpy(sbf + sn + 4, "sdat", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)sizeof nal), sn += 4;
    memcpy(sbf + sn, nal, sizeof nal), sn += (uint32_t)sizeof nal;
    s.sbf = sbf, s.sbf_len = sn;
    s.codec = HV_VTDEC_HEVC;
    uint8_t *au = NULL;
    uint32_t n = hv_vtdec_annexb(&s, &au);
    static const uint8_t want_hevc[] = {0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01, 0, 0, 0, 1, 0x26, 0x01, 0xaa, 0xbb, 0xcc};
    CHECK(n == sizeof want_hevc && au && !memcmp(au, want_hevc, n));
    free(au);

    /* a record with no SPS: the sample's NAL header is left as it is */
    static const uint8_t wide[] = {0x06, 0x06, 0xaa};
    sn = 0;
    be32set(sbf + sn, (uint32_t)(8 + 8 + 4 + sizeof wide)), memcpy(sbf + sn + 4, "sbuf", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)(8 + 4 + sizeof wide)), memcpy(sbf + sn + 4, "sdat", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)sizeof wide), sn += 4;
    memcpy(sbf + sn, wide, sizeof wide), sn += (uint32_t)sizeof wide;
    s.sbf = sbf, s.sbf_len = sn;
    au = NULL;
    n = hv_vtdec_annexb(&s, &au);
    static const uint8_t want_wide[] = {0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01, 0, 0, 0, 1, 0x06, 0x06, 0xaa};
    CHECK(n == sizeof want_wide && au && !memcmp(au, want_wide, n));
    free(au);

    /* hvcC with a VPS, SPS and PPS: the SPS says 5 temporal sub-layers (sps_max_sub_layers_minus1
       4), so a sample NAL unit at TemporalId 5 (nuh_temporal_id_plus1 6) comes out at the highest
       it names (4, plus1 5), and one within them (TemporalId 4, plus1 5) is left as it is */
    static const uint8_t hvcc_sps[] = {
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 3,
        32, 0, 1, 0, 4, 0x40, 0x01, 0x0c, 0x01,
        33, 0, 1, 0, 4, 0x42, 0x01, 0x08, 0x22,
        34, 0, 1, 0, 3, 0x44, 0x01, 0xc1,
    };
    memcpy(rec, hvcc_sps, sizeof hvcc_sps);
    rn = (uint32_t)sizeof hvcc_sps;
    memset(fd, 0, sizeof fd);
    be32set(fd + 86, 8 + rn);
    memcpy(fd + 90, "hvcC", 4);
    memcpy(fd + 94, rec, rn);
    s.fd = fd, s.fd_len = 94 + rn;
    static const uint8_t tsa[] = {0, 0, 0, 4, 0x06, 0x06, 0xaa, 0xbb, 0, 0, 0, 3, 0x02, 0x05, 0xcc};
    sn = 0;
    be32set(sbf + sn, (uint32_t)(8 + 8 + sizeof tsa)), memcpy(sbf + sn + 4, "sbuf", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)(8 + sizeof tsa)), memcpy(sbf + sn + 4, "sdat", 4), sn += 8;
    memcpy(sbf + sn, tsa, sizeof tsa), sn += (uint32_t)sizeof tsa;
    s.sbf = sbf, s.sbf_len = sn;
    au = NULL;
    n = hv_vtdec_annexb(&s, &au);
    static const uint8_t want_tsa[] = {0, 0, 0, 1, 0x40, 0x01, 0x0c, 0x01, 0, 0, 0, 1, 0x42, 0x01, 0x08, 0x22,
                                       0, 0, 0, 1, 0x44, 0x01, 0xc1, 0, 0, 0, 1, 0x06, 0x05, 0xaa, 0xbb,
                                       0, 0, 0, 1, 0x02, 0x05, 0xcc};
    CHECK(n == sizeof want_tsa && au && !memcmp(au, want_tsa, n));
    free(au);

    /* avcC: SPS and PPS, then the sample's slice */
    static const uint8_t avcc[] = {1, 0x42, 0, 0x1e, 0xff, 0xe1, 0, 4, 0x67, 0x42, 0xc0, 0x1e,
                                    0x01, 0, 3, 0x68, 0xce, 0x38};
    memcpy(rec, avcc, sizeof avcc);
    rn = (uint32_t)sizeof avcc;
    memset(fd, 0, sizeof fd);
    be32set(fd + 86, 8 + rn);
    memcpy(fd + 90, "avcC", 4);
    memcpy(fd + 94, rec, rn);
    s.fd = fd, s.fd_len = 94 + rn;
    static const uint8_t slice[] = {0x65, 0x88};
    sn = 0;
    be32set(sbf + sn, (uint32_t)(8 + 8 + 4 + sizeof slice)), memcpy(sbf + sn + 4, "sbuf", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)(8 + 4 + sizeof slice)), memcpy(sbf + sn + 4, "sdat", 4), sn += 8;
    be32set(sbf + sn, (uint32_t)sizeof slice), sn += 4;
    memcpy(sbf + sn, slice, sizeof slice), sn += (uint32_t)sizeof slice;
    s.sbf = sbf, s.sbf_len = sn;
    s.codec = HV_VTDEC_H264;
    au = NULL;
    n = hv_vtdec_annexb(&s, &au);
    static const uint8_t want_h264[] = {0, 0, 0, 1, 0x67, 0x42, 0xc0, 0x1e, 0, 0, 0, 1, 0x68, 0xce, 0x38,
                                        0, 0, 0, 1, 0x65, 0x88};
    CHECK(n == sizeof want_h264 && au && !memcmp(au, want_h264, n));
    free(au);

    /* a sample buffer with no sdat atom: no access unit, nothing allocated */
    be32set(sbf, 8), memcpy(sbf + 4, "sbuf", 4);
    s.sbf = sbf, s.sbf_len = 8;
    au = NULL;
    CHECK(hv_vtdec_annexb(&s, &au) == 0 && au == NULL);

    /* no format description: no access unit */
    s.fd = NULL, s.fd_len = 0;
    CHECK(hv_vtdec_annexb(&s, &au) == 0 && au == NULL);
}

/* One frame the encoder's callback hands back, waited for on its condition variable. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    OSStatus status;
    CMSampleBufferRef sample;
} EncodeWait;

static void encoded(void *refcon, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    (void)source, (void)flags;
    EncodeWait *w = refcon;
    pthread_mutex_lock(&w->mu);
    w->status = status;
    if (status == noErr && sample) w->sample = (CMSampleBufferRef)CFRetain(sample);
    w->done = 1;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

static void set_number(VTSessionRef s, CFStringRef key, int32_t v) {
    CFNumberRef n = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &v);
    if (n) {
        VTSessionSetProperty(s, key, n);
        CFRelease(n);
    }
}

/* Encodes one frame of W x H, white on the left half and black on the right, with VideoToolbox's
   encoder for `type`, and returns the sample (retained). NULL if it could not be encoded, with
   the status in *why. */
static CMSampleBufferRef encode(int codec, CMVideoCodecType type, const char *name, OSStatus *why) {
    *why = noErr;
    CVPixelBufferRef pb = NULL;
    CVReturn kr = CVPixelBufferCreate(kCFAllocatorDefault, W, H, kCVPixelFormatType_32BGRA, NULL, &pb);
    if (kr != kCVReturnSuccess || !pb) {
        fprintf(stderr, "%s: CVPixelBufferCreate failed (%d)\n", name, (int)kr);
        *why = (OSStatus)kr;
        return NULL;
    }
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    size_t stride = CVPixelBufferGetBytesPerRow(pb);
    for (int y = 0; y < H; y++) {
        uint8_t *row = base + (size_t)y * stride;
        for (int x = 0; x < W; x++) {
            uint8_t v = x < W / 2 ? 255 : 0;
            row[x * 4 + 0] = v, row[x * 4 + 1] = v, row[x * 4 + 2] = v, row[x * 4 + 3] = 255;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);

    EncodeWait w;
    memset(&w, 0, sizeof w);
    pthread_mutex_init(&w.mu, NULL);
    pthread_cond_init(&w.cv, NULL);
    VTCompressionSessionRef enc = NULL;
    /* The 27 SDKs pass the callback and its refcon to VTCompressionSessionCreate directly; the
       earlier ones pass a VTCompressionOutputCallbackRecord. */
#if (defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000) || \
    (defined(__IPHONE_OS_VERSION_MAX_ALLOWED) && __IPHONE_OS_VERSION_MAX_ALLOWED >= 270000)
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, W, H, type, NULL, NULL, NULL, encoded, &w, &enc);
#else
    VTCompressionOutputCallbackRecord record = {encoded, &w};
    OSStatus st = VTCompressionSessionCreate(kCFAllocatorDefault, W, H, type, NULL, NULL, NULL, &record, &enc);
#endif
    if (st != noErr || !enc) {
        fprintf(stderr, "%s: VTCompressionSessionCreate failed (%d)\n", name, (int)st);
        *why = st ? st : -1;
        if (enc) CFRelease(enc);
        pthread_cond_destroy(&w.cv);
        pthread_mutex_destroy(&w.mu);
        CVPixelBufferRelease(pb);
        return NULL;
    }
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
    set_number(enc, kVTCompressionPropertyKey_MaxKeyFrameInterval, 1);
    VTSessionSetProperty(enc, kVTCompressionPropertyKey_ProfileLevel,
                         codec == HV_VTDEC_H264 ? kVTProfileLevel_H264_Baseline_AutoLevel
                                                : kVTProfileLevel_HEVC_Main_AutoLevel);
    VTCompressionSessionPrepareToEncodeFrames(enc);
    VTEncodeInfoFlags info = 0;
    st = VTCompressionSessionEncodeFrame(enc, pb, CMTimeMake(0, 30), CMTimeMake(1, 30), NULL, NULL, &info);
    if (st == noErr) st = VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    struct timespec until = {tv.tv_sec + 5, (long)tv.tv_usec * 1000};
    pthread_mutex_lock(&w.mu);
    while (st == noErr && !w.done)
        if (pthread_cond_timedwait(&w.cv, &w.mu, &until) == ETIMEDOUT) break;
    int done = w.done;
    OSStatus status = w.status;
    CMSampleBufferRef out = w.sample;
    w.sample = NULL;
    pthread_mutex_unlock(&w.mu);
    if (st != noErr || !done) {
        *why = st ? st : -1;
        /* The encoder stalled or refused: drop it before the wait's locks go, so no callback
           comes back into w after it is gone. */
        VTCompressionSessionInvalidate(enc);
        CFRelease(enc);
        pthread_mutex_lock(&w.mu);
        CMSampleBufferRef late = w.sample;
        w.sample = NULL;
        pthread_mutex_unlock(&w.mu);
        if (late) CFRelease(late);
        if (out) CFRelease(out);
        out = NULL;
    } else {
        VTCompressionSessionInvalidate(enc);
        CFRelease(enc);
        if (status != noErr) {
            fprintf(stderr, "%s: encoder returned %d\n", name, (int)status);
            *why = status;
            if (out) CFRelease(out);
            out = NULL;
        }
    }
    pthread_cond_destroy(&w.cv);
    pthread_mutex_destroy(&w.mu);
    CVPixelBufferRelease(pb);
    return out;
}

/* The decoded picture's halves: white on the left, black on the right, its 10-bit luma samples
   (video range: black 64, white 940) close enough for the encoder's colours. */
static void check_picture(const char *name, const HvVtdecPicture *pic) {
    double left = 0, right = 0;
    for (uint32_t y = 0; y < pic->height; y++) {
        const uint8_t *row = pic->luma + (size_t)y * pic->luma_pitch;
        for (uint32_t x = 0; x < pic->width; x++) {
            double v = (double)(row[x * 2] | row[x * 2 + 1] << 8);
            if (x < pic->width / 2) left += v;
            else right += v;
        }
    }
    left /= (double)(pic->width / 2 * pic->height);
    right /= (double)(pic->width / 2 * pic->height);
    printf("vtdec: %s: left half %.1f, right half %.1f (10-bit luma)\n", name, left, right);
    /* white against black, whether the samples are 10-bit in the low bits or the high ones */
    CHECK(left > 2.0 * right + 200.0);
}

static void has_reason(const char *err, const char *word, int line) {
    if (!strstr(err, word)) {
        fprintf(stderr, "FAIL %s:%d: reason \"%s\" does not hold \"%s\"\n", __FILE__, line, err, word);
        failures++;
    }
}

/* What the engine answers before VideoToolbox: the argument checks and the access unit's
   parameter sets and picture, which need no decoder. */
static void check_parse(void) {
    HvVtdecDecode *d = hv_vtdec_decode_new();
    CHECK(d != NULL);
    if (!d) return;
    uint8_t pixels[16 * 16 * 4]; /* 16 x 16 x420 is 16 * 32 + 8 * 4 * 8 = 768 bytes */
    HvVtdecPicture pic;
    char err[256] = "";
    static const uint8_t sc[4] = {0, 0, 0, 1};
    /* a slice with no parameter sets before it */
    const uint8_t slice[] = {0, 0, 0, 1, 0x65, 0x88};
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_H264, slice, sizeof slice, pixels, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "no parameter sets", __LINE__);
    /* H.264: SPS alone (its PPS was never sent) with a picture */
    static const uint8_t sps[] = {0x67, 0x42, 0xc0, 0x1e, 0xf4, 0x21, 0x22};
    uint8_t sps_slice[64];
    size_t n = 0;
    memcpy(sps_slice + n, sc, 4), n += 4;
    memcpy(sps_slice + n, sps, sizeof sps), n += sizeof sps;
    memcpy(sps_slice + n, sc, 4), n += 4;
    memcpy(sps_slice + n, slice + 4, sizeof slice - 4), n += sizeof slice - 4;
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_H264, sps_slice, n, pixels, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "incomplete", __LINE__);
    /* H.264: SPS and PPS in one NAL unit with the picture in none */
    static const uint8_t pps[] = {0x68, 0xce, 0x38, 0x80};
    uint8_t ps_only[64];
    n = 0;
    memcpy(ps_only + n, sc, 4), n += 4;
    memcpy(ps_only + n, sps, sizeof sps), n += sizeof sps;
    memcpy(ps_only + n, sc, 4), n += 4;
    memcpy(ps_only + n, pps, sizeof pps), n += sizeof pps;
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_H264, ps_only, n, pixels, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "no picture", __LINE__);
    /* HEVC: VPS, SPS and PPS (the NAL type in bits 1..6) with no picture */
    const uint8_t hevc_ps_only[] = {
        0, 0, 0, 1, 0x40, 0x01,
        0, 0, 0, 1, 0x42, 0x01,
        0, 0, 0, 1, 0x44, 0x01,
    };
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_HEVC, hevc_ps_only, sizeof hevc_ps_only, pixels, 16, 16, &pic, 0, 0, err,
                                sizeof err) == -1);
    has_reason(err, "no picture", __LINE__);
    /* arguments the engine refuses before it looks at the access unit */
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, 2, slice, sizeof slice, pixels, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "unknown codec", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_H264, slice, 0, pixels, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "empty access unit", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_H264, slice, sizeof slice, pixels, 0, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "empty", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 0, HV_VTDEC_H264, slice, sizeof slice, NULL, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "no output buffer", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(NULL, 0, HV_VTDEC_H264, slice, sizeof slice, pixels, 16, 16, &pic, 0, 0, err, sizeof err) == -1);
    has_reason(err, "no decoder engine", __LINE__);
    /* a slot outside the engine's table: the whole table has one decoder each */
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_DECODE_SLOTS, HV_VTDEC_H264, slice, sizeof slice, pixels, 16, 16, &pic, 0, 0, err,
                                sizeof err) == -1);
    has_reason(err, "slot", __LINE__);
    /* a session let go when none stands yet, and no engine at all: no trouble */
    hv_vtdec_decode_forget(d, 0);
    hv_vtdec_decode_forget(NULL, 0);
    hv_vtdec_decode_free(d);
}

static void roundtrip(int codec, CMVideoCodecType type, const char *name) {
    if (!(hv_vtdec_hardware() & (1 << codec))) {
        printf("vtdec: %s: no hardware decoder here; skipped\n", name);
        return;
    }
    OSStatus why = noErr;
    CMSampleBufferRef sample = encode(codec, type, name, &why);
    if (!sample) {
        /* Without VideoToolbox's services (an encoder's or a decoder's XPC service cannot start
           in this session), there is nothing to encode a frame with: skip the round trip. */
        if (why == kVTInvalidSessionErr || why == kVTCouldNotFindVideoEncoderErr ||
            why == kVTVideoEncoderNotAvailableNowErr || why == kVTVideoEncoderMalfunctionErr ||
            why == kVTVideoDecoderNotAvailableNowErr) {
            printf("vtdec: %s: VideoToolbox's encoder is not available here (%d); skipped\n", name, (int)why);
            return;
        }
        CHECK(sample != NULL);
        return;
    }
    CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(sample);
    const uint8_t *ps[3] = {NULL, NULL, NULL};
    size_t pslen[3] = {0, 0, 0};
    int header = 0;
    size_t want = codec == HV_VTDEC_H264 ? 2 : 3, ps_count = 0;
    for (size_t i = 0; i < want; i++) {
        OSStatus st = codec == HV_VTDEC_H264
                          ? CMVideoFormatDescriptionGetH264ParameterSetAtIndex(fd, i, &ps[i], &pslen[i], NULL, &header)
                          : CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(fd, i, &ps[i], &pslen[i], NULL, &header);
        if (st != noErr) break;
        ps_count++;
    }
    CHECK(ps_count == want);
    CHECK(header >= 1 && header <= 4);

    CMBlockBufferRef bb = CMSampleBufferGetDataBuffer(sample);
    size_t total = bb ? CMBlockBufferGetDataLength(bb) : 0;
    uint8_t *raw = NULL;
    if (total) {
        raw = malloc(total);
        CHECK(raw != NULL);
        if (raw) CHECK(CMBlockBufferCopyDataBytes(bb, 0, total, raw) == noErr);
    }

    /* The Annex B access unit: each parameter set, then each NAL unit of the sample, with a
       start code. */
    size_t cap = total * 2 + 64, n = 0;
    for (size_t i = 0; i < ps_count; i++) cap += pslen[i] + 4;
    uint8_t *au = malloc(cap);
    CHECK(au != NULL);
    static const uint8_t sc[4] = {0, 0, 0, 1};
    if (au) {
        for (size_t i = 0; i < ps_count; i++) {
            memcpy(au + n, sc, 4), n += 4;
            memcpy(au + n, ps[i], pslen[i]), n += pslen[i];
        }
        for (size_t i = 0; raw && header >= 1 && header <= 4 && i + (size_t)header <= total;) {
            uint32_t l = 0;
            for (int k = 0; k < header; k++) l = l << 8 | raw[i + (size_t)k];
            if (!l || i + (size_t)header + l > total) break;
            memcpy(au + n, sc, 4), n += 4;
            memcpy(au + n, raw + i + (size_t)header, l), n += l;
            i += (size_t)header + l;
        }
    }
    free(raw);
    CFRelease(sample);
    if (!au) return;

    HvVtdecDecode *d = hv_vtdec_decode_new();
    CHECK(d != NULL);
    uint8_t *pixels = malloc(hv_vtdec_picture_bytes(W, H));
    CHECK(pixels != NULL);
    if (d && pixels) {
        HvVtdecPicture pic;
        char err[256] = "";
        int r = hv_vtdec_decode_frame(d, 0, codec, au, n, pixels, W, H, &pic, 0, 0, err, sizeof err);
        if (r) fprintf(stderr, "%s: decode: %s\n", name, err);
        CHECK(r == 0);
        if (r == 0) {
            CHECK(pic.width == W && pic.height == H);
            CHECK(pic.luma == pixels && pic.chroma == pixels + (size_t)W * 2 * H);
            check_picture(name, &pic);
        }
        /* a second picture through the same session (its parameter sets unchanged) */
        err[0] = 0;
        r = hv_vtdec_decode_frame(d, 0, codec, au, n, pixels, W, H, &pic, 0, 0, err, sizeof err);
        if (r) fprintf(stderr, "%s: second decode: %s\n", name, err);
        CHECK(r == 0);
        /* garbage is refused, with a reason */
        const uint8_t junk[] = {0, 0, 0, 1, 0x67, 0x42};
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, 0, codec, junk, sizeof junk, pixels, W, H, &pic, 0, 0, err, sizeof err) == -1);
        CHECK(err[0] != 0);
        /* a picture of another size is refused */
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, 0, codec, au, n, pixels, W / 2, H, &pic, 0, 0, err, sizeof err) == -1);
        CHECK(err[0] != 0);
        /* an empty picture is refused */
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, 0, codec, au, n, pixels, W, 0, &pic, 0, 0, err, sizeof err) == -1);
        CHECK(err[0] != 0);
        /* an empty access unit is refused */
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, 0, codec, au, 0, pixels, W, H, &pic, 0, 0, err, sizeof err) == -1);
    }
    free(pixels);
    hv_vtdec_decode_free(d);
    free(au);
}

/* Where the guest's output buffer lies, as Dpba's and TDrs's attributes lay it out: the luma
   plane at 4096, rows of the width's 2-byte samples rounded up to the alignment asked, the
   chroma plane at the page after the luma's rows, and the buffer's bytes to a page. Measured
   in an arm64 macOS 26 guest (reims-vgpu's `paravirt` module: its `lent_planes`). */
static void check_layout(void) {
    HvVtdecSurfaceLayout l;
    hv_vtdec_surface_layout(1920, 1080, hv_vtdec_frame_row_alignment(1080), &l);
    CHECK(l.pitch == 4096 && l.luma_at == 4096);
    CHECK(l.chroma_at == 4096 + 4096 * 1080);
    CHECK(l.chroma_rows == 540);
    CHECK(l.length == l.chroma_at + 4096 * 540);
    CHECK(l.length == (l.length + 4095) / 4096 * 4096);
    /* 1366x766: its height is not a multiple of 8, so 4 KB rows (x420, as reims-vgpu measured) */
    hv_vtdec_surface_layout(1366, 766, hv_vtdec_frame_row_alignment(766), &l);
    CHECK(hv_vtdec_frame_row_alignment(766) == 4096);
    CHECK(l.pitch == 4096 && l.luma_at == 4096);
    CHECK(l.chroma_at == 4096 + 4096 * 766 && l.chroma_rows == 383);
    CHECK(l.length == l.chroma_at + 4096 * 383);
    /* the tests' picture: 256x128, its rows on 512 bytes */
    hv_vtdec_surface_layout(W, H, hv_vtdec_frame_row_alignment(H), &l);
    CHECK(l.pitch == 512 && l.luma_at == 4096);
    CHECK(l.chroma_at == 4096 + 512 * H && l.chroma_rows == H / 2);
    CHECK(l.length == l.chroma_at + 512 * (H / 2));
    CHECK(hv_vtdec_picture_bytes(W, H) == (size_t)W * 2 * H + (size_t)(W / 2) * 4 * (H / 2));
    /* a tile session's rows are on 512 bytes whatever the picture's height (TDrs); the
       chroma plane is page-aligned, so the luma rows of 240x135 at 512 bytes (69,120) round up
       to 17 pages before it */
    hv_vtdec_surface_layout(240, 135, 512, &l);
    CHECK(l.pitch == 512 && l.chroma_rows == 68);
    CHECK(l.luma_at == 4096);
    CHECK(l.chroma_at == 4096 + 17 * 4096);
    CHECK(l.length == (l.chroma_at + 512 * 68 + 4095) / 4096 * 4096);
}

/* Tile sessions (`HV_VTDEC_TILES`): `dsts` takes a format description and sends `TDrs`; a `dtil`
   decodes the tile's sample with the host's hardware decoder and emits it (`TDem`), or fails it
   with no buffer. The tile's element is not here (hv_vtdec_answer alone), so nothing is
   written into a surface: the picture stays on the host. */
static void check_tiles(void) {
    HvVtdec d;
    memset(&d, 0, sizeof d);
    d.tiles_on = 1;
    d.sessions[0].used = 1;
    memset(d.sessions[0].uuid, 0x45, 16);
    int32_t st;
    uint8_t out[2048];
    uint32_t rlen = 0, gver = 0, n = 0;
    uint8_t req[1024];
    HvVtdecMsg rm;
    /* a format description with an hvcC record (a tile stream) */
    uint8_t fd[86 + 8 + 64];
    uint32_t fdlen = 0;
    memset(fd, 0, sizeof fd);
    be32set(fd + 4, be32key("hvc1"));
    fd[32] = 512 >> 8, fd[33] = 512 & 0xff, fd[34] = 512 >> 8, fd[35] = 512 & 0xff;
    static const uint8_t hvcc[] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 3,
                                   32, 0, 1, 0, 4, 0x40, 0x01, 0x0c, 0x01,
                                   33, 0, 1, 0, 4, 0x42, 0x01, 0x08, 0x22,
                                   34, 0, 1, 0, 3, 0x44, 0x01, 0xc1};
    fdlen = 86;
    be32set(fd + fdlen, (uint32_t)(8 + sizeof hvcc));
    memcpy(fd + fdlen + 4, "hvcC", 4);
    memcpy(fd + fdlen + 8, hvcc, sizeof hvcc);
    fdlen += (uint32_t)(8 + sizeof hvcc);
    n = 0;
    put_header(req, &n, "dsts", 1, 700);
    memset(req + 16, 0x45, 16);
    put_param(req, &n, be32key(",blu"), "=s32", 1);
    put_param_bytes(req, &n, be32key(",fds"), "=fds", fd, fdlen);
    nsent = 0;
    CHECK(hv_vtdec_answer(&d, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &st) == 1 && st == 0);
    CHECK(d.sessions[0].tiles == 1);
    CHECK(nsent == 1 && !memcmp(sent[0] + 8, "TDrs", 4));
    HvVtdecMsg td;
    CHECK(hv_vtdec_msg_parse(&td, sent[0], sent_len[0]));
    const uint8_t *pls = NULL;
    uint32_t plen = 0;
    CHECK(hv_vtdec_msg_plist(&td, be32key(",trd"), &pls, &plen) == 1 && plen);
    const uint8_t *cba = NULL;
    uint32_t clen = 0;
    CHECK(hv_vtdec_msg_plist(&td, be32key(",cba"), &cba, &clen) == 1 && memmem(cba, clen, "PlaneAlignment", 14));
    /* a tile: measured on the wire the guest sends, a sample buffer in the message's ,sbf, and
       the tile's UUID. No decoder runs (d.decode is NULL): the tile fails (Demt's sibling: TDem
       with no buffer, kVTVideoDecoderBadDataErr), and the reply is noErr. */
    uint8_t tile_req[256];
    uint32_t tn = 0;
    static const uint8_t stub[] = {0, 0, 0, 32, 's', 'b', 'u', 'f', 0, 0, 0, 0};
    put_header(tile_req, &tn, "dtil", 1, 701);
    memset(tile_req + 16, 0x45, 16);
    put_param_u64(tile_req, &tn, be32key(",til"), "=s64", 3);
    put_param_bytes(tile_req, &tn, be32key(",sbf"), "=sbf", stub, (uint32_t)sizeof stub);
    nsent = 0;
    CHECK(hv_vtdec_answer(&d, tile_req, tn, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &st) == 1 && st == 0);
    CHECK(nsent == 1 && !memcmp(sent[0] + 8, "TDem", 4));
    HvVtdecMsg tdm;
    int32_t terr = 0;
    int64_t tid = 0;
    CHECK(hv_vtdec_msg_parse(&tdm, sent[0], sent_len[0]));
    CHECK(hv_vtdec_msg_s64(&tdm, be32key(",til"), &tid) == 1 && tid == 3);
    CHECK(hv_vtdec_msg_s32(&tdm, K_ERR, &terr) == 1 && terr == -12909);
    /* the tile's output point is `,opb` on the wire (the log of build 49b138e prints it so): read
       under any other spelling (`,obp` was the first), the point is absent and every tile of a still
       wallpaper lands at (0, 0) of the surface -- one tile's picture in its corner, the rest zero */
    CHECK(VT_K_OBP == VT_FOURCC(',', 'o', 'p', 'b'));
    /* with the knob off, dsts is refused (unimplemented) and nothing is sent */
    HvVtdec off;
    memset(&off, 0, sizeof off);
    off.tiles_on = 0;
    off.sessions[0].used = 1;
    memset(off.sessions[0].uuid, 0x45, 16);
    nsent = 0;
    CHECK(hv_vtdec_answer(&off, req, n, &st, out, sizeof out, &rlen, &gver) == 1);
    CHECK(hv_vtdec_msg_parse(&rm, out, rlen));
    CHECK(hv_vtdec_msg_s32(&rm, K_ERR, &st) == 1 && st == -12782);
    CHECK(nsent == 0);
    free(d.sessions[0].tiles_fd);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    check_wire();
    check_lent();
    check_sessions();
    check_frame();
    check_release_timeout();
    check_tiles();
    check_annexb();
    check_parse();
    check_layout();
    int hw = hv_vtdec_hardware();
    printf("vtdec: host hardware decoders: H.264 %s, HEVC %s\n", hw & (1 << HV_VTDEC_H264) ? "yes" : "no",
           hw & (1 << HV_VTDEC_HEVC) ? "yes" : "no");
    if (hw & (1 << HV_VTDEC_H264)) roundtrip(HV_VTDEC_H264, kCMVideoCodecType_H264, "H.264");
    if (hw & (1 << HV_VTDEC_HEVC)) roundtrip(HV_VTDEC_HEVC, kCMVideoCodecType_HEVC, "HEVC");
    if (failures) {
        fprintf(stderr, "test_vtdec: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_vtdec: all pass\n");
    return 0;
}

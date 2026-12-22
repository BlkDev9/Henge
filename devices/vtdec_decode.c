#include "vtdec_decode.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

/* The parameter sets kept for a stream: H.264's SPS and PPS, HEVC's VPS, SPS and PPS. */
enum { PS_SPS, PS_PPS, PS_VPS, PS_MAX, PS_BYTES = 1024 };

typedef struct {
    uint8_t data[PS_MAX][PS_BYTES];
    uint32_t len[PS_MAX];
    uint8_t have; /* bit PS_SPS, PS_PPS, PS_VPS: set */
} PsSet;

/* The decoder's output formats the engine reads, and how each lays a picture out: its CoreVideo
   pixel format, the picture's fourcc, the bits a sample, the range (full or video) and the chroma's
   subsampling across and down. Only the formats whose tight picture is no bigger than x420's (the
   picture buffer's size): 8-bit 4:4:4 is 3 bytes a luma pixel too, 10-bit 4:4:4 is 6. BGRA is the
   CPU fallback, converted into x420. */
#define VTDEC_FOURCC(a, b, c, d) \
    ((uint32_t)(uint8_t)(a) << 24 | (uint32_t)(uint8_t)(b) << 16 | (uint32_t)(uint8_t)(c) << 8 | (uint32_t)(uint8_t)(d))
typedef struct {
    int32_t cv;
    uint32_t fourcc;
    uint8_t bits, full, across, down;
} VtDecodeFormat;

static const VtDecodeFormat vt_decode_formats[] = {
    {kCVPixelFormatType_420YpCbCr8BiPlanarFullRange, VTDEC_FOURCC('4', '2', '0', 'f'), 8, 1, 2, 2},
    {kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, VTDEC_FOURCC('4', '2', '0', 'v'), 8, 0, 2, 2},
    {kCVPixelFormatType_444YpCbCr8BiPlanarFullRange, VTDEC_FOURCC('4', '4', '4', 'f'), 8, 1, 1, 1},
    {kCVPixelFormatType_444YpCbCr8BiPlanarVideoRange, VTDEC_FOURCC('4', '4', '4', 'v'), 8, 0, 1, 1},
    {kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, VTDEC_FOURCC('x', '4', '2', '0'), 10, 0, 2, 2},
    {kCVPixelFormatType_420YpCbCr10BiPlanarFullRange, VTDEC_FOURCC('x', 'f', '2', '0'), 10, 1, 2, 2},
    {kCVPixelFormatType_32BGRA, VTDEC_FOURCC('B', 'G', 'R', 'A'), 8, 1, 2, 2},
};

static const VtDecodeFormat *format_of_cv(int32_t cv) {
    for (size_t i = 0; i < sizeof vt_decode_formats / sizeof vt_decode_formats[0]; i++)
        if (vt_decode_formats[i].cv == cv) return &vt_decode_formats[i];
    return NULL;
}

static const VtDecodeFormat *format_of_fourcc(uint32_t fourcc) {
    for (size_t i = 0; i < sizeof vt_decode_formats / sizeof vt_decode_formats[0]; i++)
        if (vt_decode_formats[i].fourcc == fourcc) return &vt_decode_formats[i];
    return NULL;
}

/* The formats a decoder session tries, in order: the guest's surface format first (the same stream
   decoded into a 420f surface is a row copy when the hardware gives 420f), then the other formats
   of its chroma and depth, then BGRA. With the surface unknown, x420 then BGRA as before. */
static int output_candidates(uint32_t prefer, uint32_t *out) {
    int n = 0;
#define ADD(f) do { \
        uint32_t f_ = (f); \
        if (format_of_fourcc(f_)) { \
            int seen_ = 0; \
            for (int i_ = 0; i_ < n; i_++) if (out[i_] == f_) seen_ = 1; \
            if (!seen_) out[n++] = f_; \
        } \
    } while (0)
    if (prefer == VTDEC_FOURCC('4', '2', '0', 'f') || prefer == VTDEC_FOURCC('4', '2', '0', 'v')) {
        ADD(VTDEC_FOURCC('4', '2', '0', 'f'));
        ADD(VTDEC_FOURCC('4', '2', '0', 'v'));
        ADD(VTDEC_FOURCC('x', '4', '2', '0'));
        ADD(VTDEC_FOURCC('x', 'f', '2', '0'));
    } else if (prefer == VTDEC_FOURCC('4', '4', '4', 'f') || prefer == VTDEC_FOURCC('4', '4', '4', 'v')) {
        ADD(VTDEC_FOURCC('4', '4', '4', 'f'));
        ADD(VTDEC_FOURCC('4', '4', '4', 'v'));
        ADD(VTDEC_FOURCC('4', '2', '0', 'f'));
        ADD(VTDEC_FOURCC('4', '2', '0', 'v'));
        ADD(VTDEC_FOURCC('x', '4', '2', '0'));
        ADD(VTDEC_FOURCC('x', 'f', '2', '0'));
    } else if (prefer == VTDEC_FOURCC('x', '4', '2', '0') || prefer == VTDEC_FOURCC('x', 'f', '2', '0')) {
        ADD(VTDEC_FOURCC('x', '4', '2', '0'));
        ADD(VTDEC_FOURCC('x', 'f', '2', '0'));
        ADD(VTDEC_FOURCC('4', '2', '0', 'f'));
        ADD(VTDEC_FOURCC('4', '2', '0', 'v'));
    } else {
        ADD(VTDEC_FOURCC('x', '4', '2', '0'));
        ADD(VTDEC_FOURCC('B', 'G', 'R', 'A'));
        return n;
    }
    ADD(VTDEC_FOURCC('B', 'G', 'R', 'A'));
#undef ADD
    return n;
}

typedef struct {
    PsSet ps;                     /* the sets the session was made from */
    CMVideoFormatDescriptionRef fd;
    VTDecompressionSessionRef session;
    int codec;                    /* HV_VTDEC_H264 or HV_VTDEC_HEVC (the sets' codec) */
    uint32_t fourcc;              /* the picture format the decoder gives */
    int tile;                     /* made for a tile session: kept in the pool on forget */
    uint32_t tiles;               /* tile decodes this guest session has made */
    int broken;                   /* the decoder failed a frame and was dropped: this stream waits
                                     for a keyframe, which makes the decoder anew. A frame missing
                                     from a decoder's reference frames leaves every frame after it
                                     failing (kVTVideoDecoderMalfunctionErr, -12909), so the next
                                     decode is not to be tried on a decoder that cannot go on. */
} VtStream;

struct HvVtdecDecode {
    VtStream s[HV_VTDEC_DECODE_SLOTS]; /* one guest session each */
    VtStream pool[HV_VTDEC_DECODE_POOL]; /* tile sessions whose guest session went */
    int pool_used[HV_VTDEC_DECODE_POOL];
    int pool_next;
};

static int fail(char *err, size_t errlen, const char *fmt, ...) {
    if (err && errlen) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, errlen, fmt, ap);
        va_end(ap);
    }
    return -1;
}

int hv_vtdec_hardware(void) {
    static int hw = -1;
    if (hw < 0) {
        hw = 0;
        if (VTIsHardwareDecodeSupported(kCMVideoCodecType_H264)) hw |= 1 << HV_VTDEC_H264;
        if (VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)) hw |= 1 << HV_VTDEC_HEVC;
    }
    return hw;
}

/* The next NAL unit of an Annex B stream: its first byte and its length, with the start code
   (00 00 01, or 00 00 00 01), and the trailing zero bytes, left out. Returns 0 at the end. */
static int next_nal(const uint8_t *au, size_t len, size_t *at, size_t *start, size_t *size) {
    size_t i = *at;
    for (;;) {
        while (i + 3 <= len && !(au[i] == 0 && au[i + 1] == 0 && au[i + 2] == 1)) i++;
        if (i + 3 > len) {
            *at = len;
            return 0;
        }
        size_t s = i + 3, j = s;
        while (j + 3 <= len && !(au[j] == 0 && au[j + 1] == 0 && au[j + 2] == 1)) j++;
        size_t end = j + 3 <= len ? j : len;
        int more = j + 3 <= len;
        if (more && end > s && au[end - 1] == 0) end--; /* the leading zero of a 00 00 00 01 start code */
        while (end > s && au[end - 1] == 0) end--;     /* trailing_zero_8bits */
        *at = more ? j : len;                          /* the next start code (00 00 01 at j) */
        if (end > s) {
            *start = s;
            *size = end - s;
            return 1;
        }
        i = *at; /* an empty NAL (two start codes together): skip it */
        if (!more) return 0;
    }
}

static int ps_slot(int codec, int type) {
    if (codec == HV_VTDEC_H264) return type == 7 ? PS_SPS : type == 8 ? PS_PPS : -1;
    return type == 32 ? PS_VPS : type == 33 ? PS_SPS : type == 34 ? PS_PPS : -1;
}

static int ps_same(const PsSet *a, const PsSet *b) {
    for (int i = 0; i < PS_MAX; i++)
        if (a->len[i] != b->len[i] || (a->len[i] && memcmp(a->data[i], b->data[i], a->len[i]))) return 0;
    return 1;
}

static void drop_stream(VtStream *s) {
    if (s->session) {
        VTDecompressionSessionInvalidate(s->session);
        CFRelease(s->session);
        s->session = NULL;
    }
    if (s->fd) {
        CFRelease(s->fd);
        s->fd = NULL;
    }
    memset(&s->ps, 0, sizeof s->ps);
    s->codec = 0;
    s->fourcc = 0;
    s->tile = 0;
    s->tiles = 0;
}

/* One frame the decoder's output callback fills in, waited for on its condition variable. */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int done;
    OSStatus status;
    CVImageBufferRef image;
} DecodeWait;

static void decoded(void *refcon, void *source, OSStatus status, VTDecodeInfoFlags info, CVImageBufferRef image,
                    CMTime pts, CMTime dur) {
    (void)refcon, (void)info, (void)pts, (void)dur;
    DecodeWait *w = source;
    pthread_mutex_lock(&w->mu);
    w->status = status;
    if (status == noErr && image) w->image = CVPixelBufferRetain(image);
    w->done = 1;
    pthread_cond_signal(&w->cv);
    pthread_mutex_unlock(&w->mu);
}

/* Makes the format description and the decoder session from ps for pictures of `f`'s output
   format, requiring the hardware decoder: a stream the host has none for fails here rather than
   decoding in software. */
static int make_session_format(VtStream *s, int codec, const PsSet *ps, const VtDecodeFormat *f,
                               int tile, char *err, size_t errlen) {
    const char *name = codec == HV_VTDEC_H264 ? "H.264" : "HEVC";
    drop_stream(s);
    const uint8_t *ptrs[3];
    size_t sizes[3];
    int n = 0;
    /* HEVC's sets go in order VPS, SPS, PPS; H.264's SPS, PPS. */
    static const int order_h264[2] = {PS_SPS, PS_PPS};
    static const int order_hevc[3] = {PS_VPS, PS_SPS, PS_PPS};
    const int *order = codec == HV_VTDEC_H264 ? order_h264 : order_hevc;
    int count = codec == HV_VTDEC_H264 ? 2 : 3;
    for (int i = 0; i < count; i++) {
        int k = order[i];
        if (!(ps->have & (1u << k))) return fail(err, errlen, "incomplete %s parameter sets", name);
        ptrs[n] = ps->data[k];
        sizes[n] = ps->len[k];
        n++;
    }
    OSStatus st;
    if (codec == HV_VTDEC_H264)
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(kCFAllocatorDefault, n, ptrs, sizes, 4, &s->fd);
    else
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(kCFAllocatorDefault, n, ptrs, sizes, 4, NULL, &s->fd);
    if (st != noErr) {
        s->fd = NULL;
        return fail(err, errlen, "%s format description failed (%d)", name, (int)st);
    }
    CFMutableDictionaryRef spec = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
    int32_t cv = f->cv;
    CFNumberRef format_number = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &cv);
    CFMutableDictionaryRef attrs = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks,
                                                             &kCFTypeDictionaryValueCallBacks);
    if (!spec || !format_number || !attrs) {
        if (spec) CFRelease(spec);
        if (format_number) CFRelease(format_number);
        if (attrs) CFRelease(attrs);
        CFRelease(s->fd);
        s->fd = NULL;
        return fail(err, errlen, "out of memory");
    }
    CFDictionarySetValue(spec, kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder, kCFBooleanTrue);
    CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, format_number);
    VTDecompressionOutputCallbackRecord record = {decoded, NULL};
    st = VTDecompressionSessionCreate(kCFAllocatorDefault, s->fd, spec, attrs, &record, &s->session);
    CFRelease(attrs);
    CFRelease(format_number);
    CFRelease(spec);
    if (st != noErr) {
        s->session = NULL;
        CFRelease(s->fd);
        s->fd = NULL;
        if (st == kVTCouldNotFindVideoDecoderErr)
            return fail(err, errlen, "no hardware %s decoder on this host (%d)", name, (int)st);
        return fail(err, errlen, "%s decoder session failed (%d)", name, (int)st);
    }
    s->ps = *ps;
    s->codec = codec;
    s->fourcc = f->fourcc;
    s->tile = tile;
    return 0;
}

/* Makes the decoder session, trying the output formats in turn: the guest's surface format first,
   then the rest (output_candidates). Keeps the first failure for the error, unless one of them was
   the hardware decoder missing, which is the one that names why. */
static int make_session(VtStream *s, int codec, const PsSet *ps, uint32_t prefer, int tile,
                        char *err, size_t errlen) {
    uint32_t cand[8];
    int n = output_candidates(prefer, cand);
    char first[200] = "", nohw[200] = "";
    for (int i = 0; i < n; i++) {
        const VtDecodeFormat *f = format_of_fourcc(cand[i]);
        char e[200] = "";
        if (!f) continue;
        if (make_session_format(s, codec, ps, f, tile, e, sizeof e) == 0) return 0;
        if (!first[0]) snprintf(first, sizeof first, "%s", e);
        if (!nohw[0] && strstr(e, "no hardware")) snprintf(nohw, sizeof nohw, "%s", e);
    }
    if (err && errlen) snprintf(err, errlen, "%s", nohw[0] ? nohw : first[0] ? first : "no decoder output format");
    return -1;
}

/* ---- the pool: tile sessions kept when their guest session closes ---- */

static void pool_clear(HvVtdecDecode *d, int i) {
    if (!d->pool_used[i]) return;
    drop_stream(&d->pool[i]);
    memset(&d->pool[i], 0, sizeof d->pool[i]);
    d->pool_used[i] = 0;
}

/* Takes a tile session whose guest session went and keeps it for the next one. A stream that is not
   a tile session's, has no session, or decoded several tiles is dropped: a session that decodes a
   sequence of tiles keeps its references in its own decoder, so another guest session's stream must
   not inherit them (the wallpaper HEICs decode every tile in one session; the desktop's tiles open
   one session each). */
static void pool_put(HvVtdecDecode *d, VtStream *s) {
    if (!s->session || !s->tile || s->tiles != 1) {
        drop_stream(s);
        memset(s, 0, sizeof *s);
        return;
    }
    int slot = -1;
    for (int i = 0; i < HV_VTDEC_DECODE_POOL; i++)
        if (!d->pool_used[i]) {
            slot = i;
            break;
        }
    if (slot < 0) {
        slot = d->pool_next;
        d->pool_next = (d->pool_next + 1) % HV_VTDEC_DECODE_POOL;
        pool_clear(d, slot);
    }
    d->pool[slot] = *s;
    d->pool_used[slot] = 1;
    memset(s, 0, sizeof *s);
}

/* Takes a pooled tile session with the same codec and parameter sets into `s`: the guest's surface
   format when one has it, else the first. 1 taken, 0 none matched. */
static int pool_take(HvVtdecDecode *d, VtStream *s, int codec, const PsSet *ps, uint32_t prefer) {
    int best = -1;
    for (int i = 0; i < HV_VTDEC_DECODE_POOL; i++) {
        if (!d->pool_used[i]) continue;
        VtStream *p = &d->pool[i];
        if (p->codec != codec || !ps_same(&p->ps, ps)) continue;
        if (prefer && p->fourcc == prefer) {
            best = i;
            break;
        }
        if (best < 0) best = i;
    }
    if (best < 0) return 0;
    *s = d->pool[best];
    memset(&d->pool[best], 0, sizeof d->pool[best]);
    d->pool_used[best] = 0;
    s->tiles = 0; /* a new guest session's decodes start from none */
    return 1;
}

HvVtdecDecode *hv_vtdec_decode_new(void) {
    return calloc(1, sizeof(HvVtdecDecode));
}

void hv_vtdec_decode_free(HvVtdecDecode *d) {
    if (!d) return;
    for (int i = 0; i < HV_VTDEC_DECODE_SLOTS; i++) drop_stream(&d->s[i]);
    for (int i = 0; i < HV_VTDEC_DECODE_POOL; i++)
        if (d->pool_used[i]) drop_stream(&d->pool[i]);
    free(d);
}

void hv_vtdec_decode_forget(HvVtdecDecode *d, int slot) {
    if (!d || slot < 0 || slot >= HV_VTDEC_DECODE_SLOTS) return;
    pool_put(d, &d->s[slot]);
}

size_t hv_vtdec_picture_bytes(uint32_t width, uint32_t height) {
    size_t luma = (size_t)width * 2 * height;
    size_t chroma = (size_t)((width + 1) / 2) * 4 * ((height + 1) / 2);
    return luma + chroma;
}

/* Copies the picture from the hardware decoder's pixel buffer `pb` into `out`'s planes, in its own
   format `f`, each at its tight pitch: luma rows of `width` samples, chroma rows of ceil(width /
   across) CbCr pairs, 1 byte a sample at 8 bits and 2 at 10. */
static int copy_planar(CVPixelBufferRef pb, HvVtdecPicture *out, uint32_t width,
                        uint32_t height, const VtDecodeFormat *f, char *err, size_t errlen) {
    if (!CVPixelBufferIsPlanar(pb)) return fail(err, errlen, "a picture that is not planar");
    if (CVPixelBufferGetPlaneCount(pb) < 2) return fail(err, errlen, "a picture of fewer than two planes");
    size_t unit = f->bits == 10 ? 2 : 1;
    uint32_t cw = (width + f->across - 1) / f->across;
    uint32_t ch = (height + f->down - 1) / f->down;
    size_t pw = CVPixelBufferGetWidthOfPlane(pb, 0), ph = CVPixelBufferGetHeightOfPlane(pb, 0);
    if (pw < width || ph < height)
        return fail(err, errlen, "the luma plane is %zux%zu, not %ux%u", pw, ph, width, height);
    const uint8_t *src = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
    size_t lp = (size_t)width * unit;
    if (!src || stride < lp) return fail(err, errlen, "the luma plane has no rows of %zu bytes", lp);
    uint8_t *luma = out->luma;
    for (uint32_t y = 0; y < height; y++) memcpy(luma + (size_t)y * lp, src + (size_t)y * stride, lp);
    size_t cpw = CVPixelBufferGetWidthOfPlane(pb, 1), cph = CVPixelBufferGetHeightOfPlane(pb, 1);
    if (cpw < cw || cph < ch)
        return fail(err, errlen, "the chroma plane is %zux%zu, not %ux%u", cpw, cph, cw, ch);
    src = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    stride = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    size_t cp = (size_t)cw * 2 * unit;
    if (!src || stride < cp) return fail(err, errlen, "the chroma plane has no rows of %zu bytes", cp);
    uint8_t *chroma = luma + lp * height;
    for (uint32_t y = 0; y < ch; y++) memcpy(chroma + (size_t)y * cp, src + (size_t)y * stride, cp);
    out->luma = luma;
    out->luma_pitch = lp;
    out->chroma = chroma;
    out->chroma_pitch = cp;
    out->fourcc = f->fourcc;
    return 0;
}

/* 8-bit BGRA (full range) as BT.709 video-range 10-bit samples, in fixed point (1024 a unit):
   luma in 64..940, and Cb and Cr in 64..960 with 512 neutral. */
static unsigned bgra_y10(unsigned r, unsigned g, unsigned b) {
    int v = (65536 + 748 * (int)r + 2516 * (int)g + 254 * (int)b) >> 10;
    return (unsigned)(v < 64 ? 64 : v > 940 ? 940 : v);
}

static unsigned bgra_cb10(unsigned r, unsigned g, unsigned b) {
    int v = 512 + ((1799 * (int)b - 412 * (int)r - 1387 * (int)g) >> 10);
    return (unsigned)(v < 64 ? 64 : v > 960 ? 960 : v);
}

static unsigned bgra_cr10(unsigned r, unsigned g, unsigned b) {
    int v = 512 + ((1799 * (int)r - 1634 * (int)g - 165 * (int)b) >> 10);
    return (unsigned)(v < 64 ? 64 : v > 960 ? 960 : v);
}

static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/* Converts the 8-bit BGRA picture of the hardware decoder's pixel buffer `pb` (full range)
   into `out`'s x420 planes: BT.709, video range, 10-bit, each chroma sample its 2x2 pixels'
   average. The host's hardware decoder asked for x420, so this is its fallback where the host
   gives none. */
static int convert_bgra(CVPixelBufferRef pb, const HvVtdecPicture *out, uint32_t width,
                        uint32_t height, char *err, size_t errlen) {
    const uint8_t *src = CVPixelBufferGetBaseAddress(pb);
    size_t stride = CVPixelBufferGetBytesPerRow(pb);
    if (!src || stride < (size_t)width * 4)
        return fail(err, errlen, "the BGRA picture has no rows of %zu bytes", (size_t)width * 4);
    uint32_t cw = (width + 1) / 2, ch = (height + 1) / 2;
    for (uint32_t y = 0; y < height; y++) {
        const uint8_t *row = src + (size_t)y * stride;
        uint8_t *dst = out->luma + (size_t)y * out->luma_pitch;
        for (uint32_t x = 0; x < width; x++) {
            const uint8_t *px = row + (size_t)x * 4;
            put16(dst + (size_t)x * 2, (unsigned)(bgra_y10(px[2], px[1], px[0]) << 6));
        }
    }
    for (uint32_t cy = 0; cy < ch; cy++) {
        uint8_t *dst = out->chroma + (size_t)cy * out->chroma_pitch;
        for (uint32_t cx = 0; cx < cw; cx++) {
            unsigned r = 0, g = 0, b = 0, n = 0;
            for (uint32_t dy = 0; dy < 2; dy++) {
                uint32_t y = cy * 2 + dy;
                if (y >= height) continue;
                const uint8_t *row = src + (size_t)y * stride;
                for (uint32_t dx = 0; dx < 2; dx++) {
                    uint32_t x = cx * 2 + dx;
                    if (x >= width) continue;
                    const uint8_t *px = row + (size_t)x * 4;
                    b += px[0], g += px[1], r += px[2], n++;
                }
            }
            r = (r + n / 2) / n, g = (g + n / 2) / n, b = (b + n / 2) / n;
            put16(dst + (size_t)cx * 4, (unsigned)(bgra_cb10(r, g, b) << 6));
            put16(dst + (size_t)cx * 4 + 2, (unsigned)(bgra_cr10(r, g, b) << 6));
        }
    }
    return 0;
}

int hv_vtdec_decode_frame(HvVtdecDecode *d, int slot, int codec, const uint8_t *au, size_t len,
                          uint8_t *picture, uint32_t width, uint32_t height, HvVtdecPicture *out,
                          uint32_t surface_fourcc, int tile, char *err, size_t errlen) {
    if (err && errlen) err[0] = 0;
    if (!d) return fail(err, errlen, "no decoder engine");
    if (slot < 0 || slot >= HV_VTDEC_DECODE_SLOTS) return fail(err, errlen, "no decoder session at slot %d", slot);
    if (codec != HV_VTDEC_H264 && codec != HV_VTDEC_HEVC) return fail(err, errlen, "unknown codec %d", codec);
    if (!au || !len) return fail(err, errlen, "empty access unit");
    if (!picture || !out) return fail(err, errlen, "no output buffer");
    if (!width || !height) return fail(err, errlen, "picture %ux%u is empty", width, height);
    if (width > 16384 || height > 16384) return fail(err, errlen, "picture %ux%u is too big", width, height);
    memset(out, 0, sizeof *out);
    out->luma = picture;
    out->luma_pitch = (size_t)width * 2;
    out->chroma = picture + (size_t)width * 2 * height;
    out->chroma_pitch = (size_t)((width + 1) / 2) * 4;
    out->width = width;
    out->height = height;
    out->fourcc = VTDEC_FOURCC('x', '4', '2', '0');

    /* Split the access unit into its parameter sets and its NAL units for the sample buffer
       (each length-prefixed with 4 bytes, as the format description says). */
    uint8_t *avcc = malloc(len * 2 + 16);
    if (!avcc) return fail(err, errlen, "out of memory");
    size_t navcc = 0, npic = 0, at = 0, start = 0, size = 0;
    int first_type = -1;
    const uint8_t *first = NULL; /* the first NAL unit of the picture: its bytes, for the log */
    size_t first_len = 0;
    PsSet now;
    memset(&now, 0, sizeof now);
    while (next_nal(au, len, &at, &start, &size)) {
        const uint8_t *p = au + start;
        if (size < (size_t)(codec == HV_VTDEC_H264 ? 1 : 2)) continue;
        int type = codec == HV_VTDEC_H264 ? (p[0] & 0x1f) : ((p[0] >> 1) & 0x3f);
        int slot = ps_slot(codec, type);
        if (slot >= 0) {
            if (size > PS_BYTES) {
                free(avcc);
                return fail(err, errlen, "parameter set of %zu bytes is too big", size);
            }
            memcpy(now.data[slot], p, size);
            now.len[slot] = (uint32_t)size;
            now.have |= (uint8_t)(1u << slot);
            continue;
        }
        if (navcc + 4 + size > len * 2 + 16) break; /* not reached: a NAL is shorter than its bytes */
        avcc[navcc++] = (uint8_t)(size >> 24);
        avcc[navcc++] = (uint8_t)(size >> 16);
        avcc[navcc++] = (uint8_t)(size >> 8);
        avcc[navcc++] = (uint8_t)size;
        memcpy(avcc + navcc, p, size);
        navcc += size;
        if (first_type < 0) {
            first_type = type; /* what the frame is: 19/20/21 an IDR, 1 a P frame */
            first = p;
            first_len = size;
        }
        npic++;
    }
    if (!npic) {
        free(avcc);
        return fail(err, errlen, "no picture in the access unit (parameter sets only)");
    }

    VtStream *s = &d->s[slot];
    /* What the frame can start a stream from: an IDR (H.264 type 5, HEVC 19 or 20), or the
       CRA/BLA pictures HEVC resumes at. A decoder that failed a frame leaves the frames after
       it failing until one of these comes, so one is what the stream waits for. */
    int key = codec == HV_VTDEC_H264 ? first_type == 5 : (first_type >= 16 && first_type <= 21);
    if (s->broken) {
        if (!key) {
            free(avcc);
            return fail(err, errlen, "the stream waits for a keyframe (a decoder it cannot go on from)");
        }
        s->broken = 0; /* the frame starts the decoder anew, made of the sets below */
    }
    uint8_t needed = codec == HV_VTDEC_H264 ? (uint8_t)(1u << PS_SPS | 1u << PS_PPS) : 0x7;
    PsSet merged;
    memset(&merged, 0, sizeof merged);
    int from_pool = 0;
    if ((now.have & needed) == needed) {
        merged = s->ps;
        for (int i = 0; i < PS_MAX; i++)
            if (now.have & (1u << i)) {
                memcpy(merged.data[i], now.data[i], now.len[i]);
                merged.len[i] = now.len[i];
                merged.have |= (uint8_t)(1u << i);
            }
        if (!s->session || s->codec != codec || !ps_same(&merged, &s->ps)) {
            if (s->session) drop_stream(s);
            /* A tile session's decoder from the pool is one the hardware already made: the guest
               opens a decoder session for each wallpaper tile, and making a hardware session costs
               more than the tile to decode. One the stream fails is replaced below by a fresh
               decoder of this stream's own, so a pooled decoder cannot leave the tile to the guest's
               software decoder. */
            if (tile) from_pool = pool_take(d, s, codec, &merged, surface_fourcc);
            if (!from_pool && make_session(s, codec, &merged, surface_fourcc, tile, err, errlen) != 0) {
                free(avcc);
                return -1;
            }
        } else if (tile) {
            s->tile = 1; /* the guest closed it from a tile session: keep it in the pool */
        }
    } else if (now.have) {
        free(avcc);
        return fail(err, errlen, "the access unit's parameter sets are incomplete");
    } else if (!s->session || s->codec != codec) {
        free(avcc);
        return fail(err, errlen, "no parameter sets before the picture");
    }
    if (tile) s->tiles++;

    /* One decode on the session made (or taken from the pool). A tile a pooled session fails is
       tried once more on a decoder made fresh from this stream's own parameter sets: the pooled one
       may hold another stream's reference frames or output. */
    for (int attempt = 0;; attempt++) {
        CMBlockBufferRef bb = NULL;
        OSStatus st = CMBlockBufferCreateWithMemoryBlock(kCFAllocatorDefault, NULL, navcc, kCFAllocatorDefault, NULL, 0, navcc,
                                                         kCMBlockBufferAssureMemoryNowFlag, &bb);
        if (st == noErr) st = CMBlockBufferReplaceDataBytes(avcc, bb, 0, navcc);
        if (st != noErr) {
            if (bb) CFRelease(bb);
            fail(err, errlen, "sample buffer's block failed (%d)", (int)st);
            goto retry_or_return;
        }
        CMSampleBufferRef sample = NULL;
        size_t sample_size = navcc;
        st = CMSampleBufferCreate(kCFAllocatorDefault, bb, true, NULL, NULL, s->fd, 1, 0, NULL, 1, &sample_size, &sample);
        CFRelease(bb);
        if (st != noErr) {
            if (sample) CFRelease(sample);
            fail(err, errlen, "sample buffer failed (%d)", (int)st);
            goto retry_or_return;
        }

        DecodeWait w;
        memset(&w, 0, sizeof w);
        pthread_mutex_init(&w.mu, NULL);
        pthread_cond_init(&w.cv, NULL);
        VTDecodeInfoFlags info = 0;
        st = VTDecompressionSessionDecodeFrame(s->session, sample, 0, &w, &info);
        CFRelease(sample);
        if (st != noErr) {
            pthread_cond_destroy(&w.cv);
            pthread_mutex_destroy(&w.mu);
            fail(err, errlen, "decoding failed (%d)", (int)st);
            goto retry_or_return;
        }
        struct timeval tv;
        gettimeofday(&tv, NULL);
        struct timespec until = {tv.tv_sec + 5, (long)tv.tv_usec * 1000};
        pthread_mutex_lock(&w.mu);
        while (!w.done) {
            if (pthread_cond_timedwait(&w.cv, &w.mu, &until) == ETIMEDOUT) break;
        }
        int done = w.done;
        OSStatus status = w.status;
        CVImageBufferRef pb = w.image;
        w.image = NULL;
        pthread_mutex_unlock(&w.mu);
        if (!done) {
            /* The decoder stalled: finish what it still holds and drop the session, so nothing comes
               back into w after it goes. */
            VTDecompressionSessionWaitForAsynchronousFrames(s->session);
            VTDecompressionSessionInvalidate(s->session);
            CFRelease(s->session);
            s->session = NULL;
            pthread_mutex_lock(&w.mu);
            CVImageBufferRef late = w.image;
            w.image = NULL;
            pthread_mutex_unlock(&w.mu);
            if (late) CVPixelBufferRelease(late);
            pthread_cond_destroy(&w.cv);
            pthread_mutex_destroy(&w.mu);
            fail(err, errlen, "no picture from the decoder after 5 s");
            goto retry_or_return;
        }
        pthread_cond_destroy(&w.cv);
        pthread_mutex_destroy(&w.mu);
        if (status != noErr || !pb) {
            if (pb) CVPixelBufferRelease(pb);
            /* the sample's NAL count, its first NAL's type and the first bytes of that NAL: 19/20/21
               an IDR frame, 1 a P frame (a P frame with no reference of its own is
               kVTVideoDecoderReferenceMissingErr); the bytes say what the slice names — a bad
               picture names a PPS or a size the format description's parameter sets do not have.
               HEVC also says the NAL header's TemporalId and the sub-layers its SPS names: a
               TSA picture of a sub-layer past them is what the wallpaper's failed frames are. */
            char head[3 * 8 + 1];
            size_t n = first_len < 8 ? first_len : 8, at = 0;
            for (size_t i = 0; i < n; i++)
                at += (size_t)snprintf(head + at, sizeof head - at, i ? " %02x" : "%02x", first[i]);
            char tid[80] = "";
            if (codec == HV_VTDEC_HEVC && first_len >= 2 && (s->ps.have & (1u << PS_SPS)) &&
                s->ps.len[PS_SPS] >= 3)
                snprintf(tid, sizeof tid, "; its TemporalId %d, of the SPS's %u sub-layers",
                         (int)(first[1] & 7) - 1, (unsigned)((s->ps.data[PS_SPS][2] >> 1) & 7) + 1);
            fail(err, errlen, "decoder returned %d (%zu NAL units, the first type %d, its first bytes %s%s)",
                 (int)status, npic, first_type, n ? head : "-", tid);
            goto retry_or_return;
        }

        int32_t format = (int32_t)CVPixelBufferGetPixelFormatType(pb);
        const VtDecodeFormat *f = format_of_cv(format);
        if (!f) {
            CVPixelBufferRelease(pb);
            fail(err, errlen, "picture is 0x%x, not a format this host reads", (unsigned)format);
            goto retry_or_return;
        }
        size_t pw = CVPixelBufferGetWidth(pb), ph = CVPixelBufferGetHeight(pb);
        if (pw != width || ph != height) {
            CVPixelBufferRelease(pb);
            fail(err, errlen, "picture is %zux%zu, not %ux%u", pw, ph, width, height);
            goto retry_or_return;
        }
        CVReturn kr = CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        if (kr != kCVReturnSuccess) {
            CVPixelBufferRelease(pb);
            fail(err, errlen, "locking the picture failed (%d)", (int)kr);
            goto retry_or_return;
        }
        int r;
        if (f->fourcc == VTDEC_FOURCC('B', 'G', 'R', 'A')) {
            r = convert_bgra(pb, out, width, height, err, errlen);
        } else {
            r = copy_planar(pb, out, width, height, f, err, errlen);
        }
        CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
        CVPixelBufferRelease(pb);
        s->broken = 0; /* the decoder came through: the stream goes on from it */
        free(avcc);
        return r;

    retry_or_return:
        if (attempt == 0) {
            /* the decoder failed the picture: a fresh decoder of this stream's own is made, and
               the picture is tried on it once more (a pooled one may hold another stream's
               reference frames; a frame's own may have failed the one frame in it) */
            char why[200];
            int pooled = from_pool;
            snprintf(why, sizeof why, "%s", err && errlen && err[0] ? err : "the decoder failed the picture");
            drop_stream(s);
            from_pool = 0;
            if (make_session(s, codec, &merged, surface_fourcc, tile, err, errlen) != 0) {
                free(avcc);
                return -1;
            }
            if (tile) s->tiles = 1; /* this is the first tile of the decoder just made */
            static int said_retry;
            if (said_retry++ < 8)
                fprintf(stderr, "vtdec: a %s fails on its %s decoder (%s); a fresh one is made\n",
                        tile ? "tile" : "frame", pooled ? "pooled" : "own", why);
            continue;
        }
        /* the decoder made fresh for it fails it too: the stream cannot go on from here (a frame
           it never decoded is missing from every frame after it), so the decoder goes and the
           stream waits for a keyframe rather than failing the guest's frames one by one on it */
        drop_stream(s);
        s->broken = 1;
        free(avcc);
        return -1;
    }
}

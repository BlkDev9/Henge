/* devices/vtdec_decode.c: the host's hardware video decoder, the host side of VideoToolbox's
   paravirtual path (docs/architecture.md, "Video"). A frame is encoded with VideoToolbox's
   encoder on the host, an Annex B access unit is built from its parameter sets and sample, and
   the engine decodes it with the host's hardware decoder required (so the round trip only
   passes where that decoder ran). Needs a host with one; where there is none it is skipped. */
#include "vtdec_decode.h"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <VideoToolbox/VideoToolbox.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define W 256
#define H 128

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

/* The decoded picture's halves: white on the left, black on the right, with the encoder's
   colours, any colour matrix and range close enough. */
static void check_picture(const char *name, const uint8_t *bgra) {
    double left = 0, right = 0;
    for (int y = 0; y < H; y++) {
        const uint8_t *row = bgra + (size_t)y * W * 4;
        for (int x = 0; x < W; x++) {
            double v = (row[x * 4] + row[x * 4 + 1] + row[x * 4 + 2]) / 3.0;
            if (x < W / 2) left += v;
            else right += v;
        }
    }
    left /= (double)(W / 2 * H);
    right /= (double)(W / 2 * H);
    printf("vtdec: %s: left half %.1f, right half %.1f\n", name, left, right);
    CHECK(left > 190.0);
    CHECK(right < 65.0);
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
    uint8_t out[16 * 16 * 4];
    char err[256] = "";
    static const uint8_t sc[4] = {0, 0, 0, 1};
    /* a slice with no parameter sets before it */
    const uint8_t slice[] = {0, 0, 0, 1, 0x65, 0x88};
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_H264, slice, sizeof slice, out, 16, 16, 64, err, sizeof err) == -1);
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
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_H264, sps_slice, n, out, 16, 16, 64, err, sizeof err) == -1);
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
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_H264, ps_only, n, out, 16, 16, 64, err, sizeof err) == -1);
    has_reason(err, "no picture", __LINE__);
    /* HEVC: VPS, SPS and PPS (the NAL type in bits 1..6) with no picture */
    const uint8_t hevc_ps_only[] = {
        0, 0, 0, 1, 0x40, 0x01,
        0, 0, 0, 1, 0x42, 0x01,
        0, 0, 0, 1, 0x44, 0x01,
    };
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_HEVC, hevc_ps_only, sizeof hevc_ps_only, out, 16, 16, 64, err, sizeof err) == -1);
    has_reason(err, "no picture", __LINE__);
    /* arguments the engine refuses before it looks at the access unit */
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, 2, slice, sizeof slice, out, 16, 16, 64, err, sizeof err) == -1);
    has_reason(err, "unknown codec", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_H264, slice, 0, out, 16, 16, 64, err, sizeof err) == -1);
    has_reason(err, "empty access unit", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(d, HV_VTDEC_H264, slice, sizeof slice, out, 16, 16, 4, err, sizeof err) == -1);
    has_reason(err, "row", __LINE__);
    err[0] = 0;
    CHECK(hv_vtdec_decode_frame(NULL, HV_VTDEC_H264, slice, sizeof slice, out, 16, 16, 64, err, sizeof err) == -1);
    has_reason(err, "no decoder engine", __LINE__);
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
    uint8_t *out = malloc((size_t)W * H * 4);
    CHECK(out != NULL);
    if (d && out) {
        char err[256] = "";
        int r = hv_vtdec_decode_frame(d, codec, au, n, out, W, H, (size_t)W * 4, err, sizeof err);
        if (r) fprintf(stderr, "%s: decode: %s\n", name, err);
        CHECK(r == 0);
        if (r == 0) check_picture(name, out);
        /* a second picture through the same session (its parameter sets unchanged) */
        err[0] = 0;
        r = hv_vtdec_decode_frame(d, codec, au, n, out, W, H, (size_t)W * 4, err, sizeof err);
        if (r) fprintf(stderr, "%s: second decode: %s\n", name, err);
        CHECK(r == 0);
        /* garbage is refused, with a reason */
        const uint8_t junk[] = {0, 0, 0, 1, 0x67, 0x42};
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, codec, junk, sizeof junk, out, W, H, (size_t)W * 4, err, sizeof err) == -1);
        CHECK(err[0] != 0);
        /* a picture of another size is refused */
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, codec, au, n, out, W / 2, H, (size_t)(W / 2) * 4, err, sizeof err) == -1);
        CHECK(err[0] != 0);
        /* a row shorter than the picture is refused */
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, codec, au, n, out, W, H, 16, err, sizeof err) == -1);
        CHECK(err[0] != 0);
        /* an empty access unit is refused */
        err[0] = 0;
        CHECK(hv_vtdec_decode_frame(d, codec, au, 0, out, W, H, (size_t)W * 4, err, sizeof err) == -1);
    }
    free(out);
    hv_vtdec_decode_free(d);
    free(au);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    check_parse();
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

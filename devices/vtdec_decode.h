#ifndef HENGEVM_VTDEC_DECODE_H
#define HENGEVM_VTDEC_DECODE_H

#include <stddef.h>
#include <stdint.h>

/* VideoToolbox's paravirtual path: the host's hardware decoder (docs/architecture.md, "Video").
   A Mac in a VM decodes H.264 and HEVC in software unless the guest's VideoToolbox finds the
   video decoder's device (devices/vtdec.c, PCI 106b:1a03); its sessions then reach the host's
   hardware decoder instead. This is the host's side of a decoder session: the stream's parameter
   sets and each access unit in, the picture out. It needs no machine and no guest, so the test
   runs it on the host directly; the device's message layer, once its transport is learned, calls
   it. */

enum { HV_VTDEC_H264 = 0, HV_VTDEC_HEVC = 1 };

/* Which codecs this host has a hardware decoder for (VTIsHardwareDecodeSupported): bit 0
   H.264, bit 1 HEVC. */
int hv_vtdec_hardware(void);

typedef struct HvVtdecDecode HvVtdecDecode;

/* A decoder engine: one session for each guest session (a slot of the device's table,
   HV_VTDEC_DECODE_SLOTS of them: devices/vtdec.h's HV_VTDEC_MAX_SESSIONS), made with the
   hardware decoder required (kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder),
   so a host without one fails rather than decoding in software. NULL if out of memory. */
HvVtdecDecode *hv_vtdec_decode_new(void);
void hv_vtdec_decode_free(HvVtdecDecode *d);

/* One guest session's decoder per slot: two guest sessions of one codec never share a decoder
   — the reference frames of one are the other's to lose, and a stream's parameter sets are not
   the other's (before, one decoder for each codec let two sessions take turns rebuilding it:
   every frame after the turn failed with kVTVideoDecoderReferenceMissingErr, -17694). */
#define HV_VTDEC_DECODE_SLOTS 64

/* A decoded picture in the format the guest's output buffer is: the two-plane 10-bit 4:2:0
   (x420) the decoder asks the host's hardware for (kCVPixelFormatType_420YpCbCr10BiPlanar-
   VideoRange, Dpba's and TDrs's PixelFormatType), so the picture is copied into the guest's
   surface with no conversion when it is x420 too. `luma` is `width` x `height` samples of 2
   bytes and `chroma` ceil(width/2) CbCr pairs of 2 bytes, ceil(height/2) rows; each plane's
   rows are `luma_pitch` and `chroma_pitch` bytes apart. Each 16-bit word holds its 10-bit value
   in the high end (the low 6 zero), as CoreVideo's x420 does (the hardware decoder's buffer
   and the CPU fallback alike). The picture's bytes are the caller's, as big as
   hv_vtdec_picture_bytes says. */
typedef struct HvVtdecPicture {
    uint8_t *luma;
    size_t luma_pitch;
    uint8_t *chroma;
    size_t chroma_pitch;
    uint32_t width, height;
} HvVtdecPicture;

/* The bytes a picture of `width` by `height` takes in x420, its planes' rows tight: the caller's
   buffer for hv_vtdec_decode_frame. */
size_t hv_vtdec_picture_bytes(uint32_t width, uint32_t height);

/* Decodes one access unit of `codec` (HV_VTDEC_H264 or HV_VTDEC_HEVC) in Annex B format (start
   codes 00 00 01; the parameter sets ahead of the picture on the first one, or any time they
   change) from the guest session `slot` (0 .. HV_VTDEC_DECODE_SLOTS - 1) with the host's
   hardware decoder, and copies the picture into `picture` (hv_vtdec_picture_bytes of `width` by
   `height`), in x420, described in `out`. The slot's session is made again where the stream's
   parameter sets changed (or the codec did). A picture of another size fails. Returns 0, or -1
   with the reason in `err` (when given). */
int hv_vtdec_decode_frame(HvVtdecDecode *d, int slot, int codec, const uint8_t *au, size_t len,
                          uint8_t *picture, uint32_t width, uint32_t height, HvVtdecPicture *out,
                          char *err, size_t errlen);

/* Lets the guest session `slot`'s decoder go (the guest closed the session, a new format
   description replaced its stream, or the session went away): its decoder session and
   reference frames go with it. */
void hv_vtdec_decode_forget(HvVtdecDecode *d, int slot);

#endif

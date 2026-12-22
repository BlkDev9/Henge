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
   so a host without one fails rather than decoding in software. A tile session's decoder that
   decoded one tile is kept for the next single-tile guest session with the same parameter sets
   (devices/vtdec_wire.c's dtil: the guest opens a decoder session for each desktop wallpaper
   tile, and a hardware decoder session costs more to make than the tile to decode). NULL if out of
   memory. */
HvVtdecDecode *hv_vtdec_decode_new(void);
void hv_vtdec_decode_free(HvVtdecDecode *d);

/* One guest session's decoder per slot: two guest sessions of one codec never share a decoder
   — the reference frames of one are the other's to lose, and a stream's parameter sets are not
   the other's (before, one decoder for each codec let two sessions take turns rebuilding it:
   every frame after the turn failed with kVTVideoDecoderReferenceMissingErr, -17694). Tile
   sessions are an exception while they live in the pool: only a session that decoded one tile is
   kept (a session that decoded a sequence of tiles keeps its references in its own decoder), its
   parameter sets are compared before one is taken, and a tile a pooled decoder fails is tried once
   more on a fresh decoder of the stream's own. */
#define HV_VTDEC_DECODE_SLOTS 64
#define HV_VTDEC_DECODE_POOL 4 /* tile sessions kept when their guest session goes */

/* A decoded picture in the decoder's output format (`fourcc`): the two-plane YCbCr formats
   `x420`/`xf20` (10-bit 4:2:0), `420f`/`420v` (8-bit 4:2:0) and `444f`/`444v` (8-bit 4:4:4),
   the 10 bits in the high end of each 16-bit word as CoreVideo's x420 has them. The host asks
   the hardware for the guest's surface format first (420f for a 420f surface, 444f for a 444f
   one), so a tile decoded into the same format is copied row for row without a conversion; only
   a host whose hardware decoder takes none of the planar formats falls back to 8-bit BGRA, which
   is converted by the CPU into x420 (`fourcc` is `x420` then). `luma` is `width` x `height`
   samples, 2 bytes a sample at 10 bits and 1 at 8; `chroma` is ceil(width / across) CbCr pairs
   of 2 samples, ceil(height / down) rows, at 4 bytes a pair at 10 bits and 2 at 8. The bytes
   are the caller's, as big as hv_vtdec_picture_bytes says: a picture of any format above fits
   in x420's size (8-bit 4:4:4 is 3 bytes a luma pixel too). */
typedef struct HvVtdecPicture {
    uint8_t *luma;
    size_t luma_pitch;
    uint8_t *chroma;
    size_t chroma_pitch;
    uint32_t width, height;
    uint32_t fourcc; /* the picture's format: 'x420', 'xf20', '420f', '420v', '444f', '444v' */
} HvVtdecPicture;

/* The bytes a picture of `width` by `height` takes as x420 (10-bit two-plane 4:2:0), the
   caller's buffer for hv_vtdec_decode_frame; it also holds any 8-bit format (and 10-bit 4:2:0
   full range) the decoder gives. */
size_t hv_vtdec_picture_bytes(uint32_t width, uint32_t height);

/* Decodes one access unit of `codec` (HV_VTDEC_H264 or HV_VTDEC_HEVC) in Annex B format (start
   codes 00 00 01; the parameter sets ahead of the picture on the first one, or any time they
   change) from the guest session `slot` (0 .. HV_VTDEC_DECODE_SLOTS - 1) with the host's
   hardware decoder, and copies the picture into `picture` (hv_vtdec_picture_bytes of `width` by
   `height`), in the format it names in `out`. `surface_fourcc` is the format of the guest's
   surface the picture will be written into (0 when unknown): the decoder session asks the
   hardware for that output format first and keeps the one it made for the rest of its decodes.
   `tile` is 1 for a tile session's `dtil`: when the guest closes the session, a decoder that
   decoded only that tile is kept in the pool for the next single-tile session with the same
   parameter sets rather than dropped. A tile the pooled decoder fails is decoded once more on a
   decoder made fresh for this stream's parameter sets, and so is a frame any decoder fails; one
   that fails it too leaves the stream waiting for a keyframe (an IDR, or HEVC's CRA/BLA), which
   makes the decoder anew — a frame a decoder never saw is missing from every frame after it, and
   the frames that follow fail (`kVTVideoDecoderMalfunctionErr`, -12909) until one comes.
   The slot's session is made again where the stream's parameter sets changed (or the codec did,
   or no kept tile session matches). A picture of another size fails. Returns 0, or -1 with the
   reason in `err` (when given). */
int hv_vtdec_decode_frame(HvVtdecDecode *d, int slot, int codec, const uint8_t *au, size_t len,
                          uint8_t *picture, uint32_t width, uint32_t height, HvVtdecPicture *out,
                          uint32_t surface_fourcc, int tile, char *err, size_t errlen);

/* Lets the guest session `slot`'s decoder go (the guest closed the session, a new format
   description replaced its stream, or the session went away): a tile session's decoder that
   decoded one tile goes into the pool, any other decoder session and its reference frames go with
   it. */
void hv_vtdec_decode_forget(HvVtdecDecode *d, int slot);

#endif

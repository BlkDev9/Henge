/* Runs the guest's GPU commands on the host's Metal, on any Apple platform.
   The guest driver serializes Metal calls: an exec names command buffers in a
   task's memory, each a segment holding {tag, size} records, one per call, in
   the formats worked out from the guest driver and listed by the decoders
   below. Objects are named by a number (a ref); the task's object list says
   what each is, and they are made the first time they are used. */

#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <stdatomic.h>
#include <os/lock.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <TargetConditionals.h>
#import <IOSurface/IOSurfaceRef.h>
#include <string.h>
#include <math.h>
#include <sys/utsname.h>
#include "pvg_surface.h"
#include <sys/sysctl.h>

/* 1080p shrunk onto a phone would make a normal pointer a few dots across; an iPad's screen needs less. */
static int cursor_scale(void) {
#if TARGET_OS_IPHONE
    NSInteger saved = [[NSUserDefaults standardUserDefaults] integerForKey:@"henge.cursor.scale"];
    if (saved >= 1 && saved <= 3) return (int)saved;
    static int defaultScale;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        struct utsname u;
        uname(&u);
        defaultScale = strncmp(u.machine, "iPad", 4) ? 3 : 1;
    });
    return defaultScale;
#else
    return 1;
#endif
}

#include <mach/mach.h>
#include <stdatomic.h>
#include <mach/vm_map.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pvg_lite.h"
#include "scroll_trace.h"
#include "metallib.h"

#if !TARGET_OS_IPHONE
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#endif

/* Metal's own pipeline serialization, on _MTLDevice. The guest's Metal wrote the data. */
@protocol HvMetalSPI
- (id)newRenderPipelineDescriptorWithSerializedData:(dispatch_data_t)d deserializationContext:(id)c;
- (id)newTileRenderPipelineDescriptorWithSerializedData:(dispatch_data_t)d deserializationContext:(id)c;
- (id)newComputePipelineDescriptorWithSerializedData:(dispatch_data_t)d deserializationContext:(id)c;
@end

enum { OBJ_BUFFER = 1, OBJ_TEXTURE = 2, OBJ_FUNCTION = 6, OBJ_SERIALIZED = 7, OBJ_LINEAR_TEXTURE = 8, OBJ_MAPPED_TEXTURE = 0xb };

/* What is known about a made object, so a reused ref is noticed. */
@interface HvObject : NSObject {
@public
    id object;
    uint32_t entry[3];
    /* A buffer's guest pages, mapped contiguously. */
    uint8_t *mapped;
    BOOL mapping_in_buffer; /* the buffer over them frees them */
    BOOL plain_buffer; /* the object is that buffer */
    uint32_t generation; /* a new mapping since: what was made from it is out of date */
    HvObject *follows; /* made from this one's buffer */
    uint32_t follows_generation;
    uint64_t length;
    uint32_t vpage;
    uint32_t *pages;
    /* A texture's layout in guest memory. */
    uint32_t tex_mips, tex_slices;
    uint64_t tex_base, tex_stride;
    uint8_t tex_block_h;
    uint8_t *tex_layout; /* the mip table, 36 bytes each */
    BOOL guest_backed;
    uint32_t retries; /* a mapped texture made before its surface was described: tried again on later uses */
    uint8_t described[0x30]; /* a surface: the older driver's compact description it was made from */
    uint64_t mapping; /* a surface: the mapper's descriptor id it was built from */
    uint64_t on_mapping; /* a mapped texture: the surface id it is over */
    /* A surface: */
    HvObject *surface;
    uint64_t row;
    uint32_t first;
    uint32_t surface_w, surface_h, fourcc; /* its own, whatever views the guest makes of it */
    id<MTLTexture> scanout; /* the same pixels, as the display reads them */
    /* A multi-plane surface whose view cannot sit on its pages: a real IOSurface, kept up to date from them (newIOSurface). */
    IOSurfaceRef iosurface;
    uint64_t alloc, content_hash;
    /* Source layout for a multi-plane video surface. */
    uint32_t plane_count;
    uint64_t plane_from[4], plane_row[4], plane_h[4];
    /* Each plane's sampled guest bytes when last copied: only the planes the guest changed are copied, so a CPU
       write to one plane (a decoder refilling luma) does not wipe what the GPU drew into another (chroma, alpha). */
    uint64_t plane_hash[4];
    /* For a host IOSurface shared by several mappings (see planar): the same four hashes, kept once for all of
       them, since they describe what the one host surface holds. */
    NSMutableData *shared_hashes;
    /* A heap: private memory, a buffer over all of it. */
    id<MTLBuffer> heap_whole;
    /* A heap's or a private texture's copy in guest memory, and which side has the newest bytes. */
    id<MTLBuffer> guest_copy;
    BOOL host_valid, guest_stale;
    /* Whether the GPU has ever put bytes into this object's own copy: a pass that stores into it, a blit that writes
       it, or rows read in from the guest's memory. Until something has, "the GPU's copy is the newer side" is false
       of it however the guest marked it, and its private Metal memory is still whatever was there before. */
    BOOL gpu_wrote;
    /* A texture whose rows are a private copy of the guest's (see makeLinearTexture and makeMappedTexture),
       how many hand-backs to guest memory had happened when its rows last matched what memory holds, and the
       buffer those rows belong to when they are a surface's rather than a page list of its own. */
    BOOL copied_rows;
    uint64_t rows_written;
    id<MTLBuffer> rows_from;
    uint64_t rows_hash;  /* what guest memory held at the last read of these rows */
    double rows_checked; /* when that check ran (see exec: it is done at most twenty times a second) */
    BOOL rows_missing;   /* a read was asked for and there were no guest bytes: said once */
    /* A surface's page list, kept so a pooled mapping can be matched against one (newSurface). */
    uint32_t *surface_page_list;
    uint32_t surface_page_count;
    /* When the guest's page table behind this object was last compared (HV_PVG_PAGE_CHECK_MS). */
    double pages_checked;
    /* When a multi-plane surface's guest bytes were last compared with its host IOSurface (HV_PVG_PAGE_CHECK_MS). */
    double iosurface_checked;
    /* When a surface's descriptor's page list was last compared with the pages under its buffer (HV_PVG_PAGE_CHECK_MS). */
    double surface_list_checked;
    /* What this one is made from, kept for as long as it lives. */
    HvObject *parent;
    /* A multi-plane surface's key in the replay's planar table, while it counts as one of its users. */
    NSString *planar_key;
    /* A multi-plane surface whose planes sit on its guest pages (planar_desc is its description, kept in case a
       view needs the host IOSurface after all), and the key it would have in the planar table. */
    NSData *planar_desc;
    NSString *planar_want;
    BOOL planar_compact;
}
@end

@implementation HvObject
- (void)dealloc {
    if (mapped && !mapping_in_buffer) vm_deallocate(mach_task_self(), (vm_address_t)mapped, (length + 0x3fff) & ~0x3fffull);
    if (iosurface) CFRelease(iosurface);
    free(pages);
    free(tex_layout);
    free(surface_page_list);
}
@end

@class HvContext;
@class HvSurfacePoolEntry;

@interface HvReplay : NSObject {
@public
    HvPvgLite *lite;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    dispatch_queue_t worker;
    NSMutableDictionary<NSNumber *, NSMutableDictionary<NSNumber *, HvObject *> *> *tasks;
    NSMutableDictionary<NSNumber *, id<MTLTexture>> *mapped_textures;
    NSMutableDictionary<NSNumber *, HvObject *> *surfaces;
    /* Multi-plane surfaces' host IOSurfaces by the guest memory they stand for: each process maps a surface
       under its own mapping id, and what one draws (macOS 27's WebKit draws pages into b3a8 tiles in its GPU
       process) has to be what another reads (WindowServer). */
    NSMutableDictionary<NSString *, id> *planar;
    NSMutableDictionary<NSString *, NSNumber *> *planar_uses; /* mappings using each: the entry goes with the last one */
    NSMutableDictionary<NSString *, NSMutableData *> *planar_hashes; /* and what its planes held when last copied */
    NSMutableSet<NSString *> *complaints;
    uint64_t execs, draws, failed, heap_bytes, synced, remaps;
    /* Rows handed back to guest memory by a private texture's copy (see exec). */
    uint64_t guest_writes, row_handbacks, row_uploads;
    /* Every surface texture that is a private copy of the guest's rows, checked against memory in exec. Weak:
       the tasks' tables own them. */
    NSHashTable<HvObject *> *copied;
    /* What this exec's render passes draw into, as private copies of the guest's rows, for that hand-back.
       The tasks' table owns them and the exec does not outlive it. */
    __unsafe_unretained HvObject *drawn[32];
    uint32_t drawn_count;
    uint64_t surfaces_mapped;
    /* What setting a surface up cost (newSurface: the guest's pages mapped into one buffer, and that buffer given
       to Metal). Stage Manager makes a new surface for every window snapshot it draws, on this same worker, so
       the next log's surface setup time says whether that is what a slammed window switch is waiting for. */
    double surface_time;
    uint64_t surface_setups, surface_remaps, surface_pool_hits, surface_pool_parks, surface_defers;
    /* HV_PVG_SURFACE_POOL: surfaces the guest let go, kept whole (their buffer and page list) so the next
       snapshot of the same window at the same size takes the mapping, not another vm_allocate and a thousand
       remaps. Bounded by count and bytes; a take waits for the buffer's own last command buffer. */
    NSMutableArray *surface_pool; /* HvSurfacePoolEntry, oldest first */
    uint64_t surface_pool_bytes;
    /* Work the GPU has not finished. Stamps are given back in the order they came: the
       GPU's completion handlers run in the order of commit. */
    _Atomic int inflight;
    _Atomic int stopping;
    dispatch_group_t completions;
    id<MTLCommandBuffer> last_cb;
    double encode_time, gpu_wait_time;
    BOOL pipeline_set; /* in the open encoder */
    BOOL tess_factors; /* so is a tessellation factor buffer */
    uint32_t pre_raster_samples, pre_imageblock, pre_threadgroup, pre_tile_w, pre_tile_h; /* for the next pass */
    BOOL tracing; /* HV_PVG_TRACE_FILE exists: say what each exec draws */
    /* The newest frame, BGRA, for hv_pvg_metal_frame, and the same without the pointer on it. */
    uint8_t *frame, *base;
    NSMutableArray<NSValue *> *retired_frames;
    uint32_t frame_w, frame_h;
    /* The pointer: macOS sends it apart from the screen, for the display hardware to overlay. */
    uint8_t *cursor;
    uint32_t cursor_w, cursor_h, cursor_stride;
    int cursor_hot_x, cursor_hot_y;
    BOOL cursor_shown;
    int drawn_x, drawn_y, drawn_w, drawn_h; /* where it is on the frame now */
    double last_capture;
    /* A frame that came too soon after the last: shown shortly, for it may be the last for a long while. */
    uint64_t late_mapping;
    BOOL late, late_queued;
    uint64_t frames, frames_shot;
    /* Showing frames with the GPU: a layer the app gave us. No copies, no conversion on a CPU. */
    CAMetalLayer *layer; /* screen_lock protects the target and its generation */
    uint64_t layer_generation;
    __weak CAMetalLayer *prepared_layer; /* presenter only: each target needs its own setup */
    id<MTLRenderPipelineState> screen_pipe, linear_pipe, cursor_pipe;
    /* The typing loupe's crop of the screen, drawn by the GPU straight from the scanout
       into snapshot_tex (hv_pvg_metal_snapshot_region): region_pipe is published under
       screen_lock when the screen's pipelines are built, and snapshot_tex is the w x h
       picture kept for the next crop of the same size. */
    id<MTLRenderPipelineState> region_pipe;
    id<MTLTexture> snapshot_tex;
    uint32_t snapshot_w, snapshot_h;
    /* The frame the display last presented, copied on the presenter's command buffer right
       after its draw: what the typing loupe crops. The guest's scanout_tex is its live
       drawing surface (triple-buffered: its GPU may be rewriting the pages this frame was
       drawn from), so a crop onto it mixed two frames; the copy is one whole presented frame,
       and survives both the guest's next draw and a swap whose surface is still building. */
    id<MTLTexture> presented_tex;
    uint32_t presented_w, presented_h;
    BOOL presented_half;
    id<MTLFunction> stand_in; /* computeStandIn */
    /* Compiled pipelines kept across sessions (pipelineState:descriptor:). iOS clears its own shader cache between
       launches, so without this every boot compiles each of macOS's pipelines again, about half a second apiece. */
    id<MTLBinaryArchive> archive; /* being filled */
    NSArray<id<MTLBinaryArchive>> *archives; /* saved: earlier boots' files, and this session's saves */
    NSURL *archive_dir;
    NSString *archive_prefix;
    int archive_next; /* the next file's number */
    unsigned long long archive_bytes;
    BOOL archive_dirty, archive_full;
    uint32_t archive_save_seq; /* the save scheduled last: earlier ones see a newer one and leave it to that */
    uint64_t pipes_hit, pipes_compiled, pipes_unsaved, pipes_unsaveable;
    double compile_ms, hit_ms;
    id<MTLTexture> cursor_tex;
    BOOL separate_cursor, cursor_update_queued, cursor_visible;
    uint32_t cursor_where, cursor_mode_w, cursor_mode_h;
    id cursor_image; /* immutable CGImage, replaced when macOS changes the glyph */
    CALayer *cursor_clip, *cursor_sprite; /* main queue only */
    id<MTLSamplerState> screen_sampler, cursor_sampler;
    uint64_t on_screen; /* the mapping showing */
    _Atomic uint64_t gpu_frames;
    dispatch_queue_t presenter;
    dispatch_queue_t buildq; /* HV_PVG_PRESENT_ASYNC: a new surface's first build, off the worker */
    /* Swaps deferred for it, by mapping to the deferral's token: unmap or a later deferral of the same id
       drops it, and a build whose token is gone is not inserted (worker only). */
    NSMutableDictionary<NSNumber *, NSNumber *> *surface_pending;
    uint64_t surface_seq; /* worker only: the last token given to a deferred build */
    /* The pool, its counters and the complaint list: the build queue touches them too. */
    os_unfair_lock surface_lock;
    os_unfair_lock screen_lock; /* what to show, and the pointer as the presenter reads it */
    id<MTLTexture> screen_tex;
    BOOL screen_half, screen_dirty, presenter_running;
    BOOL drawable_retry_pending;
    double drawable_retry_cooldown; /* fresh work coalesces one wake at its expiry */
    uint64_t screen_requests; /* fresh frames/cursor changes, not automatic retries */
    double drawable_retry_deadline; /* at most two seconds of retrying an unavailable target */
    uint32_t screen_w, screen_h;
    /* The last scanout surface presented, and its size: presentLoop's size check has to
       spot a scaled mode's different-sized surface even when the same mapping is reused,
       which screen_w alone cannot do once the surface is resized in place. */
    uint64_t screen_owner;
    uint32_t owner_w, owner_h;
    id<MTLBuffer> test_readback; /* HV_PVG_GPU_TEST: the drawable's pixels for screenshots */
    id<MTLBuffer> readback;
    const char *shot;
    unsigned shots;
    dispatch_source_t shot_timer;
}
- (void)complain:(NSString *)what;
- (HvObject *)object:(uint32_t)ref task:(uint32_t)task;
- (void)drawCursor;
- (BOOL)hasDisplayLayer;
- (void)kickPresenter:(BOOL)fresh;
- (void)present:(uint64_t)mapping;
- (void)screenChanged;
- (void)parkSurface:(HvObject *)s shared:(BOOL)shared;
- (HvSurfacePoolEntry *)takePooledSurface:(const uint32_t *)pages count:(uint32_t)n length:(uint64_t)length first:(uint32_t)first
                                     row:(uint64_t)row w:(uint32_t)w h:(uint32_t)h fourcc:(uint32_t)fourcc planar:(BOOL)planar;
@end

/* What Metal asks while it reads a serialized pipeline. */
@interface HvContext : NSObject {
@public
    __unsafe_unretained HvReplay *replay;
    uint32_t task;
    NSString *failure;
    id standIn; /* what a failed function lookup returns: nil, except for compute pipelines (makeSerialized) */
}
@end

/* Bytes a pixel takes in the uncompressed formats a surface gets viewed as; 0 for one not listed. */
static NSUInteger pixel_bytes(MTLPixelFormat f) {
    switch (f) {
    case MTLPixelFormatA8Unorm: case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB: case MTLPixelFormatR8Snorm:
    case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint: return 1;
    case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint: case MTLPixelFormatR16Float:
    case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
    case MTLPixelFormatB5G6R5Unorm: case MTLPixelFormatA1BGR5Unorm: case MTLPixelFormatABGR4Unorm: case MTLPixelFormatBGR5A1Unorm: return 2;
    case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float: case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm:
    case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB:
    case MTLPixelFormatRGBA8Snorm: case MTLPixelFormatRGBA8Uint: case MTLPixelFormatRGBA8Sint: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
    case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatRGB10A2Uint: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRGB9E5Float:
    case MTLPixelFormatBGR10A2Unorm: return 4;
    /* The extended-range formats (macOS 27's EDR surfaces): 554/555 are 32 bits (three 10-bit channels), 552/553
       64 bits (four 10-bit channels). Unknown here (0) meant their row alignment was never checked, Metal refused
       the linear texture with nil and every plane fell to the host copy ("format 552 on plane 0 cannot sit on its
       pages"). */
    case MTLPixelFormatBGR10_XR: case MTLPixelFormatBGR10_XR_sRGB: return 4;
    case MTLPixelFormatBGRA10_XR: case MTLPixelFormatBGRA10_XR_sRGB: return 8;
    case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Snorm:
    case MTLPixelFormatRGBA16Uint: case MTLPixelFormatRGBA16Sint: case MTLPixelFormatRGBA16Float: return 8;
    case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: case MTLPixelFormatRGBA32Float: return 16;
    default: return 0;
    }
}

/* Metal aborts the app, rather than failing, on a linear texture whose rows don't hold its width or don't fit the buffer.
   A view the guest makes in another format, or a surface read with the wrong description, can ask for one.

   Only whole rows are needed up to the LAST row: that row holds the texture's width, not its stride. Metal's own check, measured
   against an M2 Pro with MTL_DEBUG_LAYER=1, accepts a texture whose last row ends exactly at the buffer's end ("Length required by
   texture offset, bytes per row, height and array length"), and asserts one byte short. Asking for whole rows throughout refused
   textures that fit: a 72x72 BGRA8 icon on 1440-byte rows at offset 11952 in a 114688-byte buffer needs 114480 bytes, and a whole
   last row would run 944 bytes past the end, so the icon was drawn empty (issue 137). The alignment checks do abort in release
   Metal too, so those stay.

   The guest lays its rows on ITS device's alignment, which is 16 bytes (the Mac GPU it believes it is driving), while this
   host's Metal asks for its own: 256 bytes for R8Unorm, 64 for most others. A 36x32 BGRA8 icon arrives on 160-byte rows and a
   210x210 texture on 848-byte ones, both multiples of 16 and neither a multiple of 64, so every icon and every render pass with
   such an attachment was left empty on an iPad (macOS 27's UI: missing app icons, purple where a skipped pass never drew).
   Those get a private texture of their own and the guest's rows blitted in and out around the GPU's work (`page:toGuest:`,
   the way a heap's or a private texture's bytes already travel): see makeLinearTexture. */
static BOOL linear_rows_fit(MTLTextureDescriptor *t, uint64_t offset, uint64_t row, NSUInteger length) {
    NSUInteger bpp = pixel_bytes(t.pixelFormat);
    if (!bpp) return YES; /* not checked: as before */
    uint64_t slices = (uint64_t)(t.arrayLength ? t.arrayLength : 1) * (uint64_t)(t.depth ? t.depth : 1);
    uint64_t rows = (uint64_t)t.height * slices;
    uint64_t last = rows ? rows - 1 : 0;
    uint64_t width = (uint64_t)t.width * bpp;
    return row >= width && offset + row * last + width <= length;
}

/* Whether every row lies wholly inside the buffer, stride and all (what a blit in or out of a whole texture needs). */
static BOOL linear_rows_whole(MTLTextureDescriptor *t, uint64_t offset, uint64_t row, NSUInteger length) {
    NSUInteger bpp = pixel_bytes(t.pixelFormat);
    if (!bpp) return YES;
    uint64_t slices = (uint64_t)(t.arrayLength ? t.arrayLength : 1) * (uint64_t)(t.depth ? t.depth : 1);
    uint64_t rows = (uint64_t)t.height * slices;
    return row >= (uint64_t)t.width * bpp && offset + row * rows <= length;
}

/* The host's row alignment for this format: a linear texture whose rows are on another alignment is refused. */
static BOOL linear_rows_aligned(id<MTLDevice> device, MTLTextureDescriptor *t, uint64_t offset, uint64_t row) {
    if (!pixel_bytes(t.pixelFormat)) return YES;
    NSUInteger align = [device minimumLinearTextureAlignmentForPixelFormat:t.pixelFormat];
    return !align || (row % align == 0 && offset % align == 0);
}

/* Whether the texture can be a view of the buffer's own bytes. A refusal is not a texture left empty: the caller
   says what it did instead (makeLinearTexture gives it a private copy, the scanout and mapped-texture paths say why
   they have none). */
static BOOL linear_texture_fits(id<MTLDevice> device, MTLTextureDescriptor *t, uint64_t offset, uint64_t row, NSUInteger length) {
    return linear_rows_fit(t, offset, row, length) && linear_rows_aligned(device, t, offset, row);
}

/* A private texture whose rows are a copy of the guest's own bytes: the layout page:toGuest: copies by is kept in
   tex_layout, and rows_from names the buffer the rows came from (see makeLinearTexture and makeMappedTexture).
   Used where the guest's row stride is not one this host's Metal takes for a linear texture (linear_rows_aligned):
   the rows travel in before the GPU reads them and back out when the guest asks for what it drew, as a heap's or a
   private texture's bytes already do. That is cheaper than a host IOSurface copy, which is rewritten whole every
   time the guest's pixels change (sync_iosurface) and read back as "a texture with no memory behind it". */
static BOOL rows_private_copy(id<MTLDevice> device, HvObject *o, MTLTextureDescriptor *t, id<MTLBuffer> from,
                              uint64_t off, uint64_t row, NSUInteger length, NSHashTable *copied, uint64_t writes) {
    if (!device || !o || !t || !from || !length || t.sampleCount > 1 || t.mipmapLevelCount > 1 ||
        t.textureType != MTLTextureType2D || t.depth > 1 || !linear_rows_whole(t, off, row, length))
        return NO;
    MTLTextureDescriptor *m = [t copy];
    m.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = [device newTextureWithDescriptor:m];
    if (!tex) return NO;
    uint8_t *layout = calloc(1, 36);
    if (!layout) return NO;
    uint32_t tw = (uint32_t)m.width, th = (uint32_t)m.height, one = 1;
    o->object = tex;
    o->tex_mips = 1, o->tex_slices = 1, o->tex_base = 0, o->tex_stride = 0, o->tex_block_h = 0;
    o->tex_layout = layout;
    memcpy(layout, &off, 8);                     /* first row in the buffer */
    memcpy(layout + 0x10, &row, 8);              /* the guest's row stride */
    memcpy(layout + 0x18, &tw, 4);
    memcpy(layout + 0x1c, &th, 4);
    memcpy(layout + 0x20, &one, 4);              /* one image */
    o->rows_from = from;
    o->length = length;
    o->guest_backed = YES;
    o->host_valid = NO;
    o->copied_rows = YES;
    o->rows_written = writes;
    [copied addObject:o];
    return YES;
}

static double now_seconds(void) {
    return (double)clock_gettime_nsec_np(CLOCK_MONOTONIC) * 1e-9;
}

/* HV_PVG_SURFACE_POOL: keep a surface the guest let go, so the next snapshot of the same window at the same size
   reuses its mapping instead of mapping a thousand scattered guest pages again on the GPU worker. On unless asked:
   a mapping handed back while the GPU may still be reading it would show the new window in the old one's pixels,
   so a take waits for the buffer's own last command buffer first. HV_PVG_SURFACE_POOL=0 turns it off. */
static int surface_pool_on(void) {
    static _Atomic int on = -1;
    int v = atomic_load(&on);
    if (v < 0) {
        const char *e = getenv("HV_PVG_SURFACE_POOL");
        v = !e || !*e || strcmp(e, "0") != 0;
        atomic_store(&on, v);
    }
    return v;
}

/* HV_PVG_PAGE_CHECK_MS: how often the guest's page table behind a mapped object is compared with the pages this
   host mapped (`refresh_pages` in exec). 50 ms by default -- the fewest walks the switch offers; 0 compares every
   exec, which is what it did before. A mapping made from pages the guest has since freed and given to something
   else is refused late rather than at once: the GPU draws into whatever those pages hold now. */
static double page_check_seconds(void) {
    static _Atomic int ms = -1;
    int v = atomic_load(&ms);
    if (v < 0) {
        const char *e = getenv("HV_PVG_PAGE_CHECK_MS");
        v = e ? atoi(e) : 50;
        if (v < 0) v = 0;
        atomic_store(&ms, v);
    }
    return (double)v / 1000.0;
}

/* Whether this object's guest page table is due a comparison (HV_PVG_PAGE_CHECK_MS: 0 compares every exec, which
   is what exec did before). */
static BOOL page_check_due(HvObject *o, double *when) {
    double every = page_check_seconds();
    if (every <= 0) return YES;
    double now = now_seconds();
    if (*when && now - *when < every) return NO;
    *when = now;
    return YES;
}

/* HV_PVG_PRESENT_ASYNC: a swap to a surface this host has not built yet does not stop to build it (a mapping of
   the window's scattered pages, a thousand remaps on the worker that also draws). The build runs on a queue of
   its own and the swap is applied when it is done: the frame showing stays one frame longer, and the worker
   keeps drawing. Only plain (one-plane) surfaces defer; a planar surface's build touches tables the worker owns.
   It used to be off unless asked: its build once inserted a surface the guest had unmapped while it was
   building, and the next surface to get that mapping id drew over the dead surface's pages (macOS 14
   bootlooped, macOS 27 went to Recovery). The insert is cancelled now and the build re-reads the descriptor it
   builds from; on is the default, and HV_PVG_PRESENT_ASYNC=0 turns it off. */
static int present_async_on(void) {
    static _Atomic int on = -1;
    int v = atomic_load(&on);
    if (v < 0) {
        const char *e = getenv("HV_PVG_PRESENT_ASYNC");
        v = !(e && strcmp(e, "0") == 0);
        atomic_store(&on, v);
    }
    return v;
}

/* A surface kept for reuse: its own buffer (which owns the mapping the pages were remapped into), the page list
   it was made from, and the description a new one has to match. */
@interface HvSurfacePoolEntry : NSObject {
@public
    id<MTLBuffer> buffer;
    id<MTLCommandBuffer> fence; /* the last work committed over it when it was let go */
    uint32_t *page_list;
    uint32_t npages;
    uint64_t length, row, first, alloc;
    uint32_t w, h, fourcc;
    /* A planar surface's host IOSurface and the hashes that say what it holds, carried with the
       buffer: a video decode target is a new IOSurface every frame at the guest's end, and the
       27-65 MB of it are the take's to skip as the buffer is. The hashes describe the IOSurface's
       own contents, not the mapping's pages, so they stay true across a take. */
    IOSurfaceRef iosurface;
    uint64_t plane_hash[4], content_hash;
    /* The parked surface's own plane layout: the pool's match is by shape (length, rows, fourcc,
       width, height), and a host surface made for one descriptor's layout need not fit another's. */
    uint32_t plane_count;
    uint64_t plane_from[4], plane_row[4], plane_h[4];
    /* Whether the surface it came from was a planar one: the match's own kind, so a plain
       surface cannot take a planar entry's IOSurface (or the other way) when a shape and a
       fourcc are shared between the two. */
    BOOL planar;
}
@end

@implementation HvSurfacePoolEntry
- (void)dealloc {
    if (iosurface) CFRelease(iosurface);
    free(page_list);
}
@end

/* How the half-float display surface is shown. WindowServer writes DISPLAY-ENCODED values there (extended sRGB: the guest's gray 128 is
   0.502, measured with the colour probe), so mode 0 passes them through. Mode 1 treats them as LINEAR light and applies the sRGB encode,
   which is what this code did before (and was only right for a linear display profile such as ACES CG Linear: with every other profile
   it encodes twice and the screen looks pale). HV_PVG_HALF=linear selects mode 1 at start; with the colour probe on, a file named
   mode-linear or mode-encoded in its folder switches it while running. */
static _Atomic int hv_half_mode = -1;
static int hv_half_mode_get(void) {
    int m = atomic_load(&hv_half_mode);
    if (m < 0) {
        const char *e = getenv("HV_PVG_HALF");
        m = e && !strcmp(e, "linear") ? 1 : 0;
        atomic_store(&hv_half_mode, m);
    }
    return m;
}
static float hv_half_shown(float v, int mode) { /* what the screen shows for a half-float component */
    v = v < 0 ? 0 : v > 1 ? 1 : v;
    return mode == 1 ? (v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f) : v;
}

#include "pvg_colorprobe.h" /* HV_COLOR_PROBE: what the display is told and shown, for chasing colour problems */

static kern_return_t remap_pages(vm_address_t to, uint8_t *src, uint64_t size) {
    vm_prot_t cur, max;
    return vm_remap(mach_task_self(), &to, size, 0, VM_FLAGS_OVERWRITE, mach_task_self(),
                    (vm_address_t)src, FALSE, &cur, &max, VM_INHERIT_NONE);
}

/* Leave holes zero-filled. Consecutive guest pages in one RAM region can share a remap. */
static kern_return_t map_guest_pages(HvPvgLite *lite, vm_address_t base, uint32_t *pages, uint64_t n) {
    kern_return_t result = KERN_SUCCESS;
    for (uint64_t i = 0; i < n;) {
        uint64_t end = i + 1;
        while (end < n && pages[i] && pages[end] == pages[end - 1] + 1) end++;
        if (end - i > 1) {
            uint64_t size = (end - i) << 14;
            uint8_t *src = hv_pvg_lite_phys(lite, (uint64_t)pages[i] << 14, size);
            if (src && remap_pages(base + (i << 14), src, size) == KERN_SUCCESS) {
                i = end;
                continue;
            }
        }
        /* A run can cross RAM regions or host mappings that must be remapped separately. */
        for (; i < end; i++) {
            uint8_t *src = pages[i] ? hv_pvg_lite_page(lite, pages[i]) : NULL;
            if (!src) {
                pages[i] = 0;
                continue;
            }
            kern_return_t kr = remap_pages(base + (i << 14), src, 0x4000);
            if (kr != KERN_SUCCESS) result = kr;
        }
    }
    return result;
}

/* A surface's own pages, which are not task-memory pages. A descriptor names each 16 KB of a surface with its
   physical address >> 12 and bit 0 for present (surface_pages reads that list), so its entries step by 4 and an
   entry's address is its own << 12, while map_guest_pages takes 16 KB page numbers. Handing surface entries to
   it -- as the runs change first did -- mapped each 16 KB of a surface from four times its address, and left a
   page unmapped wherever that ran past guest RAM: the GPU then drew window snapshots (Stage Manager makes one per
   window) over whatever guest memory lived there, and read them back the same way. henge.log (build 22a2c49,
   2026-12-04) is that build: WindowServer panicked in three boots in a row, each time "Invalid queue linkage:
   elt:0xfffffe002690e8d0 {prev:..., next:..., prev->next:0, next->prev:0xfffffe002690e8d0} @mpsc_queue.c:46"
   with the same element and the same pointers every boot (the same pixels stamped over the same kernel addresses,
   not chance), and an interval of 43 surfaces reported "surface setup 0.00 s in 43 (remaps 0)": every entry of
   those, taken 4x too far, was past the end of RAM, so nothing was mapped at all. Runs are still coalesced, one
   vm_remap per run, now by the entries' own unit.

   A surface's pages are scattered in guest memory -- henge.log (build 69d5040) counted about 131 runs for one
   2080x1018 Stage Manager snapshot -- so the runs are named first and, when there are many, remapped on a
   concurrent queue instead of walked one at a time on the GPU worker that also encodes the guest's frames.
   Small surfaces keep the sequential walk: dispatching a few runs costs more than it saves. */
/* One run of a surface's pages: a block vm_remap when the run is contiguous, page by page when it is not.
   Returns how many remaps it made; a failure is left in *failed. A page that does not get its remap --
   absent in the list, past what the host has of guest RAM, or a remap that failed -- is re-mapped over a
   private zero page when clear_unmapped asks: a fresh buffer's page is its own zero page already, but a
   taken one's page still carries the previous surface's mapping, whose pages the guest has since freed
   and given to someone else -- sampling it shows their new owner's bytes (the static menu bar of the
   469cb68 log, which never healed, because the page check compares the guest's page table with the
   surface's own list, and those agree), and a write through the alias lands in whatever owns the guest's
   page now. The zero page replaces the alias, so neither the CPU nor a later draw reaches the guest's
   old page again. */
/* A private zero page for those, made once and shared: vm_remap maps the same frame into every page
   that asks, and a write to one of them (a GPU draw the buffer's texture still spans) stays in it. */
static uint8_t *surface_zero_page(void) {
    static uint8_t *page;
    if (!page) {
        vm_address_t at = 0;
        if (vm_allocate(mach_task_self(), &at, 0x4000, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return NULL;
        page = (uint8_t *)at; /* vm_allocate hands zero-filled memory */
    }
    return page;
}

static kern_return_t clear_surface_page(vm_address_t at) {
    uint8_t *zero = surface_zero_page();
    if (!zero) return KERN_FAILURE;
    return remap_pages(at, zero, 0x4000);
}

static uint64_t map_surface_run(HvPvgLite *lite, vm_address_t base, const uint32_t *pages, uint64_t start, uint64_t end, kern_return_t *failed, BOOL clear_unmapped) {
    uint64_t made = 0;
    uint64_t i = start;
    if (end - i > 1) {
        uint64_t size = (end - i) << 14;
        uint8_t *src = hv_pvg_lite_phys(lite, (uint64_t)(pages[i] & ~1u) << 12, size);
        if (src && remap_pages(base + (i << 14), src, size) == KERN_SUCCESS) return 1;
    }
    for (; i < end; i++) {
        uint8_t *at = (uint8_t *)(base + (i << 14));
        if (!(pages[i] & 1)) { /* absent: nothing of the guest's is behind it */
            if (clear_unmapped) clear_surface_page((vm_address_t)at);
            continue;
        }
        uint8_t *src = hv_pvg_lite_phys(lite, (uint64_t)(pages[i] & ~1u) << 12, 0x4000);
        if (!src) {
            if (clear_unmapped) clear_surface_page((vm_address_t)at);
            continue;
        }
        kern_return_t kr = remap_pages(base + (i << 14), src, 0x4000);
        made++;
        if (kr != KERN_SUCCESS) {
            if (clear_unmapped) clear_surface_page((vm_address_t)at);
            static int told_fail;
            if (told_fail++ < 8)
                fprintf(stderr, "hengevm: pvg-metal: a surface page's remap failed (%x): its place in the buffer now shows a zero page\n", kr);
            *failed = kr;
        }
    }
    return made;
}

/* Where a surface's many runs are remapped: off the GPU worker, on other threads at once. */
static dispatch_queue_t surface_map_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        queue = dispatch_queue_create("hengevm.surface-map",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INITIATED, 0));
    });
    return queue;
}

static kern_return_t map_surface_pages(HvPvgLite *lite, vm_address_t base, uint32_t *pages, uint64_t n, uint64_t *remaps, BOOL clear_unmapped) {
    kern_return_t result = KERN_SUCCESS;
    uint64_t made = 0;
    typedef struct { uint64_t start, end; } SurfaceRun;
    /* Name the runs first: an entry is present when bit 0 is set, and consecutive entries of one run step by 4
       (physical >> 12). They are disjoint, so their order does not matter and they can be made at once. */
    SurfaceRun *runs = n ? calloc(n, sizeof *runs) : NULL;
    uint64_t nruns = 0;
    if (runs) {
        for (uint64_t i = 0; i < n;) {
            uint64_t end = i + 1;
            if (pages[i] & 1)
                while (end < n && (pages[end] & 1) && (pages[end] & ~1u) == (pages[end - 1] & ~1u) + 4) end++;
            runs[nruns].start = i, runs[nruns].end = end, nruns++;
            i = end;
        }
    } else {
        /* No room for the run list: walk the pages one run at a time, as this did before it was split up. */
        for (uint64_t i = 0; i < n;) {
            uint64_t end = i + 1;
            if (pages[i] & 1)
                while (end < n && (pages[end] & 1) && (pages[end] & ~1u) == (pages[end - 1] & ~1u) + 4) end++;
            made += map_surface_run(lite, base, pages, i, end, &result, clear_unmapped);
            i = end;
        }
        if (remaps) *remaps += made;
        return result;
    }
    if (nruns >= 16) {
        uint64_t *counts = calloc(nruns, sizeof *counts);
        kern_return_t *errs = calloc(nruns, sizeof *errs);
        if (counts && errs) {
            dispatch_apply((size_t)nruns, surface_map_queue(), ^(size_t k) {
                kern_return_t failed = KERN_SUCCESS;
                counts[k] = map_surface_run(lite, base, pages, runs[k].start, runs[k].end, &failed, clear_unmapped);
                errs[k] = failed;
            });
            for (uint64_t k = 0; k < nruns; k++) {
                made += counts[k];
                if (errs[k] != KERN_SUCCESS) result = errs[k];
            }
            free(counts), free(errs), free(runs);
            if (remaps) *remaps += made;
            return result;
        }
        free(counts), free(errs);
    }
    /* Few runs, or no room for the per-run lists: the sequential walk costs less than dispatching them. */
    for (uint64_t k = 0; k < nruns; k++) made += map_surface_run(lite, base, pages, runs[k].start, runs[k].end, &result, clear_unmapped);
    free(runs);
    if (remaps) *remaps += made;
    return result;
}

/* A contiguous view of a task's guest pages; holes are left as zero pages. */
/* A range of task memory at one address, page by page. Metal pins a buffer's
   pages when the buffer is made, so a mapping never changes under a buffer: when
   the guest's pages change there is a new mapping and a new buffer. (A GPU still
   writing to pages the guest has freed and used again would corrupt its memory.) */
static BOOL map_pages(HvReplay *r, uint32_t task, HvObject *o) {
    uint64_t n = (o->length + 0x3fff) >> 14;
    vm_address_t base = 0;
    if (vm_allocate(mach_task_self(), &base, n << 14, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) return NO;
    uint32_t *pages = calloc(n, sizeof *pages);
    if (!pages) {
        vm_deallocate(mach_task_self(), base, n << 14);
        return NO;
    }
    hv_pvg_lite_task_pages(r->lite, task, o->vpage, n, pages);
    kern_return_t kr = map_guest_pages(r->lite, base, pages, n);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "hengevm: pvg-metal: vm_remap failed: %d\n", kr);
        vm_deallocate(mach_task_self(), base, n << 14);
        free(pages);
        return NO;
    }
    free(o->pages);
    o->pages = pages;
    o->mapped = (uint8_t *)base;
    return YES;
}

/* A buffer over the mapping, that frees it when the last user is done. */
static id<MTLBuffer> buffer_over_mapping(HvReplay *r, HvObject *o) {
    uint8_t *base = o->mapped;
    NSUInteger bytes = (NSUInteger)((o->length + 0x3fff) & ~0x3fffull);
    id<MTLBuffer> b = [r->device newBufferWithBytesNoCopy:base length:bytes options:MTLResourceStorageModeShared
                                              deallocator:^(void *at, NSUInteger size) { vm_deallocate(mach_task_self(), (vm_address_t)at, size); }];
    if (b) o->mapping_in_buffer = YES;
    return b;
}

/* The guest's table for this range against what is mapped: a change means a new mapping. */
static void refresh_pages(HvReplay *r, uint32_t task, HvObject *o) {
    if (!o->mapped) return;
    uint64_t n = (o->length + 0x3fff) >> 14;
    if (hv_pvg_lite_task_pages_match(r->lite, task, o->vpage, n, o->pages)) return;
    uint8_t *old = o->mapped;
    BOOL old_in_buffer = o->mapping_in_buffer;
    if (!map_pages(r, task, o)) return;
    if (!old_in_buffer) vm_deallocate(mach_task_self(), (vm_address_t)old, n << 14);
    o->mapping_in_buffer = NO;
    o->generation++;
    o->guest_copy = nil;
    if (o->plain_buffer) o->object = buffer_over_mapping(r, o);
    r->remaps++;
}

static void set_framebuffer_only(MTLTextureDescriptor *t, BOOL on) {
    SEL sel = sel_registerName("setFramebufferOnly:");
    if ([t respondsToSelector:sel]) ((void (*)(id, SEL, BOOL))objc_msgSend)(t, sel, on);
}

/* What Apple's host takes from both serialized forms: flags (framebuffer only bit 4, GPU
   optimized bit 6) and resource options, of which iOS has no managed memory. */
static void descriptor_common(MTLTextureDescriptor *t, uint8_t flags, uint16_t options) {
    set_framebuffer_only(t, (flags >> 4) & 1);
    t.allowGPUOptimizedContents = (flags >> 6) & 1;
    MTLResourceOptions o = options & 0x3ff;
#if TARGET_OS_IPHONE
    if ((o & 0xf0) == 0x10) o = (o & ~(MTLResourceOptions)0xf0) | MTLResourceStorageModeShared;
#endif
    t.resourceOptions = o;
}

/* Metal aborts the whole app on a swizzle channel outside 0...5 (seen as 193 when a surface's description was
   read short, see makeMappedTexture), so an unknown one falls back to the identity, logged a few times. */
static MTLTextureSwizzleChannels safe_swizzle(const uint8_t *sw, const uint8_t *desc, size_t desc_len, const char *what) {
    if (!(sw[0] | sw[1] | sw[2] | sw[3])) /* all Zero: never meant, it would draw nothing; an unread field */
        return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
    for (int i = 0; i < 4; i++) {
        if (sw[i] > MTLTextureSwizzleAlpha) {
            static int told;
            if (told++ < 3) {
                fprintf(stderr, "hengevm: pvg-metal: %s swizzle %u %u %u %u is not a Metal swizzle; using RGBA. desc:", what, sw[0], sw[1], sw[2], sw[3]);
                for (size_t j = 0; j < desc_len; j++) fprintf(stderr, " %02x", desc[j]);
                fputc('\n', stderr);
            }
            return MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
        }
    }
    return MTLTextureSwizzleChannelsMake(sw[0], sw[1], sw[2], sw[3]);
}

/* The two serialized forms of a texture description. */
static MTLTextureDescriptor *descriptor_v1(const uint8_t *d) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor new];
    t.textureType = (MTLTextureType)(d[0] & 0xf);
    t.usage = d[1];
    t.pixelFormat = (MTLPixelFormat)(d[2] | d[3] << 8);
    t.width = *(const uint32_t *)(d + 4);
    t.height = *(const uint32_t *)(d + 8);
    t.depth = *(const uint32_t *)(d + 12);
    t.mipmapLevelCount = *(const uint16_t *)(d + 16);
    t.sampleCount = *(const uint16_t *)(d + 18);
    t.arrayLength = *(const uint16_t *)(d + 20);
    descriptor_common(t, d[0], *(const uint16_t *)(d + 22));
    return t;
}

static MTLTextureDescriptor *descriptor_v2(const uint8_t *d) {
    MTLTextureDescriptor *t = [MTLTextureDescriptor new];
    uint32_t usage, w, h, depth;
    uint16_t mips, samples, array, options;
    memcpy(&usage, d + 3, 4), memcpy(&w, d + 7, 4), memcpy(&h, d + 11, 4), memcpy(&depth, d + 15, 4);
    memcpy(&mips, d + 19, 2), memcpy(&samples, d + 21, 2), memcpy(&array, d + 23, 2), memcpy(&options, d + 25, 2);
    t.textureType = (MTLTextureType)(d[0] & 0xf);
    t.pixelFormat = (MTLPixelFormat)(d[1] | d[2] << 8);
    t.usage = usage;
    t.width = w, t.height = h, t.depth = depth;
    t.mipmapLevelCount = mips, t.sampleCount = samples, t.arrayLength = array;
    descriptor_common(t, d[0], options);
    t.swizzle = safe_swizzle(d + 0x23, d, 0x27, "texture");
    if (t.usage & MTLTextureUsageRenderTarget) /* Metal aborts on a swizzled render target */
        t.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
    return t;
}

@implementation HvContext
- (void)resetFailureState { failure = nil; }
- (BOOL)hadLookupFailure { return failure != nil; }
- (NSString *)firstFailureReason { return failure; }
/* As Apple's host does: ref 0 is no function (not a failure), and only an object-list entry of type 6 is one. Any other
   object handed to Metal as a function is read as one by the GPU driver. A compute pipeline still gets the stand-in, as
   Metal's deserializer aborts on a nil compute function. */
- (id)functionWithFunctionRef:(unsigned long long)ref {
    if (!ref) {
        if (standIn && !failure) failure = @"function ref 0 in a compute pipeline";
        return standIn;
    }
    HvObject *o = [replay object:(uint32_t)ref task:task];
    if (!o || !o->object || (o->entry[0] & 0xff) != OBJ_FUNCTION) {
        if (!failure) failure = o && o->object ? [NSString stringWithFormat:@"function %llu is an object of type %u", ref, o->entry[0] & 0xff]
                                               : [NSString stringWithFormat:@"function %llu", ref];
        return standIn;
    }
    return o->object;
}
@end

@implementation HvReplay

- (void)complain:(NSString *)what {
    os_unfair_lock_lock(&surface_lock);
    BOOL seen = [complaints containsObject:what];
    if (!seen) [complaints addObject:what];
    os_unfair_lock_unlock(&surface_lock);
    if (!seen) fprintf(stderr, "hengevm: pvg-metal: %s\n", what.UTF8String);
}

/* A kernel that does nothing. Metal's deserializer aborts the whole app when a compute pipeline's function is nil, which
   happens when this OS cannot load the library macOS sent ("This library format is not supported on this platform", seen on
   iPadOS 17 with macOS 15). The lookup has failed either way, so makeSerialized drops the pipeline: a missing effect, not a
   crash. */
- (id)computeStandIn {
    if (!stand_in) {
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@"#include <metal_stdlib>\nkernel void hv_stand_in() {}\n" options:nil error:&err];
        stand_in = [lib newFunctionWithName:@"hv_stand_in"];
        if (!stand_in) [self complain:[NSString stringWithFormat:@"stand-in kernel: %@", err.localizedDescription]];
    }
    return stand_in;
}

- (id)makeFunction:(uint64_t)at task:(uint32_t)task {
    if (getenv("HV_PVG_FAIL_LIBS")) { /* testing: every library refused, as an OS that cannot load them does */
        [self complain:@"library: refused (HV_PVG_FAIL_LIBS)"];
        return nil;
    }
    struct __attribute__((packed)) { uint64_t off; uint32_t len; uint32_t tag, size; } h;
    if (hv_pvg_lite_task_read(lite, task, at, &h, sizeof h)) return nil;
    if (h.tag != 0xf) { /* Apple's host takes only this record as a function */
        [self complain:[NSString stringWithFormat:@"function record tag %u, not 15", h.tag]];
        return nil;
    }
    NSMutableData *lib = [NSMutableData dataWithLength:h.len];
    if (hv_pvg_lite_task_read(lite, task, h.off, lib.mutableBytes, h.len)) return nil;
    /* iOS 17 refuses macOS's libraries as they are (a macOS 15 build, AIR 2.7): relabelled as iOS 17 ones
       (devices/metallib.c), header and the bitcode's target, it loads them. Stage 1 (the header alone) is not
       tried after the library as sent: iOS 17 loads such a library, but every pipeline made from it then fails
       "Target OS is incompatible", the module still saying macOS (issue 44). The stage that worked is tried first
       from then on. Stage 3 (the version metadata too) only when asked for: HV_PVG_RELABEL=3. HV_PVG_NO_RELABEL:
       never. */
    static int start_stage = -1; /* 0: as sent; 1, 2, 3: relabelled */
    static int no_relabel = -1;
    if (no_relabel < 0) no_relabel = getenv("HV_PVG_NO_RELABEL") != NULL;
    if (start_stage < 0) { /* HV_PVG_RELABEL=N (testing): every library relabelled at stage N from the start */
        const char *f = getenv("HV_PVG_RELABEL");
        start_stage = f && atoi(f) >= 1 && atoi(f) <= 3 ? atoi(f) : 0;
    }
    NSError *err = nil, *first_err = nil;
    id<MTLLibrary> library = nil;
    int last_stage = no_relabel ? 0 : start_stage >= 3 ? 3 : 2, loaded_at = -1;
    for (int stage = no_relabel ? 0 : start_stage; stage <= last_stage && !library; stage = stage ? stage + 1 : 2) {
        NSMutableData *try = lib;
        if (stage) {
            try = [lib mutableCopy];
            const char *why = NULL;
            if (hv_metallib_relabel(try.mutableBytes, try.length, stage, &why) <= 0) continue;
            if (why) [self complain:[NSString stringWithFormat:@"library: relabelled (stage %d) only in part: %s", stage, why]];
        }
        dispatch_data_t data = dispatch_data_create(try.bytes, try.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        err = nil;
        library = [device newLibraryWithData:data error:&err];
        if (library) loaded_at = stage;
        if (!library && !first_err) first_err = err;
        if (library && (stage != start_stage || (stage && first_err == nil && !getenv("HV_PVG_RELABEL_QUIET")))) {
            [self complain:[NSString stringWithFormat:@"library: loaded relabelled for iOS 17 (stage %d; as sent: %@)", stage,
                                                      first_err.localizedDescription ?: @"not tried"]];
            start_stage = stage;
        } else if (!library && stage) {
            [self complain:[NSString stringWithFormat:@"library: relabelled (stage %d): %@", stage, err.localizedDescription]];
        }
    }
    if (!library) {
        [self complain:[NSString stringWithFormat:@"library: %@", (first_err ?: err).localizedDescription]];
        return nil;
    }
    {   /* m4 fork: while tracing, keep each library macOS sends, to read its shaders on a Mac. Also, unless
           HV_SHADER_DUMP=0, the first 48 that had to be relabelled (Documents/shaders, as sent): what an OS that
           refuses them was sent, for relabelling to be checked against on a Mac. */
        static int relabelled_kept = 0;
        const char *tf = getenv("HV_PVG_TRACE_FILE"), *sd = getenv("HV_SHADER_DUMP");
        int keep = sd ? atoi(sd) != 0 : loaded_at > 0 && relabelled_kept < 48;
        if (keep && !sd) relabelled_kept++;
        if (tf && keep) {
            NSString *dir = [[[NSString stringWithUTF8String:tf] stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"shaders"];
            [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
            NSString *name = [NSString stringWithFormat:@"%@-%llx.metallib", library.functionNames.firstObject ?: @"lib", (unsigned long long)at];
            [lib writeToFile:[dir stringByAppendingPathComponent:name] atomically:NO];
        }
    }
    if (library.functionNames.count != 1) { /* Apple's host: "Unexpected function count in library" */
        [self complain:[NSString stringWithFormat:@"library with %lu functions", (unsigned long)library.functionNames.count]];
        return nil;
    }
    return [library newFunctionWithName:library.functionNames.firstObject];
}

/* A pipeline's descriptor from the guest's serialized form, as Apple's host makes it: a failed function lookup or a
   missing vertex, tile or compute function and there is no pipeline. */
- (id)pipelineDescriptor:(uint32_t)tag data:(NSData *)all task:(uint32_t)task {
    const uint32_t *w = all.bytes;
    id<HvMetalSPI> spi = (id)device;
    HvContext *ctx = [HvContext new];
    ctx->replay = self, ctx->task = task;
    if (tag == 0xb) ctx->standIn = [self computeStandIn];
    dispatch_data_t data = dispatch_data_create((const uint8_t *)all.bytes + 16, w[3], NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    id descriptor = tag == 0xe ? [spi newRenderPipelineDescriptorWithSerializedData:data deserializationContext:ctx]
                  : tag == 0x33 ? [spi newTileRenderPipelineDescriptorWithSerializedData:data deserializationContext:ctx]
                                : [spi newComputePipelineDescriptorWithSerializedData:data deserializationContext:ctx];
    if (!descriptor || ctx->failure) {
        [self complain:[NSString stringWithFormat:@"%@ descriptor %u: %@", tag == 0xb ? @"compute" : @"pipeline", tag, ctx->failure]];
        return nil;
    }
    id function = tag == 0xe ? [(MTLRenderPipelineDescriptor *)descriptor vertexFunction]
                : tag == 0x33 ? [(MTLTileRenderPipelineDescriptor *)descriptor tileFunction]
                              : [(MTLComputePipelineDescriptor *)descriptor computeFunction];
    if (!function) {
        [self complain:[NSString stringWithFormat:@"pipeline %u without its %s function", tag, tag == 0xe ? "vertex" : tag == 0x33 ? "tile" : "compute"]];
        return nil;
    }
    return descriptor;
}

/* Saved pipelines. iOS empties its own Metal shader cache between launches, so every boot compiled each of macOS's
   pipelines again (420 to 550 ms apiece on the Duo). They are kept in binary archives instead, in Application Support
   (iOS purges Caches), named for the OS build and GPU: a compiled pipeline is only good for the compiler and GPU that
   made it, and archives from another build are removed rather than loaded.
   Each save writes a new file holding only the pipelines added since the last save, and every file is loaded at start:
   on the Duo, serializing an archive that was loaded from a file wrote only what had been added to it, so one file
   rewritten in place kept losing the earlier boots' pipelines. Past 32 files or the size cap nothing more is added.
   HV_PVG_ARCHIVE=0: none (for A/B); HV_PVG_ARCHIVE=reset: start again. HV_PVG_ARCHIVE_MB: the cap (default 768). */
static unsigned long long archive_cap(void) {
    const char *mb = getenv("HV_PVG_ARCHIVE_MB");
    return (mb && atoi(mb) > 0 ? (unsigned long long)atoi(mb) : 768ull) << 20;
}

- (id<MTLBinaryArchive>)emptyArchive {
    NSError *err = nil;
    id<MTLBinaryArchive> a = [device newBinaryArchiveWithDescriptor:[MTLBinaryArchiveDescriptor new] error:&err];
    if (!a) fprintf(stderr, "hengevm: pvg-metal: saved pipelines unavailable: %s\n", err.localizedDescription.UTF8String ?: "?");
    return a;
}

- (void)openArchive {
    const char *opt = getenv("HV_PVG_ARCHIVE");
    if (opt && !strcmp(opt, "0")) {
        fprintf(stderr, "hengevm: pvg-metal: saved pipelines off (HV_PVG_ARCHIVE=0)\n");
        return;
    }
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *dir = [[fm URLsForDirectory:NSApplicationSupportDirectory inDomains:NSUserDomainMask].firstObject
        URLByAppendingPathComponent:@"Henge/Pipelines" isDirectory:YES];
    NSError *err = nil;
    if (!dir || ![fm createDirectoryAtURL:dir withIntermediateDirectories:YES attributes:nil error:&err]) {
        fprintf(stderr, "hengevm: pvg-metal: saved pipelines: no folder: %s\n", err.localizedDescription.UTF8String ?: "?");
        return;
    }
    [dir setResourceValue:@YES forKey:NSURLIsExcludedFromBackupKey error:nil]; /* rebuilt by any boot: not worth a backup */
    char build[64] = "unknown";
    size_t len = sizeof build;
    sysctlbyname("kern.osversion", build, &len, NULL, 0);
    NSString *gpu = [[device.name componentsSeparatedByCharactersInSet:NSCharacterSet.alphanumericCharacterSet.invertedSet]
        componentsJoinedByString:@"-"];
    archive_dir = dir;
    archive_prefix = [NSString stringWithFormat:@"pipelines-%s-%@-", build, gpu];
    NSMutableArray<id<MTLBinaryArchive>> *loaded = [NSMutableArray new];
    unsigned long long bytes = 0;
    unsigned unreadable = 0;
    NSArray<NSURL *> *files = [[fm contentsOfDirectoryAtURL:dir includingPropertiesForKeys:nil options:0 error:nil]
        sortedArrayUsingComparator:^NSComparisonResult(NSURL *a, NSURL *b) { return [a.lastPathComponent compare:b.lastPathComponent options:NSNumericSearch]; }];
    for (NSURL *u in files) {
        NSString *name = u.lastPathComponent;
        int n = 0;
        BOOL ours = [name hasPrefix:archive_prefix] && [name hasSuffix:@".bin"] &&
                    sscanf(name.UTF8String + archive_prefix.length, "%d.bin", &n) == 1 && !(opt && !strcmp(opt, "reset"));
        if (!ours) { /* another build, an unfinished save, or a reset */
            [fm removeItemAtURL:u error:nil];
            continue;
        }
        MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new];
        d.url = u;
        err = nil;
        id<MTLBinaryArchive> a = [device newBinaryArchiveWithDescriptor:d error:&err];
        if (!a) {
            fprintf(stderr, "hengevm: pvg-metal: saved pipelines: %s unreadable, removed: %s\n", name.UTF8String, err.localizedDescription.UTF8String ?: "?");
            [fm removeItemAtURL:u error:nil];
            unreadable++;
            continue;
        }
        [loaded addObject:a];
        bytes += [[fm attributesOfItemAtPath:u.path error:nil] fileSize];
        if (n >= archive_next) archive_next = n + 1;
    }
    archive = [self emptyArchive];
    if (!archive) return;
    archives = loaded;
    archive_bytes = bytes;
    archive_full = loaded.count >= 32 || bytes > archive_cap();
    fprintf(stderr, "hengevm: pvg-metal: saved pipelines: %lu files, %.1f MB%s%s\n", (unsigned long)loaded.count, bytes / 1048576.0,
            unreadable ? " (some unreadable, removed)" : "", archive_full ? " (full: nothing more is added)" : "");
}

- (id)newState:(uint32_t)tag descriptor:(id)descriptor options:(MTLPipelineOption)options error:(NSError **)err {
    if (tag == 0xe) return [device newRenderPipelineStateWithDescriptor:descriptor options:options reflection:nil error:err];
    if (tag == 0x33) return [device newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:nil error:err];
    return [device newComputePipelineStateWithDescriptor:descriptor options:options reflection:nil error:err];
}

/* A render (0xe), tile (0x33) or compute (0xb) pipeline. Looked up in the saved archives first; on a miss it is
   compiled into the archive being filled and then made from it, so the next boot finds it. A render pipeline with no
   fragment function (depth only, or rasterization off) is made but not saved: Metal refuses to add one ("expecting
   'fragment' stage"). */
- (id)pipelineState:(uint32_t)tag descriptor:(id)descriptor error:(NSError **)err {
    double t0 = now_seconds();
    if (archive) {
        [descriptor setBinaryArchives:[archives arrayByAddingObject:archive]];
        id state = [self newState:tag descriptor:descriptor options:MTLPipelineOptionFailOnBinaryArchiveMiss error:nil];
        if (state) {
            pipes_hit++;
            hit_ms += (now_seconds() - t0) * 1e3;
            return state;
        }
        if (tag == 0xe && ![(MTLRenderPipelineDescriptor *)descriptor fragmentFunction]) {
            pipes_unsaveable++;
        } else if (!archive_full) {
            NSError *e = nil;
            BOOL added = tag == 0xe    ? [archive addRenderPipelineFunctionsWithDescriptor:descriptor error:&e]
                         : tag == 0x33 ? [archive addTileRenderPipelineFunctionsWithDescriptor:descriptor error:&e]
                                       : [archive addComputePipelineFunctionsWithDescriptor:descriptor error:&e];
            if (added) {
                archive_dirty = YES;
                pipes_unsaved++;
                [self scheduleArchiveSave];
            } else {
                pipes_unsaveable++;
                [self complain:[NSString stringWithFormat:@"saved pipelines: pipeline %u not added: %@", tag, e.localizedDescription]];
            }
        }
    }
    id state = [self newState:tag descriptor:descriptor options:MTLPipelineOptionNone error:err];
    if (state) {
        pipes_compiled++;
        compile_ms += (now_seconds() - t0) * 1e3;
        if (pipes_compiled == 1 || pipes_compiled % 100 == 0)
            fprintf(stderr, "hengevm: pvg-metal: pipelines: %llu compiled (%.0f ms each), %llu from the saved archives (%.1f ms each), %llu not saveable\n",
                    pipes_compiled, compile_ms / pipes_compiled, pipes_hit, pipes_hit ? hit_ms / pipes_hit : 0.0, pipes_unsaveable);
    }
    return state;
}

/* Written once compiling has been quiet for a few seconds (a boot or an app launch compiles in bursts), or after 400
   new ones in a long burst, and when the Mac stops or is suspended. On the worker queue, as the archive is added to
   there. */
- (void)scheduleArchiveSave {
    if (pipes_unsaved >= 400) {
        [self saveArchive];
        return;
    }
    uint32_t seq = ++archive_save_seq;
    HvReplay *__weak weak = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * (int64_t)NSEC_PER_SEC), worker, ^{
        HvReplay *r = weak;
        if (r && r->archive_save_seq == seq && !atomic_load(&r->stopping)) [r saveArchive];
    });
}

/* The archive being filled goes to a new file of its own, then joins the saved ones and an empty one takes its place. */
- (void)saveArchive {
    if (!archive || !archive_dirty) return;
    double t0 = now_seconds();
    NSFileManager *fm = NSFileManager.defaultManager;
    NSURL *to = [archive_dir URLByAppendingPathComponent:[NSString stringWithFormat:@"%@%d.bin", archive_prefix, archive_next]];
    NSURL *tmp = [to URLByAppendingPathExtension:@"new"];
    [fm removeItemAtURL:tmp error:nil];
    NSError *err = nil;
    if (![archive serializeToURL:tmp error:&err] || rename(tmp.fileSystemRepresentation, to.fileSystemRepresentation) != 0) {
        [self complain:[NSString stringWithFormat:@"saved pipelines: not written: %@", err ? err.localizedDescription : @(strerror(errno))]];
        [fm removeItemAtURL:tmp error:nil];
        return;
    }
    id<MTLBinaryArchive> next = [self emptyArchive];
    if (!next) return; /* keeps filling the same one, and a later save writes it again in full under a new number */
    unsigned long long bytes = [[fm attributesOfItemAtPath:to.path error:nil] fileSize];
    archive_next++;
    archive_bytes += bytes;
    archives = [archives arrayByAddingObject:archive];
    archive = next;
    archive_dirty = NO;
    if (archives.count >= 32 || archive_bytes > archive_cap()) archive_full = YES;
    fprintf(stderr, "hengevm: pvg-metal: saved pipelines: %llu added in file %d (%.1f MB, %.1f MB in %lu files) in %.0f ms%s; this session %llu from the "
                    "archives (%.1f ms each), %llu compiled (%.0f ms each), %llu not saveable\n",
            pipes_unsaved, archive_next - 1, bytes / 1048576.0, archive_bytes / 1048576.0, (unsigned long)archives.count,
            (now_seconds() - t0) * 1e3, archive_full ? " (now full)" : "", pipes_hit, pipes_hit ? hit_ms / pipes_hit : 0.0,
            pipes_compiled, pipes_compiled ? compile_ms / pipes_compiled : 0.0, pipes_unsaveable);
    pipes_unsaved = 0;
}

- (id)makeSerialized:(uint64_t)at length:(uint32_t)size task:(uint32_t)task {
    NSMutableData *all = [NSMutableData dataWithLength:size];
    if (hv_pvg_lite_task_read(lite, task, at, all.mutableBytes, size)) return nil;
    const uint32_t *w = all.bytes;
    uint32_t tag = w[0];
    if ((tag == 0xe || tag == 0x33 || tag == 0xb) && (size < 16 || w[3] > size - 16)) { /* Apple's host checks this too */
        [self complain:[NSString stringWithFormat:@"pipeline %u: %u bytes of data in a %u-byte record", tag, size >= 16 ? w[3] : 0, size]];
        return nil;
    }
    if (tag == 0xe || tag == 0x33) { /* render or tile pipeline: {tag, size, ref, length, data} */
        id descriptor = [self pipelineDescriptor:tag data:all task:task];
        if (!descriptor) return nil;
        NSError *err = nil;
        id state = [self pipelineState:tag descriptor:descriptor error:&err];
        if (!state) [self complain:[NSString stringWithFormat:@"pipeline %u: %@", tag, err.localizedDescription]];
        if (tag == 0xe && getenv("HV_SHADER_DUMP") && atoi(getenv("HV_SHADER_DUMP"))) { /* m4 fork: blend state as this iOS read it */
            MTLRenderPipelineDescriptor *rp = descriptor;
            for (int i = 0; i < 4; i++) {
                MTLRenderPipelineColorAttachmentDescriptor *c = rp.colorAttachments[i];
                if (c.pixelFormat == MTLPixelFormatInvalid) continue;
                fprintf(stderr, "hvpipe: %s c%d fmt %lu blend %d rgb %lu*src %lu %lu*dst alpha %lu*src %lu %lu*dst mask %lx\n",
                        rp.fragmentFunction.name.UTF8String ?: "?", i, (unsigned long)c.pixelFormat, (int)c.blendingEnabled,
                        (unsigned long)c.sourceRGBBlendFactor, (unsigned long)c.rgbBlendOperation, (unsigned long)c.destinationRGBBlendFactor,
                        (unsigned long)c.sourceAlphaBlendFactor, (unsigned long)c.alphaBlendOperation, (unsigned long)c.destinationAlphaBlendFactor,
                        (unsigned long)c.writeMask);
            }
        }
        if (state && tag == 0xe && getenv("HV_PVG_TRACE_FILE")) {
            MTLRenderPipelineDescriptor *rp = descriptor;
            objc_setAssociatedObject(state, "hvname", [NSString stringWithFormat:@"%@ / %@ -> fmt %lu blend %d", rp.vertexFunction.name, rp.fragmentFunction.name, (unsigned long)rp.colorAttachments[0].pixelFormat, (int)rp.colorAttachments[0].blendingEnabled], OBJC_ASSOCIATION_RETAIN);
        }
        return state;
    }
    if (tag == 0xb) { /* compute pipeline: {tag, size, ref, length, data} */
        id descriptor = [self pipelineDescriptor:tag data:all task:task];
        if (!descriptor) return nil;
        NSError *err = nil;
        id state = [self pipelineState:tag descriptor:descriptor error:&err];
        if (!state) [self complain:[NSString stringWithFormat:@"compute pipeline: %@", err.localizedDescription]];
        else objc_setAssociatedObject(state, "hvname", [NSString stringWithFormat:@"compute %@", [[descriptor computeFunction] name]], OBJC_ASSOCIATION_RETAIN);
        return state;
    }
    if (tag == 3) { /* sampler: {tag, size, ref, bits, lod min, lod max, ...} */
        uint64_t bits;
        memcpy(&bits, w + 3, 8);
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        d.minFilter = (MTLSamplerMinMagFilter)(bits & 3);
        d.magFilter = (MTLSamplerMinMagFilter)((bits >> 2) & 3);
        d.lodAverage = (bits >> 4) & 1;
        d.compareFunction = (MTLCompareFunction)((bits >> 5) & 7);
        d.sAddressMode = (MTLSamplerAddressMode)((bits >> 8) & 15);
        d.tAddressMode = (MTLSamplerAddressMode)((bits >> 12) & 15);
        d.rAddressMode = (MTLSamplerAddressMode)((bits >> 16) & 15);
        d.borderColor = (MTLSamplerBorderColor)((bits >> 20) & 15);
        d.mipFilter = (MTLSamplerMipFilter)((bits >> 24) & 3);
        NSUInteger aniso = (bits >> 26) & 31;
        d.maxAnisotropy = aniso ? aniso : 1;
        d.normalizedCoordinates = (bits >> 31) & 1;
        d.supportArgumentBuffers = (bits >> 32) & 1;
        float lod[2];
        memcpy(lod, w + 5, 8);
        d.lodMinClamp = lod[0], d.lodMaxClamp = lod[1];
        id s = [device newSamplerStateWithDescriptor:d];
        if (!s) [self complain:@"sampler failed"];
        return s;
    }
    if (tag == 0xd) return [device newFence];
    if (tag == 4) { /* depth and stencil: {tag, size, ref, flags, front {ops, read, write}, back {...}} */
        MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
        uint32_t f = w[3];
        d.depthCompareFunction = (MTLCompareFunction)(f & 7);
        d.depthWriteEnabled = (f >> 3) & 1;
        for (int side = 0; side < 2; side++) {
            if (!((f >> (4 + side)) & 1)) continue;
            const uint32_t *t = w + 4 + side * 3;
            MTLStencilDescriptor *sd = [MTLStencilDescriptor new];
            sd.stencilCompareFunction = (MTLCompareFunction)(t[0] & 7);
            sd.stencilFailureOperation = (MTLStencilOperation)((t[0] >> 3) & 7);
            sd.depthFailureOperation = (MTLStencilOperation)((t[0] >> 6) & 7);
            sd.depthStencilPassOperation = (MTLStencilOperation)((t[0] >> 9) & 7);
            sd.readMask = t[1], sd.writeMask = t[2];
            if (side == 0) d.frontFaceStencil = sd;
            else d.backFaceStencil = sd;
        }
        return [device newDepthStencilStateWithDescriptor:d];
    }
    [self complain:[NSString stringWithFormat:@"serialized object tag %u", tag]];
    return nil;
}

/* A heap: {guest page, length, flags}. As on Apple's host its memory is the GPU's
   own, filled from the guest's pages when the guest says those changed. */
- (void)makeHeap:(HvObject *)o at:(uint64_t)at task:(uint32_t)task {
    struct __attribute__((packed)) { uint32_t vpage; uint64_t length; uint8_t flags; } h;
    if (hv_pvg_lite_task_read(lite, task, at, &h, sizeof h)) return;
    MTLHeapDescriptor *d = [MTLHeapDescriptor new];
    d.size = (NSUInteger)h.length;
    d.type = MTLHeapTypePlacement;
    d.storageMode = MTLStorageModePrivate;
    d.hazardTrackingMode = h.flags & 2 ? MTLHazardTrackingModeTracked : MTLHazardTrackingModeDefault;
    id<MTLHeap> heap = [device newHeapWithDescriptor:d];
    if (!heap && d.hazardTrackingMode == MTLHazardTrackingModeTracked) { /* not every GPU tracks placement heaps */
        d.hazardTrackingMode = MTLHazardTrackingModeDefault;
        heap = [device newHeapWithDescriptor:d];
        [self complain:@"placement heaps here cannot be tracked"];
    }
    if (!heap) { [self complain:[NSString stringWithFormat:@"heap of %llu bytes failed", h.length]]; return; }
    o->object = heap;
    o->heap_whole = [heap newBufferWithLength:(NSUInteger)h.length options:MTLResourceStorageModePrivate offset:0];
    o->length = (h.length + 0x3fff) & ~0x3fffull;
    o->vpage = h.vpage;
    o->guest_backed = YES;
    heap_bytes += h.length;
    if (getenv("HV_PVG_HEAP_LOG")) fprintf(stderr, "hengevm: pvg-metal: heap %llu KB at page %u, flags %x, now %llu MB of heaps\n", h.length >> 10, h.vpage, h.flags, heap_bytes >> 20);
}

/* A buffer in a heap: {heap, offset, length}. */
- (void)makeHeapBuffer:(HvObject *)o at:(uint64_t)at task:(uint32_t)task {
    struct __attribute__((packed)) { uint32_t heap; uint64_t offset, length; } h;
    if (hv_pvg_lite_task_read(lite, task, at, &h, sizeof h)) return;
    HvObject *parent = [self object:h.heap task:task];
    id<MTLHeap> heap = parent ? parent->object : nil;
    o->parent = parent;
    o->object = [heap newBufferWithLength:(NSUInteger)h.length options:MTLResourceStorageModePrivate offset:(NSUInteger)h.offset];
    if (!o->object) {
        [self complain:[NSString stringWithFormat:@"heap buffer: %llu bytes at %llu of ref %u failed", h.length, h.offset, h.heap]];
        o->object = [device newBufferWithLength:(NSUInteger)h.length options:MTLResourceStorageModePrivate];
    }
}

- (void)makeBuffer:(HvObject *)o at:(uint64_t)at task:(uint32_t)task {
    struct __attribute__((packed)) { uint64_t length; uint32_t vpage; uint32_t flags; } h;
    if (hv_pvg_lite_task_read(lite, task, at, &h, sizeof h)) return;
    o->length = (h.length + 0x3fff) & ~0x3fffull;
    o->vpage = h.vpage;
    if (!map_pages(self, task, o)) return;
    o->plain_buffer = YES;
    o->object = buffer_over_mapping(self, o);
    if (!o->object) [self complain:@"buffer failed"];
}

- (void)makeTexture:(HvObject *)o at:(uint64_t)at size:(uint32_t)size task:(uint32_t)task {
    NSMutableData *all = [NSMutableData dataWithLength:size];
    if (hv_pvg_lite_task_read(lite, task, at, all.mutableBytes, size)) return;
    const uint8_t *d = all.bytes;
    /* {length, page}, a layout table, {tag, size, ref}, the description. */
    memcpy(&o->length, d, 8);
    memcpy(&o->vpage, d + 8, 4);
    const uint8_t *layout = d + 12;
    o->tex_mips = *(const uint16_t *)layout & 0x3fff;
    o->tex_slices = *(const uint16_t *)(layout + 2);
    memcpy(&o->tex_base, layout + 4, 8);
    memcpy(&o->tex_stride, layout + 12, 8);
    o->tex_block_h = layout[0x15];
    uint32_t table = o->tex_mips * 36;
    if (12 + 0x18 + table + 12 > size) { [self complain:@"texture entry too small"]; return; }
    o->tex_layout = malloc(table);
    memcpy(o->tex_layout, layout + 0x18, table);
    const uint8_t *rec = layout + 0x18 + table;
    uint32_t tag = *(const uint32_t *)rec;
    MTLTextureDescriptor *t = (tag == 0x34 || tag == 0x39) ? descriptor_v2(rec + 12) : descriptor_v1(rec + 12);
    t.storageMode = MTLStorageModePrivate;
    t.usage |= MTLTextureUsageShaderRead;
    o->object = [device newTextureWithDescriptor:t];
    o->guest_backed = YES;
    if (!o->object) [self complain:[NSString stringWithFormat:@"texture format %lu %lux%lu failed", (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height]];
}

/* A texture over a buffer: {tag 9, size, ref, buffer ref, offset, bytes per row, description}. */
- (void)makeLinearTexture:(HvObject *)o at:(uint64_t)at size:(uint32_t)size task:(uint32_t)task {
    struct __attribute__((packed)) { uint32_t tag, size, ref, buffer; uint64_t offset, row; uint8_t d[64]; } h;
    memset(&h, 0, sizeof h);
    if (hv_pvg_lite_task_read(lite, task, at, &h, MIN(size, (uint32_t)sizeof h))) return;
    if (h.tag == 0x34 || h.tag == 0x14 || h.tag == 1) { /* no guest memory at all: {tag, size, ref, description} */
        const uint8_t *desc = (const uint8_t *)&h.buffer;
        MTLTextureDescriptor *t = h.tag == 0x34 ? descriptor_v2(desc) : descriptor_v1(desc);
        t.storageMode = MTLStorageModePrivate;
        o->object = [device newTextureWithDescriptor:t];
        if (!o->object) [self complain:[NSString stringWithFormat:@"texture format %lu %lux%lu samples %lu failed", (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.sampleCount]];
        return;
    }
    if (h.tag == 0x15 || h.tag == 0x38) { /* in a heap: {tag, size, ref, heap, description, offset after 0x24 or 0x2c} */
        const uint8_t *desc = (const uint8_t *)&h.offset;
        uint64_t offset;
        memcpy(&offset, desc + (h.tag == 0x38 ? 0x2c : 0x24), 8);
        HvObject *parent = [self object:h.buffer task:task];
        id<MTLHeap> heap = parent ? parent->object : nil;
        MTLTextureDescriptor *t = h.tag == 0x38 ? descriptor_v2(desc) : descriptor_v1(desc);
        t.resourceOptions = heap ? heap.resourceOptions : MTLResourceStorageModePrivate;
        o->parent = parent;
        o->object = [heap newTextureWithDescriptor:t offset:(NSUInteger)offset];
        if (!o->object) {
            [self complain:[NSString stringWithFormat:@"heap texture format %lu %lux%lu at %llu of ref %u failed", (unsigned long)t.pixelFormat, (unsigned long)t.width, (unsigned long)t.height, offset, h.buffer]];
            t.storageMode = MTLStorageModePrivate;
            o->object = [device newTextureWithDescriptor:t];
        }
        return;
    }
    if (h.tag == 7 || h.tag == 8 || h.tag == 0x1b) { /* a view: {tag, size, ref, parent, format u16, type u16, levels, slices, swizzle} */
        struct __attribute__((packed)) { uint16_t format, type; uint64_t levels[2], slices[2]; uint8_t swizzle[4]; } v;
        memcpy(&v, &h.offset, sizeof v);
        HvObject *parent = [self object:h.buffer task:task];
        id<MTLTexture> from = parent ? parent->object : nil;
        if (!from) { [self complain:[NSString stringWithFormat:@"view of nothing (tag %u, ref %u)", h.tag, h.buffer]]; return; }
        o->parent = parent;
        o->surface = parent->surface;
        NSRange levels = NSMakeRange((NSUInteger)v.levels[0], (NSUInteger)v.levels[1]), slices = NSMakeRange((NSUInteger)v.slices[0], (NSUInteger)v.slices[1]);
        if (h.tag == 7) o->object = [from newTextureViewWithPixelFormat:(MTLPixelFormat)v.format];
        else if (h.tag == 8) o->object = [from newTextureViewWithPixelFormat:(MTLPixelFormat)v.format textureType:(MTLTextureType)v.type levels:levels slices:slices];
        else o->object = [from newTextureViewWithPixelFormat:(MTLPixelFormat)v.format textureType:(MTLTextureType)v.type levels:levels slices:slices
                                                     swizzle:safe_swizzle(v.swizzle, (const uint8_t *)&v, sizeof v, "view")];
        if (!o->object) [self complain:[NSString stringWithFormat:@"view tag %u of format %lu as %u failed", h.tag, (unsigned long)from.pixelFormat, v.format]];
        return;
    }
    if (h.tag != 9 && h.tag != 0x37) {
        uint32_t w[24] = {0};
        hv_pvg_lite_task_read(lite, task, at, w, sizeof w);
        NSMutableString *m = [NSMutableString stringWithFormat:@"serialized texture tag %u:", h.tag];
        for (int i = 0; i < 24; i++) [m appendFormat:@" %08x", w[i]];
        [self complain:m];
        return;
    }
    HvObject *b = [self object:h.buffer task:task];
    id<MTLBuffer> buffer = b ? b->object : nil;
    if (!buffer || ![buffer conformsToProtocol:@protocol(MTLBuffer)]) { [self complain:@"linear texture without a buffer"]; return; }
    MTLTextureDescriptor *t = h.tag == 0x37 ? descriptor_v2(h.d) : descriptor_v1(h.d);
    t.resourceOptions = buffer.resourceOptions;
    set_framebuffer_only(t, NO);
    t.usage |= MTLTextureUsageShaderRead;
    o->parent = b;
    o->follows = b, o->follows_generation = b->generation;
    if (linear_texture_fits(device, t, h.offset, h.row, buffer.length)) o->object = [buffer newTextureWithDescriptor:t offset:h.offset bytesPerRow:h.row];
    /* The guest's rows hold the texture and fit the buffer: it is only this host's row alignment that refuses them
       (see linear_rows_aligned). A private texture of the texture's own, and the guest's rows blitted in before the
       GPU first reads it and back out when the guest asks for what it drew, so its bytes stay the guest's. */
    else if (b && b->vpage && b->length && linear_rows_whole(t, h.offset, h.row, buffer.length) && t.sampleCount <= 1 &&
             t.mipmapLevelCount <= 1 && t.textureType == MTLTextureType2D && t.depth <= 1) {
        MTLTextureDescriptor *m = [t copy];
        m.storageMode = MTLStorageModePrivate;
        o->object = [device newTextureWithDescriptor:m];
        if (o->object) {
            uint32_t tw = (uint32_t)m.width, th = (uint32_t)m.height, one = 1;
            uint64_t off = h.offset, row = h.row;
            o->tex_mips = 1, o->tex_slices = 1, o->tex_base = 0, o->tex_stride = 0, o->tex_block_h = 0;
            o->tex_layout = calloc(1, 36);
            memcpy(o->tex_layout, &off, 8);                     /* first row in the buffer */
            memcpy(o->tex_layout + 0x10, &row, 8);              /* the guest's row stride */
            memcpy(o->tex_layout + 0x18, &tw, 4);
            memcpy(o->tex_layout + 0x1c, &th, 4);
            memcpy(o->tex_layout + 0x20, &one, 4);              /* one image */
            o->vpage = b->vpage, o->length = b->length; /* its bytes are that buffer's guest memory */
            /* The rows are read from the buffer's own bytes, the way a surface's are (rows_from), so a copy can be
               read again without knowing the task -- and it joins the set exec keeps current. Another task writing
               that memory does not set this object's guest-wrote bit, so without that the copy would stay at what it
               first read: an empty first read is a symbol or an icon that never appears, a stale one a purple region
               where what drew there never arrived. */
            o->rows_from = buffer;
            [copied addObject:o];
            o->guest_backed = YES;                      /* so page:toGuest: moves them and synchronize asks for them */
            o->host_valid = NO;                         /* read the guest's copy before the GPU's first use */
            o->copied_rows = YES;                       /* and give them back as soon as the GPU writes them */
            o->rows_written = guest_writes;
            static int told;
            if (told++ < 8)
                fprintf(stderr, "hengevm: pvg-metal: linear texture format %lu row %llu: rows on the guest's alignment, so a private copy\n",
                        (unsigned long)t.pixelFormat, (unsigned long long)h.row);
        }
    }
    if (!o->object) [self complain:[NSString stringWithFormat:@"linear texture format %lu row %llu failed: %llu bytes at %llu, rows of %llu",
                                       (unsigned long)t.pixelFormat, h.row, (unsigned long long)buffer.length, (unsigned long long)h.offset, h.row]];
}

/* A multi-plane surface as a real IOSurface, laid out as the guest laid it out.
   Planes are in the descriptor from +0x80, 0x80 apart: offset +8, size +0x18,
   width +0x20, height +0x28, row +0x30, bytes per element +0x38. */
/* compact: macOS 14's description, 0x40 bytes of header then 0x40 a plane: offset +0x0c, size +0x10, width and height
   << 8 at +0x14 and +0x18, row +0x1c, bytes per element +0x20 (x420 3840x2160: luma at 0x200, 8000-byte rows, 2 bytes;
   chroma at 0x1194400, 1920x1080, 4 bytes). The plane count is the u32 at +0x24. */
static void read_plane(const uint8_t *desc, BOOL compact, uint32_t i, uint64_t *o_off, uint64_t *o_size, uint64_t *o_w, uint64_t *o_h,
                       uint64_t *o_row, uint16_t *o_bpe) {
    const uint8_t *pl = desc + 0x80 + i * 0x80;
    uint64_t off, size, w, h, row;
    uint16_t bpe;
    if (compact) {
        const uint8_t *cp = desc + 0x40 + i * 0x40;
        uint32_t v[6], base;
        memcpy(v, cp + 0x0c, sizeof v); /* offset, size, width << 8, height << 8, row, bytes per element */
        off = v[0], size = v[1], w = v[2] >> 8, h = v[3] >> 8, row = v[4], bpe = (uint16_t)v[5];
        /* +0x08: where the plane's first visible pixel is. A video decoder's buffers carry extended pixels
           around the picture (Sonoma's 10-bit HEVC: 96 columns and 71 rows before it), and the guest's
           GPU reads the plane from there; from the allocation's start, every converted frame came out
           moved right and down with a green band at the top and left (the menu bar and left strip). */
        memcpy(&base, cp + 0x08, 4);
        if (base > off && base - off < size) size -= base - off, off = base;
    } else
    memcpy(&off, pl + 8, 8), memcpy(&size, pl + 0x18, 8), memcpy(&w, pl + 0x20, 8), memcpy(&h, pl + 0x28, 8), memcpy(&row, pl + 0x30, 8), memcpy(&bpe, pl + 0x38, 2);
    *o_off = off, *o_size = size, *o_w = w, *o_h = h, *o_row = row, *o_bpe = bpe;
}

static uint32_t plane_count(const uint8_t *desc, BOOL compact) {
    uint32_t planes = desc[0x3e];
    if (compact) memcpy(&planes, desc + 0x24, 4);
    return planes;
}

/* Where each plane is in the guest's memory, without making anything. */
static void plane_layout(HvObject *to, const uint8_t *desc, BOOL compact) {
    uint32_t planes = plane_count(desc, compact);
    for (uint32_t i = 0; i < planes && i < 4; i++) {
        uint64_t off, size, w, h, row;
        uint16_t bpe;
        read_plane(desc, compact, i, &off, &size, &w, &h, &row, &bpe);
        to->plane_from[i] = off, to->plane_row[i] = row, to->plane_h[i] = h;
    }
    to->plane_count = MIN(planes, 4u);
}

static IOSurfaceRef make_iosurface(HvObject *to, const uint8_t *desc, uint64_t alloc, BOOL compact) {
    uint32_t fourcc, planes = plane_count(desc, compact);
    uint64_t width, height;
    memcpy(&fourcc, desc + 4, 4), memcpy(&width, desc + 0x20, 8), memcpy(&height, desc + 0x28, 8);
    if (compact) {
        uint32_t w32, h32;
        memcpy(&w32, desc + 0x14, 4), memcpy(&h32, desc + 0x18, 4);
        width = w32 >> 8, height = h32 >> 8;
    }
    NSMutableArray *info = [NSMutableArray new], *plain = [NSMutableArray new];
    uint64_t at = 0;
    for (uint32_t i = 0; i < planes && i < 4; i++) {
        uint64_t off, size, w, h, row;
        uint16_t bpe;
        read_plane(desc, compact, i, &off, &size, &w, &h, &row, &bpe);
        [info addObject:@{(__bridge id)kIOSurfacePlaneWidth: @(w), (__bridge id)kIOSurfacePlaneHeight: @(h), (__bridge id)kIOSurfacePlaneBytesPerRow: @(row),
                          (__bridge id)kIOSurfacePlaneOffset: @(off), (__bridge id)kIOSurfacePlaneSize: @(size), (__bridge id)kIOSurfacePlaneBytesPerElement: @(bpe),
                          (__bridge id)kIOSurfacePlaneElementWidth: @1, (__bridge id)kIOSurfacePlaneElementHeight: @1}];
        [plain addObject:@{(__bridge id)kIOSurfacePlaneWidth: @(w), (__bridge id)kIOSurfacePlaneHeight: @(h), (__bridge id)kIOSurfacePlaneBytesPerRow: @(row),
                           (__bridge id)kIOSurfacePlaneOffset: @(at), (__bridge id)kIOSurfacePlaneSize: @(row * h), (__bridge id)kIOSurfacePlaneBytesPerElement: @(bpe),
                           (__bridge id)kIOSurfacePlaneElementWidth: @1, (__bridge id)kIOSurfacePlaneElementHeight: @1}];
        to->plane_from[i] = off, to->plane_row[i] = row, to->plane_h[i] = h;
        at += row * h;
    }
    NSDictionary *props = @{(__bridge id)kIOSurfaceWidth: @(width), (__bridge id)kIOSurfaceHeight: @(height), (__bridge id)kIOSurfacePixelFormat: @(fourcc),
                            (__bridge id)kIOSurfaceAllocSize: @(alloc), (__bridge id)kIOSurfacePlaneInfo: info};
    IOSurfaceRef made = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!made) {
        /* Video formats can refuse the guest's padding: request packed planes instead. */
        NSDictionary *plain_props = @{(__bridge id)kIOSurfaceWidth: @(width), (__bridge id)kIOSurfaceHeight: @(height), (__bridge id)kIOSurfacePixelFormat: @(fourcc), (__bridge id)kIOSurfacePlaneInfo: plain};
        made = IOSurfaceCreate((__bridge CFDictionaryRef)plain_props);
    }
    if (made) {
        to->plane_count = planes;
        static int logged;
        if (planes >= 2 && logged++ < 4)
            for (uint32_t i = 0; i < planes && i < IOSurfaceGetPlaneCount(made) && i < 4; i++)
                fprintf(stderr, "hengevm: video plane %u guest off %llu row %llu h %llu; host row %zu h %zu\n",
                        i, (unsigned long long)to->plane_from[i], (unsigned long long)to->plane_row[i],
                        (unsigned long long)to->plane_h[i], IOSurfaceGetBytesPerRowOfPlane(made, i),
                        IOSurfaceGetHeightOfPlane(made, i));
    }
    return made;
}

/* The same, over a range of any size: at most ~65536 samples, so even a 60 MB surface costs a fraction of a
   millisecond. Coarser than every 64th byte for a big one, which is what a redrawn picture changes. */
static uint64_t hash_sample(const uint8_t *from, uint64_t len, uint64_t step) {
    uint64_t hash = 0xcbf29ce484222325ull;
    if (step < 8) step = 8;
    for (uint64_t i = 0; i + 8 <= len; i += step) {
        uint64_t v;
        memcpy(&v, from + i, 8);
        hash = (hash ^ v) * 0x100000001b3ull;
    }
    return hash;
}

/* A range's change check: at least every 64th byte (what the check did before), and at most 2048 samples, so
   a multi-plane surface's host IOSurface copy (sync_iosurface, at most twenty times a second while the
   GPU uses it, page_check_due) costs a few cache lines a plane rather than every one: the 4K surface
   15's 17.7 MB chroma plane goes from 276,000 samples to 2,048 (its 8.8 MB luma plane from 138,000
   to 2,048), a 1.5 MB wallpaper tile from 24,000 to 4,096 and a 768 KB tile from 12,000 to 4,096;
   all of them from about 1.8M samples every 50 ms to 330,000. A redrawn picture changes whole rows
   and pages, which a sample per 8 KB at most still catches, as every 64th byte did. */
static uint64_t hash_range(const uint8_t *from, uint64_t len) {
    uint64_t step = len / 2048;
    if (step < 64) step = 64;
    return hash_sample(from, len, step);
}

static uint64_t guest_hash(HvObject *s) { return hash_range(s->mapped + s->first, s->alloc); }

/* Plane i of a multi-plane surface in the guest's memory, or 0 bytes if its layout does not fit the allocation. */
static uint64_t plane_bytes(HvObject *s, uint32_t i) {
    uint64_t row = s->plane_row[i], off = s->plane_from[i];
    if (!row || off > s->alloc || s->plane_h[i] > (s->alloc - off) / row) return 0;
    return row * s->plane_h[i];
}

/* HV_PVG_GPU_SYNC (on): a changed plane of a multi-plane surface is copied into its host IOSurface by the GPU,
   from a linear texture over the guest's own bytes, instead of by the CPU. The formats that need this at all --
   542 RGB8_444_2P on the wallpaper's 444f tiles, 540 RGB8_420_2P on the 420f ones, 503 YCBCR8_444_2P on the 4K
   surface -- are the ones Metal will not let sit on a guest buffer (they exist only over an IOSurface), so the
   copy stays; what changes is who does it. The plane's rows go from the guest's pages to the host surface's same
   plane, an R8 or RG8 view on each side, which is a blit the GPU overlaps with the frames after it rather than a
   memcpy of every frame on the worker thread that also encodes the draws (the 4K surface is 16.6 MB a frame, and
   the copy runs up to twenty times a second). Where either side cannot be a view -- rows off this host's
   alignment, a plane wider than the guest's rows -- the CPU copies that plane as before. */
static int gpu_sync_on(void) {
    static _Atomic int on = -1;
    int v = atomic_load(&on);
    if (v < 0) {
        const char *e = getenv("HV_PVG_GPU_SYNC");
        v = !e || !*e || strcmp(e, "0") != 0;
        atomic_store(&on, v);
    }
    return v;
}

/* One plane of `s` into its host IOSurface, by the GPU: 1 when the blit was encoded (the pixels are in the host
   plane by the time this command buffer's draws read them), 0 when the caller must copy it on the CPU. The two
   views are the plane's own format -- 1 byte a pixel for luma (plane 0), 2 for the CbCr/GB plane -- taken from the
   host surface's plane geometry, which make_iosurface built from the guest's descriptor. */
static int blit_plane(id<MTLDevice> device, HvObject *s, uint32_t i, id<MTLCommandBuffer> cb,
                      id<MTLBlitCommandEncoder> *blit) {
    id<MTLBuffer> pages = (id<MTLBuffer>)s->object;
    if (!gpu_sync_on() || !device || !s->iosurface || !pages || !cb || !blit || i >= 2) return 0;
    size_t w = IOSurfaceGetWidthOfPlane(s->iosurface, i);
    size_t h = IOSurfaceGetHeightOfPlane(s->iosurface, i);
    size_t bpe = IOSurfaceGetBytesPerElementOfPlane(s->iosurface, i);
    MTLPixelFormat fmt = bpe == 1   ? MTLPixelFormatR8Unorm
                         : bpe == 2 ? MTLPixelFormatRG8Unorm
                         : bpe == 4 ? MTLPixelFormatRGBA8Unorm
                                    : MTLPixelFormatInvalid;
    if (fmt == MTLPixelFormatInvalid || !w || !h) return 0;
    uint64_t off = s->first + s->plane_from[i], row = s->plane_row[i];
    if (row < w * bpe || s->plane_h[i] < h || off > pages.length) return 0;
    if (row * h > pages.length - off) return 0;
    MTLTextureDescriptor *src = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    src.storageMode = MTLStorageModeShared;
    src.usage = MTLTextureUsageShaderRead;
    if (!linear_texture_fits(device, src, off, row, pages.length)) return 0;
    id<MTLTexture> from = [pages newTextureWithDescriptor:src offset:off bytesPerRow:row];
    if (!from) return 0;
    MTLTextureDescriptor *dst = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
    dst.storageMode = MTLStorageModeShared;
    dst.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> to = [device newTextureWithDescriptor:dst iosurface:s->iosurface plane:i];
    if (!to) return 0;
    if (!*blit) *blit = [cb blitCommandEncoder];
    [*blit copyFromTexture:from
               sourceSlice:0
               sourceLevel:0
              sourceOrigin:MTLOriginMake(0, 0, 0)
                sourceSize:MTLSizeMake(w, h, 1)
                 toTexture:to
          destinationSlice:0
          destinationLevel:0
         destinationOrigin:MTLOriginMake(0, 0, 0)];
    static int told;
    if (told++ < 4)
        fprintf(stderr, "hengevm: pvg-metal: plane %u of a %zux%zu host surface by the GPU (%zu bytes a row)\n", i, w, h, (size_t)row);
    return 1;
}

/* Guest pixels into its IOSurface, when they changed. `cb` and `blit` are the exec's, where a plane can go over by
   the GPU (blit_plane); newIOSurface has none of its own and gives nil, so the first copy is the CPU's. */
static void sync_iosurface(id<MTLDevice> device, HvObject *s, id<MTLCommandBuffer> cb, id<MTLBlitCommandEncoder> *blit) {
    if (!s->iosurface) return;
    const uint8_t *from = s->mapped + s->first;
    BOOL by_plane = s->plane_count && IOSurfaceGetPlaneCount(s->iosurface) >= s->plane_count;
    uint64_t hashes[4] = {0};
    uint32_t changed = 0;
    uint64_t *have = s->shared_hashes ? (uint64_t *)s->shared_hashes.mutableBytes : s->plane_hash;
    if (by_plane) {
        for (uint32_t i = 0; i < s->plane_count && i < 4; i++) {
            hashes[i] = hash_range(from + s->plane_from[i], plane_bytes(s, i));
            if (hashes[i] != have[i]) changed |= 1u << i;
        }
        if (!changed) return;
        /* The planes the GPU can take go over now, in the exec's own command buffer, so the CPU never touches a
           frame's pixels; what it cannot take (an alignment, a shape) the CPU copies below as it always did. */
        for (uint32_t i = 0; i < s->plane_count && i < 4; i++) {
            if (!(changed & 1u << i)) continue;
            if (blit_plane(device, s, i, cb, blit)) have[i] = hashes[i], changed &= ~(1u << i);
        }
        if (!changed) return;
    } else {
        uint64_t hash = guest_hash(s);
        if (hash == s->content_hash) return;
        s->content_hash = hash;
    }
    IOSurfaceLock(s->iosurface, 0, NULL);
    /* HV_PVG_HOST_DUMP=prefix (debugging): the host surface as it is just before the guest's pixels go over it,
       for the first few multi-plane surfaces, with its layout in a .txt beside it: did the GPU draw something here
       that this copy throws away? */
    const char *host_dump = getenv("HV_PVG_HOST_DUMP");
    static int host_dumped;
    if (host_dump && s->plane_count && host_dumped < 12) {
        char path[1100];
        snprintf(path, sizeof path, "%s-%d.bin", host_dump, host_dumped);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(IOSurfaceGetBaseAddress(s->iosurface), 1, IOSurfaceGetAllocSize(s->iosurface), f), fclose(f);
        snprintf(path, sizeof path, "%s-%d.txt", host_dump, host_dumped++);
        f = fopen(path, "w");
        if (f) {
            fprintf(f, "fourcc %08x w %zu h %zu alloc %zu guest %llu\n", IOSurfaceGetPixelFormat(s->iosurface), IOSurfaceGetWidth(s->iosurface),
                    IOSurfaceGetHeight(s->iosurface), IOSurfaceGetAllocSize(s->iosurface), (unsigned long long)s->alloc);
            for (size_t i = 0; i < IOSurfaceGetPlaneCount(s->iosurface); i++)
                fprintf(f, "plane %zu off %ld row %zu h %zu w %zu bpe %zu\n", i,
                        (long)((uint8_t *)IOSurfaceGetBaseAddressOfPlane(s->iosurface, i) - (uint8_t *)IOSurfaceGetBaseAddress(s->iosurface)),
                        IOSurfaceGetBytesPerRowOfPlane(s->iosurface, i), IOSurfaceGetHeightOfPlane(s->iosurface, i),
                        IOSurfaceGetWidthOfPlane(s->iosurface, i), IOSurfaceGetBytesPerElementOfPlane(s->iosurface, i));
            fclose(f);
        }
    }
    if (by_plane) {
        /* IOSurface can choose different offsets and row strides from those
           requested. Copy each changed video plane through its actual host layout. */
        for (uint32_t i = 0; i < s->plane_count && i < 4; i++) {
            if (!(changed & 1u << i)) continue;
            have[i] = hashes[i];
            uint8_t *dst = IOSurfaceGetBaseAddressOfPlane(s->iosurface, i);
            size_t dst_row = IOSurfaceGetBytesPerRowOfPlane(s->iosurface, i);
            size_t rows = MIN((size_t)s->plane_h[i], IOSurfaceGetHeightOfPlane(s->iosurface, i));
            uint64_t src_row = s->plane_row[i], src_off = s->plane_from[i];
            if (!dst || !src_row || src_off > s->alloc || rows > (s->alloc - src_off) / src_row) continue;
            size_t bytes = MIN((size_t)src_row, dst_row);
            for (size_t y = 0; y < rows; y++)
                memcpy(dst + y * dst_row, from + src_off + y * src_row, bytes);
        }
    } else {
        uint8_t *base = IOSurfaceGetBaseAddress(s->iosurface);
        memcpy(base, from, MIN(s->alloc, IOSurfaceGetAllocSize(s->iosurface)));
    }
    IOSurfaceUnlock(s->iosurface, 0, NULL);
    const char *dump = getenv("HV_PVG_SURFACE_DUMP");
    static int dumped;
    if (dump && s->plane_count && dumped < 6) {
        char path[1100];
        snprintf(path, sizeof path, "%s-%d.bin", dump, dumped++);
        FILE *f = fopen(path, "wb");
        if (f) fwrite(from, 1, s->alloc, f), fclose(f);
    }
}

/* A multi-plane surface's host IOSurface, shared by every mapping of the same guest memory (another process):
   what one draws there is what another reads. Whether its pixels are there is in the hashes it shares: a video
   decoder's process writes frames with the CPU and never uses the GPU, so nothing had copied them, and the first
   process to draw with one (the wallpaper's lock-screen image during Setup) read an empty frame: solid green. */
- (void)newIOSurface:(HvObject *)surface mapping:(uint64_t)mapping {
    if (surface->iosurface || !surface->planar_desc) return;
    const uint8_t *desc = surface->planar_desc.bytes;
    NSString *pk = surface->planar_want;
    IOSurfaceRef made = make_iosurface(surface, desc, surface->alloc, surface->planar_compact);
    id shared = planar[pk];
    if (shared && made) {
        CFRelease(made);
        surface->iosurface = (IOSurfaceRef)CFRetain((__bridge CFTypeRef)shared);
        surface->content_hash = guest_hash(surface);
        surface->shared_hashes = planar_hashes[pk];
        surface->planar_key = pk;
        planar_uses[pk] = @(planar_uses[pk].unsignedIntValue + 1);
        static int told;
        if (told++ < 8) fprintf(stderr, "hengevm: pvg-metal: surface %llu shares the host surface of the same guest memory (%s)\n", mapping, pk.UTF8String);
        return;
    }
    surface->iosurface = made;
    if (made) {
        if (planar.count >= 512) [planar removeAllObjects], [planar_uses removeAllObjects], [planar_hashes removeAllObjects]; /* old ones only lose their sharing */
        planar[pk] = (__bridge id)made;
        planar_uses[pk] = @1;
        surface->shared_hashes = [NSMutableData dataWithLength:sizeof surface->plane_hash];
        planar_hashes[pk] = surface->shared_hashes;
        surface->planar_key = pk;
    } else {
        NSMutableString *m = [NSMutableString stringWithFormat:@"surface %llu: no IOSurface for its planes (alloc %llu):", mapping, surface->alloc];
        for (int i = 0; i < 96; i++) [m appendFormat:@" %08x", ((const uint32_t *)desc)[i]];
        [self complain:m];
    }
    sync_iosurface(device, surface, nil, NULL);
}

/* A surface (IOSurface in the guest): a texture over its guest pages, so the
   guest's CPU and the GPU see the same pixels, as they do through a real one.
   {mapping id, tag, size, ref, description}. Its descriptor: page list at +0
   (physical >> 12, bit 0 present, one per 16 KB), first-page offset +0x60,
   allocation +0x18, bytes per row +0x30. */
/* A surface's page entries, one per 16 KB page (malloc'd; 0 where none), or NULL. The descriptor's list names
   (physical >> 12, bit 0 present) a page of 32-bit entries. One list page holds 4096 of them (64 MB of surface);
   a bigger surface (4608x4608 RGBA is 5184 pages, 4896x4896 5853) has a two-level list: the descriptor names a
   directory whose entries (bits 0 and 1 set) name list pages of 4096 entries each, the rest of it zero. Read as one
   flat list, everything past the directory's first 16 KB is whatever memory follows it, and those words, taken
   for page numbers, put random guest pages (kernel code among them) under a surface the GPU draws over. */
static uint32_t *surface_pages(HvPvgLite *lite, uint32_t list, uint64_t n) {
    if (!(list & 1) || !n) return NULL;
    uint32_t *out = calloc(n, 4);
    if (!out) return NULL;
    uint64_t at = (uint64_t)(list & ~1u) << 12;
    if (n <= 4096) {
        const uint32_t *p = hv_pvg_lite_phys(lite, at, n * 4);
        if (!p) {
            free(out);
            return NULL;
        }
        memcpy(out, p, n * 4);
        return out;
    }
    uint64_t lists = (n + 4095) / 4096;
    const uint32_t *dir = hv_pvg_lite_phys(lite, at, lists * 4);
    if (!dir) {
        free(out);
        return NULL;
    }
    for (uint64_t k = 0; k < lists; k++) {
        uint32_t d = dir[k];
        if ((d & 3) != 3) continue; /* none (or not a list page): those pages stay absent */
        uint64_t count = n - k * 4096 < 4096 ? n - k * 4096 : 4096;
        const uint32_t *p = hv_pvg_lite_phys(lite, (uint64_t)(d & ~3u) << 12, count * 4);
        if (p) memcpy(out + k * 4096, p, count * 4);
    }
    return out;
}

/* A surface's descriptor, read again. The buffer was mapped from the descriptor's page list once,
   at build, and the page check the plain buffers get compares the guest's page table for a VA with
   the object's own list — which for a surface are the same stale words, so it never fires. If the
   guest re-materialises the surface at different physical pages (an IOSurface gone volatile under
   memory pressure: the 469cb68 run sat at 2.4-2.9 GB of jetsam headroom), the alias under the
   buffer keeps the old pages' bytes — the host samples them (that log's static menu bar, which
   never healed), and the guest's GPU draws through its own new mapping while ours stays on the old
   pages, writing pages the guest has since given to someone else — kernel metadata among them,
   which is what that log's pmap panics were made of. The list is read again here, at the page
   check's interval; a different one re-maps the buffer's pages to it and takes its place as the
   list a pool take matches on. */
static void refresh_surface_list(HvReplay *r, uint64_t mapping, HvObject *surface) {
    if (!surface->mapped || !surface->surface_page_list) return;
    const uint8_t *desc = hv_pvg_lite_surface(r->lite, (uint32_t)mapping);
    if (!desc) return;
    uint32_t list, first, fourcc;
    uint64_t alloc, row, sw, sh;
    memcpy(&list, desc, 4), memcpy(&fourcc, desc + 4, 4); /* the list and the format are at the same place in both */
    if (hv_pvg_lite_old_driver(r->lite)) {
        uint32_t a32, r32, w32, h32;
        memcpy(&a32, desc + 0x10, 4), memcpy(&w32, desc + 0x14, 4), memcpy(&h32, desc + 0x18, 4), memcpy(&r32, desc + 0x1c, 4);
        alloc = a32, row = r32, first = 0, sw = w32 >> 8, sh = h32 >> 8;
    } else {
        memcpy(&alloc, desc + 0x18, 8), memcpy(&sw, desc + 0x20, 8), memcpy(&sh, desc + 0x28, 8);
        memcpy(&row, desc + 0x30, 8), memcpy(&first, desc + 0x60, 4);
    }
    /* A different shape under the same id is another surface (the old driver's reuse of ids is
       currentSurface's to rebuild; this check's shape words can only mean the mapper rewrote the
       descriptor whole), and rebuilding one is the build path's work, not this check's. */
    if (((alloc + first + 0x3fff) & ~0x3fffull) != surface->length || first != surface->first || row != surface->row ||
        fourcc != surface->fourcc || sw != surface->surface_w || sh != surface->surface_h) {
        static int told_shape;
        if (told_shape++ < 8)
            fprintf(stderr, "hengevm: pvg-metal: surface %llu now describes a different shape; its buffer is left as it was\n", mapping);
        return;
    }
    uint64_t n = surface->length >> 14;
    uint32_t *now = surface_pages(r->lite, list, n);
    if (!now) return;
    if (surface->surface_page_count == n && memcmp(now, surface->surface_page_list, n * sizeof *now) == 0) {
        free(now);
        return;
    }
    /* The pages the buffer still shows are the old list's; the guest's are the new ones. Re-map what
       changed (a run of consecutive pages is one remap), clearing a page that does not take — absent,
       unresolved or a failed remap: its place holding the old page's bytes is a stale alias either
       way. This runs while older command buffers may still be over the buffer: their views of it
       change under them, which a frame in flight can read as a tear, but a stale alias that writes
       pages the guest has reassigned is what corrupted the guest — and the take path re-maps the same
       way, once its buffer's fence is done. */
    uint64_t remaps = 0;
    map_surface_pages(r->lite, (vm_address_t)(uintptr_t)surface->mapped, now, n, &remaps, YES);
    free(surface->surface_page_list);
    surface->surface_page_list = now, surface->surface_page_count = (uint32_t)n;
    static int told_change;
    if (told_change++ < 8)
        fprintf(stderr, "hengevm: pvg-metal: surface %llu: the descriptor's pages changed; %llu re-mapped\n",
                mapping, (unsigned long long)remaps);
    os_unfair_lock_lock(&r->surface_lock);
    r->surface_remaps += remaps;
    os_unfair_lock_unlock(&r->surface_lock);
}

/* Keep a surface the guest let go (hv_pvg_metal_unmap), for the next surface of the same shape.
   Bounded, and oldest out first. */
#define SURFACE_POOL_MAX 6
#define SURFACE_POOL_BYTES (192ull << 20)
- (void)parkSurface:(HvObject *)s shared:(BOOL)shared {
    /* A surface whose buffer is the mapping of its own guest pages: a plain one, and a planar one
       whose host IOSurface is this mapping's alone. The planar one's IOSurface and the hashes that
       say what it holds go with the buffer (a video decode target is a planar one, a new surface
       every frame at the guest's end, and the 27-65 MB of it are the take's to skip as the buffer
       is); hv_pvg_metal_unmap has already taken the table entry away from it, so the take
       re-registers the IOSurface under the new surface's key. A shared one's entry belongs to the
       live mappings too, so nothing of it is kept. */
    if (!surface_pool_on() || !s || !s->mapping_in_buffer) return;
    if (s->iosurface && shared) return;
    id<MTLBuffer> buffer = (id<MTLBuffer>)s->object;
    if (!buffer) return;
    size_t n = (size_t)(s->length >> 14);
    HvSurfacePoolEntry *e = [HvSurfacePoolEntry new];
    e->buffer = buffer, e->fence = last_cb;
    e->length = s->length; /* its page count follows from this */
    e->row = s->row, e->first = s->first;
    e->alloc = s->alloc, e->w = s->surface_w, e->h = s->surface_h, e->fourcc = s->fourcc;
    e->npages = (uint32_t)n;
    if (s->iosurface) {
        e->iosurface = (IOSurfaceRef)CFRetain((CFTypeRef)s->iosurface);
        e->content_hash = s->content_hash;
        uint64_t *have = s->shared_hashes ? (uint64_t *)s->shared_hashes.mutableBytes : s->plane_hash;
        memcpy(e->plane_hash, have, sizeof e->plane_hash);
    }
    e->planar = s->planar_desc != nil;
    e->plane_count = s->plane_count;
    memcpy(e->plane_from, s->plane_from, sizeof e->plane_from);
    memcpy(e->plane_row, s->plane_row, sizeof e->plane_row);
    memcpy(e->plane_h, s->plane_h, sizeof e->plane_h);
    if (n) { /* the guest's page numbers: a take has to see its own pages there */
        e->page_list = calloc(n, sizeof *e->page_list);
        if (!e->page_list) return;
        if (s->surface_page_list) memcpy(e->page_list, s->surface_page_list, n * sizeof *e->page_list);
        else if (s->pages) memcpy(e->page_list, s->pages, n * sizeof *e->page_list);
        else { free(e->page_list); return; }
    }
    os_unfair_lock_lock(&surface_lock);
    if (!surface_pool) surface_pool = [NSMutableArray new];
    [surface_pool addObject:e];
    surface_pool_bytes += e->length;
    surface_pool_parks++; /* the 2000-exec line's parked, next to its pooled: whether unmaps even arrive */
    while (surface_pool.count > SURFACE_POOL_MAX || surface_pool_bytes > SURFACE_POOL_BYTES) {
        if (!surface_pool.count) break;
        surface_pool_bytes -= ((HvSurfacePoolEntry *)surface_pool[0])->length;
        [surface_pool removeObjectAtIndex:0];
    }
    os_unfair_lock_unlock(&surface_lock);
}

/* A mapping for a new surface that is the same shape as one the guest let go. Returns nil when
   there is none, and then the caller maps and allocates as before. The whole entry goes with the
   take (the buffer, and a planar one's IOSurface and hashes): the pages under the buffer are the
   caller's to compare with its own list, and re-remap where they differ. A pooled buffer is not
   handed back while the GPU may still be reading it. */
- (HvSurfacePoolEntry *)takePooledSurface:(const uint32_t *)pages count:(uint32_t)n length:(uint64_t)length first:(uint32_t)first
                                     row:(uint64_t)row w:(uint32_t)w h:(uint32_t)h fourcc:(uint32_t)fourcc planar:(BOOL)planar {
    if (!surface_pool_on()) return nil;
    HvSurfacePoolEntry *taken = nil;
    os_unfair_lock_lock(&surface_lock);
    for (NSUInteger k = 0; k < surface_pool.count; k++) {
        HvSurfacePoolEntry *e = surface_pool[k];
        if (e->length != length || e->npages != n || e->first != first || e->row != row || e->w != w || e->h != h ||
            e->fourcc != fourcc || e->planar != planar)
            continue;
        /* Not handed back while the GPU may still be reading it (a buffer the guest let go of can still be in a
           command buffer committed over it at that moment). */
        if (e->fence && e->fence.status < MTLCommandBufferStatusCompleted) continue;
        taken = e;
        surface_pool_bytes -= e->length;
        [surface_pool removeObjectAtIndex:k];
        surface_pool_hits++;
        break;
    }
    os_unfair_lock_unlock(&surface_lock);
    return taken;
}

/* A guest surface (IOSurface) from its description: its pages in one host buffer (or a real IOSurface for planes).
   Builds it and returns it without touching the surfaces table, so it can run on the build queue as well as the
   worker; newSurface: is the worker-side caller that stores it. */
- (HvObject *)buildSurfaceNoStore:(uint64_t)mapping {
    HvObject *surface = nil;
    const uint8_t *desc = hv_pvg_lite_surface(lite, (uint32_t)mapping);
    if (!desc) { [self complain:[NSString stringWithFormat:@"surface %llu has no descriptor", mapping]]; return nil; }
    double t0 = now_seconds();
    uint32_t list, first;
    uint64_t alloc, row;
    /* macOS 15 and later: u64 allocation, width, height and row at 0x18..0x30, plane count at 0x3e, first byte at 0x60.
       macOS 14's driver writes a compact one: u32 allocation at 0x10, width and height << 8 at 0x14 and 0x18, u32 row
       at 0x1c, bytes per pixel at 0x20 (BGRA 1920x1080: 007ec000 00078080 00043880 00001e00 00000004); one plane. */
    BOOL compact = hv_pvg_lite_old_driver(lite) != 0;
    BOOL dump = getenv("HV_PVG_DESC_DUMP") != NULL;
    if (dump) {
        fprintf(stderr, "surface-desc %llu:", mapping);
        for (int i = 0; i < 0x200; i += 4) fprintf(stderr, "%s%08x", i % 32 ? " " : "\n  ", *(const uint32_t *)(desc + i));
        fprintf(stderr, "\n");
    }
    uint32_t compact_planes = 1;
    if (compact) memcpy(&compact_planes, desc + 0x24, 4);
    uint8_t planes = compact ? (uint8_t)MIN(MAX(compact_planes, 1u), 4u) : desc[0x3e];
    memcpy(&list, desc, 4), memcpy(&alloc, desc + 0x18, 8), memcpy(&row, desc + 0x30, 8), memcpy(&first, desc + 0x60, 4);
    if (compact) {
        uint32_t a32, r32;
        memcpy(&a32, desc + 0x10, 4), memcpy(&r32, desc + 0x1c, 4);
        alloc = a32, row = r32, first = 0;
    }
    if (!alloc || alloc > UINT64_MAX - first - 0x3fff) {
        [self complain:[NSString stringWithFormat:@"surface %llu: invalid allocation %llu", mapping, alloc]];
        return nil;
    }
    surface = [HvObject new];
    surface->mapping = mapping;
    if (compact) memcpy(surface->described, desc, sizeof surface->described);
    surface->length = (alloc + first + 0x3fff) & ~0x3fffull;
    surface->row = row;
    surface->first = first;
    uint64_t sw, sh;
    memcpy(&sw, desc + 0x20, 8), memcpy(&sh, desc + 0x28, 8), memcpy(&surface->fourcc, desc + 4, 4);
    if (compact) {
        uint32_t w32, h32;
        memcpy(&w32, desc + 0x14, 4), memcpy(&h32, desc + 0x18, 4);
        sw = w32 >> 8, sh = h32 >> 8;
    }
    surface->surface_w = (uint32_t)sw, surface->surface_h = (uint32_t)sh;
    uint64_t n = surface->length >> 14;
    vm_address_t base = 0;
    uint32_t *pages = surface_pages(lite, list, n);
    /* A surface the guest let go that is this same shape: the buffer over it is already made. This is the case
       Stage Manager repeats, a snapshot of a window at its size, and what a video decode target repeats every
       frame at the guest's end. */
    uint32_t first_page = pages ? pages[0] & ~1u : 0; /* planar_want names it: read before anything touches the list */
    uint64_t remaps_made = 0;
    HvSurfacePoolEntry *pooled = pages ? [self takePooledSurface:pages count:(uint32_t)n length:surface->length
                                                                        first:first row:row w:surface->surface_w h:surface->surface_h
                                                                       fourcc:surface->fourcc planar:planes >= 2]
                                               : nil;
    if (pooled) {
        surface->mapped = (uint8_t *)pooled->buffer.contents;
        surface->object = pooled->buffer;
        surface->mapping_in_buffer = YES;
        surface->surface_page_list = pages, surface->surface_page_count = (uint32_t)n;
        pages = NULL; /* the surface keeps the list it was matched with */
        BOOL same_pages = pooled->npages == n &&
            memcmp(pooled->page_list, surface->surface_page_list, n * sizeof *surface->surface_page_list) == 0;
        if (!same_pages)
            /* the taken buffer's pages still show the surface it was parked from: where the new
               list's page does not take (absent, unresolved, a failed remap) its place is given
               the zero page, as a refresh's is — the guest has long since given those pages to
               someone else, and an alias to them is what this pool once corrupted the guest with */
            map_surface_pages(lite, (vm_address_t)(uintptr_t)surface->mapped, surface->surface_page_list, n, &remaps_made, YES);
        if (pooled->iosurface) {
            surface->iosurface = pooled->iosurface; /* the entry's own retain goes with it */
            pooled->iosurface = NULL;
            surface->content_hash = pooled->content_hash;
            memcpy(surface->plane_hash, pooled->plane_hash, sizeof surface->plane_hash);
        }
        if (planes < 2) {
            double dt = now_seconds() - t0;
            os_unfair_lock_lock(&surface_lock);
            surface_time += dt, surface_setups++;
            os_unfair_lock_unlock(&surface_lock);
            return surface;
        }
    }
    if (!pooled && (!pages || vm_allocate(mach_task_self(), &base, surface->length, VM_FLAGS_ANYWHERE) != KERN_SUCCESS)) {
        free(pages);
        [self complain:[NSString stringWithFormat:@"surface %llu has no pages", mapping]];
        return nil;
    }
    if (!pooled) {
        surface->mapped = (uint8_t *)base;
        /* One vm_remap per run of consecutive guest pages instead of one per page: a 2420x1668 screen is 990 pages,
           and Stage Manager asks for a surface for every window snapshot it draws, on this same worker, which is also
           where the guest's frames are encoded. 990 syscalls per surface is time the guest's GPU waits for, and its
           CPUs sit idle while it does (henge.log, build a2d926f, 2026-12-04: 45 swaps in the last 10 s of a Stage
           Manager slam, 317% idle, ~10 surfaces made in the same interval). The entries are the descriptor's own
           (physical >> 12, bit 0 present), which is why this is map_surface_pages and not map_guest_pages. */
        map_surface_pages(lite, base, pages, n, &remaps_made, NO);
        /* Kept on the surface: a parked mapping is matched against a new description's page list (parkSurface). */
        surface->surface_page_list = pages, surface->surface_page_count = (uint32_t)n;
        pages = NULL;
        surface->object = [device newBufferWithBytesNoCopy:surface->mapped length:surface->length options:MTLResourceStorageModeShared
                                               deallocator:^(void *at, NSUInteger size) { vm_deallocate(mach_task_self(), (vm_address_t)at, size); }];
        surface->mapping_in_buffer = surface->object != nil;
    }
    if (planes >= 2) {
        surface->alloc = alloc;
        surface->planar_compact = compact;
        surface->planar_desc = [NSData dataWithBytes:desc length:compact ? 0x200 : 0x400]; /* the whole slot */
        surface->planar_want = [NSString stringWithFormat:@"%x/%08x/%llux%llu/%llu", first_page, surface->fourcc,
                                (unsigned long long)sw, (unsigned long long)sh, (unsigned long long)alloc];
        plane_layout(surface, desc, compact);
        if (surface->iosurface && !surface->planar_key) {
            /* A pooled take's host IOSurface, adopted: registered under this surface's key with
               its hashes, as newIOSurface registers one it made. The hashes say what the IOSurface
               holds, not what this mapping's pages do, so the first sync copies the planes that
               changed; a frame the guest writes that hashes the same is that same picture. */
            NSString *pk = surface->planar_want;
            id live = planar[pk];
            /* The pool's match is by shape, and its host surface was made from the parked surface's
               own descriptor: the planes can be laid out differently at the same shape, and while
               this one sat parked the table may have gained another mapping's host surface for this
               guest memory. Either way the pool's surface is not this guest memory's: registering it
               would leave the mappings that share the table's reading one nothing writes any more --
               the stale wallpaper tile, the touch bar strip that stops changing. The table's is
               taken where there is one; otherwise a host surface of this surface's own descriptor is
               made where a view first needs one, as a fresh build's is. */
            BOOL layout = surface->plane_count == pooled->plane_count &&
                !memcmp(surface->plane_from, pooled->plane_from, sizeof surface->plane_from) &&
                !memcmp(surface->plane_row, pooled->plane_row, sizeof surface->plane_row) &&
                !memcmp(surface->plane_h, pooled->plane_h, sizeof surface->plane_h);
            if (!layout || (live && (__bridge IOSurfaceRef)live != surface->iosurface)) {
                CFRelease(surface->iosurface);
                surface->iosurface = NULL;
                surface->content_hash = 0;
                memset(surface->plane_hash, 0, sizeof surface->plane_hash);
                static int told_pool_surface;
                if (told_pool_surface++ < 8)
                    fprintf(stderr, "hengevm: pvg-metal: surface %llu: the pooled host surface is not this guest memory's (%s); %s\n",
                            mapping, layout ? "the table holds another mapping's" : "its planes are laid out differently",
                            layout ? "the table's is taken" : "a host surface is made where a view first needs one");
            }
            if (surface->iosurface) {
                if (live && (__bridge IOSurfaceRef)live == surface->iosurface) {
                    /* The table's entry is this very surface (registered again while it was parked):
                       only the uses count and the shared hashes belong to it. */
                    surface->shared_hashes = planar_hashes[pk];
                    planar_uses[pk] = @(planar_uses[pk].unsignedIntValue + 1);
                } else {
                    planar[pk] = (__bridge id)surface->iosurface;
                    planar_uses[pk] = @1;
                    surface->shared_hashes = [NSMutableData dataWithLength:sizeof surface->plane_hash];
                    memcpy(surface->shared_hashes.mutableBytes, surface->plane_hash, sizeof surface->plane_hash);
                    planar_hashes[pk] = surface->shared_hashes;
                }
                surface->planar_key = pk;
            }
        }
        /* Each plane is drawn and read through a view of its own (R8, RG8, BGR10...), so a view can sit on the
           guest's pages at the plane's offset, as a one-plane surface's does, and what the GPU draws is in guest
           memory at once. A host IOSurface copy instead kept what the GPU drew to itself: nothing wrote it back,
           and it went with its last mapping, so a WebKit page tile drawn in its GPU process and mapped again (or
           first) by WindowServer came back from the guest's pages as never drawn, alpha 0: a blank page. A copy
           is still made for a view that cannot sit on the pages (newIOSurface). HV_PVG_PLANAR_COPY=1 (testing):
           the copy for every one, as before. */
        static int copy_all = -1;
        if (copy_all < 0) copy_all = getenv("HV_PVG_PLANAR_COPY") != NULL;
        if (copy_all || !surface->mapping_in_buffer) [self newIOSurface:surface mapping:mapping];
    }
    fprintf(stderr, "hengevm: pvg-metal: surface %llu: %llux%llu, row %llu, %llu KB, fourcc %c%c%c%c planes %u\n", mapping, (unsigned long long)sw, (unsigned long long)sh, row, alloc >> 10, desc[7], desc[6], desc[5], desc[4], planes);
    double dt = now_seconds() - t0;
    os_unfair_lock_lock(&surface_lock);
    surface_time += dt, surface_setups++, surface_remaps += remaps_made;
    os_unfair_lock_unlock(&surface_lock);
    return surface;
}

/* The worker-side create: builds (or takes from the pool) and owns the surfaces table. */
- (HvObject *)newSurface:(uint64_t)mapping {
    HvObject *s = [self buildSurfaceNoStore:mapping];
    if (s) surfaces[@(mapping)] = s;
    return s;
}

/* HV_PVG_PRESENT_ASYNC: build this surface on the build queue and apply the swap then. The deferral is decided
   and recorded here, on the worker, so unmap can cancel it and no one builds the same mapping twice into the
   table; the build itself touches only its own object. Each deferral has a token: unmap, or a later deferral of
   the same mapping id, drops it, and a build whose token is no longer in the table is dropped instead of
   inserted, so a surface the guest let go cannot come back under an id it has since given to another surface.
   When the mapping is still the one the guest is showing, the swap is applied as the build lands. */
- (void)deferSurface:(uint64_t)mapping {
    if (!surface_pending) surface_pending = [NSMutableDictionary new];
    NSNumber *key = @(mapping);
    if (surface_pending[key]) return;
    NSNumber *token = @(++surface_seq);
    surface_pending[key] = token;
    os_unfair_lock_lock(&surface_lock);
    surface_defers++;
    os_unfair_lock_unlock(&surface_lock);
    dispatch_async(buildq, ^{
        if (atomic_load(&stopping)) return;
        @autoreleasepool {
            /* The plane count is read again at build time: the deferral decided from the
               descriptor as the swap saw it, and a slot the guest had not finished writing
               (its driver names a surface before it writes the description) or has since
               rewritten can turn a plain surface planar in between. A planar build touches
               tables only the worker touches (newIOSurface's planar, planar_uses and
               planar_hashes, unlocked), so it builds on the worker instead: the token still
               says whether this deferral is the live one, so the surface cannot come back
               under an id the guest has since let go. */
            const uint8_t *d = hv_pvg_lite_surface(lite, (uint32_t)mapping);
            uint8_t planes = d ? d[0x3e] : 0;
            if (planes >= 2) {
                dispatch_async(self->worker, ^{
                    BOOL current = [self->surface_pending[key] isEqual:token];
                    if (current) [self->surface_pending removeObjectForKey:key];
                    if (!current || atomic_load(&stopping)) return;
                    if (!self->surfaces[key]) self->surfaces[key] = [self newSurface:mapping];
                    if (self->on_screen == mapping) [self showOnLayer:mapping];
                });
                return;
            }
            HvObject *s = nil;
            @try {
                s = [self buildSurfaceNoStore:mapping];
            } @catch (NSException *x) {
                [self complain:[NSString stringWithFormat:@"surface %llu (deferred): %@", mapping, x.reason]];
            }
            dispatch_async(self->worker, ^{
                BOOL current = [self->surface_pending[key] isEqual:token];
                if (current) [self->surface_pending removeObjectForKey:key];
                if (!current || !s || atomic_load(&stopping)) return;
                if (!self->surfaces[key]) self->surfaces[key] = s;
                if (self->on_screen == mapping) [self showOnLayer:mapping];
            });
        }
    });
}

/* The surface under a mapping id as the guest describes it now. macOS 14's driver reuses ids for new surfaces
   without saying the old one went: a different description under the same id is a new surface (a 1920x48 BGRA
   strip, then the 1920x1080 half-float screen). */
- (HvObject *)currentSurface:(uint64_t)mapping {
    HvObject *surface = surfaces[@(mapping)];
    if (surface && hv_pvg_lite_old_driver(lite)) {
        const uint8_t *now = hv_pvg_lite_surface(lite, (uint32_t)mapping);
        if (now && (now[0] | now[0x10]) && memcmp(surface->described, now, sizeof surface->described)) {
            [surfaces removeObjectForKey:@(mapping)];
            surface = nil;
        }
    }
    return surface ? surface : [self newSurface:mapping];
}

- (void)makeMappedTexture:(HvObject *)o at:(uint64_t)at task:(uint32_t)task {
    /* d holds a v2 description (tag 0x39, 0x38 bytes) whose swizzle sits at +0x23..0x26: with only 32 bytes
       read those came from the stack, and macOS 27.2's first surface made Metal abort Henge (swizzle 193). */
    struct __attribute__((packed)) { uint64_t mapping; uint32_t tag, size, ref; uint8_t d[64]; } h;
    memset(&h, 0, sizeof h);
    const uint32_t head = (uint32_t)offsetof(__typeof__(h), d);
    if (hv_pvg_lite_task_read(lite, task, at, &h, head + 32)) return;
    /* size is the description's own length (0x38 for a v2 one), after the header */
    if (h.size > 32 && hv_pvg_lite_task_read(lite, task, at, &h, head + MIN(h.size, (uint32_t)sizeof h.d))) {
        memset(h.d + 32, 0, sizeof h.d - 32); /* past the end of the task: keep what the first read had */
    }
    HvObject *surface = [self currentSurface:h.mapping];
    o->on_mapping = h.mapping;
    if (hv_pvg_trace_on()) {
        fprintf(stderr, "trace: mapped texture ref %u tag %#x size %u mapping %llu:", h.ref, h.tag, h.size, h.mapping);
        for (int i = 0; i < 64; i += 4) fprintf(stderr, " %08x", *(uint32_t *)(h.d + i));
        fprintf(stderr, "\n");
    }
    MTLTextureDescriptor *t = h.tag == 0x39 ? descriptor_v2(h.d) : descriptor_v1(h.d);
    if (!surface) surface = [self newSurface:h.mapping];
    if (!surface) return;
    t.storageMode = MTLStorageModeShared;
    set_framebuffer_only(t, NO);
    t.usage |= MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    /* Metal aborts on a swizzled render target, and a surface is always drawn into here: views over it
       (tags 7/8/0x1b) can still swizzle. */
    MTLTextureSwizzleChannels sw = t.swizzle;
    if (sw.red != MTLTextureSwizzleRed || sw.green != MTLTextureSwizzleGreen || sw.blue != MTLTextureSwizzleBlue || sw.alpha != MTLTextureSwizzleAlpha) {
        static int told;
        if (told++ < 3) fprintf(stderr, "hengevm: pvg-metal: surface %llu asked for swizzle %u %u %u %u; drawing it unswizzled\n", h.mapping, sw.red, sw.green, sw.blue, sw.alpha);
        t.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha);
    }
    o->surface = surface;
    /* The plane the texture is over, after the description in the guest's record (PGSerializedTextureDescriptor
       then plane and rotation, 16 bits each: record +0x24 for v1, +0x2c for v2, the record starting at ref).
       macOS draws video and Safari's page tiles one plane at a time (R8 luma, RG8 chroma, R8 alpha): every view
       made over plane 0 left plane 1 empty, so chroma read back as zero (all green) and alpha as zero (blank pages). */
    uint16_t plane;
    memcpy(&plane, h.d + (h.tag == 0x39 ? 0x28 : 0x20), 2);
    static int plane0 = -1; /* HV_PVG_PLANE0 (testing): every view on plane 0, as before this was read */
    if (plane0 < 0) plane0 = getenv("HV_PVG_PLANE0") != NULL;
    if (plane0) plane = 0;
    if (surface->planar_desc && !surface->iosurface) {
        if (plane >= surface->plane_count) {
            [self complain:[NSString stringWithFormat:@"surface %llu: texture on plane %u of %u; using plane 0", h.mapping, plane, surface->plane_count]];
            plane = 0;
        }
        uint64_t at_plane = surface->first + surface->plane_from[plane];
        id<MTLBuffer> pages = surface->object;
        if (plane_bytes(surface, plane) && linear_texture_fits(device, t, at_plane, surface->plane_row[plane], pages.length))
            o->object = [pages newTextureWithDescriptor:t offset:at_plane bytesPerRow:surface->plane_row[plane]];
        if (o->object) {
            static int told;
            if (told++ < 8) fprintf(stderr, "hengevm: pvg-metal: surface %llu: %lux%lu format %lu on plane %u, on its pages at %llu, rows of %llu\n",
                                    h.mapping, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat, plane,
                                    (unsigned long long)at_plane, (unsigned long long)surface->plane_row[plane]);
            if (!plane) mapped_textures[@(h.mapping)] = o->object;
            return;
        }
        /* The plane's rows fit the surface's pages but not this host's row alignment (linear_rows_aligned: the guest
           lays them on its 16-byte alignment): a private texture of the plane's own, with the rows copied in and out
           around the GPU's work (rows_private_copy, page:toGuest:) instead of a host IOSurface copied whole on every
           change (newIOSurface, sync_iosurface). */
        if (plane_bytes(surface, plane) && rows_private_copy(device, o, t, pages, at_plane, surface->plane_row[plane],
                                                             pages.length, copied, guest_writes)) {
            static int told_plane;
            if (told_plane++ < 8)
                fprintf(stderr, "hengevm: pvg-metal: surface %llu: format %lu on plane %u, row %llu: rows on the guest's alignment, so a private copy\n",
                        h.mapping, (unsigned long)t.pixelFormat, plane, (unsigned long long)surface->plane_row[plane]);
            if (!plane) mapped_textures[@(h.mapping)] = o->object;
            return;
        }
        /* From here on this surface's GPU writes stay in the host copy, as they all did before: the
           wallpaper's Metal textures are its two-plane formats (542 RGB8_444_2P on the 444f tiles, 540
           RGB8_420_2P on the 420f ones, 503 YCBCR8_444_2P on the 4K surface 15), which neither a linear
           texture over the guest's buffer nor a private texture answers (the log of build 0.3.5 (101):
           every tile surface "cannot sit on its pages; host copy"); only the single-plane views (13 R8Uint,
           23 R16Uint) sit on the pages. */
        [self complain:[NSString stringWithFormat:@"surface %llu: format %lu on plane %u cannot sit on its pages; host copy", h.mapping, (unsigned long)t.pixelFormat, plane]];
        [self newIOSurface:surface mapping:h.mapping];
    }
    if (surface->iosurface && plane >= IOSurfaceGetPlaneCount(surface->iosurface)) {
        [self complain:[NSString stringWithFormat:@"surface %llu: texture on plane %u of %zu; using plane 0", h.mapping, plane,
                        IOSurfaceGetPlaneCount(surface->iosurface)]];
        plane = 0;
    }
    if (plane) {
        static int told;
        if (told++ < 8) fprintf(stderr, "hengevm: pvg-metal: surface %llu: texture %lux%lu format %lu on plane %u\n", h.mapping,
                                (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat, plane);
    }
    if (surface->iosurface) {
        o->object = [device newTextureWithDescriptor:t iosurface:surface->iosurface plane:plane];
        if (!o->object) { /* video formats cannot be drawn into */
            t.usage = MTLTextureUsageShaderRead;
            o->object = [device newTextureWithDescriptor:t iosurface:surface->iosurface plane:plane];
        }
    }
    else if (linear_texture_fits(device, t, surface->first, surface->row, ((id<MTLBuffer>)surface->object).length))
        o->object = [(id<MTLBuffer>)surface->object newTextureWithDescriptor:t offset:surface->first bytesPerRow:surface->row];
    /* The guest lays a surface's rows out on ITS device's 16-byte alignment; this host's Metal asks for 64 or 256.
       The desktop picture is exactly this: 3842x3842 BGRA on 15696-byte rows in a 60 MB surface, refused as "not
       possible" and bound as an empty texture, so the wallpaper drew as the guest's magenta clear (purple). Its
       rows fit the surface, so it gets a private texture and the rows travel to and from the surface's own buffer
       (rows_from) the way a heap's do: in before the GPU reads them, back after a pass draws them. */
    else if (!surface->iosurface && ((id<MTLBuffer>)surface->object).length && t.sampleCount <= 1 && t.mipmapLevelCount <= 1 &&
             t.textureType == MTLTextureType2D && t.depth <= 1 &&
             linear_rows_whole(t, surface->first, surface->row, ((id<MTLBuffer>)surface->object).length)) {
        MTLTextureDescriptor *m = [t copy];
        m.storageMode = MTLStorageModePrivate;
        o->object = [device newTextureWithDescriptor:m];
        if (o->object) {
            uint32_t tw = (uint32_t)m.width, th = (uint32_t)m.height, one = 1;
            uint64_t off = surface->first, row = surface->row;
            o->tex_mips = 1, o->tex_slices = 1, o->tex_base = 0, o->tex_stride = 0, o->tex_block_h = 0;
            o->tex_layout = calloc(1, 36);
            memcpy(o->tex_layout, &off, 8);
            memcpy(o->tex_layout + 0x10, &row, 8);
            memcpy(o->tex_layout + 0x18, &tw, 4);
            memcpy(o->tex_layout + 0x1c, &th, 4);
            memcpy(o->tex_layout + 0x20, &one, 4);
            o->rows_from = (id<MTLBuffer>)surface->object;
            o->length = o->rows_from.length;
            o->guest_backed = YES;
            o->host_valid = NO;
            o->copied_rows = YES;
            o->rows_written = guest_writes;
            [copied addObject:o];
            static int told_surface;
            if (told_surface++ < 8)
                fprintf(stderr, "hengevm: pvg-metal: surface %llu format %lu row %llu: rows on the guest's alignment, so a private copy\n",
                        h.mapping, (unsigned long)t.pixelFormat, (unsigned long long)surface->row);
        }
    }
    if (!o->object) {
        [self complain:[NSString stringWithFormat:@"surface %llu: format %lu row %llu not possible", h.mapping, (unsigned long)t.pixelFormat, surface->row]];
        t.storageMode = MTLStorageModePrivate;
        o->object = [device newTextureWithDescriptor:t]; /* something to bind: it stays empty */
    }
    if (!plane) mapped_textures[@(h.mapping)] = o->object;
}

- (HvObject *)object:(uint32_t)ref task:(uint32_t)task {
    if (!ref) return nil;
    uint64_t list = hv_pvg_lite_task_objects(lite, task);
    uint32_t e[3];
    if (!list || hv_pvg_lite_task_read(lite, task, list + (uint64_t)ref * 12, e, 12)) return nil;
    NSMutableDictionary *objs = tasks[@(task)];
    if (!objs) tasks[@(task)] = objs = [NSMutableDictionary new];
    HvObject *o = objs[@(ref)];
    if (o && !memcmp(o->entry, e, 12)) {
        /* macOS 14's driver names a surface before it writes the surface's description: try again a while.
           And it reuses surface ids: a texture over a surface that has since been replaced is made again. */
        BOOL replaced = o->object && (e[0] & 0xff) == OBJ_MAPPED_TEXTURE && hv_pvg_lite_old_driver(lite) &&
                        o->surface != [self currentSurface:o->on_mapping];
        if (replaced) o->retries = 0;
        if ((!o->object || replaced) && (e[0] & 0xff) == OBJ_MAPPED_TEXTURE && o->retries < 600) {
            uint32_t tries = o->retries + 1;
            o = nil;
            HvObject *again = [HvObject new];
            memcpy(again->entry, e, 12);
            again->retries = tries;
            objs[@(ref)] = again;
            uint64_t at = (uint64_t)e[2] << 32 | e[1];
            [self makeMappedTexture:again at:at task:task];
            static int told;
            if (again->object && told++ < 30) fprintf(stderr, "hengevm: pvg-metal: task %u ref %u: texture made on try %u%s\n", task, ref, tries, replaced ? " (surface replaced)" : "");
            return again;
        }
        if (!o->follows) return o;
        if (o->follows->mapped) refresh_pages(self, task, o->follows);
        if (o->follows->generation == o->follows_generation) return o;
    }
    o = [HvObject new];
    memcpy(o->entry, e, 12);
    objs[@(ref)] = o;
    uint32_t type = e[0] & 0xff, size = e[0] >> 8;
    uint64_t at = (uint64_t)e[2] << 32 | e[1];
    switch (type) {
    case OBJ_BUFFER: [self makeBuffer:o at:at task:task]; break;
    case OBJ_TEXTURE: case 3: /* 3: macOS 13's driver, the same {length, page, layout, mips, record} entry */
        [self makeTexture:o at:at size:size task:task]; break;
    case OBJ_FUNCTION: o->object = [self makeFunction:at task:task]; break;
    case OBJ_SERIALIZED: o->object = [self makeSerialized:at length:size task:task]; break;
    case OBJ_LINEAR_TEXTURE: case 9: [self makeLinearTexture:o at:at size:size task:task]; break;
    case 13: [self makeHeap:o at:at task:task]; break;
    case 14: [self makeHeapBuffer:o at:at task:task]; break;
    case 19: /* macOS 27: a buffer, with the same {length, page, flags} entry as type 1 (16 KB ones seen). The guest
                has object info (tags 450...) written into these, so leaving them out broke its argument buffers:
                black layers, and "info 450 ... no buffer" over and over */
        [self makeBuffer:o at:at task:task];
        break;
    case 0: break; /* an empty slot */
    case OBJ_MAPPED_TEXTURE: [self makeMappedTexture:o at:at task:task]; break;
    default: {
        uint32_t w[24] = {0};
        hv_pvg_lite_task_read(lite, task, at, w, sizeof w);
        NSMutableString *m = [NSMutableString stringWithFormat:@"object type %u size %u:", type, size];
        for (int i = 0; i < 24; i++) [m appendFormat:@" %08x", w[i]];
        [self complain:m];
        break;
    }
    }
    return o;
}

- (id)get:(uint32_t)ref task:(uint32_t)task {
    HvObject *o = [self object:ref task:task];
    return o ? o->object : nil;
}

/* The object's guest memory as a buffer, once it has some. */
static id<MTLBuffer> guest_copy(HvReplay *r, uint32_t task, HvObject *o) {
    if (!o->vpage || !o->length) return nil;
    if (!o->mapped && !map_pages(r, task, o)) return nil;
    refresh_pages(r, task, o);
    if (!o->guest_copy) o->guest_copy = buffer_over_mapping(r, o);
    return o->guest_copy;
}

static BOOL has_guest_pages(HvObject *o) {
    uint64_t n = (o->length + 0x3fff) >> 14;
    for (uint64_t i = 0; o->pages && i < n; i++)
        if (o->pages[i]) return YES;
    return NO;
}

/* Between guest memory and the GPU's own copy, in the layout the guest was told. Returns NO when it had nothing
   to move -- no guest bytes yet, or nothing the GPU could copy into -- so that a caller never calls a texture
   valid on the strength of a copy that never happened: an unfilled private texture holds whatever private Metal
   memory happened to be there, which is the flickering noise of uninitialised memory. */
- (BOOL)page:(HvObject *)o toGuest:(BOOL)down task:(uint32_t)task blit:(id<MTLBlitCommandEncoder> *)blit commandBuffer:(id<MTLCommandBuffer>)cb {
    id<MTLBuffer> copy = o->rows_from ? o->rows_from : guest_copy(self, task, o);
    if (!copy || (!o->rows_from && !has_guest_pages(o))) return NO;
    if (o->heap_whole) {
        if (!*blit) *blit = [cb blitCommandEncoder];
        NSUInteger bytes = MIN(copy.length, o->heap_whole.length);
        if (down) [*blit copyFromBuffer:o->heap_whole sourceOffset:0 toBuffer:copy destinationOffset:0 size:bytes];
        else [*blit copyFromBuffer:copy sourceOffset:0 toBuffer:o->heap_whole destinationOffset:0 size:bytes];
        if (!down) o->gpu_wrote = YES; /* the GPU's copy now holds real bytes, so it may be the newer side */
        return YES;
    }
    id<MTLTexture> tex = o->object;
    if (!tex || !o->tex_layout || tex.sampleCount > 1 || tex.isFramebufferOnly) return NO;
    NSUInteger faces = tex.textureType == MTLTextureTypeCube || tex.textureType == MTLTextureTypeCubeArray ? 6 : 1;
    /* Whether any image was encoded at all: a layout whose every image runs past the buffer's end would otherwise be
       reported as moved, and its caller would call an empty private texture filled (which is the rainbow again). */
    BOOL moved = NO;
    for (uint32_t s = 0; s < o->tex_slices * faces; s++)
        for (uint32_t m = 0; m < o->tex_mips; m++) {
            const uint8_t *mip = o->tex_layout + m * 36;
            uint64_t off, row;
            uint32_t w, h, d;
            memcpy(&off, mip, 8), memcpy(&row, mip + 0x10, 8), memcpy(&w, mip + 0x18, 4), memcpy(&h, mip + 0x1c, 4), memcpy(&d, mip + 0x20, 4);
            uint32_t bh = o->tex_block_h ? o->tex_block_h : 1;
            uint64_t from = o->tex_base + o->tex_stride * s + off;
            uint64_t image = row * ((h + bh - 1) / bh);
            if (from + image * d > o->length) continue;
            if (!*blit) *blit = [cb blitCommandEncoder];
            moved = YES;
            if (down)
                [*blit copyFromTexture:tex sourceSlice:s sourceLevel:m sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, d)
                              toBuffer:copy destinationOffset:from destinationBytesPerRow:row destinationBytesPerImage:image];
            else
                [*blit copyFromBuffer:copy sourceOffset:from sourceBytesPerRow:row sourceBytesPerImage:image
                           sourceSize:MTLSizeMake(w, h, d) toTexture:tex destinationSlice:s destinationLevel:m destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    if (moved && !down) o->gpu_wrote = YES;
    return moved;
}

/* The guest asks to see what the GPU made: {task, count, refs}. */
- (void)synchronize:(const uint32_t *)a length:(uint32_t)n {
    if (n < 8) return;
    uint32_t task = a[0], count = a[1];
    if (n < 8 + count * 4ull) return;
    NSMutableDictionary *objs = tasks[@(task)];
    id<MTLCommandBuffer> cb = nil;
    id<MTLBlitCommandEncoder> blit = nil;
    for (uint32_t i = 0; i < count; i++) {
        HvObject *o = objs[@(a[2 + i])];
        if (!o || !o->guest_backed || !o->host_valid) continue;
        if (!cb) cb = [queue commandBuffer];
        [self page:o toGuest:YES task:task blit:&blit commandBuffer:cb];
        o->guest_stale = NO;
    }
    [blit endEncoding];
    if (cb) {
        [self commit:cb channel:0 stamp:0 complete:NO];
        synced++;
    }
}

/* {task, count, {ref, host invalid, host valid, guest invalid, guest valid}}. */
- (void)invalidate:(const uint32_t *)a length:(uint32_t)n {
    if (n < 8 || n < 8 + a[1] * 8ull) return;
    NSMutableDictionary *objs = tasks[@(a[0])];
    const uint8_t *e = (const uint8_t *)(a + 2);
    for (uint32_t i = 0; i < a[1]; i++, e += 8) {
        HvObject *o = objs[@(*(const uint32_t *)e)];
        if (!o) continue;
        if (e[6]) o->guest_stale = YES;
        if (e[7]) o->guest_stale = NO;
        if (e[4]) o->host_valid = NO;
        /* "Host valid" says the guest's memory is the up-to-date side. For a private copy that means its rows have to
           be read again: the texture is a copy OF that memory, never the GPU's own newest bytes. Taking it as "this
           texture already holds them" left a copy that had never been filled (a symbol just made, an icon's plate)
           bound as an empty private texture, and what the GPU draws from one is uninitialised memory: the rainbow. */
        if (e[5]) o->host_valid = o->copied_rows ? NO : YES;
        if (e[7] && o->copied_rows) o->host_valid = NO; /* memory is current: read it again */
    }
}

/* A record's bytes, as a pointer into the buffer's private copy. */
typedef struct {
    const uint8_t *p;
    uint32_t size;
} Rec;

#define U32(off) (*(const uint32_t *)(r.p + (off)))
#define U16(off) (*(const uint16_t *)(r.p + (off)))
#define U64(off) ({ uint64_t _v; memcpy(&_v, r.p + (off), 8); _v; })

- (id<MTLRenderCommandEncoder>)beginPass:(Rec)r task:(uint32_t)task commandBuffer:(id<MTLCommandBuffer>)cb {
    MTLRenderPassDescriptor *d = [MTLRenderPassDescriptor renderPassDescriptor];
#define ATTACH(a, o)                                                 \
    do {                                                             \
        a.texture = [self get:U32((o)) task:task];                   \
        a.resolveTexture = [self get:U32((o) + 4) task:task];        \
        a.level = U16((o) + 8), a.slice = U16((o) + 10);             \
        a.depthPlane = U16((o) + 12), a.resolveLevel = U16((o) + 14); \
        a.resolveSlice = U16((o) + 16), a.resolveDepthPlane = U16((o) + 18); \
        a.loadAction = (MTLLoadAction)U16((o) + 20);                 \
        a.storeAction = (MTLStoreAction)U16((o) + 22);               \
        a.storeActionOptions = U16((o) + 24);                        \
    } while (0)
    ATTACH(d.depthAttachment, 0);
    double clear_depth;
    memcpy(&clear_depth, r.p + 0x1c, 8);
    d.depthAttachment.clearDepth = clear_depth;
    ATTACH(d.stencilAttachment, 0x28);
    d.stencilAttachment.clearStencil = U32(0x44);
    for (int i = 0; i < 8; i++) {
        uint32_t o = 0x4c + (uint32_t)i * 0x3c;
        if (o + 0x3c > r.size) break;
        MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
        ATTACH(c, o);
        double col[4];
        memcpy(col, r.p + o + 0x1c, sizeof col);
        c.clearColor = MTLClearColorMake(col[0], col[1], col[2], col[3]);
    }
    /* Memoryless and resolve store actions want the matching textures; a pass with none stays dontCare. */
    for (int i = 0; i < 8; i++) {
        MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
        if (!c.texture) c.storeAction = MTLStoreActionDontCare, c.loadAction = MTLLoadActionDontCare;
        else if (!c.resolveTexture && (c.storeAction == MTLStoreActionMultisampleResolve || c.storeAction == MTLStoreActionStoreAndMultisampleResolve))
            c.storeAction = MTLStoreActionStore;
    }
    if (!d.depthAttachment.texture) d.depthAttachment.loadAction = MTLLoadActionDontCare, d.depthAttachment.storeAction = MTLStoreActionDontCare;
    if (!d.stencilAttachment.texture) d.stencilAttachment.loadAction = MTLLoadActionDontCare, d.stencilAttachment.storeAction = MTLStoreActionDontCare;
    /* After the attachments: the visibility buffer and the render target's size. */
    if (r.size >= 0x248) {
        if (U32(0x22c)) d.visibilityResultBuffer = [self get:U32(0x22c) task:task];
        uint64_t layers = U64(0x230), rw = U64(0x238), rh = U64(0x240);
        if (layers) d.renderTargetArrayLength = (NSUInteger)layers;
        if (rw) d.renderTargetWidth = (NSUInteger)rw;
        if (rh) d.renderTargetHeight = (NSUInteger)rh;
    }
    /* What came before the pass itself. */
    if (pre_raster_samples) d.defaultRasterSampleCount = pre_raster_samples;
    if (pre_imageblock) d.imageblockSampleLength = pre_imageblock;
    if (pre_threadgroup) d.threadgroupMemoryLength = pre_threadgroup;
    if (pre_tile_w) d.tileWidth = pre_tile_w, d.tileHeight = pre_tile_h;
    {   /* HV_PVG_PASSDUMP=N: the first N render pass records, raw and as read (for a guest driver whose layout differs) */
        static int left = -1;
        if (left < 0) left = getenv("HV_PVG_PASSDUMP") ? atoi(getenv("HV_PVG_PASSDUMP")) : 0;
        if (left > 0) {
            left--;
            fprintf(stderr, "passdump: size 0x%x samples %lu imageblock %lu threadgroup %lu tile %lux%lu layers %lu rt %lux%lu\n", r.size,
                    (unsigned long)d.defaultRasterSampleCount, (unsigned long)d.imageblockSampleLength, (unsigned long)d.threadgroupMemoryLength,
                    (unsigned long)d.tileWidth, (unsigned long)d.tileHeight, (unsigned long)d.renderTargetArrayLength,
                    (unsigned long)d.renderTargetWidth, (unsigned long)d.renderTargetHeight);
            for (int i = -2; i < 8; i++) {
                MTLRenderPassAttachmentDescriptor *a = i == -2 ? (MTLRenderPassAttachmentDescriptor *)d.depthAttachment
                                                      : i == -1 ? (MTLRenderPassAttachmentDescriptor *)d.stencilAttachment : d.colorAttachments[i];
                if (!a.texture) continue;
                fprintf(stderr, "passdump:   %s%d tex %lux%lu fmt %lu samples %lu type %lu usage %lu storage %lu level %lu slice %lu load %lu store %lu opts %lu resolve %s\n",
                        i == -2 ? "depth" : i == -1 ? "stencil" : "c", i < 0 ? 0 : i, (unsigned long)a.texture.width, (unsigned long)a.texture.height,
                        (unsigned long)a.texture.pixelFormat, (unsigned long)a.texture.sampleCount, (unsigned long)a.texture.textureType,
                        (unsigned long)a.texture.usage, (unsigned long)a.texture.storageMode, (unsigned long)a.level, (unsigned long)a.slice,
                        (unsigned long)a.loadAction, (unsigned long)a.storeAction, (unsigned long)a.storeActionOptions, a.resolveTexture ? "yes" : "no");
            }
            for (int i = -2; i < 8; i++) { /* a named attachment Henge has no texture for: its object table entry */
                uint32_t o = i == -2 ? 0 : i == -1 ? 0x28 : 0x4c + (uint32_t)i * 0x3c, ref = o + 4 <= r.size ? U32(o) : 0;
                if (!ref || [self get:ref task:task]) continue;
                uint64_t list = hv_pvg_lite_task_objects(lite, task);
                uint32_t e[3] = {0}, w[24] = {0};
                if (list) hv_pvg_lite_task_read(lite, task, list + (uint64_t)ref * 12, e, 12);
                uint64_t at = (uint64_t)e[2] << 32 | e[1];
                if (at) hv_pvg_lite_task_read(lite, task, at, w, sizeof w);
                fprintf(stderr, "passdump:   missing ref %u (slot %d): type %u size %u at 0x%llx:", ref, i, e[0] & 0xff, e[0] >> 8, (unsigned long long)at);
                for (int k = 0; k < 24; k++) fprintf(stderr, " %08x", w[k]);
                fprintf(stderr, "\n");
            }
            for (uint32_t o = 0; o < r.size && o < 0x260; o += 32) {
                fprintf(stderr, "passdump:   %03x:", o);
                for (uint32_t k = o; k < o + 32 && k < r.size; k += 4) fprintf(stderr, " %08x", U32(k));
                fprintf(stderr, "\n");
            }
        }
    }
    pre_raster_samples = pre_imageblock = pre_threadgroup = pre_tile_w = pre_tile_h = 0;
    /* An attachment the guest names but Henge never made (a texture from a record it doesn't know) leaves a pass with
       no attachments; with a render size and no sample count, the GPU driver aborts the whole app building it. Skip it. */
    int named = 0, made = 0;
    for (int i = -2; i < 8; i++) {
        uint32_t o = i == -2 ? 0 : i == -1 ? 0x28 : 0x4c + (uint32_t)i * 0x3c;
        if (o + 4 > r.size || !U32(o)) continue;
        named++;
        made += (i == -2 ? d.depthAttachment.texture : i == -1 ? d.stencilAttachment.texture : d.colorAttachments[i].texture) != nil;
    }
    if (named && made < named) {
        static int told;
        if (told++ < 20) fprintf(stderr, "hengevm: pvg-metal: pass skipped: %d of its %d attachments were never made\n", named - made, named);
        return nil;
    }
    if (!named && !d.defaultRasterSampleCount) d.defaultRasterSampleCount = 1;
    /* What this pass draws into: a private copy of the guest's rows has to give them back at the end of the
       exec, whether or not the guest listed the attachment as a resource (see exec). */
    for (int i = -2; i < 8; i++) {
        uint32_t at = i == -2 ? 0 : i == -1 ? 0x28 : 0x4c + (uint32_t)i * 0x3c;
        if (at + 4 > r.size) continue;
        uint32_t ref = U32(at);
        HvObject *direct = ref ? [self object:ref task:task] : nil; /* the texture itself, not what a view of one copies from */
        HvObject *o = direct;
        while (o && !o->copied_rows) o = o->parent;
        MTLRenderPassAttachmentDescriptor *kept = i == -2 ? (MTLRenderPassAttachmentDescriptor *)d.depthAttachment
                                                : i == -1 ? (MTLRenderPassAttachmentDescriptor *)d.stencilAttachment : d.colorAttachments[i];
        if (!o) {
            /* A texture with no guest memory behind it (a heap's, or one the guest made private outright) is filled by
               passes and by nothing else: until one stores into it, a load there reads private Metal memory, which is
               undefined -- the rainbow of blocks a window's shadow or an icon's plate shows. macOS 15's compositor
               samples menu-bar and notch strips this way before anything writes them (macOS 26 writes them first), so
               the garbage is on screen. There are no rows to read in from anywhere, so a pass that loads one before
               anything wrote it loads zeros instead (transparent black, what fresh memory would have read), and the
               pass is named in the log on the way. */
            if (direct && direct->object) {
                if (kept.loadAction == MTLLoadActionLoad && !direct->gpu_wrote) {
                    static int told_nothing;
                    if (told_nothing++ < 20)
                        [self complain:[NSString stringWithFormat:@"pass loads ref %u (%lux%lu format %lu): a texture with no memory behind it, and nothing has written it; loading zeros",
                                                                 ref, (unsigned long)[(id<MTLTexture>)direct->object width],
                                                                 (unsigned long)[(id<MTLTexture>)direct->object height],
                                                                 (unsigned long)[(id<MTLTexture>)direct->object pixelFormat]]];
                    /* A defined load. The clear writes the tile for this pass only: the store below still decides
                       what reaches the texture, and with DontCare nothing does, so the next load clears again. */
                    kept.loadAction = MTLLoadActionClear;
                    if (i == -2) d.depthAttachment.clearDepth = 0.0;
                    else if (i == -1) d.stencilAttachment.clearStencil = 0;
                    else d.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
                }
                if (kept.storeAction != MTLStoreActionDontCare || kept.resolveTexture) direct->gpu_wrote = YES;
            }
            continue;
        }
        if (drawn_count >= 32) continue;
        BOOL seen = NO;
        for (uint32_t k = 0; k < drawn_count; k++) seen |= drawn[k] == o;
        if (seen) continue;
        /* A pass that loads what the guest left there needs it before it draws: read the rows in first, or
           Metal would start from an undefined texture and the hand-back at the end of the exec would put
           that into guest memory. */
        /* `guest_stale` alone does not make the copy the newer side: only bytes the GPU has actually put there do,
           and a copy it has never written is still undefined private memory (see gpu_wrote). */
        if (!o->host_valid && (!o->guest_stale || !o->gpu_wrote) && o->guest_backed) {
            id<MTLBlitCommandEncoder> up = nil;
            if ([self page:o toGuest:NO task:task blit:&up commandBuffer:cb]) {
                [up endEncoding];
                o->host_valid = YES;
                o->rows_written = guest_writes;
            }
        }
        /* A pass that stores what it draws is the GPU putting its own bytes into the copy, and only from here on is
           the copy the newer side of this object's memory. */
        if (kept.storeAction != MTLStoreActionDontCare || kept.resolveTexture) o->gpu_wrote = YES;
        drawn[drawn_count++] = o;
    }
    /* A pass that LOADS an attachment whose private copy was never filled draws from whatever private Metal memory
       that texture was given, which is the rainbow of uninitialised memory. Name it in the log, once each, and load
       zeros instead: nothing has put bytes there (no guest rows to read in, none of the GPU's own), and a defined
       load is what fresh memory would have read on the hardware the guest expects. A copy that waits (`waits:`)
       says so already. */
    for (int i = -2; i < 8; i++) {
        uint32_t at = i == -2 ? 0 : i == -1 ? 0x28 : 0x4c + (uint32_t)i * 0x3c;
        if (at + 4 > r.size) continue;
        uint32_t ref = U32(at);
        HvObject *o = ref ? [self object:ref task:task] : nil;
        while (o && !o->copied_rows) o = o->parent;
        if (!o || o->host_valid) continue;
        if (o->guest_stale && o->gpu_wrote) continue; /* the GPU's bytes really are the newer side */
        MTLRenderPassAttachmentDescriptor *a = i == -2 ? (MTLRenderPassAttachmentDescriptor *)d.depthAttachment
                                              : i == -1 ? (MTLRenderPassAttachmentDescriptor *)d.stencilAttachment : d.colorAttachments[i];
        if (a.loadAction != MTLLoadActionLoad) continue;
        static int told_unfilled;
        if (told_unfilled++ < 20)
            [self complain:[NSString stringWithFormat:@"pass loads ref %u (%lux%lu format %lu row %llu): its private copy was never filled; loading zeros", ref,
                                                     (unsigned long)[(id<MTLTexture>)o->object width], (unsigned long)[(id<MTLTexture>)o->object height],
                                                     (unsigned long)[(id<MTLTexture>)o->object pixelFormat],
                                                     (unsigned long long)(o->tex_layout ? *(const uint64_t *)(o->tex_layout + 0x10) : 0)]];
        a.loadAction = MTLLoadActionClear;
        if (i == -2) d.depthAttachment.clearDepth = 0.0;
        else if (i == -1) d.stencilAttachment.clearStencil = 0;
        else d.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
    }
    if (tracing) {
        id<MTLTexture> c0 = d.colorAttachments[0].texture;
        MTLClearColor cc = d.colorAttachments[0].clearColor;
        HvObject *co = [self object:U32(0x4c) task:task];
        fprintf(stderr, "trace: pass c0 ref %u %lux%lu fmt %lu load %lu store %lu clear %.2f %.2f %.2f %.2f surface %s heap %d\n", U32(0x4c), (unsigned long)c0.width, (unsigned long)c0.height, (unsigned long)c0.pixelFormat, (unsigned long)d.colorAttachments[0].loadAction, (unsigned long)d.colorAttachments[0].storeAction, cc.red, cc.green, cc.blue, cc.alpha, co && co->surface ? "yes" : "no", c0.heap != nil);
    }
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:d];
    if (!e) {
        NSMutableString *m = [NSMutableString stringWithString:@"no render encoder:"];
        for (int i = 0; i < 8; i++) {
            MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
            uint32_t ref = U32(0x4c + (uint32_t)i * 0x3c);
            if (ref) [m appendFormat:@" c%d ref %u %s %lux%lu fmt %lu load %lu store %lu usage %lu", i, ref, c.texture ? "ok" : "MISSING", (unsigned long)c.texture.width, (unsigned long)c.texture.height, (unsigned long)c.texture.pixelFormat, (unsigned long)c.loadAction, (unsigned long)c.storeAction, (unsigned long)c.texture.usage];
        }
        [m appendFormat:@" depth ref %u stencil ref %u", U32(0), U32(0x28)];
        [self complain:m];
    }
    return e;
}

/* One serialized call. Tags are the guest's. */
- (void)useHeaps:(const uint32_t *)refs count:(uint32_t)n task:(uint32_t)task encoder:(id)e stages:(int)stages {
    id<MTLHeap> __unsafe_unretained list[64];
    NSMutableArray *keep = [NSMutableArray new];
    uint32_t have = 0;
    for (uint32_t i = 0; i < n && have < 64; i++) {
        id heap = [self get:refs[i] task:task];
        if (!heap) continue;
        [keep addObject:heap];
        list[have++] = heap;
    }
    if (!have) return;
    if (stages >= 0) [(id<MTLRenderCommandEncoder>)e useHeaps:list count:have stages:(MTLRenderStages)stages];
    else if ([e conformsToProtocol:@protocol(MTLRenderCommandEncoder)]) [(id<MTLRenderCommandEncoder>)e useHeaps:list count:have];
    else [(id<MTLComputeCommandEncoder>)e useHeaps:list count:have];
}

- (void)render:(id<MTLRenderCommandEncoder>)e tag:(uint32_t)tag rec:(Rec)r task:(uint32_t)task {
    BOOL draw = tag <= 19 || tag == 28 || tag == 29 || tag == 155 || tag == 162;
    if (!pipeline_set && draw) {
        /* Dropped outright: the target keeps what it already held, which is often the guest's own
           magenta clear, so the app shows a purple region where it drew nothing (upstream issue 118).
           Named per tag so the log can tell "the guest drew nothing" from "we dropped its draw";
           why the pipeline is missing (library, function, descriptor) is logged where it failed. */
        [self complain:[NSString stringWithFormat:@"draw %u dropped: no pipeline in the encoder", tag]];
        return;
    }
    if (tracing && draw) fprintf(stderr, "trace:  draw tag %u\n", tag);
    switch (tag) {
    case 24: { /* {fence, stages} */
        id f = [self get:U32(0) task:task];
        if (f) [e updateFence:f afterStages:(MTLRenderStages)(U32(4) & 0xffff)];
        break;
    }
    case 25: {
        id f = [self get:U32(0) task:task];
        if (f) [e waitForFence:f beforeStages:(MTLRenderStages)(U32(4) & 0xffff)];
        break;
    }
    case 27: /* {count, stages}, the heaps */
        if (r.size >= 8 + U32(0) * 4ull) [self useHeaps:(const uint32_t *)(r.p + 8) count:U32(0) task:task encoder:e stages:U32(4) & 0xffff];
        break;
    case 134: /* {count}, the heaps */
        if (r.size >= 4 + U32(0) * 4ull) [self useHeaps:(const uint32_t *)(r.p + 4) count:U32(0) task:task encoder:e stages:-1];
        break;
    case 116: { /* Metal crashes on a missing pipeline, and on drawing without one */
        id state = [self get:U32(0) task:task];
        if (state) [e setRenderPipelineState:state];
        pipeline_set = state != nil;
        if (tracing) fprintf(stderr, "trace:  pipeline %u %s\n", U32(0), [objc_getAssociatedObject(state, "hvname") UTF8String]);
        break;
    }
    case 125: case 110: case 157: { /* vertex, fragment, tile buffers: {index, count}, {ref, offset}... */
        uint32_t index = U32(0), count = U32(4);
        if (count > 31) break;
        __unsafe_unretained id<MTLBuffer> buffers[31];
        id strong[31];
        NSUInteger offsets[31];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 12) task:task];
            buffers[i] = strong[i];
            offsets[i] = (NSUInteger)U64(12 + i * 12);
        }
        NSRange range = NSMakeRange(index, count);
        if (tracing) for (uint32_t i = 0; i < count; i++) { /* m4 fork: what the shaders are given */
            id<MTLBuffer> bb = strong[i];
            fprintf(stderr, "trace:  %s buf %u ref %u off %lu len %lu:", tag == 125 ? "vtx" : tag == 110 ? "frag" : "tile", index + i, U32(8 + i * 12),
                    (unsigned long)offsets[i], (unsigned long)bb.length);
            if (bb && bb.storageMode != MTLStorageModePrivate && offsets[i] < bb.length) {
                const float *f = (const float *)((const uint8_t *)bb.contents + offsets[i]);
                NSUInteger nf = MIN((bb.length - offsets[i]) / 4, (NSUInteger)96);
                for (NSUInteger k = 0; k < nf; k++) fprintf(stderr, " %g", f[k]);
            }
            fprintf(stderr, "\n");
        }
        if (tag == 125) [e setVertexBuffers:buffers offsets:offsets withRange:range];
        else if (tag == 110) [e setFragmentBuffers:buffers offsets:offsets withRange:range];
        else [e setTileBuffers:buffers offsets:offsets withRange:range];
        break;
    }
    case 126: [e setVertexBufferOffset:(NSUInteger)U64(4) atIndex:U32(0)]; break;
    case 111: [e setFragmentBufferOffset:(NSUInteger)U64(4) atIndex:U32(0)]; break;
    case 114: case 161: { /* fragment, tile textures */
        uint32_t index = U32(0), count = U32(4);
        if (count > 128) break;
        __unsafe_unretained id<MTLTexture> items[128];
        id strong[128];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
        }
        if (tracing) for (uint32_t i = 0; i < count; i++) {
            id<MTLTexture> x = strong[i];
            HvObject *xo = [self object:U32(8 + i * 4) task:task];
            fprintf(stderr, "trace:  tex %u ref %u %lux%lu fmt %lu type %u swz %d%d%d%d surface %s heap %d valid %d\n", index + i, U32(8 + i * 4), (unsigned long)x.width, (unsigned long)x.height, (unsigned long)x.pixelFormat, xo ? xo->entry[0] & 0xff : 0, x.swizzle.red, x.swizzle.green, x.swizzle.blue, x.swizzle.alpha, xo && xo->surface ? "yes" : "no", x.heap != nil, xo ? xo->host_valid : 0);
        }
        if (tag == 114) [e setFragmentTextures:items withRange:NSMakeRange(index, count)];
        else [e setTileTextures:items withRange:NSMakeRange(index, count)];
        break;
    }
    case 112: { /* fragment samplers */
        uint32_t index = U32(0), count = U32(4);
        if (count > 16) break;
        __unsafe_unretained id<MTLSamplerState> items[16];
        id strong[16];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
        }
        [e setFragmentSamplerStates:items withRange:NSMakeRange(index, count)];
        break;
    }
    case 117: {
        MTLScissorRect s;
        memcpy(&s, r.p, sizeof s);
        [e setScissorRect:s];
        if (tracing) fprintf(stderr, "trace:  scissor %lu %lu %lu %lu\n", (unsigned long)s.x, (unsigned long)s.y, (unsigned long)s.width, (unsigned long)s.height);
        break;
    }
    case 130: {
        MTLViewport v;
        memcpy(&v, r.p, sizeof v);
        [e setViewport:v];
        break;
    }
    case 122: { /* {ref, offset, stride} */
        id<MTLBuffer> b = [self get:U32(0) task:task];
        [e setTessellationFactorBuffer:b offset:(NSUInteger)U64(4) instanceStride:(NSUInteger)U64(12)];
        tess_factors = b != nil;
        break;
    }
    case 123: {
        float f;
        memcpy(&f, r.p, 4);
        [e setTessellationFactorScale:f];
        break;
    }
    case 104: {
        id state = [self get:U32(0) task:task];
        [e setDepthStencilState:state];
        break;
    }
    case 107: [e setCullMode:(MTLCullMode)U32(0)]; break;
    case 108: {
        float f[3];
        memcpy(f, r.p, sizeof f);
        [e setDepthBias:f[0] slopeScale:f[1] clamp:f[2]];
        break;
    }
    case 109: [e setDepthClipMode:(MTLDepthClipMode)U32(0)]; break;
    case 115: [e setFrontFacingWinding:(MTLWinding)U32(0)]; break;
    case 124: [e setTriangleFillMode:(MTLTriangleFillMode)U32(0)]; break;
    case 119: [e setStencilFrontReferenceValue:U32(0) backReferenceValue:U32(4)]; break;
    case 118: { /* a header, then the rectangles */
        uint32_t head = r.size % sizeof(MTLScissorRect), n = (r.size - head) / sizeof(MTLScissorRect);
        if (n) [e setScissorRects:(const MTLScissorRect *)(r.p + head) count:n];
        break;
    }
    case 131: {
        uint32_t head = r.size % sizeof(MTLViewport), n = (r.size - head) / sizeof(MTLViewport);
        if (n) [e setViewports:(const MTLViewport *)(r.p + head) count:n];
        break;
    }
    case 129: { /* vertex textures: {index, count}, refs */
        uint32_t index = U32(0), count = U32(4);
        if (count > 128) break;
        __unsafe_unretained id<MTLTexture> items[128];
        id strong[128];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
        }
        [e setVertexTextures:items withRange:NSMakeRange(index, count)];
        break;
    }
    case 127: { /* vertex samplers */
        uint32_t index = U32(0), count = U32(4);
        if (count > 16) break;
        __unsafe_unretained id<MTLSamplerState> items[16];
        id strong[16];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
        }
        [e setVertexSamplerStates:items withRange:NSMakeRange(index, count)];
        break;
    }
    case 113: case 128: { /* samplers with LOD clamps: {index, count}, refs, minimums, maximums */
        uint32_t index = U32(0), count = U32(4);
        if (count > 16 || r.size < 8 + count * 12ull) break;
        __unsafe_unretained id<MTLSamplerState> items[16];
        id strong[16];
        float lo[16], hi[16];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
            memcpy(&lo[i], r.p + 8 + count * 4 + i * 4, 4);
            memcpy(&hi[i], r.p + 8 + count * 8 + i * 4, 4);
        }
        if (tag == 113) [e setFragmentSamplerStates:items lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(index, count)];
        else [e setVertexSamplerStates:items lodMinClamps:lo lodMaxClamps:hi withRange:NSMakeRange(index, count)];
        break;
    }
    case 135: case 137: { /* {count, usage}, or {count, usage 16, stages 16}, then the resources */
        uint32_t count = U32(0);
        if (count > 256 || r.size < 8 + count * 4ull) break;
        __unsafe_unretained id<MTLResource> items[256];
        NSMutableArray *keep = [NSMutableArray new];
        uint32_t have = 0;
        for (uint32_t i = 0; i < count; i++) {
            id x = [self get:U32(8 + i * 4) task:task];
            if (!x || [x conformsToProtocol:@protocol(MTLHeap)]) continue;
            [keep addObject:x];
            items[have++] = x;
        }
        if (!have) break;
        if (tag == 135) [e useResources:items count:have usage:(MTLResourceUsage)U32(4)];
        else [e useResources:items count:have usage:(MTLResourceUsage)U16(4) stages:(MTLRenderStages)U16(6)];
        break;
    }
    case 165: { /* vertex buffers with stride: {index, count}, {ref, offset, stride}... */
        uint32_t index = U32(0), count = U32(4);
        if (count > 31 || r.size < 8 + count * 20ull) break;
        __unsafe_unretained id<MTLBuffer> buffers[31];
        id strong[31];
        NSUInteger offsets[31], strides[31];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 20) task:task];
            buffers[i] = strong[i];
            offsets[i] = (NSUInteger)U64(12 + i * 20);
            strides[i] = (NSUInteger)U64(20 + i * 20);
        }
        [e setVertexBuffers:buffers offsets:offsets attributeStrides:strides withRange:NSMakeRange(index, count)];
        break;
    }
    case 166: [e setVertexBufferOffset:(NSUInteger)U64(4) attributeStride:(NSUInteger)U64(12) atIndex:U32(0)]; break;
    case 101: {
        float c[4];
        memcpy(c, r.p, sizeof c);
        [e setBlendColorRed:c[0] green:c[1] blue:c[2] alpha:c[3]];
        break;
    }
    case 13: { /* {start 16, count 16, index ref, offset 16, instances 16, base instance 16, control points 16} */
        if (!tess_factors) break; /* Metal crashes without a factor buffer */
        id<MTLBuffer> b = [self get:U32(4) task:task];
        [e drawPatches:U16(14) patchStart:U16(0) patchCount:U16(2) patchIndexBuffer:b patchIndexBufferOffset:U16(8) instanceCount:U16(10) baseInstance:U16(12)];
        draws++;
        break;
    }
    case 12: { /* {start 64, count 64, index ref, offset 64, instances 64, base instance 64, control points 16} */
        if (!tess_factors) break;
        id<MTLBuffer> b = [self get:U32(16) task:task];
        [e drawPatches:U16(44) patchStart:(NSUInteger)U64(0) patchCount:(NSUInteger)U64(8) patchIndexBuffer:b patchIndexBufferOffset:(NSUInteger)U64(20)
         instanceCount:(NSUInteger)U64(28) baseInstance:(NSUInteger)U64(36)];
        draws++;
        break;
    }
    case 14: { /* {start 64, count 64, patch index ref, offset 64, control point index ref, offset 64, instances 64, base instance 64, control points 16} */
        if (!tess_factors) break;
        id<MTLBuffer> patches = [self get:U32(16) task:task], points = [self get:U32(28) task:task];
        if (points) [e drawIndexedPatches:U16(56) patchStart:(NSUInteger)U64(0) patchCount:(NSUInteger)U64(8) patchIndexBuffer:patches patchIndexBufferOffset:(NSUInteger)U64(20)
                  controlPointIndexBuffer:points controlPointIndexBufferOffset:(NSUInteger)U64(32) instanceCount:(NSUInteger)U64(40) baseInstance:(NSUInteger)U64(48)];
        draws++;
        break;
    }
    case 15: { /* {start 16, count 16, patch index ref, offset 16, control point index ref, offset 16, instances 16, base instance 16, control points 16} */
        if (!tess_factors) break;
        id<MTLBuffer> patches = [self get:U32(4) task:task], points = [self get:U32(10) task:task];
        if (points) [e drawIndexedPatches:U16(20) patchStart:U16(0) patchCount:U16(2) patchIndexBuffer:patches patchIndexBufferOffset:U16(8)
                  controlPointIndexBuffer:points controlPointIndexBufferOffset:U16(14) instanceCount:U16(16) baseInstance:U16(18)];
        draws++;
        break;
    }
    case 18: { /* {patch index ref, indirect ref, patch index offset 64, indirect offset 64, control points 16} */
        if (!tess_factors) break;
        id<MTLBuffer> patches = [self get:U32(0) task:task], indirect = [self get:U32(4) task:task];
        if (indirect) [e drawPatches:U16(24) patchIndexBuffer:patches patchIndexBufferOffset:(NSUInteger)U64(8) indirectBuffer:indirect indirectBufferOffset:(NSUInteger)U64(16)];
        draws++;
        break;
    }
    case 19: { /* {patch index ref, control point index ref, indirect ref, then their three offsets, 64, and control points 16} */
        if (!tess_factors) break;
        id<MTLBuffer> patches = [self get:U32(0) task:task], points = [self get:U32(4) task:task], indirect = [self get:U32(8) task:task];
        if (points && indirect) [e drawIndexedPatches:U16(36) patchIndexBuffer:patches patchIndexBufferOffset:(NSUInteger)U64(12) controlPointIndexBuffer:points
                                controlPointIndexBufferOffset:(NSUInteger)U64(20) indirectBuffer:indirect indirectBufferOffset:(NSUInteger)U64(28)];
        draws++;
        break;
    }
    case 1: /* {primitive, start 16, count 16} */
        [e drawPrimitives:(MTLPrimitiveType)U32(0) vertexStart:U16(4) vertexCount:U16(6)];
        draws++;
        break;
    case 3: /* {start, count, instances, primitive} */
        [e drawPrimitives:(MTLPrimitiveType)U16(6) vertexStart:U16(0) vertexCount:U16(2) instanceCount:U16(4)];
        draws++;
        break;
    case 7: { /* {primitive, index type, ref, count, offset} */
        id<MTLBuffer> b = [self get:U32(4) task:task];
        if (b) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexCount:U16(8) indexType:(MTLIndexType)U16(2) indexBuffer:b indexBufferOffset:U16(10)];
        draws++;
        break;
    }
    case 6: {
        id<MTLBuffer> b = [self get:U32(4) task:task];
        if (b) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexCount:(NSUInteger)U64(8) indexType:(MTLIndexType)U16(2) indexBuffer:b indexBufferOffset:(NSUInteger)U64(16)];
        draws++;
        break;
    }
    case 9: { /* {primitive, index type, ref, count 16, offset 16, instances 16} */
        id<MTLBuffer> b = [self get:U32(4) task:task];
        if (b) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexCount:U16(8) indexType:(MTLIndexType)U16(2) indexBuffer:b indexBufferOffset:U16(10) instanceCount:U16(12)];
        draws++;
        break;
    }
    case 8: { /* {primitive, index type, ref, count 64, offset 64, instances 64} */
        id<MTLBuffer> b = [self get:U32(4) task:task];
        if (b) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexCount:(NSUInteger)U64(8) indexType:(MTLIndexType)U16(2) indexBuffer:b indexBufferOffset:(NSUInteger)U64(16) instanceCount:(NSUInteger)U64(24)];
        draws++;
        break;
    }
    case 0: /* {primitive 32, start 64, count 64} */
        [e drawPrimitives:(MTLPrimitiveType)U32(0) vertexStart:(NSUInteger)U64(4) vertexCount:(NSUInteger)U64(12)];
        draws++;
        break;
    case 2: /* {start 64, count 64, instances 64, primitive} */
        [e drawPrimitives:(MTLPrimitiveType)U16(24) vertexStart:(NSUInteger)U64(0) vertexCount:(NSUInteger)U64(8) instanceCount:(NSUInteger)U64(16)];
        draws++;
        break;
    case 4: /* {start 64, count 64, instances 64, base instance 64, primitive} */
        [e drawPrimitives:(MTLPrimitiveType)U16(32) vertexStart:(NSUInteger)U64(0) vertexCount:(NSUInteger)U64(8) instanceCount:(NSUInteger)U64(16) baseInstance:(NSUInteger)U64(24)];
        draws++;
        break;
    case 5: /* {start, count, instances, base instance, primitive}, all 16 */
        [e drawPrimitives:(MTLPrimitiveType)U16(8) vertexStart:U16(0) vertexCount:U16(2) instanceCount:U16(4) baseInstance:U16(6)];
        draws++;
        break;
    case 10: case 28: { /* {primitive, index type, ref, offset 64, count 64, instances 64, base vertex 64, base instance 64} */
        id<MTLBuffer> b = [self get:U32(4) task:task];
        if (b) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexCount:(NSUInteger)U64(16) indexType:(MTLIndexType)U16(2) indexBuffer:b indexBufferOffset:(NSUInteger)U64(8)
                          instanceCount:(NSUInteger)U64(24) baseVertex:(NSInteger)U64(32) baseInstance:(NSUInteger)U64(40)];
        draws++;
        break;
    }
    case 11: case 29: { /* {primitive, index type, ref, offset 16, count 16, instances 16, base vertex 16, base instance 16}; 29's base vertex can be negative */
        id<MTLBuffer> b = [self get:U32(4) task:task];
        NSInteger base_vertex = tag == 29 ? (NSInteger)(int16_t)U16(14) : (NSInteger)U16(14);
        if (b) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexCount:U16(10) indexType:(MTLIndexType)U16(2) indexBuffer:b indexBufferOffset:U16(8)
                          instanceCount:U16(12) baseVertex:base_vertex baseInstance:U16(16)];
        draws++;
        break;
    }
    case 16: { /* {ref, primitive 16, 2 unused, offset 64} */
        id<MTLBuffer> b = [self get:U32(0) task:task];
        if (b) [e drawPrimitives:(MTLPrimitiveType)U16(4) indirectBuffer:b indirectBufferOffset:(NSUInteger)U64(8)];
        draws++;
        break;
    }
    case 17: { /* {primitive, index type, index ref, indirect ref, index offset 64, indirect offset 64} */
        id<MTLBuffer> index = [self get:U32(4) task:task], indirect = [self get:U32(8) task:task];
        if (index && indirect) [e drawIndexedPrimitives:(MTLPrimitiveType)U16(0) indexType:(MTLIndexType)U16(2) indexBuffer:index indexBufferOffset:(NSUInteger)U64(12)
                                          indirectBuffer:indirect indirectBufferOffset:(NSUInteger)U64(20)];
        draws++;
        break;
    }
    case 154: { /* {count, then a viewport and a render target offset for each view} */
        uint32_t count = U32(0);
        MTLVertexAmplificationViewMapping views[8];
        if (count == 0 || count > 8 || r.size < 4 + count * 8ull || ![e.device supportsVertexAmplificationCount:count]) break;
        for (uint32_t i = 0; i < count; i++) {
            views[i].viewportArrayIndexOffset = U32(4 + i * 8);
            views[i].renderTargetArrayIndexOffset = U32(8 + i * 8);
        }
        [e setVertexAmplificationCount:count viewMappings:views];
        break;
    }
    case 155: {
        MTLSize s;
        memcpy(&s, r.p, sizeof s);
        [e dispatchThreadsPerTile:s];
        break;
    }
    case 162: { /* threads per tile, then a tile region */
        MTLSize s;
        MTLRegion region;
        memcpy(&s, r.p, sizeof s);
        memcpy(&region, r.p + sizeof s, sizeof region);
        SEL sel = sel_registerName("dispatchThreadsPerTile:inRegion:");
        if ([(id)e respondsToSelector:sel]) ((void (*)(id, SEL, MTLSize, MTLRegion))objc_msgSend)(e, sel, s, region);
        else [e dispatchThreadsPerTile:s];
        break;
    }
    case 164: { /* where to write the tile size: {buffer ref, offset} */
        HvObject *o = [self object:U32(0) task:task];
        uint64_t off = U64(4);
        if (o && o->mapped && off + 4 <= o->length) {
            uint16_t dims[2] = {(uint16_t)e.tileWidth, (uint16_t)e.tileHeight};
            memcpy(o->mapped + off, dims, 4);
        }
        break;
    }
    default:
        [self complain:[NSString stringWithFormat:@"render command %u (%u bytes) skipped", tag, r.size]];
        break;
    }
}

/* Compute calls. Tags start at 200. */
- (void)compute:(id<MTLComputeCommandEncoder>)e tag:(uint32_t)tag rec:(Rec)r task:(uint32_t)task {
    if (!pipeline_set && (tag == 200 || tag == 202)) {
        /* The compute side of the dropped draw above: a dispatch with no pipeline leaves its
           target untouched, which is just as invisible without a line in the log. */
        [self complain:[NSString stringWithFormat:@"dispatch %u dropped: no pipeline in the encoder", tag]];
        return;
    }
    switch (tag) {
    case 209: {
        MTLRegion region;
        if (r.size >= sizeof region) {
            memcpy(&region, r.p, sizeof region);
            [e setStageInRegion:region];
        }
        break;
    }
    case 214: /* barriers: encoders here are in order, and each exec is waited for */
    case 215:
        [e memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
        break;
    case 212: {
        id f = [self get:U32(0) task:task];
        if (f) [e updateFence:f];
        break;
    }
    case 213: {
        id f = [self get:U32(0) task:task];
        if (f) [e waitForFence:f];
        break;
    }
    case 208: {
        id state = [self get:U32(0) task:task];
        if (state) [e setComputePipelineState:state];
        pipeline_set = state != nil;
        if (tracing) fprintf(stderr, "trace:  pipeline %u %s\n", U32(0), [objc_getAssociatedObject(state, "hvname") UTF8String]);
        break;
    }
    case 203: {
        uint32_t index = U32(0), count = U32(4);
        if (count > 31) break;
        __unsafe_unretained id<MTLBuffer> buffers[31];
        id strong[31];
        NSUInteger offsets[31];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 12) task:task];
            buffers[i] = strong[i];
            offsets[i] = (NSUInteger)U64(12 + i * 12);
        }
        if (tracing) for (uint32_t i = 0; i < count; i++) {
            id<MTLBuffer> x = strong[i];
            fprintf(stderr, "trace:  cbuf %u ref %u off %lu len %lu:", index + i, U32(8 + i * 12), (unsigned long)offsets[i], (unsigned long)x.length);
            if (x && x.storageMode != MTLStorageModePrivate && offsets[i] < x.length)
                for (NSUInteger k = 0; k < 96 && offsets[i] + k + 4 <= x.length; k += 4)
                    fprintf(stderr, " %08x", *(uint32_t *)((uint8_t *)x.contents + offsets[i] + k));
            fprintf(stderr, "\n");
        }
        [e setBuffers:buffers offsets:offsets withRange:NSMakeRange(index, count)];
        break;
    }
    case 207:
        if (tracing) fprintf(stderr, "trace:  cbuf %u offset now %llu\n", U32(0), (unsigned long long)U64(4));
        [e setBufferOffset:(NSUInteger)U64(4) atIndex:U32(0)];
        break;
    case 206: {
        uint32_t index = U32(0), count = U32(4);
        if (count > 128) break;
        __unsafe_unretained id<MTLTexture> items[128];
        id strong[128];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
        }
        if (tracing) for (uint32_t i = 0; i < count; i++) {
            id<MTLTexture> x = strong[i];
            HvObject *xo = [self object:U32(8 + i * 4) task:task];
            fprintf(stderr, "trace:  ctex %u ref %u %lux%lu fmt %lu type %u surface %s\n", index + i, U32(8 + i * 4), (unsigned long)x.width,
                    (unsigned long)x.height, (unsigned long)x.pixelFormat, xo ? xo->entry[0] & 0xff : 0, xo && xo->surface ? "yes" : "no");
        }
        [e setTextures:items withRange:NSMakeRange(index, count)];
        break;
    }
    case 204: {
        uint32_t index = U32(0), count = U32(4);
        if (count > 16) break;
        __unsafe_unretained id<MTLSamplerState> items[16];
        id strong[16];
        for (uint32_t i = 0; i < count; i++) {
            strong[i] = [self get:U32(8 + i * 4) task:task];
            items[i] = strong[i];
        }
        [e setSamplerStates:items withRange:NSMakeRange(index, count)];
        break;
    }
    case 211: [e setThreadgroupMemoryLength:(NSUInteger)U64(0) atIndex:U32(8)]; break;
    case 200: case 202: {
        MTLSize a, b;
        memcpy(&a, r.p, sizeof a), memcpy(&b, r.p + sizeof a, sizeof b);
        if (tracing) fprintf(stderr, "trace:  dispatch %u %lux%lux%lu by %lux%lux%lu\n", tag, (unsigned long)a.width, (unsigned long)a.height,
                             (unsigned long)a.depth, (unsigned long)b.width, (unsigned long)b.height, (unsigned long)b.depth);
        if (tag == 200) [e dispatchThreadgroups:a threadsPerThreadgroup:b];
        else [e dispatchThreads:a threadsPerThreadgroup:b];
        break;
    }
    case 216: /* {width, height} of the imageblock, 32x32 from macOS 27's glass and blur kernels: without it their
                 imageblock memory is undefined, and toolbars came out black with coloured blocks */
        if (r.size >= 8 && U32(0) && U32(4) && U32(0) <= 256 && U32(4) <= 256) [e setImageblockWidth:U32(0) height:U32(4)];
        break;
    case 219: /* not a command the framework knows either, though the guest sends it */
        break;
    default:
        [self complain:[NSString stringWithFormat:@"compute command %u (%u bytes) skipped", tag, r.size]];
        break;
    }
}

/* A blit that reads a private copy before its rows were ever read in takes undefined private Metal memory, and
   whatever comes out of it lands in the guest's own bytes: the rainbow, in a buffer the screen is built from. */
- (void)blitSource:(uint32_t)ref task:(uint32_t)task {
    HvObject *o = [self object:ref task:task];
    while (o && !o->copied_rows) o = o->parent;
    if (!o || !o->object || o->host_valid || (o->guest_stale && o->gpu_wrote)) return;
    static int told;
    if (told++ < 20)
        [self complain:[NSString stringWithFormat:@"blit reads ref %u (%lux%lu format %lu): its private copy was never filled", ref,
                                                 (unsigned long)[(id<MTLTexture>)o->object width], (unsigned long)[(id<MTLTexture>)o->object height],
                                                 (unsigned long)[(id<MTLTexture>)o->object pixelFormat]]];
}

/* A blit that writes a private copy is the GPU putting its own bytes there (see gpu_wrote). */
- (void)blitWrote:(uint32_t)ref task:(uint32_t)task {
    HvObject *o = [self object:ref task:task];
    while (o && !o->copied_rows) o = o->parent;
    if (o) o->gpu_wrote = YES;
}

/* Blit calls. Tags start at 300. */
- (void)blit:(id<MTLBlitCommandEncoder>)e tag:(uint32_t)tag rec:(Rec)r task:(uint32_t)task {
    switch (tag) {
    case 316: {
        id f = [self get:U32(0) task:task];
        if (f) [e updateFence:f];
        break;
    }
    case 317: {
        id f = [self get:U32(0) task:task];
        if (f) [e waitForFence:f];
        break;
    }
    case 300: { /* buffer to texture */
        id<MTLBuffer> b = [self get:U32(0) task:task];
        id<MTLTexture> t = [self get:U32(4) task:task];
        if (!b || !t) break;
        MTLSize size;
        MTLOrigin origin;
        memcpy(&size, r.p + 0x20, sizeof size), memcpy(&origin, r.p + 0x38, sizeof origin);
        [self blitWrote:U32(4) task:task];
        [e copyFromBuffer:b sourceOffset:(NSUInteger)U64(8) sourceBytesPerRow:(NSUInteger)U64(0x10) sourceBytesPerImage:(NSUInteger)U64(0x18) sourceSize:size
                toTexture:t destinationSlice:U16(0x50) destinationLevel:U16(0x52) destinationOrigin:origin options:(MTLBlitOption)U32(0x54)];
        break;
    }
    case 301: { /* buffer to buffer */
        id<MTLBuffer> a = [self get:U32(0) task:task], b = [self get:U32(4) task:task];
        if (a && b) [e copyFromBuffer:a sourceOffset:(NSUInteger)U64(8) toBuffer:b destinationOffset:(NSUInteger)U64(0x10) size:(NSUInteger)U64(0x18)];
        break;
    }
    case 302: { /* texture to buffer */
        id<MTLTexture> t = [self get:U32(0) task:task];
        id<MTLBuffer> b = [self get:U32(4) task:task];
        if (!b || !t) break;
        MTLOrigin origin;
        MTLSize size;
        memcpy(&origin, r.p + 8, sizeof origin), memcpy(&size, r.p + 0x20, sizeof size);
        [self blitSource:U32(0) task:task];
        [e copyFromTexture:t sourceSlice:U16(0x50) sourceLevel:U16(0x52) sourceOrigin:origin sourceSize:size toBuffer:b
            destinationOffset:(NSUInteger)U64(0x38) destinationBytesPerRow:(NSUInteger)U64(0x40) destinationBytesPerImage:(NSUInteger)U64(0x48) options:(MTLBlitOption)U16(0x54)];
        break;
    }
    case 303: { /* texture to texture */
        id<MTLTexture> a = [self get:U32(0) task:task], b = [self get:U32(4) task:task];
        if (!a || !b) break;
        MTLOrigin from, to;
        MTLSize size;
        memcpy(&from, r.p + 8, sizeof from), memcpy(&size, r.p + 0x20, sizeof size), memcpy(&to, r.p + 0x38, sizeof to);
        [self blitSource:U32(0) task:task];
        [self blitWrote:U32(4) task:task];
        [e copyFromTexture:a sourceSlice:U16(0x50) sourceLevel:U16(0x52) sourceOrigin:from sourceSize:size
                 toTexture:b destinationSlice:U16(0x54) destinationLevel:U16(0x56) destinationOrigin:to];
        break;
    }
    case 306: { /* fill: {ref, location, length, value} */
        id<MTLBuffer> b = [self get:U32(0) task:task];
        if (b) [e fillBuffer:b range:NSMakeRange((NSUInteger)U64(4), (NSUInteger)U64(12)) value:r.p[20]];
        break;
    }
    case 307: {
        id<MTLTexture> t = [self get:U32(0) task:task];
        if (!t) break;
        [self blitWrote:U32(0) task:task]; /* the GPU writes every level but the first */
        [e generateMipmapsForTexture:t];
        break;
    }
    case 308: case 309: case 310: case 311: case 314: case 315: /* hints, and syncing memory Apple GPUs share */
        break;
    default:
        [self complain:[NSString stringWithFormat:@"blit command %u (%u bytes) skipped", tag, r.size]];
        break;
    }
}

/* What the guest asks about objects, answered in its own buffers: tags start at
   450, {ref, buffer ref, offset}. The guest's Metal puts these real host values
   into its argument buffers. */
- (void)info:(uint32_t)tag rec:(Rec)r task:(uint32_t)task {
    uint32_t ref = U32(0), bufref = U32(4);
    uint64_t off = U64(8);
    if (tag == 451 || tag == 469) { /* how big a texture would be in a heap: {description, buffer ref, offset} */
        uint32_t at = tag == 451 ? 0x20 : 0x28;
        if (r.size < at + 12) return;
        MTLTextureDescriptor *t = tag == 451 ? descriptor_v1(r.p) : descriptor_v2(r.p);
        HvObject *to = [self object:U32(at) task:task];
        refresh_pages(self, task, to);
        uint64_t where = U64(at + 4);
        if (!to || !to->mapped || where + 16 > to->length) { [self complain:@"heap size query: no buffer"]; return; }
        MTLSizeAndAlign sa = [device heapTextureSizeAndAlignWithDescriptor:t];
        uint64_t v[2] = {sa.size, sa.align};
        memcpy(to->mapped + where, v, 16);
        return;
    }
    if (tag == 460) { /* an object's identifier: {ref, kind, buffer ref, offset} */
        bufref = U32(8);
        off = U64(12);
    }
    HvObject *to = [self object:bufref task:task];
    if (to) refresh_pages(self, task, to);
    uint8_t *out = to && to->mapped && off + 28 <= to->length ? to->mapped + off : NULL;
    id obj = [self get:ref task:task];
    if (!out || !obj) {
        [self complain:[NSString stringWithFormat:@"info %u: ref %u buffer %u (%s, %llu bytes) offset %llu: %s", tag, ref, bufref,
                        !to ? "unknown" : to->mapped ? "mapped" : "not mapped", to ? to->length : 0, off, out ? "no object" : "no buffer"]];
        return;
    }
    SEL index_sel = sel_registerName("resourceIndex");
    uint64_t index = [obj respondsToSelector:index_sel] ? ((uint64_t (*)(id, SEL))objc_msgSend)(obj, index_sel) : 0;
    switch (tag) {
    case 460: {
        SEL sel = sel_registerName("uniqueIdentifier");
        uint64_t v = [obj respondsToSelector:sel] ? ((uint64_t (*)(id, SEL))objc_msgSend)(obj, sel) : (uint64_t)(uintptr_t)obj;
        memcpy(out, &v, 8);
        break;
    }
    case 457: { /* render pipeline: {max threads, imageblock length, tile match, indirect} */
        id<MTLRenderPipelineState> p = obj;
        uint32_t v[2] = {(uint32_t)p.maxTotalThreadsPerThreadgroup, (uint32_t)p.imageblockSampleLength};
        memcpy(out, v, 8);
        out[8] = p.threadgroupSizeMatchesTileSize, out[9] = p.supportIndirectCommandBuffers;
        break;
    }
    case 450: { /* compute pipeline */
        id<MTLComputePipelineState> p = obj;
        uint64_t v[3] = {p.maxTotalThreadsPerThreadgroup, p.threadExecutionWidth, p.staticThreadgroupMemoryLength};
        memcpy(out, v, 24);
        out[24] = p.supportIndirectCommandBuffers;
        break;
    }
    case 463: { /* heap: where the whole of it is */
        id<MTLHeap> h = obj;
        HvObject *ho = [self object:ref task:task];
        uint64_t a = ho && ho->heap_whole ? ho->heap_whole.gpuAddress : 0;
        (void)h;
        memcpy(out, &a, 8);
        break;
    }
    case 461: { /* buffer */
        uint64_t a = [(id<MTLBuffer>)obj gpuAddress];
        memcpy(out, &a, 8);
        break;
    }
    case 462: case 464: case 466: case 467: case 468: { /* texture, sampler, render, compute, depth-stencil */
        MTLResourceID id_ = ((MTLResourceID (*)(id, SEL))objc_msgSend)(obj, @selector(gpuResourceID));
        memcpy(out, &id_, 8);
        memcpy(out + 8, &index, 8);
        break;
    }
    default:
        [self complain:[NSString stringWithFormat:@"info command %u (%u bytes) skipped", tag, r.size]];
        break;
    }
}

/* One exec: {task, resources, buffers}, {ref, flags} per resource, {offset, length} per buffer. */
/* Commits without waiting: the next batch can be encoded while the GPU does this one. */
- (void)commit:(id<MTLCommandBuffer>)cb channel:(uint32_t)ch stamp:(uint32_t)stamp complete:(BOOL)complete {
    static int sync = -1; /* HV_PVG_SYNC: wait for the GPU after every batch */
    if (sync < 0) sync = getenv("HV_PVG_SYNC") != NULL;
    HvPvgLite *l = lite;
    atomic_fetch_add(&inflight, 1);
    dispatch_group_enter(completions);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
        if (done.error) {
            self->failed++;
            fprintf(stderr, "hengevm: pvg-metal: command buffer: %s\n", done.error.localizedDescription.UTF8String);
        }
        if (complete) hv_pvg_lite_complete(l, ch, stamp);
        atomic_fetch_sub(&self->inflight, 1);
        dispatch_group_leave(self->completions);
    }];
    [cb commit];
    last_cb = cb;
    if (sync) [cb waitUntilCompleted];
}

/* A command that used the GPU not at all, or waited for by others: its stamp after everything before it. */
- (void)finishChannel:(uint32_t)ch stamp:(uint32_t)stamp {
    if (atomic_load(&inflight) == 0) {
        hv_pvg_lite_complete(lite, ch, stamp);
        return;
    }
    [self commit:[queue commandBuffer] channel:ch stamp:stamp complete:YES];
}

/* Returns YES if the GPU's completion gives the stamp back. */
- (BOOL)exec:(const uint32_t *)a length:(uint32_t)len channel:(uint32_t)ch stamp:(uint32_t)stamp {
    uint32_t task = a[0], nres = a[1], nbuf = a[2];
    if (12 + nres * 8ull + nbuf * 16ull > len) { /* never quietly: a lost job is a frame that never gets drawn */
        [self complain:[NSString stringWithFormat:@"exec of %u bytes dropped: task %u, %u resources, %u buffers", len, task, nres, nbuf]];
        return NO;
    }
    const uint32_t *res = a + 3;
    const uint8_t *bufs = (const uint8_t *)(res + nres * 2);
    tracing = hv_pvg_trace_on() != 0;
    /* A trace is for one moment, not a session: 4000 lines is a few frames, so a Documents/trace-on left behind
       cannot fill the log. */
    static uint32_t traced;
    if (tracing && traced++ >= 4000) tracing = NO;
    if (tracing) fprintf(stderr, "trace: exec task %u, %u resources, %u buffers\n", task, nres, nbuf);
    double t_begin = now_seconds();
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = nil;
    BOOL sync_after = NO;
    BOOL tally = nres && getenv("HV_PVG_TALLY") != NULL;
    uint64_t capture = hv_scroll_trace_active(), first_fallback = 0;
    /* A private copy of a surface's rows is a snapshot, and the guest goes on drawing into that surface through
       its own mapping: another texture, another view, WindowServer's own pass. None of them tells this texture,
       and guest memory is the copy they all share, so it is compared with what the last read took (a sample of
       it, at most twenty times a second) and the rows are read again when it differs. Without this the copy
       keeps whatever it caught before the guest drew: the magenta clear behind a close button, the desktop
       picture's square. */
    double now = now_seconds();
    for (HvObject *o in copied) {
        if (!o->guest_backed || !o->rows_from || !o->rows_from.contents) continue;
        if (o->guest_stale) continue; /* the GPU's copy is newer, and goes back to memory at the end of this exec */
        /* A texture over a buffer whose guest pages were remapped has a buffer that is no longer that memory: it is
           made again on its next use (object:), and until then its rows_from is not what the guest sees. */
        if (o->follows && o->follows->generation != o->follows_generation) continue;
        id<MTLTexture> tex = o->object;
        if (!tex || tex.sampleCount > 1 || tex.isFramebufferOnly) continue;
        /* Twenty checks a second for a picture, two for something as big as a desktop picture: each change costs
           the whole of it in a blit, and a moving one at 20 Hz would cost more than the frame it is in. */
        double every = o->length > (8u << 20) ? 0.5 : 0.05;
        if (o->host_valid && now - o->rows_checked < every) continue;
        uint64_t step = o->length / 65536;
        step = step < 64 ? 64 : step > 4096 ? 4096 : step;
        uint64_t hash = hash_sample((const uint8_t *)o->rows_from.contents, o->length, step);
        o->rows_checked = now;
        if (o->host_valid && hash == o->rows_hash) continue;
        if ([self page:o toGuest:NO task:task blit:&blit commandBuffer:cb]) {
            o->rows_hash = hash;
            o->host_valid = YES;
            o->rows_written = guest_writes;
            row_uploads++;
        }
    }
    for (uint32_t i = 0; i < nres; i++) {
        HvObject *o = [self object:res[i * 2] task:task];
        if (!o) continue;
        if (o->mapped && page_check_due(o, &o->pages_checked)) refresh_pages(self, task, o);
        /* A surface's pages are the mapper descriptor's list, read once at build, and the page check
           above compares the guest's page table with the object's own list — for a surface those
           agree whatever the guest has done, so a backing re-materialised at other physical pages
           (an IOSurface gone volatile under memory pressure) kept its stale alias: the static menu
           bar and the pmap panics of the 469cb68 log. The list is re-read here, at the same
           interval, and re-mapped when it differs (refresh_surface_list). */
        if (o->surface && page_check_due(o->surface, &o->surface->surface_list_checked))
            refresh_surface_list(self, o->surface->mapping, o->surface);
        if (o->surface && o->surface->iosurface && page_check_due(o->surface, &o->surface->iosurface_checked)) {
            if (capture && !first_fallback) first_fallback = hv_scroll_trace_now();
            sync_iosurface(device, o->surface, cb, &blit);
        }
        if (tally && (o->entry[0] & 0xff) == OBJ_MAPPED_TEXTURE) {
            static uint32_t seen[256];
            uint32_t f = res[i * 2 + 1] & 0xff, key = res[i * 2] & 0xff;
            if (seen[key] != f + 1) {
                seen[key] = f + 1;
                fprintf(stderr, "pvgres task %u ref %u mapped flags %x\n", task, res[i * 2], res[i * 2 + 1]);
            }
        }
        if (res[i * 2 + 1] & 1) o->guest_stale = NO, o->host_valid = NO; /* the guest wrote it */
        /* A private copy is read again once anything has put new bytes in the guest's memory (a hand-back from
           another texture over the same buffer, say): what memory holds is what every other view of it sees. */
        if (o->copied_rows && !o->guest_stale && o->rows_written != guest_writes) o->host_valid = NO;
        if (o->guest_backed && !o->host_valid) {
            /* Only when the GPU has actually written it: a copy marked stale that never got a byte holds undefined
               private Metal memory, and calling that valid is the rainbow (a blit out of one even puts it into the
               guest's own buffer, where every later view of it reads it back). */
            if (o->guest_stale && o->gpu_wrote) o->host_valid = YES; /* the GPU's copy is the newer one: nothing to read */
            else {
                BOOL moved = [self page:o toGuest:NO task:task blit:&blit commandBuffer:cb];
                if (moved && o->copied_rows) o->rows_written = guest_writes, row_uploads++;
                if (moved) o->host_valid = YES;
                else if (o->copied_rows && !o->rows_missing) {
                    o->rows_missing = YES;
                    fprintf(stderr, "hengevm: pvg-metal: private copy of format %lu row %llu waits: no guest bytes to read yet\n",
                            (unsigned long)[(id<MTLTexture>)o->object pixelFormat],
                            (unsigned long long)(o->tex_layout ? *(const uint64_t *)(o->tex_layout + 0x10) : 0));
                }
            }
        }
        if (res[i * 2 + 1] & 4) sync_after = YES;
    }
    if (capture) hv_scroll_trace_batch(capture, first_fallback);
    [blit endEncoding];
    /* Bit 1: this exec writes it, so the guest's copy is out of date from here on. Never
       upload that over what the GPU drew: mostly zeros, which show as black boxes. */
    for (uint32_t i = 0; i < nres; i++)
        if (res[i * 2 + 1] & 2) { /* and what it is made from: a texture in a heap is the heap's bytes */
            for (HvObject *o = [self object:res[i * 2] task:task]; o; o = o->parent) o->guest_stale = YES;
        }
    id e = nil; /* the open encoder */
    uint32_t etype = 0;
    drawn_count = 0;
    for (uint32_t b = 0; b < nbuf; b++) {
        uint64_t off, blen;
        memcpy(&off, bufs + b * 16, 8);
        memcpy(&blen, bufs + b * 16 + 8, 8);
        if (blen > (64u << 20) || blen < 8) continue;
        NSMutableData *copy = [NSMutableData dataWithLength:(NSUInteger)blen];
        if (hv_pvg_lite_task_read(lite, task, off, copy.mutableBytes, (uint32_t)blen)) { [self complain:@"command buffer unreadable"]; continue; }
        const uint8_t *p = copy.bytes, *end = p + blen;
        uint32_t seglen, info;
        memcpy(&seglen, p, 4), memcpy(&info, p + 4, 4);
        p += 8;
        if ((info & 0xff) == 5) { /* protection options, then the real header */
            p += 8;
            if (p + 8 > end) continue;
            memcpy(&seglen, p, 4), memcpy(&info, p + 4, 4);
            p += 8;
        }
        uint32_t type = info & 0xff, cont = (info >> 8) & 0xff, more = (info >> 16) & 0xff;
        if (p + seglen < end) end = p + seglen;
        if (!cont && e) { [e endEncoding]; e = nil; }
        if (type > 2) {
            const uint8_t *q = p;
            while (q + 8 <= end) {
                uint32_t tag = *(const uint32_t *)q, sz = *(const uint32_t *)(q + 4);
                if (sz < 8 || q + sz > end) break;
                Rec r = {q + 8, sz - 8};
                if (type == 4) [self info:tag rec:r task:task];
                else [self complain:[NSString stringWithFormat:@"encoder type %u command %u (%u bytes) skipped", type, tag, sz]];
                q += sz;
            }
            continue;
        }
        if (!e && type == 1) e = [cb computeCommandEncoder], pipeline_set = NO;
        if (!e && type == 2) e = [cb blitCommandEncoder];
        etype = type;
        @try {
            while (p + 8 <= end) {
                uint32_t tag, size;
                memcpy(&tag, p, 4), memcpy(&size, p + 4, 4);
                if (size < 8 || p + size > end) break;
                Rec r = {p + 8, size - 8};
                if (etype == 0 && tag >= 30 && tag <= 36) { /* these describe the pass that follows */
                    if (tag == 30 && size >= 12) pre_raster_samples = U32(0);
                    else if (tag == 34 && size >= 12) pre_imageblock = U32(0);
                    else if (tag == 35 && size >= 12) pre_threadgroup = U32(0);
                    else if (tag == 36 && size >= 12) pre_tile_w = U32(0) & 0xffff, pre_tile_h = U32(0) >> 16;
                    else if (tag == 33 || tag == 32) [self complain:[NSString stringWithFormat:@"pass description %u (%u bytes) not done", tag, size]];
                } else if (etype == 0 && tag == 26) {
                    if (e) [e endEncoding];
                    e = [self beginPass:r task:task commandBuffer:cb];
                    pipeline_set = NO, tess_factors = NO;
                } else if (e) {
                    if (etype == 0) [self render:e tag:tag rec:r task:task];
                    else if (etype == 1) [self compute:e tag:tag rec:r task:task];
                    else [self blit:e tag:tag rec:r task:task];
                }
                p += size;
            }
        } @catch (NSException *x) {
            [self complain:[NSString stringWithFormat:@"exception: %@", x.reason]];
            failed++;
        }
        if (!more && e) { [e endEncoding]; e = nil; }
    }
    if (e) [e endEncoding];
    if (sync_after) { /* the guest wants these back as soon as this is done */
        id<MTLBlitCommandEncoder> back = nil;
        for (uint32_t i = 0; i < nres; i++) {
            if (!(res[i * 2 + 1] & 4)) continue;
            HvObject *o = [self object:res[i * 2] task:task];
            if (!o || !o->guest_backed) continue;
            [self page:o toGuest:YES task:task blit:&back commandBuffer:cb];
            o->guest_stale = NO;
            if (o->copied_rows) o->rows_written = ++guest_writes;
        }
        [back endEncoding];
    }
    /* A private copy holds what a pass drew until its rows go back to the guest's memory, and every other view of
       that buffer (another texture in this task, or one in the task that composites it) reads memory, not this
       texture. A pass that wrote one hands its rows back here rather than only when the guest later asks for them:
       until it does, the buffer still holds the guest's magenta clear, which the screen shows as a purple region
       where the pass drew (the close button, a wallpaper's picture). */
    {
        id<MTLBlitCommandEncoder> back = nil;
        for (uint32_t i = 0; i < drawn_count; i++) { /* what this exec's passes drew into */
            HvObject *o = drawn[i];
            if (!o->guest_backed || !o->host_valid) continue;
            [self page:o toGuest:YES task:task blit:&back commandBuffer:cb];
            o->guest_stale = NO;
            o->rows_written = ++guest_writes;
            row_handbacks++;
        }
        for (uint32_t i = 0; i < nres; i++) { /* and anything else it wrote, a storage texture say */
            if (!(res[i * 2 + 1] & 2)) continue;
            HvObject *o = [self object:res[i * 2] task:task];
            while (o && !o->copied_rows) o = o->parent; /* a view of one writes through it */
            if (!o || !o->guest_backed || !o->guest_stale) continue;
            [self page:o toGuest:YES task:task blit:&back commandBuffer:cb];
            o->guest_stale = NO;
            o->rows_written = ++guest_writes;
            row_handbacks++;
        }
        [back endEncoding];
    }
    double t1 = now_seconds();
    [self commit:cb channel:ch stamp:stamp complete:YES];
    double t2 = now_seconds();
    encode_time += t1 - t_begin, gpu_wait_time += t2 - t1;
    if (++execs % 2000 == 0) {
        static double t0;
        if (!t0) t0 = now_seconds();
        os_unfair_lock_lock(&surface_lock);
        double setup_time = surface_time;
        uint64_t setups = surface_setups, setup_remaps = surface_remaps, pool_hits = surface_pool_hits,
                 pool_parks = surface_pool_parks, defers = surface_defers;
        surface_time = 0;
        surface_setups = surface_remaps = surface_pool_hits = surface_pool_parks = surface_defers = 0;
        os_unfair_lock_unlock(&surface_lock);
        fprintf(stderr, "hengevm: pvg-metal: %llu execs, %llu draws, %llu failed, %llu synced, %llu remaps, %llu row hand-backs, %llu row uploads, %llu surface mappings, %.0f s; encoding %.2f s, waiting for the GPU %.2f s, surface setup %.2f s in %llu (remaps %llu, pooled %llu, parked %llu, deferred %llu)\n",
                (unsigned long long)execs, (unsigned long long)draws, (unsigned long long)failed, (unsigned long long)synced,
                (unsigned long long)remaps, (unsigned long long)row_handbacks, (unsigned long long)row_uploads,
                (unsigned long long)surfaces_mapped, now_seconds() - t0, encode_time, gpu_wait_time,
                setup_time, (unsigned long long)setups, (unsigned long long)setup_remaps,
                (unsigned long long)pool_hits, (unsigned long long)pool_parks, (unsigned long long)defers);
        encode_time = gpu_wait_time = 0;
    }
    return YES;
}

/* Every possible half-float value to a display byte, as the screen would show it in the current mode (see hv_half_mode). */
static const uint8_t *half_to_byte(void) {
    static uint8_t tables[2][65536];
    static dispatch_once_t once[2];
    int mode = hv_half_mode_get();
    dispatch_once(&once[mode], ^{
        for (uint32_t i = 0; i < 65536; i++) {
            uint16_t bits = (uint16_t)i;
            __fp16 h;
            memcpy(&h, &bits, 2);
            float v = h;
            tables[mode][i] = !(v > 0) ? 0 : v >= 1 ? 255 : (uint8_t)(hv_half_shown(v, mode) * 255.0f + 0.5f);
        }
    });
    return tables[mode];
}

static id cursor_image_from_bgra(const uint8_t *bits, size_t w, size_t h, size_t stride) {
    NSData *data = [NSData dataWithBytes:bits length:stride * h];
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGImageRef image = CGImageCreate(w, h, 8, 32, stride, cs, kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst,
                                     provider, NULL, false, kCGRenderingIntentDefault);
    CGColorSpaceRelease(cs);
    CGDataProviderRelease(provider);
    return CFBridgingRelease(image);
}

/* Op 4: a new pointer image in the kernel task's memory, premultiplied BGRA:
   {port, 0, offset, mapped length, stride, width, height, hot x, hot y, sum}. */
- (void)cursorGlyph:(const uint32_t *)a length:(uint32_t)n {
    if (n < 0x2c) return;
    uint64_t off, stride;
    memcpy(&off, a + 2, 8), memcpy(&stride, a + 6, 8);
    uint16_t w, h, hx, hy;
    memcpy(&w, (const uint8_t *)a + 0x20, 2), memcpy(&h, (const uint8_t *)a + 0x22, 2);
    memcpy(&hx, (const uint8_t *)a + 0x24, 2), memcpy(&hy, (const uint8_t *)a + 0x26, 2);
    if (!w || !h || w > 512 || h > 512 || stride < (uint64_t)w * 4 || stride > 8192) return;
    uint8_t *bits = malloc((size_t)stride * h);
    if (hv_pvg_lite_task_read(lite, 0, off, bits, (uint32_t)stride * h)) {
        free(bits);
        [self complain:@"pointer image unreadable"];
        return;
    }
    free(cursor);
    MTLTextureDescriptor *ct = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    ct.storageMode = MTLStorageModeShared;
    id<MTLTexture> glyph = [device newTextureWithDescriptor:ct];
    [glyph replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:bits bytesPerRow:(NSUInteger)stride];
    id image = separate_cursor ? cursor_image_from_bgra(bits, w, h, (size_t)stride) : nil;
    os_unfair_lock_lock(&screen_lock);
    cursor = bits, cursor_w = w, cursor_h = h, cursor_stride = (uint32_t)stride, cursor_hot_x = hx, cursor_hot_y = hy;
    cursor_tex = glyph;
    cursor_image = image;
    os_unfair_lock_unlock(&screen_lock);
    if (getenv("HV_PVG_CURSOR_LOG")) fprintf(stderr, "pvgcursor glyph %ux%u hot %d,%d stride %u first alpha %u\n", w, h, hx, hy, (uint32_t)stride, bits[(size_t)(h / 2) * stride + (size_t)(w / 2) * 4 + 3]);
    [self drawCursor];
}

- (BOOL)hasDisplayLayer {
    os_unfair_lock_lock(&screen_lock);
    BOOL attached = layer != nil;
    os_unfair_lock_unlock(&screen_lock);
    return attached;
}

/* Blends a cursor bitmap onto a w x h BGRA buffer showing the screen rectangle rx, ry,
   rw, rh (each a share of the screen, 0..1), scaling position, hot spot, and size from
   the display mode's pixel grid to the buffer's pixel grid. Returns 1 if drawn. */
static int blend_cursor_region(uint8_t *bgra, uint32_t w, uint32_t h, uint32_t where, const uint8_t *src_bgra,
                               uint32_t cw0, uint32_t ch0, uint32_t src_stride, int hx, int hy,
                               float rx, float ry, float rw, float rh,
                               int *out_x0, int *out_y0, int *out_x1, int *out_y1) {
    if (!bgra || !src_bgra || !w || !h || !cw0 || !ch0 || where == 0xffffffff) return 0;
    uint32_t mw = 0, mh = 0;
    hv_pvg_lite_mode(&mw, &mh);
    if (!mw) mw = w;
    if (!mh) mh = h;
    const float kx = (float)w / (rw * (float)mw);
    const float ky = (float)h / (rh * (float)mh);
    const float scale = (float)cursor_scale();
    int x = (int)lrintf(((float)(where & 0xffff) - (float)hx * scale - rx * (float)mw) * kx);
    int y = (int)lrintf(((float)(where >> 16) - (float)hy * scale - ry * (float)mh) * ky);
    int cw = (int)lrintf((float)cw0 * scale * kx);
    int ch = (int)lrintf((float)ch0 * scale * ky);
    if (cw <= 0 || ch <= 0) return 0;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + cw > (int)w ? (int)w : x + cw, y1 = y + ch > (int)h ? (int)h : y + ch;
    if (x1 <= x0 || y1 <= y0) return 0;
    for (int py = y0; py < y1; py++) {
        uint32_t sy = (uint32_t)(((uint64_t)(py - y) * ch0) / (uint32_t)ch);
        if (sy >= ch0) sy = ch0 - 1;
        const uint8_t *row = src_bgra + (size_t)sy * src_stride;
        uint8_t *dst = bgra + (size_t)py * w * 4 + (size_t)x0 * 4;
        for (int px = x0; px < x1; px++, dst += 4) {
            uint32_t sx = (uint32_t)(((uint64_t)(px - x) * cw0) / (uint32_t)cw);
            if (sx >= cw0) sx = cw0 - 1;
            const uint8_t *src = row + (size_t)sx * 4;
            uint32_t keep = 255u - src[3];
            for (int c = 0; c < 3; c++) {
                uint32_t v = src[c] + (dst[c] * keep + 127) / 255;
                dst[c] = (uint8_t)(v > 255 ? 255 : v);
            }
        }
    }
    if (out_x0) *out_x0 = x0, *out_y0 = y0, *out_x1 = x1, *out_y1 = y1;
    return 1;
}

/* Blends a cursor bitmap onto a w x h BGRA buffer showing the whole screen, scaling
   position, hot spot, and size from the display mode's pixel grid to the buffer's pixel
   grid. Returns 1 if drawn. */
static int blend_cursor(uint8_t *bgra, uint32_t w, uint32_t h, uint32_t where, const uint8_t *src_bgra,
                        uint32_t cw0, uint32_t ch0, uint32_t src_stride, int hx, int hy,
                        int *out_x0, int *out_y0, int *out_x1, int *out_y1) {
    return blend_cursor_region(bgra, w, h, where, src_bgra, cw0, ch0, src_stride, hx, hy,
                               0, 0, 1, 1, out_x0, out_y0, out_x1, out_y1);
}

/* Puts back what the pointer covered, and draws it where the shared page says it is now. */
- (void)drawCursor {
    if ([self hasDisplayLayer]) {
        [self screenChanged];
        return;
    }
    if (!frame || !base) return;
    uint32_t w = frame_w, h = frame_h;
    for (int y = drawn_y; y < drawn_y + drawn_h; y++) memcpy(frame + (size_t)y * w * 4 + (size_t)drawn_x * 4, base + (size_t)y * w * 4 + (size_t)drawn_x * 4, (size_t)drawn_w * 4);
    drawn_w = drawn_h = 0;
    const uint8_t *page = hv_pvg_lite_display_page(lite);
    if (!page || !cursor || !(cursor_shown || page[0xe04])) return;
    uint32_t where = __atomic_load_n((const uint32_t *)(page + 0xe00), __ATOMIC_ACQUIRE);
    if (getenv("HV_PVG_CURSOR_LOG")) {
        static uint32_t last;
        if (where != last) fprintf(stderr, "pvgcursor at %u,%u shown %d flag %d\n", where & 0xffff, where >> 16, cursor_shown, page[0xe04]);
        last = where;
    }
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    if (blend_cursor(frame, w, h, where, cursor, cursor_w, cursor_h, cursor_stride,
                     cursor_hot_x, cursor_hot_y, &x0, &y0, &x1, &y1)) {
        drawn_x = x0, drawn_y = y0, drawn_w = x1 - x0, drawn_h = y1 - y0;
    }
}

static NSString *const screen_shaders = @"#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct V { float4 at [[position]]; float2 uv; };\n"
    "vertex V screen_v(uint i [[vertex_id]], constant float4 &rect [[buffer(0)]]) {\n"
    "  float2 c = float2(i & 1, (i >> 1) & 1);\n"
    "  V o; o.at = float4(rect.xy + c * rect.zw, 0, 1); o.uv = float2(c.x, 1 - c.y); return o; }\n"
    "fragment float4 screen_plain(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  return float4(t.sample(s, v.uv).rgb, 1); }\n"
    "fragment float4 screen_linear(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant uint &mode [[buffer(0)]]) {\n"
    "  float3 c = saturate(t.sample(s, v.uv).rgb);\n"
    "  if (mode == 1) c = select(1.055 * powr(c, 1.0 / 2.4) - 0.055, c * 12.92, c <= 0.0031308);\n"
    "  return float4(c, 1); }\n"
    "fragment float4 screen_cursor(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
    "  return t.sample(s, v.uv); }\n"
    /* A piece of the screen (uv: x, y, width, height, each a share of it) drawn into the
       texture the crop reads, with the same half-float conversion as the screen itself. */
    "vertex V screen_region_v(uint i [[vertex_id]], constant float4 &uv [[buffer(0)]]) {\n"
    "  float2 c = float2(i & 1, (i >> 1) & 1);\n"
    "  V o; o.at = float4(c * 2 - 1, 0, 1); o.uv = float2(uv.x + c.x * uv.z, uv.y + (1 - c.y) * uv.w); return o; }\n"
    "fragment float4 screen_region(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]], constant uint &mode [[buffer(0)]]) {\n"
    "  float3 c = saturate(t.sample(s, v.uv).rgb);\n"
    "  if (mode == 1) c = select(1.055 * powr(c, 1.0 / 2.4) - 0.055, c * 12.92, c <= 0.0031308);\n"
    "  return float4(c, 1); }\n";

- (BOOL)prepareScreenForLayer:(CAMetalLayer *)target {
    if (!screen_pipe || !linear_pipe || !cursor_pipe || !region_pipe) {
        NSError *err = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:screen_shaders options:nil error:&err];
        if (!lib) { [self complain:[NSString stringWithFormat:@"screen shaders: %@", err.localizedDescription]]; return NO; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"screen_v"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        d.fragmentFunction = [lib newFunctionWithName:@"screen_plain"];
        screen_pipe = [device newRenderPipelineStateWithDescriptor:d error:&err];
        d.fragmentFunction = [lib newFunctionWithName:@"screen_linear"];
        linear_pipe = [device newRenderPipelineStateWithDescriptor:d error:&err];
        d.vertexFunction = [lib newFunctionWithName:@"screen_region_v"];
        d.fragmentFunction = [lib newFunctionWithName:@"screen_region"];
        id<MTLRenderPipelineState> region = [device newRenderPipelineStateWithDescriptor:d error:&err];
        d.vertexFunction = [lib newFunctionWithName:@"screen_v"];
        d.fragmentFunction = [lib newFunctionWithName:@"screen_cursor"];
        d.colorAttachments[0].blendingEnabled = YES;
        d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
        d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        cursor_pipe = [device newRenderPipelineStateWithDescriptor:d error:&err];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        screen_sampler = [device newSamplerStateWithDescriptor:sd];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterNearest;
        cursor_sampler = [device newSamplerStateWithDescriptor:sd];
        if (!screen_pipe || !linear_pipe || !cursor_pipe || !region || !screen_sampler || !cursor_sampler) { [self complain:[NSString stringWithFormat:@"screen pipelines: %@", err.localizedDescription]]; return NO; }
        os_unfair_lock_lock(&screen_lock);
        region_pipe = region; /* the loupe's crop reads it from the app's own thread */
        os_unfair_lock_unlock(&screen_lock);
    }
    // Pipelines are shared, but a newly connected monitor has a fresh layer.
    if (prepared_layer != target) {
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        target.device = device;
        target.pixelFormat = MTLPixelFormatBGRA8Unorm;
        target.framebufferOnly = !(getenv("HV_PVG_GPU_TEST") || getenv("HV_COLOR_PROBE")); /* the probe copies the drawable out */
        target.allowsNextDrawableTimeout = YES;
        target.maximumDrawableCount = 3;
        [CATransaction commit];
        prepared_layer = target;
        fprintf(stderr, "hengevm: pvg-metal: half-float display surfaces are shown %s (HV_PVG_HALF=%s)\n",
                hv_half_mode_get() == 1 ? "as LINEAR light with an sRGB encode" : "as display-encoded values, passed through", hv_half_mode_get() == 1 ? "linear" : "encoded/default");
        if (cp.on) cp_log_layer(self, target);
    }
    return YES;
}

/* The display, drawn by the GPU. Waiting for a drawable can take until the screen's next
   refresh, so that happens on a thread of its own and never holds up the guest's GPU work:
   this only says what to show next. Whatever is newest when a drawable comes is what is shown. */
- (void)kickPresenter:(BOOL)fresh {
    /* screen_lock held */
    if (atomic_load(&stopping)) return;
    if (fresh) screen_requests++;
    if (presenter_running || !layer || !screen_tex || drawable_retry_pending) return;
    if (drawable_retry_cooldown) {
        double delay = drawable_retry_cooldown - now_seconds();
        if (delay > 0) {
            if (!fresh) return;
            // Coalesce fresh work arriving during cooldown; it may be the guest's
            // last update. Automatic retries alone never reopen an exhausted budget.
            drawable_retry_pending = YES;
            uint64_t generation = layer_generation;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(delay * NSEC_PER_SEC)), presenter, ^{
                os_unfair_lock_lock(&self->screen_lock);
                if (self->layer_generation == generation) {
                    self->drawable_retry_pending = NO;
                    self->drawable_retry_cooldown = self->drawable_retry_deadline = 0;
                    [self kickPresenter:NO];
                }
                os_unfair_lock_unlock(&self->screen_lock);
            });
            return;
        }
        drawable_retry_cooldown = drawable_retry_deadline = 0;
    }
    presenter_running = YES;
    dispatch_async(presenter, ^{ [self presentLoop]; });
}

/* The desktop layer uses resizeAspect. Clip the sprite to the same rectangle and
   place its hotspot in guest mode coordinates, including when macOS scales the surface. */
- (void)updateCursorLayer {
    os_unfair_lock_lock(&screen_lock);
    cursor_update_queued = NO;
    CAMetalLayer *target = layer;
    id image = cursor_image;
    BOOL visible = cursor_visible && image && screen_tex;
    uint32_t where = cursor_where, mw = cursor_mode_w, mh = cursor_mode_h;
    uint32_t W = screen_w, H = screen_h, cw = cursor_w, ch = cursor_h;
    int hx = cursor_hot_x, hy = cursor_hot_y;
    os_unfair_lock_unlock(&screen_lock);

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!target || !visible || !W || !H || CGRectIsEmpty(target.bounds)) {
        [cursor_clip removeFromSuperlayer];
    } else {
        if (!cursor_clip) {
            cursor_clip = [CALayer layer];
            cursor_clip.masksToBounds = YES;
            cursor_sprite = [CALayer layer];
            [cursor_clip addSublayer:cursor_sprite];
        }
        if (cursor_clip.superlayer != target) [target addSublayer:cursor_clip];
        CGRect bounds = target.bounds;
        CGFloat fit = MIN(bounds.size.width / W, bounds.size.height / H);
        CGSize size = CGSizeMake(W * fit, H * fit);
        cursor_clip.frame = CGRectMake(CGRectGetMidX(bounds) - size.width / 2, CGRectGetMidY(bounds) - size.height / 2, size.width, size.height);
        CGFloat kx = size.width / (mw ?: W), ky = size.height / (mh ?: H), scale = cursor_scale();
        cursor_sprite.frame = CGRectMake(((where & 0xffff) - hx * scale) * kx, ((where >> 16) - hy * scale) * ky,
                                         cw * scale * kx, ch * scale * ky);
        NSNumber *sharp = [[NSUserDefaults standardUserDefaults] objectForKey:@"henge.cursor.sharp"];
        cursor_sprite.magnificationFilter = cursor_sprite.minificationFilter = sharp && !sharp.boolValue ? kCAFilterLinear : kCAFilterNearest;
        cursor_sprite.contents = image;
    }
    [CATransaction commit];
}

/* screen_lock held. Copy the guest state here so delayed UI work never reads guest RAM. */
- (void)queueCursorLocked:(BOOL)force {
    if (!separate_cursor) return;
    const uint8_t *page = layer && screen_tex && !atomic_load(&stopping) ? hv_pvg_lite_display_page(lite) : NULL;
    uint32_t where = page ? __atomic_load_n((const uint32_t *)(page + 0xe00), __ATOMIC_ACQUIRE) : UINT32_MAX;
    BOOL visible = where != UINT32_MAX && (cursor_shown || page[0xe04]);
    uint32_t mw = 0, mh = 0;
    hv_pvg_lite_mode(&mw, &mh);
    if (!force && where == cursor_where && visible == cursor_visible && mw == cursor_mode_w && mh == cursor_mode_h) return;
    cursor_where = where; cursor_visible = visible;
    cursor_mode_w = mw; cursor_mode_h = mh;
    if (cursor_update_queued) return;
    cursor_update_queued = YES;
    dispatch_async(dispatch_get_main_queue(), ^{ [self updateCursorLayer]; });
}

- (void)showOnLayer:(uint64_t)mapping {
    HvObject *surface;
    if (hv_pvg_lite_old_driver(lite)) {
        surface = [self currentSurface:mapping];
    } else {
        surface = surfaces[@(mapping)];
        if (!surface && !atomic_load(&stopping)) {
            /* A swap for a surface this host has not built: with HV_PVG_PRESENT_ASYNC it is built off the frame
               path and the swap applies then (the frame showing stays one frame longer). A planar surface's build
               touches tables only the worker touches, so it builds here as before. */
            const uint8_t *d = hv_pvg_lite_surface(lite, (uint32_t)mapping);
            uint8_t planes = d ? d[0x3e] : 0;
            if (present_async_on() && planes < 2) {
                [self deferSurface:mapping];
                return;
            }
            surface = [self newSurface:mapping];
        }
    }
    if (!surface) { [self complain:[NSString stringWithFormat:@"swap to unknown surface %llu", mapping]]; return; }
    on_screen = mapping;
    BOOL half = surface->fourcc == 'RGhA';
    if (!screen_tex || surface->surface_w != screen_w || surface->surface_h != screen_h) {
        uint32_t mw = 0, mh = 0;
        hv_pvg_lite_mode(&mw, &mh);
        fprintf(stderr, "hengevm: display scanout format %s (%ux%u, mode %ux%u)\n",
                half ? "RGBA16Float" : "BGRA8Unorm", surface->surface_w, surface->surface_h, mw, mh);
    }
    if (!surface->scanout) {
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:half ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm
                                                                                     width:surface->surface_w height:surface->surface_h mipmapped:NO];
        t.storageMode = MTLStorageModeShared;
        t.usage = MTLTextureUsageShaderRead;
        if (linear_texture_fits(device, t, surface->first, surface->row, ((id<MTLBuffer>)surface->object).length))
            surface->scanout = [(id<MTLBuffer>)surface->object newTextureWithDescriptor:t offset:surface->first bytesPerRow:surface->row];
        if (!surface->scanout) { [self complain:[NSString stringWithFormat:@"no scanout for surface %llu, row %llu", mapping, surface->row]]; return; }
    }
    os_unfair_lock_lock(&screen_lock);
    BOOL resized = !screen_tex || surface->surface_w != screen_w || surface->surface_h != screen_h;
    screen_tex = surface->scanout, screen_half = half, screen_w = surface->surface_w, screen_h = surface->surface_h;
    screen_owner = mapping, owner_w = surface->surface_w, owner_h = surface->surface_h;
    screen_dirty = YES;
    [self queueCursorLocked:resized];
    [self kickPresenter:YES];
    os_unfair_lock_unlock(&screen_lock);
}

/* A cursor-only update can bypass the guest GPU worker. */
- (void)screenChanged {
    os_unfair_lock_lock(&screen_lock);
    if (screen_tex) {
        if (separate_cursor) [self queueCursorLocked:YES];
        else screen_dirty = YES;
        if (screen_dirty) [self kickPresenter:YES];
    }
    os_unfair_lock_unlock(&screen_lock);
}

- (void)presentLoop {
    for (;;) @autoreleasepool {
        os_unfair_lock_lock(&screen_lock);
        if (!screen_dirty || !layer) {
            presenter_running = NO;
            os_unfair_lock_unlock(&screen_lock);
            return;
        }
        screen_dirty = NO;
        CAMetalLayer *target = layer; // retained across nextDrawable and a concurrent disconnect
        uint64_t generation = layer_generation, requests = screen_requests;
        id<MTLTexture> tex = screen_tex, ctex = cursor_tex;
        BOOL half = screen_half, shown = cursor_shown;
        uint32_t W = screen_w, H = screen_h, cw0 = cursor_w, ch0 = cursor_h;
        int hx = cursor_hot_x, hy = cursor_hot_y;
        os_unfair_lock_unlock(&screen_lock);
        if (![self prepareScreenForLayer:target]) {
            os_unfair_lock_lock(&screen_lock);
            BOOL changed = layer_generation != generation;
            /* Same rule as the empty-bounds exit: returning without scheduling
               anything must clear the flag, or kickPresenter believes a
               presenter is already running and never starts one again. */
            if (!changed) presenter_running = NO;
            else screen_dirty = YES;
            os_unfair_lock_unlock(&screen_lock);
            if (changed) continue;
            return;
        }
        /* The drawable is sized to the layer's bounds in pixels, not to the
           scanout's: the layer's frame is the selected mode fitted to the
           device, and a scaled resolution (a larger scanout surface, smaller
           text) must be aspect-fitted into it by resizeAspect -- sizing the
           drawable to the scanout instead drew it 1:1 past the frame, larger
           than the device. The fragment quad is full-frame either way; the
           texture sampling scales it. If the bounds are not laid out yet,
           wait for the next frame rather than falling back to the scanout
           size, which is the overflow this sizing exists to avoid. */
        CGRect lb = target.bounds;
        if (CGRectIsEmpty(lb) || lb.size.width <= 0 || lb.size.height <= 0) {
            os_unfair_lock_lock(&screen_lock);
            screen_dirty = YES;
            /* presenter_running must be cleared here, as at the other exits that
               return unscheduled: the retry below re-kicks the presenter, and
               kickPresenter does nothing while the flag is still set -- so with
               it left set, an unlaid-out layer at first attach (the usual case:
               the layer is handed over before its first layout pass) stranded
               every frame behind a presenter that was never running again. */
            presenter_running = NO;
            os_unfair_lock_unlock(&screen_lock);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), presenter, ^{
                os_unfair_lock_lock(&self->screen_lock);
                if (self->screen_tex) [self kickPresenter:NO];
                os_unfair_lock_unlock(&self->screen_lock);
            });
            return;
        }
        CGFloat sc = target.contentsScale > 0 ? target.contentsScale : 1;
        CGSize want = CGSizeMake((CGFloat)llround(lb.size.width * sc), (CGFloat)llround(lb.size.height * sc));
        if (!CGSizeEqualToSize(target.drawableSize, want)) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            target.drawableSize = want;
            [CATransaction commit];
        }
        id<CAMetalDrawable> drawable = [target nextDrawable]; /* the wait is here */
        if (!drawable) {
            os_unfair_lock_lock(&screen_lock);
            screen_dirty = YES;
            BOOL changed = layer_generation != generation;
            if (!changed) {
                presenter_running = NO;
                double now = now_seconds();
                if (!drawable_retry_deadline) drawable_retry_deadline = now + 2;
                BOOL exhausted = now >= drawable_retry_deadline;
                if (exhausted) {
                    drawable_retry_cooldown = now + 1;
                    // A fresh frame/cursor event received while nextDrawable waited
                    // must not lose its wakeup at the transition into cooldown.
                    if (screen_requests != requests) [self kickPresenter:YES];
                } else {
                    // A monitor can connect before its first drawable is available.
                    // Retry even if the guest is idle, but never poll a hidden target forever.
                    drawable_retry_pending = YES;
                    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), presenter, ^{
                        os_unfair_lock_lock(&self->screen_lock);
                        if (self->layer_generation == generation) {
                            self->drawable_retry_pending = NO;
                            [self kickPresenter:NO];
                        }
                        os_unfair_lock_unlock(&self->screen_lock);
                    });
                }
            }
            os_unfair_lock_unlock(&screen_lock);
            if (changed) continue;
            return;
        }
        /* Something newer came during the wait? Then that is the frame to show. */
        os_unfair_lock_lock(&screen_lock);
        tex = screen_tex, half = screen_half, ctex = cursor_tex, shown = cursor_shown;
        cw0 = cursor_w, ch0 = cursor_h, hx = cursor_hot_x, hy = cursor_hot_y;
        BOOL same_target = layer_generation == generation && layer == target;
        BOOL same_size = screen_w == W && screen_h == H;
        /* A scaled resolution is another surface, or the same mapping resized: either way
           the drawable (sized to the layer bounds above) is redrawn at once, and the
           texture sampling aspect-fits the new scanout into it -- else the new frame
           draws stretched, or the old frame stays, until something else reshapes the layer. */
        if (same_target && screen_owner == on_screen && (owner_w != W || owner_h != H)) same_size = NO;
        if (same_target && same_size) {
            screen_dirty = NO;
            drawable_retry_deadline = 0;
        }
        os_unfair_lock_unlock(&screen_lock);
        if (!same_target || !same_size) { /* a target or mode change during nextDrawable */
            os_unfair_lock_lock(&screen_lock);
            screen_dirty = YES;
            os_unfair_lock_unlock(&screen_lock);
            continue;
        }
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e setRenderPipelineState:half ? linear_pipe : screen_pipe];
        float rect[4] = {-1, -1, 2, 2};
        [e setVertexBytes:rect length:sizeof rect atIndex:0];
        [e setFragmentTexture:tex atIndex:0];
        [e setFragmentSamplerState:screen_sampler atIndex:0];
        if (half) {
            uint32_t half_mode = (uint32_t)hv_half_mode_get();
            [e setFragmentBytes:&half_mode length:sizeof half_mode atIndex:0];
        }
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        const uint8_t *page = hv_pvg_lite_display_page(lite);
        uint32_t where = page ? __atomic_load_n((const uint32_t *)(page + 0xe00), __ATOMIC_ACQUIRE) : 0xffffffff;
        if (!separate_cursor && ctex && where != 0xffffffff && (shown || page[0xe04])) {
            /* The pointer is placed and sized in the display mode's pixels, like a hardware cursor plane; with a scaled
               resolution chosen in macOS the surface is another size, and both go by the ratio (else the pointer
               drifts away from where macOS has it, more the further from the top left corner). */
            uint32_t mw = 0, mh = 0;
            hv_pvg_lite_mode(&mw, &mh);
            /* The drawable is the layer bounds in pixels (want), which may be a
               different size from the scanout (W,H) when a scaled resolution is
               chosen: the cursor is placed in the drawable's coordinates. */
            const float DW = (float)want.width, DH = (float)want.height;
            const float kx = mw ? DW / (float)mw : 1, ky = mh ? DH / (float)mh : 1;
            const float scale = cursor_scale();
            float x = ((float)(where & 0xffff) - hx * scale) * kx, y = ((float)(where >> 16) - hy * scale) * ky;
            float cw = cw0 * scale * kx, ch = ch0 * scale * ky;
            float r[4] = {x / DW * 2 - 1, 1 - (y + ch) / DH * 2, cw / DW * 2, ch / DH * 2};
            [e setRenderPipelineState:cursor_pipe];
            [e setVertexBytes:r length:sizeof r atIndex:0];
            [e setFragmentTexture:ctex atIndex:0];
            NSNumber *sharpSetting = [[NSUserDefaults standardUserDefaults] objectForKey:@"henge.cursor.sharp"];
            [e setFragmentSamplerState:sharpSetting && !sharpSetting.boolValue ? screen_sampler : cursor_sampler atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        }
        [e endEncoding];
        /* The copy target for the loupe, made once per scanout size (before the draw, so the
           blit below only encodes). A private texture: the crop samples it, nobody reads it. */
        id<MTLTexture> presented_tex_slot = nil;
        if (tex.width && tex.height) {
            os_unfair_lock_lock(&screen_lock);
            if (!presented_tex || presented_w != tex.width || presented_h != tex.height) {
                MTLTextureDescriptor *pt = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tex.pixelFormat
                                                                                          width:tex.width height:tex.height mipmapped:NO];
                pt.storageMode = MTLStorageModePrivate;
                pt.usage = MTLTextureUsageShaderRead;
                presented_tex = [device newTextureWithDescriptor:pt];
                presented_w = presented_tex ? tex.width : 0;
                presented_h = presented_tex ? tex.height : 0;
            }
            if (presented_tex) presented_tex_slot = presented_tex, presented_half = half;
            os_unfair_lock_unlock(&screen_lock);
        }
        if (cp.on) cp_capture_post(self, drawable.texture, W, H, cb);
#if !TARGET_OS_IPHONE
        if (getenv("HV_PVG_GPU_TEST")) { /* the same pixels for a screenshot: this is the path a phone runs */
            NSUInteger bytes = (NSUInteger)W * H * 4;
            if (!test_readback || test_readback.length < bytes) test_readback = [device newBufferWithLength:bytes options:MTLResourceStorageModeShared];
            id<MTLBuffer> rb = test_readback;
            id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
            [b copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1)
                      toBuffer:rb destinationOffset:0 destinationBytesPerRow:(NSUInteger)W * 4 destinationBytesPerImage:bytes];
            [b endEncoding];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                (void)done;
                dispatch_async(self->worker, ^{
                    if (!self->frame || self->frame_w != W || self->frame_h != H) {
                        self->frame = malloc((size_t)W * H * 4), self->frame_w = W, self->frame_h = H;
                    }
                    memcpy(self->frame, rb.contents, (size_t)W * H * 4);
                    self->frames++;
                });
            }];
        }
#endif
        // Serialize the final check and commit with set_layer: a switch that has
        // returned must not be followed by a commit to its old target.
        os_unfair_lock_lock(&screen_lock);
        if (layer_generation == generation && layer == target) {
#if !TARGET_OS_SIMULATOR
            /* The iPhone Simulator SDK does not declare MTLDrawable's presentation callback. */
            uint64_t capture = hv_scroll_trace_active();
            if (capture) {
                [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
                    if (shown.presentedTime > 0) hv_scroll_trace_frame(capture, (uint64_t)(shown.presentedTime * 1e9));
                }];
            }
#endif
            [cb presentDrawable:drawable];
            /* The presented frame for the loupe: a blit of what this pass just drew, on the
               same command buffer, so the copy lands only after the draw completes. The
               guest's scanout is its live surface (triple-buffered: its GPU may already be
               rewriting the pages this frame came from), so a crop onto it mixed two frames;
               this copy is one whole presented frame. */
            if (presented_tex_slot) {
                id<MTLBlitCommandEncoder> lb = [cb blitCommandEncoder];
                [lb copyFromTexture:tex toTexture:presented_tex_slot];
                [lb endEncoding];
            }
            [cb commit];
            gpu_frames++;
        } else {
            screen_dirty = YES;
        }
        os_unfair_lock_unlock(&screen_lock);
    }
}

/* What the display should show: at most a few times a second by CPU, for tests and the boot's first frames. */
- (void)present:(uint64_t)mapping {
    if (atomic_load(&stopping)) return;
    double now = now_seconds();
    on_screen = mapping;
    if ([self hasDisplayLayer]) {
        late = NO;
        [self showOnLayer:mapping];
        return;
    }
    if (now - last_capture < 0.066) { /* 15 a second is plenty until this is GPU work */
        late_mapping = mapping, late = YES;
        if (!late_queued) {
            late_queued = YES;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 70 * NSEC_PER_MSEC), worker, ^{
                self->late_queued = NO;
                if (self->late) [self present:self->late_mapping];
            });
        }
        return;
    }
    late = NO;
    HvObject *surface = hv_pvg_lite_old_driver(lite) ? [self currentSurface:mapping] : (surfaces[@(mapping)] ?: [self newSurface:mapping]); /* not met yet: a resumed machine's screen */
    if (!surface) { [self complain:[NSString stringWithFormat:@"swap to unknown surface %llu", mapping]]; return; }
    last_capture = now;
    [last_cb waitUntilCompleted]; /* the CPU copies the pixels here, so the GPU must be done with them */
    NSUInteger bpp = surface->fourcc == 'RGhA' ? 8 : 4, row = surface->row;
    uint32_t w = surface->surface_w, h = surface->surface_h;
    if (!frame || !base || frame_w != w || frame_h != h) {
        free(base);
        base = malloc((size_t)w * h * 4);
        uint8_t *old = frame;
        frame = calloc((size_t)w * h, 4); /* the old one may be on screen for a moment yet: a small leak beats a crash */
        if (old) {
            if (!retired_frames) retired_frames = [NSMutableArray new];
            [retired_frames addObject:[NSValue valueWithPointer:old]];
        }
        frame_w = w, frame_h = h;
        drawn_w = drawn_h = 0;
    }
    uint8_t *out = base;
    const uint8_t *src = surface->mapped + surface->first;
    const uint8_t *lut = half_to_byte();
    if (bpp == 8) {
        for (uint32_t y = 0; y < h; y++) {
            const uint16_t *in = (const uint16_t *)(src + y * row);
            uint8_t *o = out + (size_t)y * w * 4;
            for (uint32_t x = 0; x < w; x++, in += 4, o += 4) {
                o[0] = lut[in[2]], o[1] = lut[in[1]], o[2] = lut[in[0]], o[3] = 255;
            }
        }
    } else {
        for (uint32_t y = 0; y < h; y++) memcpy(out + (size_t)y * w * 4, src + y * row, (size_t)w * 4);
    }
    memcpy(frame, base, (size_t)w * h * 4);
    drawn_w = drawn_h = 0;
    [self drawCursor];
    frames++;
}

#if !TARGET_OS_IPHONE
/* Debugging: HV_PVG_SHOT=prefix keeps what is on the display, every HV_PVG_SHOT_SECS seconds it has changed. */
- (void)saveShot {
    if (!frame || frames == frames_shot) return;
    frames_shot = frames;
    char path[1100];
    snprintf(path, sizeof path, "%s-%04u.png", shot, shots++);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(frame, frame_w, frame_h, 8, (size_t)frame_w * 4, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGImageRef img = CGBitmapContextCreateImage(ctx);
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CGImageDestinationRef dest = CGImageDestinationCreateWithURL(url, (__bridge CFStringRef)UTTypePNG.identifier, 1, NULL);
    if (dest) {
        CGImageDestinationAddImage(dest, img, NULL);
        CGImageDestinationFinalize(dest);
        CFRelease(dest);
    }
    CFRelease(url), CGImageRelease(img), CGContextRelease(ctx), CGColorSpaceRelease(cs);
}
#endif

@end

HvPvgMetal *hv_pvg_metal_create(HvPvgLite *lite) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) return NULL;
        if (![dev respondsToSelector:@selector(newRenderPipelineDescriptorWithSerializedData:deserializationContext:)]) {
            fprintf(stderr, "hengevm: pvg-metal: this Metal cannot read serialized pipelines; no drawing\n");
            return NULL;
        }
        Protocol *proto = objc_getProtocol("MTLDeserializationContext");
        if (proto) class_addProtocol([HvContext class], proto);
        HvReplay *r = [HvReplay new];
        r->lite = lite;
        r->completions = dispatch_group_create();
        r->device = dev;
        r->queue = [dev newCommandQueueWithMaxCommandBufferCount:64];
        r->worker = dispatch_queue_create("hengevm.pvg", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        r->presenter = dispatch_queue_create("hengevm.present", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        r->buildq = dispatch_queue_create("hengevm.surface-build", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
        r->screen_lock = OS_UNFAIR_LOCK_INIT;
        r->surface_lock = OS_UNFAIR_LOCK_INIT;
        r->tasks = [NSMutableDictionary new];
        r->mapped_textures = [NSMutableDictionary new];
        r->surfaces = [NSMutableDictionary new];
        r->planar = [NSMutableDictionary new];
        r->planar_uses = [NSMutableDictionary new];
        r->planar_hashes = [NSMutableDictionary new];
        r->complaints = [NSMutableSet new];
        r->copied = [NSHashTable weakObjectsHashTable];
        r->shot = getenv("HV_PVG_SHOT");
        cp_start(r);
        r->separate_cursor = TARGET_OS_IOS && !cp.on && !getenv("HV_PVG_CURSOR_IN_FRAME");
        [r openArchive];
#if !TARGET_OS_IPHONE
        if (getenv("HV_PVG_GPU_TEST")) r->layer = [CAMetalLayer layer];
#endif
#if !TARGET_OS_IPHONE
        if (r->shot) {
            double every = getenv("HV_PVG_SHOT_SECS") ? atof(getenv("HV_PVG_SHOT_SECS")) : 5;
            dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, r->worker);
            dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(every * NSEC_PER_SEC)), (uint64_t)(every * NSEC_PER_SEC), NSEC_PER_SEC / 10);
            HvReplay *__weak weak = r;
            dispatch_source_set_event_handler(timer, ^{ [weak saveShot]; });
            dispatch_resume(timer);
            r->shot_timer = timer;
        }
#endif
        fprintf(stderr, "hengevm: pvg-metal: drawing on %s\n", dev.name.UTF8String);
        return (HvPvgMetal *)CFBridgingRetain(r);
    }
}

void hv_pvg_metal_destroy(HvPvgMetal *m) {
    if (!m) return;
    @autoreleasepool {
        HvReplay *r = CFBridgingRelease(m);
        atomic_store(&r->stopping, 1);
        /* Let a surface build already running on its own queue finish before the worker's tables go: it reads
           the guest's tables and queues its insert on the worker when it is done. */
        dispatch_sync(r->buildq, ^{});
        if (r->shot_timer) { dispatch_source_cancel(r->shot_timer); r->shot_timer = nil; }
        if (cp.timer) { dispatch_source_cancel(cp.timer); cp.timer = nil; }
        os_unfair_lock_lock(&r->screen_lock);
        r->layer = nil;
        [r queueCursorLocked:YES];
        r->layer_generation++;
        r->screen_dirty = NO;
        os_unfair_lock_unlock(&r->screen_lock);
        /* No CPU can enqueue more work. Delayed presentation blocks see
           stopping before touching guest memory; already queued work drains. */
        dispatch_sync(r->worker, ^{ r->late = NO; });
        dispatch_sync(r->presenter, ^{});
        id<MTLCommandBuffer> fence = [r->queue commandBuffer];
        [fence commit];
        [fence waitUntilCompleted];
        dispatch_group_wait(r->completions, DISPATCH_TIME_FOREVER);
        /* GPU completions may have enqueued a final readback on the worker. */
        dispatch_sync(r->worker, ^{
            [r saveArchive];
            r->lite = NULL;
            r->tasks = nil;
            r->surfaces = nil;
            [r->surface_pool removeAllObjects]; /* the GPU is done: a kept mapping is only memory now */
            r->surface_pool_bytes = 0;
            [r->surface_pending removeAllObjects];
            r->mapped_textures = nil;
            r->planar = nil;
            r->screen_tex = nil;
            r->cursor_tex = nil;
            r->region_pipe = nil;
            r->snapshot_tex = nil;
            r->snapshot_w = r->snapshot_h = 0;
            r->presented_tex = nil;
            r->presented_w = r->presented_h = 0;
            r->last_cb = nil;
            r->readback = r->test_readback = nil;
            free(r->frame); r->frame = NULL;
            free(r->base); r->base = NULL;
            free(r->cursor); r->cursor = NULL;
            for (NSValue *old in r->retired_frames) free(old.pointerValue);
            r->retired_frames = nil;
            free(cp.pend_src); cp.pend_src = NULL;
            cp.on = 0;
        });
    }
}

void hv_pvg_metal_submit(HvPvgMetal *m, HvPvgLite *lite, uint32_t ch, uint32_t *cmd, uint32_t len) {
    HvReplay *r = (__bridge HvReplay *)m;
    dispatch_async(r->worker, ^{
        @autoreleasepool {
            uint32_t op = cmd[0] & 0xffff, skip = (cmd[0] >> 16) * 8; /* the barriers come first */
            const uint32_t *args = (const uint32_t *)((const uint8_t *)cmd + 12 + skip);
            uint32_t n = len > 12 + skip ? len - 12 - skip : 0;
            BOOL gpu_completes = NO;
            @try {
                if ((op == 0x43 || op == 0x45) && n >= 12) {
                    gpu_completes = [r exec:args length:n channel:ch stamp:cmd[2]];
                } else if (op == 0x37 && n >= 12) {
                    /* macOS 13's driver: the same work with 24-byte resource entries ({ref, flags} and four more words)
                       before the 16-byte buffers. Put it in 0x43's shape: {task, resources, buffers, {ref, flags}..., buffers...}. */
                    uint32_t nres = args[1], nbuf = args[2];
                    if (12 + nres * 24ull + nbuf * 16ull <= n && nres < 65536 && nbuf < 65536) {
                        uint32_t len43 = 12 + nres * 8 + nbuf * 16, *a43 = malloc(len43);
                        if (a43) {
                            a43[0] = args[0], a43[1] = nres, a43[2] = nbuf;
                            for (uint32_t i = 0; i < nres; i++) a43[3 + i * 2] = args[3 + i * 6], a43[4 + i * 2] = args[4 + i * 6];
                            memcpy(a43 + 3 + nres * 2, args + 3 + nres * 6, nbuf * 16ull);
                            gpu_completes = [r exec:a43 length:len43 channel:ch stamp:cmd[2]];
                            free(a43);
                        }
                    } else [r complain:[NSString stringWithFormat:@"command 0x37 of %u bytes: %u resources, %u buffers do not fit", n, nres, nbuf]];
                } else if ((op == 0x25 || op == 0x28) && n >= 8) { /* {task, ref} or {task, tag, size, ref} */
                    uint32_t ref = op == 0x25 ? args[1] : (n >= 16 ? args[3] : 0);
                    [r->tasks[@(args[0])] removeObjectForKey:@(ref)];
                } else if (op == 0x35 || op == 0x3e) {
                    [r synchronize:args length:n];
                } else if (op == 0x34) {
                    [r invalidate:args length:n];
                } else if (op == 0x3f) {
                    /* "May be thrown away": Apple's host only marks it purgeable, and the bytes stay
                       until the system needs the memory. Here they just stay. */
                } else if (op == 0x20 && n >= 4) {
                    /* Delete task: the id as every other command names it. Only define task (0x38) sends it shifted left with a
                       flag in bit 0 (Apple's host: -[PGFIFO CmdDeleteTask] passes p[0] to deleteTaskID: as it is). Shifted here,
                       an ended process kept its objects and the next one given its id got its functions wherever an object-list
                       entry read the same: a vertex function in a fragment slot, and the GPU driver died (issue 102). */
                    [r->tasks removeObjectForKey:@(args[0])];
                } else {
                    hv_pvg_lite_command(lite, cmd, len);
                    if (op == 8 && n >= 16) {
                        uint64_t shown = (uint64_t)args[3] << 32 | args[2];
                        if (r->tracing) fprintf(stderr, "trace: swap to %llu\n", shown);
                        cp_note_swap(r, shown, args, n);
                        [r present:shown];
                    }
                    if (op == 4) [r cursorGlyph:args length:n];
                    if (op == 5 && n >= 8) {
                        os_unfair_lock_lock(&r->screen_lock);
                        r->cursor_shown = args[1] & 1;
                        os_unfair_lock_unlock(&r->screen_lock);
                        if (getenv("HV_PVG_CURSOR_LOG")) fprintf(stderr, "pvgcursor show %u\n", args[1]);
                        [r drawCursor];
                    }
                }
            } @catch (NSException *x) {
                [r complain:[NSString stringWithFormat:@"exception: %@", x.reason]];
            }
            if (!gpu_completes) [r finishChannel:ch stamp:cmd[2]];
            free(cmd);
        }
    });
}

void hv_pvg_metal_set_layer(HvPvgMetal *m, void *layer) {
    if (!m) return;
    HvReplay *r = (__bridge HvReplay *)m;
    CAMetalLayer *l = (__bridge CAMetalLayer *)layer;
    // Invalidate immediately, even when the guest GPU worker has a backlog.
    os_unfair_lock_lock(&r->screen_lock);
    r->layer_generation++; /* reattaching the same layer also wakes a stopped presenter */
    r->layer = l;
    [r queueCursorLocked:YES];
    r->drawable_retry_pending = NO;
    r->drawable_retry_deadline = r->drawable_retry_cooldown = 0;
    r->screen_dirty = YES;
    [r kickPresenter:YES];
    os_unfair_lock_unlock(&r->screen_lock);
    dispatch_async(r->worker, ^{
        if (r->on_screen) [r present:r->on_screen];
    });
}

uint64_t hv_pvg_metal_gpu_frames(HvPvgMetal *m) {
    return m ? ((__bridge HvReplay *)m)->gpu_frames : 0;
}

void hv_pvg_metal_cursor_moved(HvPvgMetal *m) {
    if (!m) return;
    HvReplay *r = (__bridge HvReplay *)m;
    if ([r hasDisplayLayer]) { /* no need to queue behind the guest's GPU work */
        [r screenChanged];
        return;
    }
    static _Atomic int queued;
    if (atomic_exchange(&queued, 1)) return; /* one is already on its way, and it will read the newest position */
    dispatch_async(r->worker, ^{
        atomic_store(&queued, 0);
        [r drawCursor];
    });
}

void hv_pvg_metal_unmap(HvPvgMetal *m, uint32_t mapping) {
    HvReplay *r = (__bridge HvReplay *)m;
    dispatch_async(r->worker, ^{
        /* The last mapping of a shared multi-plane surface takes its table entry along: the entry holds the host
           IOSurface (4K video frames are 27-65 MB of Henge's own memory), and the guest reuses its memory for others. */
        HvObject *s = r->surfaces[@(mapping)];
        NSString *pk = s ? s->planar_key : nil;
        BOOL planar_shared = NO;
        if (pk) {
            s->planar_key = nil;
            if ((__bridge IOSurfaceRef)r->planar[pk] == s->iosurface) { /* still this one's entry (the table may have been emptied since) */
                unsigned uses = r->planar_uses[pk].unsignedIntValue;
                if (uses > 1) {
                    r->planar_uses[pk] = @(uses - 1);
                    planar_shared = YES; /* the entry belongs to live mappings too: not one to park */
                } else {
                    [r->planar removeObjectForKey:pk];
                    [r->planar_uses removeObjectForKey:pk];
                    [r->planar_hashes removeObjectForKey:pk];
                }
            }
        }
        if (s) [r parkSurface:s shared:planar_shared]; /* HV_PVG_SURFACE_POOL: keep its buffer for the next surface of this shape */
        [r->surface_pending removeObjectForKey:@(mapping)]; /* a deferred build for it: its insert is skipped */
        [r->surfaces removeObjectForKey:@(mapping)];
        [r->mapped_textures removeObjectForKey:@(mapping)];
    });
}

/* The host wrote a surface's guest pages itself -- the video decoder's picture, row by row, into the pages of a
   surface it lent (devices/vtdec.c's lent_write) -- so this surface's host copy of those planes is stale from now on.
   sync_iosurface would otherwise pick it up at the next draw that lists the surface, at most once every
   HV_PVG_PAGE_CHECK_MS (16 ms in the log of build 0.3.5 (101)), and a still wallpaper's tile is decoded into its
   surface and drawn once: a draw inside that interval read planes that were still zero, and a zero YCbCr plane shows
   as green. The copy runs here, on the worker, in the order the guest learns the picture is there, so it is over
   before the draw that follows it. Its per-plane hashes mean only the planes the decoder wrote go over. */
void hv_pvg_metal_surface_written(HvPvgMetal *m, uint32_t mapping) {
    if (!m) return;
    HvReplay *r = (__bridge HvReplay *)m;
    dispatch_async(r->worker, ^{
        HvObject *s = r->surfaces[@(mapping)];
        if (s && s->iosurface) sync_iosurface(r->device, s, nil, NULL);
    });
}

void hv_pvg_metal_after_gpu(HvPvgMetal *m, HvPvgLite *lite, uint64_t index) {
    HvReplay *r = (__bridge HvReplay *)m;
    dispatch_group_enter(r->completions); /* so a quiesce waits for it too */
    dispatch_async(r->worker, ^{
        /* Everything before this on the worker has been encoded and committed by now; the queue's command buffers
           finish in order, so this empty one finishes after all of them. */
        @autoreleasepool {
            id<MTLCommandBuffer> cb = r->queue ? [r->queue commandBuffer] : nil;
            if (!cb) { /* no GPU work can be under way */
                hv_pvg_lite_mapper_done(lite, index);
                dispatch_group_leave(r->completions);
                return;
            }
            [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
                (void)done;
                hv_pvg_lite_mapper_done(lite, index);
                dispatch_group_leave(r->completions);
            }];
            [cb commit];
            r->last_cb = cb;
        }
    });
}

/* A small picture of what the display shows, BGRA with no padding, for the app's home screen.
   Read straight from the surface's memory, nearest pixel: it may catch a frame being drawn, which
   does not matter at this size. -1 before anything has been shown. */
int hv_pvg_metal_snapshot(HvPvgMetal *m, uint8_t *bgra, uint32_t w, uint32_t h) {
    if (!m || !w || !h) return -1;
    HvReplay *r = (__bridge HvReplay *)m;
    os_unfair_lock_lock(&r->screen_lock);
    id<MTLTexture> tex = r->screen_tex, ctex = r->cursor_tex;
    BOOL half = r->screen_half, shown = r->cursor_shown;
    uint32_t W = r->screen_w, H = r->screen_h, cw0 = r->cursor_w, ch0 = r->cursor_h;
    int hx = r->cursor_hot_x, hy = r->cursor_hot_y;
    os_unfair_lock_unlock(&r->screen_lock);
    id<MTLBuffer> buffer = tex.buffer;
    if (!buffer || !W || !H || buffer.storageMode == MTLStorageModePrivate) return -1;
    const uint8_t *base = (const uint8_t *)buffer.contents + tex.bufferOffset;
    size_t row = tex.bufferBytesPerRow;
    /* Four samples to a pixel: one makes text look broken at this size. */
    const uint8_t *lut = half ? half_to_byte() : NULL;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *out = bgra + (size_t)y * w * 4;
        uint64_t source_y = (uint64_t)y * H;
        const uint8_t *rows[2] = {base + (source_y / h) * row, base + ((source_y + H / 2) / h) * row};
        for (uint32_t x = 0; x < w; x++, out += 4) {
            uint32_t sum[3] = {0, 0, 0};
            uint64_t source_x = (uint64_t)x * W;
            size_t cols[2] = {source_x / w, (source_x + W / 2) / w};
            for (uint32_t k = 0; k < 4; k++) {
                size_t sx = cols[k & 1];
                const uint8_t *src = rows[k >> 1];
                if (!half) {
                    for (int c = 0; c < 3; c++) sum[c] += src[sx * 4 + c];
                    continue;
                }
                const uint16_t *p = (const uint16_t *)(src + sx * 8);
                for (int c = 0; c < 3; c++) sum[2 - c] += lut[p[c]];
            }
            for (int c = 0; c < 3; c++) out[c] = (uint8_t)((sum[c] + 2) / 4);
            out[3] = 255;
        }
    }
    const uint8_t *page = hv_pvg_lite_display_page(r->lite);
    uint32_t where = page ? __atomic_load_n((const uint32_t *)(page + 0xe00), __ATOMIC_ACQUIRE) : 0xffffffff;
    if (ctex && cw0 && ch0 && where != 0xffffffff && (shown || (page && page[0xe04]))) {
        uint8_t *cbuf = malloc((size_t)cw0 * ch0 * 4);
        if (cbuf) {
            [ctex getBytes:cbuf bytesPerRow:(NSUInteger)cw0 * 4 fromRegion:MTLRegionMake2D(0, 0, cw0, ch0) mipmapLevel:0];
            blend_cursor(bgra, w, h, where, cbuf, cw0, ch0, cw0 * 4, hx, hy, NULL, NULL, NULL, NULL);
            free(cbuf);
        }
    }
    return 0;
}

/* A crop of what the display shows: the screen rectangle rx, ry, rw, rh (each a share of
   the screen, 0..1) drawn into a w x h BGRA picture with no padding. The typing loupe's
   own snapshot: it reads only the piece of the screen the loupe shows, at the size the
   loupe draws it, so text is sharp instead of being cropped out of a thumbnail of the
   whole screen.

   The crop reads the frame the *display* has shown, not the guest surface the guest's GPU
   is drawing into: the guest triple-buffers its surfaces (it may reuse a mapping's pages for
   a later frame before this host has built that mapping's view, and with HV_PVG_PRESENT_ASYNC
   the swap applies a frame late), so reading the current screen_tex mid-frame saw two
   frames' pixels mixed. `presented_tex` is the frame the presenter last drew: a copy made
   on its command buffer right after the draw, size `presented_w` x `presented_h`, format
   `presented_half`. When the guest has not presented yet (or the copy could not be made),
   the crop falls back to `screen_tex`.

   -1 where there is no screen, or the screen is not prepared to be drawn yet: the loupe then
   keeps the picture it has. */
int hv_pvg_metal_snapshot_region(HvPvgMetal *m, uint8_t *bgra, uint32_t w, uint32_t h,
                                 double rx, double ry, double rw, double rh, int with_cursor) {
    if (!m || !bgra || !w || !h) return -1;
    if (!isfinite(rx) || !isfinite(ry) || !isfinite(rw) || !isfinite(rh) || rw <= 0 || rh <= 0) return -1;
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > 1) rw = 1 - rx;
    if (ry + rh > 1) rh = 1 - ry;
    if (rw <= 0 || rh <= 0) return -1;
    HvReplay *r = (__bridge HvReplay *)m;
    os_unfair_lock_lock(&r->screen_lock);
    id<MTLTexture> tex = r->screen_tex, ctex = r->cursor_tex;
    BOOL half = r->screen_half, shown = r->cursor_shown;
    uint32_t W = r->screen_w, H = r->screen_h, cw0 = r->cursor_w, ch0 = r->cursor_h;
    int hx = r->cursor_hot_x, hy = r->cursor_hot_y;
    id<MTLRenderPipelineState> pipe = r->region_pipe;
    id<MTLSamplerState> sampler = r->screen_sampler;
    /* The presented frame, when the presenter has copied one: it is the whole frame the
       display shows, never a half-drawn one. */
    id<MTLTexture> presented = r->presented_tex;
    if (presented && r->presented_w && r->presented_h) {
        tex = presented, half = r->presented_half;
        W = r->presented_w, H = r->presented_h;
    }
    id<MTLTexture> dst = nil;
    if (tex && pipe && sampler) {
        if (r->snapshot_w != w || r->snapshot_h != h || !r->snapshot_tex) {
            MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                         width:w height:h mipmapped:NO];
            t.storageMode = MTLStorageModeShared;
            t.usage = MTLTextureUsageRenderTarget;
            r->snapshot_tex = [r->device newTextureWithDescriptor:t];
            r->snapshot_w = r->snapshot_tex ? w : 0, r->snapshot_h = r->snapshot_tex ? h : 0;
        }
        dst = r->snapshot_tex;
    }
    os_unfair_lock_unlock(&r->screen_lock);
    if (!tex || !W || !H || !dst) return -1;
    float uv[4] = {(float)rx, (float)ry, (float)rw, (float)rh};
    uint32_t mode = half ? (uint32_t)hv_half_mode_get() : 0;
    id<MTLCommandBuffer> cb = [r->queue commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = dst;
    pass.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:pipe];
    [e setVertexBytes:uv length:sizeof uv atIndex:0];
    [e setFragmentTexture:tex atIndex:0];
    [e setFragmentSamplerState:sampler atIndex:0];
    [e setFragmentBytes:&mode length:sizeof mode atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.error) return -1;
    [dst getBytes:bgra bytesPerRow:(NSUInteger)w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
    const uint8_t *page = hv_pvg_lite_display_page(r->lite);
    uint32_t where = page ? __atomic_load_n((const uint32_t *)(page + 0xe00), __ATOMIC_ACQUIRE) : 0xffffffff;
    /* The keyboard's loupe asks for the screen alone (with_cursor 0): its piece of text
       reads better without the pointer parked in it, and the app has nowhere to say
       "hide it" to the guest. */
    if (with_cursor && ctex && cw0 && ch0 && where != 0xffffffff && (shown || (page && page[0xe04]))) {
        uint8_t *cbuf = malloc((size_t)cw0 * ch0 * 4);
        if (cbuf) {
            [ctex getBytes:cbuf bytesPerRow:(NSUInteger)cw0 * 4 fromRegion:MTLRegionMake2D(0, 0, cw0, ch0) mipmapLevel:0];
            blend_cursor_region(bgra, w, h, where, cbuf, cw0, ch0, cw0 * 4, hx, hy,
                                (float)rx, (float)ry, (float)rw, (float)rh, NULL, NULL, NULL, NULL);
            free(cbuf);
        }
    }
    return 0;
}

int hv_pvg_metal_frame(HvPvgMetal *m, const uint8_t **pixels, uint32_t *w, uint32_t *h) {
    if (!m) return -1;
    HvReplay *r = (__bridge HvReplay *)m;
    if (!r->frame) return -1;
    *pixels = r->frame, *w = r->frame_w, *h = r->frame_h;
    return 0;
}

@interface HvReplay (Resume)
- (BOOL)page:(HvObject *)o toGuest:(BOOL)down task:(uint32_t)task blit:(id<MTLBlitCommandEncoder> *)blit commandBuffer:(id<MTLCommandBuffer>)cb;
@end

/* Instant resume: the CPUs are stopped. Finish what the guest handed over, then copy what only the GPU holds (it drew
   into private memory and the guest has not asked for it back) into guest memory, where a replay made after a restore
   reads it from. A texture in a heap goes with its heap's bytes, as the heap is what is made again from guest memory. */
void hv_pvg_metal_quiesce(HvPvgMetal *m) {
    if (!m) return;
    HvReplay *r = (__bridge HvReplay *)m;
    @autoreleasepool {
        dispatch_sync(r->worker, ^{});
        dispatch_group_wait(r->completions, DISPATCH_TIME_FOREVER);
        dispatch_sync(r->worker, ^{
            [r saveArchive]; /* a suspended app may not come back */
            id<MTLCommandBuffer> cb = nil;
            id<MTLBlitCommandEncoder> blit = nil;
            unsigned copied = 0;
            for (NSNumber *task in r->tasks) {
                NSMutableDictionary<NSNumber *, HvObject *> *objs = r->tasks[task];
                for (NSNumber *ref in objs) {
                    HvObject *o = objs[ref];
                    if (!o->guest_backed || !o->host_valid || !o->guest_stale) continue;
                    if (o->parent && o->parent->heap_whole) continue;
                    if (!cb) cb = [r->queue commandBuffer];
                    [r page:o toGuest:YES task:task.unsignedIntValue blit:&blit commandBuffer:cb];
                    o->guest_stale = NO;
                    copied++;
                }
            }
            [blit endEncoding];
            if (cb) {
                [cb commit];
                [cb waitUntilCompleted];
            }
            fprintf(stderr, "hengevm: pvg-metal: quiesced, %u GPU-only objects copied to guest memory\n", copied);
        });
        dispatch_group_wait(r->completions, DISPATCH_TIME_FOREVER);
    }
}

typedef struct DisplayState {
    uint64_t on_screen;
    uint32_t cursor_w, cursor_h, cursor_stride, cursor_shown;
    int32_t hot_x, hot_y;
} DisplayState;

size_t hv_pvg_metal_display_state(HvPvgMetal *m, void *out, size_t cap) {
    HvReplay *r = (__bridge HvReplay *)m;
    __block size_t need = 0;
    dispatch_sync(r->worker, ^{
        os_unfair_lock_lock(&r->screen_lock);
        size_t bits = r->cursor ? (size_t)r->cursor_stride * r->cursor_h : 0;
        need = sizeof(DisplayState) + bits;
        if (out && cap >= need) {
            DisplayState d = {.on_screen = r->on_screen, .cursor_w = bits ? r->cursor_w : 0, .cursor_h = bits ? r->cursor_h : 0,
                              .cursor_stride = bits ? r->cursor_stride : 0, .cursor_shown = r->cursor_shown,
                              .hot_x = r->cursor_hot_x, .hot_y = r->cursor_hot_y};
            memcpy(out, &d, sizeof d);
            if (bits) memcpy((uint8_t *)out + sizeof d, r->cursor, bits);
        }
        os_unfair_lock_unlock(&r->screen_lock);
    });
    return need;
}

void hv_pvg_metal_set_display_state(HvPvgMetal *m, const void *in, size_t len) {
    if (!m || len < sizeof(DisplayState)) return;
    HvReplay *r = (__bridge HvReplay *)m;
    DisplayState d;
    memcpy(&d, in, sizeof d);
    size_t bits = (size_t)d.cursor_stride * d.cursor_h;
    if (len < sizeof d + bits || d.cursor_w > 512 || d.cursor_h > 512 || (bits && d.cursor_stride < d.cursor_w * 4)) bits = 0;
    uint8_t *copy = bits ? malloc(bits) : NULL;
    if (copy) memcpy(copy, (const uint8_t *)in + sizeof d, bits);
    dispatch_sync(r->worker, ^{
        @autoreleasepool {
            id<MTLTexture> glyph = nil;
            if (copy) {
                MTLTextureDescriptor *ct = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                              width:d.cursor_w height:d.cursor_h mipmapped:NO];
                ct.storageMode = MTLStorageModeShared;
                glyph = [r->device newTextureWithDescriptor:ct];
                [glyph replaceRegion:MTLRegionMake2D(0, 0, d.cursor_w, d.cursor_h) mipmapLevel:0 withBytes:copy bytesPerRow:d.cursor_stride];
            }
            id image = copy && r->separate_cursor ? cursor_image_from_bgra(copy, d.cursor_w, d.cursor_h, d.cursor_stride) : nil;
            os_unfair_lock_lock(&r->screen_lock);
            if (copy) {
                free(r->cursor);
                r->cursor = copy, r->cursor_w = d.cursor_w, r->cursor_h = d.cursor_h, r->cursor_stride = d.cursor_stride;
                r->cursor_hot_x = d.hot_x, r->cursor_hot_y = d.hot_y;
                r->cursor_tex = glyph;
                r->cursor_image = image;
            }
            r->cursor_shown = d.cursor_shown != 0;
            os_unfair_lock_unlock(&r->screen_lock);
            r->on_screen = d.on_screen;
            if (d.on_screen) [r present:d.on_screen];
            [r drawCursor];
        }
    });
    fprintf(stderr, "hengevm: pvg-metal: screen %llu and a %ux%u pointer restored\n", (unsigned long long)d.on_screen, d.cursor_w, d.cursor_h);
}

#ifndef HENGEVM_PVG_LITE_H
#define HENGEVM_PVG_LITE_H

#include <stdint.h>

#include "gicv3.h"

/* HengeVM's own graphics device, for hosts without
   ParavirtualizedGraphics.framework (iOS). It speaks the protocol of Apple's
   guest driver (AppleParavirtGPU) so the driver starts and its commands
   complete; pvg_metal.m runs what they draw. */
typedef struct HvPvgLite HvPvgLite;

HvPvgLite *hv_pvg_lite_create(HvMachine *m, HvGic *gic, uint64_t gfx_pa, uint64_t iosfc_pa, int gfx_irq, int iosfc_irq);
void hv_pvg_lite_destroy(HvPvgLite *p);
/* Completes doorbells rung since the last call. Device lock held. */
void hv_pvg_lite_poll(HvPvgLite *p);
/* The display's refresh event and its time (see pvg_lite.c): paced from a thread that is not
   translating, so the guest sees an even series even while its CPUs are busy. Returns when the
   next refresh is due on the host's clock (mach ticks), or 0 when there is nothing to keep time
   for -- no display page, the guest has not asked for the interrupt, or the mode is not set. The
   caller sleeps until then rather than polling. */
uint64_t hv_pvg_lite_refresh(HvPvgLite *p);
/* The newest frame, BGRA, width * 4 bytes per row, if drawing has produced one. Returns 0 if so. */
int hv_pvg_lite_frame(HvPvgLite *p, const uint8_t **pixels, uint32_t *width, uint32_t *height);

/* Between the device and its Metal side (pvg_metal.m). */
typedef struct HvPvgMetal HvPvgMetal;
HvPvgMetal *hv_pvg_metal_create(HvPvgLite *lite);
void hv_pvg_metal_destroy(HvPvgMetal *m);
void hv_pvg_metal_submit(HvPvgMetal *m, HvPvgLite *lite, uint32_t channel, uint32_t *command, uint32_t length);
int hv_pvg_metal_snapshot(HvPvgMetal *m, uint8_t *bgra, uint32_t width, uint32_t height);
/* A crop: the screen rectangle x, y, width, height (each a share of the screen, 0..1).
   with_cursor 0 leaves the pointer out of the picture (the keyboard's loupe reads it that way). */
int hv_pvg_metal_snapshot_region(HvPvgMetal *m, uint8_t *bgra, uint32_t width, uint32_t height,
                                 double x, double y, double width_share, double height_share, int with_cursor);
int hv_pvg_lite_snapshot(HvPvgLite *p, uint8_t *bgra, uint32_t width, uint32_t height);
int hv_pvg_lite_snapshot_region(HvPvgLite *p, uint8_t *bgra, uint32_t width, uint32_t height,
                                double x, double y, double width_share, double height_share, int with_cursor);
int hv_pvg_metal_frame(HvPvgMetal *m, const uint8_t **pixels, uint32_t *width, uint32_t *height);
int hv_pvg_lite_task_read(HvPvgLite *p, uint32_t task, uint64_t offset, void *to, uint32_t length);
uint32_t hv_pvg_lite_task_page(HvPvgLite *p, uint32_t task, uint64_t offset);
uint8_t *hv_pvg_lite_page(HvPvgLite *p, uint32_t guest_page);
void *hv_pvg_lite_phys(HvPvgLite *p, uint64_t pa, uint64_t length);
uint64_t hv_pvg_lite_task_objects(HvPvgLite *p, uint32_t task);
/* The guest's GPU driver is an older one (macOS 14 seen): no object list command, compact surface descriptions. */
int hv_pvg_lite_old_driver(HvPvgLite *p);
/* A surface's descriptor (1 KB), or NULL if the mapper has none for it. */
const uint8_t *hv_pvg_lite_surface(HvPvgLite *p, uint32_t mapping);
/* Mirrors a write to the mapper's MMIO registers without draining its ring (devices/pvg_mac.m,
   whose iosurface-mapper is Apple's framework): the descriptors are still the guest's, which
   the video decoder's device reads for the surfaces a message lends (devices/vtdec.c). */
void hv_pvg_lite_mapper_reg(HvPvgLite *p, uint64_t off, uint64_t v);
void hv_pvg_metal_unmap(HvPvgMetal *m, uint32_t mapping);
/* The host wrote the guest's pages of surface `mapping` itself (the video decoder's picture): its host copy of
   those planes is stale, and the copy is made now rather than at a draw that might come too late. */
void hv_pvg_metal_surface_written(HvPvgMetal *m, uint32_t mapping);
void hv_pvg_lite_surface_written(HvPvgLite *p, uint32_t mapping);
/* Once everything handed to Metal so far has run and the GPU has finished it: hv_pvg_lite_mapper_done(lite, index). */
void hv_pvg_metal_after_gpu(HvPvgMetal *m, HvPvgLite *lite, uint64_t index);
void hv_pvg_lite_mapper_done(HvPvgLite *p, uint64_t index);
void hv_pvg_metal_cursor_moved(HvPvgMetal *m);
/* Details › Pointer's "Hide cursor": the last pointer input was a finger touch (1) or an
   external mouse (0); the pointer is hidden while touching when that setting is on. */
void hv_pvg_metal_set_cursor_touch(HvPvgMetal *m, int touch);
void hv_pvg_lite_set_cursor_touch(HvPvgLite *p, int touch);
/* Redraw the pointer now (the setting changed without a new input). */
void hv_pvg_lite_cursor_refresh(HvPvgLite *p);
/* Frames go to this CAMetalLayer from now on, drawn by the GPU. Any thread. */
void hv_pvg_metal_set_layer(HvPvgMetal *m, void *layer);
uint64_t hv_pvg_metal_gpu_frames(HvPvgMetal *m);
void hv_pvg_lite_task_pages(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, uint32_t *out);
int hv_pvg_lite_task_pages_match(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, const uint32_t *saved);
void hv_pvg_lite_set_layer(HvPvgLite *p, void *layer);
uint64_t hv_pvg_lite_gpu_frames(HvPvgLite *p);
/* The guest's swaps and the display's refreshes so far (perf line: drawn, against shown). */
uint64_t hv_pvg_lite_swaps(HvPvgLite *p);
uint64_t hv_pvg_lite_vblanks(HvPvgLite *p);
void hv_pvg_lite_barrier_stats(HvPvgLite *p, uint64_t out[4]);
/* The display's shared state page, or NULL before the guest named it. */
uint8_t *hv_pvg_lite_display_page(HvPvgLite *p);
void hv_pvg_lite_command(HvPvgLite *p, const uint32_t *command, uint32_t length);
void hv_pvg_lite_complete(HvPvgLite *p, uint32_t channel, uint32_t stamp);

/* Whether the file HV_PVG_TRACE_FILE names exists (tracing asked for while the guest runs): looked at no more than
   every 100 ms, as it was asked for every command (thousands a second, ~0.5% of busy time on the phone). */
int hv_pvg_trace_on(void);

/* The size macOS is told its screen is. Set before the machine starts; default 1920 x 1080. */
void hv_pvg_lite_set_mode(uint32_t width, uint32_t height);
void hv_pvg_lite_mode(uint32_t *width, uint32_t *height);
void hv_pvg_lite_set_size_mm(uint32_t width_mm, uint32_t height_mm);
/* The host's screen turned 90 degrees: the offered modes and the physical size swap width
   and height. set_orientation is for a page not yet written (before the guest's driver
   starts); apply_swap sets it and, for a page already written, takes the mode list away
   (the guest's unplug event) and offers the turned ladder about 100 ms later (its mode-change
   event), with the refresh event held off for a second so WindowServer can read the new
   attributes and switch the mode. */
void hv_pvg_lite_set_orientation(int swapped);
void hv_pvg_lite_apply_swap(HvPvgLite *p, int swapped);
/* The display reports itself as the Mac's built-in one instead of an external one (see
   pvg_lite.c): for an iMac or MacBook Pro identity, whose machine has its own screen. Set before
   the machine starts. */
void hv_pvg_lite_set_builtin_display(int builtin);
/* The model's own panel (devices/platform.h): its native pixel size and physical size,
   and its centre top cut-out (notch / Dynamic Island) in native pixels. Set before the
   machine starts, beside the built-in answer above. All zeroes: no panel of its own. */
void hv_pvg_lite_set_model_display(uint32_t px_w, uint32_t px_h,
                                   uint32_t mm_w, uint32_t mm_h,
                                   uint32_t cutout_w, uint32_t cutout_h);
/* The panel's DisplayID (devices/platform.h), published through the display page's
   attribute list so macOS can find the built-in panel's description, cut-out included.
   Set before the machine starts; 0 publishes none. The resolution does not change. */
void hv_pvg_lite_set_display_id(uint32_t display_id);

/* Instant resume (host/snapshot.c). State blobs: called with out NULL they return the size needed. */
size_t hv_pvg_lite_state(HvPvgLite *p, void *out, size_t cap);
int hv_pvg_lite_set_state(HvPvgLite *p, const void *in, size_t len);
void hv_pvg_lite_quiesce(HvPvgLite *p);
size_t hv_pvg_lite_display_state(HvPvgLite *p, void *out, size_t cap);
void hv_pvg_lite_set_display_state(HvPvgLite *p, const void *in, size_t len);
#include <stdio.h>
void hv_pvg_lite_debug(HvPvgLite *p, FILE *f);
void hv_pvg_metal_quiesce(HvPvgMetal *m);
size_t hv_pvg_metal_display_state(HvPvgMetal *m, void *out, size_t cap);
void hv_pvg_metal_set_display_state(HvPvgMetal *m, const void *in, size_t len);

#endif

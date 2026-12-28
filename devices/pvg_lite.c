/* The guest driver's view of the graphics device, worked out from its symbols
   and from tracing ParavirtualizedGraphics.framework (HV_PVG_TRACE=2):

   gfx registers
     +1000 enable, +1004 FIFO buffer size, +1010 ring offset in it (0x4000),
     +1030 FIFO buffer page (<< 14), +101c root page (<< 14)
     +1008 root ring write pointer (doorbell), +100c read pointer
     +1020 channel doorbell (the value is the channel)
     +1018 stamps-updated bits (1 << channel), +1014 display bits, +102c faults
     +1034 protocol version (the driver offers one, the device answers),
     +122c number of displays

   FIFO buffer: a control area where stamp[channel] is at +4 * channel, then
   the root ring. Root page: channel records at 0x400 + 0x14 * (channel - 1)
   of {write, read, -1, id, page table page}; the table lists the ring's 16 KB
   pages as 32-bit page numbers, zero after the last.

   Every command, on every ring, starts {op, length, stamp}. It is complete
   when the device has stored its stamp and moved the read pointer.

   Display: channel 4 op 1 names a shared state page the device fills in
   (modes, seq at +200, ack pending at +fa9, state at +fc0); the guest reads
   +100 once it has set its mask at +104, acks with op 2. Swaps are op 8:
   {port, 0, u64 mapping id, u64 gamma offset, u64 gamma length, count, sum},
   and the device counts them at +f98 with the mapping id at +fb0.

   A command with bit 16 of its op set first carries a barrier: {channel, stamp}.

   iosurface mapper: +1028 queue count, +1030 enable, +1000 ring, +1010
   descriptor table, +1008 size, +1018 submitted index, +1020 completed index.
   Ring entries are {op (1 map, 2 unmap, 3 test), mapping id, result, 0}. */

#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>
#include <os/lock.h>
#include <stdatomic.h>
#include "pvg_lite.h"
#include <mach/mach_time.h>

int hv_pvg_trace_on(void) {
    static const char *tf;
    static int read, on;
    static _Atomic uint64_t next;
    if (!read) read = 1, tf = getenv("HV_PVG_TRACE_FILE");
    if (!tf) return 0;
    uint64_t now = mach_absolute_time();
    if (now >= atomic_load_explicit(&next, memory_order_relaxed)) {
        on = access(tf, F_OK) == 0;
        atomic_store_explicit(&next, now + 2400000, memory_order_relaxed); /* 100 ms of 24 MHz ticks */
    }
    return on;
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/machine.h"

#define MAX_CHANNELS 16

struct HvPvgLite {
    HvMachine *m;
    HvGic *gic;
    int gfx_irq, iosfc_irq;
    int log;
    uint32_t regs[0x1000 / 4]; /* +1000.. */
    uint64_t io_regs[0x40 / 8];
    uint32_t root_rp, status, chan_pending;
    int root_pending, iosfc_pending;
    uint64_t display_pa;
    uint64_t swaps;
    /* The last stamp handed to the worker per channel, and who is being drained. */
    uint32_t submitted[MAX_CHANNELS];
    uint32_t draining;
    uint32_t barrier_waits[MAX_CHANNELS];
    uint64_t barriers, barrier_drains, barrier_retries, barrier_timeouts;
    CFTypeRef layer; /* retained until replaced; layer_lock serializes lazy replay handoff */
    os_unfair_lock layer_lock;
    int layer_set; /* an explicit NULL also overrides the renderer's Mac test layer */
    uint32_t task_root[512]; /* page of each task's root, by the id in commands */
    uint64_t task_objects[512], task_placement[512]; /* task offsets of its object lists */
    int old_driver; /* macOS 14's (and older?) GPU driver: object lists at a fixed place, compact surface descriptions */
    uint8_t obj_seen[512][8192];
    int tally;
    uint64_t counts[6][256];
    uint64_t execs, bad;
    double last_tally;
    _Atomic(HvPvgMetal *) metal; /* release-published after the cached layer is applied */
    int metal_tried;
    uint32_t stamps_pending; /* channels Metal finished, for the next poll */
    int vblank_enabled;
    uint64_t next_vblank;
    uint64_t vblanks;        /* refresh events sent (HV_PVG_VBLANK) */
    uint64_t mapper_seen;    /* mapper entries handed over already (their unmaps given to Metal) */
    uint32_t mapper_waiting; /* mapper completions waiting for the GPU (do_mapper) */
    /* A live display swap (hv_pvg_lite_apply_swap): the display's modes are taken away
       (event 8, the guest's destroyDisplayAttributes) and the turned ladder is offered about
       100 ms later (event 4, its createDisplayAttributes), like a display plugging back in
       with another shape. The refresh event stays quiet until vblank_hold_until so the
       attributes the guest rebuilt are not destroyed again before WindowServer reads them. */
    os_unfair_lock swap_lock;
    int swap_unplugged;
    uint64_t swap_plug_at;
    uint64_t vblank_hold_until;
};

/* What the guest's GetDeviceInfo asks for: key, value pairs, as the framework
   answers on an Apple GPU. */
static const uint32_t device_info[][2] = {
    {0x01, 4},      {0x02, 0},     {0x03, 0x400},  {0x04, 0x400},  {0x05, 0x400},  {0x06, 0x8000}, {0x07, 1},
    {0x08, 1},      {0x09, 1},     {0x0a, 8},      {0x0b, 0x1ff},  {0x0c, 1},      {0x0d, 0x10},   {0x0e, 1},
    {0x0f, 0x100},  {0x10, 1},     {0x11, 1},      {0x12, 0x20007}, {0x13, 1},     {0x14, 2},      {0x15, 1},
    {0x16, 2},      {0x17, 1},     {0x18, 1},      {0x19, 1},      {0x1a, 1},      {0x1b, 1},      {0x1c, 7},
    {0x21, 0xfff},  {0x24, 0xffffffff}, {0x1d, 0x400}, {0x1e, 0x1f}, {0x1f, 0x10000}, {0x20, 0x10}, {0x22, 5},
    {0x29, 7},      {0x23, 0x800}, {0x25, 0x3f1},  {0x28, 0x10},
};

static uint32_t *guest32(HvPvgLite *p, uint64_t pa) { return hv_phys_ptr(p->m, pa, 4); }

static uint32_t reg(HvPvgLite *p, uint32_t off) { return p->regs[(off - 0x1000) / 4]; }

static void do_root(HvPvgLite *p) {
    uint64_t buf = (uint64_t)reg(p, 0x1030) << 14;
    uint32_t off = reg(p, 0x1010), size = reg(p, 0x1004), wp = reg(p, 0x1008);
    if (!buf || size <= off) return;
    uint32_t ring = size - off;
    while (p->root_rp != wp) {
        uint32_t at = p->root_rp % ring, hdr[3];
        for (int i = 0; i < 3; i++) {
            uint32_t *w = guest32(p, buf + off + (at + 4u * i) % ring);
            hdr[i] = w ? *w : 0;
        }
        if (hdr[1] < 12 || hdr[1] > ring) {
            fprintf(stderr, "hengevm: pvg-lite: bad root command %x length %x\n", hdr[0], hdr[1]);
            p->root_rp = wp;
            break;
        }
        if (p->log) fprintf(stderr, "hengevm: pvg-lite: root op %x len %x stamp %x\n", hdr[0], hdr[1], hdr[2]);
        if ((hdr[0] & 0xffff) == 0x38 && hdr[1] >= 28) {
            uint32_t *id = guest32(p, buf + off + (at + 12) % ring), *page = guest32(p, buf + off + (at + 24) % ring);
            if (id && page && *id >> 1 < 512) p->task_root[*id >> 1] = *page;
        }
        if ((hdr[0] & 0xffff) == 0x3a && hdr[1] >= 24) {
            uint32_t *count = guest32(p, buf + off + (at + 12) % ring), *page = guest32(p, buf + off + (at + 20) % ring);
            uint32_t *dst = page ? hv_phys_ptr(p->m, (uint64_t)*page << 14, sizeof device_info) : NULL;
            if (dst && count) {
                uint32_t n = sizeof device_info / sizeof device_info[0];
                memcpy(dst, device_info, sizeof device_info);
                if (p->log) fprintf(stderr, "hengevm: pvg-lite: device info: %u keys (asked %u)\n", n, *count);
            }
        }
        p->root_rp += hdr[1];
        uint32_t *stamp = guest32(p, buf);
        if (stamp) __atomic_store_n(stamp, hdr[2], __ATOMIC_RELEASE);
    }
}

/* Reads a command's bytes out of a ring made of scattered pages. */
static void ring_read(HvPvgLite *p, const uint32_t *table, uint32_t size, uint32_t at, void *to, uint32_t n) {
    uint8_t *d = to;
    while (n) {
        uint32_t o = at % size, c = 0x4000 - (o & 0x3fff);
        if (c > n) c = n;
        uint8_t *q = hv_phys_ptr(p->m, ((uint64_t)table[o >> 14] << 14) + (o & 0x3fff), c);
        if (q) memcpy(d, q, c);
        else memset(d, 0, c);
        d += c, at += c, n -= c;
    }
}

/* The one mode the display offers. macOS takes the size it is given at boot. */
static uint32_t display_w = 1920, display_h = 1080;
/* The panel's real size, when known: macOS works out the pixel density from it and
   picks HiDPI (2x) for a Retina-dense panel, as on a real Mac. 0 = the old 400 mm. */
static uint32_t display_mm_w, display_mm_h;
/* The host's screen is on its side: the display's pixel and physical size swap width and
   height, and the guest's mode list is rewritten for the new shape. */
static int display_swapped;
/* The display reports itself as the Mac's built-in one (an iMac or MacBook Pro identity), not an
   external one. Two places carry the answer, both read from AppleParavirtDisplay's binary in the
   guest's kernelcache (macOS 27.2.1):
     - gfx register +0x1234: two bits per display port naming the connection's type. Start() only
       looks at it when the negotiated protocol version's feature list says it may (byte +0x31 of
       getAPVFeaturesForVersion, set from 0xc8 up; Henge answers 0xfc). Type 0 resolves to external
       and marks the port external; type 1 is internal and leaves it alone.
     - display state page +0x60: a flag word. createDisplayAttributes publishes the IOMFB property
       "external" = 1 whenever (word & ~2) is zero, and "primary" = the port when it is not -- so
       bit 0 (this display is the Mac's own) keeps the external property away and marks it primary.
   With the register left at 0 (the old behaviour) macOS sees an external display: no native
   scaling options of a built-in panel, no larger menu bar, no Dynamic Island. */
static int builtin_display;

/* The model's own panel (hv_platform_model_display): native pixels, physical
   millimetres and the centre top cut-out in native pixels. Zero until vm.c sets it
   from the chosen model, before the machine starts. */
static uint32_t model_px_w, model_px_h, model_mm_w, model_mm_h, model_cut_w, model_cut_h;

void hv_pvg_lite_set_model_display(uint32_t px_w, uint32_t px_h,
                                   uint32_t mm_w, uint32_t mm_h,
                                   uint32_t cutout_w, uint32_t cutout_h) {
    model_px_w = px_w;
    model_px_h = px_h;
    model_mm_w = mm_w;
    model_mm_h = mm_h;
    model_cut_w = cutout_w;
    model_cut_h = cutout_h;
}

void hv_pvg_lite_set_builtin_display(int builtin) { builtin_display = builtin; }

static int legacy_display(HvPvgLite *p);

/* The panel's DisplayID (hv_pvg_lite_set_display_id): the identity Henge writes to
   the display page's tagged list. 0 = no list at all. */
static uint32_t display_id;

void hv_pvg_lite_set_display_id(uint32_t id) { display_id = id; }

/* The display page's tagged attribute list: a count at +0x7c (the driver stops at 0x39
   entries), the byte offset of the entries from the page's start at +0x80, and entries
   of {u16 tag, u16 words, u32 values[words]}. createDisplayAttributes in macOS 27.2
   walks that list (the page pointer is ivar +0x1fe8) and keeps each value in its own
   ivar:
     tag 16 is BuiltIn -- one word into byte +0xecd, presence +0xe53, published as the
       IOMobileFramebuffer property "BuiltIn". Without it the panel carries no sign
       that it is the machine's own display, and userspace does not use the cut-out
       in the panel description.
     tag 55 is DisplayID -- one word into +0x2f60, published as "DisplayID", the name
       macOS matches the built-in panel's description, and the cut-out inside it, by.
   The mode list at +0x208/+0x210 is a different table, so this leaves the resolution
   and the mode macOS chose alone. setupSharedState (`str wzr, [x8, #0x7c]`) zeroes the
   count once, when the driver starts, so the list is put back whenever it is missing. */
static void display_attributes(HvPvgLite *p) {
    if (!display_id || legacy_display(p)) return;
    uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (!d || __atomic_load_n((uint32_t *)(d + 0x7c), __ATOMIC_ACQUIRE) >= 2) return;
    uint8_t *e = d + 0xc00;
    *(uint16_t *)(e + 0) = 16; /* BuiltIn: this is the machine's own panel */
    *(uint16_t *)(e + 2) = 1;  /* one word */
    *(uint32_t *)(e + 4) = 1;
    *(uint16_t *)(e + 8) = 55; /* DisplayID */
    *(uint16_t *)(e + 10) = 1; /* one word */
    *(uint32_t *)(e + 12) = display_id;
    *(uint32_t *)(d + 0x80) = 0xc00;
    __atomic_store_n((uint32_t *)(d + 0x7c), 2, __ATOMIC_RELEASE);
}

/* The built-in display's signals and the mode ladder are what the 27-era driver reads (they were
   decoded from macOS 27.2.1's kernelcache). The old one (macOS 14 Sonoma seen) reads the mode
   count and fits the panel to a mode it cannot scan out, which drew black regions and missing
   UI. A guest older than Sequoia runs that driver (it never sends command 0x44), so it keeps the
   page the way it was before: the display left external, the native mode alone. The app names
   such a guest with HV_DISPLAY_LEGACY=1, before the driver is met. */
static int legacy_display(HvPvgLite *p) {
    return p->old_driver || getenv("HV_DISPLAY_LEGACY") != NULL;
}

void hv_pvg_lite_set_size_mm(uint32_t width_mm, uint32_t height_mm) {
    display_mm_w = width_mm;
    display_mm_h = height_mm;
}

void hv_pvg_lite_set_mode(uint32_t width, uint32_t height) {
    display_w = width;
    display_h = height;
    __atomic_store_n(&display_swapped, 0, __ATOMIC_RELEASE);
}

void hv_pvg_lite_set_orientation(int swapped) {
    __atomic_store_n(&display_swapped, swapped != 0, __ATOMIC_RELEASE);
}

static void page32(uint8_t *d, uint32_t off, uint32_t v) { memcpy(d + off, &v, 4); }
static void pagef(uint8_t *d, uint32_t off, float v) { memcpy(d + off, &v, 4); }

/* The display's pixel and physical size in the orientation the host is in: the size the
   app set, turned 90 degrees while the host is on its side. The physical size turns with
   it so the density macOS works out stays the same either way up. */
static void display_geometry(uint32_t *w, uint32_t *h, uint32_t *mm_w, uint32_t *mm_h) {
    int swapped = __atomic_load_n(&display_swapped, __ATOMIC_ACQUIRE);
    uint32_t base_w = display_w ? display_w : 1920, base_h = display_h ? display_h : 1080;
    uint32_t base_mm_w = 400, base_mm_h = (uint32_t)((uint64_t)400 * base_h / base_w);
    /* The model's own panel, when the machine has one (hv_pvg_lite_set_model_display):
       its physical size replaces the 400 mm assumption, so macOS works the density out of
       the mode it is given -- the taller menu bar's density. (The panel's native pixels are
       not offered as a mode: that changed nothing, and the island's identity is in /product
       instead.) */
    if (display_mm_w && display_mm_h) base_mm_w = display_mm_w, base_mm_h = display_mm_h;
    else if (model_mm_w && model_mm_h) base_mm_w = model_mm_w, base_mm_h = model_mm_h;
    if (swapped) {
        if (w) *w = base_h;
        if (h) *h = base_w;
        if (mm_w) *mm_w = base_mm_h;
        if (mm_h) *mm_h = base_mm_w;
    } else {
        if (w) *w = base_w;
        if (h) *h = base_h;
        if (mm_w) *mm_w = base_mm_w;
        if (mm_h) *mm_h = base_mm_h;
    }
}

/* The display mode's size: what the pointer's position (+0xe00) and its picture are measured in, whatever the size
   of the surface macOS scans out (a scaled resolution chosen in its Displays settings draws a bigger or smaller one). */
void hv_pvg_lite_mode(uint32_t *width, uint32_t *height) {
    display_geometry(width, height, NULL, NULL);
}

/* The mode list: the user's selected size first (the first entry is the mode
   the guest boots in, so its pointer grid and its default scaling are the
   ones the app chose), then the smaller modes (Larger Text), and after them
   the larger modes (More Space), the largest offered last as its own max.
   Entries are 16 bytes at +0x210 -- {u16 width, u16 height, u32 refresh as
   16.16, u8 flags} -- the stride and the flags byte the guest's
   createDisplayAttributes reads (macOS 27.2.1: entry = page + 0x210 + i << 4).
   macOS takes the first entry's size as the display's native format and
   presets it as the screen's maximum, scaling every other mode off it; the
   larger max is therefore kept apart from that preset: the modes above the
   selected size come after the smaller ones, so the selected size stays both
   the boot mode and the native format, and the larger modes do not push the
   ladder's head past what the guest presets.
   (The model's panel-native pixels were also offered here, first and then
   second, while chasing the taller menu bar / Dynamic Island: the menu bar
   did not change either way, and the island's identity is in /product
   instead -- see display_identity_prop in host/dt_fixup.c -- so offering
   them only disturbed the user's selected resolution.)
   No mode is above the panel's physical size's density: the panel's
   physical size (above) is still the selected size's, so the density macOS
   works out and the HiDPI options stay the ones the app chose. */
static void display_write_modes(HvPvgLite *p, uint8_t *d) {
    uint32_t w, h;
    display_geometry(&w, &h, NULL, NULL);
    const char *hzenv = getenv("HV_HZ");
    uint32_t hz = hzenv && atoi(hzenv) > 0 ? (uint32_t)atoi(hzenv) : 60;
    static const int scales[][2] = {{1, 1}, {2, 3}, {1, 2}, {6, 5}, {3, 2}};
    size_t modes = legacy_display(p) ? 1 : sizeof scales / sizeof scales[0];
    for (size_t k = 0; k < modes; k++) {
        uint8_t *m = d + 0x210 + 16 * k;
        uint32_t mw = w, mh = h;
        if (scales[k][0] != 1 || scales[k][1] != 1) {
            mw = (uint32_t)(((uint64_t)w * scales[k][0] + scales[k][1] / 2) / scales[k][1]) & ~1u;
            mh = (uint32_t)(((uint64_t)h * scales[k][0] + scales[k][1] / 2) / scales[k][1]) & ~1u;
        }
        *(uint16_t *)(m + 0) = (uint16_t)mw;
        *(uint16_t *)(m + 2) = (uint16_t)mh;
        *(uint32_t *)(m + 4) = hz << 16;
        m[8] = 0; /* a plain mode: neither flag checked against the driver's capabilities */
    }
    page32(d, 0x208, (uint32_t)modes); /* the mode count, read as a u16 */
}

static void display_set_page(HvPvgLite *p, uint64_t pa) {
    uint8_t *d = hv_phys_ptr(p->m, pa, 0x4000);
    if (!d) return;
    p->display_pa = pa;
    uint32_t width_mm, height_mm;
    display_geometry(NULL, NULL, &width_mm, &height_mm);
    page32(d, 0x00, 1);
    page32(d, 0x14, height_mm << 16 | width_mm);
    page32(d, 0x18, 0x01000100);
    page32(d, 0x1c, 0x400);
    page32(d, 0x20, 3);
    pagef(d, 0x24, (float)width_mm);
    pagef(d, 0x28, (float)height_mm);
    /* +0x60: the display's flags. Bit 0: this is the Mac's own display (createDisplayAttributes
       then publishes "primary" and never the external property); bit 1: it is an external one.
       Left 0 (the old behaviour) the guest publishes "external" = 1 itself. */
    page32(d, 0x60, builtin_display && !legacy_display(p) ? 1 : 0);
    display_write_modes(p, d);
    pagef(d, 0xa10, 1.0f); /* identity colour matrix */
    pagef(d, 0xa24, 1.0f);
    pagef(d, 0xa38, 1.0f);
    /* The built-in panel's cut-out is not a page field of its own: macOS finds it in the
       description of the panel whose DisplayID the attribute list names, so the list
       below carries that identity. (+0xa10 is the colour matrix's first word, not a
       cut-out: overwriting it corrupted the matrix.) */
    d[0xa73] = 1;
    page32(d, 0x200, 1); /* the mode list's sequence number, which the guest acks */
    d[0xfa9] = 1;        /* ack pending */
    page32(d, 0xfc0, 1); /* state: told the guest, waiting for the ack */
    __atomic_store_n((uint32_t *)(d + 0x100), 4, __ATOMIC_RELEASE); /* mode change: read when the guest sets its mask */
    display_attributes(p);
}

/* The second half of a live rotation: the page gets the turned physical size and mode
   ladder, the mode list's sequence number moves on for the guest's ack, the config epoch
   moves (the display's configuration changed) and the mode-change event is raised with the
   GPU interrupt pended. The refresh event is held off for a second afterwards: the guest's
   refresh handler destroys its display attributes every time, and the ones it has just
   rebuilt from the new mode ladder have to stay up long enough for WindowServer to read
   them and switch the mode. */
static void swap_plug(HvPvgLite *p) {
    uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (!d) return;
    uint32_t w, h, mm_w, mm_h;
    display_geometry(&w, &h, &mm_w, &mm_h);
    page32(d, 0x14, mm_h << 16 | mm_w);
    pagef(d, 0x24, (float)mm_w);
    pagef(d, 0x28, (float)mm_h);
    display_write_modes(p, d);
    uint32_t seq = *(const uint32_t *)(d + 0x200) + 1;
    if (!seq) seq = 1;
    page32(d, 0x200, seq);
    uint64_t epoch;
    memcpy(&epoch, d + 0x58, 8); /* the display's configuration epoch (read by createDisplayAttributes) */
    epoch++;
    memcpy(d + 0x58, &epoch, 8);
    d[0xfa9] = 1;
    page32(d, 0xfc0, 1);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_fetch_or((uint32_t *)(d + 0x100), 4, __ATOMIC_RELEASE);
    if (p->gic) hv_gicv3_pend(p->gic, p->gfx_irq);
    __atomic_store_n(&p->vblank_hold_until, mach_absolute_time() + 24000000ull, __ATOMIC_RELEASE);
    fprintf(stderr, "hengevm: display: mode %ux%u (%u x %u mm)\n", w, h, mm_w, mm_h);
}

/* Called from the refresh thread and CPU 0's tick: once the guest has had a moment to take
   the unplug, the turned mode ladder is offered (swap_plug). */
static void swap_advance(HvPvgLite *p) {
    if (!__atomic_load_n(&p->swap_unplugged, __ATOMIC_ACQUIRE)) return;
    if (mach_absolute_time() < __atomic_load_n(&p->swap_plug_at, __ATOMIC_ACQUIRE)) return;
    os_unfair_lock_lock(&p->swap_lock);
    if (__atomic_load_n(&p->swap_unplugged, __ATOMIC_ACQUIRE) &&
        mach_absolute_time() >= __atomic_load_n(&p->swap_plug_at, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&p->swap_unplugged, 0, __ATOMIC_RELEASE);
        swap_plug(p);
    }
    os_unfair_lock_unlock(&p->swap_lock);
}

/* The live side of the rotation: a guest already running is told its display went away
   (the mode list emptied and the unplug event raised), then about 100 ms later is offered
   the turned mode list and physical size with the mode-change event, as a display plugging
   back in would. The guest's first mode is compared first: a page restored from a snapshot
   in the same orientation is left alone. */
void hv_pvg_lite_apply_swap(HvPvgLite *p, int swapped) {
    hv_pvg_lite_set_orientation(swapped);
    if (!p || !p->display_pa) return;
    uint8_t *d = hv_phys_ptr(p->m, p->display_pa, 0x4000);
    if (!d) return;
    os_unfair_lock_lock(&p->swap_lock);
    uint32_t w, h;
    display_geometry(&w, &h, NULL, NULL);
    if (__atomic_load_n(&p->swap_unplugged, __ATOMIC_ACQUIRE)) { /* the plug is still due: it takes the orientation in force now */
        __atomic_store_n(&p->swap_plug_at, mach_absolute_time() + 24000000ull / 10, __ATOMIC_RELEASE);
        os_unfair_lock_unlock(&p->swap_lock);
        return;
    }
    uint32_t first = *(const uint32_t *)(d + 0x210);
    uint32_t count = *(const uint32_t *)(d + 0x208);
    if (count && (uint32_t)(first & 0xffff) == w && (uint32_t)(first >> 16) == h) {
        os_unfair_lock_unlock(&p->swap_lock);
        return;
    }
    page32(d, 0x208, 0); /* no modes while unplugged */
    page32(d, 0xfc0, 0);
    __atomic_fetch_or((uint32_t *)(d + 0x100), 8, __ATOMIC_RELEASE); /* display attributes removed */
    if (p->gic) hv_gicv3_pend(p->gic, p->gfx_irq);
    __atomic_store_n(&p->swap_plug_at, mach_absolute_time() + 24000000ull / 10, __ATOMIC_RELEASE); /* 100 ms later: the plug */
    __atomic_store_n(&p->swap_unplugged, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&p->vblank_hold_until, 0, __ATOMIC_RELEASE);
    os_unfair_lock_unlock(&p->swap_lock);
    fprintf(stderr, "hengevm: display: unplug for %ux%u\n", w, h);
}

static void display_ack(HvPvgLite *p, uint32_t seq) {
    uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (!d) return;
    *(uint32_t *)(d + 0xfbc) = seq;
    d[0xfa9] = 0;
    *(uint32_t *)(d + 0xfc0) = 2;
    fprintf(stderr, "hengevm: display: guest ack %u\n", seq);
}

static int task_read(HvPvgLite *p, uint32_t task, uint64_t off, void *to, uint32_t n);
static void display_swap(HvPvgLite *p, uint64_t mapping, const uint32_t *args) {
    uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (!d) return;
    memcpy(d + 0xf80, args + 4, 16); /* gamma table offset, length */
    memcpy(d + 0xf90, args + 8, 8);  /* gamma entries, sum */
    {   /* m4 fork: say what the gamma table is whenever it changes (colour is washed out without it) */
        static uint32_t last[6];
        if (memcmp(last, args + 4, sizeof last)) {
            memcpy(last, args + 4, sizeof last);
            uint64_t off = (uint64_t)args[5] << 32 | args[4], len = (uint64_t)args[7] << 32 | args[6];
            fprintf(stderr, "hvgamma: swap %llu port %u w1 %#x off %#llx len %#llx count %u sum %#x\n",
                    (unsigned long long)p->swaps, args[0], args[1], (unsigned long long)off, (unsigned long long)len, args[8], args[9]);
            fprintf(stderr, "hvgamma: args");
            for (int i = 0; i < 10; i++) fprintf(stderr, " %08x", args[i]);
            fprintf(stderr, "\n");
            const uint8_t *g = off ? hv_phys_ptr(p->m, off, 64) : NULL;
            if (g) {
                fprintf(stderr, "hvgamma: phys@off");
                for (int i = 0; i < 64; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", g[i]);
                fprintf(stderr, "\n");
            }
            if (off && off + 64 <= 0x4000) {
                fprintf(stderr, "hvgamma: page@off");
                for (int i = 0; i < 64; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", d[off + i]);
                fprintf(stderr, "\n");
            }
            for (uint32_t t = 0, shown = 0; off && t < 512 && shown < 8; t++) {
                uint8_t g[96];
                if (task_read(p, t, off, g, sizeof g) != 0) continue;
                shown++;
                fprintf(stderr, "hvgamma: task %u@off", t);
                for (int i = 0; i < 96; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", g[i]);
                fprintf(stderr, "\n");
                uint8_t mid[48]; /* the middle and end of the table too, whatever its layout */
                if (task_read(p, t, off + 0x600, mid, sizeof mid) == 0) {
                    fprintf(stderr, "hvgamma: task %u@off+600", t);
                    for (int i = 0; i < 48; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", mid[i]);
                    fprintf(stderr, "\n");
                }
                if (task_read(p, t, off + 0xbf0, mid, sizeof mid) == 0) {
                    fprintf(stderr, "hvgamma: task %u@off+bf0", t);
                    for (int i = 0; i < 48; i++) fprintf(stderr, "%s%02x", i % 4 ? "" : " ", mid[i]);
                    fprintf(stderr, "\n");
                }
            }
            fprintf(stderr, "hvgamma: state a00..a80");
            for (int i = 0xa00; i < 0xa80; i += 4) fprintf(stderr, " %08x", *(uint32_t *)(d + i));
            fprintf(stderr, "\n");
        }
    }
    p->swaps++;
    *(uint32_t *)(d + 0xf98) = (uint32_t)p->swaps;
    *(uint32_t *)(d + 0xfb0) = (uint32_t)mapping;
    __atomic_fetch_or((uint32_t *)(d + 0x100), 2, __ATOMIC_RELEASE);
    if (p->log) fprintf(stderr, "hengevm: pvg-lite: swap %llu: mapping %llu\n", (unsigned long long)p->swaps, (unsigned long long)mapping);
}

/* Task memory: the root page holds {table page, depth}; each level has 4096
   32-bit page numbers, so one level maps 64 MB. Returns a host pointer valid
   to the end of the guest's 16 KB page. */
static uint8_t *task_ptr(HvPvgLite *p, uint32_t task, uint64_t off, uint32_t *avail) {
    if (task >= 512 || !p->task_root[task]) return NULL;
    uint32_t *root = hv_phys_ptr(p->m, (uint64_t)p->task_root[task] << 14, 0x4000);
    if (!root) return NULL;
    uint32_t page = root[0], depth = root[1];
    if (depth < 1 || depth > 3) return NULL;
    uint64_t vpn = off >> 14;
    for (int level = (int)depth - 1; level >= 0; level--) {
        uint32_t *t = page ? hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000) : NULL;
        if (!t) return NULL;
        page = t[(vpn >> (12 * level)) & 0xfff] & 0x7fffffff; /* bit 31 is a flag */
    }
    if (!page) return NULL;
    uint32_t in = (uint32_t)(off & 0x3fff);
    if (avail) *avail = 0x4000 - in;
    return hv_phys_ptr(p->m, ((uint64_t)page << 14) + in, 0x4000 - in);
}

static int task_read(HvPvgLite *p, uint32_t task, uint64_t off, void *to, uint32_t n) {
    uint8_t *d = to;
    while (n) {
        uint32_t avail = 0;
        uint8_t *q = task_ptr(p, task, off, &avail);
        if (!q) return -1;
        uint32_t c = n < avail ? n : avail;
        memcpy(d, q, c);
        d += c, off += c, n -= c;
    }
    return 0;
}

int hv_pvg_lite_task_read(HvPvgLite *p, uint32_t task, uint64_t offset, void *to, uint32_t length) {
    return task_read(p, task, offset, to, length);
}

uint32_t hv_pvg_lite_task_page(HvPvgLite *p, uint32_t task, uint64_t offset) {
    if (task >= 512 || !p->task_root[task]) return 0;
    uint32_t *root = hv_phys_ptr(p->m, (uint64_t)p->task_root[task] << 14, 0x4000);
    if (!root) return 0;
    uint32_t page = root[0], depth = root[1];
    if (depth < 1 || depth > 3) return 0;
    uint64_t vpn = offset >> 14;
    for (int level = (int)depth - 1; level >= 0; level--) {
        uint32_t *t = page ? hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000) : NULL;
        if (!t) return 0;
        page = t[(vpn >> (12 * level)) & 0xfff] & 0x7fffffff;
    }
    return page;
}

/* Read each live leaf once, stripping the flag in bit 31. A missing table supplies zeroes. */
static int task_pages(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, uint32_t *out, const uint32_t *saved) {
    const uint32_t *root = task < 512 && p->task_root[task]
        ? hv_phys_ptr(p->m, (uint64_t)p->task_root[task] << 14, 0x4000) : NULL;
    uint32_t depth = root ? root[1] : 0;
    if (depth > 3) depth = 0;
    uint32_t top = depth ? root[0] : 0;
    for (uint64_t i = 0; i < n;) {
        uint64_t vpn = first + i;
        uint32_t page = top;
        for (int level = (int)depth - 1; page && level >= 1; level--) {
            const uint32_t *t = hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000);
            page = t ? t[(vpn >> (12 * level)) & 0xfff] & 0x7fffffff : 0;
        }
        const uint32_t *leaf = page ? hv_phys_ptr(p->m, (uint64_t)page << 14, 0x4000) : NULL;
        uint64_t in = vpn & 0xfff, run = 4096 - in;
        if (run > n - i) run = n - i;
        if (saved) {
            uint32_t diff = 0;
            for (uint64_t k = 0; k < run; k++)
                diff |= saved[i + k] ^ (leaf ? leaf[in + k] & 0x7fffffff : 0);
            if (diff) return 0;
        } else if (leaf) {
            for (uint64_t k = 0; k < run; k++) out[i + k] = leaf[in + k] & 0x7fffffff;
        } else {
            memset(out + i, 0, run * sizeof *out);
        }
        i += run;
    }
    return 1;
}

void hv_pvg_lite_task_pages(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, uint32_t *out) {
    task_pages(p, task, first, n, out, NULL);
}

int hv_pvg_lite_task_pages_match(HvPvgLite *p, uint32_t task, uint64_t first, uint64_t n, const uint32_t *saved) {
    return task_pages(p, task, first, n, NULL, saved);
}

uint8_t *hv_pvg_lite_page(HvPvgLite *p, uint32_t guest_page) {
    return hv_phys_ptr(p->m, (uint64_t)guest_page << 14, 0x4000);
}

void *hv_pvg_lite_phys(HvPvgLite *p, uint64_t pa, uint64_t length) {
    return hv_phys_ptr(p->m, pa, length);
}

/* macOS 15 and later name each task's object list with command 0x44. Older guest drivers (macOS 14 Sonoma
   seen) never send it: their list is at task offset 0x4000, the same 12-byte entries (found by probing). */
#define OLD_DRIVER_OBJECTS 0x4000
uint64_t hv_pvg_lite_task_objects(HvPvgLite *p, uint32_t task) {
    if (task >= 512) return 0;
    if (!p->task_objects[task] && p->task_root[task]) {
        if (!p->old_driver) {
            p->old_driver = 1;
            fprintf(stderr, "hengevm: pvg-lite: an older guest GPU driver (no object list command): its own layouts\n");
        }
        return OLD_DRIVER_OBJECTS;
    }
    return p->task_objects[task];
}

int hv_pvg_lite_old_driver(HvPvgLite *p) { return p->old_driver; }

/* A stamp Metal finished: the guest sees it and the next poll raises the interrupt. */
void hv_pvg_lite_complete(HvPvgLite *p, uint32_t ch, uint32_t stamp) {
    uint64_t buf = (uint64_t)reg(p, 0x1030) << 14;
    uint32_t *s = buf ? guest32(p, buf + 4 * ch) : NULL;
    if (s) __atomic_store_n(s, stamp, __ATOMIC_RELEASE);
    /* The interrupt now, from this thread: the GIC wakes the CPU it goes to. Left for
       CPU 0's next poll this could wait for its timer, up to 10 ms if it is idle, and
       the guest waits for this between the many batches of work in a frame. */
    __atomic_fetch_or(&p->status, 1u << ch, __ATOMIC_ACQ_REL);
    hv_gicv3_pend(p->gic, p->gfx_irq);
    if (p->m->ncpus == 1) hv_machine_wake(p->m);
}

void hv_pvg_lite_set_layer(HvPvgLite *p, void *layer) {
    if (!p) return;
    CFTypeRef retained = layer ? CFRetain(layer) : NULL;
    os_unfair_lock_lock(&p->layer_lock);
    CFTypeRef previous = p->layer;
    p->layer = retained;
    p->layer_set = 1;
    HvPvgMetal *metal = atomic_load_explicit(&p->metal, memory_order_acquire);
    if (metal) hv_pvg_metal_set_layer(metal, layer);
    os_unfair_lock_unlock(&p->layer_lock);
    if (previous) CFRelease(previous);
}

void hv_pvg_lite_barrier_stats(HvPvgLite *p, uint64_t out[4]) {
    out[0] = p->barriers, out[1] = p->barrier_drains, out[2] = p->barrier_retries, out[3] = p->barrier_timeouts;
}

uint64_t hv_pvg_lite_gpu_frames(HvPvgLite *p) {
    return p && p->metal ? hv_pvg_metal_gpu_frames(p->metal) : 0;
}

/* The video decoder writes a picture into a lent surface's pages itself (devices/vtdec.c), where nothing of the
   GPU's is involved: the host copy of a two-plane surface has to be told, or it waits for a draw to notice. */
void hv_pvg_lite_surface_written(HvPvgLite *p, uint32_t mapping) {
    HvPvgMetal *metal = p ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
    if (metal) hv_pvg_metal_surface_written(metal, mapping);
}

/* The guest's swaps (what the Mac asked to put on the screen) and this device's refreshes, for the 10 s
   perf line: the two next to the frames the screen actually took tell a Mac that draws slowly apart from
   a display that drops what it is given. */
uint64_t hv_pvg_lite_swaps(HvPvgLite *p) { return p ? __atomic_load_n(&p->swaps, __ATOMIC_RELAXED) : 0; }
uint64_t hv_pvg_lite_vblanks(HvPvgLite *p) { return p ? __atomic_load_n(&p->vblanks, __ATOMIC_RELAXED) : 0; }

void hv_pvg_lite_set_cursor_touch(HvPvgLite *p, int touch) {
    HvPvgMetal *metal = p ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
    if (metal) hv_pvg_metal_set_cursor_touch(metal, touch);
}

void hv_pvg_lite_cursor_refresh(HvPvgLite *p) {
    HvPvgMetal *metal = p ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
    if (metal) hv_pvg_metal_cursor_moved(metal);
}

int hv_pvg_lite_snapshot(HvPvgLite *p, uint8_t *bgra, uint32_t width, uint32_t height) {
    return p && p->metal ? hv_pvg_metal_snapshot(p->metal, bgra, width, height) : -1;
}

int hv_pvg_lite_snapshot_region(HvPvgLite *p, uint8_t *bgra, uint32_t width, uint32_t height,
                                double x, double y, double width_share, double height_share, int with_cursor) {
    return p && p->metal ? hv_pvg_metal_snapshot_region(p->metal, bgra, width, height, x, y, width_share, height_share, with_cursor) : -1;
}

int hv_pvg_lite_frame(HvPvgLite *p, const uint8_t **pixels, uint32_t *width, uint32_t *height) {
    return p && p->metal ? hv_pvg_metal_frame(p->metal, pixels, width, height) : -1;
}

static void tally_object(HvPvgLite *p, uint32_t task, uint32_t ref, const char *why) {
    if (task >= 512 || ref >= 8192 || !ref || p->obj_seen[task][ref]) return;
    p->obj_seen[task][ref] = 1;
    uint32_t e[3] = {0}, pl[6] = {0};
    if (task_read(p, task, p->task_objects[task] + ref * 12ull, e, 12)) return;
    task_read(p, task, p->task_placement[task] + ref * 24ull, pl, 24);
    uint64_t off = (uint64_t)e[2] << 32 | e[1];
    uint32_t d[36] = {0};
    int have = task_read(p, task, off, d, sizeof d) == 0;
    fprintf(stderr, "pvgobj %s task %u ref %u entry %08x %08x %08x placement %08x %08x %08x %08x %08x %08x data(%d)", why, task, ref, e[0], e[1], e[2], pl[0], pl[1], pl[2], pl[3], pl[4], pl[5], have);
    if (have) for (int i = 0; i < 36; i++) fprintf(stderr, " %08x", d[i]);
    fprintf(stderr, "\n");
}

/* HV_PVG_TALLY: which serialized commands the guest uses. Encoder types: 0
   render, 1 compute, 2 blit, 4 info. */
static void tally_buffer(HvPvgLite *p, uint32_t task, uint64_t off, uint64_t len) {
    uint32_t hdr[2];
    uint64_t at = off, end = off + len;
    if (task_read(p, task, at, hdr, 8)) {
        if (p->bad++ < 6) {
            uint32_t *root = task < 512 && p->task_root[task] ? hv_phys_ptr(p->m, (uint64_t)p->task_root[task] << 14, 0x4000) : NULL;
            uint32_t *t0 = root ? hv_phys_ptr(p->m, (uint64_t)root[0] << 14, 0x4000) : NULL;
            if (t0) {
                fprintf(stderr, "pvgtally top:");
                for (int i = 0; i < 8; i++) fprintf(stderr, " %x", t0[i]);
                uint32_t *t1 = t0[0] ? hv_phys_ptr(p->m, (uint64_t)(t0[0] & 0x7fffffff) << 14, 0x4000) : NULL;
                if (t1) {
                    fprintf(stderr, " leaf[%llx]:", (unsigned long long)(off >> 14));
                    for (int i = -2; i < 4; i++) fprintf(stderr, " %x", t1[(off >> 14) + i]);
                }
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "pvgtally read failed: task %u off %llx len %llx root page %x root %x %x %x %x %x %x\n", task, (unsigned long long)off, (unsigned long long)len,
                    task < 512 ? p->task_root[task] : 0, root ? root[0] : 0, root ? root[1] : 0, root ? root[2] : 0, root ? root[3] : 0, root ? root[4] : 0, root ? root[5] : 0);
        }
        return;
    }
    at += 8;
    uint32_t type = hdr[1] & 0xff, cont = (hdr[1] >> 8) & 0xff;
    if (type == 5) { /* protection options, then the real header */
        at += 8;
        if (task_read(p, task, at, hdr, 8)) { p->bad++; return; }
        at += 8;
        type = hdr[1] & 0xff, cont = (hdr[1] >> 8) & 0xff;
    }
    if (type > 5) { p->bad++; return; }
    uint64_t seg_end = at + hdr[0];
    if (seg_end > end) seg_end = end;
    if (type == 0 && !cont) { /* a render pass description comes first: {tag, size} records until tag 0xffffffff? */
        uint32_t r[2];
        if (task_read(p, task, at, r, 8)) { p->bad++; return; }
        p->counts[5][r[0] & 0xff]++; /* its first word, to learn its shape */
        static int shown;
        if (shown++ < 3) {
            uint32_t w[72] = {0};
            task_read(p, task, at, w, sizeof w);
            fprintf(stderr, "pvgpass");
            for (int i = 0; i < 72; i++) fprintf(stderr, " %08x", w[i]);
            fprintf(stderr, "\n");
        }
    }
    while (at + 8 <= seg_end) {
        uint32_t r[2];
        if (task_read(p, task, at, r, 8)) { p->bad++; return; }
        if (r[1] < 8 || at + r[1] > seg_end) { p->bad++; break; }
        if (r[0] < 256) p->counts[type][r[0]]++;
        if (type == 0) { /* the objects it names */
            uint32_t a[32] = {0}, c = r[1] - 8 > sizeof a ? sizeof a : r[1] - 8;
            task_read(p, task, at + 8, a, c);
            if (r[0] == 116) tally_object(p, task, a[0], "pipeline");
            if (r[0] == 114 || r[0] == 161) for (uint32_t i = 0; i < a[1] && i < 16; i++) tally_object(p, task, a[2 + i], "texture");
            if (r[0] == 112) for (uint32_t i = 0; i < a[1] && i < 16; i++) tally_object(p, task, a[2 + i], "sampler");
            if (r[0] == 125 || r[0] == 110 || r[0] == 157)
                for (uint32_t i = 0; i < a[1] && i < 6; i++) tally_object(p, task, *(uint32_t *)((uint8_t *)a + 8 + i * 12), "buffer");
            if (r[0] == 7) tally_object(p, task, a[1], "indexbuf");
        }
        at += r[1];
    }
}

static void tally_exec(HvPvgLite *p, const uint32_t *table, uint32_t size, uint32_t rd, uint32_t len, uint32_t skip) {
    uint32_t a[3];
    ring_read(p, table, size, rd + 12 + skip, a, 12);
    uint32_t task = a[0], resources = a[1], buffers = a[2];
    if (buffers > 64 || 12 + skip + 12 + resources * 8 + buffers * 16 > len) { p->bad++; return; }
    for (uint32_t i = 0; i < buffers; i++) {
        uint64_t b[2];
        ring_read(p, table, size, rd + 12 + skip + 12 + resources * 8 + i * 16, b, 16);
        tally_buffer(p, task, b[0], b[1]);
    }
    p->execs++;
    if (p->execs % 2000 == 0) {
        fprintf(stderr, "pvgtally execs %llu bad %llu\n", (unsigned long long)p->execs, (unsigned long long)p->bad);
        for (int t = 0; t < 6; t++)
            for (int i = 0; i < 256; i++)
                if (p->counts[t][i]) fprintf(stderr, "pvgtally %d %d %llu\n", t, i, (unsigned long long)p->counts[t][i]);
    }
}

/* Commands that do something even without a GPU to run them. */
static void channel_command(HvPvgLite *p, const uint32_t *table, uint32_t size, uint32_t rd, const uint32_t *hdr) {
    uint32_t op = hdr[0] & 0xffff, args[32], skip = (hdr[0] >> 16) * 8; /* the barriers come first */
    uint32_t n = hdr[1] > 12 + skip ? hdr[1] - 12 - skip : 0;
    if (n > sizeof args) n = sizeof args;
    {   /* HV_PVG_OPS=1: the first of each channel command the guest sends, with its words (a driver whose commands differ) */
        static int on = -1;
        static uint8_t seen[0x10000 / 8];
        if (on < 0) on = getenv("HV_PVG_OPS") != NULL;
        if (on && !(seen[op / 8] & (1 << (op % 8)))) {
            seen[op / 8] |= (uint8_t)(1 << (op % 8));
            uint32_t w[16] = {0};
            ring_read(p, table, size, rd + 12 + skip, w, n < sizeof w ? n : sizeof w);
            fprintf(stderr, "pvgop 0x%x len %u skip %u:", op, hdr[1], skip);
            for (uint32_t i = 0; i < 16 && i * 4 < n; i++) fprintf(stderr, " %08x", w[i]);
            fprintf(stderr, "\n");
        }
    }
    if (op == 0x38) {
        ring_read(p, table, size, rd + 12 + skip, args, 16);
        if (args[0] >> 1 < 512) p->task_root[args[0] >> 1] = args[3];
        return;
    }
    if (op == 0x44) {
        ring_read(p, table, size, rd + 12 + skip, args, 28);
        if (args[0] < 512) {
            p->task_objects[args[0]] = (uint64_t)args[2] << 32 | args[1];
            p->task_placement[args[0]] = (uint64_t)args[4] << 32 | args[3];
            if (p->tally) fprintf(stderr, "pvgobj list task %u objects %llx len %x placement %llx len %x\n", args[0], (unsigned long long)p->task_objects[args[0]], args[5], (unsigned long long)p->task_placement[args[0]], args[6]);
        }
        return;
    }
    if (op == 0x43 && p->tally) tally_exec(p, table, size, rd, hdr[1], skip);
    if (p->metal) return; /* in order, on its worker */
    if (op != 1 && op != 2 && op != 8) return;
    memset(args, 0, sizeof args);
    ring_read(p, table, size, rd + 12 + skip, args, n);
    if (op == 1) display_set_page(p, (uint64_t)args[1] << 14);
    else if (op == 2) display_ack(p, args[1]);
    else display_swap(p, (uint64_t)args[3] << 32 | args[2], args);
}

/* The mapper's table: a u32 per 16 KB of descriptors, physical address >> 12 with bit 0 meaning present. */
const uint8_t *hv_pvg_lite_surface(HvPvgLite *p, uint32_t mapping) {
    /* macOS 14's driver writes 0x200-byte descriptions, 32 to a page; later ones 0x400, 16 to a page. Reading the
       older ones as 0x400 apart put id 2k on the first half of "slot" k and never read id 2k+1 at all. */
    uint32_t per = p->old_driver ? 32 : 16, size = 0x4000 / per;
    uint64_t table = p->io_regs[0x10 / 8];
    uint32_t *e = table ? hv_phys_ptr(p->m, table + (mapping / per) * 4ull, 4) : NULL;
    if (!e || !(*e & 1)) return NULL;
    return hv_phys_ptr(p->m, ((uint64_t)(*e & ~1u) << 12) + (mapping % per) * (uint64_t)size, size);
}

void hv_pvg_lite_mapper_reg(HvPvgLite *p, uint64_t off, uint64_t v) {
    if (!p) return;
    if (off >= 0x1000 && off < 0x1040) p->io_regs[(off - 0x1000) / 8] = v;
}

uint8_t *hv_pvg_lite_display_page(HvPvgLite *p) {
    return p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
}

void hv_pvg_lite_command(HvPvgLite *p, const uint32_t *cmd, uint32_t len) {
    uint32_t op = cmd[0] & 0xffff, skip = (cmd[0] >> 16) * 8;
    uint32_t n = len > 12 + skip ? len - 12 - skip : 0;
    const uint32_t *args = (const uint32_t *)((const uint8_t *)cmd + 12 + skip);
    if (op == 1 && n >= 8) display_set_page(p, (uint64_t)args[1] << 14);
    else if (op == 2 && n >= 8) display_ack(p, args[1]);
    else if (op == 8 && n >= 16) display_swap(p, (uint64_t)args[3] << 32 | args[2], args);
}

/* The Metal side, made the first time the guest's GPU work needs it. */
static void ensure_metal(HvPvgLite *p) {
    os_unfair_lock_lock(&p->layer_lock);
    if (!p->metal_tried) {
        p->metal_tried = 1;
        HvPvgMetal *metal = getenv("HV_PVG_NO_METAL") ? NULL : hv_pvg_metal_create(p);
        if (metal && p->layer_set) hv_pvg_metal_set_layer(metal, (void *)p->layer);
        atomic_store_explicit(&p->metal, metal, memory_order_release);
    }
    os_unfair_lock_unlock(&p->layer_lock);
}

static void do_channel(HvPvgLite *p, uint32_t ch) {
    uint64_t root = (uint64_t)reg(p, 0x101c) << 14, buf = (uint64_t)reg(p, 0x1030) << 14;
    if (!root || !buf || !ch) return;
    uint32_t *rec = hv_phys_ptr(p->m, root + 0x400 + 0x14 * (ch - 1), 0x14);
    if (!rec) return;
    uint32_t *table = hv_phys_ptr(p->m, (uint64_t)rec[4] << 14, 0x4000);
    if (!table) return;
    uint32_t pages = 0;
    while (pages < 0x1000 && table[pages]) pages++;
    if (!pages) return;
    if (ch >= MAX_CHANNELS || (p->draining & (1u << ch))) return; /* already being drained, further up */
    p->draining |= 1u << ch;
    uint32_t size = pages << 14, wr = __atomic_load_n(&rec[0], __ATOMIC_ACQUIRE), rd = rec[1], last = 0;
    int any = 0;
    while (rd != wr) {
        uint32_t hdr[3];
        for (int i = 0; i < 3; i++) {
            uint32_t at = (rd + 4u * i) % size;
            uint32_t *w = guest32(p, ((uint64_t)table[at >> 14] << 14) + (at & 0x3fff));
            hdr[i] = w ? *w : 0;
        }
        if (hdr[1] < 12 || hdr[1] > size) {
            fprintf(stderr, "hengevm: pvg-lite: channel %u: bad command %x length %x at %x\n", ch, hdr[0], hdr[1], rd);
            rd = wr;
            break;
        }
        if (p->log) fprintf(stderr, "hengevm: pvg-lite: ch %u op %x len %x stamp %x\n", ch, hdr[0], hdr[1], hdr[2]);
        {   /* HV_PVG_TRACE_FILE exists: the order commands reach the device in, with what a swap says */
            if (hv_pvg_trace_on()) {
                uint32_t w[12] = {0};
                ring_read(p, table, size, rd + 12, w, hdr[1] - 12 < sizeof w ? hdr[1] - 12 : sizeof w);
                fprintf(stderr, "trace: dev ch %u op %x len %u stamp %x sub %x args %x %x %x %x %x %x %x %x\n", ch, hdr[0], hdr[1], hdr[2], p->submitted[ch], w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
            }
        }
        ensure_metal(p);
        int blocked = 0;
        for (uint32_t k = 0; p->metal && k < hdr[0] >> 16 && !blocked; k++) {
            /* {channel, stamp}, as many as bits 31..16 say: this waits for that channel's
               work, such as a swap for the drawing of the frame it shows. All of it goes
               through one worker in order, so everything up to the stamp has to be handed
               over first, or the screen shows a frame half drawn. */
            uint32_t b[2] = {0, 0};
            ring_read(p, table, size, rd + 12 + 8 * k, b, 8);
            if (b[0] && b[0] < MAX_CHANNELS && b[0] != ch) {
                p->barriers++;
                if ((int32_t)(p->submitted[b[0]] - b[1]) < 0) {
                    p->barrier_drains++;
                    do_channel(p, b[0]);
                }
                if ((int32_t)(p->submitted[b[0]] - b[1]) < 0) {
                    if (++p->barrier_waits[ch] < 20000) { /* not written yet: this channel waits for a later poll */
                        p->barrier_retries++;
                        p->chan_pending |= 1u << ch;
                        blocked = 1;
                        break;
                    }
                    p->barrier_timeouts++;
                    fprintf(stderr, "hengevm: pvg-lite: channel %u gave up waiting for channel %u stamp %x (at %x)\n", ch, b[0], b[1], p->submitted[b[0]]);
                }
                p->barrier_waits[ch] = 0;
            }
        }
        if (blocked) break;
        channel_command(p, table, size, rd, hdr);
        p->submitted[ch] = hdr[2];
        if (p->metal) {
            uint32_t *copy = malloc(hdr[1]);
            ring_read(p, table, size, rd, copy, hdr[1]);
            hv_pvg_metal_submit(p->metal, p, ch, copy, hdr[1]);
        } else {
            last = hdr[2], any = 1;
        }
        rd += hdr[1];
    }
    __atomic_store_n(&rec[1], rd, __ATOMIC_RELEASE);
    p->draining &= ~(1u << ch);
    if (any) {
        uint32_t *stamp = guest32(p, buf + 4 * ch);
        if (stamp) __atomic_store_n(stamp, last, __ATOMIC_RELEASE);
        __atomic_fetch_or(&p->status, 1u << ch, __ATOMIC_ACQ_REL);
    }
}

/* The mapper's ring: surfaces coming and going. The guest waits for its interrupt. */
static void do_mapper(HvPvgLite *p) {
    if (p->tally) {
        uint64_t ring = p->io_regs[0], table = p->io_regs[0x10 / 8], size = p->io_regs[0x8 / 8], want = p->io_regs[0x18 / 8];
        for (uint64_t i = __atomic_load_n(&p->io_regs[0x20 / 8], __ATOMIC_ACQUIRE); i < want && size; i++) {
            uint32_t *e = hv_phys_ptr(p->m, ring + (i % size) * 16, 16);
            uint32_t *t = table ? hv_phys_ptr(p->m, table, 64) : NULL;
            if (!e || !t) continue;
            fprintf(stderr, "pvgmap op %u id %u table %x %x %x %x\n", e[0], e[1], t[0], t[1], t[2], t[3]);
            uint32_t seg = e[1] / 16, idx = e[1] % 16;
            uint32_t *ta = hv_phys_ptr(p->m, table + seg * 4, 4);
            uint32_t *d = ta ? hv_phys_ptr(p->m, ((uint64_t)(*ta & ~1u) << 12) + idx * 0x400ull, 0x400) : NULL;
            if (d && e[0] == 1) {
                fprintf(stderr, "pvgdesc");
                for (int k = 0; k < 64; k++) fprintf(stderr, " %08x", d[k]);
                fprintf(stderr, "\n");
            }
        }
    }
    HvPvgMetal *metal = atomic_load_explicit(&p->metal, memory_order_acquire);
    uint64_t want = p->io_regs[0x18 / 8];
    if (metal) {
        uint64_t ring = p->io_regs[0], size = p->io_regs[0x8 / 8], done = __atomic_load_n(&p->io_regs[0x20 / 8], __ATOMIC_ACQUIRE);
        uint64_t from = p->mapper_seen;
        if ((int64_t)(from - done) < 0 || (int64_t)(from - want) > 0) from = done; /* the ring was set up again */
        if (from == want && __atomic_load_n(&p->mapper_waiting, __ATOMIC_ACQUIRE)) return;
        int unmaps = 0;
        for (uint64_t i = from; i < want && size; i++) {
            uint32_t *e = hv_phys_ptr(p->m, ring + (i % size) * 16, 16);
            if (e && e[0] == 2) hv_pvg_metal_unmap(metal, e[1]), unmaps++;
        }
        p->mapper_seen = want;
        /* The guest takes an unmap's answer to mean the device is done with the surface, and may use its pages for
           anything at once (code, say). Work for it handed over before the unmap may still be queued for the GPU or
           running there, and would then draw over whatever the pages hold by then. So the answer waits until the GPU
           has finished everything handed to it before the unmap; answers after one that waits wait too, in order. */
        if (unmaps || __atomic_load_n(&p->mapper_waiting, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&p->mapper_waiting, 1, __ATOMIC_ACQ_REL);
            hv_pvg_metal_after_gpu(metal, p, want);
            return;
        }
    }
    __atomic_store_n(&p->io_regs[0x20 / 8], want, __ATOMIC_RELEASE);
    hv_gicv3_pend(p->gic, p->iosfc_irq);
}

/* The mapper's entries up to index are done (hv_pvg_metal_after_gpu, from a completion thread). */
void hv_pvg_lite_mapper_done(HvPvgLite *p, uint64_t index) {
    uint64_t now = __atomic_load_n(&p->io_regs[0x20 / 8], __ATOMIC_ACQUIRE);
    while ((int64_t)(index - now) > 0 &&
           !__atomic_compare_exchange_n(&p->io_regs[0x20 / 8], &now, index, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    }
    __atomic_fetch_sub(&p->mapper_waiting, 1, __ATOMIC_ACQ_REL);
    hv_gicv3_pend(p->gic, p->iosfc_irq);
    if (p->m->ncpus == 1) hv_machine_wake(p->m);
}

/* Device work no doorbell took care of: a channel that had to wait for another one's work. */
/* The display's refresh: event 8 while the guest asks for it in its mask (+104), and the refresh's time at +68.
   AppleParavirtDisplay's vblank query reads that time from +68 of this page (macOS 15.6.1's kernelcache: a getter
   that is ldr x8, [page, #0x68]; str x8, [x1]). Left 0, WindowServer times its frames from 0: it logs "Timer delayed
   by <uptime>s" in bursts, its display timer re-arms at once, and the Mac spends minutes at a time switching threads
   (on an iPhone, 20-48K interrupts and 40-80K process switches a second where a calm Mac has 3-7K). Without event 8
   a video wallpaper stops when nothing else draws. Sent at the mode's rate (HV_HZ). HV_PVG_VBLANK=0: neither, as before. */
/* Returns when the next refresh is due on the host's clock (mach ticks), 0 when this device has no
   refresh to keep time for. host/vm.c's thread sleeps until then: the refresh used to be a poll
   twice a period, which is 2,000 wakeups a second doing nothing on a phone. */
static uint64_t vblank(HvPvgLite *p) {
    if (!p->vblank_enabled || !p->display_pa) return 0;
    uint64_t now = mach_absolute_time();
    if (now < p->next_vblank) return p->next_vblank;
    uint8_t *d = hv_phys_ptr(p->m, p->display_pa, 0x4000);
    if (!d) return 0;
    /* Use the mode this guest sees, including the mode in a restored display page. */
    uint32_t hz = __atomic_load_n((uint32_t *)(d + 0x214), __ATOMIC_ACQUIRE) >> 16;
    /* The display is handed this poll's own time at +68, and the next refresh is due one period after it.
       8211fd2 (cherry-picked as a2d926f and 088243a) put the refreshes on an even series instead and reported the
       series' due time, which is up to a tick (about 1.3 ms) before the event that carries it; 2d3abe1 let that
       grow to a whole period. That is the commit the stutter was bisected to, and the logs agree it made things
       worse: with the old timing henge.log (build d670c4f, 2026-12-03, HV_HZ=60) has the Mac presenting 11-27
       frames a second, with the series 1.6-1.8 at 60 Hz (build 692a6de, 2026-12-05) and 14.8 at 30 Hz (build
       a4be4d1, 2026-12-05). The a4be4d1 log also clears everything downstream of the guest: 247-306 refreshes/10 s
       at 30 Hz and 1141-1246 at 120 Hz (the host sends every refresh the mode asks for), GPU frames/10s equal to
       display swaps/10s (every flip is shown), no evictions, `encoding 0.18 s` and `waiting for the GPU 0.01 s` in
       95 s -- and the Mac presents 48-271 and 72-587 swaps per 10 s, 15 and 25 a second. WindowServer times its
       frames from +68, so the refresh's time is the one thing it can act on, and it presented more when that time
       was the moment of the event rather than a due time behind it. Simple on purpose: no series is tracked. */
    p->next_vblank = now + 24000000ull / (hz ? hz : 60);
    /* The time on the guest's own clock (its virtual counter, as mach_absolute_time reads it there), at this refresh. */
    __atomic_store_n((uint64_t *)(d + 0x68), now - p->m->cntvoff, __ATOMIC_RELEASE);
    /* A live rotation's rebuilt display attributes stay up for a moment: the refresh event's
       handler destroys them, so it stays quiet until the next plug has been read. */
    if (__atomic_load_n(&p->vblank_hold_until, __ATOMIC_ACQUIRE) > now) return p->next_vblank;
    if (!(__atomic_load_n((uint32_t *)(d + 0x104), __ATOMIC_ACQUIRE) & 8)) return p->next_vblank;
    __atomic_fetch_or((uint32_t *)(d + 0x100), 8, __ATOMIC_RELEASE);
    p->vblanks++;
    hv_gicv3_pend(p->gic, p->gfx_irq);
    return p->next_vblank;
}

/* The display's refresh, on its own beat: host/vm.c's kicker thread calls this every millisecond,
   whatever the guest's CPUs are doing. It used to run only from hv_pvg_lite_poll, i.e. from CPU 0's
   tick -- which arrives when CPU 0 comes back to the dispatcher. A CPU translating through a burst of
   new code is away for milliseconds at a time, so the refreshes bunched and drifted by exactly as
   much as translation took, and WindowServer, which times its frames from the time this writes at
   +68, presented 15-25 frames a second where the mode asked for 60 or 120. The refresh is a clock,
   not device work: it belongs to the thread that is not translating. */
uint64_t hv_pvg_lite_refresh(HvPvgLite *p) { if (!p) return 0; swap_advance(p); return vblank(p); }

void hv_pvg_lite_poll(HvPvgLite *p) {
    if (!p) return;
    swap_advance(p);
    display_attributes(p); /* the driver's start clears the count: put the list back */
    uint32_t chans = p->chan_pending;
    if (chans) {
        p->chan_pending = 0;
        for (uint32_t ch = 1; ch < MAX_CHANNELS; ch++)
            if (chans & (1u << ch)) do_channel(p, ch);
        if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE)) hv_gicv3_pend(p->gic, p->gfx_irq);
    }
}

static uint64_t gfx_read(void *opaque, uint64_t off, unsigned size) {
    HvPvgLite *p = opaque;
    uint64_t v = 0;
    switch (off) {
    case 0x100c:
        do_root(p); /* the driver spins on this waiting for ring space */
        v = p->root_rp;
        break;
    case 0x1018:
        v = __atomic_exchange_n(&p->status, 0, __ATOMIC_ACQ_REL);
        break;
    case 0x122c: v = 1; break;
    case 0x1234: /* the display ports' connection types: two bits each, port 0 first
                    (see hv_pvg_lite_set_builtin_display). The old driver keeps the
                    external answer, like the page's flags above it. */
        v = builtin_display && !legacy_display(p) ? 1 : 0;
        break;
    default:
        if (off >= 0x1000 && off < 0x2000) v = p->regs[(off - 0x1000) / 4];
        break;
    }
    (void)size;
    return v;
}

static void gfx_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    if (off >= 0x1000 && off < 0x2000) p->regs[(off - 0x1000) / 4] = (uint32_t)v;
    /* Doorbells are answered here, on the CPU that rang: no waiting for CPU 0 to come by. */
    if (off == 0x1008) {
        do_root(p);
        hv_gicv3_pend(p->gic, p->gfx_irq);
    } else if (off == 0x1020 && v < MAX_CHANNELS) {
        do_channel(p, (uint32_t)v);
        if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE)) hv_gicv3_pend(p->gic, p->gfx_irq);
    } else if (p->log && off != 0x1020) {
        fprintf(stderr, "hengevm: pvg-lite: write +%llx = %llx\n", (unsigned long long)off, (unsigned long long)v);
    }
    if (off == 0x1220 && p->metal) hv_pvg_metal_cursor_moved(p->metal); /* the display's doorbell: the pointer moved */
}

static uint64_t iosfc_read(void *opaque, uint64_t off, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    if (off == 0x1028) return 1;
    if (off == 0x1020) return __atomic_load_n(&p->io_regs[0x20 / 8], __ATOMIC_ACQUIRE);
    return off >= 0x1000 && off < 0x1040 ? p->io_regs[(off - 0x1000) / 8] : 0;
}

static void iosfc_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvPvgLite *p = opaque;
    (void)size;
    if (off == 0x1020) __atomic_store_n(&p->io_regs[0x20 / 8], v, __ATOMIC_RELEASE);
    else if (off >= 0x1000 && off < 0x1040) p->io_regs[(off - 0x1000) / 8] = v;
    if (off == 0x1018) do_mapper(p);
}

HvPvgLite *hv_pvg_lite_create(HvMachine *m, HvGic *gic, uint64_t gfx_pa, uint64_t iosfc_pa, int gfx_irq, int iosfc_irq) {
    HvPvgLite *p = calloc(1, sizeof *p);
    p->layer_lock = OS_UNFAIR_LOCK_INIT;
    p->swap_lock = OS_UNFAIR_LOCK_INIT;
    atomic_init(&p->metal, NULL);
    p->m = m;
    p->gic = gic;
    p->gfx_irq = gfx_irq;
    p->iosfc_irq = iosfc_irq;
    const char *vblank = getenv("HV_PVG_VBLANK");
    p->vblank_enabled = !vblank || atoi(vblank);
    p->log = getenv("HV_PVG_LITE_LOG") != NULL;
    p->tally = getenv("HV_PVG_TALLY") != NULL;
    hv_machine_add_mmio(m, gfx_pa, 0x10000, p, gfx_read, gfx_write, "gfx");
    hv_machine_add_mmio(m, iosfc_pa, 0x10000, p, iosfc_read, iosfc_write, "iosurface");
    return p;
}

void hv_pvg_lite_destroy(HvPvgLite *p) {
    if (!p) return;
    hv_pvg_metal_destroy(atomic_exchange(&p->metal, NULL));
    if (p->layer) CFRelease(p->layer);
    free(p);
}

/* Instant resume. What the device keeps outside guest memory; its Metal side is not in it: that is made again from
   guest memory as the guest uses it, once hv_pvg_lite_quiesce has put back what only the GPU held. */
typedef struct PvgState {
    uint32_t regs[0x1000 / 4];
    uint64_t io_regs[0x40 / 8];
    uint32_t root_rp, status, chan_pending, draining, stamps_pending;
    int root_pending, iosfc_pending, old_driver;
    uint64_t display_pa, swaps;
    uint32_t submitted[MAX_CHANNELS], barrier_waits[MAX_CHANNELS];
    uint32_t task_root[512];
    uint64_t task_objects[512], task_placement[512];
} PvgState;

size_t hv_pvg_lite_state(HvPvgLite *p, void *out, size_t cap) {
    if (!out || cap < sizeof(PvgState)) return sizeof(PvgState);
    PvgState *s = out;
    memset(s, 0, sizeof *s);
    memcpy(s->regs, p->regs, sizeof s->regs);
    memcpy(s->io_regs, p->io_regs, sizeof s->io_regs);
    s->root_rp = p->root_rp, s->status = __atomic_load_n(&p->status, __ATOMIC_ACQUIRE), s->chan_pending = p->chan_pending;
    s->draining = p->draining, s->stamps_pending = p->stamps_pending;
    s->root_pending = p->root_pending, s->iosfc_pending = p->iosfc_pending, s->old_driver = p->old_driver;
    s->display_pa = p->display_pa, s->swaps = p->swaps;
    memcpy(s->submitted, p->submitted, sizeof s->submitted);
    memcpy(s->barrier_waits, p->barrier_waits, sizeof s->barrier_waits);
    memcpy(s->task_root, p->task_root, sizeof s->task_root);
    memcpy(s->task_objects, p->task_objects, sizeof s->task_objects);
    memcpy(s->task_placement, p->task_placement, sizeof s->task_placement);
    return sizeof(PvgState);
}

int hv_pvg_lite_set_state(HvPvgLite *p, const void *in, size_t len) {
    if (len != sizeof(PvgState)) return -1;
    const PvgState *s = in;
    memcpy(p->regs, s->regs, sizeof s->regs);
    memcpy(p->io_regs, s->io_regs, sizeof s->io_regs);
    /* Snapshot callers have quiesced the GPU; pending callbacks aren't saved. */
    p->mapper_seen = s->io_regs[0x20 / 8];
    __atomic_store_n(&p->mapper_waiting, 0, __ATOMIC_RELEASE);
    p->root_rp = s->root_rp, p->status = s->status, p->chan_pending = s->chan_pending;
    p->draining = s->draining, p->stamps_pending = s->stamps_pending;
    p->root_pending = s->root_pending, p->iosfc_pending = s->iosfc_pending, p->old_driver = s->old_driver;
    p->display_pa = s->display_pa, p->swaps = s->swaps;
    memcpy(p->submitted, s->submitted, sizeof s->submitted);
    memcpy(p->barrier_waits, s->barrier_waits, sizeof s->barrier_waits);
    memcpy(p->task_root, s->task_root, sizeof s->task_root);
    memcpy(p->task_objects, s->task_objects, sizeof s->task_objects);
    memcpy(p->task_placement, s->task_placement, sizeof s->task_placement);
    return 0;
}

/* CPUs stopped: the GPU's queued work done, and what only it holds copied into guest memory. */
void hv_pvg_lite_quiesce(HvPvgLite *p) {
    HvPvgMetal *metal = p ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
    if (metal) hv_pvg_metal_quiesce(metal);
}

size_t hv_pvg_lite_display_state(HvPvgLite *p, void *out, size_t cap) {
    HvPvgMetal *metal = p ? atomic_load_explicit(&p->metal, memory_order_acquire) : NULL;
    return metal ? hv_pvg_metal_display_state(metal, out, cap) : 0;
}

/* After hv_pvg_lite_set_state: the screen and the pointer as they were, before the guest draws again. */
void hv_pvg_lite_set_display_state(HvPvgLite *p, const void *in, size_t len) {
    if (!p || !len) return;
    ensure_metal(p);
    HvPvgMetal *metal = atomic_load_explicit(&p->metal, memory_order_acquire);
    if (metal) hv_pvg_metal_set_display_state(metal, in, len);
}

/* Debugging (the Mac runner's devstate): each channel's ring and stamps, to tell work never taken from work never
   finished. */
void hv_pvg_lite_debug(HvPvgLite *p, FILE *f) {
    if (!p) return;
    uint64_t root = (uint64_t)reg(p, 0x101c) << 14, buf = (uint64_t)reg(p, 0x1030) << 14;
    const uint8_t *d = p->display_pa ? hv_phys_ptr(p->m, p->display_pa, 0x4000) : NULL;
    if (d) fprintf(f, "devstate pvg display: +100 %x +104 %x +108 %x +10c %x +f98 %x +fb0 %x +fa9 %x +fbc %x +fc0 %x\n",
                   *(const uint32_t *)(d + 0x100), *(const uint32_t *)(d + 0x104), *(const uint32_t *)(d + 0x108),
                   *(const uint32_t *)(d + 0x10c), *(const uint32_t *)(d + 0xf98), *(const uint32_t *)(d + 0xfb0), d[0xfa9],
                   *(const uint32_t *)(d + 0xfbc), *(const uint32_t *)(d + 0xfc0));
    fprintf(f, "devstate pvg: vblanks %llu\n", (unsigned long long)p->vblanks);
    fprintf(f, "devstate pvg: status %x chan_pending %x draining %x stamps_pending %x root_rp %x metal %p swaps %llu\n",
            __atomic_load_n(&p->status, __ATOMIC_ACQUIRE), p->chan_pending, p->draining, p->stamps_pending, p->root_rp,
            (void *)atomic_load(&p->metal), (unsigned long long)p->swaps);
    for (uint32_t ch = 1; root && buf && ch < MAX_CHANNELS; ch++) {
        uint32_t *rec = hv_phys_ptr(p->m, root + 0x400 + 0x14 * (ch - 1), 0x14);
        uint32_t *stamp = guest32(p, buf + 4 * ch);
        if (!rec || (!rec[0] && !rec[1] && !p->submitted[ch])) continue;
        fprintf(f, "devstate pvg ch %u: write %x read %x id %x submitted %x stamp-back %x barrier_waits %u\n", ch, rec[0], rec[1],
                rec[3], p->submitted[ch], stamp ? *stamp : 0, p->barrier_waits[ch]);
    }
}

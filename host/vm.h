#ifndef HENGEVM_VM_H
#define HENGEVM_VM_H

#include <stddef.h>
#include <stdint.h>

#include "disk.h"
#include "vmapple.h"

/* The virtual Mac as a host app drives it: build it from files, run it, feed
   it input, stop it. The macOS command-line tool and the iOS app both use this;
   graphics are the host's own business (Mac: hv_pvg_attach before starting). */
typedef struct HvVmConfig {
    const char *rom;          /* AVPBooter.vmapple2.bin */
    const char *disk, *aux;   /* the root disk image and the auxiliary storage */
    uint64_t aux_offset;      /* where the aux image's data starts (16 KB) */
    uint64_t ecid, seed;      /* the machine identity the disk was installed with */
    uint64_t ram_mb;
    int ncpus;
    int log;                  /* m->log */
    int no_net, no_sound;
    int omit_sound_device;    /* leave the virtual sound card off the PCI bus */
    int installer;            /* boot the ROM in DFU mode with the USB device port (installing macOS) */
    /* What the guest says it is (NULL: the vmapple defaults). serial, model and
       soc_name go through the config region; product_name and model_id are fixed
       up in the device tree while iBoot runs, which hardcodes them (dt_fixup.c).
       model_id changes hw.model: experimental. Not applied to installer boots. */
    /* What the guest says it is (NULL: the vmapple defaults). serial, model and
       soc_name go through the config region; product_name and model_id are fixed
       up in the device tree while iBoot runs, which hardcodes them (dt_fixup.c).
       model_id changes hw.model: experimental. Not applied to installer boots. */
    const char *serial, *model, *soc_name;
    const char *product_name, *model_id;
    /* Apple Account compatibility (SoftwareIdentity, chosen at install): a
       macserial-coherent identity generated for this one Mac. The serial
       replaces the ECID's, the board serial replaces the derived one, and the
       MAC becomes the ROM's and the NIC's, spread across the boot devices.
       Saving/restoring RAM is refused for these Macs (cold boot instead). */
    const char *mlb;
    const uint8_t *mac_address;
    int legacy_identity;
    /* The rest of the identity the Mac's settings can change (NULL: the ECID's own): the board
       serial (`mlb` above, for ordinary Macs too), the model number, and the UUID as 8-4-4-4-12
       text. `serial`, `model` and `mac_address` above override the serial, the model identifier
       and the MAC. Applied to every Mac, the software identity's included. */
    const char *model_number;
    const char *identity_uuid;
    /* Omit the /product display identity (host/dt_fixup.c: the tall menu bar /
       island keys) written for a model with its own notched panel. Off by
       default, so a caller that does not set it keeps the display identity;
       the iOS app sets it from the Mac's own switch (Machines.swift). */
    int omit_display_identity;
    /* The display's corner radius in points: the device's own screen corner, which the
       guest's /chosen/display-corner-radius takes (host/dt_fixup.c). 0: square corners,
       as Apple's own trees say. The iOS app sets it from the device's screen. */
    uint32_t display_corner;
    /* JIT memory the host already has (iOS: granted by a debugger), or NULL to map it here. */
    void *jit_rx, *jit_rw;
    size_t jit_bytes;         /* 0: 768 MB */
} HvVmConfig;

/* Returns 0, or -1 with a reason in err. */
int hv_vm_create(const HvVmConfig *cfg, char *err, size_t errlen);
/* After CPUs stop, detach backends and release the old machine. Borrowed iOS
   JIT memory stays owned by the app and can be attached to the next machine. */
void hv_vm_destroy(void);
HvMachine *hv_vm_machine(void);
HvVmapple *hv_vm_board(void);
HvCpu *hv_vm_cpu(int index);
extern void (*hv_prof_register)(void); /* debugging: each thread that will run guest code calls this */
/* Frames go to this CAMetalLayer, drawn by the GPU, instead of hv_vm_boot_display. */
void hv_vm_set_display_layer(void *layer);
/* The host's screen turned 90 degrees: the display's offered modes and physical size swap
   width and height. set_display_swap updates a running guest live; desired only records it
   for the next page the guest's display driver writes; apply re-syncs the page with it. */
void hv_vm_set_display_swap(int swapped);
void hv_vm_set_display_swap_desired(int swapped);
void hv_vm_apply_display_swap(void);
uint64_t hv_vm_gpu_frames(void);
/* The guest's swaps and the display mode's refreshes so far: drawn, against what the screen could show. */
uint64_t hv_vm_display_swaps(void);
uint64_t hv_vm_display_refreshes(void);
int hv_vm_ncpus(void);
/* Once per boot, when the app judges the guest isn't starting: print what each CPU is
   doing -- PC, EL, DAIF, the monitored exclusive address and the word there, and the
   last blocks the dispatcher entered -- so a stalled boot names its lock or loop. */
void hv_vm_note_stall(void);

/* The boot framebuffer iBoot hands the kernel (XNU's boot_args video info):
   the Apple logo and progress bar while booting or installing, before a GPU
   driver takes the display. Host pointer to the pixels (32-bit BGRA), or NULL
   until the kernel has its boot_args. */
typedef struct HvBootDisplay {
    const uint8_t *pixels;
    uint32_t width, height, stride;
} HvBootDisplay;
int hv_vm_boot_display(HvBootDisplay *d);

/* Extra device work on CPU 0 each tick (Mac graphics). Set before hv_vm_start. */
void hv_vm_set_poll(void (*poll)(void));

/* Runs CPU 0 on a new thread (unless the caller runs it: cpu0 = 0), the other
   CPUs and the 1 ms kicker. on_exit is called on CPU 0's thread when the
   machine stops (powered off, a fatal error, or hv_vm_stop), after the disks
   are flushed; reason is an HV_EXIT_* value. */
/* Returns -1 if a thread could not start; already-started workers are joined. */
int hv_vm_start(int cpu0, void (*on_exit)(int reason));
/* Call on a thread before it runs guest code (hv_vm_start's threads do): see vm.c. */
void hv_vm_prepare_cpu_thread(void);
/* That, and the scheduling class the guest's CPU threads run at: cpu_index picks the class
   (a vCPU beyond the host's performance cores is parked on efficiency cores). */
void hv_vm_cpu_qos(int cpu_index);
/* Run CPU 0 on the calling thread (what hv_vm_start does on its own thread); returns its exit reason. */
int hv_vm_run_cpu0(void);
/* Stop at the next block; the CPUs' threads end. */
void hv_vm_stop(void);
/* Instant resume (see snapshot.h). hv_vm_pause stops every CPU at a block boundary and quiets the devices (disk
   requests finished, the GPU's own memory copied back into the guest's, sound stopped), keeping the machine whole:
   0, or -1 if it stopped for good instead (shut down, or a CPU stopped it at the same moment). A machine whose CPU 0
   the caller runs (hv_vm_start(0, ...)) calls hv_vm_finish_pause on that thread once hv_vm_run_cpu0 returns with
   halted HV_HALT_SAVE. hv_vm_continue runs it on from where it stopped. */
int hv_vm_pause(void);
int hv_vm_finish_pause(void);
int hv_vm_paused(void);
int hv_vm_continue(void);
int hv_vm_pause_clean(void); /* paused with no disk request in flight: it can be saved */
uint64_t hv_vm_paused_counter(void); /* the guest's virtual counter when it paused */
/* The counter to go on from after a pause or a restore made at wall_ns (CLOCK_REALTIME): see vm.c. */
uint64_t hv_vm_resume_counter(uint64_t counter, int64_t wall_ns);
int64_t hv_vm_paused_wall_ns(void);
/* After a resume (or a long pause): the network link down for 2 s, 1.5 s from now. */
void hv_vm_link_flap(void);
void hv_vm_flush_disks(void);
/* Write the persistent translation cache (HV_TRANS_CACHE...) out now. Called by a timer while the Mac
   runs and by the app on its way to the background: a Mac that is killed never reaches hv_vm_destroy,
   and this is what keeps a boot's translation for the next one. Cheap when the cache is off. */
void hv_vm_trans_cache_save(void);
/* The disk and auxiliary storage files as they are now (inode, size, last change): a saved machine resumes only onto these. */
int hv_vm_disk_identity(char *out, size_t n);
/* This Mac carries an opted-in software identity (Apple Account compatibility): saving/restoring
   RAM is refused for it, since the guest must not outlive its process. */
int hv_vm_legacy_identity(void);
const char *hv_vm_reason_name(int reason);

/* Input from the host UI, any thread. Keys are Linux input codes (KEY_A = 30). */
void hv_vm_key(uint16_t code, int down);
void hv_vm_key_hid(uint8_t usage, int down); /* HID keyboard usage, which is what iOS reports for a hardware keyboard */
/* Keyboard reports the guest's HID driver has not fetched yet. */
int hv_vm_key_pending(void);
void hv_vm_mouse_move(int dx, int dy);
void hv_vm_mouse_button(int button, int down); /* 0 left, 1 right, 2 middle */
void hv_vm_mouse_wheel(int dy);
void hv_vm_mouse_hwheel(int dx);
void hv_vm_scroll_step(int dx, int dy);
/* Press the Mac's virtual power button (PL061 pins 3 and 6, the two lines the trees name):
   macOS's own shutdown, the way a short press on a real Mac asks for it. The press is held until
   the guest reads the line, or 3 s. A short press only asks -- at the desktop macOS puts up its
   "Are you sure?" dialog -- so the engine then answers that dialog with Return itself (Henge
   already asked the user once), a few times over the first seconds while it comes up. 0 if it
   was pressed, -1 when no Mac is running. */
int hv_vm_power_button(void);
/* The Magic Trackpad 2 on the USB bus: a finger on it. phase: 0 down, 1 move, 2 up; id a
   stable 1..15 per touch; x, y in sensor units (HV_TP_SENSOR_* in devices/xhci.h).
   ts_ms is the touch sample's own clock in ms (see hv_xhci_touch). */
#ifndef HV_POINTER_TRACKPAD
#define HV_POINTER_TRACKPAD 0
#endif
#ifndef HV_POINTER_TOUCHSCREEN
#define HV_POINTER_TOUCHSCREEN 1
#endif
/* The Mac's pointer's source: 1 a finger touched the touch screen, 0 an external mouse was
   used. With Details › Pointer's "Hide cursor" on, the pointer hides on a touch and comes
   back on mouse use (devices/pvg_metal.m). */
void hv_vm_cursor_source(int touch);
void hv_vm_cursor_refresh(void);
/* What the Mac sees as its pointer on the USB bus: a Magic Trackpad 2 or a touch screen. */
void hv_vm_set_pointer_mode(int mode);
int hv_vm_pointer_mode(void);
void hv_vm_touch(int id, int phase, int x, int y, uint32_t ts_ms);
void hv_vm_touch_frame(uint32_t ts_ms); /* commit one frame with every finger that moved */
void hv_vm_scroll_pair(int id, int phase, int left, int right, int y, uint32_t ts_ms);

void hv_vm_touch_button(int down); /* the pad's full press (a click) */
/* The absolute pointer on the USB bus: put the guest's pointer at x, y, each 0..1 across its screen. */
void hv_vm_pointer_at(double x, double y);
/* For the log: the relative mouse's events queued, delivered to the guest, dropped, still waiting, and the event
   buffers the guest has posted (hv_virtio_input_counts). */
void hv_vm_mouse_counts(uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting, uint32_t *buffers);
/* Where the guest has its pointer, in display pixels. 0, or -1 before it has one. */
int hv_vm_pointer(int *x, int *y);
/* A small picture of the display, BGRA, width * height * 4 bytes. 0, or -1 before anything shows. */
int hv_vm_snapshot(uint8_t *bgra, int width, int height);
/* A close-up of part of the display: the rectangle x, y, width, height, each a share of
   the screen (0..1), drawn into a width x height BGRA picture. with_cursor 0 leaves the
   pointer out of the picture. 0, or -1 before anything shows. */
int hv_vm_snapshot_region(uint8_t *bgra, int width, int height, double x, double y, double width_share, double height_share, int with_cursor);

#endif

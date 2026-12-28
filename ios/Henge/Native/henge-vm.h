/* The engine (HengeVM, ../host/vm.h) as the Swift side sees it. */
#ifndef HENGE_VM_H
#define HENGE_VM_H

#include <stddef.h>
#include <stdint.h>

/* Builds the machine from imported files, on the JIT region the app holds
   (henge_ios_jit_prewarm), and starts it. 0, or -1 with a reason in err. */
int henge_vm_boot(const char *rom, const char *disk, const char *aux, uint64_t ecid, uint64_t seed, uint64_t ram_mb,
                  int cpus, char *err, size_t errlen);
/* Apple Account compatibility this session: 0 off or no Mac, 1 on and waiting for the
   guest's handler, 2 the handler is in use. A paused Mac keeps its state. */
int henge_vm_software_identity_status(void);
/* Installs macOS from an IPSW onto a new machine (blank disk and auxiliary
   storage): boots the ROM in DFU mode and runs the restore over its USB port,
   as Virtualization.framework's installer does. workdir is scratch space.
   0, or -1 with a reason in err; progress below. */
int henge_vm_install(const char *rom, const char *disk, const char *aux, uint64_t ecid, const char *ipsw,
                     const char *workdir, uint64_t ram_mb, int cpus, char *err, size_t errlen);
/* The restore's step (0 detect, 1 prepare, 2 system image, 3 verify, 4 firmware,
   6 FUD, 7 personalized images; 100 done, 101 failed) and how far it is (0..1). */
int henge_install_step(void);
double henge_install_progress(void);
/* Writes a blank auxiliary storage file (what VZMacAuxiliaryStorage makes). 0 or -1. */
int henge_make_aux(const char *path);

/* Instant resume (../host/snapshot.h). henge_vm_suspend stops a running Mac where it is and writes it to path; it
   stays paused (state 4) until henge_vm_continue runs it on, or henge_vm_stop ends it. 0 if saved; -1 with a
   reason if not (the Mac then still runs, unless it stopped by itself meanwhile). henge_vm_resume is henge_vm_boot
   from a saved Mac: the same settings, and the disk exactly as it was saved, or it fails and nothing runs. ident is
   what the file is valid for (the app's build, the Mac, its disk). henge_vm_saved_ok: 0 if path is a whole saved
   Mac for ident, and its size and save time. */
int henge_vm_suspend(const char *path, const char *ident, char *err, size_t errlen);
/* The two halves of henge_vm_suspend. Pausing needs the GPU (what only it holds goes back into the Mac's memory), which
   iOS refuses an app in the background: pause when Henge stops being active, save once it is in the background. */
int henge_vm_pause(char *err, size_t errlen);
int henge_vm_save(const char *path, const char *ident, char *err, size_t errlen);
int henge_vm_continue(void);
int henge_vm_resume(const char *rom, const char *disk, const char *aux, uint64_t ecid, uint64_t seed, uint64_t ram_mb,
                    int cpus, const char *path, const char *ident, char *err, size_t errlen);
int henge_vm_saved_ok(const char *path, const char *ident, uint64_t *bytes, int64_t *saved_at);
/* Writes the persistent translation cache out now (host/vm.h hv_vm_trans_cache_save). The app calls it
   on its way to the background: iOS can kill a backgrounded Henge, and a boot's translation is worth
   keeping for the next one. Returns at once when the cache is off (no HV_TRANS_CACHE). */
void henge_vm_trans_cache_save(void);

/* 0 not started, 1 running, 2 stopped, 3 starting/stopping, 4 paused (saved, or being saved).
   Normal guests are fully released before state 2; installer sessions retain
   their restore stack and can_start stays false. */
int henge_vm_state(void);
/* A new generation starts with each successful boot, even in the same view. */
uint64_t henge_vm_generation(void);
int henge_vm_can_start(void);
/* Human-readable terminal reason, once state is 2. */
const char *henge_vm_exit_reason(void);
/* Terminal outcome after state == 2. Generic HALT alone does not prove a
   guest shutdown (it also covers reset, host stop and guest panic). */
enum HengeVmOutcome {
    HENGE_VM_OUTCOME_ERROR, HENGE_VM_OUTCOME_SHUTDOWN, HENGE_VM_OUTCOME_RESTART,
    HENGE_VM_OUTCOME_HOST_STOP, HENGE_VM_OUTCOME_PANIC
};
int henge_vm_exit_outcome(void);
void henge_vm_stop(void);
/* Asks macOS to shut down with its virtual power button (PL061 pin 3): the guest closes its apps
   and flushes its disks, so the next start is clean. 0 if the press was made, -1 if no Mac runs. */
int henge_vm_power_button(void);
/* Testing: sets a translation knob (core/machine.h) in the running machine; nonzero if it exists. */
int henge_vm_knob(const char *name, int value);
/* The memory balloon (only with HV_BALLOON set before boot): asks the guest to hand over target_mb (when >= 0)
   and returns how many MB it has handed over, or -1 without a balloon. */
long henge_vm_balloon(long target_mb);

/* Progress, for the session screen. */
uint64_t henge_vm_blocks(void);            /* blocks the CPUs entered */
uint64_t henge_vm_net_frames(int sent);    /* Ethernet frames out (sent = 1) and in */
/* The Mac's DHCPv4 exchange (UDP 68 -> 67 out, 67 -> 68 in) and the receive buffers it dropped: what
   a Mac with no network says about where its lease went. */
void henge_vm_dhcp(uint64_t *sent, uint64_t *received, uint64_t *dropped);
void henge_vm_net_bytes(uint64_t *sent, uint64_t *received); /* byte counts for the running Mac */
/* Sends the Mac left the checksum of to Henge, those of many TCP segments it passed on whole, and the receive
   buffers the Mac got frames in (several consecutive TCP segments can share one). */
void henge_vm_net_offload(uint64_t *checksummed, uint64_t *joined, uint64_t *receive_buffers);
void henge_vm_efficiency(uint64_t *slow_ms, uint64_t *input_ms, uint64_t *load_ms, uint64_t *pointer_ms, uint64_t *switches);
uint64_t henge_vm_dns(int which);          /* guest DNS queries answered through iOS's resolver (0), handed to libslirp (1), unanswered in time (2) */
int henge_vm_cpus_on(void);                /* CPUs the guest has started */
/* Once per boot, when the app judges the guest isn't starting: the engine prints each
   CPU's PC, state, monitored exclusive word and recent blocks to the log. */
void henge_vm_note_stall(void);
int henge_vm_guest_el0(void);              /* any CPU running user code right now */
/* How many times the guest's console locked — the login screen, macOS says so on the
   serial console (vmapple.c). The session's biometric unlock watches it. */
unsigned henge_vm_lock_events(void);
/* 1 since this Mac's boot, the guest's login screen has been seen: the login-window
   SecurityAgent (the password field's process) was named by a process sample or found on
   the guest's process list. The biometric unlock's trigger. */
int henge_vm_login_screen_seen(void);
/* 1 once the login screen is over: after the latch, three of the engine's process-list
   walks in a row entered the list and found no SecurityAgent -- the Mac is logged in.
   The typing loupe's last look at the password box, and the session's sign the login
   screen is no longer there. */
int henge_vm_login_screen_gone(void);
/* A console lock event: the login screen may be up again. The gone latch clears, so the
   engine's walk looks for SecurityAgent again. */
void henge_vm_login_reset(void);

/* Input: Linux key codes, relative pointer, buttons 0 left 1 right 2 middle. */
/* The shared folder and clipboard (host/share.c). henge_vm_share goes before henge_vm_boot; agent and audio_tool may be NULL.
   henge_share_take_clipboard returns what the guest copied, once: a malloc'd string, or NULL. */
void henge_vm_share(const char *folder, const char *socket_path, const char *agent, const char *audio_tool);
void henge_share_set_clipboard(const char *text);
char *henge_share_take_clipboard(void);
long henge_share_agent_seen(void);
/* The guest helper's interface version (host/share.h): 5 asks only the second DFR generation,
   4 leaves the DFR simulator alone on macOS 26 and later (the USB panel is the display there),
   3 starts the Touch Bar server, 2 streams the Mac's Touch Bar and sends the lines it logs to
   Henge, 1 streams the bar only; 0 is a helper from before that header. Below
   Sharing.touchBarHelperVersion, Guest Tools needs the set up command run again. */
int henge_share_agent_version(void);
/* The status a helper's menu shows (JSON), the clipboard as typed items (host/share.h), and what it asked for
   (HV_SHARE_PAUSE = 1). */
void henge_share_set_status(const char *json);
unsigned henge_share_take_requests(void);
/* The keyboard layout the guest helper reports (host/share.h): the Mac's current input
   source id, matched by the host to a layout for Automatic (Settings › Keyboard). */
char *henge_share_take_keyboard_layout(void);
/* Whether a text field in the Mac has the text (host/share.h): 1, 0, or -1 if no new report. */
int henge_share_take_keyboard_focus(void);
/* The Mac's own Touch Bar (host/share.h; Settings › Keyboard): the switch, a touch the device
   made (0 down, 1 drag, 2 up; x and y across the strip 0..1), and the newest frame — a malloc'd
   image the caller frees, or NULL if none is new. fmt: 0 the helper's JPEG, 1 the emulated
   panel's BGR888 rows (w * 3 bytes each, top down). */
void henge_share_set_touchbar(int on);
void henge_share_touchbar_touch(int phase, double x, double y);
void *henge_share_take_touchbar_frame(size_t *n, int *w, int *h, int *fmt);
/* Told when a new Touch Bar frame is stored (host/share.h): the app takes it then, so the
   bar moves with the guest instead of a poll behind it. fn runs on the store's own queue. */
void henge_share_touchbar_frame_sink(void (*fn)(void *ctx), void *ctx);
/* The Mac's helper has answered the touch bar ask since it was turned on. */
int henge_share_touchbar_ready(void);
void henge_share_set_clipboard_items(const void *items, size_t n);
void *henge_share_take_clipboard_items(size_t *n);
int henge_vm_cpu_class(void); /* 0 fast, 1 efficiency cores, 2 pointer class, -1 off */

/* Bonjour / mDNS between the Mac and this device's local network (host/net_slirp.c): the guest's
   packets go out through the handler, one from the network goes in through inject. */
typedef void (*henge_mdns_tx_cb)(const uint8_t *payload, uint32_t len);
void henge_vm_set_mdns_handler(henge_mdns_tx_cb cb);
void henge_vm_inject_mdns_ipv4(const uint8_t *payload, uint32_t len, uint32_t src_ip_be, uint16_t src_port);

/* The size macOS is told its screen is. Before henge_vm_boot. */
void henge_vm_set_display(uint32_t width, uint32_t height);
void henge_vm_display_size(uint32_t *width, uint32_t *height);
/* The host's screen is on its side: the guest display's offered modes and physical size
   swap width and height, live while a Mac runs (or recorded for the next boot/resume).
   The host only turns its device-shaped screen; a fixed 16:9 one keeps its shape. */
void henge_vm_set_display_swap(int swapped);
/* Attach the virtual sound card on the next boot or resume. Enabled by default. */
void henge_vm_set_sound_device(int enabled);
/* What the guest's About This Mac says, for the next boot (NULL leaves the vmapple
   identity): the chip's name, the product name, and — experimental — the model
   identifier (hw.model). The chip goes through the config region; the other two
   are fixed up in the guest's device tree while iBoot runs (host/dt_fixup.c). */
void henge_vm_set_identity(const char *soc_name, const char *product_name, const char *model_id);
/* Everything the Mac's settings can change about its identity, for the next boot or resume (NULL
   each leaves what its machine identifier makes): the serial (the config region), the board serial,
   the model number, the UUID (8-4-4-4-12 text), the MAC (xx:xx:xx:xx:xx:xx), the model identifier
   and the product name that goes with it (the device tree host/dt_fixup.c rewrites). About This
   Mac's title is the product name, so a chosen model has to bring it as well as the identifier.
   macOS keeps the identity it was installed with, so these are chosen before the first start. */
void henge_vm_set_machine_identity(const char *serial, const char *mlb, const char *model_number,
                                   const char *uuid, const char *mac, const char *model,
                                   const char *product_name);
/* The identity a Mac's settings show: the values its guest reports at the next boot, the changes
   above over the identity its machine identifier makes (the software identity's when one is stored:
   its serial, board serial and MAC, and Macmini8,1). Each NUL-terminated into the buffer named;
   sizes as the engine's own slots: serial 13, board serial 18, model number 12, UUID 37, MAC 18.
   Nothing is stored: what the Mac's settings show beside the changes. */
void henge_vm_machine_identity(uint64_t ecid, const char *software_serial, const char *software_mlb,
                               const char *software_mac, const char *model, char *serial, char *mlb,
                               char *model_number, char *uuid, char *mac);
/* The identity a fresh machine identifier `seed` makes, given the model the Mac reports (its
   profile's model number and the rest): for "Generate New Serials". Same sizes as above. */
void henge_vm_generated_identity(uint64_t seed, const char *model, char *serial, char *mlb,
                                 char *model_number, char *uuid, char *mac);
/* The display identity switch for the next boot or resume (the Mac's own setting): on writes
   /product's display keys (the tall menu bar / island flags) where the tree carries the slots;
   off writes none of them. Resolution, the selected mode and the display page are untouched. */
void henge_vm_set_display_identity(int enabled);
/* The display's own corner radius in points for the next boot or resume: the device's screen
   corner, which the guest's display corners take (host/dt_fixup.c writes it where every Mac
   tree's /chosen carries display-corner-radius, and the iPhone-shaped /product key). 0 leaves
   them square, as Apple's own trees are. Call before boot or resume. */
void henge_vm_set_display_corner(uint32_t radius);
/* The panel's physical size; 0, 0 for the default (a ~122 ppi, 1x screen). Before boot. */
void henge_vm_set_display_mm(uint32_t width_mm, uint32_t height_mm);
void henge_vm_key(uint16_t code, int down);
void henge_vm_key_hid(uint8_t usage, int down); /* a hardware keyboard: iOS gives each key's HID usage */
/* A key queued only while the Mac runs: 1 if taken, 0 when it is paused or not running, so the
   caller can wait and send it again instead of losing it. */
int henge_vm_key_precise(uint16_t code, int down);
/* Keyboard reports the guest's HID driver has not fetched yet. */
int henge_vm_key_pending(void);
void henge_vm_mouse_move(int dx, int dy);
void henge_vm_mouse_button(int button, int down);
/* Wheel units: dy > 0 up, dx > 0 right. */
void henge_vm_mouse_scroll(int dx, int dy);
void henge_vm_scroll_step(int dx, int dy);
/* The Magic Trackpad 2 the Mac sees on its USB bus: a finger on it. phase: 0 down, 1 move, 2 up;
   finger a stable 1..15 per touch; x, y sensor units 0..8134, 0..5206. ts_ms is the touch
   sample's own clock in ms, so the guest computes finger speed from real sample timing. */
#ifndef HV_POINTER_TRACKPAD
#define HV_POINTER_TRACKPAD 0
#endif
#ifndef HV_POINTER_TOUCHSCREEN
#define HV_POINTER_TOUCHSCREEN 1
#endif
void henge_vm_set_pointer_mode(int mode);
int henge_vm_pointer_mode(void);
void henge_vm_touch(int finger, int phase, int x, int y, uint32_t ts_ms);
void henge_vm_touch_frame(uint32_t ts_ms); /* commit one frame with every finger that moved */
void henge_vm_scroll_pair(int id, int phase, int left, int right, int y, uint32_t ts_ms);

void henge_vm_touch_button(int down); /* the pad's full press (a click) */
/* The Mac's pointer's source for Details › Pointer's "Hide cursor": 1 a finger touched the
   screen, 0 an external mouse was used. Refreshes when the setting itself changes. */
void henge_vm_cursor_source(int touch);
void henge_vm_cursor_refresh(void);
/* Put the Mac's pointer at x, y, each 0..1 across its screen: for an iPad pointer iPadOS won't lock. */
void henge_vm_pointer_at(double x, double y);
/* The Mac's relative mouse, for the log: events queued, delivered, dropped, still waiting, and event buffers the
   guest has posted. All zero when no Mac runs. */
void henge_vm_mouse_counts(uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting, uint32_t *buffers);
/* Where the guest has its pointer, in display pixels. 0, or -1 before it has one. */
int henge_vm_pointer(int *x, int *y);
/* A small picture of the display, BGRA, width * height * 4 bytes. 0, or -1 before anything shows. */
int henge_vm_snapshot(uint8_t *bgra, int width, int height);
/* A close-up of part of the display: the rectangle x, y, width, height, each a share of
   the screen (0..1), drawn into a width x height BGRA picture. with_cursor 0 leaves the
   pointer out of the picture. 0, or -1 before anything shows. */
int henge_vm_snapshot_region(uint8_t *bgra, int width, int height, double x, double y, double width_share, double height_share, int with_cursor);

/* The boot framebuffer (Apple logo and progress bar), 32-bit BGRA, or -1 if
   the kernel has not got that far. A successful call returns an owned copy;
   release it with henge_vm_free_display after use. */
/// Where the Mac's GPU frames go: a CAMetalLayer. Keep it alive while the machine runs.
void henge_vm_set_display_layer(void *layer);
/// How many frames have gone to it.
uint64_t henge_vm_gpu_frames(void);
/// The guest's swaps and the display mode's refreshes so far (perf line: drawn, against shown).
uint64_t henge_vm_display_swaps(void);
uint64_t henge_vm_display_refreshes(void);
int henge_vm_boot_display(const uint8_t **pixels, int *width, int *height, int *stride);
void henge_vm_free_display(const uint8_t *pixels);

/* The largest single mapping the address space takes right now, in MB (the
   increased virtual addressing entitlement raises it). */
uint64_t henge_largest_reservation_gb(void); /* measuring: the biggest PROT_NONE reservation, in GB */
uint64_t henge_largest_mapping_mb(void);
/* Bytes this process may still allocate before jetsam (os_proc_available_memory). */
size_t henge_available_memory(void);

#endif

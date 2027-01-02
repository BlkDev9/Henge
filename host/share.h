#ifndef HENGEVM_SHARE_H
#define HENGEVM_SHARE_H

#include <stddef.h>

/* What the Mac and the device share: a folder and the clipboard (see share.c). The guest reaches this
   at HV_SHARE_ADDR, port 80, which the network hands to the Unix socket. Returns 0, or -1 if the socket
   can't be made. agent and audio_tool are optional paths to the bundled guest helper and audio script. */
#define HV_SHARE_ADDR "10.0.2.4"
int hv_share_start(const char *folder, const char *socket_path, const char *agent, const char *audio_tool);

/* A clipboard travels as a list of items: each a type name ("text" UTF-8, "rtf", "png", "url"), a NUL, its length in
   decimal, a NUL, then that many bytes. */
#define HV_CLIP_ITEMS "application/x-henge-clipboard"
int hv_clip_valid(const void *items, size_t n); /* well formed, with at least one item */
int hv_clip_find(const void *items, size_t n, const char *type, const char **data, size_t *len);
char *hv_clip_add(char *items, size_t *n, const char *type, const void *data, size_t len); /* realloc'd list */

/* The device's clipboard, for the guest to pick up: items, or just text. */
void hv_share_set_clipboard_items(const void *items, size_t n);
void hv_share_set_clipboard(const char *text);
/* What the guest last copied, once (malloc'd), or NULL if nothing is new: its items, or just its text. */
void *hv_share_take_clipboard_items(size_t *n);
char *hv_share_take_clipboard(void);
/* Seconds since the helper in macOS was last heard from, or -1. */
long hv_share_agent_seen(void);
/* The helper's interface version, as its X-Henge-Agent header reports it: 5 asks only the second
   generation of the Touch Bar simulator, woken first, and never the first generation's stream;
   4 leaves the DFR simulator alone on macOS 26 and later (the panel is the display, the simulator
   calls can wedge the Touch Bar server), 3 starts the Touch Bar server, 2 streams the Mac's Touch
   Bar and sends its log lines to Henge, 1 streams the bar only; 0 is a helper from before that
   header (Guest Tools out of date). */
int hv_share_agent_version(void);

/* The device's status for the helper's menu: a JSON object, sent to it when it changes. */
void hv_share_set_status(const char *json);
/* What the helper asked for since the last call (bits), once: pause the Mac; show or hide Henge's controls on the
   device; hide them by themselves whenever the helper runs, or not. */
#define HV_SHARE_PAUSE 1u
#define HV_SHARE_SHOW_CONTROLS 2u
#define HV_SHARE_HIDE_CONTROLS 4u
#define HV_SHARE_AUTOHIDE_ON 8u
#define HV_SHARE_AUTOHIDE_OFF 16u
unsigned hv_share_take_requests(void);

/* The keyboard layout the guest helper reports (host/share.c): the Mac's current input
   source id ("com.apple.keylayout.US", "com.apple.keylayout.German", …), reported at
   startup and whenever the source changes. The host matches it to a layout (Automatic in
   Settings › Keyboard), and translates what it types through that layout so the guest —
   reading the HID codes through the same source — produces the character meant. */
void hv_share_set_keyboard_layout(const char *source_id); /* stored; latest wins */
char *hv_share_take_keyboard_layout(void); /* malloc'd, or NULL if none is new: the source id, once */

/* Whether a text field in the Mac has the text, as Henge's input method in the guest reports it
   (/.henge/focus): 1 while one has it, 0 when it lets go. The device opens its on-screen keyboard
   on the first and hides it on the second. */
void hv_share_set_keyboard_focus(int focused); /* stored; latest wins */
int hv_share_take_keyboard_focus(void); /* 1, 0, or -1 if none is new: the report, once */

/* The Mac's own Touch Bar (Settings › Keyboard, off by default): while the device asks for it,
   the guest helper turns on macOS's built-in Touch Bar simulator, sends the strip's frames here
   and posts the device's touches back into the Mac. The device's side: the switch, the newest
   frame (once, as sent) and a touch (0 down, 1 drag, 2 up; x and y across the strip 0..1). */
void hv_share_set_touchbar(int on);
int hv_share_touchbar_on(void);
/* The Mac's helper has answered the touch bar ask at least once this boot: the guest has the
   Touch Bar simulator running, so the strip will come when the guest's Touch Bar is drawn. */
int hv_share_touchbar_ready(void);
void hv_share_touchbar_touch(int phase, double x, double y);
/* The newest frame, once (malloc'd), or NULL if none is new. fmt: 0 the helper's JPEG,
   1 the emulated panel's BGR888 rows, w * 3 bytes each, top down. */
void *hv_share_take_touchbar_frame(size_t *n, int *w, int *h, int *fmt);
/* The emulated panel's finished strip: the guest's own TouchBarServer drew it into Henge's
   panel device (host/vm.c forwards). Latest wins; only while the device asks for the strip. */
void hv_share_touchbar_panel_frame(int w, int h, const void *bgr, unsigned long n);
/* Told when a new Touch Bar frame is stored (panel or helper's JPEG): the app takes the frame
   then, instead of learning of it at its next poll -- the difference between the bar moving
   with the guest and a bar that lags a poll behind everything. Fired from the store's own
   queue, without the lock, so fn must not take it. */
void hv_share_touchbar_frame_sink(void (*fn)(void *ctx), void *ctx);
/* Where the device's strip touches should go besides the helper's poll: the host registers
   a sink to feed the panel's HID digitizer. Called under the store's lock, so fn must not
   take it again. */
void hv_share_touchbar_touch_sink(void (*fn)(void *ctx, int phase, double x, double y), void *ctx);

#endif

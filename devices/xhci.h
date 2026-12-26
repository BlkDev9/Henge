#ifndef HENGEVM_XHCI_H
#define HENGEVM_XHCI_H

#include <pthread.h>

#include "pcie.h"

/* An xHCI USB host controller (xHCI 1.0, one interrupter, 32-byte contexts,
   INTx) with five USB devices: a boot keyboard on port 1, a Magic
   Trackpad 2 on port 2 and an absolute pointer on port 3: what
   Virtualization.framework gives a macOS guest as its "Virtual USB Keyboard",
   plus Apple's multitouch pad, so the guest's own gesture engine sees a real
   trackpad, plus a tablet that puts the pointer where the host's pointer is
   when the host can't lock it. Port 4 is a deferred touchscreen; port 5 is the
   emulated Touch Bar panel. Changes come from the host UI on any thread
   (hv_xhci_key, hv_xhci_touch, hv_xhci_pointer, hv_xhci_touchscreen_report);
   the CPU thread delivers them (hv_xhci_poll). */
#define HV_XHCI_SLOTS 8
#define HV_XHCI_PORTS 5
#define HV_XHCI_DEVICES 5
#define HV_XHCI_INTRS 4
#define HV_XHCI_EPS 32 /* device context index 1..31 */
#define HV_XHCI_REPORTS 256

/* The Magic Trackpad 2's sensor, in its own units (a ~160 x 115 mm pad).
   hv_xhci_touch takes coordinates in these ranges. */
#define HV_TP_SENSOR_X 8134
#define HV_TP_SENSOR_Y 5206
/* USB touchscreen on port 4, after the keyboard, trackpad and pointer. The
   sharing helper binds its display identity before attachment;
   HV_USB_TOUCHSCREEN=0 disables this optional device. */
#define HV_TS_FINGERS 5
#define HV_TS_REPORT_LEN 32
#define HV_TS_REPORTS 64
#define HV_TP_FINGERS 10
#define HV_TP_REPORTS 64
#define HV_TP_REPORT_LEN (12 + 9 * HV_TP_FINGERS) /* report ID 2: 12-byte prefix, N x 9-byte fingers */
/* Port 2 can also be a precision-touch screen (Mac's Pointer = Touch screen): a standard
   HID digitizer with ten contacts, X and Y in 0..32767, plus an absolute-mouse face. */
#define HV_PT_CONTACTS 10
#define HV_PT_UNITS 32767
#define HV_PT_REPORT_LEN (4 + 6 * HV_PT_CONTACTS) /* report ID 0x0d */
/* Port 5: the emulated Touch Bar panel. Interface 1 is the DFR display: the
   packet protocol DFRDisplay.framework speaks to the real iBridge panel
   (docs/touchbar-dfr.md). The strip's size is the real panel's. */
#define HV_TB_W 2170
#define HV_TB_H 60
#define HV_TB_FB_BYTES (HV_TB_W * HV_TB_H * 3)          /* BGR888 rows */
#define HV_TB_PKT_MAX (HV_TB_FB_BYTES + 65536)          /* one fb request fits */
#define HV_TB_IN_PKTS 32                                /* bulk-in replies waiting */
#define HV_TB_IN_PKT_MAX 256                            /* GINF reply 65, UDCL 40 */
#define HV_TB_TOUCHES 16                                /* HID touch reports waiting */
/* What the guest sees on port 2's pointer device. */
enum { HV_XHCI_POINTER_TRACKPAD = 0, HV_XHCI_POINTER_TOUCHSCREEN = 1 };

typedef struct HvXhciRing {
    uint64_t dequeue; /* guest PA of the next TRB */
    int ccs;          /* consumer cycle state */
} HvXhciRing;

/* --stats diagnostics: what the guest's driver is doing when it spins on the registers (the
   2026-12-26 log had 1-2M MMIO accesses/s at the xHCI BAR, so the next log can tell a reset loop
   from a command/port poll without another build). */
typedef struct HvXhciDiag {
    uint64_t reads, writes, crcr, hcrst, usbcmd, usbsts, portsc, iman, erdp, db0, cmds, events, port_events;
} HvXhciDiag;

typedef struct HvXhci {
    HvPciDev pci;
    HvMachine *m;
    /* operational */
    uint32_t usbcmd, usbsts, dnctrl, config;
    uint64_t dcbaap;
    HvXhciRing cmd;
    int cmd_running;
    uint32_t portsc[HV_XHCI_PORTS];
    /* interrupters and their event rings (macOS's driver wants at least three) */
    struct HvXhciIntr {
        uint32_t iman, imod, erstsz;
        uint64_t erstba, erdp;
        uint64_t seg_base;  /* current event ring segment */
        uint32_t seg_size, seg_index, index;
        int pcs;
    } intr[HV_XHCI_INTRS];
    /* device slots: -1 until the device on the slot's port is addressed */
    int slot_used[HV_XHCI_SLOTS + 1];
    struct HvXhciSlot {
        int dev;         /* 0 keyboard, 1 trackpad, 2 pointer, 3 experimental touchscreen,
                            4 the Touch Bar panel, -1 none */
        int configured;
        int db_dci;      /* the last doorbell's endpoint: the panel's bulk out is processed
                            once per ring of its own, not on every other doorbell */
        HvXhciRing ep[HV_XHCI_EPS];
        int ep_running[HV_XHCI_EPS];
    } slots[HV_XHCI_SLOTS + 1];
    /* keyboard reports waiting for an IN transfer (8 bytes each) */
    pthread_mutex_t mu;
    uint8_t reports[HV_XHCI_REPORTS][8];
    uint32_t rhead, rtail;
    uint8_t state[8];      /* modifiers, reserved, six keys: the current report */
    uint64_t delivered;
    /* Magic Trackpad 2: the fingers on the pad and their reports (Apple
       multitouch format, report ID 2: 12-byte prefix plus 9 bytes a finger). */
    struct HvTpFinger {
        int in;
        int id;        /* the report's 4-bit touch ID, 1..15 */
        int x, y;      /* sensor coordinates, 0..HV_TP_SENSOR_X/Y */
        uint8_t state; /* the report's 3-bit state: 0 none, 3 near, 4 contact, 7 stop */
    } tp_fingers[HV_TP_FINGERS];
    int tp_button;     /* the pad's full press (report byte 1, bit 0) */
    uint32_t tp_ts;    /* the report timestamp, one per report */
    uint8_t tp_reports[HV_TP_REPORTS][HV_TP_REPORT_LEN];
    uint8_t tp_rlen[HV_TP_REPORTS];
    uint8_t tp_scroll_moves; /* consecutive hardware scroll moves at the tail, capped at two */
    uint32_t tp_rhead, tp_rtail;
    int tp_mt;         /* the guest switched us to multitouch mode (feature report 2) */
    int pointer_mode;  /* HV_XHCI_POINTER_*: what port 2 is (kept across a guest reset) */
    int native_touch;  /* port-2 touch screen: 1 the guest delivers the contacts itself */
    /* Where the absolute-pointer face last put the Mac's pointer, 0..HV_PT_UNITS. An
       absolute report carries a place, not a move, so a lift has to repeat the place
       the finger left or the Mac's pointer would jump to the screen's top left. */
    int pt_last_x, pt_last_y;
    uint64_t tp_delivered;
    uint32_t tp_reqs;   /* control requests logged, capped */
    uint32_t tp_db;     /* doorbells logged, capped */
    uint32_t tp_multi_logs; /* multi-finger deliveries logged, capped */
    uint8_t tp_f1[8];   /* feature report 1: the header for the selected sensor register */
    int tp_f1_len;
    int ts_enabled;
    int ts_connected, ts_wanted, ts_connection_pending;
    int ts_mapped, ts_unmanaged;
    uint32_t ts_ep0_waiting;
    uint64_t ts_deadline_ns;
    uint64_t ts_release_at_ns, ts_release_limit_ns;
    int ts_release_phase;
    uint8_t ts_reports[HV_TS_REPORTS][HV_TS_REPORT_LEN];
    uint8_t ts_state[HV_TS_REPORT_LEN];
    uint8_t ts_device_state[HV_TS_REPORT_LEN];
    uint32_t ts_rhead, ts_rtail, ts_reqs;
    uint64_t ts_delivered;
    /* The absolute pointer: where it is (0..HV_PTR_MAX on each axis) and whether
       the guest has yet to be told. Only the latest place matters, so there is no queue. */
    uint8_t ptr_report[5]; /* buttons (none: clicks go by the virtio mouse), X, Y (little-endian) */
    int ptr_pending;
    /* Port 5, the emulated Touch Bar panel. The host attaches it when the device
       wants the strip (hv_share_set_touchbar); the guest's own TouchBarServer
       then drives it like the real iBridge panel and the frames go to the app. */
    int tb_enabled;
    int tb_connected, tb_wanted, tb_connection_pending;
    uint8_t tb_pkt[HV_TB_PKT_MAX]; /* the bulk-out request being received */
    unsigned tb_pkt_len;
    uint8_t tb_in[HV_TB_IN_PKTS][HV_TB_IN_PKT_MAX]; /* bulk-in replies waiting */
    unsigned tb_in_len[HV_TB_IN_PKTS];
    uint32_t tb_rhead, tb_rtail;
    uint8_t tb_fb[HV_TB_FB_BYTES]; /* the composed strip, BGR888 rows */
    int tb_fb_w, tb_fb_h;
    int tb_ginf_logged;          /* the log's one line that the panel was asked for its shape */
    int tb_draw_logged;          /* the log's one line of the first framebuffer request */
    uint64_t tb_delivered;       /* HID touch reports handed to the guest, capped log */
    uint8_t tb_touch_reports[HV_TB_TOUCHES][HV_TS_REPORT_LEN];
    uint32_t tb_touch_rhead, tb_touch_rtail;
    /* Where finished frames go (set by the host): the app's strip store. */
    void (*tb_frame_out)(void *ctx, int w, int h, const uint8_t *bgr, unsigned long n);
    void *tb_frame_ctx;
    /* --stats register-loop diagnostics (see HvXhciDiag). */
    HvXhciDiag dg, dg_last;
    uint32_t dg_last_cmd;
    uint64_t dg_at_ns, dg_last_total;
} HvXhci;

HvXhci *hv_xhci_create(HvMachine *m, HvPcie *bus);
/* Any thread: what the guest finds on port 2. */
void hv_xhci_set_pointer_mode(HvXhci *x, int mode);
int hv_xhci_pointer_mode(HvXhci *x);
/* Any thread, port-2 touch screen mode: 1 sends the digitizer's contacts, 0 the
   absolute-pointer face that needs no display association. */
void hv_xhci_set_native_touch(HvXhci *x, int native);
/* Any thread: a key went down or up (HID usage page 7 usage, e.g. 4 = A; 0xe0-0xe7 are modifiers). */
void hv_xhci_key(HvXhci *x, uint8_t usage, int down);
/* The same, by Linux input key code (what the host UI produces). */
void hv_xhci_key_linux(HvXhci *x, uint16_t code, int down);
/* Keyboard reports queued for the guest's interrupt IN endpoint that it has not fetched yet:
   0 once its HID driver has taken every one of them. */
int hv_xhci_key_pending(HvXhci *x);
/* Any thread: a Magic Trackpad 2 touch. phase: 0 down, 1 move, 2 up. id: a
   stable 1..15 for this touch; x, y in sensor units (HV_TP_SENSOR_*). Down and up
   report at once; a move only updates the finger, and hv_xhci_touch_frame commits
   one report for all the fingers that moved together. ts_ms is the touch sample's
   own clock (ms); the guest divides position deltas by timestamp deltas to get
   speed, so it must be the sample time, not the moment we happen to process it. */
void hv_xhci_touch(HvXhci *x, int id, int phase, int px, int py, uint32_t ts_ms);
/* Any thread: send one frame with every finger's current state (ends a move batch),
   stamped with the touch sample's own clock (ms). */
void hv_xhci_touch_frame(HvXhci *x, uint32_t ts_ms);
/* A hardware scroll updates two contacts in a single USB report. */
void hv_xhci_scroll_pair(HvXhci *x, int id, int phase, int left, int right, int y, uint32_t ts_ms);

/* Any thread: the pad's full press (a click), down or up. */
void hv_xhci_touch_button(HvXhci *x, int down);
/* Queue one complete touchscreen report. Returns 0 if absent, malformed,
   stopping or overflowed. Overflow releases input and disconnects the device. */
int hv_xhci_touchscreen_report(HvXhci *x, const uint8_t report[HV_TS_REPORT_LEN]);
/* Any thread: change the optional touchscreen's presence. The CPU thread
   publishes the port change and releases queued state. */
int hv_xhci_touchscreen_connect(HvXhci *x, int connected);
int hv_xhci_touchscreen_connected(HvXhci *x);
/* Healthy guest/helper and sender heartbeats keep stationary contacts held. */
void hv_xhci_touchscreen_keepalive(HvXhci *x);
/* Complete HID initialization after the helper has written the display UUID. */
int hv_xhci_touchscreen_mapped(HvXhci *x);
/* Any thread: put the guest's pointer at x, y, each 0..HV_PTR_MAX across the screen. */
#define HV_PTR_MAX 32767
void hv_xhci_pointer(HvXhci *x, int px, int py);
/* Any thread, touch screen mode: one vertical wheel notch (dy) at the Mac's pointer, which
   is at (px, py) in 0..HV_PT_UNITS across the screen. The notch rides the touch screen's
   absolute-mouse face (report 0x08) at exactly that place, so the Mac scrolls under the
   pointer and the pointer stays where it is -- whether the fingers or the native touch
   screen are what put it there. Returns 1 when touch screen mode took the notch (0 in
   trackpad mode or with no notch, where the caller keeps the virtio mouse's). */
int hv_xhci_scroll_at(HvXhci *x, int px, int py, int dy);
/* Any thread: the emulated Touch Bar panel's presence follows the device's ask.
   The CPU thread publishes the port change. */
int hv_xhci_touchbar_connect(HvXhci *x, int connected);
/* Any thread: a touch on the device's strip (phase 0 down, 1 move, 2 up; x along
   the strip 0..HV_TB_W-1, y across it 0..HV_TB_H-1) as the panel's HID report. */
void hv_xhci_touchbar_touch(HvXhci *x, int phase, int px, int py);
/* Where finished frames go (host thread): w, h in pixels, then BGR888 rows. */
void hv_xhci_touchbar_frame_out(HvXhci *x,
                                void (*fn)(void *ctx, int w, int h, const uint8_t *bgr, unsigned long n),
                                void *ctx);
/* CPU thread: hand waiting reports to the guest. */
void hv_xhci_poll(HvXhci *x);

#endif

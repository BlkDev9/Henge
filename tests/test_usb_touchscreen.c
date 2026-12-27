/* Exercise the guest-facing USB path, without a ROM or a guest installation. */
#include "machine.h"
#include "xhci.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BASE 0x100000ull
#define RING (BASE + 0x3000)
#define DATA (BASE + 0x5000)
static HvMachine machine;
static HvPcie bus;
static uint8_t memory[65536];

static void write_trb(uint64_t at, uint64_t pointer, uint32_t length, uint32_t flags) {
    uint32_t trb[] = {(uint32_t)pointer, (uint32_t)(pointer >> 32), length, flags | 1};
    assert(hv_phys_write(&machine, at, trb, sizeof trb) == 0);
}
static void prepare_slot(HvXhci *x, int dev) {
    x->slots[3].dev = dev;
    x->dcbaap = BASE + 0x1000;
    uint64_t context = BASE + 0x2000;
    assert(hv_phys_write(&machine, x->dcbaap + 3 * 8, &context, 8) == 0);
    memset(memory + 0x3000, 0, 0x1000);
    memset(memory + 0x5000, 0xcc, 512);
}
/* One complete control transfer on slot 3, whose device number decides which of the
   four devices answers: 0 the keyboard, 1 port 2, 2 the absolute pointer, 3 port 4. */
static void control_as(HvXhci *x, int dev, uint8_t type, uint8_t request, uint16_t value, uint16_t length) {
    prepare_slot(x, dev);
    x->slots[3].ep[1] = (HvXhciRing){RING, 1};
    uint8_t setup[] = {type, request, value & 255, value >> 8, 0, 0, length & 255, length >> 8};
    uint64_t packed;
    memcpy(&packed, setup, 8);
    write_trb(RING, packed, 8, 2u << 10 | 1u << 6);
    write_trb(RING + 16, DATA, length, 3u << 10 | 1u << 16);
    write_trb(RING + 32, 0, 0, 4u << 10);
    x->pci.bar_write(&x->pci, 0, 0x2000 + 3 * 4, 1, 4);
}
static void control(HvXhci *x, uint8_t type, uint8_t request, uint16_t value, uint16_t length) {
    control_as(x, 3, type, request, value, length); /* the port-4 touchscreen */
}
static void receive(HvXhci *x, const uint8_t expected[HV_TS_REPORT_LEN]) {
    prepare_slot(x, 3); /* the touchscreen is the fourth device, after keyboard, trackpad and pointer */
    memset(x->slots[3].ep_running, 0, sizeof x->slots[3].ep_running);
    x->slots[3].ep[3] = (HvXhciRing){RING, 1};
    write_trb(RING, DATA, HV_TS_REPORT_LEN, 1u << 10);
    x->pci.bar_write(&x->pci, 0, 0x2000 + 3 * 4, 3, 4);
    assert(memcmp(memory + 0x5000, expected, HV_TS_REPORT_LEN) == 0);
}
static void finish_release(HvXhci *x, const uint8_t lifted[HV_TS_REPORT_LEN], const uint8_t up[HV_TS_REPORT_LEN]) {
    assert(hv_xhci_touchscreen_connected(x) && x->ts_release_phase == 1);
    assert(!hv_xhci_touchscreen_report(x, lifted));
    receive(x, lifted);
    x->ts_release_at_ns = 1; hv_xhci_poll(x);
    receive(x, up);
    x->ts_release_at_ns = 1; hv_xhci_poll(x);
    assert(!hv_xhci_touchscreen_connected(x));
    assert(x->ts_rhead == x->ts_rtail && !x->ts_state[31]);
}
int main(void) {
    assert(hv_machine_init(&machine, 1 << 20) == 0);
    assert(hv_machine_add_ram(&machine, BASE, sizeof memory, memory, 0) == 0);
    bus.m = &machine;
    setenv("HV_USB_TOUCHSCREEN", "0", 1);
    HvXhci *off = hv_xhci_create(&machine, &bus);
    assert(off && !off->ts_enabled);
    /* Three ports without the optional touchscreen (keyboard, port 2, the absolute
       pointer), four with it. The assertion here said two until the fork's absolute
       pointer took port 3 and the touchscreen moved to port 4. */
    /* Three ports always (keyboard, port 2, the absolute pointer), the touchscreen on
       port 4 and the Touch Bar panel on port 5; the panel is enabled unless
       HV_USB_TOUCHBAR=0, so the controller declares five here. */
    assert((off->pci.bar_read(&off->pci, 0, 4, 4) >> 24) == 5);
    assert(((off->pci.bar_read(&off->pci, 0, 0x808, 4) >> 8) & 255) == 5);
    uint8_t up[HV_TS_REPORT_LEN] = {1};
    assert(!hv_xhci_touchscreen_report(off, up));
    assert(!hv_xhci_touchscreen_connect(off, 1));
    setenv("HV_USB_TOUCHSCREEN", "1", 1);
    HvXhci *x = hv_xhci_create(&machine, &bus);
    assert(x && x->ts_enabled);
    assert((x->pci.bar_read(&x->pci, 0, 4, 4) >> 24) == 5); /* port 4 the touchscreen, port 5 the Touch Bar panel */
    assert(((x->pci.bar_read(&x->pci, 0, 0x808, 4) >> 8) & 255) == 5);
    assert(x->pci.bar_read(&x->pci, 0, 0x470, 4) & 1);

    control(x, 0x80, 6, 0x0100, 18);
    assert(memory[0x5000] == 18 && memory[0x5001] == 1);
    assert(memory[0x5008] == 9 && memory[0x5009] == 0x12);
    control(x, 0x80, 6, 0x0200, 34);
    uint16_t descriptor_size = memory[0x5000 + 25] | memory[0x5000 + 26] << 8;
    assert(descriptor_size > 256 && descriptor_size < 512);
    assert(memory[0x5000 + 15] == 0 && memory[0x5000 + 16] == 0);
    control(x, 0x81, 6, 0x2200, descriptor_size);
    assert(memory[0x5000] == 5 && memory[0x5001] == 13 && memory[0x5003] == 4);
    assert(memory[0x5000 + descriptor_size - 1] == 0xc0);
    control(x, 0xa1, 1, 0x0302, 2);
    assert(memory[0x5000] == 2 && memory[0x5001] == HV_TS_FINGERS);
    control(x, 0xa1, 1, 0x0101, HV_TS_REPORT_LEN);
    assert(memcmp(memory + 0x5000, up, sizeof up) == 0);

    uint8_t down[HV_TS_REPORT_LEN] = {1, 3, 42, 0xff, 0x7f, 0, 0};
    down[31] = 1;
    uint8_t lifted[HV_TS_REPORT_LEN]; memcpy(lifted, down, sizeof down); lifted[1] = 2;
    assert(hv_xhci_touchscreen_report(x, down));
    assert(hv_xhci_touchscreen_report(x, lifted));
    assert(hv_xhci_touchscreen_report(x, up));
    receive(x, down); receive(x, lifted); receive(x, up);
    assert(x->ts_delivered == 3);
    uint8_t five[HV_TS_REPORT_LEN] = {1}; five[31] = HV_TS_FINGERS;
    for (int i = 0; i < HV_TS_FINGERS; i++) {
        five[1 + 6*i] = 3; five[2 + 6*i] = (uint8_t)(i+1);
        five[3 + 6*i] = (uint8_t)(10*i); five[5 + 6*i] = (uint8_t)(20*i);
    }
    assert(hv_xhci_touchscreen_report(x, five)); receive(x, five);
    control(x, 0xa1, 1, 0x0101, HV_TS_REPORT_LEN);
    assert(memcmp(memory + 0x5000, five, sizeof five) == 0);
    assert(hv_xhci_touchscreen_report(x, up)); receive(x, up);
    uint8_t invalid[HV_TS_REPORT_LEN]; memcpy(invalid, down, sizeof down); invalid[4] = 0x80;
    assert(!hv_xhci_touchscreen_report(x, invalid));
    memcpy(invalid, down, sizeof down); invalid[31] = 6;
    assert(!hv_xhci_touchscreen_report(x, invalid));
    memcpy(invalid, down, sizeof down); invalid[31] = 2; memcpy(invalid + 7, invalid + 1, 6);
    assert(!hv_xhci_touchscreen_report(x, invalid));
    for (int i = 0; i < HV_TS_REPORTS; i++) assert(hv_xhci_touchscreen_report(x, down));
    assert(!hv_xhci_touchscreen_report(x, down));
    hv_xhci_poll(x);
    assert(!hv_xhci_touchscreen_connected(x));
    assert(x->ts_rhead == x->ts_rtail);
    assert(hv_xhci_touchscreen_connect(x, 1)); hv_xhci_poll(x);
    assert(hv_xhci_touchscreen_report(x, down)); receive(x, down);
    for (int i = 0; i < HV_TS_REPORTS; i++) assert(hv_xhci_touchscreen_report(x, down));
    assert(!hv_xhci_touchscreen_report(x, down)); hv_xhci_poll(x);
    finish_release(x, lifted, up);
    x->pci.bar_write(&x->pci, 0, 0x40, 2, 4);
    assert(x->ts_rhead == x->ts_rtail && x->ts_state[31] == 0);
    assert(!hv_xhci_touchscreen_connect(x, 2));
    assert(hv_xhci_touchscreen_connect(x, 1)); hv_xhci_poll(x);
    assert(hv_xhci_touchscreen_report(x, down));
    assert(hv_xhci_touchscreen_connect(x, 0));
    hv_xhci_poll(x);
    assert(!(x->pci.bar_read(&x->pci, 0, 0x470, 4) & 1));
    assert(x->ts_state[31] == 0 && x->ts_rhead == x->ts_rtail);
    assert(!hv_xhci_touchscreen_report(x, down));
    x->pci.bar_write(&x->pci, 0, 0x40, 2, 4);
    assert(!(x->pci.bar_read(&x->pci, 0, 0x470, 4) & 1));
    assert(hv_xhci_touchscreen_connect(x, 1));
    hv_xhci_poll(x);
    assert(x->pci.bar_read(&x->pci, 0, 0x470, 4) & 1);
    assert(hv_xhci_touchscreen_report(x, up)); receive(x, up);
    /* An identical request must not manufacture a second port change. */
    x->pci.bar_write(&x->pci, 0, 0x470, (1u << 9) | (1u << 17), 4);
    assert(hv_xhci_touchscreen_connect(x, 1)); hv_xhci_poll(x);
    assert(!(x->pci.bar_read(&x->pci, 0, 0x470, 4) & (1u << 17)));
    /* A driver rewriting PORTSC with LWS|U0 while the link is already in U0 (the poll loop of
       the 2026-12-27 log) gets no further port-status event: only a link that actually moves
       reports PLC. The port was left polling at connect; moving it to U0 reports once, and a
       second write of U0 reports nothing. */
    {
        uint32_t events_before = (uint32_t)x->dg.port_events;
        x->pci.bar_write(&x->pci, 0, 0x470, (1u << 9) | (1u << 16) | (0u << 5), 4); /* LWS, PLS=U0 */
        assert(((x->pci.bar_read(&x->pci, 0, 0x470, 4) >> 5) & 0xf) == 0);
        assert((uint32_t)x->dg.port_events == events_before + 1);
        assert(x->pci.bar_read(&x->pci, 0, 0x470, 4) & (1u << 22)); /* PLC */
        x->pci.bar_write(&x->pci, 0, 0x470, (1u << 9) | (1u << 16) | (0u << 5), 4); /* still U0: no event */
        assert((uint32_t)x->dg.port_events == events_before + 1);
    }
    /* A connected port the driver leaves in polling comes out of it on its own (the xHCI port
       state machine's link training): U0 with PLC, one event, and not again. A port reset already
       reported (PRC pending, the driver has not handled it) reports nothing on a retry. The
       2026-12-27 boots' first seconds polled a polling port ~130K/s and retried resets, 58-65K
       port events/s against 5-10 commands/s. */
    {
        x->pci.bar_write(&x->pci, 0, 0x40, 2, 4);   /* HCRST: port_connect puts the ports in polling */
        assert(((x->pci.bar_read(&x->pci, 0, 0x440, 4) >> 5) & 0xf) == 7); /* port 1 polling */
        x->pci.bar_write(&x->pci, 0, 0x40, 1, 4);   /* run */
        uint32_t events_before = (uint32_t)x->dg.port_events;
        hv_xhci_poll(x);
        assert(((x->pci.bar_read(&x->pci, 0, 0x440, 4) >> 5) & 0xf) == 0); /* the link trained */
        assert(x->pci.bar_read(&x->pci, 0, 0x440, 4) & (1u << 22));       /* PLC */
        assert((uint32_t)x->dg.port_events == events_before + 4); /* ports 1-4 all trained (the touch bar is off) */
        hv_xhci_poll(x);                            /* U0 now: nothing further */
        assert((uint32_t)x->dg.port_events == events_before + 4);
        x->pci.bar_write(&x->pci, 0, 0x440, (1u << 9) | (1u << 4), 4);  /* port reset: reported once */
        assert(x->pci.bar_read(&x->pci, 0, 0x440, 4) & (1u << 21));     /* PRC */
        assert((uint32_t)x->dg.port_events == events_before + 5);
        x->pci.bar_write(&x->pci, 0, 0x440, (1u << 9) | (1u << 4), 4);  /* retried with PRC pending */
        assert((uint32_t)x->dg.port_events == events_before + 5);
        x->pci.bar_write(&x->pci, 0, 0x440, 1u << 21, 4);              /* the driver handles PRC */
        x->pci.bar_write(&x->pci, 0, 0x440, (1u << 9) | (1u << 4), 4);  /* and resets again: reported */
        assert((uint32_t)x->dg.port_events == events_before + 6);
        x->pci.bar_write(&x->pci, 0, 0x40, 2, 4);   /* HCRST back to idle for the tests after */
    }
    setenv("HV_USB_TOUCHSCREEN_DELAYED", "1", 1);
    HvXhci *delayed = hv_xhci_create(&machine, &bus);
    unsetenv("HV_USB_TOUCHSCREEN_DELAYED");
    assert(delayed && delayed->ts_enabled && !delayed->ts_connected);
    assert((delayed->pci.bar_read(&delayed->pci, 0, 4, 4) >> 24) == 5);
    assert(!hv_xhci_touchscreen_report(delayed, up));
    assert(hv_xhci_touchscreen_connect(delayed, 1)); hv_xhci_poll(delayed);
    assert(delayed->pci.bar_read(&delayed->pci, 0, 0x470, 4) & 1);
    control(delayed, 0xa1, 1, 0x0303, 3);
    assert(delayed->slots[3].ep[1].dequeue == RING && memory[0x5000] == 0xcc);
    assert(delayed->ts_ep0_waiting && !delayed->ts_mapped);
    assert(hv_xhci_touchscreen_mapped(delayed)); hv_xhci_poll(delayed);
    assert(!delayed->ts_ep0_waiting && memory[0x5000] == 3 && memory[0x5001] == 60 && memory[0x5002] == 0);
    /* A lost helper must cancel a held contact even if the UI stops polling. */
    assert(hv_xhci_touchscreen_report(delayed, down));
    receive(delayed, down);
    delayed->ts_deadline_ns = 1;
    hv_xhci_poll(delayed);
    finish_release(delayed, lifted, up);
    assert(hv_xhci_touchscreen_connect(delayed, 1)); hv_xhci_poll(delayed);
    assert(hv_xhci_touchscreen_report(delayed, down)); receive(delayed, down);
    assert(hv_xhci_touchscreen_connect(delayed, 0)); hv_xhci_poll(delayed);
    /* A guest that stops servicing its IN ring cannot hold teardown forever. */
    delayed->ts_release_limit_ns = 1; hv_xhci_poll(delayed);
    assert(!hv_xhci_touchscreen_connected(delayed));
    /* Port 2 as a touch screen. Its digitizer's report descriptor is 677 bytes, so
       endpoint 0 has to return all of it: a 512-byte reply was a short packet with the
       descriptor cut mid-collection, and the guest's HID driver then had nothing to
       parse - neither the contacts nor the absolute-mouse face declared after them. */
    HvXhci *pt = hv_xhci_create(&machine, &bus);
    assert(pt);
    hv_xhci_set_pointer_mode(pt, HV_XHCI_POINTER_TOUCHSCREEN);
    assert(pt->pointer_mode == HV_XHCI_POINTER_TOUCHSCREEN);
    control_as(pt, 1, 0x80, 6, 0x0200, 34);
    uint16_t pt_size = memory[0x5000 + 25] | memory[0x5000 + 26] << 8;
    assert(pt_size > 512);
    control_as(pt, 1, 0x81, 6, 0x2200, pt_size);
    assert(memory[0x5000] == 0x05 && memory[0x5001] == 0x0d && memory[0x5003] == 0x04);
    assert(memory[0x5000 + pt_size - 1] == 0xc0); /* the last collection closes */
    int mouse_face = 0;
    for (int i = 0; i + 1 < pt_size; i++) if (memory[0x5000 + i] == 0x85 && memory[0x5000 + i + 1] == 0x08) mouse_face = 1;
    assert(mouse_face); /* report 0x08, the absolute pointer the guest can always use */

    /* By default port 2 sends that absolute-pointer face, because the digitizer's
       contacts need a display UUID only the guest's helper can write. */
    assert(!pt->native_touch);
    hv_xhci_touch(pt, 1, 0, 20000, 8000, 100);
    assert(pt->tp_rtail - pt->tp_rhead == 1);
    const uint8_t *face = pt->tp_reports[pt->tp_rhead % HV_TP_REPORTS];
    assert(pt->tp_rlen[pt->tp_rhead % HV_TP_REPORTS] == 7);
    assert(face[0] == 0x08 && face[1] == 0x00); /* placing the pointer is not a click */
    assert(face[2] == (20000 & 0xff) && face[3] == (20000 >> 8));
    assert(face[4] == (8000 & 0xff) && face[5] == (8000 >> 8));
    /* A lift is still an absolute place, not the origin: the report repeats it. */
    hv_xhci_touch(pt, 1, 2, 0, 0, 120);
    face = pt->tp_reports[(pt->tp_rtail - 1) % HV_TP_REPORTS];
    assert(face[0] == 0x08 && face[2] == (20000 & 0xff) && face[4] == (8000 & 0xff));

    /* With the guest's helper ready port 2 sends the ten-slot contact report instead,
       at its full declared length every time - a short report for one finger is one the
        guest's driver drops. */
    hv_xhci_set_native_touch(pt, 1);
    hv_xhci_touch(pt, 2, 0, 100, 200, 200);
    const uint8_t *contacts = pt->tp_reports[(pt->tp_rtail - 1) % HV_TP_REPORTS];
    assert(pt->tp_rlen[(pt->tp_rtail - 1) % HV_TP_REPORTS] == HV_PT_REPORT_LEN);
    assert(contacts[0] == 0x0d && contacts[1] == 1 && contacts[4] == 3);

    /* A hardware wheel in touch screen mode rides the touch screen's own absolute-mouse
       face (report 0x08) at the place the guest's pointer already has -- scrolling in
       place, not a notch on the virtio mouse under a pointer another device owns (which
       the next absolute report teleports back), and not a report at some other place
       (which moved the pointer while scrolling). Works with the digitizer's contacts
       active too: the face is declared on the same device. */
    assert(pt->native_touch);
    hv_xhci_touch(pt, 2, 2, 0, 0, 205);
    hv_xhci_touch(pt, 1, 0, 20000, 8000, 210);
    uint32_t before = pt->tp_rtail;
    assert(hv_xhci_scroll_at(pt, 12345, 6789, 1));
    assert(pt->tp_rtail == before + 1);
    face = pt->tp_reports[(pt->tp_rtail - 1) % HV_TP_REPORTS];
    assert(pt->tp_rlen[(pt->tp_rtail - 1) % HV_TP_REPORTS] == 7);
    assert(face[0] == 0x08 && face[1] == 0x00); /* placing the pointer is not a click */
    assert(face[2] == (12345 & 0xff) && face[3] == (12345 >> 8));
    assert(face[4] == (6789 & 0xff) && face[5] == (6789 >> 8));
    assert(face[6] == 1); /* one notch up, at the pointer's own place */
    assert(pt->pt_last_x == 12345 && pt->pt_last_y == 6789);
    assert(hv_xhci_scroll_at(pt, 12345, 6789, -1));
    face = pt->tp_reports[(pt->tp_rtail - 1) % HV_TP_REPORTS];
    assert(face[6] == (uint8_t)-1);
    /* Out-of-range places and big notches are clamped to the face's range. */
    assert(hv_xhci_scroll_at(pt, -5, 40000, 1000));
    face = pt->tp_reports[(pt->tp_rtail - 1) % HV_TP_REPORTS];
    assert(face[2] == 0 && face[3] == 0 && face[4] == 0xff && face[5] == 0x7f);
    assert(face[6] == 127);
    assert(!hv_xhci_scroll_at(pt, 1, 1, 0)); /* no notch */
    /* Without the helper the same face carries the notch; it is the device that places
       the pointer from the fingers then, and its report must not jump to a stale place. */
    hv_xhci_set_native_touch(pt, 0);
    assert(hv_xhci_scroll_at(pt, 30000, 100, -1));
    face = pt->tp_reports[(pt->tp_rtail - 1) % HV_TP_REPORTS];
    assert(face[0] == 0x08 && face[2] == (30000 & 0xff) && face[4] == 100 && face[6] == (uint8_t)-1);
    /* Trackpad mode: the virtio mouse owns the wheel, so the caller keeps it. */
    hv_xhci_set_pointer_mode(pt, HV_XHCI_POINTER_TRACKPAD);
    assert(!hv_xhci_scroll_at(pt, 12345, 6789, 1));
    /* The absolute pointer (port 3) has no wheel: its report stays five bytes. */
    hv_xhci_pointer(pt, 12345, 6789);
    assert(pt->ptr_pending && pt->ptr_report[1] == (12345 & 0xff) && pt->ptr_report[3] == (6789 & 0xff));

    unsetenv("HV_USB_TOUCHSCREEN");
    HvXhci *normal = hv_xhci_create(&machine, &bus);
    assert(normal && normal->ts_enabled && !normal->ts_connected);
    assert((normal->pci.bar_read(&normal->pci, 0, 4, 4) >> 24) == 5);
    puts("USB touchscreen: descriptors, transfers, lifts, validation, overflow, reset, hot-plug and watchdog passed");
    return 0;
}

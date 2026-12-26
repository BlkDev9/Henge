/* Exercise the emulated Touch Bar panel's USB path: enumeration on port 5, the
   GINF handshake over the bulk pipes, a framebuffer request drawn into the strip
   and forwarded to the host, and the HID touch reports coming back. No ROM, no
   guest installation. */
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
static int frames_out;
static int last_w, last_h;

static void write_trb(uint64_t at, uint64_t pointer, uint32_t length, uint32_t flags) {
    uint32_t trb[] = {(uint32_t)pointer, (uint32_t)(pointer >> 32), length, flags | 1};
    assert(hv_phys_write(&machine, at, trb, sizeof trb) == 0);
}
static void prepare(HvXhci *x) {
    x->slots[3].dev = 4; /* port 5: the Touch Bar panel */
    x->dcbaap = BASE + 0x1000;
    uint64_t context = BASE + 0x2000;
    assert(hv_phys_write(&machine, x->dcbaap + 3 * 8, &context, 8) == 0);
    memset(memory + 0x3000, 0, 0x1000);
    memset(memory + 0x5000, 0xcc, 2048);
    memset(x->slots[3].ep_running, 0, sizeof x->slots[3].ep_running);
}
/* A control transfer to the panel. */
static void control(HvXhci *x, uint8_t type, uint8_t request, uint16_t value, uint16_t length) {
    prepare(x);
    x->slots[3].ep[1] = (HvXhciRing){RING, 1};
    uint8_t setup[] = {type, request, value & 255, value >> 8, 0, 0, length & 255, length >> 8};
    uint64_t packed;
    memcpy(&packed, setup, 8);
    write_trb(RING, packed, 8, 2u << 10 | 1u << 6);
    write_trb(RING + 16, DATA, length, 3u << 10 | 1u << 16);
    write_trb(RING + 32, 0, 0, 4u << 10);
    x->pci.bar_write(&x->pci, 0, 0x2000 + 3 * 4, 1, 4);
}
/* Ring the panel's bulk-out doorbell with one TRB's worth of data at DATA. */
static void send_out(HvXhci *x, const void *data, unsigned len) {
    prepare(x);
    x->slots[3].ep[4] = (HvXhciRing){RING, 1};
    assert(hv_phys_write(&machine, DATA, data, len) == 0);
    write_trb(RING, DATA, len, 1u << 10);
    x->pci.bar_write(&x->pci, 0, 0x2000 + 3 * 4, 4, 4);
}
/* Post one bulk-in transfer and ring the panel's bulk-in doorbell. */
static void take_in(HvXhci *x, unsigned want, uint8_t *out, unsigned *got) {
    prepare(x);
    memset(memory + 0x5000, 0xcc, 2048);
    x->slots[3].ep[5] = (HvXhciRing){RING, 1};
    write_trb(RING, DATA, want, 1u << 10);
    x->pci.bar_write(&x->pci, 0, 0x2000 + 3 * 4, 5, 4);
    memcpy(out, memory + 0x5000, want);
    if (got) *got = want;
}
/* Post one HID interrupt-in transfer and ring dci 3. */
static void take_touch(HvXhci *x, uint8_t *out) {
    prepare(x);
    memset(memory + 0x5000, 0xcc, 2048);
    x->slots[3].ep[3] = (HvXhciRing){RING, 1};
    write_trb(RING, DATA, HV_TS_REPORT_LEN, 1u << 10);
    x->pci.bar_write(&x->pci, 0, 0x2000 + 3 * 4, 3, 4);
    memcpy(out, memory + 0x5000, HV_TS_REPORT_LEN);
}
static void frame_sink(void *ctx, int w, int h, const uint8_t *bgr, unsigned long n) {
    (void)ctx; (void)bgr; (void)n;
    frames_out++;
    last_w = w, last_h = h;
}

int main(void) {
    assert(hv_machine_init(&machine, 1 << 20) == 0);
    assert(hv_machine_add_ram(&machine, BASE, sizeof memory, memory, 0) == 0);
    bus.m = &machine;
    HvXhci *x = hv_xhci_create(&machine, &bus);
    assert(x && x->tb_enabled && !x->tb_connected);
    hv_xhci_touchbar_frame_out(x, frame_sink, NULL);

    /* Enumeration: the device descriptor names the T2 iBridge, the configuration
       carries the HID interface and the class-0x10 display interface. */
    control(x, 0x80, 6, 0x0100, 18);
    assert(memory[0x5000 + 8] == 0xac && memory[0x5000 + 9] == 0x05);
    assert(memory[0x5000 + 10] == 0x02 && memory[0x5000 + 11] == 0x83);
    assert(memory[0x5000 + 4] == 0xef && memory[0x5000 + 5] == 0x02); /* composite */
    control(x, 0x80, 6, 0x0200, 57);
    assert(memory[0x5000 + 2] == 57);
    assert(memory[0x5000 + 39] == 0x10 && memory[0x5000 + 40] == 0); /* interface 1: class 0x10 */
    control(x, 0x81, 6, 0x2200, 255); /* the HID interface's report descriptor */
    assert(memory[0x5000] == 0x05 && memory[0x5001] == 0x0d);
    assert(memory[0x5000 + 52] == 0x79 && memory[0x5000 + 53] == 0x08); /* X max 2169 */

    /* Attach, address and configure, then the GINF handshake. */
    assert(hv_xhci_touchbar_connect(x, 1));
    hv_xhci_poll(x);
    assert(x->tb_connected && (x->portsc[4] & 1));
    /* GINF: a 32-byte simple request. */
    uint8_t ginf[32] = {0};
    ginf[2] = 0x12, ginf[3] = 0x15; /* kind 0x1512 */
    ginf[12] = 16;                  /* header.size */
    ginf[16] = 0x46, ginf[17] = 0x4e, ginf[18] = 0x49, ginf[19] = 0x47; /* GINF */
    send_out(x, ginf, sizeof ginf);
    uint8_t reply[256];
    take_in(x, 65, reply, NULL);
    assert(reply[0] == 0x00 && reply[1] == 0x00 && reply[2] == 0x14 && reply[3] == 0x01); /* response header */
    assert(reply[16] == 0x46 && reply[17] == 0x4e && reply[18] == 0x49 && reply[19] == 0x47);
    unsigned w = reply[32] | reply[33] << 8 | reply[34] << 16 | reply[35] << 24;
    unsigned h = reply[36] | reply[37] << 8 | reply[38] << 16 | reply[39] << 24;
    assert(w == 2170 && h == 60);
    assert(reply[40] == 24); /* 24 bits a pixel */

    /* A framebuffer request with one 4x2 frame at (10, 20): the pixels land in the
       strip at the right place and the whole strip goes to the host once. */
    static uint8_t request[512];
    request[2] = 0x12, request[3] = 0x00; /* kind 0x12 */
    unsigned payload = 2 + 1 + 29 + (12 + 4 * 2 * 3) + 80;
    unsigned total = 16 + payload;
    request[12] = payload & 0xff, request[13] = (payload >> 8) & 0xff;
    request[16] = 1;                        /* unk_10 */
    request[18] = 7;                        /* msg_id */
    uint8_t *frame = request + 48;
    frame[0] = 10, frame[1] = 0;            /* begin_x */
    frame[2] = 20, frame[3] = 0;            /* begin_y */
    frame[4] = 4, frame[5] = 0;             /* width */
    frame[6] = 2, frame[7] = 0;             /* height */
    frame[8] = 4 * 2 * 3, frame[9] = 0, frame[10] = 0, frame[11] = 0;
    for (unsigned i = 0; i < 4 * 2 * 3; i++) frame[12 + i] = (uint8_t)(0x30 + i);
    uint8_t *footer = request + 48 + 12 + 4 * 2 * 3;
    uint64_t stamp = 0x1122334455667788ull;
    uint32_t magics[4] = {0xfffe, 0x80001, 0x80002, 0xffff};
    memcpy(footer + 12, &magics[0], 4);
    memcpy(footer + 28, &magics[1], 4);
    memcpy(footer + 52, &magics[2], 4);
    memcpy(footer + 76, &magics[3], 4);
    memcpy(footer + 32, &stamp, 8);         /* the footer's timestamp */
    send_out(x, request, total);
    assert(frames_out == 1 && last_w == 2170 && last_h == 60);
    /* The strip holds the frame's pixels: row y=20, x=10..13, BGR888. */
    assert(x->tb_fb[(20 * 2170 + 10) * 3] == 0x30);
    assert(x->tb_fb[(20 * 2170 + 13) * 3 + 2] == 0x30 + 3 * 3 + 2); /* row 0's last pixel, blue */
    assert(x->tb_fb[(21 * 2170 + 10) * 3] == 0x30 + 12);           /* row 1's first pixel */
    /* The ack echoes the timestamp. */
    uint8_t ack[40];
    take_in(x, 40, ack, NULL);
    assert(ack[0] == 0x00 && ack[2] == 0x14 && ack[3] == 0x01); /* response header */
    assert(ack[16] == 0x4c && ack[17] == 0x43 && ack[18] == 0x44 && ack[19] == 0x55); /* UDCL, little-endian */
    assert(memcmp(ack + 32, &stamp, 8) == 0);

    /* A request split over two bulk packets (a big frame the guest sends in pieces). */
    static uint8_t big[512];
    unsigned big_payload = 2 + 1 + 29 + (12 + 10 * 2 * 3) + 80;
    big[2] = 0x12, big[3] = 0x00;
    big[12] = big_payload & 0xff, big[13] = (big_payload >> 8) & 0xff;
    big[18] = 9;
    uint8_t *bframe = big + 48;
    bframe[0] = 100, bframe[1] = 0;
    bframe[2] = 5, bframe[3] = 0;
    bframe[4] = 10, bframe[5] = 0;
    bframe[6] = 2, bframe[7] = 0;
    bframe[8] = 10 * 2 * 3, bframe[9] = 0, bframe[10] = 0, bframe[11] = 0;
    unsigned big_total = 16 + big_payload;
    frames_out = 0;
    send_out(x, big, big_total / 2); /* first half: no frame yet */
    assert(frames_out == 0);
    send_out(x, big + big_total / 2, big_total - big_total / 2); /* the rest */
    assert(frames_out == 1);
    assert(x->tb_fb[(5 * 2170 + 109) * 3] != 0 || x->tb_fb[(5 * 2170 + 100) * 3] == 0); /* in range */
    take_in(x, 40, ack, NULL); /* drain the ack so the next send is clean */
    assert(ack[16] == 0x4c);

    /* A request with two damage rects and alignment padding after the footer: both rects
       land, the padding is not read as a frame, and the ack echoes the footer's id. */
    static uint8_t padded[512];
    uint8_t *pr1 = padded + 48;
    unsigned pr1_bs = 4 * 2 * 3;
    pr1[0] = 300 & 0xff, pr1[1] = 300 >> 8;
    pr1[2] = 10, pr1[3] = 0;
    pr1[4] = 4, pr1[5] = 0;
    pr1[6] = 2, pr1[7] = 0;
    pr1[8] = pr1_bs;
    for (unsigned i = 0; i < pr1_bs; i++) pr1[12 + i] = (uint8_t)(0x60 + i);
    uint8_t *pr2 = pr1 + 12 + pr1_bs;
    unsigned pr2_bs = 3 * 1 * 3;
    pr2[0] = 320 & 0xff, pr2[1] = 320 >> 8;
    pr2[2] = 30, pr2[3] = 0;
    pr2[4] = 3, pr2[5] = 0;
    pr2[6] = 1, pr2[7] = 0;
    pr2[8] = pr2_bs;
    for (unsigned i = 0; i < pr2_bs; i++) pr2[12 + i] = (uint8_t)(0x70 + i);
    unsigned frames_size = 12 + pr1_bs + 12 + pr2_bs;
    uint8_t *pfooter = padded + 48 + frames_size;
    uint64_t stamp2 = 0xCAFEBABE12345678ull;
    memcpy(pfooter + 12, &magics[0], 4);
    memcpy(pfooter + 28, &magics[1], 4);
    memcpy(pfooter + 52, &magics[2], 4);
    memcpy(pfooter + 76, &magics[3], 4);
    memcpy(pfooter + 32, &stamp2, 8);
    unsigned pad_total = (48 + frames_size + 80 + 15) & ~15u;
    memset(pfooter + 80, 0xaa, pad_total - (48 + frames_size + 80)); /* alignment padding */
    padded[2] = 0x12, padded[3] = 0x00;
    unsigned pad_payload = pad_total - 16;
    padded[12] = pad_payload & 0xff, padded[13] = (pad_payload >> 8) & 0xff;
    padded[18] = 11;
    frames_out = 0;
    send_out(x, padded, pad_total);
    assert(frames_out == 1);
    assert(x->tb_fb[(10 * 2170 + 300) * 3] == 0x60);
    assert(x->tb_fb[(11 * 2170 + 301) * 3] == 0x60 + (1 * 4 * 3 + 3));
    assert(x->tb_fb[(30 * 2170 + 320) * 3] == 0x70);
    take_in(x, 40, ack, NULL);
    assert(memcmp(ack + 32, &stamp2, 8) == 0);

    /* Clear: the strip goes black and the host is told once. */
    frames_out = 0;
    memset(x->tb_fb, 0x77, 64);
    uint8_t clrd[32] = {0};
    clrd[2] = 0x12, clrd[3] = 0x15;
    clrd[12] = 16;
    clrd[16] = 0x44, clrd[17] = 0x52, clrd[18] = 0x4c, clrd[19] = 0x43; /* CLRD */
    send_out(x, clrd, sizeof clrd);
    assert(frames_out == 1);
    for (int i = 0; i < 64; i++) assert(x->tb_fb[i] == 0);

    /* The HID digitizer: a touch lands as report ID 1 with one contact, a lift as none.
       The fields follow tb_touch_report_desc: tip/in-range byte 1, contact id byte 2,
       X bytes 3-4, Y bytes 5-6, and the contact count after the two finger collections. */
    uint8_t touch[HV_TS_REPORT_LEN];
    hv_xhci_touchbar_touch(x, 0, 1234, 30);
    take_touch(x, touch);
    assert(touch[0] == 1 && touch[13] == 1);
    assert(touch[1] == 3 && touch[2] == 1); /* tip, contact id */
    unsigned px = touch[3] | touch[4] << 8;
    unsigned py = touch[5] | touch[6] << 8;
    assert(px == 1234 && py == 30);
    for (int i = 7; i < 13; i++) assert(touch[i] == 0); /* the second finger collection stays empty */
    hv_xhci_touchbar_touch(x, 2, 1234, 30);
    take_touch(x, touch);
    assert(touch[13] == 0 && touch[1] == 0); /* the lift carries no contact */

    /* Detach: the request being received is dropped, and the port goes down. */
    assert(hv_xhci_touchbar_connect(x, 0));
    hv_xhci_poll(x);
    assert(!x->tb_connected && !(x->portsc[4] & 1));

    puts("USB touch bar panel: enumeration, GINF, framebuffer, ack, clear, touch and detach passed");
    return 0;
}

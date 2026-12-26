#include "harness.h"

#include <fcntl.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include "pvg_lite.h"
#include "sysreg.h"
#include "translate.h"
#include "vmapple.h"
#include "vtdec_wire.h"

DECLARE_PROGRAM(p_timer_irq);
DECLARE_PROGRAM(p_timer_poll);
DECLARE_PROGRAM(p_timer_tval);
DECLARE_PROGRAM(p_icc_spurious);
DECLARE_PROGRAM(p_icc_private);
DECLARE_PROGRAM(p_icc_private0);
DECLARE_PROGRAM(p_icc_iar1);
DECLARE_PROGRAM(p_icc_eoir1);
DECLARE_PROGRAM(p_icc_iar0);
DECLARE_PROGRAM(p_icc_eoir0);
DECLARE_PROGRAM(p_icc_sgi);
DECLARE_PROGRAM(p_icc_sgi_write);
extern const char p_icc_vectors[];
DECLARE_PROGRAM(p_timer_wfe);
DECLARE_PROGRAM(p_isr_poll_wait);
DECLARE_PROGRAM(p_wfe_stream);
DECLARE_PROGRAM(p_uart);
extern const char devices_programs_begin[], devices_programs_finish[];

/* HV_TEST_WORK, or the system temporary directory: two small disk images go there. */
static const char *work_dir(void) {
    const char *w = getenv("HV_TEST_WORK");
    if (w && *w) return w;
    w = getenv("TMPDIR");
    return w && *w ? w : "/tmp";
}
#define RAM_SIZE (384ull << 20)

static HvMachine m;
static HvCpu cpu;
static HvVmapple board;
static int checks, failures;

static void check(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("  FAIL %s: %llx, expected %llx\n", what, (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static void test_scroll_pair(void) {
    HvXhci *x = board.usb;
    hv_xhci_touch(x, 1, 0, 500, 500, 100); /* touchscreen contact throughout the scroll */
    uint32_t first = x->tp_rtail;
    hv_xhci_scroll_pair(x, 14, 0, 2000, 3100, 1000, 110);
    hv_xhci_scroll_pair(x, 14, 1, 2050, 3150, 1030, 118);
    hv_xhci_scroll_pair(x, 14, 2, 2050, 3150, 1030, 126);
    check("paired contact report count", x->tp_rtail - first, 4);
    for (unsigned i = 0; i < 4; i++) {
        unsigned slot = (first + i) % HV_TP_REPORTS;
        const uint8_t *r = x->tp_reports[slot];
        check("touchscreen finger present", r[20] & 15, 1);
        check("both scroll fingers together", x->tp_rlen[slot], i == 3 ? 21 : 39);
        if (i < 3) {
            check("left scroll id", r[29] & 15, 14);
            check("right scroll id", r[38] & 15, 15);
            check("left scroll state", r[24] >> 5, i == 2 ? 7 : 4);
            check("right scroll state", r[33] >> 5, i == 2 ? 7 : 4);
        }
    }
    hv_xhci_touch(x, 1, 2, 0, 0, 130);

    /* While the guest is busy, a long swipe leaves the landing, two positions
       and both lift reports. The next contact must not overwrite that lift. */
    x->tp_rhead = x->tp_rtail;
    first = x->tp_rtail;
    hv_xhci_scroll_pair(x, 14, 0, 2000, 3100, 1000, 200);
    for (int i = 1; i <= 120; i++)
        hv_xhci_scroll_pair(x, 14, 1, 2000, 3100, 1000 + i, 200 + 8 * i);
    hv_xhci_scroll_pair(x, 14, 2, 2000, 3100, 1120, 1170);
    hv_xhci_scroll_pair(x, 12, 0, 1000, 2100, 2000, 1200);
    check("queued scroll backlog and transitions", x->tp_rtail - first, 6);
    const uint32_t stamps[] = {200, 208, 1160, 1170, 1171, 1200};
    for (unsigned i = 0; i < 6; i++) {
        const uint8_t *r = x->tp_reports[(first + i) % HV_TP_REPORTS];
        check("scroll backlog timestamps", (r[9] >> 3) | r[10] << 5 | r[11] << 13, stamps[i]);
    }
    check("scroll backlog keeps lift", x->tp_reports[(first + 3) % HV_TP_REPORTS][15] >> 5, 7);
    check("scroll backlog keeps empty report", x->tp_rlen[(first + 4) % HV_TP_REPORTS], 12);
    check("scroll backlog keeps new contact", x->tp_reports[(first + 5) % HV_TP_REPORTS][20] & 15, 12);
    /* A touchscreen contact change is also a boundary between coalescible moves. */
    hv_xhci_touch(x, 1, 0, 500, 500, 1210);
    hv_xhci_scroll_pair(x, 12, 1, 1010, 2110, 2020, 1220);
    hv_xhci_scroll_pair(x, 12, 1, 1020, 2120, 2030, 1230);
    hv_xhci_touch(x, 1, 2, 500, 500, 1240);
    hv_xhci_scroll_pair(x, 12, 1, 1030, 2130, 2040, 1250);
    check("touchscreen lifecycle splits queued motion", x->tp_rtail - first, 12);
    check("touchscreen release delivered", x->tp_reports[(first + 9) % HV_TP_REPORTS][33] >> 5, 7);
    hv_xhci_scroll_pair(x, 12, 2, 1030, 2130, 2040, 1260);
    x->tp_rhead = x->tp_rtail;
}

static uint32_t rd32(uint64_t pa) {
    uint32_t v = 0;
    hv_phys_read(&m, pa, &v, 4);
    return v;
}
static uint16_t rd16(uint64_t pa) {
    uint16_t v = 0;
    hv_phys_read(&m, pa, &v, sizeof v);
    return v;
}
static uint8_t rd8(uint64_t pa) {
    uint8_t v = 0;
    hv_phys_read(&m, pa, &v, 1);
    return v;
}
static void wr32(uint64_t pa, uint32_t v) { hv_phys_write(&m, pa, &v, 4); }
static void wr16(uint64_t pa, uint16_t v) { hv_phys_write(&m, pa, &v, 2); }
static void wr8(uint64_t pa, uint8_t v) { hv_phys_write(&m, pa, &v, 1); }
static void wr64(uint64_t pa, uint64_t v) { hv_phys_write(&m, pa, &v, 8); }
static uint8_t *ram(uint64_t pa) { return hv_phys_ptr(&m, pa, 1); }

#define ICC(op0, op1, crn, crm, op2) ((op0) << 14 | (op1) << 11 | (crn) << 7 | (crm) << 3 | (op2))
#define ICC_IAR1 ICC(3, 0, 12, 12, 0)
#define ICC_EOIR1 ICC(3, 0, 12, 12, 1)
#define ICC_PMR ICC(3, 0, 4, 6, 0)
#define ICC_IGRPEN1 ICC(3, 0, 12, 12, 7)
#define ICC_SGI1R ICC(3, 0, 12, 11, 5)

static void test_gic(void) {
    HvGic *g = board.gic;
    check("GICD_TYPER ITLines", rd32(VMAPPLE_GIC_DIST + 4) & 0x1f, HV_GIC_NUM_IRQS / 32 - 1);
    check("GICD_PIDR2 arch rev", (rd32(VMAPPLE_GIC_DIST + 0xffe8) >> 4) & 0xf, 3);
    check("GICR_TYPER Last", (rd32(VMAPPLE_GIC_REDIST + 8) >> 4) & 1, 1);
    check("GICR_WAKER asleep at reset", rd32(VMAPPLE_GIC_REDIST + 0x14), 6);
    wr32(VMAPPLE_GIC_DIST, 3);
    wr32(VMAPPLE_GIC_REDIST + 0x14, 0);
    check("GICR_WAKER awake", rd32(VMAPPLE_GIC_REDIST + 0x14), 0);
    m.icc_write(&m, &cpu, ICC_PMR, 0xff);
    m.icc_write(&m, &cpu, ICC_IGRPEN1, 1);

    /* SPI 33 (UART), level, group 1, priority 0x80 */
    wr32(VMAPPLE_GIC_DIST + 0x84, 1u << 1);
    wr32(VMAPPLE_GIC_DIST + 0x104, 1u << 1);
    wr8(VMAPPLE_GIC_DIST + 0x400 + 33, 0x80);
    check("ISENABLER1 reads back", rd32(VMAPPLE_GIC_DIST + 0x104) & 2, 2);
    hv_gicv3_set_irq(g, 33, 1);
    check("level SPI raises IRQ", m.percpu[0].irq_line, 1);
    check("ISPENDR1 shows it", (rd32(VMAPPLE_GIC_DIST + 0x204) >> 1) & 1, 1);
    check("IAR1 = 33", m.icc_read(&m, &cpu, ICC_IAR1), 33);
    check("active: line drops", m.percpu[0].irq_line, 0);
    check("nothing else pending", m.icc_read(&m, &cpu, ICC_IAR1), 1023);
    m.icc_write(&m, &cpu, ICC_EOIR1, 33);
    check("still-high level re-pends after EOI", m.percpu[0].irq_line, 1);
    hv_gicv3_set_irq(g, 33, 0);
    check("level low: no IRQ", m.percpu[0].irq_line, 0);

    /* PMR masks; a higher-priority interrupt preempts a running one. */
    wr32(VMAPPLE_GIC_DIST + 0x84, 3u << 1);
    wr32(VMAPPLE_GIC_DIST + 0x104, 1u << 2);
    wr8(VMAPPLE_GIC_DIST + 0x400 + 34, 0x40);
    m.icc_write(&m, &cpu, ICC_PMR, 0x80);
    hv_gicv3_set_irq(g, 33, 1);
    check("priority 0x80 masked by PMR 0x80", m.percpu[0].irq_line, 0);
    m.icc_write(&m, &cpu, ICC_PMR, 0xff);
    check("unmasked", m.icc_read(&m, &cpu, ICC_IAR1), 33);
    hv_gicv3_set_irq(g, 34, 1);
    check("higher priority preempts", m.percpu[0].irq_line, 1);
    check("IAR1 = 34", m.icc_read(&m, &cpu, ICC_IAR1), 34);
    m.icc_write(&m, &cpu, ICC_EOIR1, 34);
    hv_gicv3_set_irq(g, 34, 0);
    m.icc_write(&m, &cpu, ICC_EOIR1, 33);
    hv_gicv3_set_irq(g, 33, 0);

    /* Edge SPI: one pulse, one interrupt. */
    wr32(VMAPPLE_GIC_DIST + 0xc08, 2u << 2);  /* ICFGR2: INTID 33 edge */
    hv_gicv3_set_irq(g, 33, 1);
    hv_gicv3_set_irq(g, 33, 0);
    check("edge latched", m.icc_read(&m, &cpu, ICC_IAR1), 33);
    m.icc_write(&m, &cpu, ICC_EOIR1, 33);
    check("edge consumed", m.percpu[0].irq_line, 0);
    wr32(VMAPPLE_GIC_DIST + 0xc08, 0);

    /* SGI 5 to ourselves (redistributor bank) */
    wr32(VMAPPLE_GIC_REDIST + 0x10000 + 0x80, 1u << 5);
    wr32(VMAPPLE_GIC_REDIST + 0x10000 + 0x100, 1u << 5);
    m.icc_write(&m, &cpu, ICC_SGI1R, 5ull << 24 | 1);
    check("SGI to self", m.icc_read(&m, &cpu, ICC_IAR1), 5);
    m.icc_write(&m, &cpu, ICC_EOIR1, 5);
    check("ICENABLER1 clears", (wr32(VMAPPLE_GIC_DIST + 0x184, 6), rd32(VMAPPLE_GIC_DIST + 0x104) & 6), 0);
}

static int make_disk(const char *path, uint64_t size, uint8_t salt) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    static uint8_t buf[4096];
    for (uint64_t off = 0; off < size; off += sizeof buf) {
        for (size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)((off + i) / 512 * 7 + i + salt);
        if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) return -1;
    }
    close(fd);
    return 0;
}

static void test_simple_devices(void) {
    /* cfg region */
    check("cfg version", rd32(VMAPPLE_CONFIG + 0), 2);
    check("cfg nr_cpus", rd32(VMAPPLE_CONFIG + 4), 1);
    uint64_t rs = 0;
    hv_phys_read(&m, VMAPPLE_CONFIG + 0x20, &rs, 8);
    check("cfg ram_size", rs, RAM_SIZE);
    char soc[20];
    for (int i = 0; i < 19; i++) soc[i] = (char)rd8(VMAPPLE_CONFIG + 0x584 + i);
    check("cfg soc_name", memcmp(soc, "Apple M1 (Virtual)", 19), 0);
    check("cfg mac_en0", rd8(VMAPPLE_CONFIG + 0x40 + 5), 0x56);
    uint32_t r1 = rd32(VMAPPLE_CONFIG + 0x38), r2 = rd32(VMAPPLE_CONFIG + 0x38);
    check("cfg rnd changes on every read", r1 != r2, 1);
    wr32(VMAPPLE_CONFIG + 0x3ac, 0x290001);
    check("cfg scratch is writable", rd32(VMAPPLE_CONFIG + 0x3ac), 0x290001);

    /* PL031 */
    uint32_t t = rd32(VMAPPLE_RTC);
    check("RTC within 2 s of host time", (uint64_t)((int64_t)t - (int64_t)time(NULL) + 2) <= 4, 1);
    wr32(VMAPPLE_RTC + 8, 1000000);
    check("RTC load", rd32(VMAPPLE_RTC) - 1000000 <= 2, 1);
    check("RTC PeriphID0", rd32(VMAPPLE_RTC + 0xfe0), 0x31);
    wr32(VMAPPLE_RTC + 0x10, 1);
    wr32(VMAPPLE_RTC + 4, rd32(VMAPPLE_RTC)); /* match now */
    check("RTC alarm on SPI 2", board.gic->level[32 + VMAPPLE_IRQ_RTC], 1);
    wr32(VMAPPLE_RTC + 0x1c, 1);
    check("RTC alarm cleared", board.gic->level[32 + VMAPPLE_IRQ_RTC], 0);

    /* PL011 receive side */
    wr32(VMAPPLE_UART + 0x38, 1u << 4);  /* IMSC: RX */
    check("UART RX empty", (rd32(VMAPPLE_UART + 0x18) >> 4) & 1, 1);
    hv_pl011_receive(board.uart, 'Z');
    check("UART RX line", board.gic->level[32 + VMAPPLE_IRQ_UART], 1);
    check("UART DR", rd32(VMAPPLE_UART), 'Z');
    check("UART RX line drops", board.gic->level[32 + VMAPPLE_IRQ_UART], 0);
    wr32(VMAPPLE_UART + 0x38, 0);
}

static void test_bdif(HvDisk *root, HvDisk *aux) {
    /* request at RAM+0x1000: sector cmd, data, retval */
    uint64_t base = VMAPPLE_MEM;
    uint64_t req = base + 0x1000, sec = base + 0x2000, data = base + 0x3000, ret = base + 0x4000;
    uint32_t sector[4] = {0, 0, 3, 0};
    memcpy(ram(sec), sector, 16);
    uint8_t r[48] = {0};
    uint64_t a;
    uint32_t l, f;
    a = sec; l = 16; f = 0; memcpy(r, &a, 8); memcpy(r + 8, &l, 4); memcpy(r + 12, &f, 4);
    a = data; l = 1024; f = 0x00030001; memcpy(r + 16, &a, 8); memcpy(r + 24, &l, 4); memcpy(r + 28, &f, 4);
    a = ret; l = 1; f = 0; memcpy(r + 32, &a, 8); memcpy(r + 40, &l, 4); memcpy(r + 44, &f, 4);
    memcpy(ram(req), r, 48);
    check("bdif status", rd32(VMAPPLE_BDOOR), 1);
    check("bdif root capacity", rd32(VMAPPLE_BDOOR + 0x420), root->size / 512);
    check("bdif aux capacity", rd32(VMAPPLE_BDOOR + 0x10000 + 0x420), aux->size / 512);
    uint64_t original_size = root->size;
    root->size = 96ull << 30;
    check("bdif expanded root capacity", rd32(VMAPPLE_BDOOR + 0x420), (96ull << 30) / 512);
    root->size = original_size;
    for (int which = 0; which < 2; which++) {
        HvDisk *d = which ? aux : root;
        ram(ret)[0] = 0xee;
        wr64(VMAPPLE_BDOOR + (which ? 0x10000 : 0) + 0x408, req);
        static uint8_t want[1024];
        hv_disk_read(d, 3 * 512, want, 1024);
        check(which ? "bdif aux read ok" : "bdif root read ok", ram(ret)[0], 0);
        check(which ? "bdif aux data" : "bdif root data", memcmp(ram(data), want, 1024), 0);
    }

    /* The 27.3 upgrade firmware reads this asset in one request. */
    const uint32_t large_length = 285216768;
    const uint64_t disk_offset = 4ull << 20;
    const uint64_t large_data = base + (32ull << 20);
    const uint8_t marker = 0xa7;
    check("large boot disk fixture", ftruncate(root->fd, (off_t)(disk_offset + large_length)), 0);
    root->size = disk_offset + large_length;
    check("large boot asset first marker", pwrite(root->fd, &marker, 1, (off_t)disk_offset), 1);
    check("large boot asset last marker", pwrite(root->fd, &marker, 1, (off_t)(root->size - 1)), 1);
    sector[2] = (uint32_t)(disk_offset / 512);
    memcpy(ram(sec), sector, sizeof sector);
    memcpy(r + 16, &large_data, sizeof large_data);
    memcpy(r + 24, &large_length, sizeof large_length);
    memcpy(ram(req), r, sizeof r);
    ram(ret)[0] = 0xee;
    wr64(VMAPPLE_BDOOR + 0x408, req);
    check("bdif large boot asset read", ram(ret)[0], 0);
    check("bdif large read first byte", ram(large_data)[0], marker);
    check("bdif large read last byte", ram(large_data)[large_length - 1], marker);

    uint64_t invalid_buffer = base + RAM_SIZE - 1024;
    memcpy(r + 16, &invalid_buffer, sizeof invalid_buffer);
    memcpy(ram(req), r, sizeof r);
    wr64(VMAPPLE_BDOOR + 0x408, req);
    check("bdif rejects large read outside guest RAM", ram(ret)[0], 1);
    check("restore boot disk fixture", ftruncate(root->fd, (off_t)original_size), 0);
    root->size = original_size;
}

/* A small virtio driver, as a guest would do it. */
static uint64_t find_slot(uint16_t vendor, uint16_t device, int nth) {
    for (int s = 0; s < 32; s++) {
        uint32_t id = rd32(VMAPPLE_PCIE_ECAM + ((uint64_t)s << 15));
        if (id == ((uint32_t)device << 16 | vendor) && nth-- == 0) return (uint64_t)s;
    }
    return ~0ull;
}

static void setup_queue(uint64_t bar, uint64_t qr, unsigned q) {
    memset(ram(qr), 0, 0x4000);
    wr16(bar + 0x16, (uint16_t)q);
    wr16(bar + 0x18, 16);
    wr64(bar + 0x20, qr);
    wr64(bar + 0x28, qr + 0x1000);
    wr64(bar + 0x30, qr + 0x2000);
    wr16(bar + 0x1c, 1);
}

static uint64_t setup_virtio_features(int slot, uint64_t bar, uint64_t ring, uint32_t low) {
    uint64_t cfg = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
    wr32(cfg + 0x20, 0xffffffff);
    check("BAR4 size 16 KB, 64-bit", rd32(cfg + 0x20), 0xffffc004);
    wr32(cfg + 0x20, (uint32_t)bar);
    wr32(cfg + 0x24, 0);
    wr16(cfg + 0x04, 0x6); /* memory, bus master */
    /* walk the capabilities to the common config */
    uint8_t cap = rd8(cfg + 0x34);
    int found = 0;
    while (cap) {
        if (rd8(cfg + cap) == 0x09 && rd8(cfg + cap + 3) == 1 && rd8(cfg + cap + 4) == 4) found = 1;
        cap = rd8(cfg + cap + 1);
    }
    check("virtio common cfg capability", found, 1);
    wr8(bar + 0x14, 0);
    wr8(bar + 0x14, 1 | 2); /* ACKNOWLEDGE, DRIVER */
    wr32(bar + 0x00, 1);
    check("VERSION_1 offered", rd32(bar + 0x04) & 1, 1);
    wr32(bar + 0x08, 0);
    wr32(bar + 0x0c, low);
    wr32(bar + 0x08, 1);
    wr32(bar + 0x0c, 1);
    wr8(bar + 0x14, 1 | 2 | 8);
    check("FEATURES_OK", rd8(bar + 0x14) & 8, 8);
    for (int q = 0; q < 2; q++) setup_queue(bar, ring + (uint64_t)q * 0x4000, q);
    wr8(bar + 0x14, 1 | 2 | 8 | 4);
    return ring;
}

static uint64_t setup_virtio(int slot, uint64_t bar, uint64_t ring) {
    return setup_virtio_features(slot, bar, ring, 0);
}

static void put_desc(uint64_t table, int i, uint64_t addr, uint32_t len, uint16_t flags, uint16_t next) {
    uint8_t *d = ram(table + 16u * i);
    memcpy(d, &addr, 8);
    memcpy(d + 8, &len, 4);
    memcpy(d + 12, &flags, 2);
    memcpy(d + 14, &next, 2);
}

static void offer(uint64_t ring, uint16_t head) {
    uint16_t *avail = (uint16_t *)ram(ring + 0x1000);
    avail[2 + avail[1] % 16] = head;
    avail[1]++;
}

static uint16_t used_idx(uint64_t ring) {
    return ((uint16_t *)ram(ring + 0x2000))[1];
}

static void test_sound_wakes(void) {
    HvVirtioSnd *d = board.snd;
    if (!d) return;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x500000, ring = VMAPPLE_MEM + 0x1400000;
    setup_virtio(d->vio.pci.slot, bar, ring);
    ring += 0x8000;
    setup_queue(bar, ring, 2); /* transmit queue */
    uint64_t data = ring + 0x4000, status = data + HV_VSND_RING + 0x4000;
    uint32_t first = HV_VSND_RING - 4096;
    put_desc(ring, 0, data, first + 4, 1, 1);
    put_desc(ring, 1, status, 8, 2, 0);
    put_desc(ring, 2, data + HV_VSND_RING, 8192 + 4, 1, 3);
    put_desc(ring, 3, status + 8, 8, 2, 0);
    offer(ring, 0);
    offer(ring, 2);
    wr16(bar + 0x3008, 2);
    check("only first sound buffer fits", d->xfers, 1);

    int interval = m.stats_interval;
    m.stats_interval = 1;
    uint64_t wakes = m.stats.kick_src[3];
    static uint8_t out[HV_VSND_RING];
    check("partial audio pull", hv_virtio_snd_pull(d, out, 2048), 2048);
    check("early pull lets CPU sleep", m.stats.kick_src[3], wakes);
    hv_virtio_snd_pull(d, out, 2048);
    check("enough room for waiting audio wakes CPU", m.stats.kick_src[3], wakes + 1);
    hv_virtio_snd_poll(d);
    check("second sound buffer copied", d->xfers, 2);
    check("refill returns no buffer early", used_idx(ring), 0);
    hv_virtio_snd_pull(d, out, first - 4097);
    check("one byte before completion lets CPU sleep", m.stats.kick_src[3], wakes + 1);
    hv_virtio_snd_pull(d, out, 1);
    hv_virtio_snd_poll(d);
    check("completed first sound buffer", used_idx(ring), 1);
    check("completion woke CPU", m.stats.kick_src[3], wakes + 2);
    hv_virtio_snd_pull(d, out, 8192);
    hv_virtio_snd_poll(d);
    check("completed second sound buffer", used_idx(ring), 2);
    check("empty pull", hv_virtio_snd_pull(d, out, 8), 0);
    check("empty pull lets CPU sleep", m.stats.kick_src[3], wakes + 3);
    put_desc(ring, 4, data, 4, 1, 5); /* stream header with no PCM */
    put_desc(ring, 5, status + 16, 8, 2, 0);
    offer(ring, 4);
    wr16(bar + 0x3008, 2);
    check("empty sound buffer needs no further render", m.stats.kick_src[3], wakes + 4);
    hv_virtio_snd_poll(d);
    check("empty sound buffer returned", used_idx(ring), 3);
    m.stats_interval = interval;
}

static void test_virtio_blk(HvDisk *aux) {
    int slot = (int)find_slot(0x106b, 0x1a00, 0);
    check("Apple virtio-blk (aux) enumerated", slot != (int)~0u, 1);
    if (slot < 0 || slot >= 32) return;
    check("class: SCSI storage", rd32(VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15) + 8) >> 8, 0x010000);
    /* Walk the capabilities as AppleVirtIO's transport does: vendor data, cfg_type 9, vendor 0x106b. */
    {
        uint64_t c = VMAPPLE_PCIE_ECAM + ((uint64_t)slot << 15);
        int found = 0;
        for (uint8_t at = rd8(c + 0x34); at; at = rd8(c + at + 1)) {
            if (rd8(c + at) != 0x09 || rd8(c + at + 3) != 9) continue;
            uint16_t vend = (uint16_t)(rd8(c + at + 4) | rd8(c + at + 5) << 8);
            if (vend == 0x106b && rd8(c + at + 2) >= 6 + 8 && (rd8(c + at + 6) & 1)) found = 1;
        }
        check("Apple vendor data says: not inline-encrypted", found, 1);
    }
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x100000;
    uint64_t ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x100000);
    check("blk capacity", rd32(bar + 0x2000), (uint32_t)(aux->size / 512));
    check("apple type in max_secure_erase_sectors", rd32(bar + 0x2000 + 60), HV_VBLK_AUX);

    uint64_t hdr = VMAPPLE_MEM + 0x200000, data = hdr + 0x1000, status = hdr + 0x3000;
    /* read sectors 5-6 */
    uint32_t h[4] = {0, 0, 5, 0};
    memcpy(ram(hdr), h, 16);
    put_desc(ring, 0, hdr, 16, 1, 1);
    put_desc(ring, 1, data, 1024, 1 | 2, 2);
    put_desc(ring, 2, status, 1, 2, 0);
    ram(status)[0] = 0xff;
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    static uint8_t want[1024];
    hv_disk_read(aux, 5 * 512, want, 1024);
    check("blk read completed", used_idx(ring), 1);
    check("blk read status", ram(status)[0], 0);
    check("blk read data", memcmp(ram(data), want, 1024), 0);
    int line = 32 + VMAPPLE_IRQ_PCIE + slot;
    check("INTx raised", board.gic->level[line], 1);
    check("ISR", rd8(bar + 0x1000), 1);
    check("ISR read drops INTx", board.gic->level[line], 0);

    /* write sector 9, then read it back from the file */
    h[0] = 1;
    h[2] = 9;
    memcpy(ram(hdr), h, 16);
    for (int i = 0; i < 512; i++) ram(data)[i] = (uint8_t)(i ^ 0x5a);
    put_desc(ring, 3, hdr, 16, 1, 4);
    put_desc(ring, 4, data, 512, 1, 5);
    put_desc(ring, 5, status, 1, 2, 0);
    offer(ring, 3);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    uint8_t back[512];
    hv_disk_read(aux, 9 * 512, back, 512);
    check("blk write status", ram(status)[0], 0);
    check("blk write reached the file", memcmp(back, ram(data), 512), 0);

    /* Apple barrier, then an unknown type */
    h[0] = 0x10000;
    memcpy(ram(hdr), h, 16);
    put_desc(ring, 6, hdr, 16, 1, 7);
    put_desc(ring, 7, status, 1, 2, 0);
    offer(ring, 6);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    check("Apple barrier OK", ram(status)[0], 0);
    h[0] = 77;
    memcpy(ram(hdr), h, 16);
    offer(ring, 6);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk); /* requests complete on the worker thread */
    check("unknown request UNSUPP", ram(status)[0], 2);
    check("four requests used", used_idx(ring), 4);

    /* The last buffer can hold both payload and status. Leave gaps so a read
       into the wrong guest page or beyond the status byte is visible. */
    h[0] = 0;
    h[2] = 5;
    memcpy(ram(hdr), h, sizeof h);
    const uint64_t pages[] = {data + 0x8000, data + 0x10000, data + 0x6000};
    const uint32_t parts[] = {301, 366, 357};
    put_desc(ring, 0, hdr, 16, 1, 1);
    for (int i = 0; i < 3; i++) {
        memset(ram(pages[i] - 1), 0xaa, parts[i] + 3);
        put_desc(ring, i + 1, pages[i], parts[i] + (i == 2), i == 2 ? 2 : 3, i + 2);
    }
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("scattered read completed", used_idx(ring), 5);
    check("scattered read used length", rd32(ring + 0x2000 + 8 + 4 * 8), 1025);
    for (int i = 0, pos = 0; i < 3; i++) {
        check("scattered read data", memcmp(ram(pages[i]), want + pos, parts[i]), 0);
        check("scattered read leading guard", ram(pages[i] - 1)[0], 0xaa);
        check("scattered read trailing guard", ram(pages[i])[parts[i] + (i == 2)], 0xaa);
        pos += parts[i];
    }
    check("scattered read inline status", ram(pages[2])[parts[2]], 0);

    h[0] = 1;
    h[2] = 12;
    memcpy(ram(hdr), h, sizeof h);
    for (int i = 0; i < 3; i++)
        put_desc(ring, i + 1, pages[i], parts[i], 1, i + 2);
    put_desc(ring, 4, status, 1, 2, 0);
    ram(status)[0] = 0xff;
    offer(ring, 0);
    wr16(bar + 0x3000, 0);
    hv_virtio_blk_drain(board.aux_blk);
    check("scattered write status", ram(status)[0], 0);
    check("scattered write used length", rd32(ring + 0x2000 + 8 + 5 * 8), 1);
    uint8_t actual[1024];
    check("read scattered write back", hv_disk_read(aux, 12 * 512, actual, sizeof actual), 0);
    check("scattered write data", memcmp(actual, want, sizeof actual), 0);
    rd8(bar + 0x1000);
}

static void test_gpu_task_pages(void) {
    const uint64_t base = VMAPPLE_MEM + 0x1400000;
    const uint32_t page = (uint32_t)(base >> 14);
    uint32_t root_cmd[] = {0x38, 28, 1, 0, 0, 0, page + 1};
    memcpy(ram(base + 128), root_cmd, sizeof root_cmd);
    wr32(VMAPPLE_GFX + 0x1030, page);
    wr32(VMAPPLE_GFX + 0x1010, 128);
    wr32(VMAPPLE_GFX + 0x1004, 0x4000);
    wr32(VMAPPLE_GFX + 0x1008, sizeof root_cmd);

    uint32_t *root = (uint32_t *)ram(base + 0x4000), *top = (uint32_t *)ram(base + 0x8000);
    uint32_t *left = (uint32_t *)ram(base + 0xc000), *right = (uint32_t *)ram(base + 0x10000);
    root[0] = page + 2;
    root[1] = 2;
    top[0] = page + 3;
    top[1] = page + 4;
    left[4095] = (page + 5) | 0x80000000u;
    right[0] = 0;
    right[1] = page + 6;

    uint32_t saved[3], expected[] = {page + 5, 0, page + 6};
    hv_pvg_lite_task_pages(board.pvg, 0, 4095, 3, saved);
    check("GPU pages cross a leaf and preserve a hole", memcmp(saved, expected, sizeof saved), 0);
    left[4095] &= 0x7fffffffu;
    check("GPU mapping ignores flag changes", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 1);
    right[0] = page + 7;
    check("GPU mapping notices a filled hole", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 0);
    top[1] = 0;
    check("GPU mapping notices a removed leaf", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 0);
    saved[2] = 0;
    check("missing GPU leaf represents zero pages", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 1);
    uint32_t *outer = (uint32_t *)ram(base + 0x14000);
    outer[0] = (page + 2) | 0x80000000u;
    root[0] = page + 5;
    root[1] = 3;
    check("GPU mapping follows a third level", hv_pvg_lite_task_pages_match(board.pvg, 0, 4095, 3, saved), 1);
    root[1] = UINT32_MAX;
    hv_pvg_lite_task_pages(board.pvg, 0, 4095, 3, saved);
    check("invalid GPU root clears all pages", saved[0] | saved[1] | saved[2], 0);
}

static void test_mouse_report(void) {
    HvVirtioInput *mouse = board.mouse;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x400000;
    uint64_t q = setup_virtio(mouse->vio.pci.slot, bar, VMAPPLE_MEM + 0x1200000);
    uint64_t data = q + 0x8000;
    const HvInputEvent events[] = {
        {HV_EV_REL, HV_REL_X, (uint32_t)-5}, {HV_EV_REL, HV_REL_Y, 7}, {HV_EV_SYN, 0, 0}
    };
    for (int i = 0; i < 3; i++) put_desc(q, i, data + 8 * i, 8, 2, 0);
    offer(q, 0);
    hv_virtio_input_send_events(mouse, events, 3);
    hv_virtio_input_poll(mouse);
    check("mouse consumes available buffer", used_idx(q), 1);
    offer(q, 1);
    offer(q, 2);
    hv_virtio_input_poll(mouse);
    check("mouse finishes report when buffers return", used_idx(q), 3);
    check("mouse reports both axes followed by sync", memcmp(ram(data), events, sizeof events), 0);

    /* Stall the guest, then post fresh buffers. Horizontal input and a click must
       still arrive in order while repeated vertical input is being discarded. */
    const HvInputEvent click[] = {{HV_EV_KEY, HV_BTN_LEFT, 1}, {HV_EV_SYN, 0, 0}};
    const HvInputEvent stalled[] = {
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {HV_EV_REL, HV_REL_WHEEL, 1}, {HV_EV_SYN, 0, 0},
        {HV_EV_KEY, HV_BTN_LEFT, 1}, {HV_EV_SYN, 0, 0},
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {HV_EV_REL, HV_REL_HWHEEL, (uint32_t)-1}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_scroll_step(mouse, 0, 99);
    hv_virtio_input_send_events(mouse, click, 2);
    for (int i = 0; i < 1000; i++) hv_virtio_input_scroll_step(mouse, -5, 7);
    check("wheel stall retains one tick per axis and click", mouse->tail - mouse->head, 10);
    for (int i = 0; i < 10; i++) {
        put_desc(q, i, data + 8 * i, 8, 2, 0);
        offer(q, i);
    }
    hv_virtio_input_poll(mouse);
    check("guest received bounded wheel reports", used_idx(q), 13);
    check("wheel caps signed steps and preserves click order", memcmp(ram(data), stalled, sizeof stalled), 0);

    const HvInputEvent diagonal[] = {
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {HV_EV_REL, HV_REL_HWHEEL, 1},
        {HV_EV_REL, HV_REL_WHEEL, (uint32_t)-1}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_scroll_step(mouse, 42, -42);
    for (int i = 0; i < 5; i++) offer(q, i);
    hv_virtio_input_poll(mouse);
    check("guest can reverse after reading wheel", memcmp(ram(data), diagonal, sizeof diagonal), 0);
    check("guest consumed diagonal report", used_idx(q), 18);

    for (unsigned i = 0; i < HV_VINPUT_RING - 3; i++) hv_virtio_input_send(mouse, HV_EV_SYN, 0, 0);
    uint32_t before = mouse->tail;
    hv_virtio_input_scroll_step(mouse, 1, 0);
    check("no partial wheel report in a full ring", mouse->tail, before);
    check("wheel preserves existing input in a full ring", mouse->tail - mouse->head, HV_VINPUT_RING - 3);
    mouse->head = mouse->tail;
    rd8(bar + 0x1000);
}

static uint8_t sent[2048];
static uint32_t sent_len;
static void capture_tx(void *opaque, const uint8_t *frame, uint32_t len) {
    (void)opaque;
    memcpy(sent, frame, len < sizeof sent ? len : sizeof sent);
    sent_len = len;
}

/* Two in-order TCP segments with known IP and TCP checksums. The second ends a push. */
static void test_tcp_receive_offload(int slot, uint64_t bar, uint64_t ring, uint64_t buf) {
    static const uint8_t first[] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x08, 0x00, 0x45, 0x00, 0x00, 0x38, 0x00, 0x0a, 0x40, 0x00, 0x40, 0x06,
        0x22, 0xa6, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x04, 0x01,
        0x08, 0xae, 0x00, 0x00, 0x0b, 0xb8, 0x00, 0x00, 0x1f, 0x40, 0x50, 0x10,
        0x04, 0x00, 0x18, 0xc2, 0x00, 0x00, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66,
        0x67, 0x68, 0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f, 0x70
    };
    uint8_t second[] = {
        0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x02,
        0x08, 0x00, 0x45, 0x00, 0x00, 0x34, 0x00, 0x0b, 0x40, 0x00, 0x40, 0x06,
        0x22, 0xa9, 0x0a, 0x00, 0x02, 0x02, 0x0a, 0x00, 0x02, 0x0f, 0x04, 0x01,
        0x08, 0xae, 0x00, 0x00, 0x0b, 0xc8, 0x00, 0x00, 0x1f, 0x40, 0x50, 0x18,
        0x04, 0x00, 0xef, 0x87, 0x00, 0x00, 0x71, 0x72, 0x73, 0x74, 0x75, 0x76,
        0x77, 0x78, 0x79, 0x7a, 0x21, 0x21
    };
    const uint8_t *frames[] = {first, second};
    const uint32_t lens[] = {sizeof first, sizeof second};
    setup_virtio_features(slot, bar, ring, (1u << 1) | (1u << 7));
    check("driver negotiated receive offload", (board.net->vio.driver_features & 0x82) == 0x82, 1);

    /* One descriptor holds the virtio header and another holds the Ethernet frame. */
    put_desc(ring, 0, buf, 12, 3, 1);
    put_desc(ring, 1, buf + 0x1000, 512, 2, 0);
    offer(ring, 0);
    uint64_t prior = board.net->rx_bytes;
    uint64_t buffers = board.net->rx_buffers;
    check("two segments received", hv_virtio_net_receive_batch(board.net, frames, lens, 2), 2);
    check("one receive buffer used", used_idx(ring), 1);
    check("one completed receive chain", board.net->rx_buffers - buffers, 1);
    check("partial checksum and TCPv4", rd16(buf), 0x0101);
    check("receive header length", rd16(buf + 2), 54);
    check("first TCP payload size", rd16(buf + 4), 16);
    check("checksum start", rd16(buf + 6), 34);
    check("checksum offset", rd16(buf + 8), 16);
    check("one buffer chain", rd16(buf + 10), 1);
    const uint8_t *f = ram(buf + 0x1000);
    check("joined IPv4 length", f[16] * 256 + f[17], 68);
    check("last packet push retained", f[47], 0x18);
    check("combined TCP checksum seed", f[50] * 256 + f[51], 0x1847);
    check("combined payload", memcmp(f + 54, "abcdefghijklmnopqrstuvwxyz!!", 28), 0);
    check("original Ethernet byte count", board.net->rx_bytes - prior, sizeof first + sizeof second);

    put_desc(ring, 2, buf, 12 + sizeof first, 2, 0);
    offer(ring, 2);
    check("small receive buffer takes one packet", hv_virtio_net_receive_batch(board.net, frames, lens, 2), 1);
    check("small buffer gets ordinary header", rd16(buf), 0);

    second[sizeof second - 1] ^= 1;
    put_desc(ring, 3, buf, 512, 2, 0);
    offer(ring, 3);
    check("bad checksum ends a group", hv_virtio_net_receive_batch(board.net, frames, lens, 2), 1);
    check("ordinary packet still intact", memcmp(ram(buf + 12), first, sizeof first), 0);
}

/* One's complement sum of big-endian 16-bit words, folded. */
static uint32_t ones_sum(const uint8_t *p, uint32_t n, uint32_t sum) {
    for (uint32_t i = 0; i + 1 < n; i += 2) sum += (uint32_t)p[i] << 8 | p[i + 1];
    if (n & 1) sum += (uint32_t)p[n - 1] << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return sum;
}

/* A TCP or UDP checksum over IPv4 that checks out. */
static int l4_valid(const uint8_t *f, uint32_t len, uint32_t proto) {
    return ones_sum(f + 34, len - 34, ones_sum(f + 26, 8, proto + len - 34)) == 0xffff;
}

static void put_ipv4(uint8_t *f, uint8_t proto, uint16_t ip_len) {
    static const uint8_t eth[14] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x56, 0x08, 0x00};
    static const uint8_t addrs[8] = {10, 0, 2, 15, 93, 184, 216, 34};
    memcpy(f, eth, 14);
    f[14] = 0x45, f[16] = (uint8_t)(ip_len >> 8), f[17] = (uint8_t)ip_len, f[20] = 0x40, f[22] = 64, f[23] = proto;
    memcpy(f + 26, addrs, 8);
}

static void put_le16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }

/* The guest leaves its checksums (F_CSUM) and the cutting up of a TCP send (F_HOST_TSO4) to the device. The
   send goes on whole, its IPv4 length and header checksum and its TCP checksum made right for all of it. */
static void test_tcp_send_offload(int slot, uint64_t bar, uint64_t ring, uint64_t buf) {
    setup_virtio_features(slot, bar, ring, 1u | (1u << 11));
    check("driver negotiated send offload", (board.net->vio.driver_features & 0x801) == 0x801, 1);
    uint64_t txq = ring + 0x4000, joined = board.net->tx_joined, summed = board.net->tx_checksums;
    uint8_t *h = ram(buf), *f = h + 12;
    const uint32_t len = 54 + 1800;
    memset(h, 0, 12 + len);
    h[0] = 1, h[1] = 1; /* NEEDS_CSUM, GSO_TCPV4 */
    put_le16(h + 2, 54), put_le16(h + 4, 1000), put_le16(h + 6, 34), put_le16(h + 8, 16);
    put_ipv4(f, 6, 0); /* the length of one segment or none: the device sets it */
    f[34] = 0xc3, f[35] = 0x50, f[36] = 0x01, f[37] = 0xbb, f[41] = 7, f[46] = 0x50, f[47] = 0x18, f[48] = 0x08;
    f[50] = 0x12, f[51] = 0x34; /* not the checksum */
    for (uint32_t i = 0; i < 1800; i++) f[54 + i] = (uint8_t)(i * 7 + 3);
    put_desc(txq, 0, buf, 12 + len, 0, 0);
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("whole send handed on", sent_len, len);
    check("IPv4 length of the whole send", sent[16] * 256 + sent[17], len - 14);
    check("IPv4 header checksum", ones_sum(sent + 14, 20, 0), 0xffff);
    check("TCP checksum over the whole send", l4_valid(sent, len, 6), 1);
    check("payload untouched", sent[54 + 1799], (uint8_t)(1799 * 7 + 3));
    check("counted as many segments", board.net->tx_joined - joined, 1);

    const uint32_t ulen = 42 + 11;
    memset(h, 0, 12 + ulen);
    h[0] = 1;
    put_le16(h + 6, 34), put_le16(h + 8, 6);
    put_ipv4(f, 17, (uint16_t)(ulen - 14));
    f[34] = 0xd4, f[35] = 0x31, f[37] = 53, f[39] = (uint8_t)(ulen - 34), f[40] = 0xab;
    memcpy(f + 42, "hello world", 11);
    put_desc(txq, 1, buf, 12 + ulen, 0, 0);
    offer(txq, 1);
    wr16(bar + 0x3000 + 4, 1);
    check("UDP datagram handed on", sent_len, ulen);
    check("UDP checksum finished", l4_valid(sent, ulen, 17), 1);
    check("a single datagram joins nothing", board.net->tx_joined - joined, 1);
    check("both checksums finished here", board.net->tx_checksums - summed, 2);

    /* A frame the virtqueue pads past its IP datagram: the padding belongs to neither the
       pseudo-header's length nor the sum. A padded DHCP request (68 -> 67, two bytes here) and a
       54-byte ACK in Ethernet's 60-byte frame carry the checksum of the datagram they hold, and
       the padding is handed on as it came. */
    const uint32_t padded = ulen + 2;
    memset(h, 0, 12 + padded);
    h[0] = 1;
    put_le16(h + 6, 34), put_le16(h + 8, 6);
    put_ipv4(f, 17, (uint16_t)(ulen - 14));
    f[34] = 0x00, f[35] = 68, f[36] = 0x00, f[37] = 67;
    f[39] = (uint8_t)(ulen - 34), f[40] = 0xab;
    memcpy(f + 42, "hello world", 11);
    f[ulen] = 0xaa, f[ulen + 1] = 0xbb;
    put_desc(txq, 2, buf, 12 + padded, 0, 0);
    offer(txq, 2);
    wr16(bar + 0x3000 + 4, 1);
    check("padded UDP frame handed on whole", sent_len, padded);
    check("padded UDP checksum covers the datagram", l4_valid(sent, ulen, 17), 1);
    check("padding left as it came", sent[ulen] == 0xaa && sent[ulen + 1] == 0xbb, 1);
    check("DHCP request counted out", board.net->dhcp_tx, 1);

    const uint32_t ack = 54, ackframe = 60;
    memset(h, 0, 12 + ackframe);
    h[0] = 1;
    put_le16(h + 6, 34), put_le16(h + 8, 16);
    put_ipv4(f, 6, (uint16_t)(ack - 14));
    f[34] = 0xc3, f[35] = 0x50, f[36] = 0x01, f[37] = 0xbb, f[41] = 7, f[46] = 0x50, f[47] = 0x10, f[48] = 0x08;
    put_desc(txq, 3, buf, 12 + ackframe, 0, 0);
    offer(txq, 3);
    wr16(bar + 0x3000 + 4, 1);
    check("padded ACK handed on whole", sent_len, ackframe);
    check("padded ACK checksum covers its 40 bytes", l4_valid(sent, ack, 6), 1);

    /* The reply the other way (67 -> 68) is the DHCP packet counted in, and an ordinary UDP frame
       is not counted as one. */
    uint8_t reply[64];
    memset(reply, 0, sizeof reply);
    put_ipv4(reply, 17, 40);
    reply[34] = 0x00, reply[35] = 67, reply[36] = 0x00, reply[37] = 68, reply[39] = 20;
    put_desc(ring, 4, buf + 0x2000, 2048, 2, 0);
    offer(ring, 4);
    check("DHCP reply delivered", hv_virtio_net_receive(board.net, reply, 54), 1);
    check("DHCP reply counted in", board.net->dhcp_rx, 1);
    reply[35] = 69;
    put_desc(ring, 5, buf + 0x2000, 2048, 2, 0);
    offer(ring, 5);
    check("other UDP delivered", hv_virtio_net_receive(board.net, reply, 54), 1);
    check("other UDP not counted as DHCP", board.net->dhcp_rx, 1);
}

static void test_virtio_net(void) {
    int slot = (int)find_slot(0x1af4, 0x1041, 0);
    check("virtio-net enumerated", slot >= 0 && slot < 32, 1);
    if (slot < 0 || slot >= 32) return;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x200000;
    uint64_t ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x300000);
    check("net MAC in config", rd8(bar + 0x2000 + 5), 0x56);
    board.net->transmit = capture_tx;
    uint64_t rxq = ring, txq = ring + 0x4000, buf = VMAPPLE_MEM + 0x400000;
    /* transmit: 12-byte header + 60-byte frame */
    memset(ram(buf), 0, 12);
    for (int i = 0; i < 60; i++) ram(buf + 12)[i] = (uint8_t)i;
    put_desc(txq, 0, buf, 72, 0, 0);
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("TX frame length", sent_len, 60);
    check("TX frame bytes", sent[59], 59);
    check("TX byte count", board.net->tx_bytes, 60);
    check("TX completion interrupt", rd8(bar + 0x1000) & 1, 1);
    wr16(txq + 0x1000, 1); /* driver polls the TX used ring */
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("polled TX completion returned", used_idx(txq), 2);
    check("polled TX frame transmitted", board.net->tx_bytes, 120);
    check("polled TX skips interrupt", rd8(bar + 0x1000) & 1, 0);
    /* receive */
    uint8_t frame[64];
    for (int i = 0; i < 64; i++) frame[i] = (uint8_t)(0xa0 + i);
    check("RX with no buffer drops", hv_virtio_net_receive(board.net, frame, 64), 0);
    put_desc(rxq, 0, buf + 0x1000, 2048, 2, 0);
    offer(rxq, 0);
    wr16(bar + 0x3000, 0);
    check("RX delivered", hv_virtio_net_receive(board.net, frame, 64), 1);
    check("RX can interrupt while TX polls", rd8(bar + 0x1000) & 1, 1);
    wr16(txq + 0x1000, 0);
    offer(txq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("reenabled TX interrupts", rd8(bar + 0x1000) & 1, 1);
    check("RX bytes", memcmp(ram(buf + 0x1000 + 12), frame, 64), 0);
    uint32_t used_len;
    memcpy(&used_len, ram(rxq + 0x2000 + 8), 4);
    check("RX used length", used_len, 76);
    check("RX byte count", board.net->rx_bytes, 64);
    test_tcp_receive_offload(slot, bar, ring, buf);
    test_tcp_send_offload(slot, bar, ring, buf);
}

/* The memory balloon: a new target reaches the driver (config change interrupt), inflated 16 KB pages go back
   to the OS (with the RAM file under the board, as holes: they read as zero at once), a page with only some
   of its 4 KB quarters stays, a driver listing one page number per 16 KB page works too, and deflate counts. */
static void put_pfns(uint64_t buf, const uint32_t *pfn, int n) { memcpy(ram(buf), pfn, 4u * n); }

static void test_virtio_balloon(void) {
    int slot = (int)find_slot(0x1af4, 0x1045, 0);
    check("virtio-balloon enumerated (HV_BALLOON)", slot >= 0 && slot < 32, 1);
    if (slot < 0 || slot >= 32 || !board.balloon) return;
    HvVirtioBalloon *b = board.balloon;
    check("balloon uses anonymous RAM", b->ram_fd == -1, 1);
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x300000;
    uint64_t ring = setup_virtio(slot, bar, VMAPPLE_MEM + 0x1000000);
    uint64_t inq = ring, deq = ring + 0x4000, list = VMAPPLE_MEM + 0x1800000, pages = VMAPPLE_MEM + 0x2000000;
    rd8(bar + 0x1000); /* clear the ISR */
    hv_virtio_balloon_set_target(b, 1 << 20);
    hv_virtio_balloon_poll(b);
    check("num_pages in 4 KB pages", rd32(bar + 0x2000), 256);
    check("config change in the ISR", rd8(bar + 0x1000) & 2, 2);
    /* three 16 KB pages of 0x5a: the first and third listed whole, the second missing a quarter */
    memset(ram(pages), 0x5a, 3 * 0x4000);
    uint32_t p0 = (uint32_t)(pages >> 12);
    uint32_t pfn[11] = {p0, p0 + 1, p0 + 2, p0 + 3, p0 + 4, p0 + 5, p0 + 7, p0 + 8, p0 + 9, p0 + 10, p0 + 11};
    put_pfns(list, pfn, 11);
    put_desc(inq, 0, list, 44, 0, 0);
    offer(inq, 0);
    wr16(bar + 0x3000, 0);
    check("inflate element used", used_idx(inq), 1);
    check("two whole pages given back", b->given_back, 2);
    check("the page missing a quarter kept", b->partial, 1);
    /* A give-back's zeros are guaranteed to a read only for file-backed RAM (F_PUNCHHOLE, then
       MS_INVALIDATE). Anonymous RAM is marked MADV_FREE_REUSABLE, whose pages keep their bytes
       until the kernel reclaims them -- which is the point, giving them back is offering them --
       so a read here says nothing about whether the give-back happened. */
    if (b->ram_fd >= 0) {
        check("given-back page reads zero", rd32(pages), 0);
        check("given-back page's end reads zero", rd32(pages + 0x3ffc), 0);
        check("third page reads zero", rd32(pages + 0x8000), 0);
    }
    check("kept page keeps its bytes", rd8(pages + 0x4000), 0x5a);
    /* a driver that lists one page number per 16 KB page (quarter 0 only) */
    memset(ram(pages + 0xc000), 0x77, 2 * 0x4000);
    uint32_t whole[2] = {p0 + 12, p0 + 16};
    put_pfns(list, whole, 2);
    put_desc(inq, 1, list, 8, 0, 0);
    offer(inq, 1);
    wr16(bar + 0x3000, 0);
    check("one number per 16 KB page: both given back", b->given_back, 4);
    if (b->ram_fd >= 0) check("...and read zero", rd8(pages + 0x10000) | rd8(pages + 0xc000), 0);
    /* the driver says how much it holds */
    wr32(bar + 0x2000 + 4, 256);
    check("actual read back", hv_virtio_balloon_actual(b), 1 << 20);
    check("num_pages stays the host's", (wr32(bar + 0x2000, 7), rd32(bar + 0x2000)), 256);
    /* deflate the first page */
    put_pfns(list, pfn, 4);
    put_desc(deq, 0, list, 16, 0, 0);
    offer(deq, 0);
    wr16(bar + 0x3000 + 4, 1);
    check("deflate element used", used_idx(deq), 1);
    check("deflated page taken back", b->taken_back, 1);
    check("page numbers outside RAM ignored", b->out_of_ram, 0);
    /* anonymous RAM (the phone's): pages are marked reusable */
    HvVirtioBalloon *a = hv_virtio_balloon_create(&m, board.pcie, board.ram, VMAPPLE_MEM, RAM_SIZE, -1);
    int aslot = (int)find_slot(0x1af4, 0x1045, 1);
    uint64_t abar = VMAPPLE_PCIE_MMIO + 0x380000;
    uint64_t aring = setup_virtio(aslot, abar, VMAPPLE_MEM + 0x1100000);
    put_pfns(list + 0x1000, pfn, 4);
    put_desc(aring, 0, list + 0x1000, 16, 0, 0);
    offer(aring, 0);
    wr16(abar + 0x3000, 0);
    check("anonymous: page given back", a->given_back, 1);
    check("anonymous: madvise did not fail", a->failed, 0);
}

/* big-endian helpers of the vtpv wire (devices/vtdec_wire.c), for the request built below */
static void be32_bytes(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

static uint32_t be32_val(const char *s) {
    return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 | (uint32_t)(uint8_t)s[2] << 8 |
           (uint32_t)(uint8_t)s[3];
}

/* The video decoder's device (HV_VTDEC): Apple's PCI ID (106b:1a03), a virtio device that answers
   the guest's vtpv messages (the status in the element's writable slot, the reply built for
   queue 1's receive buffers), and raises its interrupt. */
static void test_virtio_vtdec(void) {
    int slot = (int)find_slot(0x106b, 0x1a03, 0);
    check("video decoder enumerated (HV_VTDEC)", slot >= 0 && slot < 32, 1);
    if (slot < 0 || slot >= 32 || !board.vtdec) return;
    HvVtdec *d = board.vtdec;
    uint64_t bar = VMAPPLE_PCIE_MMIO + 0x600000;
    uint64_t ring = VMAPPLE_MEM + 0x1c00000;
    uint64_t buf = VMAPPLE_MEM + 0x1e00000;
    setup_virtio(slot, bar, ring);
    setup_queue(bar, ring + 0x4000, 1); /* queue 1: the receive buffers */
    check("vtdec config starts zero", rd32(bar + 0x2000), 0);
    check("vtdec counted the config read", d->reads, 1);
    check("vtdec keeps a config write", (wr32(bar + 0x2000 + 8, 7), rd32(bar + 0x2000 + 8)), 7);
    check("vtdec counted the config write", d->writes, 1);
    for (int i = 0; i < 32; i++) ram(buf)[i] = (uint8_t)(0x40 + i);
    put_desc(ring, 0, buf, 32, 0, 0);
    offer(ring, 0);
    rd8(bar + 0x1000);
    wr16(bar + 0x3000, 0);
    check("vtdec takes the message", used_idx(ring), 1);
    check("vtdec writes nothing back without a status slot", rd32(ring + 0x2000 + 8), 0);
    check("vtdec raises its interrupt", rd8(bar + 0x1000) & 1, 1);
    check("vtdec counts the notify", d->notifies, 1);
    check("vtdec answers malformed with no slot", d->refused, 1);
    /* an unreadable message with a status slot: the status (-19093, malformed) written into it */
    put_desc(ring, 1, buf + 0x1000, 64, 2, 0);
    offer(ring, 1);
    wr16(bar + 0x3000, 0);
    check("vtdec takes a writable buffer", used_idx(ring), 2);
    check("vtdec writes the malformed status", ram(buf + 0x1000)[0], 0xff);
    check("vtdec's status is big-endian", ram(buf + 0x1000)[2], 0xb5);
    check("vtdec's status value", ram(buf + 0x1000)[3], 0x6b);
    /* a decs request: the message (header + ,ver) read, the status written, the reply built and
       waiting for a receive buffer of queue 1 */
    uint8_t *msg = ram(buf + 0x2000);
    be32_bytes(msg, 48), memcpy(msg + 4, "vtpv", 4), memcpy(msg + 8, "decs", 4);
    be32_bytes(msg + 12, 1);
    memset(msg + 16, 0x27, 16);
    for (int i = 0; i < 8; i++) msg[32 + i] = (uint8_t)(100 >> (8 * (7 - i)));
    be32_bytes(msg + 48, 20), memcpy(msg + 52, "para", 4), be32_bytes(msg + 56, be32_val(",ver"));
    memcpy(msg + 60, "=u32", 4), be32_bytes(msg + 64, 6);
    put_desc(ring, 2, buf + 0x2000, 68, 1, 3);
    put_desc(ring, 3, buf + 0x2100, 4, 2, 0);
    offer(ring, 2);
    wr16(bar + 0x3000, 0);
    check("vtdec answers decs", used_idx(ring), 3);
    check("vtdec answers decs with a status", rd32(ring + 0x2000 + 4 + 8 * 2 + 4), 4);
    check("vtdec's decs status is no error", rd32(buf + 0x2100), 0);
    check("vtdec answered one request", d->answered, 1);
    check("vtdec built the decs reply", d->replies, 1);
    check("vtdec's reply waits for a receive buffer", d->sent, 0);
    check("vtdec's reply is in the outbox", d->out_n, 1);
    /* queue 1's receive buffer takes it: the reply's header is there, and the device's interrupt
       says so. Queue 1's own rings are 0x4000 on from queue 0's: its descriptors at +0x4000, its
       avail ring at +0x5000 and its used ring at +0x6000. */
    uint64_t q1 = ring + 0x4000;
    uint64_t rx = buf + 0x4000;
    put_desc(q1, 0, rx, 4096, 2, 0);
    offer(q1, 0);
    wr16(bar + 0x3000 + 4, 0); /* queue 1 */
    check("vtdec sent the reply into a receive buffer", d->sent, 1);
    check("vtdec's outbox is empty again", d->out_n, 0);
    check("the reply's header atom is in queue 1's buffer", be32_val((const char *)ram(rx)), 48);
    check("the reply is a vtpv atom", memcmp(ram(rx) + 4, "vtpv", 4), 0);
    check("the reply carries decs", memcmp(ram(rx) + 8, "decs", 4), 0);
    check("the reply is flagged a reply to the guest", be32_val((const char *)ram(rx) + 12), 4);
    check("the reply's UUID is the request's", ram(rx)[16], 0x27);
    check("the reply's identifier is the request's", be32_val((const char *)ram(rx) + 32), 0);
    check("the reply's identifier's low word", be32_val((const char *)ram(rx) + 36), 100);
    check("the reply took the receive buffer", used_idx(q1), 1);
    check("the reply's length was recorded with it", rd32(q1 + 0x2000 + 8) > 48, 1);

    /* a message the guest splits: the first fragment says more follow (identifier 421), the last
       carries the identifier the guest's send waits on (422). The pieces are joined and answered
       once, and the reply carries the last fragment's identifier — a real sample buffer arrives
       this way. */
    {
        uint8_t *f1 = ram(buf + 0x8000), *f2 = ram(buf + 0x9000);
        be32_bytes(f1, 48), memcpy(f1 + 4, "vtpv", 4), memcpy(f1 + 8, "dfrm", 4);
        be32_bytes(f1 + 12, 0x10); /* MORE_FRAGMENTS, no reply expected yet */
        memset(f1 + 16, 0x66, 16);
        for (int i = 0; i < 8; i++) f1[32 + i] = (uint8_t)(421 >> (8 * (7 - i)));
        be32_bytes(f1 + 48, 20), memcpy(f1 + 52, "para", 4), be32_bytes(f1 + 56, be32_val(",frm"));
        memcpy(f1 + 60, "=s64", 4), be32_bytes(f1 + 64, 0);
        be32_bytes(f2, 48), memcpy(f2 + 4, "vtpv", 4), memcpy(f2 + 8, "dfrm", 4);
        be32_bytes(f2 + 12, 0x1); /* the last: this one expects the reply */
        memset(f2 + 16, 0x66, 16);
        for (int i = 0; i < 8; i++) f2[32 + i] = (uint8_t)(422 >> (8 * (7 - i)));
        be32_bytes(f2 + 48, 20), memcpy(f2 + 52, "para", 4), be32_bytes(f2 + 56, be32_val(",dfl"));
        memcpy(f2 + 60, "=u32", 4), be32_bytes(f2 + 64, 0);
        put_desc(ring, 4, buf + 0x8000, 68, 0, 0);
        be32_bytes(ram(buf + 0xa000), 0);
        put_desc(ring, 5, buf + 0x9000, 68, 1, 6); /* then a 4-byte writable status slot */
        put_desc(ring, 6, buf + 0xa000, 4, 2, 0);
        put_desc(q1, 1, rx + 0x2000, 4096, 2, 0);
        offer(ring, 4);
        wr16(bar + 0x3000, 0);
        check("vtdec kept the first fragment's parameters", d->frag_len, 20);
        check("vtdec counts its fragments", d->fragments, 1);
        check("vtdec answered nothing of a fragment alone", d->answered, 1);
        offer(ring, 5);
        wr16(bar + 0x3000, 0);
        /* the whole message answered: no session of that UUID, so session-not-found in the slot */
        check("the joined message was answered", d->refused, 3);
        check("the fragment was consumed", d->frag_len, 0);
        /* a frame with no session gives no reply: the slot carries the status alone */
        check("the joined message's status is session-not-found",
              (int32_t)be32_val((const char *)ram(buf + 0xa000)), -19094);

        /* a message larger than 64 KiB in one element: a 4K frame's sample buffer arrives in
           many readable segments (here 13 × 16384). It is read whole; no session of that UUID,
           so session-not-found, not malformed. */
        {
            const uint32_t body = 200000;
            uint32_t total = 48 + 24 + 20 + 16 + body; /* header, ,frm, ,dfl, ,sbf */
            uint8_t *big = ram(buf + 0x30000);
            memset(big, 0, total);
            be32_bytes(big + 0, 48), memcpy(big + 4, "vtpv", 4), memcpy(big + 8, "dfrm", 4);
            be32_bytes(big + 12, 1);
            memset(big + 16, 0x77, 16);
            for (int i = 0; i < 8; i++) big[32 + i] = (uint8_t)(900 >> (8 * (7 - i)));
            be32_bytes(big + 48, 24), memcpy(big + 52, "para", 4), be32_bytes(big + 56, be32_val(",frm"));
            memcpy(big + 60, "=s64", 4), be32_bytes(big + 64, 0), be32_bytes(big + 68, 1);
            be32_bytes(big + 72, 20), memcpy(big + 76, "para", 4), be32_bytes(big + 80, be32_val(",dfl"));
            memcpy(big + 84, "=u32", 4), be32_bytes(big + 88, 0);
            be32_bytes(big + 92, 16 + body), memcpy(big + 96, "para", 4);
            be32_bytes(big + 100, be32_val(",sbf")), memcpy(big + 104, "=sbf", 4);
            for (int i = 0; i < 16; i++) be32_bytes(big + 128 + i, 999); /* noise the decoder won't read */
            for (int i = 0; i < 12; i++)
                put_desc(ring, 2 + i, buf + 0x30000 + (uint32_t)i * 16384, 16384, 1, (uint16_t)(3 + i));
            /* the last readable chains to a 4-byte status slot (the queue's size is 16) */
            put_desc(ring, 14, buf + 0x30000 + 12 * 16384, total - 12 * 16384, 1, 15);
            put_desc(ring, 15, buf + 0x60000, 4, 2, 0);
            offer(ring, 2);
            wr16(bar + 0x3000, 0);
            check("vtdec read the whole 200 KB message", (int32_t)be32_val((const char *)ram(buf + 0x60000)),
                  -19094);
            check("vtdec refused it as session-not-found", d->refused, 4);
        }
        /* the guest's Dbuf answer begins with a 48-byte "subs" atom before the header; it is
           skipped, the reply read, and with no session of that UUID nothing is done with it */
        {
            uint8_t *a = ram(buf + 0x70000);
            memset(a, 0, 160);
            be32_bytes(a, 48), memcpy(a + 4, "subs", 4);
            be32_bytes(a + 8, 0), be32_bytes(a + 12, 562); /* the first word, 562 */
            be32_bytes(a + 48, 48), memcpy(a + 52, "vtpv", 4), memcpy(a + 56, "Dbuf", 4);
            be32_bytes(a + 60, 8); /* REPLY_TO_HOST */
            memset(a + 64, 0x88, 16);
            for (int i = 0; i < 8; i++) a[80 + i] = (uint8_t)(901 >> (8 * (7 - i)));
            be32_bytes(a + 96, 20), memcpy(a + 100, "para", 4), be32_bytes(a + 104, be32_val(",err"));
            memcpy(a + 108, "=s32", 4), be32_bytes(a + 112, 0);
            be32_bytes(a + 116, 32), memcpy(a + 120, "para", 4), be32_bytes(a + 124, be32_val(",uui"));
            memcpy(a + 128, "=uui", 4), memset(a + 132, 0x99, 16);
            put_desc(ring, 2, buf + 0x70000, 148, 0, 0);
            put_desc(ring, 3, buf + 0x71000, 4, 2, 0);
            offer(ring, 2);
            wr16(bar + 0x3000, 0);
            check("vtdec skipped the subs atom and read the answer", d->answered, 2);
            check("vtdec took the answer's status as no error",
                  (int32_t)be32_val((const char *)ram(buf + 0x71000)), 0);
        }

        /* the guest's surface: the picture is written into the element's writable segments past
           the 4-byte status slot, laid out as Dpba's attributes lay a buffer out (x420, rows on
           512 bytes, the luma plane at 4096, the chroma plane right after the luma's rows) */
        {
            uint8_t pixels[32 * 2 * 16 + 16 * 4 * 8]; /* a 32x16 x420 picture, tight rows */
            for (int i = 0; i < 32 * 16; i++) {
                pixels[i * 2] = (uint8_t)(i * 7 + 3);
                pixels[i * 2 + 1] = (uint8_t)(1 + (i >> 8));
            }
            for (int i = 0; i < 16 * 8; i++) {
                pixels[32 * 2 * 16 + i * 4] = (uint8_t)(i * 5 + 1);
                pixels[32 * 2 * 16 + i * 4 + 1] = (uint8_t)(2 + (i >> 7));
                pixels[32 * 2 * 16 + i * 4 + 2] = (uint8_t)(i * 3 + 2);
                pixels[32 * 2 * 16 + i * 4 + 3] = (uint8_t)(3 + (i >> 7));
            }
            HvVtdecPicture pic;
            memset(&pic, 0, sizeof pic);
            pic.luma = pixels, pic.luma_pitch = 32 * 2;
            pic.chroma = pixels + 32 * 2 * 16, pic.chroma_pitch = 16 * 4;
            pic.width = 32, pic.height = 16;
            pic.fourcc = VT_FOURCC('x', '4', '2', '0');
            HvVtdecSurfaceLayout small, wide;
            hv_vtdec_surface_layout(32, 16, hv_vtdec_frame_row_alignment(16), &small);
            check("surface layout: rows of 512 bytes", small.pitch, 512);
            check("surface layout: the luma plane at 4096", small.luma_at, 4096);
            check("surface layout: the chroma plane after the luma's rows", small.chroma_at, 4096 + 512 * 16);
            check("surface layout: 8 chroma rows", small.chroma_rows, 8);
            check("surface layout: 16 KB of surface", small.length, 16384);
            hv_vtdec_surface_layout(240, 135, hv_vtdec_frame_row_alignment(135), &wide);
            check("surface layout: 135 rows on 4 KB", wide.pitch, 4096);
            check("surface layout: 68 chroma rows", wide.chroma_rows, 68);
            uint64_t surf = buf + 0x100000; /* the 4-byte slot, then the surface's runs */
            memset(ram(surf), 0xee, 4);
            memset(ram(surf + 0x1000), 0xee, 0x1000); /* the surface's first page */
            memset(ram(surf + 0x5000), 0xee, 0x3000); /* then the rest, 12 KB */
            memset(ram(surf + 0x8000), 0xee, 64);     /* a guard past the runs */
            HvVirtqElem e;
            memset(&e, 0, sizeof e);
            e.head = 31;
            e.nseg = 3;
            e.seg[0] = (HvVirtqSeg){surf, 4, 1};               /* the status slot */
            e.seg[1] = (HvVirtqSeg){surf + 0x1000, 0x1000, 1}; /* the surface's first page */
            e.seg[2] = (HvVirtqSeg){surf + 0x5000, 0x3000, 1}; /* then the rest, 12 KB */
            check("a picture is written into the lent surface",
                  hv_vtdec_write_surface(&d->vio, &e, &pic, &small, NULL, 0), 1);
            check("the status slot stays as it was", ram(surf)[0], 0xee);
            int wrong = 0;
            for (uint64_t at = 0; at < 16384; at++) {
                uint8_t want = 0xee;
                if (at >= 4096 && at < 4096 + 512 * 16) {
                    uint64_t row = (at - 4096) / 512, col = (at - 4096) % 512;
                    if (col < 32 * 2) want = pixels[row * 32 * 2 + col];
                } else if (at >= small.chroma_at && at < small.chroma_at + 512 * 8) {
                    uint64_t row = (at - small.chroma_at) / 512, col = (at - small.chroma_at) % 512;
                    if (col < 16 * 4) want = pixels[32 * 2 * 16 + row * 16 * 4 + col];
                }
                uint8_t got = at < 4096 ? ram(surf + 0x1000)[at] : ram(surf + 0x5000)[at - 4096];
                if (got != want) wrong++;
            }
            check("the surface carries the picture, its padding and first page untouched", wrong, 0);
            check("nothing is written past the surface's runs", ram(surf + 0x8000)[0], 0xee);
            /* a tile's region: 16x8 samples at (8, 8) in the surface, its chroma 8x4 pairs at
               (4, 4) */
            memset(ram(surf), 0xee, 4);
            memset(ram(surf + 0x1000), 0xee, 0x1000);
            memset(ram(surf + 0x5000), 0xee, 0x3000);
            HvVtdecRegion region = {0, 0, 16, 8, 8, 8};
            check("a tile's region is written into the surface",
                  hv_vtdec_write_surface(&d->vio, &e, &pic, &small, &region, 0), 1);
            wrong = 0;
            for (uint64_t at = 0; at < 16384; at++) {
                uint8_t want = 0xee;
                if (at >= 4096 && at < 4096 + 512 * 16) {
                    uint64_t row = (at - 4096) / 512, col = (at - 4096) % 512;
                    if (row >= 8 && row < 16 && col >= 16 && col < 48)
                        want = pixels[(row - 8) * 64 + (col - 16)];
                } else if (at >= small.chroma_at && at < small.chroma_at + 512 * 8) {
                    uint64_t row = (at - small.chroma_at) / 512, col = (at - small.chroma_at) % 512;
                    if (row >= 4 && row < 8 && col >= 16 && col < 48)
                        want = pixels[32 * 2 * 16 + (row - 4) * 64 + (col - 16)];
                }
                uint8_t got = at < 4096 ? ram(surf + 0x1000)[at] : ram(surf + 0x5000)[at - 4096];
                if (got != want) wrong++;
            }
            check("the tile's region writes only its part of the picture", wrong, 0);
            /* a surface too small for the picture: nothing is written, and 0 is answered */
            e.nseg = 2;
            e.seg[1].len = 0x1000;
            memset(ram(surf + 0x1000), 0xee, 0x1000);
            check("a surface too small for the picture is not written",
                  hv_vtdec_write_surface(&d->vio, &e, &pic, &small, NULL, 0), 0);
            wrong = 0;
            for (int i = 0; i < 0x1000; i++)
                if (ram(surf + 0x1000)[i] != 0xee) wrong++;
            check("nothing is written into the small surface", wrong, 0);
            /* no surface lent: only the 4-byte slot */
            e.nseg = 1;
            check("no surface lent: not written",
                  hv_vtdec_write_surface(&d->vio, &e, &pic, &small, NULL, 0), 0);
        }

        /* the guest's lent surface: its "subs" atom names its IOSurface ID, the PVG mapper's
           mapping id; the mapper's descriptor gives its pages and layout (here 8x4 444f, 96
           bytes in one 16 KB page), and the x420 picture is converted into them */
        {
            const uint64_t tab = VMAPPLE_MEM + 0x2200000; /* the mapper's table page */
            const uint64_t descp = tab + 0x4000;          /* descriptors 0..15, 1 KB each */
            const uint64_t list = descp + 0x4000;          /* the surface's page list */
            const uint64_t pages = list + 0x4000;          /* the surface's one 16 KB page */
            uint8_t pixels[8 * 2 * 4 + 4 * 4 * 2];
            memset(pixels, 0, sizeof pixels);
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 8; x++) {
                    uint16_t v = (uint16_t)((x < 4 ? 940 : 64) << 6);
                    memcpy(pixels + (y * 8 + x) * 2, &v, 2);
                }
            for (uint32_t i = 0; i < 4 * 2; i++) {
                uint16_t c = (uint16_t)(512 << 6);
                memcpy(pixels + 64 + i * 4, &c, 2);
                memcpy(pixels + 64 + i * 4 + 2, &c, 2);
            }
            HvVtdecPicture pic;
            memset(&pic, 0, sizeof pic);
            pic.luma = pixels, pic.luma_pitch = 16;
            pic.chroma = pixels + 64, pic.chroma_pitch = 16;
            pic.width = 8, pic.height = 4;
            pic.fourcc = VT_FOURCC('x', '4', '2', '0');
            memset(ram(tab), 0, 0x4000);
            uint32_t entry = (uint32_t)(descp >> 12) | 1;
            memcpy(ram(tab), &entry, 4); /* mapping 12: table entry 0, descriptor 12 */
            uint8_t *desc = ram(descp + 12 * 0x400);
            memset(desc, 0, 0x400);
            uint32_t list_word = (uint32_t)(list >> 12) | 1;
            uint32_t fourcc = VT_FOURCC('4', '4', '4', 'f'), first = 0;
            uint64_t alloc = 96, w = 8, h = 4, row = 8;
            memcpy(desc, &list_word, 4), memcpy(desc + 4, &fourcc, 4);
            memcpy(desc + 0x18, &alloc, 8), memcpy(desc + 0x20, &w, 8), memcpy(desc + 0x28, &h, 8);
            memcpy(desc + 0x30, &row, 8), memcpy(desc + 0x60, &first, 4);
            desc[0x3e] = 2;
            uint64_t off0 = 0, size0 = 32, w0 = 8, h0 = 4, row0 = 8;
            memcpy(desc + 0x80 + 8, &off0, 8), memcpy(desc + 0x80 + 0x18, &size0, 8);
            memcpy(desc + 0x80 + 0x20, &w0, 8), memcpy(desc + 0x80 + 0x28, &h0, 8);
            memcpy(desc + 0x80 + 0x30, &row0, 8);
            uint64_t off1 = 32, size1 = 64, w1 = 8, h1 = 4, row1 = 16;
            memcpy(desc + 0x100 + 8, &off1, 8), memcpy(desc + 0x100 + 0x18, &size1, 8);
            memcpy(desc + 0x100 + 0x20, &w1, 8), memcpy(desc + 0x100 + 0x28, &h1, 8);
            memcpy(desc + 0x100 + 0x30, &row1, 8);
            uint32_t page_entry = (uint32_t)(pages >> 12) | 1;
            memcpy(ram(list), &page_entry, 4);
            wr64(VMAPPLE_IOSFC + 0x1010, tab); /* the mapper's descriptor table */
            memset(ram(pages), 0xee, 0x4000);
            check("the lent surface is in the PVG mapper's pages",
                  hv_vtdec_write_lent(d, 12, &pic, NULL, 0), 1);
            int wrong = 0;
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 8; x++) {
                    if (ram(pages)[y * 8 + x] != (x < 4 ? 255 : 0)) wrong++;
                    if (ram(pages)[32 + y * 16 + x * 2] != 128 ||
                        ram(pages)[32 + y * 16 + x * 2 + 1] != 128)
                        wrong++;
                }
            check("the picture is converted into the 444f surface's page", wrong, 0);
            check("nothing past the surface's 96 bytes is written", ram(pages)[96], 0xee);
            check("a surface the mapper has not (mapping 13) is not written",
                  hv_vtdec_write_lent(d, 13, &pic, NULL, 0), 0);
        }
    }
}

/* FIPS-197 appendix C.1: AES-128, key 000102..0f, plaintext 00112233..ff. */
static void test_aes(void) {
    const uint64_t fifo = VMAPPLE_AES_1 + 0x200, src = VMAPPLE_MEM + 0x500000, dst = src + 0x100;
    static const uint8_t pt[16] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
                                   0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    static const uint8_t ct[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
                                   0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    memcpy(ram(src), pt, 16);
    check("aes status at reset", rd32(VMAPPLE_AES_1 + 0x0c), 0x3f80);
    wr32(fifo, 1u << 28 | 1u << 20); /* KEY: context 0, AES-128, encrypt, ECB */
    for (int i = 0; i < 4; i++) wr32(fifo, 0x03020100u + 0x04040404u * (uint32_t)i);
    wr32(fifo, 5u << 28 | 16); /* DATA: 16 bytes */
    wr32(fifo, 0);
    wr32(fifo, (uint32_t)src);
    wr32(fifo, (uint32_t)dst);
    check("aes-128 ECB known answer", memcmp(ram(dst), ct, 16), 0);
    wr32(VMAPPLE_AES_1 + 0x1c, 1u << 5);
    wr32(fifo, 8u << 28 | 1u << 27 | 0x42); /* FLAG with interrupt */
    check("aes flag raises SPI 0x12", board.gic->level[32 + VMAPPLE_IRQ_AES], 1);
    check("aes flag info", rd32(VMAPPLE_AES_1 + 0x30), 0x42);
    wr32(VMAPPLE_AES_1 + 0x18, 1u << 5);
    check("aes interrupt cleared", board.gic->level[32 + VMAPPLE_IRQ_AES], 0);
    wr32(VMAPPLE_AES_2 + 0, 2);
    wr32(VMAPPLE_AES_2 + 0, 4);
    check("aes2 keeps the last value written", rd32(VMAPPLE_AES_2 + 0), 4);
    check("aes2 answers zero for a word never written", rd32(VMAPPLE_AES_2 + 0x10), 0);
    /* The ring the panic dump prints keeps the commands as they arrived (every word), the register
       accesses and the interrupt line: the last events of the two pages, without a trace env var. */
    {
        int cmd_words = 0, aes2_write = 0, irq_line = 0;
        for (uint32_t i = 0; i < board.aes->ring_len; i++) {
            const HvAesEvent *e = &board.aes->ring[i];
            if (e->kind == 'C' && e->w[0] == (5u << 28 | 16) && e->n == 4) cmd_words = 1;
            if (e->kind == 'W' && e->off == 0x10000 && e->w[0] == 4) aes2_write = 1;
            if (e->kind == 'I' && e->w[0] == 1) irq_line = 1;
        }
        check("aes ring holds the DATA command's four words", cmd_words, 1);
        check("aes ring holds the aes2 write", aes2_write, 1);
        check("aes ring holds the interrupt line raised", irq_line, 1);
    }
    /* NIST SP 800-38A F.2.1: AES-128-CBC, two blocks. The IV the engine keeps after a job is the
       last ciphertext block, the chaining value the guest reads back with STORE_IV, not the IV the
       job started with: a driver that saves it after one chunk and resumes the chain from it on the
       next is right only if the engine leaves it there. QEMU's model never updated it. */
    {
        static const uint32_t cbc_key[4] = {0x16157e2b, 0xa6d2ae28, 0x8815f7ab, 0x3c4fcf09};
        static const uint8_t cbc_pt[32] = {
            0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
            0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51};
        static const uint8_t cbc_ct[32] = {
            0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46, 0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d,
            0x50, 0x86, 0xcb, 0x9b, 0x50, 0x72, 0x19, 0xee, 0x95, 0xdb, 0x11, 0x3a, 0x91, 0x76, 0x78, 0xb2};
        const uint64_t src2 = VMAPPLE_MEM + 0x500400, dst2 = src2 + 0x100, ivdst = src2 + 0x200;
        memcpy(ram(src2), cbc_pt, 32);
        wr32(fifo, 2u << 28); /* IV: context 0 */
        for (int i = 0; i < 4; i++) wr32(fifo, 0x03020100u + 0x04040404u * (uint32_t)i);
        wr32(fifo, 1u << 28 | 1u << 20 | 1u << 16); /* KEY: context 0, AES-128, encrypt, CBC */
        for (int i = 0; i < 4; i++) wr32(fifo, cbc_key[i]);
        wr32(fifo, 5u << 28 | 32); /* DATA: 32 bytes in one CBC job */
        wr32(fifo, 0);
        wr32(fifo, (uint32_t)src2);
        wr32(fifo, (uint32_t)dst2);
        check("aes-128 CBC two-block known answer", memcmp(ram(dst2), cbc_ct, 32), 0);
        wr32(fifo, 6u << 28); /* STORE_IV: context 0 */
        wr32(fifo, (uint32_t)ivdst);
        check("aes CBC STORE_IV carries the last ciphertext block", memcmp(ram(ivdst), cbc_ct + 16, 16), 0);

        /* Decrypt the same blocks in place: the STORE_IV the driver makes after the job is the
           input's last ciphertext block, taken before the output overwrites the input. */
        wr32(fifo, 2u << 28); /* IV: context 0 back to the test's IV */
        for (int i = 0; i < 4; i++) wr32(fifo, 0x03020100u + 0x04040404u * (uint32_t)i);
        wr32(fifo, 1u << 28 | 1u << 16); /* KEY: context 0, AES-128, decrypt, CBC */
        for (int i = 0; i < 4; i++) wr32(fifo, cbc_key[i]);
        memcpy(ram(dst2), cbc_ct, 32); /* src == dst: in place */
        wr32(fifo, 5u << 28 | 32); /* DATA: 32 bytes */
        wr32(fifo, 0);
        wr32(fifo, (uint32_t)dst2);
        wr32(fifo, (uint32_t)dst2);
        check("aes-128 CBC decrypts to the plaintext", memcmp(ram(dst2), cbc_pt, 32), 0);
        wr32(fifo, 6u << 28); /* STORE_IV: context 0 */
        wr32(fifo, (uint32_t)ivdst);
        check("aes CBC STORE_IV after decrypt is the input's last block", memcmp(ram(ivdst), cbc_ct + 16, 16), 0);
    }
    hv_aes_dump_panic(board.aes);
    check("aes panic dump runs once", board.aes->panic_dumped, 1);
}

static char uart_out[128];
static int uart_n;
static void capture_uart(void *opaque, uint8_t c) {
    (void)opaque;
    if (uart_n < (int)sizeof uart_out - 1) uart_out[uart_n++] = (char)c;
}

/* Reset the GIC to a clean state for the fast-path scenarios (runtime fields stay). */
static void gic_clean(void) {
    HvGic *g = board.gic;
    g->ctlr = 0;
    for (int c = 0; c < HV_MAX_CPUS; c++) {
        memset(&g->cpu[c], 0, sizeof g->cpu[0]);
        g->cpu[c].edge = 0xffffu;
        g->cpu[c].running = 0x100;
        g->cpu[c].waker = 6;
    }
    memset(g->group, 0, sizeof g->group);
    memset(g->grpmod, 0, sizeof g->grpmod);
    memset(g->enabled, 0, sizeof g->enabled);
    memset(g->latch, 0, sizeof g->latch);
    memset(g->level, 0, sizeof g->level);
    memset(g->active, 0, sizeof g->active);
    memset(g->priority, 0, sizeof g->priority);
    memset(g->edge, 0, sizeof g->edge);
    memset(g->route, 0, sizeof g->route);
    memset(g->spi_on, 0, sizeof g->spi_on);
    hv_gicv3_update(g);
}

static void gic_ready(void) {
    HvGic *g = board.gic;
    g->ctlr = 2; /* EnableGrp1 */
    g->cpu[0].pmr = 0xff;
    g->cpu[0].igrpen1 = 1;
    g->cpu[0].group1 = 0xffffffffu;
    g->cpu[0].waker = 0;
}

static void gic_priv(int id, uint8_t prio) {
    HvGicCpu *k = &board.gic->cpu[0];
    k->enabled |= 1u << id;
    k->priority[id] = prio;
    k->latch |= 1u << id;
}

static void gic_spi(int id, uint8_t prio, int group) {
    HvGic *g = board.gic;
    g->group[id] = (uint8_t)group;
    g->enabled[id] = 1;
    g->priority[id] = prio;
    g->route[id] = 0; /* CPU 0 */
    g->spi_on[id / 64] |= 1ull << (id % 64);
    g->latch[id] = 1;
}

/* Run one of the single-instruction ICC programs through the JIT and report its helper counts. */
static int run_gic_prog(const TestProgram *p, uint64_t seed, uint64_t x0, uint64_t *mrs, uint64_t *msr) {
    static HvCpu init;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, seed, VMAPPLE_MEM + 0x10000);
    init.x[0] = x0;
    m.stats_interval = 1000000;
    HvStats before, after;
    hv_stats_total(&m, &before);
    int rc = run_jit(&m, p, &init, &cpu, NULL);
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    *mrs = after.helper[HV_OP_MRS] - before.helper[HV_OP_MRS];
    *msr = after.helper[HV_OP_MSR] - before.helper[HV_OP_MSR];
    return rc;
}

/* Edge cases of hv_gic_fast_entry: priority ties and nesting, shared SPI fallback and ties,
   PMR masking, group-0 fallback and EOImode. */
static void fast_icc_vectors(HvCpu *cpu) {
    cpu->vbar_el1 = (uint64_t)(uintptr_t)p_icc_vectors;
    cpu->daif = 0; /* IRQ unmasked: the EOI's exit_req must be taken */
}

static void test_gic_fast_paths(void) {
    static const TestProgram iar = TEST_PROGRAM(p_icc_iar1), eoi = TEST_PROGRAM(p_icc_eoir1);
    static const TestProgram iar0 = TEST_PROGRAM(p_icc_iar0), eoi0 = TEST_PROGRAM(p_icc_eoir0);
    HvGic *g = board.gic;
    HvGicCpu *k = &g->cpu[0];
    uint64_t mrs, msr;

    /* A priority tie picks the lower INTID, the running priority masks an equal one, and
       the EOI exposing it raises the line again. */
    gic_clean();
    gic_ready();
    gic_priv(5, 0x80);
    gic_priv(20, 0x80);
    hv_gicv3_update(g);
    check("fast ICC tie: line up", m.percpu[0].irq_line, 1);
    if (run_gic_prog(&iar, 20, 0, &mrs, &msr) == 0) {
        check("fast ICC tie: IAR lower INTID", cpu.x[2], 5);
        check("fast ICC tie: 0 MRS", mrs, 0);
        check("fast ICC tie: active 5", k->active & (1u << 5), 1u << 5);
        check("fast ICC tie: latch 5 cleared", k->latch & (1u << 5), 0);
        check("fast ICC tie: depth 1", k->depth, 1);
        check("fast ICC tie: running 0x80", k->running, 0x80);
        check("fast ICC tie: line masked by running", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }
    if (run_gic_prog(&eoi, 21, 5, &mrs, &msr) == 0) {
        check("fast ICC tie EOI: 0 MSR", msr, 0);
        check("fast ICC tie EOI: active cleared", k->active & (1u << 5), 0);
        check("fast ICC tie EOI: depth 0", k->depth, 0);
        check("fast ICC tie EOI: running idle", k->running, 0x100);
        check("fast ICC tie EOI: line repends", m.percpu[0].irq_line, 1);
        check("fast ICC tie EOI: mov x3", cpu.x[3], 5);
    } else {
        failures++;
    }
    if (run_gic_prog(&iar, 22, 0, &mrs, &msr) == 0) {
        check("fast ICC tie: second INTID", cpu.x[2], 20);
        check("fast ICC tie: 0 MRS second", mrs, 0);
        check("fast ICC tie: line down active", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }
    run_gic_prog(&eoi, 23, 20, &mrs, &msr);

    /* Nesting: a higher-priority interrupt (lower number) preempts, and EOI restores the
       running priority of the one beneath it. */
    gic_clean();
    gic_ready();
    gic_priv(21, 0x40);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 24, 0, &mrs, &msr) == 0) {
        check("fast ICC nest: first acked", cpu.x[2], 21);
        check("fast ICC nest: running 0x40", k->running, 0x40);
        check("fast ICC nest: 0 MRS", mrs, 0);
    } else {
        failures++;
    }
    gic_priv(22, 0x20);
    gic_priv(20, 0x80);
    hv_gicv3_update(g);
    check("fast ICC nest: line up for higher", m.percpu[0].irq_line, 1);
    if (run_gic_prog(&iar, 25, 0, &mrs, &msr) == 0) {
        check("fast ICC nest: nested ack", cpu.x[2], 22);
        check("fast ICC nest: depth 2", k->depth, 2);
        check("fast ICC nest: running 0x20", k->running, 0x20);
        check("fast ICC nest: 0 MRS nested", mrs, 0);
    } else {
        failures++;
    }
    if (run_gic_prog(&eoi, 26, 22, &mrs, &msr) == 0) {
        check("fast ICC nest EOI: 0 MSR", msr, 0);
        check("fast ICC nest EOI: depth 1", k->depth, 1);
        check("fast ICC nest EOI: running restored 0x40", k->running, 0x40);
        check("fast ICC nest EOI: active 21 kept", k->active & (1u << 21), 1u << 21);
        check("fast ICC nest EOI: active 22 clear", k->active & (1u << 22), 0);
        check("fast ICC nest EOI: 20 still masked", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }
    if (run_gic_prog(&eoi, 27, 21, &mrs, &msr) == 0) {
        check("fast ICC nest EOI2: depth 0", k->depth, 0);
        check("fast ICC nest EOI2: running idle", k->running, 0x100);
        check("fast ICC nest EOI2: line exposes 20", m.percpu[0].irq_line, 1);
    } else {
        failures++;
    }

    /* A higher-priority shared SPI is acknowledged and EOI'd by the fast path too; a
       private tie stays with the private interrupt and no shared SPI is touched. */
    gic_clean();
    gic_ready();
    gic_priv(27, 0x80);
    gic_spi(33, 0x20, 1);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 28, 0, &mrs, &msr) == 0) {
        check("fast ICC SPI: 0 MRS", mrs, 0);
        check("fast ICC SPI: SPI acknowledged", cpu.x[2], 33);
        check("fast ICC SPI: SPI active", g->active[33], 1);
        check("fast ICC SPI: depth 1", k->depth, 1);
        check("fast ICC SPI: running 0x20", k->running, 0x20);
        check("fast ICC SPI: line down active", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }
    if (run_gic_prog(&eoi, 29, 33, &mrs, &msr) == 0) {
        check("fast ICC SPI EOI: 0 MSR", msr, 0);
        check("fast ICC SPI EOI: SPI deactivated", g->active[33], 0);
        check("fast ICC SPI EOI: private line repends", m.percpu[0].irq_line, 1);
        check("fast ICC SPI EOI: depth 0", k->depth, 0);
    } else {
        failures++;
    }
    gic_clean();
    gic_ready();
    gic_priv(27, 0x40);
    gic_spi(33, 0x40, 1);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 30, 0, &mrs, &msr) == 0) {
        check("fast ICC SPI tie: private wins", cpu.x[2], 27);
        check("fast ICC SPI tie: 0 MRS", mrs, 0);
        check("fast ICC SPI tie: shared untouched", g->active[33], 0);
        check("fast ICC SPI tie: private active", k->active & (1u << 27), 1u << 27);
    } else {
        failures++;
    }
    gic_clean();
    gic_ready();
    gic_priv(27, 0x40);
    gic_spi(33, 0x80, 1);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 31, 0, &mrs, &msr) == 0) {
        check("fast ICC SPI lower: private wins", cpu.x[2], 27);
        check("fast ICC SPI lower: 0 MRS", mrs, 0);
    } else {
        failures++;
    }

    /* Two shared SPIs: acknowledging the best refreshes the CPU's cache to the
       other one, and its EOI makes the remaining one visible and acknowledged. */
    gic_clean();
    gic_ready();
    gic_spi(33, 0x40, 1);
    gic_spi(34, 0x80, 1);
    g->route[34] = 0xff; /* an Aff0 beyond ncpus routes to CPU 0 */
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 38, 0, &mrs, &msr) == 0) {
        check("fast ICC SPI queue: first acked", cpu.x[2], 33);
        check("fast ICC SPI queue: 0 MRS first", mrs, 0);
        check("fast ICC SPI queue: cache moves to 34", k->spi_best, (0x80ull << 16) | 34);
        check("fast ICC SPI queue: line masked by running", m.percpu[0].irq_line, 0);
        if (run_gic_prog(&eoi, 39, 33, &mrs, &msr) == 0) {
            check("fast ICC SPI queue EOI: 0 MSR", msr, 0);
            check("fast ICC SPI queue EOI: line repends", m.percpu[0].irq_line, 1);
            if (run_gic_prog(&iar, 40, 0, &mrs, &msr) == 0) {
                check("fast ICC SPI queue: second acked", cpu.x[2], 34);
                check("fast ICC SPI queue: 0 MRS second", mrs, 0);
                check("fast ICC SPI queue: active 34", g->active[34], 1);
                check("fast ICC SPI queue: cache cleared", k->spi_best, 0);
            } else {
                failures++;
            }
        } else {
            failures++;
        }
    } else {
        failures++;
    }

    /* A level-triggered shared SPI with an IRM route repends after EOI,
       refreshed by the fast path. */
    gic_clean();
    gic_ready();
    g->group[35] = 1;
    g->enabled[35] = 1;
    g->level[35] = 1;
    g->priority[35] = 0x60;
    g->route[35] = 1ull << 31; /* IRM: any CPU (CPU 0 here) */
    g->spi_on[35 / 64] |= 1ull << (35 % 64);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 41, 0, &mrs, &msr) == 0) {
        check("fast ICC SPI level: acked", cpu.x[2], 35);
        check("fast ICC SPI level: 0 MRS", mrs, 0);
        check("fast ICC SPI level: line down active", m.percpu[0].irq_line, 0);
        if (run_gic_prog(&eoi, 42, 35, &mrs, &msr) == 0) {
            check("fast ICC SPI level EOI: 0 MSR", msr, 0);
            check("fast ICC SPI level EOI: repends line", m.percpu[0].irq_line, 1);
            check("fast ICC SPI level EOI: cache has 35", k->spi_best, (0x60ull << 16) | 35);
        } else {
            failures++;
        }
    } else {
        failures++;
    }

    /* A shared SPI deactivated under EOImode=1 keeps its active bit and line. */
    gic_clean();
    gic_ready();
    gic_spi(36, 0x40, 1);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 43, 0, &mrs, &msr) == 0 && cpu.x[2] == 36) {
        k->icc_ctlr = 2;
        if (run_gic_prog(&eoi, 44, 36, &mrs, &msr) == 0) {
            check("fast ICC SPI EOImode: 0 MSR", msr, 0);
            check("fast ICC SPI EOImode: stays active", g->active[36], 1);
            check("fast ICC SPI EOImode: stack empty", k->depth, 0);
            check("fast ICC SPI EOImode: line down", m.percpu[0].irq_line, 0);
        } else {
            failures++;
        }
    } else {
        failures++;
    }

    /* PMR masks: a down line reads spurious inline; a stale raised line takes the stub's
       mask check and returns spurious without changing the pending state. */
    gic_clean();
    gic_ready();
    k->pmr = 0x80;
    gic_priv(27, 0x80);
    hv_gicv3_update(g);
    check("fast ICC PMR: line down", m.percpu[0].irq_line, 0);
    if (run_gic_prog(&iar, 32, 0, &mrs, &msr) == 0) {
        check("fast ICC PMR: spurious", cpu.x[2], 1023);
        check("fast ICC PMR: 0 MRS", mrs, 0);
        check("fast ICC PMR: still pending", k->latch & (1u << 27), 1u << 27);
        check("fast ICC PMR: nothing active", k->active, 0);
    } else {
        failures++;
    }
    m.percpu[0].irq_line = 1;
    if (run_gic_prog(&iar, 33, 0, &mrs, &msr) == 0) {
        check("fast ICC PMR stub: spurious", cpu.x[2], 1023);
        check("fast ICC PMR stub: 0 MRS", mrs, 0);
        check("fast ICC PMR stub: still pending", k->latch & (1u << 27), 1u << 27);
        check("fast ICC PMR stub: nothing active", k->active, 0);
        check("fast ICC PMR stub: line left as found", m.percpu[0].irq_line, 1);
    } else {
        failures++;
    }

    /* Pending group-0 private interrupts are part of hppi now: the group-1 ack
       still runs fast, and an EOI exposing a group-0 interrupt raises fiq_line. */
    gic_clean();
    gic_ready();
    g->ctlr = 3; /* enable group 0 too */
    k->igrpen0 = 1;
    k->group1 = 1u << 27;
    gic_priv(27, 0x80);
    gic_priv(19, 0x90);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 34, 0, &mrs, &msr) == 0) {
        check("fast ICC group0: 0 MRS", mrs, 0);
        check("fast ICC group0: group1 acked", cpu.x[2], 27);
        check("fast ICC group0: active 27", k->active & (1u << 27), 1u << 27);
    } else {
        failures++;
    }
    gic_clean();
    gic_ready();
    g->ctlr = 3;
    k->igrpen0 = 1;
    k->enabled = (1u << 21) | (1u << 20);
    k->priority[21] = 0x40;
    k->priority[20] = 0x80;
    k->group1 = 1u << 21;
    k->active = 1u << 21;
    k->depth = 1;
    k->stack[0] = (HvGicActive){21, 0x40, 1};
    k->running = 0x40;
    k->latch = 1u << 20;
    hv_gicv3_update(g);
    check("fast ICC group0 EOI: both lines down while masked", m.percpu[0].irq_line | m.percpu[0].fiq_line, 0);
    if (run_gic_prog(&eoi, 45, 21, &mrs, &msr) == 0) {
        check("fast ICC group0 EOI: 0 MSR", msr, 0);
        check("fast ICC group0 EOI: IRQ line down", m.percpu[0].irq_line, 0);
        check("fast ICC group0 EOI: FIQ line up", m.percpu[0].fiq_line, 1);
    } else {
        failures++;
    }

    /* ICC_IAR0_EL1/ICC_EOIR0_EL1 acknowledge and EOI a group-0 private interrupt
       through the direct routine, with the group-0 FIQ line and stack entry. */
    gic_clean();
    gic_ready();
    g->ctlr = 3;
    k->igrpen0 = 1;
    k->group1 = 0;
    gic_priv(27, 0x80);
    hv_gicv3_update(g);
    check("fast ICC IAR0: FIQ line up", m.percpu[0].fiq_line, 1);
    check("fast ICC IAR0: IRQ line down", m.percpu[0].irq_line, 0);
    if (run_gic_prog(&iar0, 50, 0, &mrs, &msr) == 0) {
        check("fast ICC IAR0: acked", cpu.x[2], 27);
        check("fast ICC IAR0: 0 MRS", mrs, 0);
        check("fast ICC IAR0: active 27", k->active & (1u << 27), 1u << 27);
        check("fast ICC IAR0: stack group 0", k->stack[0].group, 0);
        check("fast ICC IAR0: running 0x80", k->running, 0x80);
        check("fast ICC IAR0: FIQ line down", m.percpu[0].fiq_line, 0);
    } else {
        failures++;
    }
    if (run_gic_prog(&eoi0, 51, 27, &mrs, &msr) == 0) {
        check("fast ICC EOIR0: 0 MSR", msr, 0);
        check("fast ICC EOIR0: active clear", k->active & (1u << 27), 0);
        check("fast ICC EOIR0: depth 0", k->depth, 0);
        check("fast ICC EOIR0: running idle", k->running, 0x100);
    } else {
        failures++;
    }
    gic_clean();
    gic_ready();
    if (run_gic_prog(&iar0, 52, 0, &mrs, &msr) == 0) {
        check("fast ICC IAR0 spurious", cpu.x[2], 1023);
        check("fast ICC IAR0 spurious: 0 MRS", mrs, 0);
        check("fast ICC IAR0 spurious: nothing active", k->active, 0);
    } else {
        failures++;
    }

    /* A shared group-0 SPI acknowledged by IAR0 and EOI'd by EOIR0 refreshes
       spi_best0 and drops the FIQ line. */
    gic_clean();
    gic_ready();
    g->ctlr = 3;
    k->igrpen0 = 1;
    k->group1 = 0;
    gic_spi(37, 0x50, 0);
    hv_gicv3_update(g);
    check("fast ICC IAR0 SPI: FIQ line up", m.percpu[0].fiq_line, 1);
    check("fast ICC IAR0 SPI: spi_best0 key", k->spi_best0, (0x50ull << 16) | 37);
    if (run_gic_prog(&iar0, 53, 0, &mrs, &msr) == 0) {
        check("fast ICC IAR0 SPI: acked", cpu.x[2], 37);
        check("fast ICC IAR0 SPI: 0 MRS", mrs, 0);
        check("fast ICC IAR0 SPI: active", g->active[37], 1);
        check("fast ICC IAR0 SPI: latch cleared", g->latch[37], 0);
        check("fast ICC IAR0 SPI: spi_best0 cleared", k->spi_best0, 0);
        check("fast ICC IAR0 SPI: FIQ line down", m.percpu[0].fiq_line, 0);
    } else {
        failures++;
    }
    if (run_gic_prog(&eoi0, 54, 37, &mrs, &msr) == 0) {
        check("fast ICC EOIR0 SPI: 0 MSR", msr, 0);
        check("fast ICC EOIR0 SPI: deactivated", g->active[37], 0);
        check("fast ICC EOIR0 SPI: FIQ line stays down", m.percpu[0].fiq_line, 0);
    } else {
        failures++;
    }

    /* A shared group-0 level SPI: EOI deactivates it through the fast path and
       its refresh puts it in spi_best0; hppi then raises the FIQ line. */
    gic_clean();
    gic_ready();
    g->ctlr = 3;
    k->igrpen0 = 1;
    g->group[37] = 0;
    g->enabled[37] = 1;
    g->level[37] = 1;
    g->priority[37] = 0x50;
    g->route[37] = 0;
    g->spi_on[37 / 64] |= 1ull << (37 % 64);
    g->active[37] = 1;
    hv_gicv3_update(g);
    check("fast ICC SPI group0: IRQ/FIQ lines down active", m.percpu[0].irq_line | m.percpu[0].fiq_line, 0);
    if (run_gic_prog(&eoi, 47, 37, &mrs, &msr) == 0) {
        check("fast ICC SPI group0 EOI: 0 MSR", msr, 0);
        check("fast ICC SPI group0 EOI: deactivated", g->active[37], 0);
        check("fast ICC SPI group0 EOI: spi_best0 key", k->spi_best0, (0x50ull << 16) | 37);
        check("fast ICC SPI group0 EOI: FIQ line up", m.percpu[0].fiq_line, 1);
        check("fast ICC SPI group0 EOI: IRQ line down", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }

    /* A full priority stack (depth 32) leaves the top priority current, as the C path does. */
    gic_clean();
    gic_ready();
    gic_priv(27, 0x80);
    k->depth = 32;
    k->stack[31] = (HvGicActive){19, 0x55, 1};
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 46, 0, &mrs, &msr) == 0) {
        check("fast ICC depth 32: acked", cpu.x[2], 27);
        check("fast ICC depth 32: 0 MRS", mrs, 0);
        check("fast ICC depth 32: depth stays 32", k->depth, 32);
        check("fast ICC depth 32: top priority current", k->running, 0x55);
        check("fast ICC depth 32: active 27", k->active & (1u << 27), 1u << 27);
    } else {
        failures++;
    }

    /* EOImode=1 drops priority but leaves the interrupt active; the line stays down. */
    gic_clean();
    gic_ready();
    gic_priv(21, 0x40);
    hv_gicv3_update(g);
    if (run_gic_prog(&iar, 35, 0, &mrs, &msr) == 0 && cpu.x[2] == 21) {
        k->icc_ctlr = 2;
        if (run_gic_prog(&eoi, 36, 21, &mrs, &msr) == 0) {
            check("fast ICC EOImode: 0 MSR", msr, 0);
            check("fast ICC EOImode: depth 0", k->depth, 0);
            check("fast ICC EOImode: running idle", k->running, 0x100);
            check("fast ICC EOImode: stays active", k->active & (1u << 21), 1u << 21);
            check("fast ICC EOImode: line down", m.percpu[0].irq_line, 0);
        } else {
            failures++;
        }
    } else {
        failures++;
    }

    /* EOI of a nested active interrupt exposes a pending one: with DAIF.I clear the fast
       path sets exit_req, the dispatcher takes the IRQ, and the handler's acknowledge and
       EOI are fast too. */
    gic_clean();
    gic_ready();
    k->enabled = (1u << 21) | (1u << 20);
    k->priority[21] = 0x40;
    k->priority[20] = 0x80;
    k->active = 1u << 21;
    k->depth = 1;
    k->stack[0] = (HvGicActive){21, 0x40, 1};
    k->running = 0x40;
    k->latch = 1u << 20;
    hv_gicv3_update(g);
    check("fast ICC IRQ: masked pending keeps line down", m.percpu[0].irq_line, 0);
    {
        static HvCpu init;
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 37, VMAPPLE_MEM + 0x10000);
        init.x[0] = 21;
        m.stats_interval = 1000000;
        HvStats a, b;
        hv_stats_total(&m, &a);
        int rc = run_jit(&m, &eoi, &init, &cpu, fast_icc_vectors);
        hv_stats_total(&m, &b);
        m.stats_interval = 0;
        if (rc == 0) {
            check("fast ICC IRQ: 0 MRS helpers", b.helper[HV_OP_MRS] - a.helper[HV_OP_MRS], 0);
            check("fast ICC IRQ: 0 MSR helpers", b.helper[HV_OP_MSR] - a.helper[HV_OP_MSR], 0);
            check("fast ICC IRQ: handler saw pending 20", cpu.x[20], 20);
            check("fast ICC IRQ: returned after EOI", cpu.x[3], 21);
            check("fast ICC IRQ: stack empty", k->depth, 0);
            check("fast ICC IRQ: running idle", k->running, 0x100);
            check("fast ICC IRQ: active clear", k->active, 0);
            check("fast ICC IRQ: line down", m.percpu[0].irq_line, 0);
        } else {
            failures++;
        }
    }

    /* An SGI whose target line is down takes the helper, which latches it and
       raises the line; the fallback keeps the exact SGI1R semantics. */
    static const TestProgram sgiw = TEST_PROGRAM(p_icc_sgi_write);
    gic_clean();
    gic_ready();
    k->enabled = 1u << 5;
    k->priority[5] = 0x80;
    hv_gicv3_update(g);
    if (run_gic_prog(&sgiw, 48, (5ull << 24) | 1, &mrs, &msr) == 0) {
        check("fast SGI fallback: 1 MSR helper", msr, 1);
        check("fast SGI fallback: latch set", k->latch & (1u << 5), 1u << 5);
        check("fast SGI fallback: line up", m.percpu[0].irq_line, 1);
        check("fast SGI fallback: x3 kept the value", cpu.x[3], (5ull << 24) | 1);
    } else {
        failures++;
    }

    /* A group-0 SGI whose target FIQ line is already up also latches without the helper. */
    gic_clean();
    gic_ready();
    g->ctlr = 3;
    k->igrpen0 = 1;
    k->group1 = 0;
    k->enabled = 1u << 27;
    k->priority[27] = 0x80;
    k->latch = 1u << 27;
    hv_gicv3_update(g);
    check("fast SGI group0: FIQ line up", m.percpu[0].fiq_line, 1);
    check("fast SGI group0: IRQ line down", m.percpu[0].irq_line, 0);
    if (run_gic_prog(&sgiw, 49, (5ull << 24) | 1, &mrs, &msr) == 0) {
        check("fast SGI group0: 0 MSR helpers", msr, 0);
        check("fast SGI group0: SGI 5 latched", k->latch & (1u << 5), 1u << 5);
        check("fast SGI group0: FIQ line kept", m.percpu[0].fiq_line, 1);
    } else {
        failures++;
    }

    /* A shared SPI deactivated after being retargeted to another CPU takes the
       helper (which refreshes both CPUs and could wake the other one). */
    gic_clean();
    gic_ready();
    m.ncpus = 2;
    g->group[38] = 1;
    g->enabled[38] = 1;
    g->priority[38] = 0x40;
    g->route[38] = 1; /* CPU 1 */
    g->spi_on[38 / 64] |= 1ull << (38 % 64);
    g->active[38] = 1;
    k->depth = 1;
    k->stack[0] = (HvGicActive){38, 0x40, 1};
    k->running = 0x40;
    hv_gicv3_update(g);
    if (run_gic_prog(&eoi, 50, 38, &mrs, &msr) == 0) {
        check("fast ICC retarget EOI: helper", msr, 1);
        check("fast ICC retarget EOI: deactivated", g->active[38], 0);
        check("fast ICC retarget EOI: stack empty", k->depth, 0);
        check("fast ICC retarget EOI: running idle", k->running, 0x100);
    } else {
        failures++;
    }
    m.ncpus = 1;
    m.percpu[1].irq_line = m.percpu[1].fiq_line = 0;

    gic_clean(); /* clean for the timer tests that follow */
    check("fast ICC cleanup: line down", m.percpu[0].irq_line, 0);
}

static void test_guest_programs(void) {
    static HvCpu init;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)devices_programs_begin, devices_programs_finish - devices_programs_begin,
                       (void *)devices_programs_begin, 1);
    static const TestProgram timer = TEST_PROGRAM(p_timer_irq), uart = TEST_PROGRAM(p_uart);

    /* Fresh GIC state for the guest to configure. */
    HvGic *g = board.gic;
    memset(g->enabled, 0, sizeof g->enabled);
    g->cpu[0].enabled = 0;
    g->ctlr = 0;
    g->cpu[0].igrpen1 = 0;
    g->cpu[0].waker = 6;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 3, VMAPPLE_MEM + 0x10000);
    static const TestProgram spurious = TEST_PROGRAM(p_icc_spurious);
    m.stats_interval = 1000000;
    HvStats st;
    hv_stats_total(&m, &st);
    uint64_t mrs0 = st.helper[HV_OP_MRS], msr0 = st.helper[HV_OP_MSR];
    if (run_jit(&m, &spurious, &init, &cpu, NULL) == 0) {
        check("spurious IAR1", cpu.x[3], 1023);
        hv_stats_total(&m, &st);
        check("spurious ICC: 0 MRS helpers", st.helper[HV_OP_MRS] - mrs0, 0);
        check("spurious ICC: 0 MSR helpers", st.helper[HV_OP_MSR] - msr0, 0);
    } else {
        failures++;
    }
    /* Private acknowledge and EOI take the direct GIC routine: only the two
       setup MSRs (PMR and IGRPEN1) call the C helper. */
    static const TestProgram priv = TEST_PROGRAM(p_icc_private);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 9, VMAPPLE_MEM + 0x10000);
    hv_stats_total(&m, &st);
    mrs0 = st.helper[HV_OP_MRS];
    msr0 = st.helper[HV_OP_MSR];
    if (run_jit(&m, &priv, &init, &cpu, NULL) == 0) {
        hv_stats_total(&m, &st);
        check("private ICC: 0 MRS helpers", st.helper[HV_OP_MRS] - mrs0, 0);
        check("private ICC: 2 setup MSR helpers", st.helper[HV_OP_MSR] - msr0, 2);
        check("private ICC: last INTID", cpu.x[11], 27);
        check("private ICC: INTID sum", cpu.x[12], 27ull * 4096);
        check("private ICC: stack empty", board.gic->cpu[0].depth, 0);
        check("private ICC: running idle", board.gic->cpu[0].running, 0x100);
        check("private ICC: active bit clear", board.gic->cpu[0].active & (1u << 27), 0);
        check("private ICC: IRQ line down", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }
    /* The same through the group-0 FIQ line with ICC_IAR0_EL1/ICC_EOIR0_EL1. */
    static const TestProgram priv0 = TEST_PROGRAM(p_icc_private0);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 11, VMAPPLE_MEM + 0x10000);
    hv_stats_total(&m, &st);
    mrs0 = st.helper[HV_OP_MRS];
    msr0 = st.helper[HV_OP_MSR];
    if (run_jit(&m, &priv0, &init, &cpu, NULL) == 0) {
        hv_stats_total(&m, &st);
        check("private ICC0: 0 MRS helpers", st.helper[HV_OP_MRS] - mrs0, 0);
        check("private ICC0: 2 setup MSR helpers", st.helper[HV_OP_MSR] - msr0, 2);
        check("private ICC0: last INTID", cpu.x[11], 27);
        check("private ICC0: INTID sum", cpu.x[12], 27ull * 4096);
        check("private ICC0: stack empty", board.gic->cpu[0].depth, 0);
        check("private ICC0: running idle", board.gic->cpu[0].running, 0x100);
        check("private ICC0: active bit clear", board.gic->cpu[0].active & (1u << 27), 0);
        check("private ICC0: FIQ line down", m.percpu[0].fiq_line, 0);
    } else {
        failures++;
    }
    /* SGI delivery to a CPU whose line is already up only latches it; the two
       setup MSRs are the only helpers in the whole program. */
    static const TestProgram sgi = TEST_PROGRAM(p_icc_sgi);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 10, VMAPPLE_MEM + 0x10000);
    hv_stats_total(&m, &st);
    mrs0 = st.helper[HV_OP_MRS];
    msr0 = st.helper[HV_OP_MSR];
    if (run_jit(&m, &sgi, &init, &cpu, NULL) == 0) {
        hv_stats_total(&m, &st);
        check("fast SGI: 0 MRS helpers", st.helper[HV_OP_MRS] - mrs0, 0);
        check("fast SGI: 2 setup MSR helpers", st.helper[HV_OP_MSR] - msr0, 2);
        check("fast SGI: both latches set", cpu.x[6], (1u << 5) | (1u << 27));
        check("fast SGI: SGI 5 acknowledged first", cpu.x[4], 5);
        check("fast SGI: PPI 27 acknowledged second", cpu.x[5], 27);
        check("fast SGI: stack empty", board.gic->cpu[0].depth, 0);
        check("fast SGI: running idle", board.gic->cpu[0].running, 0x100);
        check("fast SGI: line down", m.percpu[0].irq_line, 0);
    } else {
        failures++;
    }
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 3, VMAPPLE_MEM + 0x10000);
    m.stats_interval = 0;
    uint64_t t0 = hv_counter();
    if (run_jit(&m, &timer, &init, &cpu, NULL) == 0) {
        check("timer IRQ INTID", cpu.x[20], 27);
        check("one IRQ", cpu.x[21], 1);
        check("waited about 1 ms (counter delta >= 24000)", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("not absurdly long (< 50 ms)", hv_counter() - t0 < 24000 * 50, 1);
        check("no stray exceptions", cpu.x[23], 0);
        check("RPR idle after EOI", cpu.x[12], 0xff);
        check("spurious ICC IAR1", cpu.x[14], 1023);
    } else {
        failures++;
    }

    /* A masked timer interrupt seen by polling ISR_EL1, with no tick in between. */
    static const TestProgram poll = TEST_PROGRAM(p_timer_poll), wfe = TEST_PROGRAM(p_timer_wfe), stream = TEST_PROGRAM(p_wfe_stream);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 5, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &poll, &init, &cpu, NULL) == 0) {
        check("polled ISR_EL1 shows the masked timer IRQ", cpu.x[0], 1u << 7);
        check("the pending IRQ is the timer's (INTID 27)", cpu.x[15], 27);
        check("not before the timer (counter delta >= 24000)", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("soon after it (< 20 ms)", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
        check("ISR_EL1 clear once the timer is off", cpu.x[12], 0);
        check("no exception taken while masked", cpu.x[23], 0);
    } else {
        failures++;
    }
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 6, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &wfe, &init, &cpu, NULL) == 0) {
        check("WFE loop sees the masked timer IRQ", cpu.x[0], 1u << 7);
        check("WFE loop waited for the timer", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("WFE loop soon after it (< 20 ms)", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
        check("WFE waited in place for the timer (fewer than 8 WFEs)", cpu.x[14] < 8, 1);
        check("no exception taken while masked", cpu.x[23], 0);
    } else {
        failures++;
    }
    static const TestProgram isr_wait = TEST_PROGRAM(p_isr_poll_wait);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 6, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &isr_wait, &init, &cpu, NULL) == 0) {
        check("ISR_EL1 poll sees the masked timer IRQ", cpu.x[0], 1u << 7);
        check("ISR_EL1 poll waited for the timer", cpu.x[11] - cpu.x[10] >= 24000, 1);
        check("ISR_EL1 poll soon after it (< 20 ms)", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
        check("an empty ISR_EL1 read waits as WFE would (fewer than 8 polls)", cpu.x[14] < 8, 1);
        check("no exception taken while masked", cpu.x[23], 0);
    } else {
        failures++;
    }
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 7, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &stream, &init, &cpu, NULL) == 0)
        check("1000 unmonitored WFEs take under 20 ms", cpu.x[11] - cpu.x[10] < 24000 * 20, 1);
    else
        failures++;

    board.uart->output = capture_uart;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 4, VMAPPLE_MEM + 0x10000);
    if (run_jit(&m, &uart, &init, &cpu, NULL) == 0) {
        check("UART output", strcmp(uart_out, "hello from the guest\n"), 0);
        check("PL011 PeriphID0", cpu.x[4], 0x11);
    } else {
        failures++;
    }

    /* CNTV_TVAL: the disabled and extending writes are inline; the expired re-arm
       changes the PPI line and takes the helper. */
    static const TestProgram tval = TEST_PROGRAM(p_timer_tval);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 8, VMAPPLE_MEM + 0x10000);
    m.stats_interval = 1000000;
    hv_stats_total(&m, &st);
    uint64_t msr_t0 = st.helper[HV_OP_MSR];
    if (run_jit(&m, &tval, &init, &cpu, NULL) == 0) {
        hv_stats_total(&m, &st);
        check("timer tval: 3 helper MSRs (2 CTL + expired TVAL)", st.helper[HV_OP_MSR] - msr_t0, 3);
        check("timer tval: final cval read", cpu.x[5], cpu.cntv_cval);
        check("timer tval: cval extension", cpu.x[4] > cpu.x[3] + 0x80000, 1);
        check("timer tval: expired cval moved back", cpu.x[5] + 0x100000 < cpu.x[4], 1);
        check("timer tval: timer off", cpu.cntv_ctl, 0);
        uint64_t now = hv_counter();
        uint64_t written = cpu.cntv_cval + cpu.cntvoff;
        check("timer tval: cval written from the host counter", now >= written && now - written < 2400000, 1);
    } else {
        failures++;
    }
    m.stats_interval = 0;
}

/* Run after the uniprocessor tests, with a second CPU attached to the same GIC. */
static void test_gic_routing(void) {
    static HvCpu second;
    hv_cpu_reset_index(&second, &m, 1);
    second.mpidr = 1;
    HvCpu *cpus[] = {&cpu, &second};
    wr32(VMAPPLE_GIC_DIST, 2);
    for (int i = 32; i < HV_GIC_NUM_IRQS; i += 32)
        wr32(VMAPPLE_GIC_DIST + 0x180 + i / 8, UINT32_MAX);
    for (int c = 0; c < 2; c++) {
        uint64_t bank = VMAPPLE_GIC_REDIST + (c << 17) + 0x10000;
        wr32(bank + 0x180, UINT32_MAX);
        wr32(bank + 0x80, 1u << 5);
        wr32(bank + 0x100, 1u << 5);
        m.icc_write(&m, cpus[c], ICC_PMR, 0xff);
        m.icc_write(&m, cpus[c], ICC_IGRPEN1, 1);
    }
    m.icc_write(&m, &cpu, ICC_SGI1R, 5ull << 24 | 3);
    check("SGI reaches both named targets", m.percpu[0].irq_line && m.percpu[1].irq_line, 1);
    check("second CPU acknowledges its SGI", m.icc_read(&m, &second, ICC_IAR1), 5);
    m.icc_write(&m, &second, ICC_EOIR1, 5);
    check("first CPU still has its SGI", m.percpu[0].irq_line, 1);
    check("second CPU finished its SGI", m.percpu[1].irq_line, 0);
    check("first CPU acknowledges its SGI", m.icc_read(&m, &cpu, ICC_IAR1), 5);
    m.icc_write(&m, &cpu, ICC_EOIR1, 5);

    const uint64_t route = VMAPPLE_GIC_DIST + 0x6000 + 8 * 48;
    wr32(VMAPPLE_GIC_DIST + 0x84, 1u << 16);
    wr32(VMAPPLE_GIC_DIST + 0x104, 1u << 16);
    for (int split = 0; split <= 1; split++) {
        wr64(route, 0);
        m.icc_write(&m, &second, ICC(3, 0, 12, 12, 4), split << 1);
        hv_gicv3_set_irq(board.gic, 48, 1);
        check("pending SPI starts on first CPU", m.percpu[0].irq_line, 1);
        wr64(route, 1);
        check("pending SPI leaves old route", m.percpu[0].irq_line, 0);
        check("pending SPI raises new route", m.percpu[1].irq_line, 1);
        check("second CPU acknowledges SPI", m.icc_read(&m, &second, ICC_IAR1), 48);
        wr64(route, 0);
        check("active SPI stays masked on new route", m.percpu[0].irq_line, 0);
        m.icc_write(&m, &second, ICC_EOIR1, 48);
        if (split) {
            check("priority drop keeps SPI active", m.percpu[0].irq_line, 0);
            m.icc_write(&m, &second, ICC(3, 0, 12, 11, 1), 48);
        }
        check("deactivation exposes level on new route", m.percpu[0].irq_line, 1);
        hv_gicv3_set_irq(board.gic, 48, 0);
    }

    /* A private line (the virtual timer, PPI 27) moves its own CPU's interrupt line and no other's. */
    for (int c = 0; c < 2; c++) {
        uint64_t bank = VMAPPLE_GIC_REDIST + (c << 17) + 0x10000;
        wr32(bank + 0x80, 1u << 5 | 1u << 27);
        wr32(bank + 0x100, 1u << 27);
    }
    wr64(route, 0);
    hv_gicv3_set_irq(board.gic, 48, 1);
    check("SPI holds the first CPU's line", m.percpu[0].irq_line, 1);
    check("second CPU starts quiet", m.percpu[1].irq_line, 0);
    hv_gicv3_set_ppi(board.gic, 1, 27, 1);
    check("second CPU's timer raises its line", m.percpu[1].irq_line, 1);
    check("first CPU keeps its SPI line", m.percpu[0].irq_line, 1);
    hv_gicv3_set_ppi(board.gic, 1, 27, 0);
    check("second CPU's timer drops its line", m.percpu[1].irq_line, 0);
    check("first CPU's line stays up", m.percpu[0].irq_line, 1);
    hv_gicv3_set_irq(board.gic, 48, 0);
    check("first CPU's line drops with its SPI", m.percpu[0].irq_line, 0);
    hv_gicv3_set_ppi(board.gic, 0, 27, 1);
    check("first CPU's timer raises its line", m.percpu[0].irq_line, 1);
    check("second CPU stays quiet", m.percpu[1].irq_line, 0);
    check("first CPU acknowledges its timer", m.icc_read(&m, &cpu, ICC_IAR1), 27);
    m.icc_write(&m, &cpu, ICC_EOIR1, 27);
    hv_gicv3_set_ppi(board.gic, 0, 27, 0);
    check("first CPU's timer line clears", m.percpu[0].irq_line, 0);
}

static void test_gic_private_sources(void) {
    uint64_t bank = VMAPPLE_GIC_REDIST + 0x10000;
    wr32(bank + 0x80, UINT32_MAX);
    wr32(bank + 0x100, UINT32_MAX);
    wr32(bank + 0xc04, 0); /* all PPIs level-triggered */
    for (int id = 0; id < 32; id++) {
        wr32(bank + 0x200, 1u << id);
        check("private software-pending ID", m.icc_read(&m, &cpu, ICC_IAR1), id);
        m.icc_write(&m, &cpu, ICC_EOIR1, id);
        check("private latch consumed", m.percpu[0].irq_line, 0);
    }
    for (int id = 16; id < 32; id++) {
        hv_gicv3_set_ppi(board.gic, 0, id, 1);
        check("asserted PPI with no latch", m.icc_read(&m, &cpu, ICC_IAR1), id);
        m.icc_write(&m, &cpu, ICC_EOIR1, id);
        check("level PPI repends", m.percpu[0].irq_line, 1);
        hv_gicv3_set_ppi(board.gic, 0, id, 0);
        check("deasserted PPI clears", m.percpu[0].irq_line, 0);
    }
}

/* Efficiency cores: input keeps the CPUs fast for its hold; with none, they go slow unless busy beyond what the
   efficiency cores carry, and come back only after settling below the lower mark. */
static void test_qos_policy(void) {
    uint64_t s = 24000000ull;
    /* The shipping marks (qos_init): a launch spreads over threads and windowserver, so 1.0 busy vCPUs promotes and
       0.6 demotes; 4.0/1.5, the old pair, left a five-CPU guest demoted through every launch. */
    HvQos q = {.on = 1, .settle = 2 * s, .up = 1.0, .down = 0.6, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_FAST, .grace_until = 5 * s};
    check("qos: idle start stays fast", hv_qos_decide(&q, 1 * s, 0.5, 0.0, 0), HV_QOS_FAST);
    check("qos: busy start stays fast", hv_qos_decide(&q, 4 * s, 4.5, 0.0, 0), HV_QOS_FAST);
    check("qos: busy after the start stays fast", hv_qos_decide(&q, 6 * s, 2.0, 0.0, 0), HV_QOS_FAST);
    check("qos: for load", (uint64_t)q.why, 1);
    check("qos: not before settling", hv_qos_decide(&q, 7 * s, 0.5, 0.0, 0), HV_QOS_FAST);
    check("qos: settled goes slow", hv_qos_decide(&q, 9 * s, 0.4, 0.0, 0), HV_QOS_SLOW);
    check("qos: light load stays slow", hv_qos_decide(&q, 10 * s, 0.4, 0.0, 0), HV_QOS_SLOW);
    check("qos: one busy vCPU goes fast", hv_qos_decide(&q, 21 * s / 2, 1.2, 0.0, 0), HV_QOS_FAST);
    check("qos: input goes fast", hv_qos_decide(&q, 11 * s, 0.2, 0.0, 1), HV_QOS_FAST);
    check("qos: for input", (uint64_t)q.why, 0);
    check("qos: idle during input stays fast", hv_qos_decide(&q, 13 * s, 0.2, 0.0, 1), HV_QOS_FAST);
    check("qos: idle long enough after input goes slow", hv_qos_decide(&q, 14 * s, 0.2, 0.0, 0), HV_QOS_SLOW);
    check("qos: heavy load goes fast", hv_qos_decide(&q, 20 * s, 4.2, 0.0, 0), HV_QOS_FAST);
    check("qos: moderate load stays fast", hv_qos_decide(&q, 25 * s, 2.0, 0.0, 0), HV_QOS_FAST);
    check("qos: low but not settled", hv_qos_decide(&q, 26 * s, 0.4, 0.0, 0), HV_QOS_FAST);
    check("qos: busy again restarts settling", hv_qos_decide(&q, 27 * s, 1.6, 0.0, 0), HV_QOS_FAST);
    check("qos: low again, not settled", hv_qos_decide(&q, 28 * s, 0.4, 0.0, 0), HV_QOS_FAST);
    check("qos: settled again goes slow", hv_qos_decide(&q, 30 * s, 0.4, 0.0, 0), HV_QOS_SLOW);
    /* A foreground thread filling a CPU: back from slow at once, held fast until it drops below thread_keep. */
    HvQos r = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_SLOW};
    check("qos thread: a thread at half a CPU stays slow", hv_qos_decide(&r, 1 * s, 0.8, 0.5, 0), HV_QOS_SLOW);
    check("qos thread: a thread filling a CPU goes fast", hv_qos_decide(&r, 2 * s, 1.0, 0.95, 0), HV_QOS_FAST);
    check("qos thread: for load", (uint64_t)r.why, 1);
    check("qos thread: held while above keep", hv_qos_decide(&r, 10 * s, 0.6, 0.4, 0), HV_QOS_FAST);
    check("qos thread: below keep, not settled", hv_qos_decide(&r, 11 * s, 0.6, 0.2, 0), HV_QOS_FAST);
    check("qos thread: below keep and settled goes slow", hv_qos_decide(&r, 13 * s, 0.6, 0.2, 0), HV_QOS_SLOW);
    hv_qos_decide(&r, 14 * s, 0.6, 0.92, 1);
    check("qos thread: filling a CPU while fast holds it", hv_qos_decide(&r, 30 * s, 0.6, 0.5, 0), HV_QOS_FAST);
    /* Pointer moves alone (HV_EFFICIENCY_POINTER): the pointer class from slow, fast once the Mac works. */
    HvQos u = {.on = 1, .settle = 2 * s, .up = 4.0, .down = 1.5, .thread_up = 0.9, .thread_keep = 0.35, .want = HV_QOS_SLOW};
    check("qos pointer: idle and pointing takes the pointer class", hv_qos_apply(&u, 1 * s, 0.3, 0.1, 0, 1), HV_QOS_POINTER);
    check("qos pointer: still slow underneath", u.want, HV_QOS_SLOW);
    check("qos pointer: idle without pointing is slow", hv_qos_apply(&u, 2 * s, 0.3, 0.1, 0, 0), HV_QOS_SLOW);
    check("qos pointer: pointing while busy goes fast", hv_qos_apply(&u, 3 * s, 1.6, 0.4, 0, 1), HV_QOS_FAST);
    check("qos pointer: pointing as the work stops, not settled", hv_qos_apply(&u, 6 * s, 0.4, 0.1, 0, 1), HV_QOS_FAST);
    check("qos pointer: then pointing over a settled idle Mac", hv_qos_apply(&u, 9 * s, 0.4, 0.1, 0, 1), HV_QOS_POINTER);
    check("qos pointer: a click goes fast", hv_qos_apply(&u, 10 * s, 0.4, 0.1, 1, 1), HV_QOS_FAST);
    check("qos pointer: a busy thread goes fast", (hv_qos_apply(&u, 20 * s, 0.4, 0.1, 0, 0), hv_qos_apply(&u, 21 * s, 0.9, 0.95, 0, 1)), HV_QOS_FAST);
    /* The guest thread's QoS: thep_qos (effective_policy bits 16..14) when set, else from the base priority. */
    check("guest qos: background policy", (uint64_t)hv_guest_qos(2u << 14 | 0x6, 81), 2);
    check("guest qos: utility policy", (uint64_t)hv_guest_qos(3u << 14, 4), 3);
    check("guest qos: user interactive policy", (uint64_t)hv_guest_qos(6u << 14, 4), 6);
    check("guest qos: none, kernel thread priority", (uint64_t)hv_guest_qos(0x6, 81), 6);
    check("guest qos: none, priority 37", (uint64_t)hv_guest_qos(0, 37), 5);
    check("guest qos: none, priority 31", (uint64_t)hv_guest_qos(0, 31), 4);
    check("guest qos: none, priority 30", (uint64_t)hv_guest_qos(0, 30), 3);
    check("guest qos: none, priority 20", (uint64_t)hv_guest_qos(0, 20), 3);
    check("guest qos: none, priority 4", (uint64_t)hv_guest_qos(0, 4), 2);
    check("guest qos: none, priority 0", (uint64_t)hv_guest_qos(0, 0), 1);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (hv_machine_init(&m, 4 << 20) != 0) return 1;
    char root_path[1024], aux_path[1024];
    snprintf(root_path, sizeof root_path, "%s/hv-test-root.img", work_dir());
    snprintf(aux_path, sizeof aux_path, "%s/hv-test-aux.img", work_dir());
    if (make_disk(root_path, 1 << 20, 1) || make_disk(aux_path, 256 << 10, 2)) {
        printf("cannot create test disks in %s\n", work_dir());
        return 1;
    }
    static HvDisk root, aux;
    hv_disk_open(&root, root_path, 0, 0);
    hv_disk_open(&aux, aux_path, 16384, 0); /* as with auxiliary.bin: skip the 16 KB header */
    HvCfgParams cfg = {.nr_cpus = 1, .ecid = 0x1234, .mac_en0 = {2, 0, 0, 0x12, 0x34, 0x56}};
    /* The balloon, over guest RAM in a file (holes read as zero at once) */
    char ram_path[1024];
    snprintf(ram_path, sizeof ram_path, "%s/hv-test-ram", work_dir());
    setenv("HV_BALLOON", "0", 1);
    hv_knob[HV_K_VTDEC] = 1; /* the video decoder's device (the knob is read at hv_machine_init) */
    setenv("HV_RAM_FILE", ram_path, 1);
    setenv("HV_RAM_NO_LEDGER", "1", 1);
    setenv("HV_RAM_NO_PREFAULT", "1", 1);
    static const uint8_t mac[6] = {2, 0, 0, 0x12, 0x34, 0x56};
    if (hv_vmapple_create(&board, &m, &cpu, RAM_SIZE, &root, &aux, &cfg, mac) != 0) return 1;
    hv_vmapple_reset_cpu(&board);
    check("reset pc", cpu.pc, VMAPPLE_FIRMWARE);
    check("aux disk skips its 16 KB header", aux.size, (256 << 10) - 16384);

    test_gic();
    test_simple_devices();
    test_bdif(&root, &aux);
    test_virtio_blk(&aux);
    test_virtio_net();
    test_mouse_report();
    test_virtio_balloon();
    test_virtio_vtdec();
    test_aes();
    test_qos_policy();
    /* MSI frame: valid type register, doorbell pends the INTID */
    check("msi type valid", rd32(VMAPPLE_GIC_MSI + 8) >> 31, 1);
    check("msi base", (rd32(VMAPPLE_GIC_MSI + 8) >> 16) & 0x1fff, VMAPPLE_MSI_BASE);
    wr32(VMAPPLE_GIC_MSI + 0x40, VMAPPLE_MSI_BASE + 3);
    check("msi doorbell pends the INTID", board.gic->latch[VMAPPLE_MSI_BASE + 3], 1);
    /* PL061: power button on pin 3, rising edge */
    wr32(VMAPPLE_GPIO + 0x40c, 1u << 3); /* IEV: rising edge */
    wr32(VMAPPLE_GPIO + 0x410, 1u << 3);
    check("gpio PeriphID0", rd32(VMAPPLE_GPIO + 0xfe0), 0x61);
    hv_pl061_set_input(board.gpio, 3, 1);
    check("gpio pin 3 reads high", rd32(VMAPPLE_GPIO + (1u << 3 << 2)), 1u << 3);
    check("gpio edge raises SPI 5", board.gic->level[32 + VMAPPLE_IRQ_GPIO], 1);
    wr32(VMAPPLE_GPIO + 0x41c, 1u << 3);
    check("gpio interrupt cleared", board.gic->level[32 + VMAPPLE_IRQ_GPIO], 0);
    /* A press is held until the guest reads the line: a guest that looks after its
       interrupt, long after a fixed pulse would have ended, still sees the press. */
    hv_pl061_set_input(board.gpio, 3, 1);
    check("gpio held press reads high", rd32(VMAPPLE_GPIO + (1u << 3 << 2)), 1u << 3);
    check("gpio held press ends after the read", rd32(VMAPPLE_GPIO + (1u << 3 << 2)), 0);
    /* Virtualization.framework's own tree names pin 6 as the key; the host presses it too. */
    wr32(VMAPPLE_GPIO + 0x40c, 1u << 6);
    wr32(VMAPPLE_GPIO + 0x410, 1u << 6);
    hv_pl061_set_input(board.gpio, 6, 1);
    check("gpio pin 6 reads high", rd32(VMAPPLE_GPIO + (1u << 6 << 2)), 1u << 6);
    check("gpio pin 6 ends after the read", rd32(VMAPPLE_GPIO + (1u << 6 << 2)), 0);
    test_guest_programs();
    test_gic_fast_paths();
    test_gic_routing();
    test_gic_private_sources();
    test_gpu_task_pages();
    test_scroll_pair();
    test_sound_wakes();

    hv_disk_close(&root);
    hv_disk_close(&aux);
    unlink(root_path);
    unlink(aux_path);
    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

#include "vtdec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "vtdec_decode.h"

/* The probe: logs what the guest's driver asks of Apple's video decoder device. Nothing is
   decoded here yet (see vtdec.h); the elements a queue offers are given back with no bytes
   written, so the driver learns the reply is empty and the queue goes on. */

/* Whether the probe still logs (the first 1000 lines, so a driver polling a register cannot flood
   the log). */
static int say(HvVtdec *d) {
    if (!d->log) return 0;
    if (d->logged < 1000) {
        d->logged++;
        return 1;
    }
    if (d->logged == 1000) {
        d->logged++;
        fprintf(stderr, "vtdec: quiet after 1000 lines (HV_VTDEC_LOG)\n");
    }
    return 0;
}

static void probe_config_read(HvVirtio *v, uint32_t off, unsigned size, uint64_t val) {
    HvVtdec *d = v->dev;
    d->reads++;
    if (say(d)) fprintf(stderr, "vtdec: config read +0x%x (%u) = 0x%llx\n", off, size, (unsigned long long)val);
}

static void probe_config_write(HvVirtio *v, uint32_t off, uint64_t val, unsigned size) {
    HvVtdec *d = v->dev;
    if (off + size <= v->config_len) memcpy(v->config + off, &val, size);
    d->writes++;
    if (say(d)) fprintf(stderr, "vtdec: config write +0x%x (%u) = 0x%llx\n", off, size, (unsigned long long)val);
}

static void probe_notify(HvVirtio *v, int q) {
    HvVtdec *d = v->dev;
    d->notifies++;
    int log = say(d);
    if (log) fprintf(stderr, "vtdec: queue %d notified\n", q);
    HvVirtqElem e;
    int n, done = 0;
    while ((n = hv_virtq_pop(v, q, &e)) != 0) {
        if (n < 0) break; /* a broken ring: leave it */
        if (log) {
            fprintf(stderr, "vtdec: q%d head %u: %d segs, %u writable\n", q, e.head, e.nseg, hv_virtq_writable(&e));
            for (int i = 0; i < e.nseg && i < 8; i++)
                fprintf(stderr, "vtdec:   seg %d %s 0x%llx +%u\n", i, e.seg[i].write ? "w" : "r",
                        (unsigned long long)e.seg[i].addr, e.seg[i].len);
            uint8_t head[64];
            uint32_t got = hv_virtq_read(v, &e, 0, head, sizeof head);
            if (got) {
                fprintf(stderr, "vtdec:   first %u bytes:", got);
                for (uint32_t i = 0; i < got; i++) fprintf(stderr, " %02x", head[i]);
                fprintf(stderr, "\n");
            }
        }
        hv_virtq_push(v, q, &e, 0);
        done = 1;
    }
    if (done) hv_virtio_interrupt(v);
}

HvVtdec *hv_vtdec_create(HvMachine *m, HvPcie *bus) {
    HvVtdec *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    int nq = getenv("HV_VTDEC_QUEUES") ? atoi(getenv("HV_VTDEC_QUEUES")) : 2;
    if (nq < 1) nq = 1;
    if (nq > HV_VIRTQ_MAX) nq = HV_VIRTQ_MAX;
    uint64_t features = getenv("HV_VTDEC_FEATURES") ? strtoull(getenv("HV_VTDEC_FEATURES"), NULL, 0) : 0;
    /* Virtio device type 0 (unused by the spec): Apple's transport matches the PCI ID alone,
       as its virtio-blk (106b:1a00) and virtio-USB (106b:1a01) do. Video class 0x040000. */
    hv_virtio_init(&d->vio, m, 0, 0x040000, nq, features);
    d->vio.pci.config[0] = 0x6b, d->vio.pci.config[1] = 0x10; /* vendor Apple */
    d->vio.pci.config[2] = 0x03, d->vio.pci.config[3] = 0x1a; /* device 0x1a03 */
    d->vio.pci.config[0x2c] = 0x6b, d->vio.pci.config[0x2d] = 0x10;
    d->vio.pci.config[0x2e] = 0x03, d->vio.pci.config[0x2f] = 0x1a;
    d->vio.dev = d;
    d->vio.notify = probe_notify;
    d->vio.config_write = probe_config_write;
    d->vio.config_read = probe_config_read;
    d->vio.config_len = 256; /* the device config capability's length (virtio.c) */
    const char *cfg = getenv("HV_VTDEC_CONFIG"); /* research: "offset=value,..." of 32-bit config words */
    if (cfg) {
        const char *p = cfg;
        while (*p) {
            char *end;
            uint64_t off = strtoull(p, &end, 0);
            if (*end != '=' || end == p) break;
            uint64_t val = strtoull(end + 1, &end, 0);
            if (off + 4 <= d->vio.config_len) {
                uint32_t w = (uint32_t)val;
                memcpy(d->vio.config + off, &w, 4);
            }
            if (*end != ',') break;
            p = end + 1;
        }
    }
    d->log = getenv("HV_VTDEC_LOG") != NULL || (m && m->log >= 2);
    int slot = hv_pcie_attach(bus, &d->vio.pci);
    if (slot < 0) {
        free(d);
        return NULL;
    }
    if (d->log) {
        int hw = hv_vtdec_hardware();
        fprintf(stderr, "vtdec: 106b:1a03 at PCI slot %d (%d queues, features 0x%llx; probe), hardware decoders: H.264 %s, HEVC %s\n",
                slot, nq, (unsigned long long)features, hw & (1 << HV_VTDEC_H264) ? "yes" : "no",
                hw & (1 << HV_VTDEC_HEVC) ? "yes" : "no");
    }
    return d;
}

void hv_vtdec_destroy(HvVtdec *d) { free(d); }

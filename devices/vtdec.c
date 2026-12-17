#include "vtdec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "vtdec_decode.h"
#include "vtdec_wire.h"

/* The responder (see vtdec.h for the transport): queue 0's requests are answered in place — the
   synchronous status in the element's 4-byte writable slot, the reply message on queue 1's
   receive buffers, waiting there while the guest has offered none. The protocol is
   devices/vtdec_wire.c's (the vtpv messages, the replies, the binary property lists). */

static void be32put(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

/* Whether the device still logs (the first 1000 lines, so a driver polling a register cannot
   flood the log). */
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

/* Tries to hand a reply message to a receive buffer of queue 1: 1 sent. The guest offers its
   buffers without kicking (see vtdec.h), so the queue is read whenever there is something to
   send; buffers too small for the message go back empty. */
static int deliver_reply(HvVtdec *d, const uint8_t *msg, uint32_t len, int log) {
    HvVirtio *v = &d->vio;
    HvVirtq *q = &v->q[1];
    if (!q->enabled || !q->avail) {
        if (log && !d->said_rx) {
            d->said_rx = 1;
            fprintf(stderr, "vtdec: queue 1 has no receive buffers yet (a reply waits)\n");
        }
        return 0;
    }
    int sent = 0;
    HvVirtqElem e;
    int n;
    while (!sent && (n = hv_virtq_pop(v, 1, &e)) > 0) {
        if (hv_virtq_writable(&e) >= len) {
            uint32_t got = hv_virtq_write(v, &e, 0, msg, len);
            hv_virtq_push(v, 1, &e, got == len ? len : 0);
            sent = got == len;
        } else {
            hv_virtq_push(v, 1, &e, 0);
        }
    }
    if (sent && log) fprintf(stderr, "vtdec: reply of %u bytes sent on queue 1\n", len);
    return sent;
}

static void reply_now_or_wait(HvVtdec *d, const uint8_t *msg, uint32_t len, int log, int *raised) {
    if (deliver_reply(d, msg, len, log)) {
        d->delivered++;
        *raised = 1;
        return;
    }
    if (len > d->pend_cap) {
        uint8_t *p = realloc(d->pend, len);
        if (!p) return; /* dropped: the guest's send timed out, as before the device */
        d->pend = p, d->pend_cap = len;
    }
    memcpy(d->pend, msg, len);
    d->pend_len = len;
}

static void flush_pending(HvVtdec *d, int log, int *raised) {
    if (!d->pend_len) return;
    if (deliver_reply(d, d->pend, d->pend_len, log)) {
        free(d->pend);
        d->pend = NULL, d->pend_len = d->pend_cap = 0;
        d->delivered++;
        *raised = 1;
    }
}

static void handle_request(HvVtdec *d, int q, const HvVirtqElem *e, int log, int *raised) {
    HvVirtio *v = &d->vio;
    uint8_t msg[65536];
    uint32_t readable = 0;
    for (int i = 0; i < e->nseg; i++)
        if (!e->seg[i].write) readable += e->seg[i].len;
    uint32_t len = hv_virtq_read(v, e, 0, msg, sizeof msg);
    int32_t status = HV_VTDEC_NO_ERROR;
    uint8_t reply[16384];
    uint32_t rlen = 0;
    int has_reply = 0;
    HvVtdecMsg parsed;
    int is_reply = hv_vtdec_msg_parse(&parsed, msg, len) && (parsed.flags & VT_FLAG_REPLY_TO_HOST);
    if (is_reply) {
        /* capture lent surface memory from writable segments (everything but the 4-byte status slot) */
        int si = hv_vtdec_session_find(d, parsed.uuid);
        if (si >= 0) {
            d->sessions[si].nsurf = 0;
            for (int i = 0; i < e->nseg && d->sessions[si].nsurf < HV_VTDEC_MAX_SURF; i++) {
                if (e->seg[i].write && e->seg[i].len > 4) {
                    d->sessions[si].surf_pa[d->sessions[si].nsurf] = e->seg[i].addr;
                    d->sessions[si].surf_len[d->sessions[si].nsurf] = e->seg[i].len;
                    d->sessions[si].nsurf++;
                }
            }
        }
        int handled = hv_vtdec_handle_host_reply(d, &parsed, &status);
        (void)handled;
        has_reply = 0;
        rlen = 0;
    } else {
        has_reply = hv_vtdec_answer(d, msg, len, readable > len, &status, reply, sizeof reply, &rlen);
    }
    if (status) d->refused++;
    else d->answered++;
    /* the synchronous status in the element's 4-byte writable slot (big-endian, HV_VTDEC_LE
       says otherwise; nothing written in probe mode) */
    uint32_t written = 0;
    if (!d->probe && hv_virtq_writable(e) >= 4) {
        uint8_t slot[4];
        if (d->status_le) memcpy(slot, &status, 4);
        else be32put(slot, (uint32_t)status);
        written = hv_virtq_write(v, e, 0, slot, 4) == 4 ? 4 : 0;
    }
    hv_virtq_push(v, q, e, written);
    if (log && !d->probe) {
        HvVtdecMsg m;
        if (hv_vtdec_msg_parse(&m, msg, len))
            fprintf(stderr, "vtdec: q%d %c%c%c%c: status %d, reply %u bytes\n", q, m.type[0],
                    m.type[1], m.type[2], m.type[3], status, rlen);
        else
            fprintf(stderr, "vtdec: q%d: unreadable, status %d\n", q, status);
    }
    if (has_reply) {
        d->replies++;
        reply_now_or_wait(d, reply, rlen, log, raised);
    }
}

static void vtdec_notify(HvVirtio *v, int q) {
    HvVtdec *d = v->dev;
    d->notifies++;
    int log = say(d);
    if (log) fprintf(stderr, "vtdec: queue %d notified\n", q);
    int raised = 0;
    flush_pending(d, log, &raised); /* replies waiting for queue 1's buffers */
    if (q != 0) {
        /* queue 1 carries the guest's receive buffers, not requests: taking them here (as
           requests) completes them with a bogus status, and the guest's driver spins forever. */
        if (raised) hv_virtio_interrupt(v);
        return;
    }
    HvVirtqElem e;
    int n, done = 0;
    while ((n = hv_virtq_pop(v, q, &e)) != 0) {
        if (n < 0) {
            /* a broken element: given back untouched, or the driver's free list corrupts */
            hv_virtq_push(v, q, &e, 0);
            if (log) fprintf(stderr, "vtdec: q%d: a broken element given back untouched\n", q);
            break;
        }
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
        handle_request(d, q, &e, log, &raised);
        done = 1;
    }
    flush_pending(d, log, &raised);
    if (done || raised) hv_virtio_interrupt(v);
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
    d->vio.notify = vtdec_notify;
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
    d->probe = getenv("HV_VTDEC_PROBE") != NULL;      /* the first device: logs, answers nothing */
    d->status_le = getenv("HV_VTDEC_LE") != NULL;     /* research: the status slot's byte order */
    const char *lv = getenv("HV_VTDEC_LIST");
    d->advertise = (lv == NULL) || (strcmp(lv, "0") != 0); /* on by default; HV_VTDEC_LIST=0 turns it off */
    d->decode = hv_vtdec_decode_new();
    d->log = getenv("HV_VTDEC_LOG") != NULL || (m && m->log >= 2);
    int slot = hv_pcie_attach(bus, &d->vio.pci);
    if (slot < 0) {
        free(d);
        return NULL;
    }
    if (d->log) {
        int hw = hv_vtdec_hardware();
        fprintf(stderr, "vtdec: 106b:1a03 at PCI slot %d (%d queues, features 0x%llx; %s), hardware decoders: H.264 %s, HEVC %s\n",
                slot, nq, (unsigned long long)features, d->probe ? "probe" : "answers vtpv",
                hw & (1 << HV_VTDEC_H264) ? "yes" : "no",
                hw & (1 << HV_VTDEC_HEVC) ? "yes" : "no");
    }
    return d;
}

int hv_vtdec_send(HvVtdec *d, const uint8_t *msg, uint32_t len) {
    if (!d) return 0;
    int raised = 0;
    int r = deliver_reply(d, msg, len, d->log);
    if (r) { d->delivered++; raised = 1; }
    if (raised) hv_virtio_interrupt(&d->vio);
    return r;
}

void hv_vtdec_destroy(HvVtdec *d) {
    if (!d) return;
    free(d->pend);
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) free(d->sessions[i].sbf);
    hv_vtdec_decode_free((HvVtdecDecode *)d->decode);
    free(d);
}

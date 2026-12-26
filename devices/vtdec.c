#include "vtdec.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "pvg_lite.h"
#include "pvg_surface.h"
#include "vtdec_decode.h"
#include "vtdec_wire.h"

/* The responder (see vtdec.h for the transport): queue 0's requests are answered in place — the
   synchronous status in the element's 4-byte writable slot, the reply message on queue 1's
   receive buffers, waiting in the outbox while the guest has offered none. The protocol is
   devices/vtdec_wire.c's (the vtpv messages, the replies, the binary property lists).
   A message that lends the guest's surface names it by IOSurface ID in its leading "subs"
   atom; that ID is the PVG mapper's mapping id, so the device reads the surface's descriptor
   and guest pages through pvg (hv_vtdec_set_pvg, below) and writes the decoded picture into
   them before the status goes back. */

/* The PVG mapper's surfaces, as the guest's VideoToolbox messages lend them: the mapper's
   descriptor (devices/pvg_lite.c's hv_pvg_lite_surface) lays out the IOSurface, and its page
   list (devices/pvg_surface.c) gives the guest's 16 KB pages. */
static const void *lent_phys(void *opaque, uint64_t pa, uint64_t length) {
    return hv_pvg_lite_phys((HvPvgLite *)opaque, pa, length);
}

static int lent_open(void *ctx, uint64_t id, HvVtdecSurface *s) {
    HvPvgLite *pvg = ctx;
    if (!pvg || !s || !id || id > 0xffffffffull) return 0;
    const uint8_t *desc = hv_pvg_lite_surface(pvg, (uint32_t)id);
    if (!desc) return 0;
    int compact = hv_pvg_lite_old_driver(pvg) != 0;
    if (!hv_vtdec_surface_descriptor(desc, compact ? 0x200 : 0x400, compact, s)) return 0;
    if (!s->page_list || !s->npages || s->npages > 4096ull * 4096ull) return 0;
    uint32_t *pages = hv_pvg_surface_pages(pvg, lent_phys, s->page_list, s->npages);
    if (!pages) return 0;
    s->pages = pages;
    s->opaque = pvg;
    return 1;
}

static int lent_write(void *ctx, const HvVtdecSurface *s, uint64_t offset, const void *src,
                       uint64_t len) {
    HvPvgLite *pvg = ctx;
    if (!pvg || !s || !s->pages || !src || !len) return 0;
    if (offset > s->length || len > s->length - offset) return 0;
    const uint8_t *in = src;
    while (len) {
        uint64_t page = offset >> 14, within = offset & 0x3fffu;
        uint64_t chunk = 0x4000 - within;
        if (chunk > len) chunk = len;
        if (page >= s->npages) return 0;
        uint32_t entry = s->pages[page];
        if (!(entry & 1)) return 0; /* absent: the page stays zero */
        uint8_t *dst = hv_pvg_lite_phys(pvg, (uint64_t)(entry & ~1u) << 12, 0x4000);
        if (!dst) return 0;
        memcpy(dst + within, in, (size_t)chunk);
        offset += chunk, in += chunk, len -= chunk;
    }
    return 1;
}

static void lent_close(void *ctx, HvVtdecSurface *s) {
    (void)ctx;
    free(s->pages);
    s->pages = NULL;
    s->opaque = NULL;
}

static void lent_wrote(void *ctx, uint64_t id) {
    hv_pvg_lite_surface_written((HvPvgLite *)ctx, (uint32_t)id);
}

void hv_vtdec_set_pvg(HvVtdec *d, void *pvg) {
    if (!d) return;
    memset(&d->lent, 0, sizeof d->lent);
    if (!pvg) return;
    d->lent.ctx = pvg;
    d->lent.open = lent_open;
    d->lent.write = lent_write;
    d->lent.close = lent_close;
    d->lent.wrote = lent_wrote;
}

/* A fragmented message's ceiling: past it the fragments are dropped, not accumulated. */
#define HV_VTDEC_FRAG_MAX (8u << 20)
/* A message's ceiling: a frame's sample buffer arrives in many readable segments (a 4K HEVC
   frame is several hundred KiB), so a message is read whole up to this; past it, it is cut. */
#define HV_VTDEC_MSG_MAX (16u << 20)
/* How many bytes of a parameter a trace line shows, and of a message's head. */
#define HV_VTDEC_HEX 256

static void be32put(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v;
}

/* Whether the device still logs: HV_VTDEC_TRACE uncapped, else the first 1000 lines (so a driver
   polling a register cannot flood the log). */
static int say(HvVtdec *d) {
    if (d->trace) return 1;
    if (!d->log) return 0;
    if (d->logged < 1000) {
        d->logged++;
        return 1;
    }
    if (d->logged == 1000) {
        d->logged++;
        fprintf(stderr, "vtdec: quiet after 1000 lines (HV_VTDEC_LOG; HV_VTDEC_TRACE logs all)\n");
    }
    return 0;
}

/* A line from the message layer (the decode): the same cap as the device's own lines. */
void hv_vtdec_log(HvVtdec *d, const char *fmt, ...) {
    if (!d || !say(d)) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "vtdec:   ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* A parameter's payload, as bytes: what the log needs to read a format description or a sample
   buffer back out of a run (they are the guest's native little-endian inside, so ASCII names
   would say nothing). */
static void hexline(const uint8_t *p, uint32_t n, const char *what) {
    if (!n) return;
    uint32_t show = n < HV_VTDEC_HEX ? n : HV_VTDEC_HEX;
    for (uint32_t at = 0; at < show; at += 16) {
        fprintf(stderr, "vtdec:   %s%s", what, at ? " " : "");
        for (uint32_t i = at; i < at + 16 && i < show; i++) fprintf(stderr, "%02x", p[i]);
        fprintf(stderr, "\n");
    }
    if (show < n) fprintf(stderr, "vtdec:   %s... %u more bytes\n", what, n - show);
}

static void msg_type_str(uint32_t t, char *w) {
    hv_vtdec_fourcc_str(t, w);
}

static void param_line(void *ctx, uint32_t key, uint32_t type, const uint8_t *payload, uint32_t len) {
    int verbose = *(int *)ctx;
    char k[5], t[5];
    hv_vtdec_fourcc_str(key, k);
    hv_vtdec_fourcc_str(type, t);
    if (type == VT_T_U32 && len == 4)
        fprintf(stderr, "vtdec:   %s =u32 %u\n", k,
                (unsigned)((uint32_t)payload[0] << 24 | (uint32_t)payload[1] << 16 |
                           (uint32_t)payload[2] << 8 | payload[3]));
    else if (type == VT_T_S32 && len == 4)
        fprintf(stderr, "vtdec:   %s =s32 %d (0x%02x%02x%02x%02x)\n", k,
                (int)((uint32_t)payload[0] << 24 | (uint32_t)payload[1] << 16 |
                      (uint32_t)payload[2] << 8 | payload[3]),
                payload[0], payload[1], payload[2], payload[3]);
    else if (type == VT_T_S64 && len == 8) {
        int64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | (int64_t)(uint64_t)payload[i];
        fprintf(stderr, "vtdec:   %s =s64 %lld\n", k, (long long)v);
    } else if ((type == VT_T_32P || type == VT_T_32S) && len == 8) {
        /* a tile's pair: its source origin, its size, its output point (`,tco`, `,tcd`, `,opb`) */
        uint32_t a = (uint32_t)payload[0] << 24 | (uint32_t)payload[1] << 16 | (uint32_t)payload[2] << 8 | payload[3];
        uint32_t b = (uint32_t)payload[4] << 24 | (uint32_t)payload[5] << 16 | (uint32_t)payload[6] << 8 | payload[7];
        fprintf(stderr, "vtdec:   %s %s %u, %u\n", k, t, a, b);
    } else
        fprintf(stderr, "vtdec:   %s %s %u bytes\n", k, t, len);
    if (len && (type == VT_T_FDS || type == VT_T_SBF || type == VT_T_PLS || type == VT_T_DAT ||
                type == VT_T_UIP || type == VT_T_UUI || type == VT_T_TIM))
        hexline(payload, len, k);
    (void)verbose;
}

/* A leading atom of kind `kind` before the vtpv header: its payload and length, or 0 and NULL.
   The guest's send lends its surfaces in a 48-byte "subs" atom before the header: its payload
   is five big-endian u64 IOSurface IDs (the PVG mapper's mapping id), zero past the ones it
   lends. */
static uint32_t leading_atom(const uint8_t *b, uint32_t len, const char *kind,
                              const uint8_t **payload) {
    *payload = NULL;
    uint32_t at = 0;
    while (len - at >= 8) {
        uint32_t size = (uint32_t)b[at] << 24 | (uint32_t)b[at + 1] << 16 | (uint32_t)b[at + 2] << 8 |
                        (uint32_t)b[at + 3];
        if (size < 8 || size > len - at) return 0;
        if (!memcmp(b + at + 4, "vtpv", 4)) return 0; /* the header: nothing after it is leading */
        if (!memcmp(b + at + 4, kind, 4)) {
            *payload = b + at + 8;
            return size - 8;
        }
        at += size;
    }
    return 0;
}

/* --- the outbox: messages waiting for a receive buffer of queue 1 --- */

/* Takes a receive buffer of queue 1 and puts msg in it: 1 sent, 0 when there is no buffer big
   enough now (the message stays). A buffer too small for the message is handed back empty, as a
   driver expects its buffers back. */
static int deliver_one(HvVtdec *d, const uint8_t *msg, uint32_t len, int log) {
    HvVirtio *v = &d->vio;
    HvVirtq *q = &v->q[1];
    if (v->nq < 2 || !q->enabled || !q->avail) {
        if (log && !d->said_rx) {
            d->said_rx = 1;
            fprintf(stderr, "vtdec: queue 1 has no receive buffers (a reply waits in the outbox)\n");
        }
        return 0;
    }
    HvVirtqElem e;
    int n;
    while ((n = hv_virtq_pop(v, 1, &e)) != 0) {
        if (n < 0) {
            hv_virtq_push(v, 1, &e, 0);
            break;
        }
        uint32_t room = hv_virtq_writable(&e);
        if (room < len) {
            hv_virtq_push(v, 1, &e, 0);
            d->small_rx++;
            if (log) fprintf(stderr, "vtdec: a receive buffer of %u bytes is short of %u (given back)\n", room, len);
            continue;
        }
        uint32_t got = hv_virtq_write(v, &e, 0, msg, len);
        hv_virtq_push(v, 1, &e, got);
        if (got != len) {
            if (log) fprintf(stderr, "vtdec: %u of %u bytes into a receive buffer (a page short?)\n", got, len);
            return 0;
        }
        d->sent++;
        if (log) {
            char t[5];
            if (len >= 12 && !memcmp(msg + 4, "vtpv", 4)) {
                msg_type_str((uint32_t)msg[8] << 24 | (uint32_t)msg[9] << 16 | (uint32_t)msg[10] << 8 | msg[11], t);
                fprintf(stderr, "vtdec: sent %s (%u bytes) into queue 1's head %u (%u bytes)\n", t, len,
                        e.head, room);
            } else {
                fprintf(stderr, "vtdec: sent %u bytes into queue 1's head %u (%u bytes)\n", len, e.head, room);
            }
        }
        return 1;
    }
    return 0;
}

/* Puts msg in the outbox and sends as many as there are buffers for, oldest first. */
static void out_push(HvVtdec *d, const uint8_t *msg, uint32_t len) {
    if (d->out_n == HV_VTDEC_OUTBOX) {
        d->dropped_out++;
        if (say(d))
            fprintf(stderr, "vtdec: the outbox is full: a %u-byte message dropped (nothing to send it in)\n",
                    len);
        return;
    }
    uint32_t slot = (d->out_head + d->out_n) % HV_VTDEC_OUTBOX;
    uint8_t *copy = malloc(len);
    if (!copy) {
        d->dropped_out++;
        return;
    }
    memcpy(copy, msg, len);
    d->out[slot].b = copy;
    d->out[slot].len = len;
    d->out_n++;
}

/* Sends what the outbox holds, as far as queue 1 has buffers: 1 when anything went. */
static int out_flush(HvVtdec *d, int log) {
    int any = 0;
    while (d->out_n) {
        if (!deliver_one(d, d->out[d->out_head].b, d->out[d->out_head].len, log)) break;
        free(d->out[d->out_head].b);
        d->out[d->out_head].b = NULL;
        d->out[d->out_head].len = 0;
        d->out_head = (d->out_head + 1) % HV_VTDEC_OUTBOX;
        d->out_n--;
        any = 1;
    }
    return any;
}

int hv_vtdec_send(HvVtdec *d, const uint8_t *msg, uint32_t len) {
    if (!d || !msg || !len) return 0;
    if (d->out_n == 0 && deliver_one(d, msg, len, say(d))) {
        hv_virtio_interrupt(&d->vio);
        return 1;
    }
    out_push(d, msg, len);
    return 0;
}

/* --- the requests --- */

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

/* Whether the driver is asking the same thing again after a status that was not an error: it
   means the answer did not reach it, and it is what a run has to settle. */
static void note_answer(HvVtdec *d, uint32_t type, uint64_t reply_id, int32_t status) {
    char now[5];
    msg_type_str(type, now);
    if (d->have_last && d->last_status != 0) {
        char was[5];
        msg_type_str((uint32_t)d->last_type[0] << 24 | (uint32_t)d->last_type[1] << 16 |
                         (uint32_t)d->last_type[2] << 8 | d->last_type[3],
                     was);
        if (d->last_reply_id == reply_id) {
            d->retried++; /* the same request with the same identifier: the answer was not taken */
            if (say(d))
                fprintf(stderr, "vtdec: %s again, the same identifier, after %s was answered %d: the status was not taken\n",
                        now, was, d->last_status);
        } else if (type == VT_T_DDEC || type == VT_T_DUUI || type == VT_T_DALL) {
            d->closed_after_error++; /* closed on the session it was answered an error for */
            if (say(d))
                fprintf(stderr, "vtdec: %s closes the session %s was answered %d for: the status was taken\n",
                        now, was, d->last_status);
        }
    }
    d->last_type[0] = (uint8_t)(type >> 24), d->last_type[1] = (uint8_t)(type >> 16);
    d->last_type[2] = (uint8_t)(type >> 8), d->last_type[3] = (uint8_t)type;
    d->last_reply_id = reply_id;
    d->last_status = status;
    d->have_last = 1;
}

/* One whole message: answered, its status in the slot, its reply (if any) to the outbox. */
static void handle_message(HvVtdec *d, HvVirtqElem *e, int q, const uint8_t *msg, uint32_t len,
                           int log) {
    HvVirtio *v = &d->vio;
    d->elem = e; /* where a message lends no surface the mapper has, the element's writable segments past the slot are the fallback */
    int32_t status = HV_VTDEC_NO_ERROR;
    uint8_t reply[16384];
    uint32_t rlen = 0;
    int has_reply = 0;
    uint32_t guest_ver = 0;
    HvVtdecMsg parsed;
    int parsed_ok = hv_vtdec_msg_parse(&parsed, msg, len);
    int is_reply = parsed_ok && (parsed.flags & VT_FLAG_REPLY_TO_HOST);
    uint32_t type = parsed_ok ? hv_vtdec_msg_type(&parsed) : 0;
    uint64_t reply_id = parsed_ok ? parsed.reply_id : 0;
    if (log && !d->probe && parsed_ok) {
        char t[5];
        msg_type_str(type, t);
        fprintf(stderr, "vtdec: q%d %s%s, reply id %llu, uuid %02x%02x%02x%02x-%02x%02x-...\n", q, t,
                is_reply ? " (the guest's answer)" : "",
                (unsigned long long)reply_id, parsed.uuid[0], parsed.uuid[1], parsed.uuid[2],
                parsed.uuid[3], parsed.uuid[4], parsed.uuid[5]);
        int verbose = d->trace;
        hv_vtdec_msg_walk(&parsed, param_line, &verbose);
        /* The leading atoms before the header: the guest's "subs" atom names the lent
           surface by its IOSurface ID (five big-endian u64 words; the message parser keeps
           the first nonzero one as the surface the answer writes into). */
        const uint8_t *subs = NULL;
        uint32_t subs_len = leading_atom(msg, len, "subs", &subs);
        if (subs_len) {
            if (parsed.surface)
                fprintf(stderr, "vtdec:   subs lends surface %llu\n",
                        (unsigned long long)parsed.surface);
            else
                fprintf(stderr, "vtdec:   subs lends no surface (%u bytes)\n", subs_len);
            if (d->trace) hexline(subs, subs_len, "subs");
        }
    }
    if (is_reply) {
        /* the guest's answer to a request of ours (Dbuf, Demt): never a reply of its own */
        hv_vtdec_handle_host_reply(d, &parsed, &status);
    } else {
        has_reply = hv_vtdec_answer(d, msg, len, &status, reply, sizeof reply, &rlen, &guest_ver);
        if (log && guest_ver)
            fprintf(stderr, "vtdec:   the guest speaks protocol %u\n", guest_ver);
    }
    if (status) d->refused++;
    else d->answered++;
    /* the synchronous status in the element's 4-byte writable slot (big-endian, HV_VTDEC_LE says
       otherwise; nothing written in probe mode) */
    uint32_t written = 0;
    if (!d->probe && hv_virtq_writable(e) >= 4) {
        uint8_t slot[4];
        if (d->status_le) memcpy(slot, &status, 4);
        else be32put(slot, (uint32_t)status);
        written = hv_virtq_write(v, e, 0, slot, 4) == 4 ? 4 : 0;
    }
    hv_virtq_push(v, q, e, written);
    if (log && !d->probe && parsed_ok) {
        char t[5];
        msg_type_str(type, t);
        fprintf(stderr, "vtdec:   %s: status %d written to the slot (%u bytes completed), %s\n", t,
                status, written, has_reply && rlen ? "a reply follows" : "no reply");
    } else if (log && !d->probe) {
        fprintf(stderr, "vtdec:   unreadable: status %d written to the slot (%u bytes completed)\n",
                status, written);
    }
    if (!d->probe && parsed_ok) note_answer(d, type, reply_id, status);
    if (has_reply && rlen) {
        d->replies++;
        out_push(d, reply, rlen);
    }
    d->elem = NULL;
}

/* How many bytes of a message come after its header atom: what a fragment contributes to the
   joined message (each fragment's own header is dropped, the last one's kept). */
static uint32_t after_header(const uint8_t *b, uint32_t len) {
    uint32_t at = 0;
    while (len - at >= 8) {
        uint32_t size = b[at] << 24 | b[at + 1] << 16 | b[at + 2] << 8 | b[at + 3];
        if (size < 8 || size > len - at) return 0;
        if (!memcmp(b + at + 4, "vtpv", 4)) {
            if (size < VT_HEADER_SIZE) return 0;
            return VT_HEADER_SIZE; /* the header: what follows it is the fragment's parameters */
        }
        at += size;
    }
    return 0;
}

/* A message, or a fragment of one: the fragments are joined (the guest splits a sample buffer),
   and only the whole one is answered. The joined message is the last fragment as it came (its
   header carries the reply identifier the guest waits on), then every earlier fragment's
   parameters in order, so the whole reads as one message with all of them. A fragment's element
   is completed at once with no error, as its own dequeue expects. */
static void handle_request(HvVtdec *d, HvVirtqElem *e, int q, int log) {
    HvVirtio *v = &d->vio;
    /* A message is held whole in the element's readable segments: a frame's sample buffer
       arrives in many of them (a 4K HEVC frame is hundreds of KiB). Read all of it, up to
       HV_VTDEC_MSG_MAX; anything beyond is cut and said so. */
    uint32_t need = hv_virtq_readable(e);
    uint32_t cap = need < HV_VTDEC_MSG_MAX ? need : HV_VTDEC_MSG_MAX;
    if (!cap) cap = 1;
    uint8_t *head = malloc(cap);
    if (!head) {
        /* out of memory: answered malformed, completed with nothing */
        static const uint8_t nothing[4] = {0};
        handle_message(d, e, q, nothing, 0, log);
        return;
    }
    uint32_t len = hv_virtq_read(v, e, 0, head, cap);
    if (log && need > cap)
        fprintf(stderr, "vtdec: q%d head %u: a message of %u bytes, only %u read (HV_VTDEC_MSG_MAX)\n",
                q, e->head, need, len);
    HvVtdecMsg m;
    if (!hv_vtdec_msg_parse(&m, head, len)) {
        /* not a message at all: answered malformed in the slot, completed with nothing */
        handle_message(d, e, q, head, len, log);
        free(head);
        return;
    }
    int more = (m.flags & VT_FLAG_MORE_FRAGMENTS) != 0;
    uint32_t skip = after_header(head, len);
    int partial = d->frag_len != 0;
    if (more) {
        uint32_t add = skip && skip <= len ? len - skip : 0;
        if (d->frag_len + add > HV_VTDEC_FRAG_MAX) {
            d->frag_len = 0;
            if (log) fprintf(stderr, "vtdec: a fragmented message past %u bytes: dropped\n", HV_VTDEC_FRAG_MAX);
        } else if (add) {
            if (d->frag_len + add > d->frag_cap) {
                uint32_t grow = d->frag_len + add + 65536;
                uint8_t *p = realloc(d->frag, grow);
                if (p) d->frag = p, d->frag_cap = grow;
            }
            if (d->frag && d->frag_len + add <= d->frag_cap) {
                memcpy(d->frag + d->frag_len, head + skip, add);
                d->frag_len += add;
                d->fragments++;
            }
        }
        /* a fragment's element goes back at once, status no error */
        uint32_t written = 0;
        if (!d->probe && hv_virtq_writable(e) >= 4) {
            uint8_t slot[4] = {0}; /* zero either way */
            written = hv_virtq_write(v, e, 0, slot, 4) == 4 ? 4 : 0;
        }
        hv_virtq_push(v, q, e, written);
        if (log) fprintf(stderr, "vtdec: q%d: fragment of %u bytes (%u of its parameters kept, %u so far), more to come\n",
                         q, len, add, d->frag_len);
        free(head);
        return;
    }
    if (partial) {
        /* the last fragment ends the message: its own bytes, then what was kept of the rest */
        uint32_t whole = len + d->frag_len;
        uint8_t *buf = malloc(whole);
        if (buf) {
            memcpy(buf, head, len);
            memcpy(buf + len, d->frag, d->frag_len);
            if (log) fprintf(stderr, "vtdec: q%d: last fragment of %u bytes: a message of %u\n", q, len, whole);
            handle_message(d, e, q, buf, whole, log);
            free(buf);
        } else {
            handle_message(d, e, q, head, len, log);
        }
        d->frag_len = 0;
        free(head);
        return;
    }
    handle_message(d, e, q, head, len, log);
    free(head);
}

/* Logs every element's segments and the message it carries: the trace view of a request. */
static void log_element(HvVtdec *d, int q, const HvVirtqElem *e) {
    fprintf(stderr, "vtdec: q%d head %u: %d segs, %u writable\n", q, e->head, e->nseg,
            hv_virtq_writable(e));
    for (int i = 0; i < e->nseg && i < 8; i++)
        fprintf(stderr, "vtdec:   seg %d %s 0x%llx +%u\n", i, e->seg[i].write ? "w" : "r",
                (unsigned long long)e->seg[i].addr, e->seg[i].len);
    if (e->nseg > 8) fprintf(stderr, "vtdec:   (%d more segments)\n", e->nseg - 8);
    uint8_t b[64];
    uint32_t got = hv_virtq_read(&d->vio, e, 0, b, sizeof b);
    if (got) hexline(b, got, "");
    /* what the driver left in the writable slot before the status goes in: a length, a pointer?
       If it never has anything but zeros, the slot is only the status's. */
    uint8_t slot[16] = {0};
    uint32_t sl = 0;
    for (int i = 0; i < e->nseg && sl < sizeof slot; i++) {
        if (!e->seg[i].write) continue;
        uint32_t n = e->seg[i].len < sizeof slot - sl ? e->seg[i].len : (uint32_t)sizeof slot - sl;
        uint8_t *p = hv_phys_ptr(d->vio.m, e->seg[i].addr, n);
        if (p) memcpy(slot + sl, p, n);
        sl += n;
    }
    if (sl) {
        fprintf(stderr, "vtdec:   slot before:");
        for (uint32_t i = 0; i < sl && i < 8; i++) fprintf(stderr, " %02x", slot[i]);
        fprintf(stderr, "\n");
    }
}

static void log_queue(HvVtdec *d, int q) {
    HvVirtq *vq = &d->vio.q[q];
    fprintf(stderr, "vtdec:   q%d: desc 0x%llx, avail 0x%llx, used 0x%llx, size %u, enabled %u\n", q,
            (unsigned long long)vq->desc, (unsigned long long)vq->avail,
            (unsigned long long)vq->used, vq->size, vq->enabled);
    if (!vq->avail) return;
    /* the rings' indexes, as both sides see them: the avail index and how much of it was taken,
       the used index and how much was written */
    if (vq->size && hv_phys_ptr(d->vio.m, vq->avail, 4 + 2u * vq->size)) {
        uint16_t idx, last;
        memcpy(&idx, hv_phys_ptr(d->vio.m, vq->avail, 4 + 2u * vq->size) + 2, 2);
        last = vq->last_avail;
        fprintf(stderr, "vtdec:   q%d avail idx %u, taken %u (%u waiting)\n", q, idx, last,
                (uint16_t)(idx - last));
    }
    if (vq->used && hv_phys_ptr(d->vio.m, vq->used, 4 + 8u * vq->size)) {
        uint16_t idx;
        memcpy(&idx, hv_phys_ptr(d->vio.m, vq->used, 4 + 8u * vq->size) + 2, 2);
        fprintf(stderr, "vtdec:   q%d used idx %u\n", q, idx);
    }
}

static void vtdec_notify(HvVirtio *v, int q) {
    HvVtdec *d = v->dev;
    d->notifies++;
    int log = say(d);
    if (log) fprintf(stderr, "vtdec: queue %d notified, outbox %u\n", q, d->out_n);
    if (d->trace) log_queue(d, q);
    int raised = 0;
    if (q != 0) {
        /* queue 1 carries the guest's receive buffers, not requests: whatever it holds takes
           replies, and its elements are never requests (completing one as a request answers the
           guest's driver with a bogus status and makes it spin). */
        if (out_flush(d, log)) raised = 1;
        if (log && d->out_n) fprintf(stderr, "vtdec: %u replies still wait for a receive buffer\n", d->out_n);
        if (raised) hv_virtio_interrupt(v);
        return;
    }
    /* a reply waiting may go now: a guest that posts buffers without kicking is the case to see */
    if (out_flush(d, log)) raised = 1;
    HvVirtqElem e;
    int n, done = 0;
    while ((n = hv_virtq_pop(v, q, &e)) != 0) {
        if (n < 0) {
            /* a broken element: given back untouched, or the driver's free list corrupts */
            hv_virtq_push(v, q, &e, 0);
            if (log) fprintf(stderr, "vtdec: q%d: a broken element given back untouched\n", q);
            break;
        }
        if (d->trace) log_element(d, q, &e);
        handle_request(d, &e, q, log);
        done = 1;
    }
    /* a Dbuf past its wait fails its frame now: no timer thread, the kicks are the clock, and
       the sends it makes flush with the one below */
    hv_vtdec_wire_timeout(d);
    if (out_flush(d, log)) raised = 1;
    if (done || raised) hv_virtio_interrupt(v);
}

/* Whether a switch of the engine settings is on: set and not "0" (the settings write every
   switch to the environment, the off ones too, as "0", so a value being there says nothing). */
static int env_on(const char *name) {
    const char *v = getenv(name);
    return v && strcmp(v, "0") != 0;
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
    d->probe = env_on("HV_VTDEC_PROBE");      /* the first device: logs, answers nothing */
    d->status_le = env_on("HV_VTDEC_LE");      /* research: the status slot's byte order */
    const char *lv = getenv("HV_VTDEC_LIST");
    d->advertise = (lv == NULL) || (strcmp(lv, "0") != 0); /* on by default; HV_VTDEC_LIST=0 turns it off */
    d->tiles_on = 1; /* on by default; HV_VTDEC_TILES=0 refuses dsts again */
    {
        const char *tv = getenv("HV_VTDEC_TILES");
        if (tv && strcmp(tv, "0") == 0) d->tiles_on = 0;
    }
    d->decode = hv_vtdec_decode_new();
    d->trace = env_on("HV_VTDEC_TRACE");
    d->log = d->trace || env_on("HV_VTDEC_LOG") || (m && m->log >= 2);
    int slot = hv_pcie_attach(bus, &d->vio.pci);
    if (slot < 0) {
        free(d);
        return NULL;
    }
    if (d->log) {
        int hw = hv_vtdec_hardware();
        fprintf(stderr, "vtdec: 106b:1a03 at PCI slot %d (%d queues, features 0x%llx; %s), hardware decoders: H.264 %s, HEVC %s\n",
                slot, nq, (unsigned long long)features,
                d->probe ? "probe" : "answers vtpv, opens sessions and decodes frames",
                hw & (1 << HV_VTDEC_H264) ? "yes" : "no", hw & (1 << HV_VTDEC_HEVC) ? "yes" : "no");
        if (d->trace) fprintf(stderr, "vtdec: tracing every message, payload and queue (HV_VTDEC_TRACE)\n");
    }
    return d;
}

void hv_vtdec_destroy(HvVtdec *d) {
    if (!d) return;
    if (d->log)
        fprintf(stderr,
                "vtdec: end: %llu requests answered, %llu refused; %llu replies built, %llu sent, "
                "%llu still waiting; %llu too-small buffers, %llu messages dropped; %llu fragments "
                "kept; %llu retried after a status, %llu closed on one; %llu frames decoded, %llu "
                "failed to decode; config %u reads %u writes\n",
                (unsigned long long)d->answered, (unsigned long long)d->refused,
                (unsigned long long)d->replies, (unsigned long long)d->sent,
                (unsigned long long)d->out_n, (unsigned long long)d->small_rx,
                (unsigned long long)d->dropped_out, (unsigned long long)d->fragments,
                (unsigned long long)d->retried, (unsigned long long)d->closed_after_error,
                (unsigned long long)d->decoded, (unsigned long long)d->decode_failed, d->reads,
                d->writes);
    for (uint32_t i = 0; i < HV_VTDEC_OUTBOX; i++) free(d->out[i].b);
    free(d->frag);
    for (int i = 0; i < HV_VTDEC_MAX_SESSIONS; i++) {
        free(d->sessions[i].fd);
        free(d->sessions[i].sbf);
        free(d->sessions[i].tiles_fd);
        for (int k = 0; k < d->sessions[i].nlater; k++) free(d->sessions[i].later[k].sbf);
        free(d->sessions[i].later);
    }
    hv_vtdec_decode_free((HvVtdecDecode *)d->decode);
    free(d);
}

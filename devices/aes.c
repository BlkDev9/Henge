#include "aes.h"

#include <CommonCrypto/CommonCryptor.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Command and register layout from QEMU's hw/vmapple/aes.c. */
#define CMD_SHIFT 28
#define CMD_KEY 0x1
#define CMD_IV 0x2
#define CMD_DATA 0x5
#define CMD_STORE_IV 0x6
#define CMD_FLAG 0x8

#define REG_STATUS 0x0c
#define REG_IRQ_STATUS 0x18
#define REG_IRQ_ENABLE 0x1c
#define REG_WATERMARK 0x20
#define REG_Q_STATUS 0x24
#define REG_FLAG_INFO 0x30
#define REG_FIFO 0x200

#define IRQ_INVALID_CMD (1u << 2)
#define IRQ_FLAG (1u << 5)

#define RING_EVENTS ((uint32_t)(sizeof a->ring / sizeof a->ring[0]))

static const uint32_t key_lens[4] = {16, 24, 32, 64};

/* Built-in keys 1-3, as QEMU defines them: 32 bytes, the first byte is the index. */
static HvAesKey builtin(uint32_t sel) {
    HvAesKey k = {.len = 32};
    k.key[0] = (uint8_t)sel;
    return k;
}

/* ---- What the two pages did, for the guest's panic -------------------------------------------

   See devices/aes.h: the ring keeps the last events, the oldest overwritten, and a command keeps
   every word as it arrives. A register access that repeats the one before is a count on that
   event, so a driver polling a status register does not push the commands out of the ring. */

static HvAesEvent *aes_ring_event(HvAes *a, uint8_t kind, uint32_t off) {
    HvAesEvent *e = &a->ring[a->ring_at];
    a->ring_at = (a->ring_at + 1u) % RING_EVENTS;
    if (a->ring_len < RING_EVENTS) a->ring_len++;
    e->kind = kind;
    e->n = 0;
    e->count = 0;
    e->off = off;
    e->when = mach_absolute_time();
    return e;
}

static void aes_ring_io(HvAes *a, uint8_t kind, uint32_t off, uint32_t v) {
    HvAesEvent *last = a->ring_len ? &a->ring[(a->ring_at + RING_EVENTS - 1u) % RING_EVENTS] : NULL;
    if (last && last->kind == kind && last->off == off && last->w[0] == v && last->count < 0xffff) {
        last->count++;
        last->when = mach_absolute_time();
        return;
    }
    HvAesEvent *e = aes_ring_event(a, kind, off);
    e->count = 1;
    e->w[e->n++] = v;
}

static void aes_ring_fifo(HvAes *a, uint32_t v) {
    if (a->fifo_idx >= 17) { /* dropped: the FIFO was full (the command before it never completed) */
        aes_ring_io(a, 'X', 0, v);
        return;
    }
    if (a->fifo_idx == 0 || !a->ring_cmd || a->ring[a->ring_cmd - 1u].kind != 'C') {
        HvAesEvent *e = aes_ring_event(a, 'C', 0);
        a->ring_cmd = (uint8_t)(((a->ring_at + RING_EVENTS - 1u) % RING_EVENTS) + 1u);
        e->count = 1;
        e->w[e->n++] = v;
        return;
    }
    HvAesEvent *e = &a->ring[a->ring_cmd - 1u];
    if (e->n < (uint8_t)(sizeof e->w / sizeof e->w[0])) e->w[e->n++] = v;
}

/* The engine's state and its last events, once per machine: a panic that is the same pc and far
   every run has no trace of what the engine was doing then in a plain log, and this is what says
   which command the driver was finishing when it went off its own buffer. */
void hv_aes_dump_panic(HvAes *a) {
    if (!a || a->panic_dumped) return;
    a->panic_dumped = 1;
    fprintf(stderr, "hengevm: aes: at the panic: status %x q_status %x irq_status %x irq_enable %x watermark %x flag_info %x, "
                    "encrypt %d cbc %d, keys %u/%u bytes, fifo %u, irq %d\n",
            a->status, a->q_status, a->irq_status, a->irq_enable, a->watermark, a->flag_info, a->encrypt, a->cbc,
            a->key[0].len, a->key[1].len, a->fifo_idx, a->irq_line);
    if (!a->ring_len) return;
    uint64_t now = mach_absolute_time();
    const HvAesEvent *first = &a->ring[(a->ring_at + RING_EVENTS - a->ring_len) % RING_EVENTS];
    const HvAesEvent *newest = &a->ring[(a->ring_at + RING_EVENTS - 1u) % RING_EVENTS];
    /* The times: from the first event kept, in milliseconds (the host's counter is 24 MHz on every
       Apple Silicon it builds for), and how long before this dump the last one was. An engine that was
       idle for seconds before the panic was not what the driver was doing then. */
    fprintf(stderr, "hengevm: aes: the last %u events, oldest first (the last %.1f ms before this dump, the first %.1f ms before):\n",
            a->ring_len, (double)(now - newest->when) / 24e3, (double)(now - first->when) / 24e3);
    for (uint32_t i = 0; i < a->ring_len; i++) {
        const HvAesEvent *e = &a->ring[(a->ring_at + RING_EVENTS - a->ring_len + i) % RING_EVENTS];
        double at_ms = (double)(e->when - first->when) / 24e3;
        if (e->kind == 'C') {
            fprintf(stderr, "  +%.1f aes cmd", at_ms);
            for (uint32_t k = 0; k < e->n; k++) fprintf(stderr, " %08x", e->w[k]);
            fprintf(stderr, "\n");
        } else if (e->kind == 'I') {
            fprintf(stderr, "  +%.1f aes irq line %u\n", at_ms, e->w[0]);
        } else if (e->kind == 'X') {
            fprintf(stderr, "  +%.1f aes fifo full: word %08x dropped\n", at_ms, e->w[0]);
        } else if (e->kind == 'R') {
            fprintf(stderr, "  +%.1f aes read %s+%x = %x%s\n", at_ms, e->off & 0x10000u ? "aes2 " : "", e->off & 0xffffu,
                    e->w[0], e->count > 1 ? " (again)" : "");
        } else {
            fprintf(stderr, "  +%.1f aes write %s+%x = %x%s\n", at_ms, e->off & 0x10000u ? "aes2 " : "", e->off & 0xffffu,
                    e->w[0], e->count > 1 ? " (again)" : "");
        }
    }
}

static void update_irq(HvAes *a) {
    int level = (a->irq_status & a->irq_enable) != 0;
    if (level == a->irq_line) return; /* the GIC already has this level: no rescan under its lock */
    aes_ring_io(a, 'I', 0, (uint32_t)level);
    a->irq_line = level;
    hv_gicv3_set_irq(a->gic, a->intid, level);
}

static int has_payload(HvAes *a, uint32_t words) {
    return a->fifo_idx >= words + 1;
}

static void drop_cryptors(HvAes *a, uint32_t ctx) {
    for (int enc = 0; enc < 2; enc++)
        for (int cbc = 0; cbc < 2; cbc++)
            if (a->cryptor[ctx][enc][cbc]) {
                CCCryptorRelease((CCCryptorRef)a->cryptor[ctx][enc][cbc]);
                a->cryptor[ctx][enc][cbc] = NULL;
            }
}

void hv_aes_free(HvAes *a) {
    if (!a) return;
    drop_cryptors(a, 0);
    drop_cryptors(a, 1);
    free(a->tmp);
    free(a);
}

static int cmd_key(HvAes *a) {
    uint32_t cmd = a->fifo[0];
    uint32_t sel = (cmd >> 24) & 7, ctx = (cmd >> 27) & 1, mode = (cmd >> 16) & 3;
    if (mode > 1) { /* only ECB (0) and CBC (1); drop the command */
        if (a->m->log) fprintf(stderr, "hengevm: aes: key command %08x asks for mode %u (not modelled)\n", cmd, mode);
        return 1;
    }
    a->cbc = mode == 1;
    a->encrypt = (cmd >> 20) & 1;
    if (sel) {
        static unsigned seen;
        if (!(seen & (1u << sel)) && a->m->log) {
            seen |= 1u << sel;
            fprintf(stderr, "hengevm: aes: key select %u (cmd %08x)%s\n", sel, cmd, sel <= 3 ? "" : " not modelled");
        }
        if (sel <= 3) {
            HvAesKey bk = builtin(sel);
            if (a->key[ctx].len != bk.len || memcmp(a->key[ctx].key, bk.key, bk.len) != 0) {
                a->key[ctx] = bk;
                drop_cryptors(a, ctx);
            }
        }
        return 1;
    }
    uint32_t len = key_lens[(cmd >> 22) & 3];
    if (len > sizeof a->key[ctx].key) return 1;
    if (!has_payload(a, len / 4)) return 0; /* wait for the key words */
    if (a->key[ctx].len != len || memcmp(a->key[ctx].key, &a->fifo[1], len) != 0) {
        memcpy(a->key[ctx].key, &a->fifo[1], len);
        a->key[ctx].len = len;
        drop_cryptors(a, ctx);
    }
    return 1;
}

static int cmd_iv(HvAes *a) {
    uint32_t ctx = (a->fifo[0] >> 26) & 3;
    if (!has_payload(a, 4)) return 0;
    memcpy(a->iv[ctx], &a->fifo[1], 16);
    return 1;
}

static int cmd_data(HvAes *a) {
    if (!has_payload(a, 3)) return 0;
    uint32_t cmd = a->fifo[0];
    uint32_t key_ctx = (cmd >> 27) & 1, iv_ctx = (cmd >> 25) & 3, len = cmd & 0xffffff;
    uint64_t src = a->fifo[2] | (((uint64_t)a->fifo[1] << 16) & 0xffff00000000ull);
    uint64_t dst = a->fifo[3] | (((uint64_t)a->fifo[1] << 32) & 0xffff00000000ull);
    HvAesKey *k = &a->key[key_ctx];
    if (k->len != 16 && k->len != 24 && k->len != 32) {
        if (a->m->log) fprintf(stderr, "hengevm: aes: data command %08x with a %u-byte key (not modelled)\n", cmd, k->len);
        return 1;
    }
    uint8_t *in = hv_phys_ptr(a->m, src, len), *out = hv_phys_ptr(a->m, dst, len);
    if (!in || !out) {
        if (a->m->log) fprintf(stderr, "hengevm: aes: DMA outside RAM (%llx -> %llx, %u bytes)\n",
                               (unsigned long long)src, (unsigned long long)dst, len);
        return 1;
    }
    if (!len) return 1;
    if (len & 15) { /* a cached CCCryptorRef keeps a partial block for the next call: refuse, as CCCrypt did */
        if (a->m->log) fprintf(stderr, "hengevm: aes: unaligned length %u\n", len);
        return 1;
    }
    size_t moved = 0;
    /* The cipher cannot write over bytes it has not read yet. A command whose source and destination
       do not overlap writes straight into the guest's destination (no copy at all); an in-place or
       overlapping one goes through a scratch buffer kept on the device instead of a malloc/free
       per command. */
    uint8_t *dstp = out;
    uintptr_t in_a = (uintptr_t)in, out_a = (uintptr_t)out;
    int overlap = in_a < out_a + len && out_a < in_a + len;
    if (overlap) {
        if (a->tmp_cap < len) {
            uint8_t *n = realloc(a->tmp, len);
            if (!n) {
                if (a->m->log) fprintf(stderr, "hengevm: aes: no memory for a %u-byte command\n", len);
                return 1;
            }
            a->tmp = n;
            a->tmp_cap = len;
        }
        dstp = a->tmp;
    }
    int enc = a->encrypt ? 1 : 0, cbc = a->cbc ? 1 : 0;
    CCCryptorRef ref = (CCCryptorRef)a->cryptor[key_ctx][enc][cbc];
    CCCryptorStatus st = kCCSuccess;
    if (!ref) {
        st = CCCryptorCreate(enc ? kCCEncrypt : kCCDecrypt, kCCAlgorithmAES, cbc ? 0 : kCCOptionECBMode,
                             k->key, k->len, cbc ? (const void *)a->iv[iv_ctx] : NULL, &ref);
        if (st == kCCSuccess) a->cryptor[key_ctx][enc][cbc] = (void *)ref;
    } else if (cbc) {
        st = CCCryptorReset(ref, a->iv[iv_ctx]);
    }
    if (st == kCCSuccess) {
        moved = 0;
        st = CCCryptorUpdate(ref, in, len, dstp, len, &moved);
    }
    if (st == kCCSuccess) {
        /* The CBC chaining register is the last ciphertext block once the job is done, as the engine's
           IV is on the real hardware: `STORE_IV` (cmd_store_iv) hands it to the guest, and a caller that
           saves it after one job and resumes the chain with it on the next reads it back from there. Left
           as the IV the job started with -- as QEMU leaves it -- the stored IV is the one the guest itself
           wrote before the job, and the next chunk of a chained CBC job starts on the wrong chain. */
        if (a->cbc && len >= 16) {
            /* Before the copy: an in-place job (src == dst) has overwritten the ciphertext by then. */
            memcpy(a->iv[iv_ctx], a->encrypt ? dstp + len - 16 : in + len - 16, 16);
        }
        if (dstp != out) memcpy(out, dstp, len);
        hv_dma_written(a->m, dst, len);
    } else if (a->m->log) fprintf(stderr, "hengevm: aes: cipher failed (%d), length %u\n", (int)st, len);
    return 1;
}

static int cmd_store_iv(HvAes *a) {
    if (!has_payload(a, 1)) return 0;
    uint32_t cmd = a->fifo[0];
    uint32_t ctx = (cmd >> 26) & 3;
    uint64_t addr = a->fifo[1] | (((uint64_t)cmd << 32) & 0xff00000000ull);
    hv_phys_write(a->m, addr, a->iv[ctx], 16);
    return 1;
}

static void fifo_process(HvAes *a) {
    if (!a->fifo_idx) return;
    static int aes_log = -1;
    if (aes_log < 0) aes_log = getenv("HENGEVM_AES_LOG") != NULL;
    if (a->m->log >= 1 && aes_log)
        fprintf(stderr, "hengevm: aes cmd %x (word %u of command %08x)\n", a->fifo[0] >> CMD_SHIFT, a->fifo_idx, a->fifo[0]);
    int done;
    switch (a->fifo[0] >> CMD_SHIFT) {
    case CMD_KEY: done = cmd_key(a); break;
    case CMD_IV: done = cmd_iv(a); break;
    case CMD_DATA: done = cmd_data(a); break;
    case CMD_STORE_IV: done = cmd_store_iv(a); break;
    case CMD_FLAG:
        /* Commands complete as they arrive, so a flag raises its interrupt at once. */
        if ((a->fifo[0] >> 27) & 1) a->irq_status |= IRQ_FLAG;
        a->flag_info = a->fifo[0] & 0xff;
        done = 1;
        break;
    default:
        if (a->m->log) fprintf(stderr, "hengevm: aes: unknown command %08x\n", a->fifo[0]);
        a->irq_status |= IRQ_INVALID_CMD;
        done = 1;
        break;
    }
    if (done) a->fifo_idx = 0;
}

static uint64_t aes1_read(void *opaque, uint64_t off, unsigned size) {
    (void)size;
    HvAes *a = opaque;
    uint64_t v = 0;
    switch (off) {
    case REG_STATUS: v = a->status; break;
    case REG_IRQ_STATUS: v = a->irq_status; break;
    case REG_IRQ_ENABLE: v = a->irq_enable; break;
    case REG_WATERMARK: v = a->watermark; break;
    case REG_Q_STATUS: v = a->q_status; break;
    case REG_FLAG_INFO: v = a->flag_info; break;
    default:
        if (a->m->log >= 2) fprintf(stderr, "hengevm: aes: read of unknown offset %llx\n", (unsigned long long)off);
        break;
    }
    aes_ring_io(a, 'R', (uint32_t)off, (uint32_t)v);
    return v;
}

static void aes1_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    (void)size;
    HvAes *a = opaque;
    switch (off) {
    case REG_IRQ_STATUS: a->irq_status &= ~(uint32_t)v; break;
    case REG_IRQ_ENABLE: a->irq_enable = (uint32_t)v; break;
    case REG_FIFO:
        aes_ring_fifo(a, (uint32_t)v);
        if (a->fifo_idx < 17) a->fifo[a->fifo_idx++] = (uint32_t)v;
        fifo_process(a);
        break;
    default:
        if (a->m->log >= 2) fprintf(stderr, "hengevm: aes: write of unknown offset %llx\n", (unsigned long long)off);
        aes_ring_io(a, 'W', (uint32_t)off, (uint32_t)v);
        return;
    }
    if (off != REG_FIFO) aes_ring_io(a, 'W', (uint32_t)off, (uint32_t)v);
    update_irq(a);
}

static uint64_t aes2_read(void *opaque, uint64_t off, unsigned size) {
    HvAes *a = opaque;
    (void)size;
    uint64_t v = 0;
    if ((off & 3) == 0 && off / 4 < sizeof a->aes2_regs / sizeof a->aes2_regs[0]) {
        unsigned i = (unsigned)(off / 4);
        v = a->aes2_regs[i];
        if (a->m->log && !(a->aes2_logged & (1u << i))) {
            a->aes2_logged |= 1u << i;
            fprintf(stderr, "hengevm: aes2: read +%llx = %llx\n", (unsigned long long)off, (unsigned long long)v);
        }
    }
    aes_ring_io(a, 'R', 0x10000u | (uint32_t)off, (uint32_t)v);
    return v;
}

static void aes2_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvAes *a = opaque;
    (void)size;
    if ((off & 3) == 0 && off / 4 < sizeof a->aes2_regs / sizeof a->aes2_regs[0])
        a->aes2_regs[off / 4] = (uint32_t)v;
    if (a->m->log) fprintf(stderr, "hengevm: aes2: write +%llx = %llx\n", (unsigned long long)off, (unsigned long long)v);
    aes_ring_io(a, 'W', 0x10000u | (uint32_t)off, (uint32_t)v);
}

HvAes *hv_aes_create(HvMachine *m, HvGic *gic, uint64_t pa1, uint64_t pa2, int intid) {
    HvAes *a = calloc(1, sizeof *a);
    a->m = m;
    a->gic = gic;
    a->intid = intid;
    a->status = 0x3f80; /* QEMU's reset values */
    a->q_status = 2;
    hv_machine_add_mmio(m, pa1, 0x4000, a, aes1_read, aes1_write, "aes");
    m->mmio[m->nmmio - 1].fast_read = hv_aes_fast_read; /* status reads without the helper's SIMD save */
    hv_machine_add_mmio(m, pa2, 0x4000, a, aes2_read, aes2_write, "aes2");
    return a;
}

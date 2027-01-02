#ifndef HENGEVM_AES_H
#define HENGEVM_AES_H

#include <stddef.h>
#include <stdint.h>

#include "gicv3.h"

/* The vmapple AES engine (QEMU's hw/vmapple/aes.c): commands are pushed one
   word at a time into a FIFO; DATA commands DMA through AES-ECB or AES-CBC.
   Two 16 KB pages: the engine, and a second page that reads as zero. */
typedef struct HvAesKey {
    uint32_t len;
    uint8_t key[64];
} HvAesKey;

/* One thing an AES page did, for the ring hv_aes_dump_panic prints (see below). */
typedef struct HvAesEvent {
    uint8_t kind;      /* 'C' a command, 'R' a read, 'W' a write, 'I' the interrupt line, 'X' a word dropped */
    uint8_t n;         /* a command's words (1..17) */
    uint16_t count;    /* how many in a row were the same */
    uint32_t off;      /* the register (0x10000 | offset for the second page) */
    uint32_t w[17];    /* the command's words; a read's or write's value in w[0] */
    uint64_t when;     /* mach_absolute_time of this event (the last one, when one repeats) */
} HvAesEvent;

typedef struct HvAes {
    HvMachine *m;
    HvGic *gic;
    int intid;
    uint32_t status, q_status, irq_status, irq_enable, watermark, flag_info;
    uint32_t fifo[17];
    uint32_t fifo_idx;
    HvAesKey key[2];
    uint32_t iv[4][4];
    int encrypt, cbc;
    /* The second page (VMAPPLE_AES_2): a plain 16-word register file, as far
       as the guest shows it. QEMU answers zero at every offset and drops the
       writes; the guest writes 2 then 4 to +0 in its bring-up, so the writes
       are kept here and read back. `aes2_logged` is one bit per word a read
       has been logged once for. */
    uint32_t aes2_regs[16];
    uint32_t aes2_logged;
    /* The last events of the two pages, printed when the guest panics (hv_aes_dump_panic): a
       deterministic panic at one pc and far leaves no trace of what the engine was doing then
       in a plain log -- the command lines need HENGEVM_AES_LOG and the register accesses
       were never logged -- and the events just before it are what say which command the
       driver was finishing when it went off its own buffer. A command keeps its words as
       they arrive ('C'); a read ('R') or a write ('W') keeps its offset and value, and
       how many in a row were the same (a polling loop is one event). The slot after
       aes2_logged keeps the snapshot's AES section as it was. */
    HvAesEvent ring[64];
    uint32_t ring_at;      /* where the next event goes */
    uint32_t ring_len;     /* events kept, up to the ring's size */
    uint8_t ring_cmd;      /* the command event being filled, slot + 1 (0: none) */
    uint8_t panic_dumped;  /* the ring was printed for this machine's panic */
    int irq_line;          /* the line as last given to the GIC, for the ring's 'I' events */
    /* Scratch for an in-place (or overlapping) DATA command: CCCrypt cannot write in place here, and
       a command whose output is a different buffer is encrypted/decrypted straight into it. Grown as
       needed and kept for the next command instead of malloc/free per command. */
    uint8_t *tmp;
    size_t tmp_cap;
    /* Cached CCCryptorRefs per [key context][encrypt][cbc], kept across DATA commands (a one-shot
       CCCrypt rebuilt the key schedule every command). Dropped when that context's key changes;
       a CBC one is reset to the context's IV before each job. Not part of the snapshot. */
    void *cryptor[2][2][2];
} HvAes;

HvAes *hv_aes_create(HvMachine *m, HvGic *gic, uint64_t pa1, uint64_t pa2, int intid);
void hv_aes_free(HvAes *a);

/* The first page's status registers, read without SIMD or a call (devices/aes_fast.c): the fast
   path in the TLB-miss slow path (HvMmio.fast_read) uses it for polling loops. 1 and the value when
   handled, 0 otherwise. */
int hv_aes_fast_read(void *opaque, uint64_t off, unsigned size, uint64_t *out);

/* Print the engine's state and its last events (hv_aes_dump_panic, devices/aes.c) once per
   machine: the guest's panic calls this (devices/vmapple.c), so the log says what the AES
   pages were doing when it panicked. */
void hv_aes_dump_panic(HvAes *a);

#endif

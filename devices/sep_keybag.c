/* The SEP's user keybags, ported from Stela's stela-soc SEP
   (keystore/keybag.rs over inline_key.rs): the same codecs, key hierarchy,
   blob layout, handlers and deferred derivation, byte for byte. The sealed
   form is the SIV over HMAC-SHA256 of inline_key.rs (tag, then the key
   encrypted with a pad derived from the tag); the passcode KEK is
   PBKDF2-HMAC-SHA256 over one block, run SEP_KB_SLICE iterations per step.
   Self-contained on purpose: it links sep_crypto's HMAC and SHA only. */
#include "sep_keybag.h"

#include "sep_crypto.h"

#include <stdlib.h>
#include <string.h>

/* Stela's keybag domains (keybag.rs); the trailing NUL is part of the Rust
   byte literals, so the lengths are sizeof(literal) - 1. */
#define KB_ROOT_DOMAIN "Stela SEP keybags v1\0"
#define KB_BAG_DOMAIN "Stela SEP keybag key v1\0"
#define KB_SECRET_DOMAIN "Stela SEP keybag passcode v1\0"
#define KB_KEK_DOMAIN "Stela SEP keybag KEK v1\0"
#define KB_DEVICE_DOMAIN SEP_KB_DOMAIN_DEVICE
#define KB_PASSCODE_DOMAIN SEP_KB_DOMAIN_PASSCODE
#define KB_MAC_DOMAIN "Stela SEP keybag blob v1\0"
#define KB_TAG_DOMAIN "Stela SIV tag v1\0"
#define KB_PAD_DOMAIN "Stela SIV pad v1\0"

/* The domain literals carry a trailing NUL like Stela's Rust byte literals;
   their lengths are sizeof(literal) - 1, and the bytes are unsigned. */
#define KB_BYTES(s) ((const uint8_t *)(s))

#define KB_HAS_PASSCODE 1u
#define KB_NO_PIN (1u << 1)
#define KB_BEEN_UNLOCKED (1u << 2)
#define KB_NOTIFY_LOCK_STATE ((uint64_t)1 << 2)
#define KB_QUERY 0xffffffffu
#define KB_UNLOCK 0u
#define KB_LOCK 1u
#define KB_VERIFY_FLAGS ((uint64_t)0x200)
#define KB_ACM_SECRET ((uint64_t)0x100)
#define KB_UNLOCK_TRANSITION 0u
#define KB_LOCK_TRANSITION 1u
#define KB_LOCK_NOW ((uint64_t)1)
#define KB_HOLD_ASSERTION 5u
#define KB_DROP_ASSERTION 6u
#define KB_MAX_ASSERTIONS 4096u
#define KB_DEVICE_BAG 0u
#define KB_NO_PARENT 0xffffffffu

/* Commands Stela's keybag module recognizes (recognizes()). */
#define KB_CREATE 1u
#define KB_COPY 2u
#define KB_LOAD 3u
#define KB_CHANGE_LOCK_STATE 4u
#define KB_UNLOAD 5u
#define KB_UUID 6u
#define KB_CHANGE_SECRET 7u
#define KB_MAKE_SYSTEM 0x0du
#define KB_DEVICE_STATE_TRANSITION 0x18u
#define KB_VERIFY 0x21u

/* ---- small helpers ---- */

static uint32_t kb_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t kb_le64(const uint8_t *p)
{
    return (uint64_t)kb_le32(p) | (uint64_t)kb_le32(p + 4) << 32;
}

static void kb_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void kb_put64(uint8_t *p, uint64_t v)
{
    kb_put32(p, (uint32_t)v);
    kb_put32(p + 4, (uint32_t)(v >> 32));
}

/* HMAC(key, a || b) over a concatenated stack buffer. */
static void kb_hmac2(const uint8_t key[32], const uint8_t *a, size_t an, const uint8_t *b,
                     size_t bn, uint8_t out[32])
{
    uint8_t buf[256];
    if (an + bn > sizeof buf) {
        abort(); /* the domains and blobs here are far below this */
    }
    memcpy(buf, a, an);
    if (bn) {
        memcpy(buf + an, b, bn);
    }
    sep_hmac_sha256(key, 32, buf, an + bn, out);
}

/* ---- the SIV seal/open of inline_key.rs ---- */

/* The synthetic IV's head: HMAC(wrapping, TAG_DOMAIN || le32(|domain|) ||
   domain || le32(|aad|) || aad || key), truncated to the left 16 bytes. */
static void kb_tag(const uint8_t wrapping[32], const uint8_t *domain, size_t dlen,
                   const uint8_t *aad, size_t alen, const uint8_t key[32], uint8_t tag[16])
{
    uint8_t buf[256], full[32];
    size_t at = 0;
    const size_t tn = sizeof(KB_TAG_DOMAIN) - 1;
    memcpy(buf + at, KB_TAG_DOMAIN, tn);
    at += tn;
    kb_put32(buf + at, (uint32_t)dlen);
    at += 4;
    memcpy(buf + at, domain, dlen);
    at += dlen;
    kb_put32(buf + at, (uint32_t)alen);
    at += 4;
    memcpy(buf + at, aad, alen);
    at += alen;
    memcpy(buf + at, key, 32);
    at += 32;
    if (at > sizeof buf) {
        abort();
    }
    sep_hmac_sha256(wrapping, 32, buf, at, full);
    memcpy(tag, full, 16);
}

/* The encryption pad: HMAC(wrapping, PAD_DOMAIN || tag). */
static void kb_pad(const uint8_t wrapping[32], const uint8_t tag[16], uint8_t pad[32])
{
    uint8_t buf[64];
    const size_t pn = sizeof(KB_PAD_DOMAIN) - 1;
    memcpy(buf, KB_PAD_DOMAIN, pn);
    memcpy(buf + pn, tag, 16);
    sep_hmac_sha256(wrapping, 32, buf, pn + 16, pad);
}

void sep_kb_seal(const uint8_t wrapping[32], const uint8_t *domain, size_t domain_len,
                 const uint8_t *aad, size_t aad_len, const uint8_t key[32],
                 uint8_t sealed[SEP_KB_SEALED_BYTES])
{
    uint8_t tag[16], pad[32];
    kb_tag(wrapping, domain, domain_len, aad, aad_len, key, tag);
    kb_pad(wrapping, tag, pad);
    memcpy(sealed, tag, 16);
    for (size_t i = 0; i < 32; i++) {
        sealed[16 + i] = (uint8_t)(key[i] ^ pad[i]);
    }
}

int sep_kb_open(const uint8_t wrapping[32], const uint8_t *domain, size_t domain_len,
                const uint8_t *aad, size_t aad_len,
                const uint8_t sealed[SEP_KB_SEALED_BYTES], uint8_t key[32])
{
    uint8_t pad[32], out[32], check[16];
    kb_pad(wrapping, sealed, pad);
    for (size_t i = 0; i < 32; i++) {
        out[i] = (uint8_t)(sealed[16 + i] ^ pad[i]);
    }
    kb_tag(wrapping, domain, domain_len, aad, aad_len, out, check);
    if (memcmp(check, sealed, 16) != 0) {
        return -1;
    }
    memcpy(key, out, 32);
    return 0;
}

/* ---- the PBKDF2 derivation, in slices ---- */

static void kb_derivation_init(SepKbDerivation *d, const uint8_t password[32],
                               const uint8_t salt[SEP_KB_SALT_BYTES], uint32_t iterations)
{
    uint8_t msg[SEP_KB_SALT_BYTES + 4];
    memcpy(d->password, password, 32);
    memcpy(msg, salt, SEP_KB_SALT_BYTES);
    msg[16] = 0;
    msg[17] = 0;
    msg[18] = 0;
    msg[19] = 1; /* the block index, big endian */
    sep_hmac_sha256(d->password, 32, msg, sizeof msg, d->last);
    memcpy(d->sum, d->last, 32);
    d->left = iterations ? iterations - 1 : 0;
}

/* Run at most `slice` more iterations; 1 once all have run. */
static int kb_derivation_step(SepKbDerivation *d, uint32_t slice)
{
    uint32_t n = slice < d->left ? slice : d->left;
    uint8_t next[32];
    for (uint32_t k = 0; k < n; k++) {
        sep_hmac_sha256(d->password, 32, d->last, 32, next);
        memcpy(d->last, next, 32);
        for (size_t i = 0; i < 32; i++) {
            d->sum[i] = (uint8_t)(d->sum[i] ^ d->last[i]);
        }
    }
    d->left -= n;
    return d->left == 0;
}

/* ---- the header ---- */

static void kb_header_bytes(const SepKbHeader *h, uint8_t out[SEP_KB_HEADER_BYTES])
{
    memcpy(out, "SKB1", 4);
    kb_put32(out + 4, 1); /* version */
    kb_put32(out + 8, h->kind);
    kb_put32(out + 12, h->flags);
    memcpy(out + 16, h->uuid, SEP_KB_UUID_BYTES);
    kb_put32(out + 32, h->iterations);
    kb_put32(out + 36, h->generation);
    memcpy(out + 40, h->salt, SEP_KB_SALT_BYTES);
}

/* 0, or -1 when the bytes are not a Stela keybag version 1 header. */
static int kb_header_parse(const uint8_t *b, SepKbHeader *h)
{
    if (memcmp(b, "SKB1", 4) != 0 || kb_le32(b + 4) != 1) {
        return -1;
    }
    h->kind = kb_le32(b + 8);
    h->flags = kb_le32(b + 12);
    memcpy(h->uuid, b + 16, SEP_KB_UUID_BYTES);
    h->iterations = kb_le32(b + 32);
    h->generation = kb_le32(b + 36);
    memcpy(h->salt, b + 40, SEP_KB_SALT_BYTES);
    if (h->kind != KB_DEVICE_BAG || (h->flags & ~KB_HAS_PASSCODE) != 0 ||
        h->iterations < 1 || h->iterations > SEP_KB_MAX_ITERATIONS) {
        return -1;
    }
    return 0;
}

/* The header after a secret change: a new salt, the next generation and the
   new secret's passcode flag. Returns 0, or -1 when the generation is
   exhausted. */
static int kb_header_changed(const SepKbHeader *h, const uint8_t salt[SEP_KB_SALT_BYTES],
                             int passcode, SepKbHeader *out)
{
    if (h->generation == 0xffffffffu) {
        return -1;
    }
    *out = *h;
    memcpy(out->salt, salt, SEP_KB_SALT_BYTES);
    out->generation = h->generation + 1;
    out->flags = passcode ? KB_HAS_PASSCODE : 0;
    return 0;
}

/* ---- the bag ---- */

/* The keybag state flags (`ss`): locked (bit 0), no-pin (bit 1),
   been-unlocked (bit 2). */
static uint32_t kb_bag_state(const SepKbBag *b)
{
    uint32_t s = b->have_passcode_seed ? 0 : 1;
    if ((b->header.flags & KB_HAS_PASSCODE) == 0) {
        s |= KB_NO_PIN;
    }
    if (b->been_unlocked || (b->header.flags & KB_HAS_PASSCODE) == 0) {
        s |= KB_BEEN_UNLOCKED;
    }
    return s;
}

/* The same bag, locked as if just loaded. */
static SepKbBag kb_bag_reopened(const SepKbBag *b)
{
    SepKbBag r = *b;
    if (b->header.flags & KB_HAS_PASSCODE) {
        r.have_passcode_seed = 0;
    }
    /* A passcode-less bag keeps its open seed and counts as unlocked. */
    r.been_unlocked = (b->header.flags & KB_HAS_PASSCODE) == 0;
    r.assertions = 0;
    r.lock_pending = 0;
    return r;
}

/* Lock: drop the passcode seed of a bag with a passcode, or, while a lock
   assertion is held, remember the lock for the last drop. Returns whether
   the lock state changed. */
static int kb_bag_lock(SepKbBag *b)
{
    if ((b->header.flags & KB_HAS_PASSCODE) == 0 || !b->have_passcode_seed) {
        return 0;
    }
    if (b->assertions > 0) {
        b->lock_pending = 1;
        return 0;
    }
    b->have_passcode_seed = 0;
    return 1;
}

/* ---- the store ---- */

int sep_keybags_init(SepKeybags *kb, const uint8_t system_key_root[32], uint32_t iterations,
                     void (*fill)(void *ctx, uint8_t *buf, size_t n), void *fill_ctx)
{
    memset(kb, 0, sizeof *kb);
    if (iterations < 1 || iterations > SEP_KB_MAX_ITERATIONS) {
        return -1;
    }
    kb_hmac2(system_key_root, KB_BYTES(KB_ROOT_DOMAIN), sizeof(KB_ROOT_DOMAIN) - 1, NULL, 0, kb->root);
    kb->iterations = iterations;
    kb->next = SEP_KB_FIRST_HANDLE;
    kb->fill = fill;
    kb->fill_ctx = fill_ctx;
    return 0;
}

static void kb_bag_key(const SepKeybags *kb, const uint8_t uuid[SEP_KB_UUID_BYTES],
                       uint8_t out[32])
{
    kb_hmac2(kb->root, KB_BYTES(KB_BAG_DOMAIN), sizeof(KB_BAG_DOMAIN) - 1, uuid, SEP_KB_UUID_BYTES, out);
}

/* The key the passcode seed is sealed under: the bag key with the KEK, or
   the bag key alone when the passcode is empty (`kek` NULL). */
static void kb_passcode_key(const SepKeybags *kb, const SepKbHeader *h, const uint8_t *kek,
                            uint8_t out[32])
{
    kb_bag_key(kb, h->uuid, out);
    if (kek) {
        kb_hmac2(out, KB_BYTES(KB_KEK_DOMAIN), sizeof(KB_KEK_DOMAIN) - 1, kek, 32, out);
    }
}

/* The KEK derivation for `secret` in the bag with `header`. */
static void kb_derive_for(const SepKeybags *kb, const SepKbHeader *h, const uint8_t *secret,
                          size_t secret_len, SepKbDerivation *d)
{
    uint8_t key[32], password[32];
    kb_bag_key(kb, h->uuid, key);
    kb_hmac2(key, KB_BYTES(KB_SECRET_DOMAIN), sizeof(KB_SECRET_DOMAIN) - 1, secret, secret_len, password);
    kb_derivation_init(d, password, h->salt, h->iterations);
}

static int kb_find(const SepKeybags *kb, int32_t handle)
{
    for (int i = 0; i < kb->count; i++) {
        if (kb->handles[i] == handle) {
            return i;
        }
    }
    return -1;
}

/* Insert `bag`, returning its handle, or -1 when the table is full. Handles
   stay positive and unique while their bags are loaded. */
static int32_t kb_insert(SepKeybags *kb, const SepKbBag *bag)
{
    if (kb->count >= SEP_KB_MAX_BAGS) {
        return -1;
    }
    while (kb_find(kb, kb->next) >= 0) {
        kb->next = kb->next == INT32_MAX ? SEP_KB_FIRST_HANDLE : kb->next + 1;
    }
    int32_t handle = kb->next;
    kb->next = handle == INT32_MAX ? SEP_KB_FIRST_HANDLE : handle + 1;
    kb->handles[kb->count] = handle;
    kb->bags[kb->count] = *bag;
    kb->count++;
    return handle;
}

static void kb_remove(SepKeybags *kb, int at)
{
    for (int i = at; i + 1 < kb->count; i++) {
        kb->handles[i] = kb->handles[i + 1];
        kb->bags[i] = kb->bags[i + 1];
    }
    kb->count--;
}

/* The saved blob: header, both sealed seeds, then the MAC under the bag key
   over everything before it. */
static void kb_blob(const SepKeybags *kb, const SepKbBag *bag, uint8_t out[SEP_KB_BLOB_BYTES])
{
    uint8_t header[SEP_KB_HEADER_BYTES], key[32], mac[32];
    kb_header_bytes(&bag->header, header);
    memcpy(out, header, SEP_KB_HEADER_BYTES);
    memcpy(out + SEP_KB_HEADER_BYTES, bag->device_sealed, SEP_KB_SEALED_BYTES);
    memcpy(out + SEP_KB_HEADER_BYTES + SEP_KB_SEALED_BYTES, bag->passcode_sealed,
           SEP_KB_SEALED_BYTES);
    kb_bag_key(kb, bag->header.uuid, key);
    kb_hmac2(key, KB_BYTES(KB_MAC_DOMAIN), sizeof(KB_MAC_DOMAIN) - 1, out,
             SEP_KB_BLOB_BYTES - SEP_KB_MAC_BYTES, mac);
    memcpy(out + SEP_KB_BLOB_BYTES - SEP_KB_MAC_BYTES, mac, SEP_KB_MAC_BYTES);
}

/* Open a saved blob: its MAC and device seed under this machine's keys. The
   passcode seed stays sealed unless the passcode is empty. */
static SepKbStatus kb_open_blob(const SepKeybags *kb, const uint8_t *blob, size_t len,
                                SepKbBag *bag)
{
    if (len != SEP_KB_BLOB_BYTES) {
        return SEP_KB_REFUSE;
    }
    uint8_t header[SEP_KB_HEADER_BYTES], uuid[SEP_KB_UUID_BYTES], key[32], mac[32];
    memcpy(uuid, blob + 16, SEP_KB_UUID_BYTES);
    kb_bag_key(kb, uuid, key);
    kb_hmac2(key, KB_BYTES(KB_MAC_DOMAIN), sizeof(KB_MAC_DOMAIN) - 1, blob,
             SEP_KB_BLOB_BYTES - SEP_KB_MAC_BYTES, mac);
    if (memcmp(mac, blob + SEP_KB_BLOB_BYTES - SEP_KB_MAC_BYTES, SEP_KB_MAC_BYTES) != 0) {
        return SEP_KB_REFUSE;
    }
    memcpy(header, blob, SEP_KB_HEADER_BYTES);
    if (kb_header_parse(header, &bag->header) != 0) {
        return SEP_KB_REFUSE;
    }
    memcpy(bag->device_sealed, blob + SEP_KB_HEADER_BYTES, SEP_KB_SEALED_BYTES);
    memcpy(bag->passcode_sealed, blob + SEP_KB_HEADER_BYTES + SEP_KB_SEALED_BYTES,
           SEP_KB_SEALED_BYTES);
    if (sep_kb_open(key, KB_BYTES(KB_DEVICE_DOMAIN), sizeof(KB_DEVICE_DOMAIN) - 1, header,
                    SEP_KB_HEADER_BYTES, bag->device_sealed, bag->device) != 0) {
        return SEP_KB_REFUSE;
    }
    if (bag->header.flags & KB_HAS_PASSCODE) {
        bag->have_passcode_seed = 0;
    } else {
        uint8_t pkey[32];
        kb_passcode_key(kb, &bag->header, NULL, pkey);
        if (sep_kb_open(pkey, KB_BYTES(KB_PASSCODE_DOMAIN), sizeof(KB_PASSCODE_DOMAIN) - 1, header,
                        SEP_KB_HEADER_BYTES, bag->passcode_sealed, bag->passcode_seed) != 0) {
            return SEP_KB_REFUSE;
        }
        bag->have_passcode_seed = 1;
    }
    bag->been_unlocked = bag->have_passcode_seed;
    bag->assertions = 0;
    bag->lock_pending = 0;
    return SEP_KB_OK;
}

/* ---- the reply shapes ---- */

/* A reply blob: u32 length, the bytes, zero padding to four. */
static void kb_reply_blob(SepKbOutcome *out, const uint8_t *bytes, size_t n)
{
    size_t at = 0;
    kb_put32(out->fields + at, (uint32_t)n);
    at += 4;
    memcpy(out->fields + at, bytes, n);
    at += n;
    while (at % 4 != 0) {
        out->fields[at++] = 0;
    }
    out->fields_len = at;
}

/* Change lock state's reply: the u32 keybag state, then the u64 flags. */
static void kb_lock_state_reply(SepKbOutcome *out, uint32_t state, uint64_t flags)
{
    kb_put32(out->fields, state);
    kb_put64(out->fields + 4, flags);
    out->fields_len = 12;
}

/* The transition's reply: the u64 flags, then the u64 deadline (none). */
static void kb_unlocked_reply(SepKbOutcome *out, int reply_kind, uint32_t state, uint64_t flags)
{
    if (reply_kind == 0) {
        kb_lock_state_reply(out, state, flags);
        return;
    }
    kb_put64(out->fields, flags);
    kb_put64(out->fields + 8, 0);
    out->fields_len = 16;
}

static void kb_out_reply(SepKbOutcome *out, const uint8_t *fields, size_t n)
{
    out->status = SEP_KB_OK;
    out->derived = 0;
    memcpy(out->fields, fields, n);
    out->fields_len = n;
}

/* ---- the field cursor (keystore.rs Fields) ---- */

typedef struct {
    const uint8_t *bytes;
    size_t len, at;
} KbFields;

static int kb_f_take(KbFields *f, size_t count, const uint8_t **out)
{
    if (count > f->len - f->at) {
        return -1; /* the message ends inside a field */
    }
    *out = f->bytes + f->at;
    f->at += count;
    return 0;
}

static int kb_f_word(KbFields *f, uint32_t *out)
{
    const uint8_t *p;
    if (kb_f_take(f, 4, &p) != 0) {
        return -1;
    }
    *out = kb_le32(p);
    return 0;
}

static int kb_f_lword(KbFields *f, uint64_t *out)
{
    const uint8_t *p;
    if (kb_f_take(f, 8, &p) != 0) {
        return -1;
    }
    *out = kb_le64(p);
    return 0;
}

/* A blob: u32 length, the bytes, zero padding to four (the padding is
   consumed, the slice is the length). */
static int kb_f_blob(KbFields *f, const uint8_t **out, size_t *outn)
{
    uint32_t length;
    const uint8_t *p;
    if (kb_f_word(f, &length) != 0) {
        return -1;
    }
    size_t padded = (size_t)length + ((4u - ((uint32_t)length & 3u)) & 3u);
    if (kb_f_take(f, padded, &p) != 0) {
        return -1;
    }
    *out = p;
    *outn = length;
    return 0;
}

/* ---- finishing a derivation ---- */

/* Re-seal the unchanged seeds under `header` (new salt, generation and
   passcode flag) in every loaded instance of bag `uuid`: unlocked instances
   stay unlocked, locked ones now open with the new secret. `kek` NULL seals
   under the bag key alone. Returns 1 (done), or -1 (refused). */
static int kb_commit_change(SepKeybags *kb, const uint8_t uuid[SEP_KB_UUID_BYTES],
                            const SepKbHeader *header, const uint8_t seed[32],
                            const uint8_t *kek, SepKbOutcome *out)
{
    uint8_t hb[SEP_KB_HEADER_BYTES], psealed[SEP_KB_SEALED_BYTES], pkey[32], bkey[32];
    kb_header_bytes(header, hb);
    kb_passcode_key(kb, header, kek, pkey);
    sep_kb_seal(pkey, KB_BYTES(KB_PASSCODE_DOMAIN), sizeof(KB_PASSCODE_DOMAIN) - 1, hb,
                SEP_KB_HEADER_BYTES, seed, psealed);
    kb_bag_key(kb, uuid, bkey);
    int changed = 0;
    for (int i = 0; i < kb->count; i++) {
        SepKbBag *bag = &kb->bags[i];
        if (memcmp(bag->header.uuid, uuid, SEP_KB_UUID_BYTES) != 0) {
            continue;
        }
        sep_kb_seal(bkey, KB_BYTES(KB_DEVICE_DOMAIN), sizeof(KB_DEVICE_DOMAIN) - 1, hb,
                    SEP_KB_HEADER_BYTES, bag->device, bag->device_sealed);
        memcpy(bag->passcode_sealed, psealed, SEP_KB_SEALED_BYTES);
        bag->header = *header;
        if ((header->flags & KB_HAS_PASSCODE) == 0) {
            memcpy(bag->passcode_seed, seed, 32);
            bag->have_passcode_seed = 1;
            bag->been_unlocked = 1;
        }
        changed = 1;
    }
    if (!changed) {
        out->status = SEP_KB_REFUSE;
        return -1;
    }
    /* The caller's u32 back as the new passcode generation, then an empty
       descriptor blob. */
    uint8_t fields[8];
    kb_put32(fields, header->generation);
    kb_put32(fields + 4, 0);
    kb_out_reply(out, fields, 8);
    return 1;
}

/* The old secret checked: derive the new KEK, or re-seal at once when the
   new secret is empty. Fills `pending` when a second derivation follows.
   Returns 1 (done), 0 (pending replaced, keep stepping), or -1. */
static int kb_change_new(SepKeybags *kb, const uint8_t uuid[SEP_KB_UUID_BYTES],
                         const SepKbHeader *header, const uint8_t seed[32],
                         const uint8_t *new_secret, size_t new_len, SepKbPending *pending,
                         SepKbOutcome *out)
{
    /* kb_finish passes &pending->uuid while also passing pending: copy the
       uuid out first, or the memset below zeroes it through that alias. */
    uint8_t uuid_copy[SEP_KB_UUID_BYTES];
    memcpy(uuid_copy, uuid, SEP_KB_UUID_BYTES);
    if (new_len == 0) {
        return kb_commit_change(kb, uuid_copy, header, seed, NULL, out);
    }
    memset(pending, 0, sizeof *pending);
    kb_derive_for(kb, header, new_secret, new_len, &pending->derivation);
    pending->then = SEP_KB_THEN_CHANGE_NEW;
    memcpy(pending->uuid, uuid_copy, SEP_KB_UUID_BYTES);
    pending->header = *header;
    memcpy(pending->seed, seed, 32);
    out->status = SEP_KB_OK;
    out->derived = 1;
    out->fields_len = 0;
    return 0;
}

/* Finish `pending`'s request now that its derivation is complete. `kek` is
   the derived KEK, or NULL when the bag has no passcode (Stela's
   finish(_, None)). Returns 1 (done: `out` holds the reply), 0 (pending
   replaced by a second derivation), or -1 (refused: `out->status`). */
static int kb_finish(SepKeybags *kb, SepKbPending *pending, const uint8_t *kek,
                     SepKbOutcome *out)
{
    switch (pending->then) {
    case SEP_KB_THEN_CREATE: {
        SepKbBag bag = pending->bag;
        if (!bag.have_passcode_seed) {
            out->status = SEP_KB_REFUSE; /* the create lost its seed */
            return -1;
        }
        uint8_t hb[SEP_KB_HEADER_BYTES], pkey[32];
        kb_header_bytes(&bag.header, hb);
        kb_passcode_key(kb, &bag.header, kek, pkey);
        sep_kb_seal(pkey, KB_BYTES(KB_PASSCODE_DOMAIN), sizeof(KB_PASSCODE_DOMAIN) - 1, hb,
                    SEP_KB_HEADER_BYTES, bag.passcode_seed, bag.passcode_sealed);
        int32_t handle = kb_insert(kb, &bag);
        if (handle < 0) {
            out->status = SEP_KB_REFUSE;
            return -1;
        }
        /* Variant 4 reply: the handle, then the descriptor blob, empty. */
        uint8_t fields[8];
        kb_put32(fields, (uint32_t)handle);
        kb_put32(fields + 4, 0);
        kb_out_reply(out, fields, 8);
        return 1;
    }
    case SEP_KB_THEN_UNLOCK: {
        int at = kb_find(kb, pending->handle);
        if (at < 0 || memcmp(kb->bags[at].header.uuid, pending->uuid, SEP_KB_UUID_BYTES) != 0) {
            out->status = SEP_KB_REFUSE;
            return -1;
        }
        uint8_t hb[SEP_KB_HEADER_BYTES], pkey[32], seed[32];
        kb_header_bytes(&kb->bags[at].header, hb);
        kb_passcode_key(kb, &kb->bags[at].header, kek, pkey);
        if (sep_kb_open(pkey, KB_BYTES(KB_PASSCODE_DOMAIN), sizeof(KB_PASSCODE_DOMAIN) - 1, hb,
                        SEP_KB_HEADER_BYTES, kb->bags[at].passcode_sealed, seed) != 0) {
            out->status = SEP_KB_BAD_PASSCODE;
            return -1;
        }
        int changed = !kb->bags[at].have_passcode_seed;
        memcpy(kb->bags[at].passcode_seed, seed, 32);
        kb->bags[at].have_passcode_seed = 1;
        kb->bags[at].been_unlocked = 1;
        kb->bags[at].lock_pending = 0;
        kb_unlocked_reply(out, pending->unlock_reply, kb_bag_state(&kb->bags[at]),
                          changed ? KB_NOTIFY_LOCK_STATE : 0);
        out->status = SEP_KB_OK;
        out->derived = 0;
        return 1;
    }
    case SEP_KB_THEN_VERIFY: {
        int at = kb_find(kb, pending->handle);
        if (at < 0 || memcmp(kb->bags[at].header.uuid, pending->uuid, SEP_KB_UUID_BYTES) != 0) {
            out->status = SEP_KB_REFUSE;
            return -1;
        }
        /* The opened seed is dropped at once: verify changes nothing. */
        uint8_t hb[SEP_KB_HEADER_BYTES], pkey[32], seed[32];
        kb_header_bytes(&kb->bags[at].header, hb);
        kb_passcode_key(kb, &kb->bags[at].header, kek, pkey);
        if (sep_kb_open(pkey, KB_BYTES(KB_PASSCODE_DOMAIN), sizeof(KB_PASSCODE_DOMAIN) - 1, hb,
                        SEP_KB_HEADER_BYTES, kb->bags[at].passcode_sealed, seed) != 0) {
            out->status = SEP_KB_BAD_PASSCODE;
            return -1;
        }
        kb->has_grant = pending->has_grant;
        memcpy(kb->grant, pending->grant, 16);
        uint8_t fields[8] = {0}; /* no state change to notify */
        kb_out_reply(out, fields, 8);
        return 1;
    }
    case SEP_KB_THEN_CHANGE_OLD: {
        int at = kb_find(kb, pending->handle);
        if (at < 0 || memcmp(kb->bags[at].header.uuid, pending->uuid, SEP_KB_UUID_BYTES) != 0) {
            out->status = SEP_KB_REFUSE;
            return -1;
        }
        uint8_t hb[SEP_KB_HEADER_BYTES], pkey[32], seed[32];
        kb_header_bytes(&kb->bags[at].header, hb);
        kb_passcode_key(kb, &kb->bags[at].header, kek, pkey);
        if (sep_kb_open(pkey, KB_BYTES(KB_PASSCODE_DOMAIN), sizeof(KB_PASSCODE_DOMAIN) - 1, hb,
                        SEP_KB_HEADER_BYTES, kb->bags[at].passcode_sealed, seed) != 0) {
            out->status = SEP_KB_BAD_PASSCODE;
            return -1;
        }
        SepKbHeader changed;
        if (kb_header_changed(&kb->bags[at].header, pending->salt, pending->new_secret_len != 0,
                              &changed) != 0) {
            out->status = SEP_KB_REFUSE;
            return -1;
        }
        uint8_t *newp = pending->new_secret;
        size_t newn = pending->new_secret_len;
        int r = kb_change_new(kb, pending->uuid, &changed, seed, newp, newn, pending, out);
        free(newp);
        pending->new_secret = NULL;
        pending->new_secret_len = 0;
        return r;
    }
    default: /* SEP_KB_THEN_CHANGE_NEW */
        return kb_commit_change(kb, pending->uuid, &pending->header, pending->seed, kek, out);
    }
}

int sep_keybags_step(SepKeybags *kb, SepKbPending *pending, SepKbOutcome *out)
{
    if (!kb_derivation_step(&pending->derivation, SEP_KB_SLICE)) {
        return 0;
    }
    return kb_finish(kb, pending, pending->derivation.sum, out);
}

void sep_keybags_pending_free(SepKbPending *pending)
{
    free(pending->new_secret);
    pending->new_secret = NULL;
    pending->new_secret_len = 0;
}

int sep_keybags_take_grant(SepKeybags *kb, uint8_t out[16])
{
    if (!kb->has_grant) {
        return 0;
    }
    memcpy(out, kb->grant, 16);
    kb->has_grant = 0;
    return 1;
}

int sep_keybags_state(const SepKeybags *kb, int32_t handle, uint32_t *state)
{
    int at = kb_find(kb, handle);
    if (at < 0) {
        return -1;
    }
    *state = kb_bag_state(&kb->bags[at]);
    return 0;
}

/* ---- the request ---- */

/* Unlock the bag at `handle` with `secret`: at once for a bag without a
   passcode, after the KEK derivation otherwise. `reply_kind` selects the
   reply shape (0 lock state, 1 transition). */
static SepKbStatus kb_unlock(SepKeybags *kb, int32_t handle, const uint8_t *secret,
                             size_t secret_len, int reply_kind, SepKbPending *pending,
                             SepKbOutcome *out)
{
    int at = kb_find(kb, handle);
    if (at < 0) {
        return SEP_KB_REFUSE;
    }
    const SepKbBag *bag = &kb->bags[at];
    if ((bag->header.flags & KB_HAS_PASSCODE) == 0) {
        if (secret_len != 0) {
            return SEP_KB_BAD_PASSCODE;
        }
        kb_unlocked_reply(out, reply_kind, kb_bag_state(bag), 0);
        out->status = SEP_KB_OK;
        out->derived = 0;
        return SEP_KB_OK;
    }
    memset(pending, 0, sizeof *pending);
    kb_derive_for(kb, &bag->header, secret, secret_len, &pending->derivation);
    pending->then = SEP_KB_THEN_UNLOCK;
    pending->handle = handle;
    memcpy(pending->uuid, bag->header.uuid, SEP_KB_UUID_BYTES);
    pending->unlock_reply = reply_kind;
    out->status = SEP_KB_OK;
    out->derived = 1;
    out->fields_len = 0;
    return SEP_KB_OK;
}

SepKbStatus sep_keybags_request(SepKeybags *kb, uint8_t command, uint32_t variant,
                                const uint8_t *fields_bytes, size_t fields_len,
                                const SepKbLink *link, SepKbPending *pending,
                                SepKbOutcome *out)
{
    out->status = SEP_KB_OK;
    out->derived = 0;
    out->fields_len = 0;

    /* The variants the current AP wrappers use (Request::parse). */
    uint32_t expected;
    switch (command) {
    case KB_CREATE:
        expected = 4;
        break;
    case KB_COPY:
        expected = 1;
        break;
    case KB_LOAD:
    case KB_UNLOAD:
    case KB_UUID:
    case KB_DEVICE_STATE_TRANSITION:
        expected = 0;
        break;
    case KB_CHANGE_LOCK_STATE:
    case KB_MAKE_SYSTEM:
    case KB_VERIFY:
        expected = 1;
        break;
    case KB_CHANGE_SECRET:
        expected = 3;
        break;
    default:
        return SEP_KB_REFUSE; /* no recovered keybag codec */
    }
    if (variant != expected) {
        return SEP_KB_REFUSE;
    }

    KbFields f = {fields_bytes, fields_len, 0};
    uint64_t session;
    if (kb_f_lword(&f, &session) != 0) {
        return SEP_KB_REFUSE;
    }
    (void)session;
    int32_t handle = 0;
    uint32_t handle_word;

    switch (command) {
    case KB_CREATE: {
        uint32_t kind, parent;
        uint64_t flags;
        const uint8_t *passcode, *acm, *extension, *descriptor;
        size_t passcode_n, acm_n, extension_n, descriptor_n;
        if (kb_f_word(&f, &kind) != 0 || kb_f_word(&f, &parent) != 0 ||
            kb_f_blob(&f, &passcode, &passcode_n) != 0 || kb_f_blob(&f, &acm, &acm_n) != 0 ||
            kb_f_blob(&f, &extension, &extension_n) != 0 ||
            kb_f_blob(&f, &descriptor, &descriptor_n) != 0 || kb_f_lword(&f, &flags) != 0 ||
            f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        /* Only the shape applekeystored's login sends; ACM-bound secrets,
           parents, extensions and flagged bags refuse. */
        if (kind != KB_DEVICE_BAG || parent != KB_NO_PARENT || flags != 0 || acm_n != 0 ||
            extension_n != 0 || descriptor_n != 0 || kb->count >= SEP_KB_MAX_BAGS) {
            return SEP_KB_REFUSE;
        }
        uint8_t uuid[SEP_KB_UUID_BYTES], salt[SEP_KB_SALT_BYTES], device[32], seed[32];
        kb->fill(kb->fill_ctx, uuid, sizeof uuid);
        kb->fill(kb->fill_ctx, salt, sizeof salt);
        kb->fill(kb->fill_ctx, device, sizeof device);
        kb->fill(kb->fill_ctx, seed, sizeof seed);
        SepKbBag bag;
        memset(&bag, 0, sizeof bag);
        bag.header.kind = kind;
        bag.header.flags = passcode_n != 0 ? KB_HAS_PASSCODE : 0;
        memcpy(bag.header.uuid, uuid, sizeof uuid);
        bag.header.iterations = kb->iterations;
        bag.header.generation = 0;
        memcpy(bag.header.salt, salt, sizeof salt);
        uint8_t hb[SEP_KB_HEADER_BYTES], key[32];
        kb_header_bytes(&bag.header, hb);
        kb_bag_key(kb, bag.header.uuid, key);
        sep_kb_seal(key, KB_BYTES(KB_DEVICE_DOMAIN), sizeof(KB_DEVICE_DOMAIN) - 1, hb,
                    SEP_KB_HEADER_BYTES, device, bag.device_sealed);
        memcpy(bag.device, device, 32);
        memcpy(bag.passcode_seed, seed, 32);
        bag.have_passcode_seed = 1;
        bag.been_unlocked = 1;
        if (passcode_n == 0) {
            /* No passcode: seal under the bag key alone, at once. */
            memset(pending, 0, sizeof *pending);
            pending->then = SEP_KB_THEN_CREATE;
            pending->bag = bag;
            int r = kb_finish(kb, pending, NULL, out);
            return r == 1 ? SEP_KB_OK : out->status;
        }
        memset(pending, 0, sizeof *pending);
        kb_derive_for(kb, &bag.header, passcode, passcode_n, &pending->derivation);
        pending->then = SEP_KB_THEN_CREATE;
        pending->bag = bag;
        out->derived = 1;
        return SEP_KB_OK;
    }
    case KB_COPY: {
        const uint8_t *query;
        size_t query_n;
        if (kb_f_word(&f, &handle_word) != 0 || kb_f_blob(&f, &query, &query_n) != 0 ||
            f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        if (query_n != 0) {
            return SEP_KB_REFUSE;
        }
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        uint8_t blob[SEP_KB_BLOB_BYTES];
        kb_blob(kb, &kb->bags[at], blob);
        kb_reply_blob(out, blob, sizeof blob);
        out->status = SEP_KB_OK;
        return SEP_KB_OK;
    }
    case KB_LOAD: {
        const uint8_t *blob;
        size_t blob_n;
        if (kb_f_blob(&f, &blob, &blob_n) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        SepKbBag bag;
        SepKbStatus st = kb_open_blob(kb, blob, blob_n, &bag);
        if (st != SEP_KB_OK) {
            return st;
        }
        int32_t h = kb_insert(kb, &bag);
        if (h < 0) {
            return SEP_KB_REFUSE;
        }
        uint8_t reply[4];
        kb_put32(reply, (uint32_t)h);
        kb_out_reply(out, reply, 4);
        return SEP_KB_OK;
    }
    case KB_UNLOAD: {
        if (kb_f_word(&f, &handle_word) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        kb_remove(kb, at);
        kb_out_reply(out, NULL, 0);
        return SEP_KB_OK;
    }
    case KB_UUID: {
        if (kb_f_word(&f, &handle_word) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        kb_reply_blob(out, kb->bags[at].header.uuid, SEP_KB_UUID_BYTES);
        out->status = SEP_KB_OK;
        return SEP_KB_OK;
    }
    case KB_MAKE_SYSTEM: {
        const uint8_t *secret;
        size_t secret_n;
        uint64_t flags;
        if (kb_f_word(&f, &handle_word) != 0) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        if (kb_f_word(&f, &handle_word) != 0) {
            return SEP_KB_REFUSE;
        }
        int32_t special = (int32_t)handle_word;
        if (kb_f_blob(&f, &secret, &secret_n) != 0 || kb_f_lword(&f, &flags) != 0 ||
            f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        if (secret_n != 0 || flags != 0) {
            return SEP_KB_REFUSE;
        }
        /* A user session's special handle, -uid, as sel 5 forms it for
           uid >= 3; the device bag (0) is not modeled. */
        if (handle < 1 || special > -3) {
            return SEP_KB_REFUSE;
        }
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        SepKbBag bound = kb_bag_reopened(&kb->bags[at]);
        int sat = kb_find(kb, special);
        if (sat >= 0) {
            /* The same bag again changes nothing. Another bag replaces it,
               locked: applekeystored's reset path binds a new bag over the
               old one when the old one no longer opens. */
            if (memcmp(kb->bags[sat].header.uuid, bound.header.uuid, SEP_KB_UUID_BYTES) == 0) {
                kb_out_reply(out, NULL, 0);
                return SEP_KB_OK;
            }
            kb_remove(kb, sat);
        }
        if (kb->count >= SEP_KB_MAX_BAGS) {
            return SEP_KB_REFUSE;
        }
        kb->handles[kb->count] = special;
        kb->bags[kb->count] = bound;
        kb->count++;
        kb_out_reply(out, NULL, 0);
        return SEP_KB_OK;
    }
    case KB_CHANGE_LOCK_STATE: {
        uint32_t operation;
        const uint8_t *secret;
        size_t secret_n;
        uint64_t flags;
        if (kb_f_word(&f, &handle_word) != 0) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        if (kb_f_word(&f, &operation) != 0 || kb_f_blob(&f, &secret, &secret_n) != 0 ||
            kb_f_lword(&f, &flags) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        if (flags != 0) {
            return SEP_KB_REFUSE;
        }
        if ((operation == KB_QUERY || operation == KB_LOCK) && secret_n != 0) {
            return SEP_KB_REFUSE;
        }
        if (operation == KB_QUERY) {
            int at = kb_find(kb, handle);
            if (at < 0) {
                return SEP_KB_REFUSE;
            }
            kb_lock_state_reply(out, kb_bag_state(&kb->bags[at]), 0);
            out->status = SEP_KB_OK;
            return SEP_KB_OK;
        }
        if (operation == KB_LOCK) {
            int at = kb_find(kb, handle);
            if (at < 0) {
                return SEP_KB_REFUSE;
            }
            int changed = kb_bag_lock(&kb->bags[at]);
            kb_lock_state_reply(out, kb_bag_state(&kb->bags[at]),
                                changed ? KB_NOTIFY_LOCK_STATE : 0);
            out->status = SEP_KB_OK;
            return SEP_KB_OK;
        }
        if (operation == KB_UNLOCK) {
            return kb_unlock(kb, handle, secret, secret_n, 0, pending, out);
        }
        return SEP_KB_REFUSE;
    }
    case KB_VERIFY: {
        const uint8_t *secret, *acm;
        size_t secret_n, acm_n;
        uint64_t flags;
        if (kb_f_word(&f, &handle_word) != 0) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        if (kb_f_blob(&f, &secret, &secret_n) != 0 || kb_f_blob(&f, &acm, &acm_n) != 0 ||
            kb_f_lword(&f, &flags) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        if (flags != KB_VERIFY_FLAGS && flags != (KB_VERIFY_FLAGS | KB_ACM_SECRET)) {
            return SEP_KB_REFUSE;
        }
        int has_grant = 0;
        uint8_t grant[16];
        if (acm_n == 16) {
            memcpy(grant, acm, 16);
            has_grant = 1;
            if (!link->exists(link->ctx, grant)) {
                return SEP_KB_REFUSE;
            }
        } else if (acm_n != 0) {
            return SEP_KB_REFUSE;
        }
        /* With ACM_SECRET the secret names the context whose
           PassphraseEntered credential holds the password. */
        const uint8_t *pw = secret;
        size_t pw_n = secret_n;
        uint8_t pwbuf[256];
        size_t pwbuf_n = 0;
        if (flags & KB_ACM_SECRET) {
            if (secret_n != 16) {
                return SEP_KB_REFUSE;
            }
            if (link->passphrase(link->ctx, secret, pwbuf, sizeof pwbuf, &pwbuf_n) != 0) {
                return SEP_KB_REFUSE;
            }
            pw = pwbuf;
            pw_n = pwbuf_n;
        }
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        const SepKbBag *bag = &kb->bags[at];
        if ((bag->header.flags & KB_HAS_PASSCODE) == 0) {
            if (pw_n != 0) {
                return SEP_KB_BAD_PASSCODE;
            }
            kb->has_grant = has_grant;
            memcpy(kb->grant, grant, 16);
            uint8_t fields[8] = {0};
            kb_out_reply(out, fields, 8);
            return SEP_KB_OK;
        }
        memset(pending, 0, sizeof *pending);
        kb_derive_for(kb, &bag->header, pw, pw_n, &pending->derivation);
        pending->then = SEP_KB_THEN_VERIFY;
        pending->handle = handle;
        memcpy(pending->uuid, bag->header.uuid, SEP_KB_UUID_BYTES);
        pending->has_grant = has_grant;
        memcpy(pending->grant, grant, 16);
        out->derived = 1;
        return SEP_KB_OK;
    }
    case KB_CHANGE_SECRET: {
        const uint8_t *old_s, *new_s, *third, *fourth;
        size_t old_n, new_n, third_n, fourth_n;
        uint32_t byte, generation, flags;
        if (kb_f_word(&f, &handle_word) != 0) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        if (kb_f_blob(&f, &old_s, &old_n) != 0 || kb_f_blob(&f, &new_s, &new_n) != 0 ||
            kb_f_blob(&f, &third, &third_n) != 0 || kb_f_blob(&f, &fourth, &fourth_n) != 0 ||
            kb_f_word(&f, &byte) != 0 || kb_f_word(&f, &generation) != 0 ||
            kb_f_word(&f, &flags) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        if (third_n != 0 || fourth_n != 0 || generation != 0 || flags != 0 ||
            byte != SEP_KB_CHANGE_BYTE) {
            return SEP_KB_REFUSE;
        }
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        const SepKbBag *bag = &kb->bags[at];
        uint8_t uuid[SEP_KB_UUID_BYTES];
        memcpy(uuid, bag->header.uuid, SEP_KB_UUID_BYTES);
        if ((bag->header.flags & KB_HAS_PASSCODE) == 0) {
            /* No passcode: the old secret must be empty, and the open seed
               is re-sealed for the new one. */
            if (old_n != 0) {
                return SEP_KB_BAD_PASSCODE;
            }
            if (!bag->have_passcode_seed) {
                return SEP_KB_REFUSE;
            }
            uint8_t salt[SEP_KB_SALT_BYTES];
            kb->fill(kb->fill_ctx, salt, sizeof salt);
            SepKbHeader changed;
            if (kb_header_changed(&bag->header, salt, new_n != 0, &changed) != 0) {
                return SEP_KB_REFUSE;
            }
            int r = kb_change_new(kb, uuid, &changed, bag->passcode_seed, new_s, new_n,
                                  pending, out);
            return r == 1 ? SEP_KB_OK : (r == 0 ? SEP_KB_OK : out->status);
        }
        uint8_t salt[SEP_KB_SALT_BYTES];
        kb->fill(kb->fill_ctx, salt, sizeof salt);
        memset(pending, 0, sizeof *pending);
        kb_derive_for(kb, &bag->header, old_s, old_n, &pending->derivation);
        pending->then = SEP_KB_THEN_CHANGE_OLD;
        pending->handle = handle;
        memcpy(pending->uuid, uuid, SEP_KB_UUID_BYTES);
        pending->new_secret = malloc(new_n ? new_n : 1);
        if (!pending->new_secret) {
            return SEP_KB_REFUSE;
        }
        memcpy(pending->new_secret, new_s, new_n);
        pending->new_secret_len = new_n;
        memcpy(pending->salt, salt, SEP_KB_SALT_BYTES);
        out->derived = 1;
        return SEP_KB_OK;
    }
    default: /* KB_DEVICE_STATE_TRANSITION */ {
        uint32_t transition;
        uint64_t argument;
        const uint8_t *secret;
        size_t secret_n;
        if (kb_f_word(&f, &handle_word) != 0) {
            return SEP_KB_REFUSE;
        }
        handle = (int32_t)handle_word;
        if (kb_f_word(&f, &transition) != 0 || kb_f_lword(&f, &argument) != 0 ||
            kb_f_blob(&f, &secret, &secret_n) != 0 || f.at != f.len) {
            return SEP_KB_REFUSE;
        }
        if (transition != KB_UNLOCK_TRANSITION && transition != KB_LOCK_TRANSITION &&
            transition != KB_HOLD_ASSERTION && transition != KB_DROP_ASSERTION) {
            return SEP_KB_REFUSE;
        }
        if (argument != 0 && !(transition == KB_LOCK_TRANSITION && argument == KB_LOCK_NOW)) {
            return SEP_KB_REFUSE;
        }
        if (transition == KB_UNLOCK_TRANSITION) {
            return kb_unlock(kb, handle, secret, secret_n, 1, pending, out);
        }
        if (secret_n != 0) {
            return SEP_KB_REFUSE;
        }
        int at = kb_find(kb, handle);
        if (at < 0) {
            return SEP_KB_REFUSE;
        }
        SepKbBag *bag = &kb->bags[at];
        int changed = 0;
        if (transition == KB_LOCK_TRANSITION) {
            changed = kb_bag_lock(bag);
        } else if (transition == KB_HOLD_ASSERTION) {
            /* An assertion keeps an open bag open; it cannot open a locked
               one. */
            if (!bag->have_passcode_seed) {
                return SEP_KB_REFUSE;
            }
            if (bag->assertions >= KB_MAX_ASSERTIONS) {
                return SEP_KB_REFUSE;
            }
            bag->assertions++;
        } else {
            if (bag->assertions == 0) {
                return SEP_KB_REFUSE;
            }
            bag->assertions--;
            if (bag->assertions == 0 && bag->lock_pending) {
                bag->lock_pending = 0;
                changed = kb_bag_lock(bag);
            }
        }
        kb_unlocked_reply(out, 1, 0, changed ? KB_NOTIFY_LOCK_STATE : 0);
        out->status = SEP_KB_OK;
        return SEP_KB_OK;
    }
    }
}

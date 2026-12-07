#include "sep_keys.h"

#include <string.h>

#include "sep_crypto.h"

/* The 0x22 keystore operation, ported byte for byte from Stela's
   system_key.rs (operation parsing and dispatch), reference_key.rs
   (create/open/sign) and dictionary.rs over stela-formats' der.rs. The
   DER cursor reproduces der.rs exactly: universal class only for `take`,
   minimal tags and lengths, minimal integers, no trailing bytes. */

/* ------------------------------------------------------------------ cursor */

typedef struct {
    const uint8_t *p;
    size_t n;
} SkCur;

typedef struct {
    uint32_t tag;
    int cls, constructed;
    const uint8_t *value; /* the content */
    size_t valn;
    const uint8_t *encoded; /* the complete TLV */
    size_t encn;
} SkEl;

/* der.rs next_element: one TLV off the front of the cursor. */
static int sk_next(SkCur *c, SkEl *el) {
    const uint8_t *base = c->p;
    size_t at = 0;
    if (at >= c->n) return -1; /* Truncated */
    uint8_t first = base[at++];
    uint32_t tag = first & 31;
    if (tag == 31) {
        tag = 0;
        if (at >= c->n) return -1;
        uint8_t b = base[at++];
        if ((b & 127) == 0) return -1; /* NonMinimalTag */
        for (;;) {
            if (tag > (0xffffffffu - (b & 127)) / 128) return -1; /* TagOverflow */
            tag = tag * 128 + (b & 127);
            if ((b & 128) == 0) break;
            if (at >= c->n) return -1;
            b = base[at++];
        }
        if (tag < 31) return -1; /* NonMinimalTag */
    }
    if (at >= c->n) return -1;
    uint8_t fl = base[at++];
    uint64_t length;
    if (fl < 128) {
        length = fl;
    } else {
        unsigned width = fl & 127;
        if (width < 1 || width > 4) return -1; /* LengthWidth */
        length = 0;
        for (unsigned i = 0; i < width; i++) {
            if (at >= c->n) return -1;
            uint8_t b = base[at++];
            if (i == 0 && b == 0) return -1; /* NonMinimalLength */
            if (length > (0xffffffffu - b) / 256) return -1; /* LengthOverflow */
            length = length * 256 + b;
        }
        if (length < 128) return -1; /* NonMinimalLength */
    }
    if (length > c->n - at) return -1; /* ValueTruncated */
    el->tag = tag;
    el->cls = first >> 6;
    el->constructed = (first & 32) != 0;
    el->value = base + at;
    el->valn = (size_t)length;
    el->encoded = base;
    el->encn = at + (size_t)length;
    c->p = base + el->encn;
    c->n -= el->encn;
    return 0;
}

/* der.rs take: the next element must be exactly this universal tag, with
   the constructed bit set only for the two constructed tags 16 and 17. */
static int sk_take(SkCur *c, uint32_t tag, SkEl *el) {
    if (sk_next(c, el)) return -1;
    int constructed = (tag == 16 || tag == 17);
    if (el->cls != 0 || el->tag != tag || el->constructed != constructed) return -1;
    return 0;
}

static int sk_end(SkCur *c) { return c->n == 0; }

/* der.rs unsigned: the integer's magnitude bytes, rejecting the empty,
   the negative and the non-minimal (a leading zero whose next byte has
   its high bit clear). */
static const uint8_t *sk_unsigned(const uint8_t *b, size_t n, size_t *outn) {
    if (n == 0) return NULL;              /* EmptyInteger */
    if (b[0] & 128) return NULL;          /* NegativeInteger */
    if (n > 1 && b[0] == 0) {
        if ((b[1] & 128) == 0) return NULL; /* NonMinimalInteger */
        *outn = n - 1;
        return b + 1;
    }
    *outn = n;
    return b;
}

/* system_key.rs parameter_number: an INTEGER of at most four magnitude
   bytes, folded big-endian. */
static int sk_parameter_number(SkCur *entry, uint32_t *out) {
    SkEl e;
    if (sk_take(entry, 2, &e)) return -1;
    size_t un;
    const uint8_t *u = sk_unsigned(e.value, e.valn, &un);
    if (!u || un > 4) return -1; /* oversized */
    uint32_t v = 0;
    for (size_t i = 0; i < un; i++) v = (v << 8) | u[i];
    *out = v;
    return 0;
}

/* Rust's slice ordering: lexicographic, a proper prefix sorts first. */
static int sk_cmp(const uint8_t *a, size_t an, const uint8_t *b, size_t bn) {
    size_t n = an < bn ? an : bn;
    int c = n ? memcmp(a, b, n) : 0;
    if (c) return c;
    if (an == bn) return 0;
    return an < bn ? -1 : 1;
}

static int sk_is(const uint8_t *b, size_t n, const char *name) {
    size_t l = strlen(name);
    return n == l && memcmp(b, name, l) == 0;
}

/* ----------------------------------------------------------------- encoder */

/* dictionary.rs: a SET of SEQUENCEs, each a UTF8String key and its value.
   Every field is internally authored and short, so the one-byte length
   forms hold (sep_der_tlv refuses 256+). */

typedef struct {
    uint8_t *p;
    size_t n, cap;
    int err;
} SkBuf;

static void sk_append(SkBuf *b, const uint8_t *data, size_t n) {
    if (b->err || n > b->cap - b->n) {
        b->err = 1;
        return;
    }
    memcpy(b->p + b->n, data, n);
    b->n += n;
}

/* tagged(tag, bytes) appended to a buffer. */
static void sk_tagged(SkBuf *b, uint8_t tag, const uint8_t *v, size_t vn) {
    uint8_t tlv[260];
    size_t ol;
    if (sep_der_tlv(tag, v, vn, tlv, &ol)) {
        b->err = 1;
        return;
    }
    sk_append(b, tlv, ol);
}

/* One pair: SEQUENCE { UTF8 key, tagged value }. */
static void sk_pair(SkBuf *b, const char *key, uint8_t vtag, const uint8_t *v, size_t vn) {
    uint8_t pair[288];
    SkBuf pb = {pair, 0, sizeof pair, 0};
    sk_tagged(&pb, 12, (const uint8_t *)key, strlen(key));
    sk_tagged(&pb, vtag, v, vn);
    if (pb.err) {
        b->err = 1;
        return;
    }
    sk_tagged(b, 0x30, pair, pb.n);
}

/* One pair whose value is already a complete DER element: dictionary.rs
   appends the field's value bytes verbatim, so reference_key.rs nests the
   whole descriptor under "rk" without re-tagging it. */
static void sk_pair_element(SkBuf *b, const char *key, const uint8_t *element, size_t en) {
    uint8_t pair[288];
    SkBuf pb = {pair, 0, sizeof pair, 0};
    sk_tagged(&pb, 12, (const uint8_t *)key, strlen(key));
    sk_append(&pb, element, en);
    if (pb.err) {
        b->err = 1;
        return;
    }
    sk_tagged(b, 0x30, pair, pb.n);
}

/* One dictionary under construction; sk_dict_finish wraps it in the SET.
   The pair stream is written into a caller-owned buffer. */
typedef struct {
    uint8_t *inner;
    size_t cap;
    size_t innern;
    int err;
} SkDict;

static void sk_dict_tagged(SkDict *d, const char *key, uint8_t vtag, const uint8_t *v, size_t vn) {
    SkBuf b = {d->inner, d->innern, d->cap, 0};
    sk_pair(&b, key, vtag, v, vn);
    d->innern = b.n;
    if (b.err) d->err = 1;
}

static void sk_dict_number(SkDict *d, const char *key, uint32_t value) {
    uint8_t v[2];
    size_t vn;
    if (value < 128) {
        v[0] = (uint8_t)value;
        vn = 1;
    } else {
        v[0] = 0;
        v[1] = (uint8_t)value;
        vn = 2;
    }
    sk_dict_tagged(d, key, 2, v, vn);
}

/* A field whose value is a complete DER element (see sk_pair_element). */
static void sk_dict_element(SkDict *d, const char *key, const uint8_t *element, size_t en) {
    SkBuf b = {d->inner, d->innern, d->cap, 0};
    sk_pair_element(&b, key, element, en);
    d->innern = b.n;
    if (b.err) d->err = 1;
}

static void sk_dict_octets(SkDict *d, const char *key, const uint8_t *v, size_t vn) {
    sk_dict_tagged(d, key, 4, v, vn);
}

static int sk_dict_finish(SkDict *d, uint8_t *out, size_t outcap, size_t *outn) {
    if (d->err) return -1;
    /* The SET header is two or three bytes; check the room BEFORE writing. */
    if (d->innern + 3 > outcap) return -1;
    size_t ol;
    if (sep_der_tlv(0x31, d->inner, d->innern, out, &ol)) return -1;
    *outn = ol;
    return 0;
}

/* ------------------------------------------------------------- key ring */

/* reference_key.rs: the descriptor MAC over the sanitized metadata. */
#define SK_MAC_DOMAIN "Stela SEP reference descriptor MAC v1\0"

static void sk_mac(const uint8_t root[32], const uint8_t *metadata, size_t mn, uint8_t mac[32]) {
    uint8_t msg[512];
    size_t at = 0;
    memcpy(msg + at, SK_MAC_DOMAIN, sizeof SK_MAC_DOMAIN - 1); /* the NUL is part of it */
    at += sizeof SK_MAC_DOMAIN - 1;
    if (mn > sizeof msg - at) return; /* unreachable: metadata is bounded */
    memcpy(msg + at, metadata, mn);
    sep_hmac_sha256(root, 32, msg, at + mn, mac);
}

/* reference_key.rs metadata(): the MAC input, without the mac field. */
static void sk_metadata(SkDict *d, uint32_t kind, uint32_t options, const uint8_t seed[32],
                        const uint8_t pub[32]) {
    sk_dict_number(d, "bc", SEP_REF_CLASS);
    sk_dict_number(d, "kt", kind);
    sk_dict_octets(d, "pub", pub, 32);
    sk_dict_number(d, "rko", options);
    sk_dict_octets(d, "salt", seed, 32);
    sk_dict_number(d, "v", 1);
}

/* reference_key.rs create(): the whole constructor reply. */
static int sk_create(const uint8_t root[32], uint32_t kind, uint32_t options, const uint8_t seed[32],
                     uint8_t *out, size_t outcap, size_t *outn) {
    uint8_t scalar[32], point[65];
    if (sep_ref_scalar(root, kind, options, seed, scalar)) return -1;
    if (sep_p256_public(scalar, point)) return -1;
    uint8_t metabin[256], metaset[260];
    SkDict meta = {metabin, sizeof metabin, 0, 0};
    sk_metadata(&meta, kind, options, seed, point + 1);
    if (meta.err) return -1;
    /* The MAC covers the metadata's complete SET TLV: reference_key.rs
       authenticates metadata(), which is itself a dictionary. */
    size_t metan;
    if (sk_dict_finish(&meta, metaset, sizeof metaset, &metan)) return -1;
    uint8_t mac[32];
    sk_mac(root, metaset, metan, mac);
    uint8_t descbuf[256];
    SkDict desc = {descbuf, sizeof descbuf, 0, 0};
    sk_dict_number(&desc, "bc", SEP_REF_CLASS);
    sk_dict_number(&desc, "kt", kind);
    sk_dict_octets(&desc, "mac", mac, 32);
    sk_dict_octets(&desc, "pub", point + 1, 32);
    sk_dict_number(&desc, "rko", options);
    sk_dict_octets(&desc, "salt", seed, 32);
    sk_dict_number(&desc, "v", 1);
    if (desc.err) return -1;
    uint8_t descriptor[260];
    size_t dn;
    if (sk_dict_finish(&desc, descriptor, sizeof descriptor, &dn)) return -1;
    uint8_t resultbuf[300];
    SkDict outer = {resultbuf, sizeof resultbuf, 0, 0};
    sk_dict_element(&outer, "rk", descriptor, dn); /* the descriptor goes in verbatim */
    if (outer.err) return -1;
    return sk_dict_finish(&outer, out, outcap, outn);
}

/* reference_key.rs field(): the next pair whose key is exactly `name`,
   returning its value's content. */
static int sk_field(SkCur *fields, const char *name, uint32_t tag, const uint8_t **value,
                    size_t *valn) {
    SkEl pair;
    if (sk_take(fields, 16, &pair)) return -1;
    SkCur entry = {pair.value, pair.valn};
    SkEl key;
    if (sk_take(&entry, 12, &key)) return -1;
    if (!sk_is(key.value, key.valn, name)) return -1;
    SkEl v;
    if (sk_take(&entry, tag, &v)) return -1;
    if (!sk_end(&entry)) return -1;
    *value = v.value;
    *valn = v.valn;
    return 0;
}

/* reference_key.rs open(): validate the sealed descriptor — every field in
   its exact order, the MAC over the metadata, then the scalar's public
   point against the sealed one. Returns the scalar and the 65-byte point. */
static int sk_open(const uint8_t root[32], const uint8_t *bytes, size_t n, uint8_t scalar[32],
                   uint8_t public[65]) {
    SkCur outer = {bytes, n};
    SkEl set;
    if (sk_take(&outer, 17, &set)) return -1;
    if (!sk_end(&outer)) return -1;
    SkCur fields = {set.value, set.valn};
    const uint8_t *descriptor;
    size_t dn;
    if (sk_field(&fields, "rk", 17, &descriptor, &dn)) return -1;
    if (!sk_end(&fields)) return -1;
    SkCur d = {descriptor, dn};
    const uint8_t *v;
    size_t vn, un;
    if (sk_field(&d, "bc", 2, &v, &vn)) return -1;
    const uint8_t *u = sk_unsigned(v, vn, &un);
    if (!u || un != 1 || u[0] != SEP_REF_CLASS) return -1;
    if (sk_field(&d, "kt", 2, &v, &vn)) return -1;
    u = sk_unsigned(v, vn, &un);
    if (!u || un != 1 || (u[0] != 4 && u[0] != 5)) return -1;
    uint32_t kind = u[0];
    const uint8_t *mac;
    size_t macn;
    if (sk_field(&d, "mac", 4, &mac, &macn)) return -1;
    const uint8_t *pub;
    size_t pubn;
    if (sk_field(&d, "pub", 4, &pub, &pubn)) return -1;
    if (sk_field(&d, "rko", 2, &v, &vn)) return -1;
    u = sk_unsigned(v, vn, &un);
    if (!u || un != 1 || u[0] > 1) return -1;
    uint32_t options = u[0];
    const uint8_t *seed;
    size_t seedn;
    if (sk_field(&d, "salt", 4, &seed, &seedn)) return -1;
    if (seedn != 32) return -1;
    if (sk_field(&d, "v", 2, &v, &vn)) return -1;
    u = sk_unsigned(v, vn, &un);
    if (!u || un != 1 || u[0] != 1) return -1;
    if (!sk_end(&d)) return -1;
    if (pubn != 32 || macn != 32) return -1;
    uint8_t metabin[256], metaset[260];
    SkDict meta = {metabin, sizeof metabin, 0, 0};
    sk_metadata(&meta, kind, options, seed, pub);
    if (meta.err) return -1;
    size_t metan;
    if (sk_dict_finish(&meta, metaset, sizeof metaset, &metan)) return -1;
    uint8_t want[32];
    sk_mac(root, metaset, metan, want);
    unsigned diff = 0;
    for (int i = 0; i < 32; i++) diff |= want[i] ^ mac[i];
    if (diff) return -1; /* authentication failed */
    if (sep_ref_scalar(root, kind, options, seed, scalar)) return -1;
    if (sep_p256_public(scalar, public)) return -1;
    if (memcmp(public + 1, pub, 32)) return -1; /* the point does not match its scalar */
    return 0;
}

/* ------------------------------------------------------------- provision */

int sep_keys_provision(uint64_t ecid, uint8_t system_key_root[32])
{
    if (ecid == 0)
        return -1;
    uint8_t ecid_be[8];
    for (int i = 0; i < 8; i++) ecid_be[i] = (uint8_t)(ecid >> (56 - 8 * i));
    static const char machine_domain[] = "Henge SEP machine root v1\0"; /* 26 bytes, NUL included */
    uint8_t machine_root[32];
    sep_hmac_sha256((const uint8_t *)machine_domain, sizeof machine_domain, ecid_be, sizeof ecid_be,
                    machine_root);
    static const char purpose[] = "keystore/system-key-root/v1"; /* 27 bytes, no NUL */
    return sep_uid_derive(machine_root, SEP_DOMAIN_UID, sizeof SEP_DOMAIN_UID - 1, ecid,
                          (const uint8_t *)purpose, sizeof purpose - 1, system_key_root);
}

/* -------------------------------------------------------------- operation */

enum {
    OP_NONE = -1,
    OP_PUBLIC, /* osgkp */
    OP_CREATE, /* oc    */
    OP_ATTEST, /* osa   */
    OP_SIGN    /* osgn  */
};

int sep_keys_operation(uint32_t variant, uint32_t transport_operation, const uint8_t root[32],
                       const uint8_t *dict, size_t dictn, const uint8_t seed[32],
                       SepKeysCache *cache, uint8_t *out, size_t outcap, size_t *outlen) {
    if (variant != 0) return -1;
    /* The outer SET of pairs, in ascending key order. */
    SkCur outer = {dict, dictn};
    SkEl set;
    if (sk_take(&outer, 17, &set)) return -1;
    if (!sk_end(&outer)) return -1;
    SkCur pairs = {set.value, set.valn};
    const uint8_t *prev = NULL;
    size_t prevn = 0;
    int op = OP_NONE;
    int have_skt = 0, have_skg = 0, have_bc = 0, have_kt = 0, have_rko = 0, have_rk = 0,
        have_d = 0;
    uint32_t skt = 0, skg = 0, bc = 0, kt = 0, rko = 0;
    const uint8_t *rk = NULL;
    size_t rkn = 0;
    const uint8_t *dg = NULL;
    size_t dgn = 0;
    while (pairs.n) {
        SkEl entry_el;
        if (sk_take(&pairs, 16, &entry_el)) return -1;
        SkCur entry = {entry_el.value, entry_el.valn};
        SkEl key;
        if (sk_take(&entry, 12, &key)) return -1;
        if (prev && sk_cmp(prev, prevn, key.value, key.valn) >= 0) return -1; /* duplicated or unsorted */
        prev = key.value;
        prevn = key.valn;
        if (sk_is(key.value, key.valn, "o")) {
            SkEl v;
            if (sk_take(&entry, 12, &v)) return -1;
            if (sk_is(v.value, v.valn, "oskgp"))
                op = OP_PUBLIC;
            else if (sk_is(v.value, v.valn, "oc"))
                op = OP_CREATE;
            else if (sk_is(v.value, v.valn, "osa"))
                op = OP_ATTEST;
            else if (sk_is(v.value, v.valn, "osgn"))
                op = OP_SIGN;
            else
                return -1;
        } else if (sk_is(key.value, key.valn, "skt")) {
            uint32_t v;
            if (sk_parameter_number(&entry, &v)) return -1;
            if (have_skt || (v != 1 && v != 7)) return -1;
            have_skt = 1;
            skt = v;
        } else if (sk_is(key.value, key.valn, "skg")) {
            uint32_t v;
            if (sk_parameter_number(&entry, &v)) return -1;
            if (have_skg || (v != 1 && v != 2)) return -1;
            have_skg = 1;
            skg = v;
        } else if (sk_is(key.value, key.valn, "bc")) {
            if (sk_parameter_number(&entry, &bc)) return -1;
            have_bc = 1;
        } else if (sk_is(key.value, key.valn, "kt")) {
            if (sk_parameter_number(&entry, &kt)) return -1;
            have_kt = 1;
        } else if (sk_is(key.value, key.valn, "rko")) {
            if (sk_parameter_number(&entry, &rko)) return -1;
            have_rko = 1;
        } else if (sk_is(key.value, key.valn, "rk")) {
            SkEl v;
            if (sk_take(&entry, 17, &v)) return -1;
            rk = v.encoded; /* the complete constructor reply, header included */
            rkn = v.encn;
            have_rk = 1;
        } else if (sk_is(key.value, key.valn, "d")) {
            SkEl v;
            if (sk_take(&entry, 4, &v)) return -1;
            dg = v.value;
            dgn = v.valn;
            have_d = 1;
        } else {
            return -1; /* an unimplemented parameter */
        }
        if (!sk_end(&entry)) return -1;
    }
    switch (op) {
    case OP_CREATE: {
        if (have_skt || have_skg || have_rk || have_d || !have_bc || !have_kt) return -1;
        if (transport_operation != 0) return -1;
        if (bc != SEP_REF_CLASS) return -1;
        uint32_t options = have_rko ? rko : 0;
        if (options != 0 && options != 1) return -1;
        if (kt != 4 && kt != 5) return -1;
        return sk_create(root, kt, options, seed, out, outcap, outlen);
    }
    case OP_SIGN: {
        if (transport_operation != 0 || have_skt || have_skg || have_bc || have_kt || have_rko)
            return -1;
        if (!have_rk || !have_d || dgn != 32) return -1;
        uint8_t scalar[32], public[65];
        if (sk_open(root, rk, rkn, scalar, public)) return -1;
        uint8_t der[SEP_DER_MAX];
        size_t dern;
        if (sep_ecdsa_sign_p256(scalar, dg, der, &dern)) return -1;
        /* The reply is tagged(4, DER); the DER is under 128 bytes, so the
           header is two bytes. Check the room BEFORE writing. */
        if (dern + 2 > outcap) return -1;
        size_t ol;
        if (sep_der_tlv(4, der, dern, out, &ol)) return -1;
        *outlen = ol;
        return 0;
    }
    case OP_ATTEST: {
        if (have_d) return -1;
        if (transport_operation != 0 || have_skt || have_skg || have_bc || have_kt) return -1;
        if (have_rko && rko != 0 && rko != 1) return -1;
        if (!have_rk) return -1;
        uint8_t scalar[32], public[65];
        if (sk_open(root, rk, rkn, scalar, public)) return -1;
        if (!cache->identity_cached) {
            if (sep_identity_scalar(root, cache->identity_scalar)) return -1;
            if (sep_p256_public(cache->identity_scalar, cache->identity_public)) return -1;
            cache->identity_cached = 1;
        }
        /* Stela signs the uncompressed reference point: SHA-256 over the
           65 bytes, then RFC 6979 with the identity key, raw DER out. */
        uint8_t digest[32], der[SEP_DER_MAX];
        size_t dern;
        sep_sha256(public, 65, digest);
        if (sep_ecdsa_sign_p256(cache->identity_scalar, digest, der, &dern)) return -1;
        if (dern > outcap) return -1;
        memcpy(out, der, dern);
        *outlen = dern;
        return 0;
    }
    case OP_PUBLIC: {
        if (have_bc || have_kt || have_rko || have_rk || have_d) return -1;
        if (!have_skt || !have_skg) return -1;
        if (skt == 1 && skg == 1) {
            if (!cache->identity_cached) {
                if (sep_identity_scalar(root, cache->identity_scalar)) return -1;
                if (sep_p256_public(cache->identity_scalar, cache->identity_public)) return -1;
                cache->identity_cached = 1;
            }
            if (65 > outcap) return -1;
            memcpy(out, cache->identity_public, 65);
            *outlen = 65;
            return 0;
        }
        if (skt == 7 && skg == 2) {
            if (!cache->local_signing_cached) {
                uint8_t ls[48];
                if (sep_local_scalar(root, ls)) return -1;
                if (sep_p384_public(ls, cache->local_signing_public)) return -1;
                cache->local_signing_cached = 1;
            }
            if (97 > outcap) return -1;
            memcpy(out, cache->local_signing_public, 97);
            *outlen = 97;
            return 0;
        }
        return -1; /* an unimplemented type/generation pair */
    }
    default:
        return -1; /* no operation named */
    }
}

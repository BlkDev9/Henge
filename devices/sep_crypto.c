/* The SEP's crypto primitives, ported from Stela's stela-soc SEP so the guest's
   AppleKeyStore sees byte-identical keys and signatures. Everything runs on one
   6-limb (384-bit) modular arithmetic: P-256 values are zero-extended into it.
   Multiplication is schoolbook into 12 limbs; reduction is binary long division
   (shift one dividend bit in, conditional subtract), which works for any modulus
   and keeps the port obviously correct. Point arithmetic is the a = -3 Jacobian
   variant verified against an affine reference (verify_jacobian.py). Hashes and
   HMAC are the FIPS 180-4 implementations. Self-contained: sep.c links this
   without pulling in the rest of the engine. */
#include "sep_crypto.h"

#include <string.h>

/* ------------------------------------------------------------------ hashes */

static const uint32_t K256[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
    0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
    0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
    0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
    0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
    0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U,
};
static const uint32_t IV256[8] = {
    0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU, 0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U,
};
static const uint64_t K384[80] = {
    0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
    0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
    0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
    0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
    0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
    0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
    0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
    0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
    0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
    0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
    0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
    0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
    0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
    0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
    0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
    0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
    0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
    0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
    0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
    0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
};
static const uint64_t IV384[8] = {
    0xcbbb9d5dc1059ed8ULL, 0x629a292a367cd507ULL, 0x9159015a3070dd17ULL, 0x152fecd8f70e5939ULL,
    0x67332667ffc00b31ULL, 0x8eb44a8768581511ULL, 0xdb0c2e0d64f98fa7ULL, 0x47b5481dbefa4fa4ULL,
};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define ROR64(x, n) (((x) >> (n)) | ((x) << (64 - (n))))

static void be64_put(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (56 - 8 * i));
}

/* ---- SHA-256 (streaming, 64-byte blocks) ---- */
typedef struct {
    uint32_t h[8];
    uint8_t buf[64];
    uint64_t len;
    size_t fill;
} sha256_ctx;

static void sha256_block(sha256_ctx *c, const uint8_t *p)
{
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
               ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = h + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha256_init(sha256_ctx *c)
{
    memcpy(c->h, IV256, sizeof(c->h));
    c->len = 0;
    c->fill = 0;
}

static void sha256_update(sha256_ctx *c, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    c->len += n;
    if (c->fill) {
        size_t take = 64 - c->fill;
        if (take > n) take = n;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take;
        p += take;
        n -= take;
        if (c->fill < 64)
            return;
        sha256_block(c, c->buf);
        c->fill = 0;
    }
    while (n >= 64) {
        sha256_block(c, p);
        p += 64;
        n -= 64;
    }
    if (n) {
        memcpy(c->buf, p, n);
        c->fill = n;
    }
}

static void sha256_final(sha256_ctx *c, uint8_t out[32])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    pad = 0x00;
    while (c->fill != 56)
        sha256_update(c, &pad, 1);
    uint8_t lenbe[8];
    be64_put(lenbe, bits);
    sha256_update(c, lenbe, 8);
    for (int i = 0; i < 8; i++) {
        out[4 * i] = (uint8_t)(c->h[i] >> 24);
        out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
        out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
        out[4 * i + 3] = (uint8_t)c->h[i];
    }
}

void sep_sha256(const uint8_t *data, size_t n, uint8_t out[32])
{
    sha256_ctx c;
    sha256_init(&c);
    sha256_update(&c, data, n);
    sha256_final(&c, out);
}

/* ---- SHA-384 ---- */
typedef struct {
    uint64_t h[8];
    uint8_t buf[128];
    uint64_t len;
    size_t fill;
} sha384_ctx;

static void sha384_block(sha384_ctx *c, const uint8_t *p)
{
    uint64_t w[80];
    for (int i = 0; i < 16; i++) {
        uint64_t v = 0;
        for (int j = 0; j < 8; j++)
            v = (v << 8) | p[8 * i + j];
        w[i] = v;
    }
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = ROR64(w[i - 15], 1) ^ ROR64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = ROR64(w[i - 2], 19) ^ ROR64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3];
    uint64_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = ROR64(e, 14) ^ ROR64(e, 18) ^ ROR64(e, 41);
        uint64_t ch = (e & f) ^ (~e & g);
        uint64_t t1 = h + S1 + ch + K384[i] + w[i];
        uint64_t S0 = ROR64(a, 28) ^ ROR64(a, 34) ^ ROR64(a, 39);
        uint64_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint64_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha384_init(sha384_ctx *c)
{
    memcpy(c->h, IV384, sizeof(c->h));
    c->len = 0;
    c->fill = 0;
}

static void sha384_update(sha384_ctx *c, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    c->len += n;
    if (c->fill) {
        size_t take = 128 - c->fill;
        if (take > n) take = n;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take;
        p += take;
        n -= take;
        if (c->fill < 128)
            return;
        sha384_block(c, c->buf);
        c->fill = 0;
    }
    while (n >= 128) {
        sha384_block(c, p);
        p += 128;
        n -= 128;
    }
    if (n) {
        memcpy(c->buf, p, n);
        c->fill = n;
    }
}

static void sha384_final(sha384_ctx *c, uint8_t out[48])
{
    uint64_t bits = c->len * 8;
    uint8_t pad = 0x80;
    sha384_update(c, &pad, 1);
    pad = 0x00;
    while (c->fill != 112)
        sha384_update(c, &pad, 1);
    uint8_t lenbe[16];
    memset(lenbe, 0, 8);
    be64_put(lenbe + 8, bits);
    sha384_update(c, lenbe, 16);
    /* SHA-384 outputs only the first 48 bytes (6 limbs) of the 64-byte state */
    for (int i = 0; i < 6; i++)
        for (int j = 0; j < 8; j++)
            out[8 * i + j] = (uint8_t)(c->h[i] >> (56 - 8 * j));
}

void sep_sha384(const uint8_t *data, size_t n, uint8_t out[48])
{
    sha384_ctx c;
    sha384_init(&c);
    sha384_update(&c, data, n);
    sha384_final(&c, out);
}

/* ---- HMAC (generic over the two hashes) ---- */

/* RFC 2104: B is the hash's block size (64 for SHA-256, 128 for SHA-384/512);
   keys longer than B are hashed down to the digest first. */
static void hmac_core(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen,
                      int sha384, uint8_t *out)
{
    const size_t B = sha384 ? 128 : 64;
    uint8_t k[128];
    memset(k, 0, sizeof(k));
    if (klen > B) {
        if (sha384)
            sep_sha384(key, klen, k);
        else
            sep_sha256(key, klen, k);
    } else {
        memcpy(k, key, klen);
    }
    uint8_t ipad[128], opad[128];
    for (size_t i = 0; i < B; i++) {
        ipad[i] = (uint8_t)(k[i] ^ 0x36);
        opad[i] = (uint8_t)(k[i] ^ 0x5c);
    }
    size_t hlen = sha384 ? 48 : 32;
    uint8_t inner[48];
    if (sha384) {
        sha384_ctx c;
        sha384_init(&c);
        sha384_update(&c, ipad, B);
        sha384_update(&c, msg, mlen);
        sha384_final(&c, inner);
        sha384_init(&c);
        sha384_update(&c, opad, B);
        sha384_update(&c, inner, hlen);
        sha384_final(&c, out);
    } else {
        sha256_ctx c;
        sha256_init(&c);
        sha256_update(&c, ipad, B);
        sha256_update(&c, msg, mlen);
        sha256_final(&c, inner);
        sha256_init(&c);
        sha256_update(&c, opad, B);
        sha256_update(&c, inner, hlen);
        sha256_final(&c, out);
    }
}

void sep_hmac_sha256(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[32])
{
    hmac_core(key, klen, msg, mlen, 0, out);
}

void sep_hmac_sha384(const uint8_t *key, size_t klen, const uint8_t *msg, size_t mlen, uint8_t out[48])
{
    hmac_core(key, klen, msg, mlen, 1, out);
}

/* ------------------------------------------------------- 384-bit big ints */
/* Limbs are 64 bits, little-endian order (limb 0 = least significant). One
   6-limb space serves both curves: P-256 scalars/points are zero-extended. */
#define NL 6

static void bn_zero(uint64_t a[NL])
{
    memset(a, 0, NL * sizeof(uint64_t));
}

static void bn_set_bytes(uint64_t a[NL], const uint8_t *p, size_t n)
{
    /* p is big-endian, n <= 48 */
    bn_zero(a);
    for (size_t i = 0; i < n; i++)
        a[i / 8] |= ((uint64_t)p[n - 1 - i]) << (8 * (i % 8));
}

/* Write the low n bytes of the value as big-endian (byte 0 = bits 8n-8..8n). */
static void bn_get_bytes(const uint64_t a[NL], uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int shift = 8 * ((int)n - 1 - (int)i);
        p[i] = (uint8_t)((a[shift / 64] >> (shift % 64)) & 0xff);
    }
}

/* compare a vs b as 384-bit numbers; -1, 0, +1 */
static int bn_cmp(const uint64_t a[NL], const uint64_t b[NL])
{
    for (int i = NL - 1; i >= 0; i--) {
        if (a[i] != b[i])
            return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

/* a += b, returns carry */
static uint64_t bn_add_raw(uint64_t a[NL], const uint64_t b[NL])
{
    uint64_t carry = 0;
    for (int i = 0; i < NL; i++) {
        uint64_t s = a[i] + carry;
        carry = (s < a[i]) ? 1 : 0;
        s += b[i];
        carry += (s < b[i]) ? 1 : 0;
        a[i] = s;
    }
    return carry;
}

/* a -= b, returns borrow */
static uint64_t bn_sub_raw(uint64_t a[NL], const uint64_t b[NL])
{
    uint64_t borrow = 0;
    for (int i = 0; i < NL; i++) {
        uint64_t b1 = (a[i] < b[i]) ? 1 : 0;
        uint64_t d = a[i] - b[i];
        uint64_t b2 = (d < borrow) ? 1 : 0;
        a[i] = d - borrow;
        borrow = b1 | b2;
    }
    return borrow;
}

/* a = a * b (6-limb * 6-limb into 12 limbs, schoolbook, __uint128_t) */
static void bn_mul(const uint64_t a[NL], const uint64_t b[NL], uint64_t out[2 * NL])
{
    memset(out, 0, 2 * NL * sizeof(uint64_t));
    for (int i = 0; i < NL; i++) {
        uint64_t carry = 0;
        for (int j = 0; j < NL; j++) {
            unsigned __int128 cur = (unsigned __int128)a[i] * b[j] + out[i + j] + carry;
            out[i + j] = (uint64_t)cur;
            carry = (uint64_t)(cur >> 64);
        }
        out[i + NL] = carry;
    }
}

/* Binary long division: reduce the (up to 768-bit) value in src modulo m.
   Invariant: before each step rem < m; after the shift rem < 2m, so one
   conditional subtract restores the invariant. rem[6] is the 385th bit and
   ends up zero. */
static void bn_reduce(const uint64_t *src, int nbits, const uint64_t m[NL], uint64_t out[NL])
{
    uint64_t rem[7] = {0};
    /* Skip leading zero bits: start at the highest set bit of src. */
    int top = -1;
    for (int limb = (nbits + 63) / 64 - 1; limb >= 0; limb--) {
        if (src[limb]) {
            top = 64 * limb + 63 - __builtin_clzll(src[limb]);
            break;
        }
    }
    if (top < 0) {
        bn_zero(out);
        return;
    }
    for (int bit = top; bit >= 0; bit--) {
        uint64_t pbit = (src[bit / 64] >> (bit % 64)) & 1;
        for (int i = 6; i > 0; i--)
            rem[i] = (rem[i] << 1) | (rem[i - 1] >> 63);
        rem[0] = (rem[0] << 1) | pbit;
        int geq = rem[6] != 0;
        if (!geq) {
            for (int i = NL - 1; i >= 0; i--) {
                if (rem[i] != m[i]) {
                    geq = rem[i] > m[i];
                    break;
                }
            }
        }
        if (geq) {
            uint64_t borrow = 0;
            for (int i = 0; i < NL; i++) {
                uint64_t b1 = (rem[i] < m[i]) ? 1 : 0;
                uint64_t d = rem[i] - m[i];
                uint64_t b2 = (d < borrow) ? 1 : 0;
                rem[i] = d - borrow;
                borrow = b1 | b2;
            }
            rem[6] -= borrow; /* borrow <= rem[6] by the invariant */
        }
    }
    for (int i = 0; i < NL; i++)
        out[i] = rem[i];
}

static void bn_mulmod(const uint64_t a[NL], const uint64_t b[NL], const uint64_t m[NL], uint64_t out[NL])
{
    uint64_t prod[2 * NL];
    bn_mul(a, b, prod);
    bn_reduce(prod, 2 * NL * 64, m, out);
}

static void bn_addmod(const uint64_t a[NL], const uint64_t b[NL], const uint64_t m[NL], uint64_t out[NL])
{
    /* Add into 7 limbs, then reduce: always correct, even when a + b
       overflows 384 bits (possible for moduli near 2^384). */
    uint64_t t[7] = {0};
    uint64_t carry = 0;
    for (int i = 0; i < NL; i++) {
        uint64_t s = a[i] + carry;
        carry = (s < a[i]) ? 1 : 0;
        s += b[i];
        carry += (s < b[i]) ? 1 : 0;
        t[i] = s;
    }
    t[6] = carry;
    bn_reduce(t, 7 * 64, m, out);
}

static void bn_submod(const uint64_t a[NL], const uint64_t b[NL], const uint64_t m[NL], uint64_t out[NL])
{
    uint64_t t[NL];
    memcpy(t, a, sizeof(t));
    if (bn_sub_raw(t, b))
        bn_add_raw(t, m);
    memcpy(out, t, sizeof(t));
}

static int bn_is_zero(const uint64_t a[NL])
{
    uint64_t acc = 0;
    for (int i = 0; i < NL; i++)
        acc |= a[i];
    return acc == 0;
}

/* out = base^exp mod m, MSB-first square-and-multiply */
static void bn_powmod(const uint64_t base[NL], const uint64_t exp[NL], const uint64_t m[NL], uint64_t out[NL])
{
    uint64_t result[NL] = {1};
    uint64_t b[NL];
    memcpy(b, base, sizeof(b));
    int top = -1;
    for (int limb = NL - 1; limb >= 0; limb--) {
        if (exp[limb]) {
            top = 64 * limb + 63 - __builtin_clzll(exp[limb]);
            break;
        }
    }
    if (top < 0) {
        bn_zero(out); /* 0^0 convention; never hit with m-2 exponents */
        return;
    }
    for (int bit = top; bit >= 0; bit--) {
        uint64_t t[NL];
        bn_mulmod(result, result, m, t);
        memcpy(result, t, sizeof(result));
        if ((exp[bit / 64] >> (bit % 64)) & 1)
            bn_mulmod(result, b, m, result);
    }
    memcpy(out, result, sizeof(result));
}

/* Modular inverse over a prime m (Fermat): out = a^(m-2) mod m. */
static void bn_inverse(const uint64_t a[NL], const uint64_t m[NL], uint64_t out[NL])
{
    uint64_t e[NL];
    memcpy(e, m, sizeof(e));
    uint64_t two[NL] = {2};
    bn_sub_raw(e, two);
    bn_powmod(a, e, m, out);
}

/* ------------------------------------------------------------------ curves */

typedef struct {
    uint64_t p[NL], n[NL], gx[NL], gy[NL], b[NL];
    int coord_bytes; /* serialized coordinate width: 32 or 48 */
} sep_curve;

static const sep_curve CURVE_P256 = {
    .p = {0xffffffffffffffffULL, 0x00000000ffffffffULL, 0, 0xffffffff00000001ULL, 0, 0},
    .n = {0xf3b9cac2fc632551ULL, 0xbce6faada7179e84ULL, 0xffffffffffffffffULL, 0xffffffff00000000ULL, 0, 0},
    .gx = {0xf4a13945d898c296ULL, 0x77037d812deb33a0ULL, 0xf8bce6e563a440f2ULL, 0x6b17d1f2e12c4247ULL, 0, 0},
    .gy = {0xcbb6406837bf51f5ULL, 0x2bce33576b315eceULL, 0x8ee7eb4a7c0f9e16ULL, 0x4fe342e2fe1a7f9bULL, 0, 0},
    .b = {0x3bce3c3e27d2604bULL, 0x651d06b0cc53b0f6ULL, 0xb3ebbd55769886bcULL, 0x5ac635d8aa3a93e7ULL, 0, 0},
    .coord_bytes = 32,
};

static const sep_curve CURVE_P384 = {
    .p = {0x00000000ffffffffULL, 0xffffffff00000000ULL, 0xfffffffffffffffeULL,
          0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL},
    .n = {0xecec196accc52973ULL, 0x581a0db248b0a77aULL, 0xc7634d81f4372ddfULL,
          0xffffffffffffffffULL, 0xffffffffffffffffULL, 0xffffffffffffffffULL},
    .gx = {0x3a545e3872760ab7ULL, 0x5502f25dbf55296cULL, 0x59f741e082542a38ULL,
           0x6e1d3b628ba79b98ULL, 0x8eb1c71ef320ad74ULL, 0xaa87ca22be8b0537ULL},
    .gy = {0x7a431d7c90ea0e5fULL, 0x0a60b1ce1d7e819dULL, 0xe9da3113b5f0b8c0ULL,
           0xf8f41dbd289a147cULL, 0x5d9e98bf9292dc29ULL, 0x3617de4a96262c6fULL},
    .b = {0x2a85c8edd3ec2aefULL, 0xc656398d8a2ed19dULL, 0x0314088f5013875aULL,
          0x181d9c6efe814112ULL, 0x988e056be3f82d19ULL, 0xb3312fa7e23ee7e4ULL},
    .coord_bytes = 48,
};

/* Jacobian point on y^2 = x^3 - 3x + b; Z = 0 means infinity. Formulas are
   the ones verified against the affine reference in verify_jacobian.py. */
typedef struct {
    uint64_t X[NL], Y[NL], Z[NL];
} jpoint;

static void jp_set_inf(jpoint *q)
{
    bn_zero(q->X);
    q->Y[0] = 1;
    bn_zero(q->Z);
}

static void jp_double(const sep_curve *c, const jpoint *in, jpoint *out)
{
    if (bn_is_zero(in->Z) || bn_is_zero(in->Y)) {
        jp_set_inf(out);
        return;
    }
    const uint64_t *X = in->X, *Y = in->Y, *Z = in->Z, *p = c->p;
    uint64_t XX[NL], ZZ[NL], Z4[NL], Nn[NL], NN[NL], YY[NL], XXY2[NL], Y4[NL], t[NL];
    bn_mulmod(X, X, p, XX);
    bn_mulmod(Z, Z, p, ZZ);
    bn_mulmod(ZZ, ZZ, p, Z4);
    /* Nn = 3 * (XX - Z4)  (a = -3) */
    bn_submod(XX, Z4, p, t);
    bn_addmod(t, t, p, Nn);
    bn_addmod(Nn, t, p, Nn);
    bn_mulmod(Nn, Nn, p, NN);
    bn_mulmod(Y, Y, p, YY);
    bn_mulmod(X, YY, p, XXY2);
    /* X3 = NN - 8*XXY2 */
    uint64_t eight[NL];
    memcpy(eight, XXY2, sizeof(eight));
    for (int i = 0; i < 3; i++)
        bn_addmod(eight, eight, p, eight);
    bn_submod(NN, eight, p, out->X);
    /* Y3 = Nn * (12*XXY2 - NN) - 8*Y4 */
    uint64_t twelve[NL];
    memcpy(twelve, XXY2, sizeof(twelve));
    bn_addmod(twelve, twelve, p, twelve); /* 2x */
    bn_addmod(twelve, twelve, p, twelve); /* 4x */
    bn_addmod(twelve, eight, p, twelve);  /* 4x + 8x = 12x */
    bn_submod(twelve, NN, p, t);
    bn_mulmod(Nn, t, p, t);
    bn_mulmod(YY, YY, p, Y4);
    memcpy(eight, Y4, sizeof(eight));
    for (int i = 0; i < 3; i++)
        bn_addmod(eight, eight, p, eight);
    bn_submod(t, eight, p, out->Y);
    /* Z3 = 2*Y*Z */
    bn_mulmod(Y, Z, p, t);
    bn_addmod(t, t, p, out->Z);
}

static void jp_add(const sep_curve *c, const jpoint *p1, const jpoint *p2, jpoint *out)
{
    if (bn_is_zero(p1->Z)) {
        *out = *p2;
        return;
    }
    if (bn_is_zero(p2->Z)) {
        *out = *p1;
        return;
    }
    const uint64_t *p = c->p;
    uint64_t Z1Z1[NL], Z2Z2[NL], U1[NL], U2[NL], S1[NL], S2[NL], H[NL], R[NL];
    bn_mulmod(p1->Z, p1->Z, p, Z1Z1);
    bn_mulmod(p2->Z, p2->Z, p, Z2Z2);
    bn_mulmod(p1->X, Z2Z2, p, U1);
    bn_mulmod(p2->X, Z1Z1, p, U2);
    bn_mulmod(p1->Y, p2->Z, p, S1);
    bn_mulmod(S1, Z2Z2, p, S1);
    bn_mulmod(p2->Y, p1->Z, p, S2);
    bn_mulmod(S2, Z1Z1, p, S2);
    bn_submod(U2, U1, p, H);
    bn_submod(S2, S1, p, R);
    if (bn_is_zero(H)) {
        if (bn_is_zero(R))
            jp_double(c, p1, out);
        else
            jp_set_inf(out); /* P1 = -P2 */
        return;
    }
    uint64_t HH[NL], HHH[NL], V[NL], t[NL], twoV[NL];
    bn_mulmod(H, H, p, HH);
    bn_mulmod(H, HH, p, HHH);
    bn_mulmod(U1, HH, p, V);
    bn_mulmod(R, R, p, t);
    bn_submod(t, HHH, p, t);
    bn_addmod(V, V, p, twoV);
    bn_submod(t, twoV, p, out->X);
    bn_submod(V, out->X, p, t);
    bn_mulmod(R, t, p, t);
    bn_mulmod(S1, HHH, p, twoV);
    bn_submod(t, twoV, p, out->Y);
    bn_mulmod(p1->Z, p2->Z, p, t);
    bn_mulmod(t, H, p, out->Z);
}

/* k * point; returns 0 on success, -1 if the result is infinity. */
static int jp_mul(const sep_curve *c, const uint64_t k[NL], const uint64_t gx[NL], const uint64_t gy[NL],
                  uint64_t x[NL], uint64_t y[NL])
{
    jpoint base = {{0}, {0}, {0}};
    memcpy(base.X, gx, sizeof(base.X));
    memcpy(base.Y, gy, sizeof(base.Y));
    base.Z[0] = 1;
    jpoint r;
    jp_set_inf(&r);
    int top = -1;
    for (int limb = NL - 1; limb >= 0; limb--) {
        if (k[limb]) {
            top = 64 * limb + 63 - __builtin_clzll(k[limb]);
            break;
        }
    }
    if (top < 0)
        return -1;
    for (int bit = top; bit >= 0; bit--) {
        jpoint t;
        jp_double(c, &r, &t);
        r = t;
        if ((k[bit / 64] >> (bit % 64)) & 1) {
            jp_add(c, &r, &base, &t);
            r = t;
        }
    }
    if (bn_is_zero(r.Z))
        return -1;
    /* affine: x = X/Z^2, y = Y/Z^3 */
    uint64_t zinv[NL], zinv2[NL];
    bn_inverse(r.Z, c->p, zinv);
    bn_mulmod(zinv, zinv, c->p, zinv2);
    bn_mulmod(r.X, zinv2, c->p, x);
    bn_mulmod(r.Y, zinv2, c->p, y);
    bn_mulmod(y, zinv, c->p, y);
    return 0;
}

/* scalar bytes (big-endian) -> 0x04 || X || Y */
static int curve_public(const sep_curve *c, const uint8_t *scalar, size_t slen, uint8_t *out)
{
    uint64_t d[NL], x[NL], y[NL];
    uint8_t tmp[48];
    bn_set_bytes(d, scalar, slen);
    if (jp_mul(c, d, c->gx, c->gy, x, y))
        return -1;
    out[0] = 0x04;
    bn_get_bytes(x, tmp, 48);
    memcpy(out + 1, tmp + 48 - c->coord_bytes, (size_t)c->coord_bytes);
    bn_get_bytes(y, tmp, 48);
    memcpy(out + 1 + c->coord_bytes, tmp + 48 - c->coord_bytes, (size_t)c->coord_bytes);
    return 0;
}

int sep_p256_public(const uint8_t scalar[32], uint8_t out[65])
{
    return curve_public(&CURVE_P256, scalar, 32, out);
}

int sep_p384_public(const uint8_t scalar[48], uint8_t out[97])
{
    return curve_public(&CURVE_P384, scalar, 48, out);
}

/* ------------------------------------------------------------- derivations */

int sep_uid_derive(const uint8_t root[32], const char *domain, size_t domlen,
                   uint64_t ecid, const uint8_t *context, size_t ctxlen, uint8_t out[32])
{
    if (ctxlen >= 1024)
        return -1;
    /* domain || ecid_be64 || be32(ctxlen) || context */
    size_t mlen = domlen + 8 + 4 + ctxlen;
    uint8_t msg[8 + 4 + 1024];
    if (mlen > sizeof(msg))
        return -1;
    size_t o = 0;
    memcpy(msg + o, domain, domlen);
    o += domlen;
    for (int i = 0; i < 8; i++)
        msg[o++] = (uint8_t)(ecid >> (56 - 8 * i));
    msg[o++] = (uint8_t)(ctxlen >> 24);
    msg[o++] = (uint8_t)(ctxlen >> 16);
    msg[o++] = (uint8_t)(ctxlen >> 8);
    msg[o++] = (uint8_t)ctxlen;
    memcpy(msg + o, context, ctxlen);
    sep_hmac_sha256(root, 32, msg, mlen, out);
    return 0;
}

static void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* d in [1, n-1]? */
static int scalar_in_range(const uint64_t d[NL], const uint64_t n[NL])
{
    static const uint64_t one[NL] = {1};
    uint64_t n1[NL];
    memcpy(n1, n, sizeof(n1));
    bn_sub_raw(n1, one);
    return bn_cmp(d, one) >= 0 && bn_cmp(d, n1) <= 0;
}

int sep_ref_scalar(const uint8_t root[32], uint32_t kind, uint32_t options,
                   const uint8_t seed[32], uint8_t scalar[32])
{
    static const char dom[] = "Stela SEP reference P-256 scalar v1\0";
    const size_t domlen = sizeof(dom) - 1; /* drop the implicit trailing NUL */
    const sep_curve *c = &CURVE_P256;
    uint8_t msg[domlen + 4 + 4 + 4 + 32 + 4];
    uint8_t cand[32];
    for (uint32_t counter = 0; counter < SEP_REF_MAX_TRIES; counter++) {
        size_t o = 0;
        memcpy(msg + o, dom, domlen);
        o += domlen;
        be32_put(msg + o, SEP_REF_CLASS);
        o += 4;
        be32_put(msg + o, kind);
        o += 4;
        be32_put(msg + o, options);
        o += 4;
        memcpy(msg + o, seed, 32);
        o += 32;
        be32_put(msg + o, counter);
        o += 4;
        sep_hmac_sha256(root, 32, msg, o, cand);
        uint64_t d[NL];
        bn_set_bytes(d, cand, 32);
        if (!scalar_in_range(d, c->n))
            continue;
        uint64_t x[NL], y[NL];
        if (jp_mul(c, d, c->gx, c->gy, x, y))
            return -1;
        /* Normalise so the public y is in the lower half: if p - y < y, use n - d. */
        uint64_t py[NL];
        memcpy(py, c->p, sizeof(py));
        if (bn_sub_raw(py, y))
            return -1; /* y > p impossible */
        if (bn_cmp(py, y) < 0) {
            uint64_t nd[NL];
            memcpy(nd, c->n, sizeof(nd));
            bn_sub_raw(nd, d);
            memcpy(d, nd, sizeof(d));
        }
        bn_get_bytes(d, cand, 32);
        memcpy(scalar, cand, 32);
        return 0;
    }
    return -1;
}

int sep_identity_scalar(const uint8_t root[32], uint8_t scalar[32])
{
    static const char dom[] = "Stela SEP system identity P-256 v1\0";
    const size_t domlen = sizeof(dom) - 1;
    const sep_curve *c = &CURVE_P256;
    uint8_t msg[domlen + 4 + 4 + 4];
    uint8_t cand[32];
    for (uint32_t counter = 0; counter < SEP_REF_MAX_TRIES; counter++) {
        size_t o = 0;
        memcpy(msg + o, dom, domlen);
        o += domlen;
        be32_put(msg + o, 1); /* identity type */
        o += 4;
        be32_put(msg + o, 1); /* generation */
        o += 4;
        be32_put(msg + o, counter);
        o += 4;
        sep_hmac_sha256(root, 32, msg, o, cand);
        uint64_t d[NL];
        bn_set_bytes(d, cand, 32);
        if (!scalar_in_range(d, c->n))
            continue;
        bn_get_bytes(d, cand, 32);
        memcpy(scalar, cand, 32);
        return 0;
    }
    return -1;
}

int sep_local_scalar(const uint8_t root[32], uint8_t scalar[48])
{
    static const char dom[] = "Stela SEP local signing P-384 v1\0";
    const size_t domlen = sizeof(dom) - 1;
    const sep_curve *c = &CURVE_P384;
    uint8_t msg[domlen + 4 + 32];
    uint8_t cand[48];
    for (uint32_t counter = 0; counter < SEP_REF_MAX_TRIES; counter++) {
        size_t o = 0;
        memcpy(msg + o, dom, domlen);
        o += domlen;
        be32_put(msg + o, counter);
        o += 4;
        memcpy(msg + o, root, 32);
        o += 32;
        sep_sha384(msg, o, cand);
        uint64_t d[NL];
        bn_set_bytes(d, cand, 48);
        if (!scalar_in_range(d, c->n))
            continue;
        bn_get_bytes(d, scalar, 48);
        return 0;
    }
    return -1;
}

/* ------------------------------------------------------- RFC 6979 ECDSA */

/* Deterministic nonce per RFC 6979 (SHA-256, P-256: qlen = 256, intlen = 32,
   excess = 0). x is the private key, h1 the digest. Returns 0 on success. */
static int rfc6979_k(const uint8_t x[32], const uint8_t h1[32], const uint64_t n[NL], uint64_t k[NL])
{
    uint8_t V[32], K[32];
    memset(V, 0x01, 32);
    memset(K, 0x00, 32);
    /* bits2octets(h1): z = int(h1) mod n, as intlen big-endian bytes.
       excess = 256 - qlen = 0 for P-256, so int(h1) is just h1. */
    uint64_t zz[NL];
    uint8_t z[32];
    bn_set_bytes(zz, h1, 32);
    bn_reduce(zz, 256, n, zz);
    bn_get_bytes(zz, z, 32);
    uint8_t buf[97];
    /* K = HMAC(K, V || 0x00 || int(x) || bits2octets(h1)) */
    memcpy(buf, V, 32);
    buf[32] = 0x00;
    memcpy(buf + 33, x, 32);
    memcpy(buf + 65, z, 32);
    sep_hmac_sha256(K, 32, buf, 97, K);
    /* V = HMAC(K, V) */
    sep_hmac_sha256(K, 32, V, 32, V);
    /* K = HMAC(K, V || 0x01 || int(x) || bits2octets(h1)) */
    memcpy(buf, V, 32);
    buf[32] = 0x01;
    memcpy(buf + 33, x, 32);
    memcpy(buf + 65, z, 32);
    sep_hmac_sha256(K, 32, buf, 97, K);
    /* V = HMAC(K, V) */
    sep_hmac_sha256(K, 32, V, 32, V);
    for (;;) {
        sep_hmac_sha256(K, 32, V, 32, V);
        uint64_t kv[NL];
        bn_set_bytes(kv, V, 32);
        static const uint64_t one[NL] = {1};
        if (bn_cmp(kv, one) >= 0 && bn_cmp(kv, n) < 0) {
            memcpy(k, kv, NL * sizeof(uint64_t));
            return 0;
        }
        /* K = HMAC(K, V || 0x00); V = HMAC(K, V) */
        memcpy(buf, V, 32);
        buf[32] = 0x00;
        sep_hmac_sha256(K, 32, buf, 33, K);
        sep_hmac_sha256(K, 32, V, 32, V);
    }
}

int sep_der_int(const uint8_t *v, size_t len, uint8_t *out, size_t *outlen)
{
    while (len > 1 && v[0] == 0) {
        v++;
        len--;
    }
    size_t n = len + ((v[0] & 0x80) ? 1 : 0);
    if (n > 127)
        return -1; /* Apple's encoder only emits the one-byte length form */
    size_t o = 0;
    out[o++] = 0x02;
    out[o++] = (uint8_t)n;
    if (v[0] & 0x80)
        out[o++] = 0x00;
    memcpy(out + o, v, len);
    o += len;
    *outlen = o;
    return 0;
}

int sep_der_tlv(uint8_t tag, const uint8_t *bytes, size_t len, uint8_t *out, size_t *outlen)
{
    if (len >= 256)
        return -1;
    size_t o = 0;
    out[o++] = tag;
    if (len >= 128)
        out[o++] = 0x81;
    out[o++] = (uint8_t)len;
    memcpy(out + o, bytes, len);
    o += len;
    *outlen = o;
    return 0;
}

int sep_ecdsa_sign_p256(const uint8_t scalar[32], const uint8_t digest[32],
                        uint8_t out[SEP_DER_MAX], size_t *outlen)
{
    const sep_curve *c = &CURVE_P256;
    uint64_t d[NL], k[NL], z[NL];
    bn_set_bytes(d, scalar, 32);
    bn_set_bytes(z, digest, 32);
    bn_reduce(z, 256, c->n, z); /* z = bits2int(digest) mod n (excess 0) */
    if (rfc6979_k(scalar, digest, c->n, k))
        return -1;
    uint64_t x[NL], y[NL];
    if (jp_mul(c, k, c->gx, c->gy, x, y))
        return -1;
    uint64_t r[NL];
    bn_reduce(x, 384, c->n, r); /* r = x mod n */
    /* s = k^-1 * (z + r*d) mod n */
    uint64_t kinv[NL], t[NL], s[NL];
    bn_inverse(k, c->n, kinv);
    bn_mulmod(r, d, c->n, t);
    bn_addmod(z, t, c->n, t);
    bn_mulmod(kinv, t, c->n, s);
    /* DER: SEQUENCE { INTEGER r, INTEGER s } */
    uint8_t rb[32], sb[32];
    bn_get_bytes(r, rb, 32);
    bn_get_bytes(s, sb, 32);
    uint8_t body[140];
    size_t bl = 0, ol;
    if (sep_der_int(rb, 32, body + bl, &ol))
        return -1;
    bl += ol;
    if (sep_der_int(sb, 32, body + bl, &ol))
        return -1;
    bl += ol;
    if (bl >= 128)
        return -1; /* SEP_DER_MAX assumes the one-byte form */
    out[0] = 0x30;
    out[1] = (uint8_t)bl;
    memcpy(out + 2, body, bl);
    *outlen = bl + 2;
    return 0;
}

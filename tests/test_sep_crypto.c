/* devices/sep_crypto.c: the SEP's crypto, against vectors generated from the
   same Python reference that reproduced Stela's test vectors bit-for-bit
   (sep_vectors.py / gen_test_vectors.py), plus the official RFC 4231/6979 and
   FIPS 180-4 vectors. The Stela-facing ones (UID/GID framing, reference,
   identity, local-signing scalars and public points, the attestation and
   reference signatures) are what AppleKeyStore in the guest will see. */
#include "sep_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---- vectors (gen_test_vectors.py) ---- */
#define V_SHA256_ABC   "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
#define V_SHA256_EMPTY "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
#define V_SHA384_ABC   "cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed8086072ba1e7cc2358baeca134c825a7"
#define V_SHA384_EMPTY "38b060a751ac96384cd9327eb1b1e36a21fdb71114be07434c0cc7bf63f6e1da274edebfe76f65fbd51ad2f14898b95b"
#define V_SHA384_1M    "ca5f19365048f25575c940a3c32a60cef4b9c9f46588d364845df15d6d92ebb4b9abe7ea3d65a381f4079c06deac8c2d"
/* RFC 4231 cases 1-3 */
#define V_HMAC256_C1   "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"
#define V_HMAC256_C2   "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"
#define V_HMAC384_C1   "afd03944d84895626b0825f4ab46907f15f9dadbe4101ec682aa034c7cebc59cfaea9ea9076ede7f4af152e8b2fa9cb6"
#define V_HMAC384_C2   "af45d2e376484031617f78d2b58a6b1b9c7ef464f5a01b47e42ec3736322445e8e2240ca5e69e2c78b3239ecfab21649"
#define V_HMAC256_C3   "151b4523f011859b88ff7d0f98400cc7bdc2c1e1cc60f6b5b9ebc2d9577fbe33"
#define V_HMAC384_C3   "f429dae709745d0220e43584a865daf9c7e51861089266dd15d0206253eb7c11490a875706dfea72f7f075ee41c86e63"
/* Stela framing (keys.rs) with ROOT=[1;32], ECID=0x0102030405060708 (synthetic test value) */
#define V_UID_VECTOR   "eb7baa1d1c6c47bb65671b06bcc2b116bbc72ddc15e91d2e0ef7efa4256f9608"
#define V_GID_VECTOR   "e2130ff3d87affdbc9e6c59fe6fa9687857fe30cfbea56866053766c4cb3b15d"
#define V_SKROOT       "e40ab508492f70d6ca40007cedd04f9691376dea91872552c4161d7716ceea63"
/* The system key ring derived from those roots (sep_vectors.py, == Stela) */
#define V_REF_SCALAR   "84641805873d19004fe67ed956aff5ddfe2163da2a67baa0397dc7bb171f7a90"
#define V_REF_PUB      "0443658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b506286720afdd19c28248338e96fd849231ea20e76cd54b340cd337f74f318717a5"
#define V_IDS_SCALAR   "4dd88a60ec83ee3e2a120bfc966931c98c6a1c3104d98b8e2dbc5f92434a3f2c"
#define V_IDS_PUB      "04c5f1cca66ff986742be7e6ccf4996fde1a031bf7697cf7fe104b23a82f98c5c3d908693dbc7b4df331a1940e69526c8417327beab5ca48fd505e2337bcdff437"
#define V_LS_SCALAR    "190bba487a47ba98a70411a6157500e70e9548c24a8200a1dfcf4d8cf0a1e711a66a193772d9a8ff4dc9913017accd30"
#define V_LS_PUB       "042886611003fd332da1552cac3e4db86d06e10bab9275a88aad9b7f26dc402de597cc8fa2112b7f7d5bd5c7537fdf289b203ce2bc17ea5454d4b731f9acef80fa5da91d2e8a03f58954bc6ac641b687cec78949e4c57fdd44d70d9dd76902da24"
/* Signatures: identity attests the reference public point; reference signs a
   prehashed digest (Signer::try_sign semantics). */
#define V_ATTEST_SIG   "304502205ff13d828ab14cb042b991344df6d790cd6cc60c34dbc907c3532d2aca4c83bc022100bafe193733defcf5e31a7e5ae43b8dc4eb6b183180f5c8feaa7b54816cbf9ed2"
#define V_REFSIG_SIG   "30450220765354b9f354d90bf53e43852e32692d48cc720ea5a0df47cad04e69914fb32c022100d94ebf2cef1c54cc36c884b377fce08e3709ca472cd889cff992dde47c3625b9"
/* AppleKeyStore DER shapes (dictionary.rs / der.rs) */
#define V_TLV_SHORT    "0c016f"
#define V_TLV_32       "0420000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"
#define V_TLV_LONG     "3081c8000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f202122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f404142434445464748494a4b4c4d4e4f505152535455565758595a5b5c5d5e5f606162636465666768696a6b6c6d6e6f707172737475767778797a7b7c7d7e7f808182838485868788898a8b8c8d8e8f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7"
/* RFC 6979 A.2.5 (P-256, SHA-256, message "sample") */
#define V_RFC_KEY      "c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721"
#define V_RFC_DIGEST   "af2bdbe1aa9b6ec1e2ade1d694f41fc71a831d0268e9891562113d8a62add1bf"
#define V_RFC_PUB      "0460fed4ba255a9d31c961eb74c6356d68c049b8923b61fa6ce669622e60f29fb67903fe1008b8bc99a41ae9e95628bc64f2f1b20c2d7e9f5177a3c294d4462299"
#define V_RFC_R        "efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716"
#define V_RFC_S        "f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8"

static int hex2bin(const char *hex, uint8_t *out, size_t outmax)
{
    size_t n = strlen(hex);
    if (n % 2 || n / 2 > outmax)
        return -1;
    for (size_t i = 0; i < n / 2; i++) {
        int hi = (unsigned char)hex[2 * i], lo = (unsigned char)hex[2 * i + 1];
        if (hi > 'f' || lo > 'f')
            return -1;
        #define DIG(c) ((c) <= '9' ? (c) - '0' : ((c) | 32) - 'a' + 10)
        out[i] = (uint8_t)(DIG(hi) * 16 + DIG(lo));
        #undef DIG
    }
    return (int)n / 2;
}

static void check_bytes(const char *what, const uint8_t *got, const char *hex)
{
    size_t len = strlen(hex) / 2;
    uint8_t want[512];
    if (len > sizeof want || hex2bin(hex, want, len) != (int)len) {
        fprintf(stderr, "FAIL %s: bad vector hex\n", what);
        failures++;
        return;
    }
    if (memcmp(got, want, len) != 0) {
        fprintf(stderr, "FAIL %s:\n  got  ", what);
        for (size_t i = 0; i < len; i++) fprintf(stderr, "%02x", got[i]);
        fprintf(stderr, "\n  want ");
        for (size_t i = 0; i < len; i++) fprintf(stderr, "%02x", want[i]);
        fprintf(stderr, "\n");
        failures++;
    }
}

int main(void)
{
    uint8_t root1[32], seed2[32];
    memset(root1, 1, sizeof root1);
    memset(seed2, 2, sizeof seed2);

    /* ---- SHA-256 / SHA-384 (FIPS 180-4) ---- */
    {
        uint8_t out[48];
        sep_sha256((const uint8_t *)"abc", 3, out);
        check_bytes("sha256(abc)", out, V_SHA256_ABC);
        sep_sha256((const uint8_t *)"", 0, out);
        check_bytes("sha256(empty)", out, V_SHA256_EMPTY);
        sep_sha384((const uint8_t *)"abc", 3, out);
        check_bytes("sha384(abc)", out, V_SHA384_ABC);
        sep_sha384((const uint8_t *)"", 0, out);
        check_bytes("sha384(empty)", out, V_SHA384_EMPTY);
        uint8_t *big = malloc(1024 * 1024);
        CHECK(big != NULL);
        if (big) {
            memset(big, 'a', 1024 * 1024);
            sep_sha384(big, 1024 * 1024, out);
            check_bytes("sha384(1M a)", out, V_SHA384_1M);
            free(big);
        }
    }

    /* ---- HMAC (RFC 4231) ---- */
    {
        uint8_t out[48];
        uint8_t k1[20];
        memset(k1, 0x0b, sizeof k1);
        sep_hmac_sha256(k1, sizeof k1, (const uint8_t *)"Hi There", 8, out);
        check_bytes("hmac256 c1", out, V_HMAC256_C1);
        sep_hmac_sha256((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, out);
        check_bytes("hmac256 c2", out, V_HMAC256_C2);
        sep_hmac_sha384(k1, sizeof k1, (const uint8_t *)"Hi There", 8, out);
        check_bytes("hmac384 c1", out, V_HMAC384_C1);
        sep_hmac_sha384((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, out);
        check_bytes("hmac384 c2", out, V_HMAC384_C2);
        uint8_t k3[130], d3[50];
        memset(k3, 0xa5, sizeof k3);
        memset(d3, 0xdd, sizeof d3);
        sep_hmac_sha256(k3, sizeof k3, d3, sizeof d3, out);
        check_bytes("hmac256 c3 (long key)", out, V_HMAC256_C3);
        sep_hmac_sha384(k3, sizeof k3, d3, sizeof d3, out);
        check_bytes("hmac384 c3 (long key)", out, V_HMAC384_C3);
    }

    /* ---- UID/GID framing (keys.rs) ---- */
    {
        uint8_t out[32];
        const uint8_t ctx[] = "keybag/class-c";
        const uint64_t ecid = 0x0102030405060708ULL;
        CHECK(sep_uid_derive(root1, SEP_DOMAIN_UID, sizeof(SEP_DOMAIN_UID) - 1,
                             ecid, ctx, sizeof(ctx) - 1, out) == 0);
        check_bytes("uid vector", out, V_UID_VECTOR);
        CHECK(sep_uid_derive(root1, SEP_DOMAIN_GID, sizeof(SEP_DOMAIN_GID) - 1,
                             ecid, ctx, sizeof(ctx) - 1, out) == 0);
        check_bytes("gid vector", out, V_GID_VECTOR);
        const uint8_t skctx[] = "keystore/system-key-root/v1";
        CHECK(sep_uid_derive(root1, SEP_DOMAIN_UID, sizeof(SEP_DOMAIN_UID) - 1,
                             ecid, skctx, sizeof(skctx) - 1, out) == 0);
        check_bytes("skroot", out, V_SKROOT);
    }

    /* ---- the system key ring ---- */
    {
        uint8_t ref[32], ids[32], ls[48], pub[97];
        CHECK(sep_ref_scalar(root1, 5, 1, seed2, ref) == 0);
        check_bytes("ref scalar", ref, V_REF_SCALAR);
        CHECK(sep_p256_public(ref, pub) == 0);
        check_bytes("ref public", pub, V_REF_PUB);
        CHECK(sep_identity_scalar(root1, ids) == 0);
        check_bytes("identity scalar", ids, V_IDS_SCALAR);
        CHECK(sep_p256_public(ids, pub) == 0);
        check_bytes("identity public", pub, V_IDS_PUB);
        CHECK(sep_local_scalar(root1, ls) == 0);
        check_bytes("local scalar", ls, V_LS_SCALAR);
        CHECK(sep_p384_public(ls, pub) == 0);
        check_bytes("local public", pub, V_LS_PUB);
    }

    /* ---- signatures ---- */
    {
        uint8_t ref[32], ids[32], pub[65], digest[32], sig[SEP_DER_MAX];
        size_t siglen;
        CHECK(sep_ref_scalar(root1, 5, 1, seed2, ref) == 0);
        CHECK(sep_identity_scalar(root1, ids) == 0);
        /* attestation: identity signs SHA-256 of the 65-byte public point */
        CHECK(sep_p256_public(ref, pub) == 0);
        sep_sha256(pub, 65, digest);
        CHECK(sep_ecdsa_sign_p256(ids, digest, sig, &siglen) == 0);
        check_bytes("attest sig", sig, V_ATTEST_SIG);
        /* SignReference: reference signs a prehashed 32-byte digest directly */
        sep_sha256((const uint8_t *)"original CSR input", 18, digest);
        CHECK(sep_ecdsa_sign_p256(ref, digest, sig, &siglen) == 0);
        check_bytes("ref sig", sig, V_REFSIG_SIG);
        /* RFC 6979 A.2.5: official vector. R and S both have the high bit set
           (R starts 0xef, S starts 0xf7), so DER INTEGER prepends 0x00:
           30 46 02 21 00 R 02 21 00 S = 72 bytes total. */
        {
            uint8_t rfc_key[32], rfc_pub[65], rfc_digest[32], want[72];
            size_t wl = 0;
            hex2bin(V_RFC_KEY, rfc_key, sizeof rfc_key);
            hex2bin(V_RFC_DIGEST, rfc_digest, sizeof rfc_digest);
            CHECK(sep_p256_public(rfc_key, rfc_pub) == 0);
            check_bytes("rfc public", rfc_pub, V_RFC_PUB);
            CHECK(sep_ecdsa_sign_p256(rfc_key, rfc_digest, sig, &siglen) == 0);
            want[wl++] = 0x30;
            want[wl++] = 0x46;
            want[wl++] = 0x02;
            want[wl++] = 0x21;
            want[wl++] = 0x00;
            hex2bin(V_RFC_R, want + wl, 32);
            wl += 32;
            want[wl++] = 0x02;
            want[wl++] = 0x21;
            want[wl++] = 0x00;
            hex2bin(V_RFC_S, want + wl, 32);
            wl += 32;
            CHECK(siglen == wl);
            CHECK(memcmp(sig, want, wl) == 0);
        }
    }

    /* ---- DER helpers ---- */
    {
        uint8_t out[512], seq32[32], big[200];
        size_t olen;
        CHECK(sep_der_tlv(0x0c, (const uint8_t *)"\x6f", 1, out, &olen) == 0);
        check_bytes("tlv short", out, V_TLV_SHORT);
        for (int i = 0; i < 32; i++) seq32[i] = (uint8_t)i;
        CHECK(sep_der_tlv(0x04, seq32, 32, out, &olen) == 0);
        check_bytes("tlv 32", out, V_TLV_32);
        for (int i = 0; i < 200; i++) big[i] = (uint8_t)i;
        CHECK(sep_der_tlv(0x30, big, 200, out, &olen) == 0);
        check_bytes("tlv long", out, V_TLV_LONG);
        /* der_int: strips leading zeros, adds 0x00 when the high bit is set */
        {
            uint8_t v[2] = {0x00, 0x80}, want2[4] = {0x02, 0x02, 0x00, 0x80};
            size_t ol;
            uint8_t got[8];
            CHECK(sep_der_int(v, sizeof v, got, &ol) == 0);
            CHECK(ol == sizeof want2 && memcmp(got, want2, ol) == 0);
        }
    }

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("all pass\n");
    return 0;
}

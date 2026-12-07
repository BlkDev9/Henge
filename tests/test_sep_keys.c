/* devices/sep_keys.c: the SEP's system keys and AKS command 0x22
   (PERFORM_OPERATION), against Stela's golden bytes. The queries are the
   exact dictionaries Stela's own tests send (system_key.rs tests.rs), the
   create replies are the gen_create_golden.py output over the verified
   root/seed, and the attestation/reference signatures are the same vectors
   test_sep_crypto.c checks at the primitive level. Everything a rejection
   test sends is well-formed DER up to the point Stela would refuse it. */
#include "sep_keys.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sep_crypto.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* ---- goldens ---- */
/* Henge's provisioning policy over ECID 0x0102030405060708, a synthetic test
   value (gen_roots_golden.py). */
#define V_PROVISION     "b2546dd0b166b027f6aab33d1b6db400d398ac72e94c196afec467333c88bc03"
/* The system key ring over root=[1]*32 (sep_vectors.py, == Stela). */
#define V_IDS_SCALAR    "4dd88a60ec83ee3e2a120bfc966931c98c6a1c3104d98b8e2dbc5f92434a3f2c"
#define V_IDS_PUB       "04c5f1cca66ff986742be7e6ccf4996fde1a031bf7697cf7fe104b23a82f98c5c3d908693dbc7b4df331a1940e69526c8417327beab5ca48fd505e2337bcdff437"
#define V_LS_PUB        "042886611003fd332da1552cac3e4db86d06e10bab9275a88aad9b7f26dc402de597cc8fa2112b7f7d5bd5c7537fdf289b203ce2bc17ea5454d4b731f9acef80fa5da91d2e8a03f58954bc6ac641b687cec78949e4c57fdd44d70d9dd76902da24"
#define V_ATTEST_SIG    "304502205ff13d828ab14cb042b991344df6d790cd6cc60c34dbc907c3532d2aca4c83bc022100bafe193733defcf5e31a7e5ae43b8dc4eb6b183180f5c8feaa7b54816cbf9ed2"
#define V_REFSIG_SIG    "30450220765354b9f354d90bf53e43852e32692d48cc720ea5a0df47cad04e69914fb32c022100d94ebf2cef1c54cc36c884b377fce08e3709ca472cd889cff992dde47c3625b9"
/* The sign reply is the DER wrapped in an OCTET STRING (tagged(4, ...));
   the DER is 71 bytes (30 45 ...), so the header is 04 47. */
#define V_REFSIG_TAGGED "0447" V_REFSIG_SIG
/* The create replies over root=[1]*32, seed=[2]*32 (gen_create_golden*.py). */
#define V_CREATE5_RESULT "3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010530270c036d616304204b27f27afc4b38fd57f778af6a91514c3e7d0eaeaa024ba5227e8778c5ee19ce30270c03707562042043658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b50630080c03726b6f02010130280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c0176020101"
#define V_CREATE4_RESULT "3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010430270c036d6163042074fc2e87636a93779a1ca73e73a7efb22081b3e227ed9cd1d4b2c72a875b5a4d30270c037075620420aefdeb364537c6fcb4b549ce1d0405f7950c7c3769afef0983eba83b15da1a4430080c03726b6f02010030280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c0176020101"

/* ---- queries (gen_sep_keys_goldens.py) ---- */
#define Q_CREATE5       "312530070c02626302010d30070c026b7402010530070c016f0c026f6330080c03726b6f020101"
#define Q_CREATE4       "311b30070c02626302010d30070c026b7402010430070c016f0c026f63"
#define Q_IDS           "3120300a0c016f0c056f736b677030080c03736b6702010130080c03736b74020101"
#define Q_LS            "3120300a0c016f0c056f736b677030080c03736b6702010230080c03736b74020107"
#define Q_ATTEST        "3181c830080c016f0c036f73613081b10c02726b3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010530270c036d616304204b27f27afc4b38fd57f778af6a91514c3e7d0eaeaa024ba5227e8778c5ee19ce30270c03707562042043658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b50630080c03726b6f02010130280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c017602010130080c03726b6f020101"
#define Q_SIGN          "3181e630250c016404202851bd6947c0bae600247874c3f23d04745c748244dd6c3cd34ce740aca9de4b30090c016f0c046f73676e3081b10c02726b3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010530270c036d616304204b27f27afc4b38fd57f778af6a91514c3e7d0eaeaa024ba5227e8778c5ee19ce30270c03707562042043658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b50630080c03726b6f02010130280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c0176020101"
/* The rejections: each is well-formed DER up to the point Stela refuses it. */
#define Q_BAD_OP        "3120300a0c016f0c056f736b677a30080c03736b6702010130080c03736b74020101"
#define Q_NO_OP         "311430080c03736b6702010130080c03736b74020101"
#define Q_UNSORTED      "3120300a0c016f0c056f736b677030080c03736b7402010130080c03736b67020101"
#define Q_DUP           "3120300a0c016f0c056f736b677030080c03736b6702010130080c03736b67020101"
#define Q_CREATE_SKT    "312f30070c02626302010d30070c026b7402010530070c016f0c026f6330080c03726b6f02010130080c03736b74020101"
#define Q_CREATE_NOBC   "311c30070c026b7402010530070c016f0c026f6330080c03726b6f020101"
#define Q_CREATE_BC14   "312530070c02626302010e30070c026b7402010530070c016f0c026f6330080c03726b6f020101"
#define Q_CREATE_KT6    "312530070c02626302010d30070c026b7402010630070c016f0c026f6330080c03726b6f020101"
#define Q_CREATE_RKO2   "312530070c02626302010d30070c026b7402010530070c016f0c026f6330080c03726b6f020102"
#define Q_SIGN_NORK     "313230250c016404202851bd6947c0bae600247874c3f23d04745c748244dd6c3cd34ce740aca9de4b30090c016f0c046f73676e"
#define Q_SIGN_NOD      "3181bf30090c016f0c046f73676e3081b10c02726b3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010530270c036d616304204b27f27afc4b38fd57f778af6a91514c3e7d0eaeaa024ba5227e8778c5ee19ce30270c03707562042043658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b50630080c03726b6f02010130280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c0176020101"
#define Q_SIGN_BAD_D    "3181e530240c0164041f2851bd6947c0bae600247874c3f23d04745c748244dd6c3cd34ce740aca9de30090c016f0c046f73676e3081b10c02726b3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010530270c036d616304204b27f27afc4b38fd57f778af6a91514c3e7d0eaeaa024ba5227e8778c5ee19ce30270c03707562042043658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b50630080c03726b6f02010130280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c0176020101"
#define Q_ATTEST_D      "3181ef30250c016404202851bd6947c0bae600247874c3f23d04745c748244dd6c3cd34ce740aca9de4b30080c016f0c036f73613081b10c02726b3181aa3081a70c02726b3181a030070c02626302010d30070c026b7402010530270c036d616304204b27f27afc4b38fd57f778af6a91514c3e7d0eaeaa024ba5227e8778c5ee19ce30270c03707562042043658ba6913576edf77f94f53448373f63763627e7c922a2b7b672dfd8f7b50630080c03726b6f02010130280c0473616c740420020202020202020202020202020202020202020202020202020202020202020230060c017602010130080c03726b6f020101"
#define Q_ATTEST_NORK   "311430080c016f0c036f736130080c03726b6f020101"
#define Q_PUB_BADPAIR   "3120300a0c016f0c056f736b677030080c03736b6702010230080c03736b74020101"
#define Q_PUB_NOSKG     "3116300a0c016f0c056f736b677030080c03736b74020101"
#define Q_UNKNOWN       "3129300a0c016f0c056f736b677030080c03736b6702010130080c03736b7402010130070c027878020101"
#define Q_EMPTY         "3100"

static int hex2bin(const char *hex, uint8_t *out, size_t outmax)
{
    size_t n = strlen(hex);
    if (n % 2 || n / 2 > outmax)
        return -1;
    for (size_t i = 0; i < n / 2; i++) {
        int hi = (unsigned char)hex[2 * i], lo = (unsigned char)hex[2 * i + 1];
        if ((hi > 'f' && hi < 'A') || (lo > 'f' && lo < 'A'))
            return -1;
        #define DIG(c) ((c) <= '9' ? (c) - '0' : (((c) | 32) - 'a' + 10))
        out[i] = (uint8_t)(DIG(hi) * 16 + DIG(lo));
        #undef DIG
    }
    return (int)n / 2;
}

static void check_bytes(const char *what, const uint8_t *got, size_t gotn, const char *hex)
{
    size_t len = strlen(hex) / 2;
    uint8_t want[512];
    if (len > sizeof want || hex2bin(hex, want, len) != (int)len) {
        fprintf(stderr, "FAIL %s: bad vector hex\n", what);
        failures++;
        return;
    }
    if (gotn != len || memcmp(got, want, len) != 0) {
        fprintf(stderr, "FAIL %s (%zu bytes, want %zu):\n  got  ", what, gotn, len);
        for (size_t i = 0; i < gotn; i++) fprintf(stderr, "%02x", got[i]);
        fprintf(stderr, "\n  want ");
        for (size_t i = 0; i < len; i++) fprintf(stderr, "%02x", want[i]);
        fprintf(stderr, "\n");
        failures++;
    }
}

/* Runs one operation over a hex query; `seed` is the create entropy. */
static int op(const char *what, uint32_t variant, uint32_t transport, const uint8_t root[32],
              const char *qhex, const uint8_t seed[32], SepKeysCache *cache, uint8_t *out,
              size_t outcap, size_t *outn)
{
    uint8_t q[512];
    int qn = hex2bin(qhex, q, sizeof q);
    if (qn < 0) {
        fprintf(stderr, "FAIL %s: bad query hex\n", what);
        failures++;
        return -1;
    }
    return sep_keys_operation(variant, transport, root, q, (size_t)qn, seed, cache, out, outcap, outn);
}

static void expect_ok(const char *what, uint32_t variant, uint32_t transport, const uint8_t root[32],
                      const char *qhex, const uint8_t seed[32], SepKeysCache *cache, uint8_t *out,
                      size_t outcap, size_t *outn)
{
    if (op(what, variant, transport, root, qhex, seed, cache, out, outcap, outn) != 0) {
        fprintf(stderr, "FAIL %s: expected success\n", what);
        failures++;
    }
}

static void expect_refuse_cap(const char *what, uint32_t variant, uint32_t transport,
                              const uint8_t root[32], const char *qhex, const uint8_t seed[32],
                              size_t outcap)
{
    SepKeysCache cache;
    uint8_t out[SEP_KEYS_RESULT_MAX];
    size_t on;
    memset(&cache, 0, sizeof cache);
    if (op(what, variant, transport, root, qhex, seed, &cache, out, outcap, &on) == 0) {
        fprintf(stderr, "FAIL %s: expected refusal\n", what);
        failures++;
    }
}

static void expect_refuse(const char *what, uint32_t variant, uint32_t transport, const uint8_t root[32],
                          const char *qhex, const uint8_t seed[32])
{
    expect_refuse_cap(what, variant, transport, root, qhex, seed, SEP_KEYS_RESULT_MAX);
}

int main(void)
{
    uint8_t root1[32], root3[32], seed2[32];
    memset(root1, 1, sizeof root1);
    memset(root3, 3, sizeof root3);
    memset(seed2, 2, sizeof seed2);

    /* ---- the provisioning policy (Henge over Stela's framing) ---- */
    {
        uint8_t skroot[32];
        CHECK(sep_keys_provision(0x0102030405060708ULL, skroot) == 0);
        check_bytes("henge skroot", skroot, sizeof skroot, V_PROVISION);
        CHECK(sep_keys_provision(0, skroot) == -1); /* an ECID of zero is unprovisionable */
    }

    /* ---- create reference (the golden replies) ---- */
    {
        SepKeysCache cache;
        uint8_t out[SEP_KEYS_RESULT_MAX];
        size_t on;
        memset(&cache, 0, sizeof cache);
        expect_ok("create kind 5", 0, 0, root1, Q_CREATE5, seed2, &cache, out, sizeof out, &on);
        check_bytes("create5 result", out, on, V_CREATE5_RESULT);
        expect_ok("create kind 4", 0, 0, root1, Q_CREATE4, seed2, &cache, out, sizeof out, &on);
        check_bytes("create4 result", out, on, V_CREATE4_RESULT);
        /* A create under transport 2 is refused (only 0 creates). */
        expect_refuse("create transport 2", 0, 2, root1, Q_CREATE5, seed2);
        /* The reply must not overflow a small result buffer (needs 177). */
        expect_refuse_cap("create small outcap", 0, 0, root1, Q_CREATE5, seed2, 100);
    }

    /* ---- the public system keys ---- */
    {
        SepKeysCache cache;
        uint8_t out[SEP_KEYS_RESULT_MAX];
        size_t on;
        memset(&cache, 0, sizeof cache);
        expect_ok("identity", 0, 0, root1, Q_IDS, seed2, &cache, out, sizeof out, &on);
        check_bytes("identity public", out, on, V_IDS_PUB);
        CHECK(cache.identity_cached == 1);
        check_bytes("identity scalar", cache.identity_scalar, sizeof cache.identity_scalar, V_IDS_SCALAR);
        /* The public query ignores the transport word (Stela checks it only
           for the reference operations). */
        expect_ok("identity transport 2", 0, 2, root1, Q_IDS, seed2, &cache, out, sizeof out, &on);
        check_bytes("identity public again", out, on, V_IDS_PUB);
        expect_ok("local signing", 0, 0, root1, Q_LS, seed2, &cache, out, sizeof out, &on);
        check_bytes("local signing public", out, on, V_LS_PUB);
        CHECK(cache.local_signing_cached == 1);
        /* A 64-byte result buffer cannot hold the 65-byte identity point. */
        expect_refuse_cap("identity small outcap", 0, 0, root1, Q_IDS, seed2, 64);
    }

    /* ---- attestation and signing over the created reference ---- */
    {
        SepKeysCache cache;
        uint8_t out[SEP_KEYS_RESULT_MAX];
        size_t on;
        memset(&cache, 0, sizeof cache);
        expect_ok("attest", 0, 0, root1, Q_ATTEST, seed2, &cache, out, sizeof out, &on);
        check_bytes("attest sig", out, on, V_ATTEST_SIG);
        expect_ok("sign", 0, 0, root1, Q_SIGN, seed2, &cache, out, sizeof out, &on);
        check_bytes("sign reply", out, on, V_REFSIG_TAGGED);
    }

    /* ---- the rejections (each well-formed up to its refusal point) ---- */
    expect_refuse("unknown operation", 0, 0, root1, Q_BAD_OP, seed2);
    expect_refuse("no operation", 0, 0, root1, Q_NO_OP, seed2);
    expect_refuse("unsorted keys", 0, 0, root1, Q_UNSORTED, seed2);
    expect_refuse("duplicated key", 0, 0, root1, Q_DUP, seed2);
    expect_refuse("create with skt", 0, 0, root1, Q_CREATE_SKT, seed2);
    expect_refuse("create without bc", 0, 0, root1, Q_CREATE_NOBC, seed2);
    expect_refuse("create bc 14", 0, 0, root1, Q_CREATE_BC14, seed2);
    expect_refuse("create kt 6", 0, 0, root1, Q_CREATE_KT6, seed2);
    expect_refuse("create rko 2", 0, 0, root1, Q_CREATE_RKO2, seed2);
    expect_refuse("sign without rk", 0, 0, root1, Q_SIGN_NORK, seed2);
    expect_refuse("sign without d", 0, 0, root1, Q_SIGN_NOD, seed2);
    expect_refuse("sign 31-byte d", 0, 0, root1, Q_SIGN_BAD_D, seed2);
    expect_refuse("attest with d", 0, 0, root1, Q_ATTEST_D, seed2);
    expect_refuse("attest without rk", 0, 0, root1, Q_ATTEST_NORK, seed2);
    expect_refuse("public bad pair", 0, 0, root1, Q_PUB_BADPAIR, seed2);
    expect_refuse("public without skg", 0, 0, root1, Q_PUB_NOSKG, seed2);
    expect_refuse("unknown parameter", 0, 0, root1, Q_UNKNOWN, seed2);
    expect_refuse("empty dictionary", 0, 0, root1, Q_EMPTY, seed2);
    /* The variant word must be 0. */
    expect_refuse("variant 1", 1, 0, root1, Q_IDS, seed2);
    /* A descriptor sealed under another root fails its MAC. */
    expect_refuse("sign wrong root", 0, 0, root3, Q_SIGN, seed2);
    /* Trailing bytes after the SET, and a truncated SET. */
    {
        char trailing[strlen(Q_IDS) + 3];
        strcpy(trailing, Q_IDS);
        strcat(trailing, "00");
        expect_refuse("trailing byte", 0, 0, root1, trailing, seed2);
        char truncated[strlen(Q_IDS) + 1];
        strcpy(truncated, Q_IDS);
        truncated[strlen(Q_IDS) - 2] = 0; /* drop the last byte */
        expect_refuse("truncated set", 0, 0, root1, truncated, seed2);
    }

    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("all pass\n");
    return 0;
}

/* devices/sep_keybag.c: the SEP's user keybags against Stela's golden bytes
   (gen_keybag_golden.py, an independent Python model whose KEK comes from
   hashlib.pbkdf2_hmac). The entropy is a deterministic counter, the machine
   root Henge's provisioned root over the synthetic ECID 0x0102030405060708.
   Everything here runs natively: no machine, no engine. */
#include "sep_keybag.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sep_keybag_goldens.h"

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* The provisioned system-key root over the synthetic ECID (test_sep_keys.c
   checks sep_keys_provision itself; here it is the keybags' input). */
#define V_SKROOT "b2546dd0b166b027f6aab33d1b6db400d398ac72e94c196afec467333c88bc03"

/* ---- golden comparison ---- */

static size_t unhex(const char *s, uint8_t *out, size_t cap)
{
    size_t n = 0;
    int hi = -1;
    for (; *s; s++) {
        int v;
        if (*s >= '0' && *s <= '9') v = *s - '0';
        else if (*s >= 'a' && *s <= 'f') v = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') v = *s - 'A' + 10;
        else continue;
        if (hi < 0) hi = v;
        else {
            if (n >= cap) return (size_t)-1;
            out[n++] = (uint8_t)((hi << 4) | v);
            hi = -1;
        }
    }
    return hi < 0 ? n : (size_t)-1;
}

static void check_bytes(const char *what, const uint8_t *got, size_t gotn, const char *hex)
{
    uint8_t want[512];
    size_t wnn = unhex(hex, want, sizeof want);
    if (wnn == (size_t)-1 || wnn != gotn || memcmp(got, want, wnn) != 0) {
        fprintf(stderr, "FAIL %s: %zu bytes, expected %zu\n", what, gotn,
                wnn == (size_t)-1 ? (size_t)-2 : wnn);
        failures++;
    }
}

/* ---- the deterministic entropy ---- */

typedef struct {
    uint8_t c;
} FillCtx;

static void fill_det(void *ctx, uint8_t *buf, size_t n)
{
    FillCtx *f = ctx;
    for (size_t i = 0; i < n; i++) {
        buf[i] = f->c++;
    }
}

/* ---- request building (the kernel's wire forms) ---- */

typedef struct {
    uint8_t b[512];
    size_t n;
} Req;

static void rq_u32(Req *r, uint32_t v)
{
    r->b[r->n++] = (uint8_t)v;
    r->b[r->n++] = (uint8_t)(v >> 8);
    r->b[r->n++] = (uint8_t)(v >> 16);
    r->b[r->n++] = (uint8_t)(v >> 24);
}

static void rq_u64(Req *r, uint64_t v)
{
    rq_u32(r, (uint32_t)v);
    rq_u32(r, (uint32_t)(v >> 32));
}

static void rq_blob(Req *r, const uint8_t *bytes, size_t n)
{
    rq_u32(r, (uint32_t)n);
    for (size_t i = 0; i < n; i++) {
        r->b[r->n++] = bytes[i];
    }
    while (r->n % 4 != 0) {
        r->b[r->n++] = 0;
    }
}

static void rq_init(Req *r)
{
    r->n = 0;
    rq_u64(r, 0x0102030405060708ULL); /* the session UID, as the kernel sends it */
}

static void rq_str(Req *r, const char *s)
{
    rq_blob(r, (const uint8_t *)s, strlen(s));
}

/* ---- the ACM link ---- */

typedef struct {
    uint8_t context[16]; /* the context the secret names: holds the passphrase */
    uint8_t grant[16];   /* the context the ACM blob names: gains PasscodeValidated */
    const uint8_t *pass;
    size_t passn;
} LkCtx;

/* Stela checks exists() against the ACM (grant) context, and passphrase()
   against the context the secret names. */
static int lk_exists(void *c, const uint8_t context[16])
{
    return memcmp(context, ((LkCtx *)c)->grant, 16) == 0;
}

static int lk_passphrase(void *c, const uint8_t context[16], uint8_t *out, size_t cap,
                         size_t *outn)
{
    LkCtx *l = c;
    if (memcmp(context, l->context, 16) != 0 || l->passn > cap) {
        return -1;
    }
    memcpy(out, l->pass, l->passn);
    *outn = l->passn;
    return 0;
}

static int lk_exists_no(void *c, const uint8_t context[16])
{
    (void)c;
    (void)context;
    return 0;
}

static int lk_pass_no(void *c, const uint8_t context[16], uint8_t *out, size_t cap, size_t *outn)
{
    (void)c;
    (void)context;
    (void)out;
    (void)cap;
    (void)outn;
    return -1;
}

static const SepKbLink LINK_NONE = {lk_exists_no, lk_pass_no, NULL};

/* ---- driving ---- */

static SepKbStatus do_req(SepKeybags *kb, uint8_t command, uint32_t variant, const Req *rq,
                          const SepKbLink *link, SepKbPending *pending, SepKbOutcome *out)
{
    return sep_keybags_request(kb, command, variant, rq->b, rq->n, link, pending, out);
}

/* Run a pending derivation to its end. Returns 1 (done: out holds the reply
   or the refusal) or -1 (refused). A derivation that has not finished within
   a generous step budget means a corrupted pending: stop instead of spinning. */
static int run(SepKeybags *kb, SepKbPending *pending, SepKbOutcome *out, long *steps)
{
    int r;
    long n = 0;
    while ((r = sep_keybags_step(kb, pending, out)) == 0) {
        if (++n > 10000) {
            fprintf(stderr, "HANG: derivation unfinished after 10000 steps "
                    "(left=%u, then=%d)\n", pending->derivation.left, pending->then);
            abort();
        }
        if (steps) {
            (*steps)++;
        }
    }
    return r;
}

/* A store over the provisioned root with the deterministic entropy. */
static void store_init(SepKeybags *kb, FillCtx *fc, uint32_t iterations)
{
    uint8_t skroot[32];
    CHECK(unhex(V_SKROOT, skroot, sizeof skroot) == sizeof skroot);
    CHECK(sep_keybags_init(kb, skroot, iterations, fill_det, fc) == 0);
}

static void expect_u32_u64(const SepKbOutcome *out, uint32_t a, uint64_t b)
{
    CHECK(out->fields_len == 12);
    uint32_t va = out->fields[0] | out->fields[1] << 8 | out->fields[2] << 16 |
                  out->fields[3] << 24;
    uint64_t vb = 0;
    for (int i = 0; i < 8; i++) {
        vb |= (uint64_t)out->fields[4 + i] << (8 * i);
    }
    CHECK(va == a);
    CHECK(vb == b);
}

/* ---- the tests ---- */

static void test_seal_open(void)
{
    uint8_t wrap[32], key[32], aad[56], sealed[SEP_KB_SEALED_BYTES], out[32];
    CHECK(unhex(V_SEAL_WRAPPING, wrap, sizeof wrap) == sizeof wrap);
    CHECK(unhex(V_SEAL_KEY, key, sizeof key) == sizeof key);
    CHECK(unhex(V_SEAL_AAD, aad, sizeof aad) == sizeof aad);
    sep_kb_seal(wrap, (const uint8_t *)SEP_KB_DOMAIN_DEVICE,
                sizeof(SEP_KB_DOMAIN_DEVICE) - 1, aad, sizeof aad, key, sealed);
    check_bytes("seal", sealed, sizeof sealed, V_SEAL_OUT);
    CHECK(sep_kb_open(wrap, (const uint8_t *)SEP_KB_DOMAIN_DEVICE,
                      sizeof(SEP_KB_DOMAIN_DEVICE) - 1, aad, sizeof aad, sealed, out) == 0);
    CHECK(memcmp(out, key, 32) == 0);
    sealed[20] ^= 1; /* one encrypted byte off: the tag no longer matches */
    CHECK(sep_kb_open(wrap, (const uint8_t *)SEP_KB_DOMAIN_DEVICE,
                      sizeof(SEP_KB_DOMAIN_DEVICE) - 1, aad, sizeof aad, sealed, out) == -1);
    sealed[5] ^= 1; /* one tag byte off */
    CHECK(sep_kb_open(wrap, (const uint8_t *)SEP_KB_DOMAIN_DEVICE,
                      sizeof(SEP_KB_DOMAIN_DEVICE) - 1, aad, sizeof aad, sealed, out) == -1);
}

static void test_create_and_change(void)
{
    SepKeybags kb;
    FillCtx fc = {0};
    SepKbPending pending;
    SepKbOutcome out;
    Req rq;
    store_init(&kb, &fc, 2048);

    /* Create with a passcode: the KEK derivation runs over the next steps. */
    rq_init(&rq);
    rq_u32(&rq, 0);                  /* kind: the device bag */
    rq_u32(&rq, 0xffffffffu);        /* parent: none */
    rq_str(&rq, "test-pass");        /* passcode */
    rq_blob(&rq, NULL, 0);           /* ACM */
    rq_blob(&rq, NULL, 0);           /* extension */
    rq_blob(&rq, NULL, 0);           /* descriptor */
    rq_u64(&rq, 0);                  /* flags */
    CHECK(do_req(&kb, 1, 4, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.derived == 1);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.status == SEP_KB_OK);
    CHECK(out.fields_len == 8);
    CHECK(out.fields[0] == 16 && out.fields[4] == 0); /* handle 16, empty descriptor */

    /* Copy: the saved blob, byte for byte Stela's. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 188);
    CHECK(out.fields[0] == 184); /* the blob length */
    check_bytes("create blob", out.fields + 4, 184, V_CREATE_BLOB);

    /* The UUID. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    CHECK(do_req(&kb, 6, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 20);
    check_bytes("uuid reply", out.fields + 4, 16, V_CREATE_UUID);

    /* Query, lock, query: the state flags and the notify bit. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0xffffffffu); /* QUERY */
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 4, 0); /* unlocked, been unlocked */

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 1); /* LOCK */
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 5, 4); /* locked, notify */

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 5, 0);

    /* Unlock with the wrong passcode: status 0xf8 after the derivation. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0); /* UNLOCK */
    rq_str(&rq, "wrong-pass");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.derived == 1);
    CHECK(run(&kb, &pending, &out, NULL) == -1);
    CHECK(out.status == SEP_KB_BAD_PASSCODE);

    /* Unlock with the right one. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0);
    rq_str(&rq, "test-pass");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.status == SEP_KB_OK);
    expect_u32_u64(&out, 4, 4); /* unlocked, notify */

    /* Verify: the secret checks, the lock state does not change, no grant. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_str(&rq, "test-pass");
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0x200);
    CHECK(do_req(&kb, 0x21, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.status == SEP_KB_OK);
    CHECK(out.fields_len == 8);
    uint8_t zeros[8] = {0};
    CHECK(memcmp(out.fields, zeros, 8) == 0);
    uint8_t grant[16];
    CHECK(sep_keybags_take_grant(&kb, grant) == 0);

    /* Verify through an ACM context: the secret names it, the blob gains
       PasscodeValidated. */
    LkCtx lk = {.pass = (const uint8_t *)"test-pass", .passn = 9};
    memset(lk.context, 0xBB, 16);
    memset(lk.grant, 0xAA, 16);
    SepKbLink link = {lk_exists, lk_passphrase, &lk};
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, lk.context, 16); /* the secret: the context handle */
    uint8_t acm[16];
    memset(acm, 0xaa, 16);
    rq_blob(&rq, acm, 16);
    rq_u64(&rq, 0x300);
    CHECK(do_req(&kb, 0x21, 1, &rq, &link, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.status == SEP_KB_OK);
    CHECK(sep_keybags_take_grant(&kb, grant) == 1);
    uint8_t want_grant[16];
    memset(want_grant, 0xaa, 16);
    CHECK(memcmp(grant, want_grant, 16) == 0);
    CHECK(sep_keybags_take_grant(&kb, grant) == 0); /* taken once */

    /* Verify naming a context that does not exist: refused. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, lk.context, 16);
    uint8_t other[16] = {1};
    rq_blob(&rq, other, 16);
    rq_u64(&rq, 0x300);
    CHECK(do_req(&kb, 0x21, 1, &rq, &link, &pending, &out) == SEP_KB_REFUSE);

    /* Change the secret: two derivations, then the re-sealed blob. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_str(&rq, "test-pass"); /* old */
    rq_str(&rq, "new-pass");  /* new */
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u32(&rq, 0xff);        /* aks_change_secret's byte */
    rq_u32(&rq, 0);           /* generation option */
    rq_u32(&rq, 0);           /* flags */
    CHECK(do_req(&kb, 7, 3, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.derived == 1);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.status == SEP_KB_OK);
    CHECK(out.fields_len == 8);
    CHECK(out.fields[0] == 1); /* the new generation */
    CHECK(out.fields[4] == 0); /* the empty descriptor blob */

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    check_bytes("change blob", out.fields + 4, 184, V_CHANGE_BLOB);

    /* The old secret no longer opens it; the new one does, and the bag was
       already unlocked, so no notify. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0);
    rq_str(&rq, "test-pass");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == -1);
    CHECK(out.status == SEP_KB_BAD_PASSCODE);

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0);
    rq_str(&rq, "new-pass");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    expect_u32_u64(&out, 4, 0);

    /* Bind to a session's special handle (-uid), as applekeystored does. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, (uint32_t)(int32_t)-505); /* special */
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 0x0d, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 0);
    uint32_t state;
    CHECK(sep_keybags_state(&kb, -505, &state) == 0);
    CHECK(state == 1); /* the bound instance answers locked, as if just loaded */

    rq_init(&rq);
    rq_u32(&rq, (uint32_t)(int32_t)-505);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 1, 0);

    /* Binding the same bag again changes nothing. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, (uint32_t)(int32_t)-505);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 0x0d, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 0);

    /* Handles outside the session's range refuse. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, (uint32_t)(int32_t)-1);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 0x0d, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Unload: the handle is gone, the bound instance stays. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    CHECK(do_req(&kb, 5, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 0);
    CHECK(sep_keybags_state(&kb, 16, &state) == -1);
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);
    CHECK(sep_keybags_state(&kb, -505, &state) == 0);

    sep_keybags_pending_free(&pending);
}

static void test_no_passcode(void)
{
    SepKeybags kb;
    FillCtx fc = {0};
    SepKbPending pending;
    SepKbOutcome out;
    Req rq;
    store_init(&kb, &fc, 2048);

    /* Create without a passcode: sealed under the bag key, answered at once. */
    rq_init(&rq);
    rq_u32(&rq, 0);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 1, 4, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.derived == 0);
    CHECK(out.fields_len == 8);
    CHECK(out.fields[0] == 16);

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    check_bytes("no-passcode blob", out.fields + 4, 184, V_NOKEY_BLOB);

    /* A passcode-less bag is unlocked and has no pin; locking changes nothing. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 6, 0); /* no pin, been unlocked */

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 1);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 6, 0);

    /* Set a passcode: the open seed is re-sealed under the new KEK. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0); /* the old secret: empty */
    rq_str(&rq, "set-pass");
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u32(&rq, 0xff);
    rq_u32(&rq, 0);
    rq_u32(&rq, 0);
    CHECK(do_req(&kb, 7, 3, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.status == SEP_KB_OK);
    CHECK(out.fields[0] == 1);
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    check_bytes("passcode-set blob", out.fields + 4, 184, V_NOPIN_CHANGE_BLOB);
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    expect_u32_u64(&out, 4, 0);

    /* Unlock with the new passcode. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0);
    rq_str(&rq, "set-pass");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    expect_u32_u64(&out, 4, 0);

    /* The device-state transitions: the reply is two u64s. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0); /* UNLOCK_TRANSITION */
    rq_u64(&rq, 0);
    rq_str(&rq, "set-pass");
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.fields_len == 16);
    CHECK(memcmp(out.fields, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0);

    /* Lock now: the bag locks, the notify bit comes back. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 1); /* LOCK_TRANSITION */
    rq_u64(&rq, 0);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 16);
    CHECK(out.fields[0] == 4); /* the notify bit in the u64 flags */

    /* An assertion needs an unlocked bag; the locked one refuses. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 5); /* HOLD_ASSERTION */
    rq_u64(&rq, 0);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Unlock through the transition, hold, lock (deferred), drop (locks). */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0);
    rq_u64(&rq, 0);
    rq_str(&rq, "set-pass");
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    CHECK(out.fields[0] == 4); /* locked a moment ago: notify */

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 5);
    rq_u64(&rq, 0);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 16);
    CHECK(memcmp(out.fields, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0);

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 1);
    rq_u64(&rq, 0); /* argument 0: deferred by the assertion */
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(memcmp(out.fields, "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 16) == 0);

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 6); /* DROP_ASSERTION: the deferred lock lands now */
    rq_u64(&rq, 0);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields[0] == 4);

    /* Dropping with no assertion held refuses; bad shapes refuse too. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 6);
    rq_u64(&rq, 0);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 3); /* not a transition */
    rq_u64(&rq, 0);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 1);
    rq_u64(&rq, 2); /* an argument outside {0, LOCK_NOW} */
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 0x18, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    sep_keybags_pending_free(&pending);
}

static void test_load(void)
{
    SepKeybags kb;
    FillCtx fc = {0};
    SepKbPending pending;
    SepKbOutcome out;
    Req rq;
    uint8_t blob[184];
    store_init(&kb, &fc, 2048);
    CHECK(unhex(V_CREATE_BLOB, blob, sizeof blob) == sizeof blob);

    /* Load the saved bag: locked, as if it had just come off disk. */
    rq_init(&rq);
    rq_blob(&rq, blob, sizeof blob);
    CHECK(do_req(&kb, 3, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.fields_len == 4);
    CHECK(out.fields[0] == 16);
    uint32_t state;
    CHECK(sep_keybags_state(&kb, 16, &state) == 0);
    CHECK(state == 1);

    /* Unlock it with the passcode it was created with. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0);
    rq_str(&rq, "test-pass");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(run(&kb, &pending, &out, NULL) == 1);
    expect_u32_u64(&out, 4, 4);

    /* Unlocking changes nothing on disk: the blob is the same bytes. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    check_bytes("reloaded blob", out.fields + 4, 184, V_CREATE_BLOB);

    /* A blob that does not authenticate refuses, and nothing replaces it. */
    uint8_t bad[184];
    memcpy(bad, blob, sizeof bad);
    bad[183] ^= 1;
    rq_init(&rq);
    rq_blob(&rq, bad, sizeof bad);
    CHECK(do_req(&kb, 3, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);
    rq_init(&rq);
    rq_blob(&rq, blob, sizeof blob - 1);
    CHECK(do_req(&kb, 3, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    sep_keybags_pending_free(&pending);
}

static void test_pbkdf2_identity(void)
{
    /* The production iteration count: the sliced derivation must land on
       hashlib.pbkdf2_hmac's output exactly (the golden's KEK). */
    SepKeybags kb;
    FillCtx fc = {0};
    SepKbPending pending;
    SepKbOutcome out;
    Req rq;
    store_init(&kb, &fc, SEP_KB_ITERATIONS);

    rq_init(&rq);
    rq_u32(&rq, 0);
    rq_u32(&rq, 0xffffffffu);
    rq_str(&rq, "identity-check");
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 1, 4, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    CHECK(out.derived == 1);
    long steps = 0;
    CHECK(run(&kb, &pending, &out, &steps) == 1);
    CHECK(out.status == SEP_KB_OK);
    CHECK(steps == 97); /* U1 up front; ceil(99999/1024) = 98 slices, the
                            last completing inline (step returns 1 there) */

    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_OK);
    check_bytes("identity blob", out.fields + 4, 184, V_IDENT_BLOB);

    sep_keybags_pending_free(&pending);
}

static void test_refusals(void)
{
    SepKeybags kb;
    FillCtx fc = {0};
    SepKbPending pending;
    SepKbOutcome out;
    Req rq;
    uint8_t skroot[32];
    CHECK(unhex(V_SKROOT, skroot, sizeof skroot) == sizeof skroot);
    CHECK(sep_keybags_init(&kb, skroot, 0, fill_det, &fc) == -1);
    CHECK(sep_keybags_init(&kb, skroot, SEP_KB_MAX_ITERATIONS + 1, fill_det, &fc) == -1);
    store_init(&kb, &fc, 2048);

    /* A variant the kernel does not send refuses. */
    rq_init(&rq);
    rq_u32(&rq, 0);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 1, 3, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Unknown handles refuse everywhere. */
    rq_init(&rq);
    rq_u32(&rq, 99);
    rq_blob(&rq, NULL, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);
    rq_init(&rq);
    rq_u32(&rq, 99);
    CHECK(do_req(&kb, 5, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);
    rq_init(&rq);
    rq_u32(&rq, 99);
    CHECK(do_req(&kb, 6, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Truncated and trailing bytes refuse. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    size_t full = rq.n;
    rq.n = full - 4;
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);
    rq.n = full;
    rq_u32(&rq, 0);
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* No session at all refuses. */
    rq_init(&rq);
    rq.n = 0;
    CHECK(do_req(&kb, 2, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Change-secret shapes outside aks_change_secret's refuse. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u32(&rq, 0); /* the byte must be 0xff */
    rq_u32(&rq, 0);
    rq_u32(&rq, 0);
    CHECK(do_req(&kb, 7, 3, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Verify flags outside {0x200, 0x300} refuse; an ACM blob of the wrong
       length refuses. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 0x100);
    CHECK(do_req(&kb, 0x21, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_blob(&rq, NULL, 0);
    rq_blob(&rq, (const uint8_t *)"ab", 2);
    rq_u64(&rq, 0x200);
    CHECK(do_req(&kb, 0x21, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* A query with a secret refuses. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0xffffffffu);
    rq_str(&rq, "x");
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* Lock-state flags refuse. */
    rq_init(&rq);
    rq_u32(&rq, 16);
    rq_u32(&rq, 0xffffffffu);
    rq_blob(&rq, NULL, 0);
    rq_u64(&rq, 1);
    CHECK(do_req(&kb, 4, 1, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    /* An unknown command refuses. */
    rq_init(&rq);
    rq_u64(&rq, 0);
    CHECK(do_req(&kb, 0x40, 0, &rq, &LINK_NONE, &pending, &out) == SEP_KB_REFUSE);

    sep_keybags_pending_free(&pending);
}

int main(void)
{
    struct {
        const char *name;
        void (*fn)(void);
    } tests[] = {
        {"seal_open", test_seal_open},       {"create_and_change", test_create_and_change},
        {"no_passcode", test_no_passcode},   {"load", test_load},
        {"pbkdf2_identity", test_pbkdf2_identity}, {"refusals", test_refusals},
    };
    for (size_t i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        printf("-> %s\n", tests[i].name);
        fflush(stdout);
        tests[i].fn();
        printf("%s: %d failure(s) so far\n", tests[i].name, failures);
        fflush(stdout);
        if (failures) {
            break;
        }
    }
    if (failures) {
        fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    printf("all pass\n");
    return 0;
}

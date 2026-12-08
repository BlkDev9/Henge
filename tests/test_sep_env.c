/* devices/sep_acm.c: the SEP credential manager's environment variables and
   verify policy against Stela's semantics (credentials/tests.rs fixtures —
   recovered layouts, no captured bytes). The expected requirement bytes are
   built here exactly as Stela's device_owner_reply and its biometry leaf
   build them. Everything runs natively: no machine, no engine. */
#include "sep_acm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ---- the environment commands ---- */

/* GetEnvironmentVariable's input: the u32 variable (bytes after it are not
   read, so callers may append more). */
static SepAcmStatus ask_get(SepAcmEnv *env, uint32_t variable, const uint8_t *extra, size_t extran,
                            uint8_t *out, size_t *outlen, int32_t *code) {
    uint8_t input[4 + 64];
    put32(input, variable);
    if (extran) memcpy(input + 4, extra, extran);
    return sep_acm_env_command_get(env, input, 4 + extran, out, 0x80, outlen, code);
}

/* SetEnvironmentVariableExtended's input: variable, version, data length,
   32 bytes of policy parameters, data. */
static size_t extended(uint8_t *out, uint32_t id, uint32_t version, const uint8_t *data, size_t datan) {
    put32(out, id);
    put32(out + 4, version);
    put32(out + 8, (uint32_t)datan);
    memset(out + 12, 0, 32);
    if (datan) memcpy(out + 0x2c, data, datan);
    return 0x2c + datan;
}

static void test_initial_variables(void) {
    SepAcmEnv env;
    sep_acm_env_init(&env);
    uint8_t out[0x80];
    size_t outlen;
    int32_t code;
    /* The engine's one-byte variables read as it sets them. */
    static const struct {
        uint32_t variable;
        uint8_t value;
    } INITIAL[] = {{5, 0}, {6, 0}, {7, 0}, {26, 0}, {33, 1}, {34, 0}};
    for (size_t i = 0; i < sizeof INITIAL / sizeof *INITIAL; i++) {
        CHECK(ask_get(&env, INITIAL[i].variable, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
        CHECK(outlen == 1 && out[0] == INITIAL[i].value);
    }
    /* Bytes after the variable are not read. */
    const uint8_t junk[4] = {0xaa, 0xaa, 0xaa, 0xaa};
    CHECK(ask_get(&env, 7, junk, 4, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == 1 && out[0] == 0);
    /* Lockdown Mode reads as off. */
    CHECK(ask_get(&env, SEP_ACM_LOCKDOWN_MODE, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == 1 && out[0] == SEP_ACM_LOCKDOWN_OFF);
    /* Unset variables read empty. */
    static const uint32_t UNSET[] = {16, 20, 39};
    for (size_t i = 0; i < sizeof UNSET / sizeof *UNSET; i++) {
        CHECK(ask_get(&env, UNSET[i], NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
        CHECK(outlen == 0);
    }
}

static void test_ap_sets_read_back(void) {
    SepAcmEnv env;
    sep_acm_env_init(&env);
    uint8_t out[0x80], input[64];
    size_t outlen, inputn;
    int32_t code;
    /* The MacBuddy secure store (39): set by command 44, read back, rewritten
       by command 24, cleared both ways. */
    static const uint8_t SECRET[6] = {1, 2, 3, 4, 5, 6};
    inputn = extended(input, 39, 2, SECRET, sizeof SECRET);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_OK);
    CHECK(ask_get(&env, 39, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == sizeof SECRET && !memcmp(out, SECRET, sizeof SECRET));
    put32(input, 39);
    input[4] = 9;
    CHECK(sep_acm_env_command_set(&env, 0, input, 5, &code) == SEP_ACM_OK);
    CHECK(ask_get(&env, 39, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == 1 && out[0] == 9);
    put32(input, 39);
    CHECK(sep_acm_env_command_set(&env, 0, input, 4, &code) == SEP_ACM_OK); /* clears */
    CHECK(ask_get(&env, 39, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == 0);
    /* A data length of 0 clears too. */
    inputn = extended(input, 16, 2, (const uint8_t[]){7}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_OK);
    inputn = extended(input, 16, 2, NULL, 0);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_OK);
    CHECK(ask_get(&env, 16, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == 0);
}

static void test_executor_codes(void) {
    SepAcmEnv env;
    sep_acm_env_init(&env);
    uint8_t out[0x80], input[256];
    static const uint8_t BIG[0x81] = {0};
    size_t inputn;
    int32_t code;
    size_t outlen;
    /* No slot: 32, 76, 77, and past the table. */
    static const uint32_t NOSLOT[] = {32, 76, 77, 79, 1000};
    for (size_t i = 0; i < sizeof NOSLOT / sizeof *NOSLOT; i++) {
        CHECK(ask_get(&env, NOSLOT[i], NULL, 0, out, &outlen, &code) == SEP_ACM_REFUSED);
        CHECK(code == SEP_ACM_NOT_FOUND);
        inputn = extended(input, NOSLOT[i], 2, (const uint8_t[]){1}, 1);
        CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
        CHECK(code == SEP_ACM_NOT_FOUND);
    }
    /* SEP-internal callers only: 10 reads, 7 sets. */
    CHECK(ask_get(&env, 10, NULL, 0, out, &outlen, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_PERMISSION);
    inputn = extended(input, 7, 2, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_PERMISSION);
    /* 35's writers hold no AP caller bit: refused. 38's write mask is a
       caller class of its own: outside the model. */
    inputn = extended(input, 35, 2, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_PERMISSION);
    inputn = extended(input, 38, 2, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_UNMODELED);
    /* Provider-only without a provider. */
    CHECK(ask_get(&env, 44, NULL, 0, out, &outlen, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_NO_PROVIDER);
    /* A boolean takes exactly one byte; data is 1 to 0x80 bytes. */
    inputn = extended(input, 42, 2, (const uint8_t[]){1, 2}, 2);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_PARAMETER);
    inputn = extended(input, 39, 2, BIG, sizeof BIG);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_PARAMETER);
    inputn = extended(input, 42, 2, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_OK);
    /* Shapes: no input, short, other version, data past the input. */
    CHECK(sep_acm_env_command_set(&env, 0, NULL, 0, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_PARAMETER);
    CHECK(sep_acm_env_command_get(&env, NULL, 0, out, sizeof out, &outlen, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_PARAMETER);
    CHECK(sep_acm_env_command_set(&env, 0, (const uint8_t[]){39, 0}, 2, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_SHORT_COMMAND);
    CHECK(sep_acm_env_command_get(&env, (const uint8_t[]){7, 0}, 2, out, sizeof out, &outlen, &code) ==
          SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_SHORT_COMMAND);
    inputn = extended(input, 39, 2, NULL, 0);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn - 1, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_SHORT_COMMAND);
    inputn = extended(input, 39, 1, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_VERSION);
    inputn = extended(input, 39, 2, (const uint8_t[]){1, 2}, 2);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn - 1, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_SHORT_COMMAND);
}

static void test_locker_hooks_and_initial_writability(void) {
    SepAcmEnv env;
    sep_acm_env_init(&env);
    uint8_t out[0x80], input[256];
    size_t outlen, inputn;
    int32_t code;
    /* 72 (one-time entropy) lives in the persistent locker; 13 needs a
       policy; 52 a read access check; 74 a default. 68's readers hold no AP
       caller bit, so the maximum-age hook is refused with a permission. */
    inputn = extended(input, 72, 2, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_UNMODELED);
    CHECK(ask_get(&env, 72, NULL, 0, out, &outlen, &code) == SEP_ACM_UNMODELED);
    inputn = extended(input, 13, 2, (const uint8_t[]){1}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_UNMODELED);
    CHECK(ask_get(&env, 52, NULL, 0, out, &outlen, &code) == SEP_ACM_UNMODELED);
    CHECK(ask_get(&env, 68, NULL, 0, out, &outlen, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_PERMISSION);
    CHECK(ask_get(&env, 74, NULL, 0, out, &outlen, &code) == SEP_ACM_UNMODELED);
    /* The initial variables keep their data: the AP may not set them. */
    inputn = extended(input, 33, 2, (const uint8_t[]){0}, 1);
    CHECK(sep_acm_env_command_set(&env, 1, input, inputn, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_PERMISSION);
    CHECK(ask_get(&env, 33, NULL, 0, out, &outlen, &code) == SEP_ACM_OK);
    CHECK(outlen == 1 && out[0] == 1);
    /* The data's bounds are checked before the slot. */
    memset(input, 0, sizeof input);
    put32(input, 16);
    CHECK(sep_acm_env_set(&env, 16, input + 4, 0x80, 1, &code) == SEP_ACM_OK);
    CHECK(sep_acm_env_set(&env, 16, input + 4, 0x81, 1, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_PARAMETER);
    CHECK(sep_acm_env_set(&env, 16, input + 4, 0, 1, &code) == SEP_ACM_REFUSED);
    CHECK(code == SEP_ACM_BAD_PARAMETER);
}

/* ---- the verify policy ---- */

static void test_policy_names(void) {
    static const struct {
        const char *name;
        int kind;
    } NAMED[] = {
        {"DeviceOwner", SEP_ACM_POLICY_DEVICE_OWNER},
        {"DeviceOwnerAuthentication", SEP_ACM_POLICY_DEVICE_OWNER},
        {"DeviceOwnerAuthenticated", SEP_ACM_POLICY_DEVICE_OWNER},
        {"UserPresence", SEP_ACM_POLICY_DEVICE_OWNER},
        {"DeviceAdminAuthentication", SEP_ACM_POLICY_DEVICE_OWNER},
        {"HumanPresence", SEP_ACM_POLICY_BIOMETRICS},
        {"UserIdentificationWithBiometrics", SEP_ACM_POLICY_BIOMETRICS},
        {"DeviceOwnerAuthenticationWithBiometrics", SEP_ACM_POLICY_BIOMETRICS},
        {"BootPolicy", SEP_ACM_POLICY_UNKNOWN},
        {"", SEP_ACM_POLICY_UNKNOWN},
    };
    for (size_t i = 0; i < sizeof NAMED / sizeof *NAMED; i++)
        CHECK(sep_acm_policy_named((const uint8_t *)NAMED[i].name, strlen(NAMED[i].name)) == NAMED[i].kind);
}

/* A verify-policy request: the handle, the policy with its NUL, preflight,
   the maximum global age, then parameters (nothing, or a count with type,
   length and bytes each). */
static size_t verify_input(uint8_t *out, const uint8_t handle[16], const char *policy, int preflight) {
    memcpy(out, handle, 16);
    size_t n = 16;
    size_t plen = strlen(policy);
    memcpy(out + n, policy, plen);
    out[n + plen] = 0;
    n += plen + 1;
    out[n++] = (uint8_t)(preflight != 0);
    put32(out + n, 0); /* the maximum global credential age */
    n += 4;
    return n;
}

static void test_verify_parse(void) {
    uint8_t handle[16];
    memset(handle, 7, sizeof handle);
    uint8_t input[256];
    SepAcmVerifyRequest vr;
    size_t n = verify_input(input, handle, "DeviceOwner", 0);
    CHECK(sep_acm_verify_parse(input, n, &vr) == 0);
    CHECK(vr.namelen == 11 && !memcmp(vr.name, "DeviceOwner", 11));
    CHECK(vr.preflight == 0);
    CHECK(vr.parameters == 0);
    CHECK(!memcmp(vr.handle, handle, 16));
    /* Every prefix that cuts the name, its NUL, preflight or the age fails. */
    for (size_t end = 0; end < n; end++)
        CHECK(sep_acm_verify_parse(input, end, &vr) != 0);
    /* The preflight byte is read. */
    n = verify_input(input, handle, "DeviceOwner", 1);
    CHECK(sep_acm_verify_parse(input, n, &vr) == 0);
    CHECK(vr.preflight == 1);
    /* Parameters: a count, then type, length and bytes each. */
    n = verify_input(input, handle, "DeviceOwner", 0);
    put32(input + n, 1);
    put32(input + n + 4, 5);
    put32(input + n + 8, 2);
    input[n + 12] = 1;
    input[n + 13] = 2;
    CHECK(sep_acm_verify_parse(input, n + 14, &vr) == 0);
    CHECK(vr.parameters == 1);
    CHECK(sep_acm_verify_parse(input, n + 13, &vr) != 0); /* one byte short */
    put32(input + n, 11);
    CHECK(sep_acm_verify_parse(input, n + 14, &vr) != 0); /* too many parameters */
    /* A name over its bound fails. */
    memcpy(input, handle, 16);
    memset(input + 16, 'A', 0x81);
    memset(input + 16 + 0x81, 0, 6);
    CHECK(sep_acm_verify_parse(input, 16 + 0x81 + 6, &vr) != 0);
    /* The name without its NUL fails. */
    memcpy(input, handle, 16);
    memcpy(input + 16, "DeviceOwner", 11);
    CHECK(sep_acm_verify_parse(input, 27, &vr) != 0);
}

/* Stela's device_owner_reply: the satisfied flag, then the one-of-three over
   passcode (flags 0x20), biometry and type 15, with the passcode child's
   state and the biometry data size. */
static size_t owner_expected(uint8_t *out, uint32_t passcode, uint32_t biometry) {
    static const uint32_t HEAD[] = {7, 0, 1, 0x58, 1, 3, 1, 0, 1, 4, 0x20, 3, 1, 1, 0};
    size_t n = 0;
    for (size_t i = 0; i < sizeof HEAD / sizeof *HEAD; i++) {
        uint32_t w = HEAD[i];
        if (i == 1) w = passcode;           /* the root's state */
        if (i == 7) w = passcode;           /* the passcode child's state */
        if (i == 14) w = biometry;          /* the biometry data size */
        put32(out + n, w);
        n += 4;
    }
    memset(out + n, 0, biometry);
    n += biometry;
    put32(out + n, 15);
    put32(out + n + 4, 1);
    put32(out + n + 8, 1);
    put32(out + n + 12, 0);
    return n + 16;
}

/* The biometry leaf as allocated: type 3, state 1, +8 1, the data size and
   its zero bytes. */
static size_t leaf_expected(uint8_t *out, uint32_t biometry) {
    put32(out, 3);
    put32(out + 4, 1);
    put32(out + 8, 1);
    put32(out + 12, biometry);
    memset(out + 16, 0, biometry);
    return 16 + biometry;
}

static void test_verify_requirements(void) {
    uint8_t got[SEP_ACM_VERIFY_REPLY_MAX], want[SEP_ACM_VERIFY_REPLY_MAX];
    int satisfied = -1;
    CHECK(SEP_ACM_OWNER_REQ_MAX == 297);
    CHECK(SEP_ACM_VERIFY_REPLY_MAX == 301);
    /* No passcode: nothing satisfied, the requirement as required. */
    size_t n = sep_acm_policy_owner(got, sizeof got, 2, 0, &satisfied);
    CHECK(n == 297);
    CHECK(satisfied == 0);
    size_t m = owner_expected(want, 1, 0xdd);
    CHECK(m == 297 && !memcmp(got, want, m));
    /* A validated passcode satisfies the root. */
    n = sep_acm_policy_owner(got, sizeof got, 2, 1, &satisfied);
    CHECK(n == 297);
    CHECK(satisfied == 1);
    m = owner_expected(want, 2, 0xdd);
    CHECK(m == 297 && !memcmp(got, want, m));
    /* Below version 2 the biometry data has the table's size. */
    n = sep_acm_policy_owner(got, sizeof got, 1, 1, &satisfied);
    CHECK(n == 232);
    CHECK(satisfied == 1);
    m = owner_expected(want, 2, 0x9c);
    CHECK(m == 232 && !memcmp(got, want, m));
    /* Too small a buffer answers nothing. */
    CHECK(sep_acm_policy_owner(got, SEP_ACM_OWNER_REQ_MAX - 1, 2, 0, &satisfied) == 0);
    /* The biometry policies are never satisfied without biometry. */
    n = sep_acm_policy_biometrics(got, sizeof got, 2);
    CHECK(n == 237);
    m = leaf_expected(want, 0xdd);
    CHECK(m == 237 && !memcmp(got, want, m));
    n = sep_acm_policy_biometrics(got, sizeof got, 1);
    CHECK(n == 172);
    m = leaf_expected(want, 0x9c);
    CHECK(m == 172 && !memcmp(got, want, m));
    CHECK(sep_acm_policy_biometrics(got, 236, 2) == 0);
}

int main(void) {
    test_initial_variables();
    test_ap_sets_read_back();
    test_executor_codes();
    test_locker_hooks_and_initial_writability();
    test_policy_names();
    test_verify_parse();
    test_verify_requirements();
    if (failures) {
        fprintf(stderr, "%d failure%s\n", failures, failures == 1 ? "" : "s");
        return 1;
    }
    printf("all pass\n");
    return 0;
}
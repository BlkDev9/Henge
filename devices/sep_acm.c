/* The SEP credential manager's pure logic (Stela's credentials/acm.rs over
   credentials/policy.rs and credentials/environment.rs). Everything here is a
   function of its inputs and the stored environment; the context pool the
   verify reads is machine state and stays in sep.c. See sep_acm.h. */
#include "sep_acm.h"

#include <string.h>

static uint32_t sep_acm_le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* ---- the environment variables ---- */

/* One __envTable slot: its data type, its flags, the callers that may read it
   and set it, and the hooks this model refuses (environment.rs Slot). */
typedef struct SepAcmSlot {
    int present;
    int boolean; /* the data is exactly one byte */
    uint8_t flags;
    uint64_t read, write; /* the caller masks */
    uint16_t hooks;
} SepAcmSlot;

#define SLOT(boolean_, flags_, read_, write_, hooks_) \
    { 1, boolean_, flags_, read_, write_, hooks_ }
#define NOSLOT { 0, 0, 0, 0, 0, 0 }
#define ALL64 UINT64_MAX

/* __envTable by variable (26B123 VA 0xfffffe000cb3d520); a NOSLOT where
   findSlot finds no slot. The hooks the model refuses are named once and
   refused at get/set. */
static const SepAcmSlot SEP_ACM_SLOTS[SEP_ACM_ENV_SLOTS] = {
    SLOT(0, 0x0, 0x0, 0x0, 0),                                       /* 0 */
    SLOT(0, 0x3, ALL64, 0x1000000000ull, 0),                         /* 1 */
    SLOT(0, 0x2, ALL64, 0x1000000000ull, 0),                         /* 2 */
    SLOT(1, 0x3, ALL64, 0xf00000000ull, 0),                          /* 3 */
    SLOT(1, 0x3, ALL64, 0xf00000000ull, 0),                          /* 4 */
    SLOT(1, 0x2, ALL64, 0xf000001000000000ull, 0),                   /* 5 */
    SLOT(0, 0x0, ALL64, 0x209000000000ull, SEP_ACM_HOOK_VALIDATE),   /* 6 */
    SLOT(1, 0x2, ALL64, 0x2000000000000000ull, 0),                   /* 7 */
    SLOT(0, 0x2, ALL64, 0x0800000000000000ull, 0),                   /* 8 */
    SLOT(0, 0x2, ALL64, 0x0800000000000000ull, 0),                   /* 9 */
    SLOT(0, 0x1, 0x0800000000000000ull, 0x0800000000000000ull, 0),   /* 10 */
    SLOT(0, 0x1, 0x0800000000000000ull, 0x0800000000000000ull, 0),   /* 11 */
    SLOT(0, 0x1, 0x400000000000ull, 0x0800000000000000ull, 0),       /* 12 */
    SLOT(1, 0x14, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 13 */
    SLOT(1, 0x4, ALL64, ALL64, 0),                                   /* 14 */
    SLOT(0, 0x4, ALL64, ALL64, 0),                                   /* 15 */
    SLOT(0, 0x9, 0xfffffull, 0xfffffull, 0),                         /* 16 */
    SLOT(0, 0x1, 0xfffffull, 0xfffffull, 0),                         /* 17 */
    SLOT(0, 0x9, 0x0800000000000000ull, 0x0800000000000000ull, 0),   /* 18 */
    SLOT(0, 0x1, 0x0800000000000000ull, 0x0800000000000000ull, 0),   /* 19 */
    SLOT(0, 0x9, 0xfffffull, 0xfffffull, 0),                         /* 20 */
    SLOT(1, 0x1, ALL64, 0x0800000000000000ull, 0),                   /* 21 */
    SLOT(1, 0x2, ALL64, 0xf000000000000000ull, SEP_ACM_HOOK_PROVIDER), /* 22 */
    SLOT(1, 0x2, ALL64, 0x2000000000000000ull, 0),                   /* 23 */
    SLOT(0, 0x2, ALL64, 0x2000000000000000ull, 0),                   /* 24 */
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 25 */
    SLOT(1, 0x2, ALL64, 0x2000000000000000ull, 0),                   /* 26 */
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 27 */
    SLOT(1, 0x3, 0x0800000000000000ull, 0x0800000000000000ull, 0),   /* 28 */
    SLOT(1, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 29 */
    SLOT(0, 0x2, ALL64, 0x209000000000ull, SEP_ACM_HOOK_VALIDATE),   /* 30 */
    SLOT(0, 0x0, 0x2000800000000000ull, 0x800000000000ull, 0),       /* 31 */
    NOSLOT,                                                          /* 32 */
    SLOT(0, 0x2, ALL64, 0x2000000000000000ull, 0),                   /* 33 */
    SLOT(0, 0x0, ALL64, 0x2000120001000000ull, 0),                   /* 34 */
    SLOT(1, 0x1, ALL64, 0x3000000ull, 0),                            /* 35 */
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 36 */
    SLOT(0, 0x14, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 37 */
    SLOT(1, 0x0, ALL64, 0x2, 0),                                     /* 38 */
    SLOT(0, 0x49, 0xfffffull, 0xfffffull, 0),                        /* 39 */
    SLOT(1, 0x0, ALL64, 0x1000000ull, 0),                            /* 40 */
    SLOT(1, 0x84, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 41 */
    SLOT(1, 0x0, ALL64, 0xffffffffull, 0),                           /* 42 */
    SLOT(1, 0x84, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 43 */
    SLOT(0, 0x20, ALL64, 0x0, 0),                                    /* 44 */
    SLOT(0, 0x4, ALL64, 0xffffffffull, SEP_ACM_HOOK_VALIDATE),       /* 45 */
    SLOT(1, 0x0, ALL64, 0xffffffffull, 0),                           /* 46 */
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 47 */
    SLOT(0, 0x4, 0x2000000000000000ull, 0x2000000000000000ull, 0),   /* 48 */
    SLOT(0, 0xc, 0x2000000000000000ull, 0x2000000000000000ull, 0),   /* 49 */
    SLOT(0, 0x4, ALL64, 0x2000000000000000ull, 0),                   /* 50 */
    SLOT(0, 0x20, ALL64, 0x0, 0),                                    /* 51 */
    SLOT(0, 0xe, 0xffffffffull, 0xffffffffull,                       /* 52 */
         SEP_ACM_HOOK_GET_CHECK | SEP_ACM_HOOK_SET_CHECK),
    SLOT(1, 0x14, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 53 */
    SLOT(1, 0x14, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 54 */
    SLOT(1, 0x14, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 55 */
    SLOT(1, 0x2, ALL64, 0x0800000000000000ull, 0),                   /* 56 */
    SLOT(1, 0x2, ALL64, 0x0800000000000000ull, 0),                   /* 57 */
    SLOT(1, 0x2, ALL64, 0x0800000000000000ull, 0),                   /* 58 */
    SLOT(1, 0x2, ALL64, 0x0800000000000000ull, 0),                   /* 59 */
    SLOT(1, 0x14, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 60 */
    SLOT(1, 0x84, ALL64, 0xffffffffull, SEP_ACM_HOOK_POLICY),        /* 61 */
    SLOT(0, 0x0, ALL64, 0x209000000000ull, 0),                       /* 62 */
    SLOT(0, 0x4, ALL64, 0x2000000000000002ull, 0),                   /* 63 */
    SLOT(1, 0x20, ALL64, 0x0, 0),                                    /* 64 */
    SLOT(0, 0x0, ALL64, 0x800000000000ull, 0),                       /* 65 */
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 66 */
    SLOT(0, 0x4, ALL64, 0xffffffffull, 0),                           /* 67 */
    SLOT(0, 0x8, 0x2000000000000000ull, 0x08000000ff000000ull,       /* 68 */
         SEP_ACM_HOOK_MAX_AGE),
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 69 */
    SLOT(0, 0x2, ALL64, 0x209000000000ull, 0),                       /* 70 */
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 71 */
    SLOT(0, 0xe, 0xfffffull, 0xfffffull, 0),                         /* 72 */
    SLOT(1, 0x14, ALL64, 0xfffffull,                                 /* 73 */
         SEP_ACM_HOOK_POLICY | SEP_ACM_HOOK_POLICY_SET),
    SLOT(1, 0x14, ALL64, 0xfffffull,                                 /* 74 */
         SEP_ACM_HOOK_POLICY | SEP_ACM_HOOK_DEFAULT),
    SLOT(0, 0x20, ALL64, 0x0, SEP_ACM_HOOK_PROVIDER),                /* 75 */
    NOSLOT,                                                          /* 76 */
    NOSLOT,                                                          /* 77 */
    SLOT(0, 0x2, ALL64, 0x2000000000000000ull, SEP_ACM_HOOK_VALIDATE), /* 78 */
};

/* Permissions_VerifyCaller for the AP's requests: a mask with all of the
   AP callers passes, one with none is refused, one with some of them is
   outside the model. */
static SepAcmStatus sep_acm_allowed(uint64_t callers, int32_t *code) {
    uint64_t common = callers & SEP_ACM_AP_CALLERS;
    if (common == SEP_ACM_AP_CALLERS) return SEP_ACM_OK;
    if (common == 0) {
        *code = SEP_ACM_PERMISSION;
        return SEP_ACM_REFUSED;
    }
    return SEP_ACM_UNMODELED;
}

static const SepAcmSlot *sep_acm_slot(uint32_t variable) {
    if (variable >= SEP_ACM_ENV_SLOTS) return NULL;
    const SepAcmSlot *s = &SEP_ACM_SLOTS[variable];
    return s->present ? s : NULL;
}

static int sep_acm_position(const SepAcmEnv *env, uint32_t variable) {
    for (int i = 0; i < env->count; i++)
        if (env->vars[i].variable == variable) return i;
    return -1;
}

void sep_acm_env_init(SepAcmEnv *env) {
    memset(env, 0, sizeof *env);
    static const struct {
        uint32_t variable;
        uint8_t value;
    } INITIAL[] = {{5, 0}, {6, 0}, {7, 0}, {26, 0}, {33, 1}, {34, 0}};
    for (size_t i = 0; i < sizeof INITIAL / sizeof *INITIAL; i++) {
        env->vars[env->count].variable = INITIAL[i].variable;
        env->vars[env->count].len = 1;
        env->vars[env->count].data[0] = INITIAL[i].value;
        env->count++;
    }
}

SepAcmStatus sep_acm_env_get(SepAcmEnv *env, uint32_t variable, uint8_t *out, size_t outcap,
                             size_t *outlen, int32_t *code) {
    const SepAcmSlot *slot = sep_acm_slot(variable);
    if (!slot) {
        *code = SEP_ACM_NOT_FOUND;
        return SEP_ACM_REFUSED;
    }
    SepAcmStatus st = sep_acm_allowed(slot->read, code);
    if (st != SEP_ACM_OK) return st;
    if (slot->hooks & SEP_ACM_HOOK_GET_CHECK) return SEP_ACM_UNMODELED;
    if (slot->flags & SEP_ACM_LOCKER) return SEP_ACM_UNMODELED;
    if (slot->hooks & SEP_ACM_HOOK_MAX_AGE) return SEP_ACM_UNMODELED;
    int at = sep_acm_position(env, variable);
    const SepAcmEnvVar *stored = at >= 0 ? &env->vars[at] : NULL;
    /* A provider answers a provider-only variable always, and another one
       while it holds no data. */
    if ((slot->hooks & SEP_ACM_HOOK_PROVIDER) != 0 &&
        ((slot->flags & SEP_ACM_PROVIDED_ONLY) != 0 || stored == NULL))
        return SEP_ACM_UNMODELED;
    if (slot->flags & SEP_ACM_PROVIDED_ONLY) {
        *code = SEP_ACM_NO_PROVIDER;
        return SEP_ACM_REFUSED;
    }
    if (stored != NULL) {
        if (stored->len > outcap) { /* cannot happen: no variable holds more */
            *code = SEP_ACM_BAD_PARAMETER;
            return SEP_ACM_REFUSED;
        }
        memcpy(out, stored->data, stored->len);
        *outlen = stored->len;
        return SEP_ACM_OK;
    }
    if (slot->hooks & SEP_ACM_HOOK_DEFAULT) return SEP_ACM_UNMODELED;
    *outlen = 0; /* the slot's data size, 0 */
    return SEP_ACM_OK;
}

SepAcmStatus sep_acm_env_set(SepAcmEnv *env, uint32_t variable, const uint8_t *data, size_t datan,
                             int has_data, int32_t *code) {
    /* Checked before the slot. */
    if (has_data && (datan == 0 || datan > SEP_ACM_ENV_MAX_DATA)) {
        *code = SEP_ACM_BAD_PARAMETER;
        return SEP_ACM_REFUSED;
    }
    const SepAcmSlot *slot = sep_acm_slot(variable);
    if (!slot) {
        *code = SEP_ACM_NOT_FOUND;
        return SEP_ACM_REFUSED;
    }
    SepAcmStatus st = sep_acm_allowed(slot->write, code);
    if (st != SEP_ACM_OK) return st;
    if (slot->hooks & SEP_ACM_HOOK_SET_CHECK) return SEP_ACM_UNMODELED;
    if (has_data && slot->boolean && datan != 1) {
        *code = SEP_ACM_BAD_PARAMETER;
        return SEP_ACM_REFUSED;
    }
    if (slot->hooks & SEP_ACM_HOOK_VALIDATE) return SEP_ACM_UNMODELED;
    if (slot->hooks & (SEP_ACM_HOOK_POLICY | SEP_ACM_HOOK_POLICY_SET)) return SEP_ACM_UNMODELED;
    if (slot->flags & SEP_ACM_LOCKER) return SEP_ACM_UNMODELED;
    if (slot->hooks & SEP_ACM_HOOK_MAX_AGE) return SEP_ACM_UNMODELED;
    int at = sep_acm_position(env, variable);
    if ((slot->flags & SEP_ACM_ONCE) != 0 && at >= 0) {
        /* Forbidden to override existing data: rewriting the same bytes is
           allowed, a new value or a clear is not. */
        int same = has_data && datan == env->vars[at].len &&
                   memcmp(data, env->vars[at].data, datan) == 0;
        if (!same) {
            *code = SEP_ACM_WRITE_ONCE;
            return SEP_ACM_REFUSED;
        }
    }
    if (has_data) {
        if (at >= 0) {
            memcpy(env->vars[at].data, data, datan);
            env->vars[at].len = datan;
        } else {
            /* A variable there is not: at most one entry per variable, and
               every slot is one, so the table always has room. */
            env->vars[env->count].variable = variable;
            env->vars[env->count].len = datan;
            memcpy(env->vars[env->count].data, data, datan);
            env->count++;
        }
    } else if (at >= 0) {
        memmove(&env->vars[at], &env->vars[at + 1], sizeof env->vars[0] * (size_t)(env->count - at - 1));
        env->count--;
    }
    return SEP_ACM_OK;
}

SepAcmStatus sep_acm_env_command_get(SepAcmEnv *env, const uint8_t *input, size_t inputn,
                                     uint8_t *out, size_t outcap, size_t *outlen, int32_t *code) {
    if (inputn == 0) {
        *code = SEP_ACM_BAD_PARAMETER;
        return SEP_ACM_REFUSED;
    }
    if (inputn < 4) {
        *code = SEP_ACM_SHORT_COMMAND;
        return SEP_ACM_REFUSED;
    }
    uint32_t variable = sep_acm_le32(input);
    if (variable == SEP_ACM_LOCKDOWN_MODE) {
        /* LDMCheckParity reads one byte: Lockdown Mode is off, so enabling
           it does not survive a reboot. */
        out[0] = SEP_ACM_LOCKDOWN_OFF;
        *outlen = 1;
        return SEP_ACM_OK;
    }
    return sep_acm_env_get(env, variable, out, outcap, outlen, code);
}

SepAcmStatus sep_acm_env_command_set(SepAcmEnv *env, int extended, const uint8_t *input,
                                     size_t inputn, int32_t *code) {
    if (inputn == 0) {
        *code = SEP_ACM_BAD_PARAMETER;
        return SEP_ACM_REFUSED;
    }
    uint32_t variable;
    const uint8_t *data = NULL;
    size_t datan = 0;
    if (extended) {
        /* The three words, then the data offset, then the version, then the
           data itself — in that order (acm.rs set_environment_variable). */
        if (inputn < 12 || inputn < SEP_ACM_EXTENDED_DATA) {
            *code = SEP_ACM_SHORT_COMMAND;
            return SEP_ACM_REFUSED;
        }
        if (sep_acm_le32(input + 4) != SEP_ACM_EXTENDED_VERSION) {
            *code = SEP_ACM_BAD_VERSION;
            return SEP_ACM_REFUSED;
        }
        uint32_t length = sep_acm_le32(input + 8);
        if ((uint64_t)SEP_ACM_EXTENDED_DATA + length > inputn) {
            *code = SEP_ACM_SHORT_COMMAND;
            return SEP_ACM_REFUSED;
        }
        variable = sep_acm_le32(input);
        data = input + SEP_ACM_EXTENDED_DATA;
        datan = length;
    } else {
        if (inputn < 4) {
            *code = SEP_ACM_SHORT_COMMAND;
            return SEP_ACM_REFUSED;
        }
        variable = sep_acm_le32(input);
        data = input + 4;
        datan = inputn - 4;
    }
    return sep_acm_env_set(env, variable, data, datan, datan != 0, code);
}

/* ---- the verify policy ---- */

int sep_acm_verify_parse(const uint8_t *input, size_t inputn, SepAcmVerifyRequest *out) {
    if (inputn < 16) return SEP_ACM_BAD_PARAMETER;
    memcpy(out->handle, input, 16);
    const uint8_t *rest = input + 16;
    size_t restn = inputn - 16;
    size_t namelen = 0;
    while (namelen < restn && rest[namelen] != 0) namelen++;
    if (namelen > SEP_ACM_MAX_POLICY || restn <= namelen) return SEP_ACM_BAD_PARAMETER;
    out->name = rest;
    out->namelen = namelen;
    /* The NUL, the preflight byte and the u32 maximum age. */
    size_t fixed = namelen + 1 + 1 + 4;
    if (restn < fixed) return SEP_ACM_BAD_PARAMETER;
    out->preflight = rest[namelen + 1] != 0;
    const uint8_t *params = rest + fixed;
    size_t paramsn = restn - fixed;
    out->parameters = 0;
    if (paramsn > 0) {
        if (paramsn < 4) return SEP_ACM_BAD_PARAMETER;
        uint32_t count = sep_acm_le32(params);
        if (count > SEP_ACM_MAX_PARAMETERS) return SEP_ACM_BAD_PARAMETER;
        out->parameters = count;
        params += 4;
        paramsn -= 4;
        for (uint32_t i = 0; i < count; i++) {
            if (paramsn < 8) return SEP_ACM_BAD_PARAMETER;
            uint32_t plen = sep_acm_le32(params + 4);
            if ((uint64_t)8 + plen > paramsn) return SEP_ACM_BAD_PARAMETER;
            params += 8 + plen;
            paramsn -= 8 + plen;
        }
    }
    return 0;
}

int sep_acm_policy_named(const uint8_t *name, size_t len) {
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
    };
    for (size_t i = 0; i < sizeof NAMED / sizeof *NAMED; i++) {
        size_t nl = strlen(NAMED[i].name);
        if (nl == len && memcmp(name, NAMED[i].name, len) == 0) return NAMED[i].kind;
    }
    return SEP_ACM_POLICY_UNKNOWN;
}

/* SerializeRequirement's node: a u32 type, a u32 state, the u32 at +8 and the
   u32 data size. */
static void sep_acm_put(uint8_t *out, size_t *n, uint32_t v) {
    out[(*n)++] = (uint8_t)v;
    out[(*n)++] = (uint8_t)(v >> 8);
    out[(*n)++] = (uint8_t)(v >> 16);
    out[(*n)++] = (uint8_t)(v >> 24);
}

static void sep_acm_node(uint8_t *out, size_t *n, uint32_t kind, uint32_t state, uint32_t data) {
    sep_acm_put(out, n, kind);
    sep_acm_put(out, n, state);
    sep_acm_put(out, n, SEP_ACM_REQ_PLUS_EIGHT);
    sep_acm_put(out, n, data);
}

size_t sep_acm_policy_owner(uint8_t *out, size_t outcap, uint8_t version, int passcode,
                            int *satisfied) {
    if (outcap < SEP_ACM_OWNER_REQ_MAX) return 0;
    uint32_t passcode_state = passcode ? SEP_ACM_REQ_SATISFIED : SEP_ACM_REQ_REQUIRED;
    uint32_t root_state =
        passcode_state == SEP_ACM_REQ_SATISFIED ? SEP_ACM_REQ_SATISFIED : SEP_ACM_REQ_REQUIRED;
    uint32_t biometry_data = version >= 2 ? SEP_ACM_BIOMETRY_DATA_V2 : SEP_ACM_BIOMETRY_DATA_V1;
    size_t n = 0;
    sep_acm_node(out, &n, SEP_ACM_K_OF_N, root_state, SEP_ACM_K_OF_N_DATA);
    sep_acm_put(out, &n, 1); /* the one-of-n threshold */
    sep_acm_put(out, &n, 3); /* the child count */
    sep_acm_node(out, &n, SEP_ACM_REQ_PASSCODE, passcode_state, SEP_ACM_PASSCODE_DATA);
    sep_acm_put(out, &n, SEP_ACM_PASSCODE_FLAGS);
    sep_acm_node(out, &n, SEP_ACM_REQ_BIOMETRY, SEP_ACM_REQ_REQUIRED, biometry_data);
    memset(out + n, 0, biometry_data); /* nothing is matched: the data stays zero */
    n += biometry_data;
    sep_acm_node(out, &n, SEP_ACM_REQ_WATCH, SEP_ACM_REQ_REQUIRED, 0);
    *satisfied = root_state == SEP_ACM_REQ_SATISFIED;
    return n;
}

size_t sep_acm_policy_biometrics(uint8_t *out, size_t outcap, uint8_t version) {
    uint32_t data = version >= 2 ? SEP_ACM_BIOMETRY_DATA_V2 : SEP_ACM_BIOMETRY_DATA_V1;
    if (outcap < 16 + data) return 0;
    size_t n = 0;
    sep_acm_node(out, &n, SEP_ACM_REQ_BIOMETRY, SEP_ACM_REQ_REQUIRED, data);
    memset(out + n, 0, data);
    n += data;
    return n; /* never satisfied: the machine has no biometry */
}

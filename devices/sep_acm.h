/* The SEP credential manager's pure logic (Stela's stela-soc SEP,
   credentials/acm.rs over credentials/policy.rs and credentials/environment.rs):
   the environment variables and the verify-policy requirement, byte-compatible
   with Stela. sep.c drives it from the scrd service; the context pool the
   verify reads lives there (it is machine state). The native tests drive this
   directly against the reference semantics. */
#ifndef HENGE_SEP_ACM_H
#define HENGE_SEP_ACM_H

#include <stddef.h>
#include <stdint.h>

/* ---- the environment variables (credentials/environment.rs) ---- */

/* kACMEnvironmentVariableMaxDataLength: the largest a variable's data holds. */
#define SEP_ACM_ENV_MAX_DATA 0x80
/* __envTable's slot count: 0x4f slots, three of them empty. */
#define SEP_ACM_ENV_SLOTS 0x4f

/* The executor's shapes around the variables (acm.rs): Lockdown Mode (41),
   which lives in the persistent locker, reads as off; the extended set
   command carries version 2 and its data at SEP_ACM_EXTENDED_DATA. */
#define SEP_ACM_LOCKDOWN_MODE 41u
#define SEP_ACM_LOCKDOWN_OFF 0
#define SEP_ACM_EXTENDED_VERSION 2u
#define SEP_ACM_EXTENDED_DATA 0x2cu

/* The callers the AP's requests stand for (Permissions_VerifyCaller): a
   variable whose caller mask holds all of them is readable/writable by the
   AP, one with none is refused, one with some of them is outside the model. */
#define SEP_ACM_AP_CALLERS 0xfffffull

/* Slot flags and hooks (environment.rs). */
#define SEP_ACM_ONCE 0x2         /* the data may not be changed or cleared once set */
#define SEP_ACM_LOCKER 0x4       /* it lives in the persistent locker */
#define SEP_ACM_PROVIDED_ONLY 0x20 /* only a data provider answers it */
#define SEP_ACM_HOOK_GET_CHECK (1u << 0)
#define SEP_ACM_HOOK_SET_CHECK (1u << 1)
#define SEP_ACM_HOOK_POLICY (1u << 2)
#define SEP_ACM_HOOK_POLICY_SET (1u << 3)
#define SEP_ACM_HOOK_PROVIDER (1u << 4)
#define SEP_ACM_HOOK_DEFAULT (1u << 5)
#define SEP_ACM_HOOK_MAX_AGE (1u << 6)
#define SEP_ACM_HOOK_VALIDATE (1u << 7)

/* What an environment request produced. */
typedef enum {
    SEP_ACM_OK = 0,      /* the answer is in `out` (env get) or stored (env set) */
    SEP_ACM_REFUSED = 1, /* the executor's own ACM error code, in `code` */
    SEP_ACM_UNMODELED = 2 /* outside the model: the transport answers unsupported */
} SepAcmStatus;

/* The variables' stored data, as ACM keeps it for this boot: at most one
    entry per variable (set replaces, clears remove), so the table holds every
    variable there is. */
typedef struct SepAcmEnvVar {
    uint32_t variable;
    size_t len;
    uint8_t data[SEP_ACM_ENV_MAX_DATA];
} SepAcmEnvVar;

typedef struct SepAcmEnv {
    SepAcmEnvVar vars[SEP_ACM_ENV_SLOTS];
    int count;
} SepAcmEnv;

/* The one-byte variables InitCredentialEngine sets: 5, 6, the biometry type
    biometryTypePresent reads (0: none), 7, 26, 33 (1) and 34. */
void sep_acm_env_init(SepAcmEnv *env);

/* Env_GetVariable: the variable's data (empty when it holds none and no
    default answers), or the refusal. `out` holds at most `outcap` bytes. */
SepAcmStatus sep_acm_env_get(SepAcmEnv *env, uint32_t variable, uint8_t *out, size_t outcap,
                             size_t *outlen, int32_t *code);

/* Env_SetVariableWithParams: stores `data`, or clears the variable when
    `has_data` is 0. */
SepAcmStatus sep_acm_env_set(SepAcmEnv *env, uint32_t variable, const uint8_t *data, size_t datan,
                             int has_data, int32_t *code);

/* Env_GetVariable's command (acm.rs environment_variable): no input is
   BAD_PARAMETER, less than the u32 variable SHORT_COMMAND, and bytes after
   it are not read; Lockdown Mode reads as off, the rest is the variable's
   data. `out` holds at most `outcap` bytes. */
SepAcmStatus sep_acm_env_command_get(SepAcmEnv *env, const uint8_t *input, size_t inputn,
                                     uint8_t *out, size_t outcap, size_t *outlen, int32_t *code);

/* Env_SetVariable[WithParams]'s command (acm.rs set_environment_variable):
   extended 0 (command 24) takes the variable and the rest as the data (none
   clears); extended 1 (command 44, ACMCmdRequest_SetEnvironmentVariableExtended)
   takes the variable, the version SEP_ACM_EXTENDED_VERSION, the data length,
   32 bytes of policy parameters and the data at SEP_ACM_EXTENDED_DATA. */
SepAcmStatus sep_acm_env_command_set(SepAcmEnv *env, int extended, const uint8_t *input,
                                     size_t inputn, int32_t *code);

/* ---- the verify policy (credentials/policy.rs) ---- */

/* The ACM error codes the environment and the verify answer with (the
    executor's own); SEP_ACM_UNMODELED is the sentinel for a use outside the
    model, below every real code. */
#define SEP_ACM_BAD_PARAMETER (-3)
#define SEP_ACM_SHORT_COMMAND (-5)
#define SEP_ACM_NO_PROVIDER (-5)
#define SEP_ACM_NOT_FOUND (-7) /* kACMErrorNotFound: findSlot found no slot */
#define SEP_ACM_BAD_VERSION (-15)
#define SEP_ACM_PERMISSION (-1) /* Permissions_VerifyCaller with no common bit */
#define SEP_ACM_WRITE_ONCE (-1) /* forbidden to override existing data */

/* A verify-policy request after DeserializeVerifyPolicy: the context handle,
    the policy name (without its NUL), the preflight byte and the parameter
    count (the parameters themselves only matter to variables with a policy,
    which the environment refuses). */
#define SEP_ACM_MAX_POLICY 0x80     /* the policy name's bound before its NUL */
#define SEP_ACM_MAX_PARAMETERS 10u  /* deserializeParameters' count bound */

typedef struct SepAcmVerifyRequest {
    uint8_t handle[16];
    const uint8_t *name; /* into the input, without its NUL */
    size_t namelen;
    int preflight;
    uint32_t parameters; /* the parameter count, for the report */
} SepAcmVerifyRequest;

/* 0 on success; a negative ACM status (always SEP_ACM_BAD_PARAMETER) when the
    request is malformed. */
int sep_acm_verify_parse(const uint8_t *input, size_t inputn, SepAcmVerifyRequest *out);

/* The policies _verifyPolicy knows (Policy::named): 0 when none matches. */
#define SEP_ACM_POLICY_UNKNOWN 0
#define SEP_ACM_POLICY_DEVICE_OWNER 1  /* DeviceOwner & friends, and DeviceAdmin */
#define SEP_ACM_POLICY_BIOMETRICS 2    /* verifyPolicyBiometrics' policies */

int sep_acm_policy_named(const uint8_t *name, size_t len);

/* The requirement nodes (policy.rs): type 7 is the one-of-n root, over
    passcode (1), biometry (3) and watch (15); a new requirement's u32 at +8
    is 1, and the serializer's data sizes differ for biometry only. */
#define SEP_ACM_K_OF_N 7u
#define SEP_ACM_REQ_PASSCODE 1u
#define SEP_ACM_REQ_BIOMETRY 3u
#define SEP_ACM_REQ_WATCH 15u
#define SEP_ACM_REQ_REQUIRED 1u
#define SEP_ACM_REQ_SATISFIED 2u
#define SEP_ACM_REQ_PLUS_EIGHT 1u
#define SEP_ACM_K_OF_N_DATA 0x58u /* the one-of-n node's allocation's data size */
#define SEP_ACM_PASSCODE_FLAGS 0x20u
#define SEP_ACM_PASSCODE_DATA 4u
#define SEP_ACM_BIOMETRY_DATA_V2 0xddu
#define SEP_ACM_BIOMETRY_DATA_V1 0x9cu

/* The largest verify-policy requirement: the DeviceOwner one-of-three for
   version 2 (16+4+4+16+4+16+0xdd+16 = 297 bytes), and the largest reply,
   its satisfied u32 prefix included. */
#define SEP_ACM_OWNER_REQ_MAX 297
#define SEP_ACM_VERIFY_REPLY_MAX (4 + SEP_ACM_OWNER_REQ_MAX) /* 301 */

/* verifyPolicyDeviceOwnerAuthenticationImpl's requirement: a one-of-three
    over passcode (its state from `passcode`), biometry and watch (both
    required on a machine with no biometry). Sets *satisfied and returns the
    requirement's byte count; `out` needs SEP_ACM_VERIFY_REPLY_MAX bytes. */
size_t sep_acm_policy_owner(uint8_t *out, size_t outcap, uint8_t version, int passcode,
                            int *satisfied);

/* verifyPolicyBiometrics' answer on a machine with no biometry: the biometry
    leaf as allocated, never satisfied. Returns its byte count. */
size_t sep_acm_policy_biometrics(uint8_t *out, size_t outcap, uint8_t version);

#endif

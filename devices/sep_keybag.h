/* The SEP's user keybags (Stela's stela-soc SEP, keystore/keybag.rs over
   inline_key.rs): create, copy, load, unload, UUID, lock state, session
   binding, device-state transitions, secret change and passcode verify,
   byte-compatible with Stela. The passcode KEK is PBKDF2-HMAC-SHA256 run in
   slices (SEP_KB_SLICE iterations per call) so no processor stalls in one
   exit; sep.c drives it from the sks service and steps it from hv_sep_poll.
   The native tests drive it directly against Stela's golden bytes. */
#ifndef HENGE_SEP_KEYBAG_H
#define HENGE_SEP_KEYBAG_H

#include <stddef.h>
#include <stdint.h>

/* Stela's constants (keybag.rs). */
#define SEP_KB_MAX_BAGS 64
#define SEP_KB_FIRST_HANDLE 16
#define SEP_KB_ITERATIONS 100000u /* the production passcode iterations */
#define SEP_KB_SLICE 1024u        /* iterations per SEP step */
#define SEP_KB_MAX_ITERATIONS 10000000u
#define SEP_KB_KEY_BYTES 32    /* a seed (inline_key.rs KEY_BYTES) */
#define SEP_KB_SEALED_BYTES 48 /* tag(16) + key(32) */
#define SEP_KB_UUID_BYTES 16
#define SEP_KB_SALT_BYTES 16
#define SEP_KB_HEADER_BYTES 56
#define SEP_KB_MAC_BYTES 32
#define SEP_KB_BLOB_BYTES 184 /* header + 2 sealed + mac */
#define SEP_KB_BAD_PASSCODE_STATUS 0xf8u
#define SEP_KB_CHANGE_BYTE 0xffu

/* The SIV domains seal/open bind to (inline_key.rs). */
#define SEP_KB_DOMAIN_DEVICE "Stela SEP keybag device seed v1\0"
#define SEP_KB_DOMAIN_PASSCODE "Stela SEP keybag passcode seed v1\0"

/* What a request produced. */
typedef enum {
    SEP_KB_OK = 0,          /* the reply fields in `out` are the answer */
    SEP_KB_REFUSE = 1,      /* Stela would refuse: a failure frame */
    SEP_KB_BAD_PASSCODE = 2 /* status 0xf8: the failure frame's data byte */
} SepKbStatus;

/* Largest reply field set: the copy reply's blob (4 + 184, pad 0). */
#define SEP_KB_REPLY_MAX 256

typedef struct SepKbOutcome {
    SepKbStatus status; /* SEP_KB_OK when `fields` holds the reply */
    int derived;        /* 1: `pending` holds a KEK derivation in flight */
    uint8_t fields[SEP_KB_REPLY_MAX];
    size_t fields_len;
} SepKbOutcome;

/* The sealed blob's header (keybag.rs Header). */
typedef struct SepKbHeader {
    uint32_t kind;
    uint32_t flags; /* bit 0: the bag has a nonempty passcode */
    uint8_t uuid[SEP_KB_UUID_BYTES];
    uint32_t iterations;
    uint32_t generation;
    uint8_t salt[SEP_KB_SALT_BYTES];
} SepKbHeader;

/* One loaded bag. */
typedef struct SepKbBag {
    SepKbHeader header;
    uint8_t device_sealed[SEP_KB_SEALED_BYTES];
    uint8_t passcode_sealed[SEP_KB_SEALED_BYTES];
    uint8_t device[SEP_KB_KEY_BYTES]; /* the opened device seed */
    int have_passcode_seed;           /* the passcode seed is open */
    uint8_t passcode_seed[SEP_KB_KEY_BYTES];
    int been_unlocked;
    uint32_t assertions; /* lock assertions held */
    int lock_pending;    /* a lock arrived while assertions were held */
} SepKbBag;

/* PBKDF2-HMAC-SHA256 with one 32-byte output block, in slices: the state
   between slices is the keyed HMAC, the last U and the running XOR. */
typedef struct SepKbDerivation {
    uint8_t password[SEP_KB_KEY_BYTES];
    uint8_t last[SEP_KB_KEY_BYTES];
    uint8_t sum[SEP_KB_KEY_BYTES];
    uint32_t left;
} SepKbDerivation;

/* What a completed derivation finishes. */
typedef enum {
    SEP_KB_THEN_CREATE = 0, /* seal a new bag with the derived KEK */
    SEP_KB_THEN_UNLOCK,     /* open the passcode seed, then answer */
    SEP_KB_THEN_VERIFY,     /* check the secret; the lock state is unchanged */
    SEP_KB_THEN_CHANGE_OLD, /* the old KEK is derived: open, then derive new */
    SEP_KB_THEN_CHANGE_NEW  /* the new KEK is derived: re-seal every instance */
} SepKbThen;

/* A request waiting for its passcode KEK. */
typedef struct SepKbPending {
    SepKbDerivation derivation;
    SepKbThen then;
    SepKbBag bag;           /* CREATE: the bag being sealed */
    int32_t handle;         /* UNLOCK, VERIFY, CHANGE_OLD */
    uint8_t uuid[SEP_KB_UUID_BYTES]; /* UNLOCK, VERIFY, CHANGE_OLD, CHANGE_NEW */
    int unlock_reply;       /* UNLOCK: 0 = lock-state, 1 = transition */
    int has_grant;          /* VERIFY: the ACM context to grant */
    uint8_t grant[16];
    uint8_t *new_secret;    /* CHANGE_OLD: owned copy, freed when it finishes */
    size_t new_secret_len;
    uint8_t salt[SEP_KB_SALT_BYTES]; /* CHANGE_OLD */
    SepKbHeader header;     /* CHANGE_NEW */
    uint8_t seed[SEP_KB_KEY_BYTES];  /* CHANGE_NEW */
} SepKbPending;

/* Stela's credentials::Link, as callbacks: whether an ACM context exists,
   and the passphrase its PassphraseEntered credential holds. */
typedef struct SepKbLink {
    int (*exists)(void *ctx, const uint8_t context[16]);
    int (*passphrase)(void *ctx, const uint8_t context[16], uint8_t *out,
                      size_t outcap, size_t *outlen); /* 0 or -1 */
    void *ctx;
} SepKbLink;

/* The keybag store: bags under the machine's keybag root (HMAC of the
   system-key root under Stela's root domain). */
typedef struct SepKeybags {
    uint8_t root[SEP_KB_KEY_BYTES];
    uint32_t iterations;
    int32_t handles[SEP_KB_MAX_BAGS];
    SepKbBag bags[SEP_KB_MAX_BAGS];
    int count;
    int32_t next;
    int has_grant;                /* the ACM context a verify just completed */
    uint8_t grant[16];
    void (*fill)(void *ctx, uint8_t *buf, size_t n); /* fresh entropy */
    void *fill_ctx;
} SepKeybags;

/* Bags under `system_key_root`, with `iterations` passcode iterations (the
   production value, or a small one for tests). `fill` supplies the fresh
   entropy. Returns 0, or -1 if the iteration count is outside 1..10M. */
int sep_keybags_init(SepKeybags *kb, const uint8_t system_key_root[32],
                     uint32_t iterations,
                     void (*fill)(void *ctx, uint8_t *buf, size_t n), void *fill_ctx);

/* Serve one keybag request. `fields` are the message's field bytes (after
   the variant), `fields_len` their count. On success `out` holds the reply
   fields, or `out->derived` is 1 and `pending` holds the KEK derivation.
   Returns SEP_KB_OK, SEP_KB_REFUSE or SEP_KB_BAD_PASSCODE. */
SepKbStatus sep_keybags_request(SepKeybags *kb, uint8_t command, uint32_t variant,
                                const uint8_t *fields, size_t fields_len,
                                const SepKbLink *link, SepKbPending *pending,
                                SepKbOutcome *out);

/* Run one slice of `pending`'s derivation and, once complete, finish the
   request. Returns 1 (done: `out` holds the reply or the refusal status),
   0 (more steps; `pending` may have been replaced by a second derivation),
   or -1 (refused: `out->status`). */
int sep_keybags_step(SepKeybags *kb, SepKbPending *pending, SepKbOutcome *out);

/* Free a pending request's owned buffers (after it is done or abandoned). */
void sep_keybags_pending_free(SepKbPending *pending);

/* The ACM context the last successful verify grants PasscodeValidated:
   taken once. Returns 1 when a grant was taken. */
int sep_keybags_take_grant(SepKeybags *kb, uint8_t out[16]);

/* The `ss` state flags of the bag at `handle`. Returns 0, or -1 when no bag
   is loaded there. */
int sep_keybags_state(const SepKeybags *kb, int32_t handle, uint32_t *state);

/* The SIV seal/open of inline_key.rs, exposed for the tests: seal `key`
   under `wrapping`, bound to `domain`/`domain_len` and `aad`/`aad_len`.
   sep_kb_open returns 0, or -1 when the sealed bytes do not authenticate. */
void sep_kb_seal(const uint8_t wrapping[32], const uint8_t *domain, size_t domain_len,
                 const uint8_t *aad, size_t aad_len, const uint8_t key[32],
                 uint8_t sealed[SEP_KB_SEALED_BYTES]);
int sep_kb_open(const uint8_t wrapping[32], const uint8_t *domain, size_t domain_len,
                const uint8_t *aad, size_t aad_len,
                const uint8_t sealed[SEP_KB_SEALED_BYTES], uint8_t key[32]);

#endif /* HENGE_SEP_KEYBAG_H */

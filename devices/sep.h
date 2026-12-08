#ifndef HENGEVM_SEP_H
#define HENGEVM_SEP_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "gicv3.h"
#include "machine.h"
#include "sep_acm.h"
#include "sep_keys.h"
#include "sep_keybag.h"

/* The Secure Enclave's mailbox on Apple's virtual boards (`iop-sep,vpiop`),
   emulated. The registers and the 16-byte message queue per vresearch101's
   vpiop; the SEP protocol behind it (frames, SEPROM, the active sepOS phase
   with its control endpoint, out-of-line buffers and the xarm/xars/sks/pnon/
   scrd services) per Stela's stela-soc crate, which is the reference: Stela
   IS the SEP. Off unless HV_SEP is set; HV_SEP_LOG logs every access. */

/* HV_SEP and HV_SEP_LOG as switches: Settings and henge-env.txt write "1" or
   "0", so a variable's presence alone cannot mean on. An empty value, "0",
   "off" or "false" is off (a "0" in henge-env.txt must switch it off, not on). */
static inline int hv_sep_env_on(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") && strcmp(v, "off") && strcmp(v, "false");
}

#define HV_SEP_BYTES 0x1000 /* the mailbox's own window */

#define HV_SEP_SVC_CONTROL 0x00
#define HV_SEP_SVC_DISCOVERY 0xfd
#define HV_SEP_SVC_BOOT 0xfe
#define HV_SEP_SVC_ROM 0xff

/* The emulated sepOS's catalog, in advertisement order: the xART pair, the
   keystore, BootPolicy and the credential manager (Stela's os.rs with_services
   order). */
#define HV_SEP_NSVC 5

typedef struct HvSepMsg {
    uint64_t payload;
    uint8_t endpoint;
} HvSepMsg;

/* One direction of one service's out-of-line buffers, per Stela's ool.rs:
   a length registration (opcodes 4/5) parks its byte count in `pending` until
   the matching address registration (2/3) completes the region. */
typedef struct HvSepOolBuf {
    uint32_t pending; /* bytes awaiting an address; 0 when none */
    int valid;        /* a region is registered */
    uint64_t addr, bytes;
} HvSepOolBuf;

typedef struct HvSepOol {
    int service; /* the catalog ID owning these buffers; 0 when none */
    HvSepOolBuf in, out;
} HvSepOol;

/* The credential manager's context pool (Stela's credentials/acm.rs): the
   sets a context create hands out, holding the credentials the keystore's
   verify reads. Credential data is at most a passphrase's 0x88 bytes. */
#define HV_SEP_ACM_SETS 0x100
#define HV_SEP_ACM_CREDS_PER_SET 16
#define HV_SEP_ACM_CRED_BYTES 0x88

typedef struct HvSepCred {
    uint32_t kind; /* 1 PasscodeValidated, 2 PassphraseEntered (acm.rs) */
    size_t len;
    uint8_t data[HV_SEP_ACM_CRED_BYTES];
} HvSepCred;

typedef struct HvSepAcmSet {
    int in_use;
    uint8_t handle[16];
    uint32_t tracking; /* its context tracking number, for the handle queries */
    uint32_t used_at;  /* its most recent create or find, for the LRU */
    int non_auto_disposable;
    int externalized;
    HvSepCred creds[HV_SEP_ACM_CREDS_PER_SET];
    int cred_count;
} HvSepAcmSet;

typedef struct HvSep {
    HvMachine *m;
    HvGic *gic;
    int intid; /* the one mailbox line: replies waiting and room to send, as edges */
    int log;
    int noted_access, noted_frame, noted_refuse; /* the one-shot diagnostics go out once, log or no log */
    int started; /* the board runs its SEP core itself: the AP has no run bit */
    /* The AP's mailbox bank: control, status, interrupt enables and the
       16-byte message it is filling; replies ride the outbox below. */
    uint32_t vp_ctrl, vp_status, vp_irq_en;
    uint8_t vp_out[16];
    int vp_noted; /* the first message's raw words are printed once, log or no log */
    int vp_inbox_pending, vp_outbox_pending; /* the line's last events */
    uint32_t vp_inbox_seen;                  /* the queue level at that report */
    int state; /* SEPROM state: 1 = ROM, 2 = TZ0 */
    uint8_t nonce[20];
    int nonce_valid;
    /* The active sepOS phase (Stela's firmware.rs/os.rs): */
    int image_accepted;              /* opcode 6 accepted; the 106 reply is out */
    int os_active_sent;              /* OS_ACTIVE and the catalog are out */
    int boot_valid;                  /* the AP delivered its shared-memory frame */
    uint64_t boot_addr, boot_bytes;  /* the shared region, unvalidated (no layout check) */
    int power;                       /* 0 awake, 1 asleep (sleep_kind), 2 napping */
    uint8_t sleep_kind;
    int ap_sleep_ready;
    uint8_t acm_logging;  /* the credential manager's logging level, 0x28 at boot */
    uint32_t acm_tracking; /* its context tracking counter, 0 before the first context */
    uint32_t acm_uses;     /* the context pool's use counter, for the LRU eviction */
    HvSepAcmSet acm_sets[HV_SEP_ACM_SETS]; /* the credential manager's contexts */
    SepAcmEnv env;         /* the environment variables (sep_acm.c), as InitCredentialEngine sets them */
    /* The user keybags (sep_keybag.c) and the derivation in flight: while one
       runs the SEP answers no other sks request (Stela's unanswerable
       refusal), and hv_sep_poll steps it one slice per tick. */
    SepKeybags kb;
    int kb_ready;
    struct {
        int active;
        uint64_t payload;   /* the deferred request's frame */
        uint8_t prefix[88]; /* its length, header and variant */
        size_t plen;
        SepKbPending pending;
    } kb_deferred;
    HvSepOol ool[HV_SEP_NSVC];
    HvSepMsg outbox[64]; /* one activation burst pushes 106 + OS_ACTIVE + 10 advertisements */
    int outbox_head, outbox_count;
    /* Provisioned machine roots for system keys (Stela's system_key.rs): */
    uint8_t system_key_root[32];  /* the root secret, derived from ECID */
    int roots_valid;              /* 1 when roots are provisioned */
    uint64_t ecid;                /* the machine's ECID, used for root derivation */
    /* Cached system keys (Stela's SystemKeys): */
    SepKeysCache keys;
} HvSep;

/* Builds the mailbox at pa, driving the one line at intid.
   The ecid parameter provisions the machine roots for system keys. */
HvSep *hv_sep_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid, uint64_t ecid);
/* Device work each tick: replies are computed on send, as Stela's
   fastest-permitted completion does within every AP latency budget; the one
   exception is a keybag passcode derivation, which steps one bounded slice
   per tick until it completes and its request is answered. */
void hv_sep_poll(HvSep *s);
void hv_sep_destroy(HvSep *s);

#endif

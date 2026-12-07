#ifndef HENGEVM_SEP_H
#define HENGEVM_SEP_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "gicv3.h"
#include "machine.h"
#include "sep_keys.h"

/* HV_SEP and HV_SEP_LOG as switches: Settings > Performance writes "1" or "0", so a variable's
   presence alone cannot mean on. An empty value, "0", "off" or "false" is off. */
static inline int hv_sep_env_on(const char *name) {
    const char *v = getenv(name);
    return v && *v && strcmp(v, "0") && strcmp(v, "off") && strcmp(v, "false");
}

/* The Secure Enclave's ASC mailbox wrapper (`iop,ascwrap-v4`), emulated.
   Registers and message layout per Linux's rtkit-helper.c/apple-mailbox.c and
   the 26A434 AppleASCWrapV4; the SEP protocol behind it (frames, SEPROM, the
   active sepOS phase with its control endpoint, out-of-line buffers and the
   xarm/xars/sks/pnon/scrd services) per Stela's stela-soc crate, which is the
   reference: Stela IS the SEP. Off unless HV_SEP is set; HV_SEP_LOG logs every
   access. */

#define HV_SEP_BYTES 0x9000 /* the wrapper's span is 0x8840; a page more */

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

typedef struct HvSep {
    HvMachine *m;
    HvGic *gic;
    int intid; /* the four mailbox lines: intid..intid+3 (inbox!=empty, inbox empty, outbox!=empty, outbox empty) */
    int log;
    uint64_t cpu_control, a2i_control;
    int outbox_enabled, running, halted, started;
    int state; /* SEPROM state: 1 = ROM, 2 = TZ0 */
    uint8_t nonce[20];
    int nonce_valid;
    uint64_t send0;
    int send0_set;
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
    HvSepOol ool[HV_SEP_NSVC];
    HvSepMsg outbox[64]; /* one activation burst pushes 106 + OS_ACTIVE + 10 advertisements */
    int outbox_head, outbox_count;
    int levels[4]; /* last reported interrupt line levels */
    /* Provisioned machine roots for system keys (Stela's system_key.rs): */
    uint8_t system_key_root[32];  /* the root secret, derived from ECID */
    int roots_valid;              /* 1 when roots are provisioned */
    uint64_t ecid;                /* the machine's ECID, used for root derivation */
    /* Cached system keys (Stela's SystemKeys): */
    SepKeysCache keys;
} HvSep;

/* Builds the wrapper at pa, driving the four level lines at intid..intid+3.
   The ecid parameter provisions the machine roots for system keys. */
HvSep *hv_sep_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid, uint64_t ecid);
/* Device work each tick (none: replies are computed on send, as Stela's
   fastest-permitted completion does within every AP latency budget). */
void hv_sep_poll(HvSep *s);
void hv_sep_destroy(HvSep *s);

#endif

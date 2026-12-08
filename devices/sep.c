#include "sep.h"
#include "sep_crypto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The Secure Enclave, emulated. The ASC mailbox wrapper (`iop,ascwrap-v4`)
   and the SEP protocol behind it follow Stela's stela-soc crate byte for
   byte: Stela IS the SEP (GPL-2.0, like Henge), so its register model
   (asc.rs), SEPROM prefix (rom.rs), activation (firmware.rs), the active
   sepOS phase (os.rs, control.rs, ool.rs) and its service catalog (xart.rs,
   keystore.rs, boot_policy.rs, credentials.rs) are the reference. The guest
   sees the coprocessor it would see on real hardware: the same boot
   handshake, the same catalog, the same production security mode.
   Off unless HV_SEP is set; HV_SEP_LOG logs every access and message. */

/* The ASC wrapper's registers (AppleASCWrapV4 / Stela's asc.rs):
     +0x44   CPU_CONTROL: bit 4 RUN, bit 5 HELD (cleared with RUN on stop)
     +0x80   IDLE_STATUS: (v & 3) != 0 means idle (kext _isIdle)
     +0x8110 A2I_CONTROL: bit 0 enable (held), bit 16 FULL, bit 17 EMPTY
     +0x8114 I2A_CONTROL: bit 0 outbox enable, bits 23:20 waiting count
     +0x8800 A2I_SEND0 (payload), +0x8808 A2I_SEND1 (endpoint; store commits)
     +0x8830 I2A_RECV0 (peek), +0x8838 I2A_RECV1 (pop; endpoint low byte,
             pre-pop occupancy in bits 55:52)
   A message is two 64-bit words: the payload and the endpoint in the low byte
   of the second. The four ADT interrupt lines, in order: inbox not empty,
   inbox empty, outbox not empty, outbox empty; all levels. */

#define CPU_CONTROL 0x44
#define RUN (1ull << 4)
#define CPU_CONTROL_HELD (1ull << 5)
#define IDLE_STATUS 0x8000
#define A2I_CONTROL 0x8110
#define I2A_CONTROL 0x8114
#define A2I_SEND0 0x8800
#define A2I_SEND1 0x8808
#define I2A_RECV0 0x8830
#define I2A_RECV1 0x8838
#define CONTROL_ENABLE (1ull)
#define CONTROL_FULL (1ull << 16)
#define CONTROL_EMPTY (1ull << 17)
#define CONTROL_STATUS (CONTROL_FULL | CONTROL_EMPTY | (0xfull << 20))
#define OCCUPANCY_MAX 15

/* SEP frame (payload of an endpoint-0 message; AppleSEPManager::_sendMessageGated):
   service | tag<<8 | opcode<<16 | parameter<<24 | data<<32. */
typedef struct {
    uint8_t service, tag, opcode, parameter;
    uint32_t data;
} HvSepFrame;

static HvSepFrame frame_from(uint64_t payload) {
    HvSepFrame f = {(uint8_t)payload, (uint8_t)(payload >> 8), (uint8_t)(payload >> 16), (uint8_t)(payload >> 24),
                    (uint32_t)(payload >> 32)};
    return f;
}

static uint64_t frame_to(HvSepFrame f) {
    return (uint64_t)f.service | (uint64_t)f.tag << 8 | (uint64_t)f.opcode << 16 | (uint64_t)f.parameter << 24 |
           (uint64_t)f.data << 32;
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The emulated sepOS's catalog, in advertisement order (Stela's os.rs
   with_services: the xART pair, then the keystore, BootPolicy and the
   credential manager). The capacity bytes are, in order, the AP-to-SEP (send)
   and SEP-to-AP (receive) OOL minimum and maximum in SEP pages of 16 KiB. */
#define SVC_XARM 0x10
#define SVC_XARS 0x11
#define SVC_SKS 0x12
#define SVC_PNON 0x13
#define SVC_SCRD 0x0a

typedef struct {
    uint8_t id;
    uint32_t name;
    uint8_t caps[4];
} HvSepSvc;

static const HvSepSvc CATALOG[HV_SEP_NSVC] = {
    {SVC_XARM, 0x7861726du, {2, 2, 2, 2}}, /* "xarm" */
    {SVC_XARS, 0x78617273u, {2, 2, 2, 2}}, /* "xars" */
    {SVC_SKS, 0x736b7300u, {2, 2, 2, 2}},  /* "sks\0" */
    {SVC_PNON, 0x706e6f6eu, {7, 7, 5, 5}}, /* "pnon" */
    {SVC_SCRD, 0x73637264u, {1, 1, 1, 1}}, /* "scrd" */
};

#define SEP_PAGE 0x4000u           /* the SEP page discovery capacities count in */
#define OOL_MAX_BYTES (32u * 1024u * 1024u) /* Stela's ool.rs resource bound */

/* SEPROM opcodes (AppleSEPBooter::bootSEP, _bootAction, generateROMNonce). */
enum {
    ROM_PING = 1,
    ROM_STATUS = 2,
    ROM_GENERATE_NONCE = 3,
    ROM_NONCE_WORD = 4,
    ROM_BOOT_TZ0 = 5,
    ROM_BOOT_IMAGE = 6,
    ROM_SEPART = 7,
    ROM_RESUME = 8,
    ROM_RANDOM = 16,
    ROM_CAPTURE_IBIC = 30,
    ROM_IBIC_WORD = 31,
    ROM_TMM = 36,
    ROM_PATCH = 37,
    ROM_PONG = 101,
    ROM_STATUS_VALUE = 102,
    ROM_NONCE_GENERATED = 103,
    ROM_NONCE_VALUE = 104,
    ROM_TZ0_READY = 105,
    ROM_IMAGE_ACCEPTED = 106, /* _bootAction 0x2d72d68 moves BootStatus to 101 */
    ROM_RANDOM_VALUE = 116,
    ROM_FAILURE = 199, /* the failure report; _bootAction tolerates only data 30 */
    ROM_IMAGE_TAG = 1, /* the 106 reply's tag; the AP ignores it */
};

/* Control opcodes (AppleSEPControl); the tag-0 four are notifications and
   are never answered, every other opcode carries a command-pool tag. */
enum {
    CTL_NOP = 0,
    CTL_OOL_IN_ADDRESS = 2,
    CTL_OOL_OUT_ADDRESS = 3,
    CTL_OOL_IN_LENGTH = 4,
    CTL_OOL_OUT_LENGTH = 5,
    CTL_TTY_IN = 10,
    CTL_SLEEP = 12,
    CTL_WAKE = 13,
    CTL_WAKE_FROM_NAP = 14,
    CTL_NAP_AWAKE = 15, /* SEP-originated: the nap wake word */
    CTL_NAP_OK = 18,
    CTL_NAP = 19,
    CTL_SECURITY_MODE = 20,
    CTL_OS_ACTIVE = 21, /* SEP-originated: the OS is active */
    CTL_SELF_TEST = 24,
    CTL_RELAY_DMA_FIRST = 25,
    CTL_RELAY_DMA_LAST = 32,
    CTL_ERASE_INSTALL = 37,
    CTL_L4_PANIC = 38,
    CTL_SEPOS_PANIC = 39,
    CTL_AP_SLEEP_READY = 42,
    CTL_ENTROPY = 54,
};

/* The keystore's IPC constants (Stela's keystore.rs). */
#define SKS_REPLY_BIT 0x80 /* the reply bit in the request tag */
#define SKS_GET_CAPABILITIES 0x4d
#define SKS_SET_ENVIRONMENT 0x2a
#define SKS_NULL_D_KEY 0x0a
#define SKS_GET_DEVICE_STATE 0x19
#define SKS_CLIENT_TERMINATE 0x1b
#define SKS_FAILURE 0xff
#define SKS_HEADER_V1 72
#define SKS_HEADER_V2 80
#define SKS_VERSION_AT 20
#define SKS_FLAGS_AT 32
#define SKS_STARTUP_ARGUMENT 1ull
#define SKS_ENVIRONMENT_BYTES 1036
#define SKS_UNLOCKED_NO_PASSCODE 0x06 /* keybag_state_no_pin | been_unlocked */

/* BootPolicy's transport (Stela's boot_policy.rs). */
#define PNON_TAG 2
#define PNON_REQUEST_MAGIC 0x42506368u /* "hcPB" */
#define PNON_REPLY_MAGIC "hrPB"
#define PNON_HEADER_BYTES 32
#define PNON_NOT_SUPPORTED 255u
#define PNON_TRANSPORT_FAILURE 1

/* The credential manager's transport (Stela's credentials.rs). */
#define SCRD_TAG 4          /* every ACM request carries this tag */
#define SCRD_REQUEST_BYTES 28
#define SCRD_COMMAND_BYTES 8
#define SCRD_HEAD_BYTES 12
#define SCRD_RESPONSE_VERSION 2
#define SCRD_LARGEST_REQUEST 0x4000
#define SCRD_UNSUPPORTED 0xe00002c7u /* kIOReturnUnsupported */
#define SCRD_GET_SUPPORTED_VERSION 22
#define SCRD_SET_LOGGING_LEVEL 10
#define SCRD_SUPPORTED_VERSION 2
#define SCRD_BAD_PARAMETER -3
/* The credential manager's commands and errors (credentials/acm.rs). */
#define SCRD_CONTEXT_CREATE 1
#define SCRD_CONTEXT_DELETE 2
#define SCRD_VERIFY_POLICY 3
#define SCRD_CONTAINS_CREDENTIAL_TYPE 4
#define SCRD_ADD_CREDENTIAL 5
#define SCRD_REMOVE_CREDENTIAL_BY_TYPE 9
#define SCRD_SET_ENVIRONMENT_VARIABLE 24
#define SCRD_GET_ENVIRONMENT_VARIABLE 25
#define SCRD_HANDLE_EXISTS 18
#define SCRD_EXTERNALIZE_CONTEXT 19
#define SCRD_CONTEXT_CREATE_WITH_TRACKING 36
#define SCRD_HANDLE_EXISTS_WITH_TRACKING 37
#define SCRD_SET_ENVIRONMENT_VARIABLE_EXTENDED 44
#define SCRD_CONTEXT_CREATE_PINNED 52
#define SCRD_NOT_EXTERNALIZED -1
#define SCRD_NO_CONTEXT -2
#define SCRD_POOL_FULL -31
#define SCRD_CREDS_PER_SET 16       /* the model's bound, not ACM's */
#define SCRD_NON_AUTO_SETS 0xc0     /* the pinned-set cap that answers POOL_FULL */
#define SCRD_CRED_PASSCODE_VALIDATED 1u
#define SCRD_CRED_PASSPHRASE 2u
#define SCRD_CRED_HEADER 0x20
#define SCRD_PASSPHRASE_DATA 0x88
#define SCRD_PASSPHRASE_MAX 0x80
#define SCRD_PASSCODE_VALIDATED_DATA 0x1c
#define SCRD_SCOPE_CONTEXT 1u
#define SCRD_ADD_INPUT_MIN 0x34
#define SCRD_TYPE_AND_SCOPE_INPUT 24 /* the handle, a u32 type and a u32 scope */

/* The emulated SEP's machinery: the outbox, the interrupt lines, the SEPROM
   prefix, the shared-memory boot frame, the activation burst and the refusal
   mapping (Stela's firmware.rs error_reply). Replies are computed when the
   message is sent — Stela's fastest-permitted completion, within every
   latency budget the AP-side drivers have — so the pending-request queue,
   the DMA step and their resource bounds are structurally empty here; the
   gates that key off them are kept where Stela has them. */

static void sep_control(HvSep *s, HvSepFrame f);
static void sep_sks(HvSep *s, HvSepFrame f);
static void sep_pnon(HvSep *s, HvSepFrame f);
static void sep_scrd(HvSep *s, HvSepFrame f);

static void sep_fill(uint8_t *buf, size_t n) {
#if defined(__APPLE__)
    arc4random_buf(buf, n);
#else
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)(rand() & 0xff);
#endif
}

static int visible(HvSep *s) { return s->outbox_enabled && s->outbox_count; }

/* The four level lines, as the wrapper drives them (asc.rs update_lines):
   inbox not empty is always low (the inbox is consumed synchronously), inbox
   empty always high, and the outbox pair mirrors visibility. Only changes
   are posted. */
static void sep_update_lines(HvSep *s) {
    int vis = visible(s);
    int want[4] = {0, 1, vis, !vis};
    for (int i = 0; i < 4; i++) {
        if (s->levels[i] != want[i]) {
            s->levels[i] = want[i];
            hv_gicv3_set_irq(s->gic, s->intid + i, want[i]);
        }
    }
}

static void sep_push(HvSep *s, HvSepFrame f) {
    if (s->outbox_count == (int)(sizeof s->outbox / sizeof *s->outbox)) {
        if (s->log) fprintf(stderr, "hengevm: sep: outbox full, dropping reply opcode %u\n", f.opcode);
        return;
    }
    int tail = (s->outbox_head + s->outbox_count) % (int)(sizeof s->outbox / sizeof *s->outbox);
    s->outbox[tail].payload = frame_to(f);
    s->outbox[tail].endpoint = 0; /* SEP messages ride ASC endpoint zero; the service is in the payload */
    s->outbox_count++;
}

/* The catalog entry of an application service ID, or NULL. */
static const HvSepSvc *sep_catalog_find(int id) {
    for (int i = 0; i < HV_SEP_NSVC; i++)
        if (CATALOG[i].id == id) return &CATALOG[i];
    return NULL;
}

/* The out-of-line buffers of a catalog service, created on first use
   (Stela's os.rs buffers/Buffers::new: one entry per service, keyed by its
   catalog ID). */
static HvSepOol *sep_ool(HvSep *s, int id) {
    for (int i = 0; i < HV_SEP_NSVC; i++)
        if (s->ool[i].service == id) return &s->ool[i];
    for (int i = 0; i < HV_SEP_NSVC; i++)
        if (!s->ool[i].service) {
            s->ool[i].service = id;
            return &s->ool[i];
        }
    return NULL;
}

/* One direction of a service's OOL transfer: the region registered by the
   control endpoint must hold `len` bytes (ool.rs Buffer::range/subregion:
   zero-length and over-long extents are refused), and without the SEP's own
   DART the addresses are the guest's physical ones. NULL when the transfer
   cannot run. */
static uint8_t *sep_ool_buf(HvSep *s, int id, int input, uint64_t len) {
    HvSepOol *o = sep_ool(s, id);
    if (!o) return NULL;
    HvSepOolBuf *b = input ? &o->in : &o->out;
    if (!b->valid || !len || len > b->bytes) return NULL;
    return hv_phys_ptr(s->m, b->addr, len);
}

/* The activation burst (os.rs dma: once the shared region is committed):
   OS_ACTIVE, then the catalog in advertisement order, each service's name
   before its capacities. */
static void sep_activate(HvSep *s) {
    if (!s->image_accepted || !s->boot_valid || s->os_active_sent) return;
    s->os_active_sent = 1;
    sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, 0, CTL_OS_ACTIVE, 0, 0});
    for (int i = 0; i < HV_SEP_NSVC; i++) {
        uint32_t caps = (uint32_t)CATALOG[i].caps[0] | (uint32_t)CATALOG[i].caps[1] << 8 |
                        (uint32_t)CATALOG[i].caps[2] << 16 | (uint32_t)CATALOG[i].caps[3] << 24;
        sep_push(s, (HvSepFrame){HV_SEP_SVC_DISCOVERY, 0, 0, CATALOG[i].id, CATALOG[i].name});
        sep_push(s, (HvSepFrame){HV_SEP_SVC_DISCOVERY, 0, 1, CATALOG[i].id, caps});
    }
    if (s->log) fprintf(stderr, "hengevm: sep: sepOS active: OS active and %d catalog advertisements\n", 2 * HV_SEP_NSVC);
}

/* The refusal mapping (firmware.rs error_reply), applied to every message a
   handler will not serve: SEPROM answers its own command failures with the
   199 report; in the active phase a tagged control request gets
   kIOReturnDeviceError, an `xars` operation ENOTSUP, a keystore request its
   failure status and BootPolicy a transport failure; `scrd` answers
   kIOReturnUnsupported. The master instance, notifications, ROM and discovery
   traffic from the AP and unknown services stay silent, for the client's own
   timeout. */
static void sep_refuse(HvSep *s, HvSepFrame f) {
    if (!s->noted_refuse) {
        s->noted_refuse = 1;
        fprintf(stderr, "hengevm: sep: first refusal, service %u opcode %u (image %s)\n", f.service, f.opcode,
                s->image_accepted ? "accepted" : "pending");
    }
    if (!s->image_accepted) {
        if (f.service == HV_SEP_SVC_ROM) sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_FAILURE, 0, f.opcode});
        else if (s->log)
            fprintf(stderr, "hengevm: sep: service %u refused in the ROM phase, left unanswered\n", f.service);
        return;
    }
    switch (f.service) {
    case HV_SEP_SVC_CONTROL:
        if (f.tag) sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, f.opcode, 3, 0});
        break;
    case SVC_XARS:
        if (f.tag) sep_push(s, (HvSepFrame){SVC_XARS, f.tag, 45, 0, 0});
        break;
    case SVC_SKS:
        if (!(f.tag & SKS_REPLY_BIT)) sep_push(s, (HvSepFrame){SVC_SKS, f.tag | SKS_REPLY_BIT, f.opcode, SKS_FAILURE, 0});
        break;
    case SVC_PNON:
        sep_push(s, (HvSepFrame){SVC_PNON, f.tag, PNON_TRANSPORT_FAILURE, 0, 0});
        break;
    case SVC_SCRD:
        sep_push(s, (HvSepFrame){SVC_SCRD, f.tag, 0, 0, SCRD_UNSUPPORTED});
        break;
    default:
        if (s->log)
            fprintf(stderr, "hengevm: sep: service %u opcode %u refused, left unanswered\n", f.service, f.opcode);
        break;
    }
}

/* The SEPROM phase (rom.rs command): PING, STATUS, the nonce pair, RANDOM,
   CAPTURE_IBIC, BOOT_TZ0 and BOOT_IMAGE. Stela answers nothing for BOOT_IMAGE
   in receive() — the acceptance reply belongs to the transfer boundary — and
   Henge's boundary accepts without measuring (Stela IS the SEP), so the 106
   report goes out with the command itself. Everything else is the 199
   failure through sep_refuse. */
static void sep_rom(HvSep *s, HvSepFrame f) {
    if (!s->started) {
        if (s->log) fprintf(stderr, "hengevm: sep: SEPROM command before start\n");
        sep_refuse(s, f);
        return;
    }
    /* Stela refuses every ROM command while image authentication is pending;
       Henge's acceptance is synchronous, so that window does not exist. */
    if (f.service != HV_SEP_SVC_ROM) {
        sep_refuse(s, f);
        return;
    }
    switch (f.opcode) {
    case ROM_PING:
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_PONG, 0, 0});
        return;
    case ROM_STATUS:
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_STATUS_VALUE, 0, (uint32_t)s->state});
        return;
    case ROM_GENERATE_NONCE:
        if (f.parameter || f.data) {
            sep_refuse(s, f);
            return;
        }
        sep_fill(s->nonce, sizeof s->nonce);
        s->nonce_valid = 1;
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_NONCE_GENERATED, 0, 160});
        return;
    case ROM_NONCE_WORD: {
        if (f.data || !s->nonce_valid || f.parameter > 4) {
            sep_refuse(s, f);
            return;
        }
        uint32_t w;
        memcpy(&w, s->nonce + (size_t)f.parameter * 4, 4);
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_NONCE_VALUE, 0, w});
        return;
    }
    case ROM_RANDOM:
        if (f.parameter || f.data) {
            sep_refuse(s, f);
            return;
        } {
            uint32_t w;
            sep_fill((uint8_t *)&w, 4);
            sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_RANDOM_VALUE, 0, w});
        }
        return;
    case ROM_CAPTURE_IBIC:
        if (f.parameter || f.data) {
            sep_refuse(s, f);
            return;
        }
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, 0, 0, ROM_CAPTURE_IBIC}); /* capture-iBIC unsupported */
        return;
    case ROM_BOOT_TZ0:
        if (s->state != 1 || f.data || (f.parameter != 0 && f.parameter != 1)) {
            if (s->log)
                fprintf(stderr, "hengevm: sep: BootTz0 in state %d, type %u, data %u\n", s->state, f.parameter, f.data);
            sep_refuse(s, f);
            return;
        }
        s->state = 2;
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, f.tag, ROM_TZ0_READY, 0, 0});
        return;
    case ROM_BOOT_IMAGE:
        if (s->state != 2) {
            sep_refuse(s, f);
            return;
        }
        if ((f.parameter != 0 && f.parameter != 1) || f.data == 0) {
            sep_refuse(s, f);
            return;
        }
        /* The image region (frame.data << 12) is recorded nowhere: Henge
           measures no IMG4, so there is nothing to authenticate. The
           acceptance reply is Stela's transfer-boundary choice (tag 1, which
           the AP's ROM handler ignores). */
        s->image_accepted = 1;
        if (s->log)
            fprintf(stderr, "hengevm: sep: boot image at %llx accepted (type %u), 106 sent\n",
                    (unsigned long long)((uint64_t)f.data << 12), f.parameter);
        sep_push(s, (HvSepFrame){HV_SEP_SVC_ROM, ROM_IMAGE_TAG, ROM_IMAGE_ACCEPTED, 0, 0});
        return;
    default:
        if (s->log) fprintf(stderr, "hengevm: sep: ROM opcode %u not modelled\n", f.opcode);
        sep_refuse(s, f);
        return;
    }
}

/* The shared-memory boot frame (shared.rs Region::from_message): service
   0xfe, tag 0, a 16-bit page count across opcode/parameter and the base in
   data. Stela validates the directory layout at its DMA step; Henge records
   the region unvalidated and activates. */
static void sep_boot(HvSep *s, HvSepFrame f) {
    if (f.tag != 0) {
        sep_refuse(s, f);
        return;
    }
    uint32_t pages = (uint32_t)f.opcode | (uint32_t)f.parameter << 8;
    if (!pages || !f.data) {
        if (s->log) fprintf(stderr, "hengevm: sep: shared-memory frame with zero pages or address\n");
        sep_refuse(s, f);
        return;
    }
    s->boot_valid = 1;
    s->boot_addr = (uint64_t)f.data << 12;
    s->boot_bytes = (uint64_t)pages << 12;
    if (s->log)
        fprintf(stderr, "hengevm: sep: shared region %llx/%llu bytes\n", (unsigned long long)s->boot_addr,
                (unsigned long long)s->boot_bytes);
    sep_activate(s);
}

/* One message from the AP (asc.rs send -> firmware.receive). */
static void sep_receive(HvSep *s, HvSepFrame f) {
    if (!s->noted_frame) {
        s->noted_frame = 1;
        fprintf(stderr, "hengevm: sep: first message from the AP, service %u opcode %u\n", f.service, f.opcode);
    }
    if (s->log)
        fprintf(stderr, "hengevm: sep: message service %u tag %u opcode %u param %u data %08llx\n", f.service, f.tag,
                f.opcode, f.parameter, (unsigned long long)f.data);
    if (!s->image_accepted) {
        sep_rom(s, f); /* every service passes SEPROM's command gate */
        sep_update_lines(s);
        return;
    }
    switch (f.service) {
    case HV_SEP_SVC_BOOT:
        sep_boot(s, f);
        break;
    case HV_SEP_SVC_CONTROL:
        sep_control(s, f);
        break;
    case SVC_XARM:
        /* The master instance only ever carries replies to SEP-initiated
           operations, and this SEP initiates none (xart.rs serve). */
        if (s->log) fprintf(stderr, "hengevm: sep: xarm master reply with no outstanding request\n");
        break;
    case SVC_XARS:
        sep_refuse(s, f); /* every xART operation is ENOTSUP in this iteration */
        break;
    case SVC_SKS:
    case SVC_PNON:
    case SVC_SCRD:
        /* Application services: only once sepOS reported active and awake
           (os.rs receive's gates). */
        if (!s->os_active_sent || s->power) {
            sep_refuse(s, f);
            break;
        }
        if (f.service == SVC_SKS)
            sep_sks(s, f);
        else if (f.service == SVC_PNON)
            sep_pnon(s, f);
        else
            sep_scrd(s, f);
        break;
    default:
        sep_refuse(s, f); /* ROM, discovery from the AP and unknown services: silent */
        break;
    }
    sep_update_lines(s);
}

/* The active sepOS: the control endpoint, the three application services,
   the ASC registers and the device lifecycle. */

/* The control endpoint (Stela's os.rs control over control.rs's Request):
   the gates, the tag discipline, the power lifecycle and the OOL
   registration prefix. Refusals flow through sep_refuse, which answers a
   tagged request with kIOReturnDeviceError and leaves tag-0 traffic silent
   for the client's own timeout. */
static void sep_control(HvSep *s, HvSepFrame f) {
    if (!s->os_active_sent) {
        sep_refuse(s, f); /* before sepOS mapped its shared memory */
        return;
    }
    /* Stela also refuses control traffic while a shared-memory remap is
       pending; Henge records the region synchronously, so that window does
       not exist. */
    int op = f.opcode;
    int known = op == CTL_NOP || (op >= CTL_OOL_IN_ADDRESS && op <= CTL_OOL_OUT_LENGTH) || op == CTL_TTY_IN ||
                op == CTL_SLEEP || op == CTL_WAKE || op == CTL_WAKE_FROM_NAP || op == CTL_NAP_OK || op == CTL_NAP ||
                op == CTL_SECURITY_MODE || op == CTL_SELF_TEST || (op >= CTL_RELAY_DMA_FIRST && op <= CTL_RELAY_DMA_LAST) ||
                op == CTL_ERASE_INSTALL || op == CTL_L4_PANIC || op == CTL_SEPOS_PANIC || op == CTL_AP_SLEEP_READY ||
                op == CTL_ENTROPY;
    /* The four tag-0 notifications; every other request carries a
       command-pool tag and waits for its reply. */
    int notif = op == CTL_WAKE_FROM_NAP || op == CTL_NAP_OK || op == CTL_NAP || op == CTL_AP_SLEEP_READY;
    if (!known || notif == (f.tag != 0)) {
        sep_refuse(s, f); /* outside the recovered ABI, or the tag discipline is broken */
        return;
    }
    if (s->power && op != CTL_WAKE && op != CTL_WAKE_FROM_NAP) {
        sep_refuse(s, f); /* the SEP sleeps or naps */
        return;
    }
    switch (op) {
    case CTL_NOP:
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, 0}); /* Success */
        return;
    case CTL_OOL_IN_ADDRESS:
    case CTL_OOL_OUT_ADDRESS:
    case CTL_OOL_IN_LENGTH:
    case CTL_OOL_OUT_LENGTH: {
        /* Stela refuses OOL registration while the owner has pending service
           requests; Henge serves synchronously, so none can be pending. */
        const HvSepSvc *svc = sep_catalog_find(f.parameter);
        if (!svc) {
            sep_refuse(s, f); /* the parameter names no catalog service */
            return;
        }
        int input = op == CTL_OOL_IN_ADDRESS || op == CTL_OOL_IN_LENGTH;
        int length = op == CTL_OOL_IN_LENGTH || op == CTL_OOL_OUT_LENGTH;
        if (length) {
            /* endpoint.rs accepts: the length must lie within the advertised
               page range of the direction (send: caps 0/1, receive: 2/3). */
            uint64_t lo = (uint64_t)svc->caps[input ? 0 : 2] * SEP_PAGE;
            uint64_t hi = (uint64_t)svc->caps[input ? 1 : 3] * SEP_PAGE;
            if (!hi || f.data < lo || f.data > hi) {
                sep_refuse(s, f);
                return;
            }
        }
        HvSepOol *o = sep_ool(s, f.parameter); /* get-or-insert, keyed by the owner */
        if (!o) {
            sep_refuse(s, f);
            return;
        }
        HvSepOolBuf *b = input ? &o->in : &o->out;
        if (length) {
            if (!f.data || f.data > OOL_MAX_BYTES || b->pending) {
                sep_refuse(s, f); /* zero, over the bound, or already awaiting an address */
                return;
            }
            b->pending = f.data;
        } else {
            if (!b->pending || !f.data) {
                sep_refuse(s, f); /* the address arrived before its length, or is zero */
                return;
            }
            b->addr = (uint64_t)f.data << 12;
            b->bytes = b->pending;
            b->valid = 1;
            b->pending = 0;
        }
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, 0});
        return;
    }
    case CTL_SLEEP:
        s->power = 1; /* Asleep */
        s->sleep_kind = f.parameter;
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, 0});
        return;
    case CTL_WAKE:
        if (s->power != 1) {
            sep_refuse(s, f); /* wake without a preceding sleep */
            return;
        }
        s->power = 0;
        s->ap_sleep_ready = 0;
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, 0});
        return;
    case CTL_NAP:
        s->power = 2; /* Napping; no reply — the AP marks it napping itself */
        return;
    case CTL_WAKE_FROM_NAP:
        if (s->power != 2) {
            sep_refuse(s, f);
            return;
        }
        s->power = 0;
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, 0, CTL_NAP_AWAKE, 0, 0});
        return;
    case CTL_NAP_OK:
        sep_refuse(s, f); /* the SEP never asked to nap */
        return;
    case CTL_AP_SLEEP_READY:
        s->ap_sleep_ready = 1; /* no reply */
        return;
    case CTL_SECURITY_MODE:
        /* production | secure << 1: the retail iPad's fuses. */
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, 3});
        return;
    case CTL_ERASE_INSTALL:
        /* Stela erases the xART store's anti-replay state; this SEP keeps no
           store, so the acknowledgement stands alone. */
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, 0});
        return;
    case CTL_ENTROPY: {
        uint32_t w;
        sep_fill((uint8_t *)&w, 4);
        sep_push(s, (HvSepFrame){HV_SEP_SVC_CONTROL, f.tag, op, 0, w});
        return;
    }
    default:
        /* SelfTest, console input, relay DMA and the panic requests: all
           refused, as on hardware whose sepOS declines them. */
        sep_refuse(s, f);
        return;
    }
}

/* Writes `n` bytes into a service's SEP-to-AP OOL region and marks the guest
   pages dirty — the SEP has no DART of its own, and hv_dma_written is how
   Henge tracks device writes into guest RAM. NULL when the region cannot
   hold them or the address is not guest RAM. */
static uint8_t *sep_ool_write(HvSep *s, int id, uint64_t n) {
    HvSepOol *o = sep_ool(s, id);
    if (!o) return NULL;
    HvSepOolBuf *b = &o->out;
    if (!b->valid || !n || n > b->bytes) return NULL;
    uint8_t *p = hv_phys_ptr(s->m, b->addr, n);
    if (p) hv_dma_written(s->m, b->addr, n);
    return p;
}

/* ------------------------------------------------------------------ sks */

/* Whether a handle is all one byte (the null and the global handle). */
static int handle_is(const uint8_t *h, int byte) {
    for (int i = 0; i < 16; i++)
        if (h[i] != (uint8_t)byte) return 0;
    return 1;
}

/* The context pool slot of a handle, or -1 (acm.rs position/find). */
static int sk_acm_find(HvSep *s, const uint8_t handle[16]) {
    for (int i = 0; i < HV_SEP_ACM_SETS; i++)
        if (s->acm_sets[i].in_use && !memcmp(s->acm_sets[i].handle, handle, 16)) return i;
    return -1;
}

/* Stela's credentials::Link against the context pool, as the keybag verify's
   callbacks (acm.rs Link impl): the secret's ACM context must exist; its
   passphrase is the newest entered credential's; a finished verify grants
   the context its PasscodeValidated credential. */
static int sk_kb_exists(void *ctx, const uint8_t context[16]) {
    HvSep *s = ctx;
    return !handle_is(context, 0) && sk_acm_find(s, context) >= 0;
}

static int sk_kb_passphrase(void *ctx, const uint8_t context[16], uint8_t *out, size_t outcap,
                            size_t *outlen) {
    HvSep *s = ctx;
    int at = sk_acm_find(s, context);
    if (at < 0) return -1; /* the ACM secret names no context */
    const HvSepAcmSet *set = &s->acm_sets[at];
    for (int i = set->cred_count; i-- > 0;) { /* the newest PassphraseEntered */
        const HvSepCred *c = &set->creds[i];
        if (c->kind != SCRD_CRED_PASSPHRASE) continue;
        uint32_t n = le32(c->data + 4); /* the data's length word */
        if (n > outcap) return -1;
        memcpy(out, c->data + 8, n);
        *outlen = n;
        return 0;
    }
    return -1; /* the context holds no entered passphrase */
}

static int sk_kb_passcode_validated(HvSep *s, const uint8_t context[16]) {
    int at = sk_acm_find(s, context);
    if (at < 0) return -1; /* deleted before the verify ended */
    HvSepAcmSet *set = &s->acm_sets[at];
    int w = 0;
    for (int i = 0; i < set->cred_count; i++)
        if (set->creds[i].kind != SCRD_CRED_PASSCODE_VALIDATED) set->creds[w++] = set->creds[i];
    set->cred_count = w;
    if (set->cred_count >= HV_SEP_ACM_CREDS_PER_SET) {
        memmove(&set->creds[0], &set->creds[1], sizeof set->creds[0] * (HV_SEP_ACM_CREDS_PER_SET - 1));
        set->cred_count--;
    }
    set->creds[set->cred_count].kind = SCRD_CRED_PASSCODE_VALIDATED;
    memset(set->creds[set->cred_count].data, 0, SCRD_PASSCODE_VALIDATED_DATA);
    set->creds[set->cred_count].len = SCRD_PASSCODE_VALIDATED_DATA;
    set->cred_count++;
    return 0;
}

/* The keybag store's entropy callback: fresh bytes, as everywhere here. */
static void sk_kb_fill(void *ctx, uint8_t *buf, size_t n) {
    (void)ctx;
    sep_fill(buf, n);
}

/* The commands the keybag store recognizes (keystore/keybag.rs
   recognizes): create, copy, load, unload, UUID, lock state, secret change,
   the system-bag maker, the device-state transitions and verify. */
static int sks_keybag_command(uint8_t command) {
    switch (command) {
    case 0x01:
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07:
    case 0x0d:
    case 0x18:
    case 0x21:
        return 1;
    default:
        return 0;
    }
}

/* The sks reply assembler (keystore.rs reply_message): the request's prefix
   (its length, header and variant), then the fields, with the digest
   recomputed over the reply; written through the OOL region, then the reply
   frame. The prefix is at most 88 bytes and the fields at most a keybag
   copy's blob, so the assembly is bounded. */
static void sep_sks_reply(HvSep *s, HvSepFrame f, const uint8_t *prefix, size_t plen,
                          const uint8_t *fields, size_t fields_len) {
    uint8_t rep[88 + SEP_KB_REPLY_MAX + 8];
    uint8_t digest[32];
    if (plen + fields_len > sizeof rep) {
        sep_refuse(s, f);
        return;
    }
    memcpy(rep, prefix, plen);
    memcpy(rep + plen, fields, fields_len);
    sep_sha256(rep + SKS_VERSION_AT, plen + fields_len - SKS_VERSION_AT, digest);
    memcpy(rep + 4, digest, 16);
    uint8_t *out = sep_ool_write(s, SVC_SKS, plen + fields_len);
    if (!out) {
        sep_refuse(s, f); /* the reply does not fit the registered buffer */
        return;
    }
    memcpy(out, rep, plen + fields_len);
    sep_push(s, (HvSepFrame){SVC_SKS, f.tag | SKS_REPLY_BIT, f.opcode, 0,
                             (uint32_t)(plen + fields_len) << 16});
}

/* The keystore IPC field cursor (keystore.rs Fields): reads advance through
   the message and stop at its end; `err` latches the first overrun. */
typedef struct {
    const uint8_t *bytes;
    size_t at, len;
    int err;
} SkFields;

static uint32_t sk_word(SkFields *f) {
    if (f->err || f->at + 4 > f->len) {
        f->err = 1;
        return 0;
    }
    uint32_t v = le32(f->bytes + f->at);
    f->at += 4;
    return v;
}

static uint64_t sk_lword(SkFields *f) {
    if (f->err || f->at + 8 > f->len) {
        f->err = 1;
        return 0;
    }
    uint64_t v = (uint64_t)le32(f->bytes + f->at) | (uint64_t)le32(f->bytes + f->at + 4) << 32;
    f->at += 8;
    return v;
}

/* A length-prefixed blob rounded up to four bytes: the cursor covers the
   whole padded extent, the slice the first `length` bytes. */
static const uint8_t *sk_blob(SkFields *f, size_t *bytes) {
    if (f->err) return NULL;
    uint32_t length = sk_word(f);
    size_t padded = ((size_t)length + 3) & ~(size_t)3;
    if (f->at + padded > f->len) {
        f->err = 1;
        return NULL;
    }
    *bytes = length;
    const uint8_t *p = f->bytes + f->at;
    f->at += padded;
    return p;
}

static int sk_end(SkFields *f) {
    if (f->err) return 0;
    if (f->at == f->len) return 1;
    f->err = 1; /* bytes after the fields */
    return 0;
}

/* The DER encoder of the device-state dictionary (dictionary.rs): a SET of
   SEQUENCEs, each a UTF8String key and its value, in key order. Only
   fixed-size, internally authored fields reach it, so lengths stay short
   form. */
static size_t der_tagged(uint8_t *out, uint8_t tag, const uint8_t *bytes, size_t n) {
    size_t at = 0;
    out[at++] = tag;
    if (n >= 128) out[at++] = 0x81;
    out[at++] = (uint8_t)n;
    memcpy(out + at, bytes, n);
    return at + n;
}

static size_t der_number(uint8_t *out, uint8_t value) {
    if (value < 128) return der_tagged(out, 2, &value, 1);
    uint8_t padded[2] = {0, value};
    return der_tagged(out, 2, padded, 2);
}

/* The state dictionary GET_DEVICE_STATE answers (keystore.rs device_state):
   every keybag but a loaded user keybag reports unlocked without a
   passcode, so `ss` is the bag's state (6 with none loaded) and the rest
   are zero. */
static size_t sk_device_state(uint32_t state, uint8_t *out) {
    static const struct {
        const char *key;
        uint8_t len;
    } entries[] = {{"sas", 3}, {"sb", 2},   {"sbo", 3},  {"sfa", 3}, {"sfao", 4},
                   {"sgpe", 4}, {"sgs", 3}, {"sls", 3},  {"sms", 3}, {"srcd", 4}};
    size_t at = 0;
    for (size_t i = 0; i < sizeof entries / sizeof *entries; i++) {
        uint8_t pair[16]; /* tagged(12, key) + number: at most 6 + 3 bytes */
        size_t pn = der_tagged(pair, 12, (const uint8_t *)entries[i].key, entries[i].len);
        pn += der_number(pair + pn, 0);
        at += der_tagged(out + at, 0x30, pair, pn); /* one SEQUENCE per entry */
    }
    uint8_t pair[16];
    size_t pn = der_tagged(pair, 12, (const uint8_t *)"ss", 2);
    pn += der_number(pair + pn, (uint8_t)state);
    at += der_tagged(out + at, 0x30, pair, pn);
    /* the SET header: short form below 128 bytes, one 0x81 byte at or above */
    if (at < 128) {
        memmove(out + 1, out, at);
        out[0] = 0x31;
        out[1] = (uint8_t)at;
        return at + 1;
    }
    memmove(out + 2, out, at);
    out[0] = 0x31;
    out[1] = 0x81;
    out[2] = (uint8_t)at;
    return at + 2;
}

/* The keystore service (keystore.rs serve): the startup trio, the device
   state, the client termination, the user keybags (sep_keybag.c) and
   PERFORM_OPERATION (0x22, the system keys of sep_keys.c). Volume keys are
   still refused — the guest disk carries no FileVault. Keybag commands the
   store does not serve refuse with the keystore's own failure status,
   exactly what a no-SEP guest sees for those commands. */
static void sep_sks(HvSep *s, HvSepFrame f) {
    if (f.tag & SKS_REPLY_BIT) return; /* the AP's own replies: silence */
    if (s->kb_deferred.active) {
        /* Stela's begin(): a request that arrives during a derivation is
           unanswerable; the SEP keeps stepping and answers nothing else
           until it ends. */
        if (s->log)
            fprintf(stderr, "hengevm: sep: sks request during a derivation, left unanswered\n");
        return;
    }
    if (f.parameter || (f.data & 0xffff)) {
        sep_refuse(s, f); /* the call flags must be zero */
        return;
    }
    uint8_t command = f.tag & 0x7f;
    if (command != SKS_GET_CAPABILITIES && command != SKS_SET_ENVIRONMENT && command != SKS_NULL_D_KEY &&
        command != SKS_GET_DEVICE_STATE && command != SKS_CLIENT_TERMINATE && command != 0x22 &&
        !sks_keybag_command(command)) {
        sep_refuse(s, f);
        return;
    }
    size_t len = f.data >> 16;
    uint8_t *buf = len >= 24 ? sep_ool_buf(s, SVC_SKS, 1, len) : NULL;
    if (!buf) {
        sep_refuse(s, f); /* the request is not where its frame says */
        return;
    }
    /* Message::parse: the 72-byte v1 / 80-byte v2 header pair, the zero
       flags word, and the truncated SHA-256 over everything from the
       version on. */
    size_t header = le32(buf);
    uint32_t version = le32(buf + SKS_VERSION_AT);
    if (!((version == 1 && header == SKS_HEADER_V1) || (version == 2 && header == SKS_HEADER_V2))) {
        sep_refuse(s, f);
        return;
    }
    size_t body = 4 + header;
    if (len < body + 4 || le32(buf + SKS_FLAGS_AT)) {
        sep_refuse(s, f);
        return;
    }
    uint8_t digest[32];
    sep_sha256(buf + SKS_VERSION_AT, len - SKS_VERSION_AT, digest);
    if (memcmp(digest, buf + 4, 16)) {
        sep_refuse(s, f);
        return;
    }
    uint32_t variant = le32(buf + body);
    if (sks_keybag_command(command)) {
        /* The user keybags (sep_keybag.c): the layout and digest checked
           above are Stela's Message::parse, and the fields the store reads
           start after the variant — the session word included, as the
           store's own codecs consume it. */
        if (!s->kb_ready) {
            sep_refuse(s, f); /* Stela: "SEP keystore requires provisioned machine roots" */
            return;
        }
        SepKbLink link = {sk_kb_exists, sk_kb_passphrase, s};
        SepKbOutcome out;
        memset(&out, 0, sizeof out);
        memset(&s->kb_deferred.pending, 0, sizeof s->kb_deferred.pending);
        SepKbStatus st = sep_keybags_request(&s->kb, command, variant, buf + body + 4,
                                             len - (body + 4), &link, &s->kb_deferred.pending, &out);
        if (st == SEP_KB_REFUSE) {
            sep_keybags_pending_free(&s->kb_deferred.pending);
            sep_refuse(s, f);
            return;
        }
        if (st == SEP_KB_BAD_PASSCODE) {
            /* keybag_refusal: a wrong passcode answers its own status. */
            sep_keybags_pending_free(&s->kb_deferred.pending);
            sep_push(s, (HvSepFrame){SVC_SKS, f.tag | SKS_REPLY_BIT, f.opcode, SEP_KB_BAD_PASSCODE_STATUS, 0});
            return;
        }
        if (out.derived) {
            /* Stela's Deferred: the frame and the prefix are kept while the
               passcode KEK derives one slice per tick from hv_sep_poll; no
               other sks request is answered until it ends. */
            s->kb_deferred.active = 1;
            s->kb_deferred.payload = frame_to(f);
            memcpy(s->kb_deferred.prefix, buf, body + 4);
            s->kb_deferred.plen = body + 4;
            if (s->log)
                fprintf(stderr, "hengevm: sep: keybag command %u deferred, deriving\n", command);
            return;
        }
        /* The grant of a completed verify applies before the reply
           (keystore.rs serve's grant step). */
        uint8_t grant[16];
        if (sep_keybags_take_grant(&s->kb, grant) && !sk_kb_passcode_validated(s, grant)) {
            sep_refuse(s, f);
            return;
        }
        sep_sks_reply(s, f, buf, body + 4, out.fields, out.fields_len);
        return;
    }
    SkFields fields = {buf, body + 4, len, 0};
    uint8_t rf[512]; /* the reply's fields (PERFORM_OPERATION can return large blobs) */
    size_t rfn = 0;
    int ok = 1;
    if (command == 0x22) {
        /* PERFORM_OPERATION: system key operations (Stela's system_key.rs).
           Fields: session(lword), handle(word), transport_operation(word), blob.
           The blob is a DER SET of SEQUENCE { UTF8 key, value } pairs. */
        if (variant != 0) ok = 0;
        sk_lword(&fields); /* the session */
        uint32_t handle = sk_word(&fields);
        uint32_t transport_operation = sk_word(&fields);
        size_t blobn;
        const uint8_t *blob = sk_blob(&fields, &blobn);
        if (!blob || !sk_end(&fields)) ok = 0;
        if (ok) {
            /* PUBLIC_HANDLE is u32::MAX; only operations 0 and 2 are allowed. */
            if (handle != 0xffffffffu || (transport_operation != 0 && transport_operation != 2)) {
                ok = 0;
            }
        }
        if (ok && !s->roots_valid)
            ok = 0; /* Stela: "SEP keystore requires provisioned machine roots" */
        if (ok) {
            /* The blob is the DER SET; sep_keys.c parses it and runs the
               operation (sep_keys_operation covers Stela's operation() and
               keys.perform()). The seed is this call's fresh entropy, exactly
               what Stela's keystore hands to create. */
            uint8_t seed[32];
            sep_fill(seed, sizeof seed);
            uint8_t result[SEP_KEYS_RESULT_MAX];
            size_t rn;
            if (sep_keys_operation(variant, transport_operation, s->system_key_root, blob, blobn,
                                   seed, &s->keys, result, sizeof result, &rn))
                ok = 0;
            else {
                /* keystore.rs serve: le32(result.len) || result, padded to 4. */
                size_t total = 4 + rn;
                rf[0] = (uint8_t)rn;
                rf[1] = (uint8_t)(rn >> 8);
                rf[2] = (uint8_t)(rn >> 16);
                rf[3] = (uint8_t)(rn >> 24);
                memcpy(rf + 4, result, rn);
                memset(rf + total, 0, (4 - (total & 3)) & 3);
                rfn = total + ((4 - (total & 3)) & 3);
            }
        }
    } else if (command == SKS_GET_DEVICE_STATE) {
        sk_lword(&fields); /* the session */
        uint32_t handle_word = sk_word(&fields); /* the handle, interpreted below */
        if (variant == 1) {
            size_t blobn;
            sk_blob(&fields, &blobn);
        } else if (variant != 0) {
            ok = 0;
        }
        sk_word(&fields); /* the flags */
        if (!sk_end(&fields)) ok = 0;
        if (ok) {
            /* A loaded user keybag answers with its own lock state; with
               none loaded the bag-less answer is unlocked without a
               passcode (keystore.rs device_state). */
            uint32_t state = SKS_UNLOCKED_NO_PASSCODE, kb_state = 0;
            if (s->kb_ready && sep_keybags_state(&s->kb, (int32_t)handle_word, &kb_state) == 0)
                state = kb_state;
            uint8_t dict[128];
            size_t sn = sk_device_state(state, dict);
            rf[0] = (uint8_t)sn;
            rf[1] = (uint8_t)(sn >> 8);
            rf[2] = (uint8_t)(sn >> 16);
            rf[3] = (uint8_t)(sn >> 24);
            memcpy(rf + 4, dict, sn);
            rfn = 4 + sn;
            while (rfn % 4) rf[rfn++] = 0;
        }
    } else if (command == SKS_CLIENT_TERMINATE) {
        if (variant != 1) ok = 0;
        sk_lword(&fields);
        if (!sk_end(&fields)) ok = 0;
        if (ok) {
            memset(rf, 0, 20);
            rf[16] = rf[17] = rf[18] = rf[19] = 0xff; /* the kernel's starting state, -1 */
            rfn = 20;
        }
    } else {
        /* the startup trio: variant zero and the kernel's u64 argument */
        if (variant != 0) ok = 0;
        if (ok && sk_lword(&fields) != SKS_STARTUP_ARGUMENT) ok = 0;
        if (command == SKS_NULL_D_KEY) {
            if (!sk_end(&fields)) ok = 0; /* the reply is the variant alone */
        } else {
            size_t blobn;
            const uint8_t *blob = sk_blob(&fields, &blobn);
            if (!blob || !sk_end(&fields)) ok = 0;
            if (ok && command == SKS_GET_CAPABILITIES) {
                if (blobn) ok = 0; /* the capability query carries no blob */
                else {
                    memset(rf, 0, 12);
                    rf[0] = 2; /* the highest IPC header version, u64 */
                    rfn = 12;
                }
            } else if (ok) {
                /* SET_ENVIRONMENT: 1036 bytes, version 1 at word 0, a mode
                   of 4 or 6 at word 8, zero beyond. Nothing persists here. */
                if (blobn != SKS_ENVIRONMENT_BYTES || le32(blob) != 1) ok = 0;
                else {
                    uint32_t mode = le32(blob + 8);
                    if (mode != 4 && mode != 6) ok = 0;
                    else
                        for (size_t i = 12; i < blobn && ok; i++)
                            if (blob[i]) ok = 0;
                }
            }
        }
    }
    if (!ok || fields.err) {
        sep_refuse(s, f);
        return;
    }
    sep_sks_reply(s, f, buf, body + 4, rf, rfn);
}

/* One slice of the deferred derivation (keystore.rs resume): step it, and
   once it completes apply the verify's grant and answer from the stored
   prefix — or the refusal, a wrong passcode with its own status. */
static void sep_kbd_resume(HvSep *s) {
    HvSepFrame f = frame_from(s->kb_deferred.payload);
    SepKbOutcome out;
    memset(&out, 0, sizeof out);
    int r = sep_keybags_step(&s->kb, &s->kb_deferred.pending, &out);
    if (r == 0) return; /* another slice next tick */
    size_t plen = s->kb_deferred.plen;
    uint8_t prefix[88];
    memcpy(prefix, s->kb_deferred.prefix, plen);
    s->kb_deferred.active = 0;
    s->kb_deferred.plen = 0;
    if (r != 1 || out.status != SEP_KB_OK) {
        /* keybag_refusal: a wrong passcode answers its own status. */
        uint8_t parameter = out.status == SEP_KB_BAD_PASSCODE ? SEP_KB_BAD_PASSCODE_STATUS : SKS_FAILURE;
        sep_push(s, (HvSepFrame){SVC_SKS, f.tag | SKS_REPLY_BIT, f.opcode, parameter, 0});
        sep_keybags_pending_free(&s->kb_deferred.pending);
        return;
    }
    uint8_t grant[16];
    if (sep_keybags_take_grant(&s->kb, grant) && !sk_kb_passcode_validated(s, grant)) {
        sep_push(s, (HvSepFrame){SVC_SKS, f.tag | SKS_REPLY_BIT, f.opcode, SKS_FAILURE, 0});
        sep_keybags_pending_free(&s->kb_deferred.pending);
        return;
    }
    sep_sks_reply(s, f, prefix, plen, out.fields, out.fields_len);
    sep_keybags_pending_free(&s->kb_deferred.pending);
}

/* ------------------------------------------------------------------ pnon */

/* BootPolicy (boot_policy.rs): the transport gate and the libbootpolicy
   header check, then the not-supported answer. No nonce store, no local
   policy and no booted OS type are modeled, so every well-formed command
   gets the bare "hrPB" header with result 255 and a 32-byte delivery. */
static void sep_pnon(HvSep *s, HvSepFrame f) {
    if (f.tag != PNON_TAG || f.opcode || f.parameter || f.data < PNON_HEADER_BYTES) {
        sep_refuse(s, f); /* not the kernel's tag-2 command */
        return;
    }
    uint8_t *in = sep_ool_buf(s, SVC_PNON, 1, PNON_HEADER_BYTES);
    if (!in) {
        sep_refuse(s, f);
        return;
    }
    if (le32(in) != PNON_REQUEST_MAGIC) {
        sep_refuse(s, f); /* the header is not libbootpolicy's */
        return;
    }
    for (int i = 8; i < PNON_HEADER_BYTES; i++)
        if (in[i]) {
            sep_refuse(s, f);
            return;
        }
    uint8_t reply[PNON_HEADER_BYTES];
    memset(reply, 0, sizeof reply);
    reply[0] = 'h';
    reply[1] = 'r';
    reply[2] = 'P';
    reply[3] = 'B';
    reply[4] = 0xff; /* PNON_NOT_SUPPORTED, u32 LE */
    uint8_t *out = sep_ool_write(s, SVC_PNON, PNON_HEADER_BYTES);
    if (!out) return; /* the answer is dropped once its bytes cannot be written */
    memcpy(out, reply, sizeof reply);
    sep_push(s, (HvSepFrame){SVC_PNON, f.tag, 0, 0, PNON_HEADER_BYTES});
}

/* ------------------------------------------------------------------ scrd */

/* The credential manager (credentials.rs over credentials/acm.rs): the ACM
   transport with its response head, and the commands this SEP models — the
   version query, the logging level, the context lifecycle (create, delete,
   externalize, handle queries), the credential add/contains/remove, and
   the context pool the keybag verify's Link reads. Everything else is
   Unmodeled and answers with the head alone and kIOReturnUnsupported. */

/* acm.rs find(): the null handle is bad, a handle in no set has no context,
   and a found set becomes the pool's most recent. Returns the slot, or the
   negative acm status. */
static int sk_acm_usable(HvSep *s, const uint8_t handle[16]) {
    if (handle_is(handle, 0)) return SCRD_BAD_PARAMETER;
    int at = sk_acm_find(s, handle);
    if (at < 0) return SCRD_NO_CONTEXT;
    s->acm_uses++;
    s->acm_sets[at].used_at = s->acm_uses;
    return at;
}

static void sep_scrd(HvSep *s, HvSepFrame f) {
    uint32_t length = (uint32_t)f.opcode | (uint32_t)f.parameter << 8;
    if (f.tag != SCRD_TAG || length < SCRD_REQUEST_BYTES + SCRD_COMMAND_BYTES || length > SCRD_LARGEST_REQUEST) {
        sep_refuse(s, f); /* not an ACM command */
        return;
    }
    uint8_t *in = sep_ool_buf(s, SVC_SCRD, 1, length);
    if (!in) {
        sep_refuse(s, f);
        return;
    }
    uint8_t head[SCRD_HEAD_BYTES];
    memset(head, 0, sizeof head);
    head[0] = SCRD_RESPONSE_VERSION;
    head[2] = SCRD_HEAD_BYTES; /* the head's own length, u16 LE */
    memcpy(head + 4, in + 4, 4);
    const uint8_t *cmd = in + SCRD_REQUEST_BYTES;
    if (memcmp(cmd, "DRCS", 4)) {
        uint8_t *out = sep_ool_write(s, SVC_SCRD, SCRD_HEAD_BYTES);
        if (!out) return;
        memcpy(out, head, SCRD_HEAD_BYTES);
        sep_push(s, (HvSepFrame){SVC_SCRD, f.tag, SCRD_HEAD_BYTES, 0, SCRD_UNSUPPORTED});
        return;
    }
    uint8_t command = cmd[4], argument = cmd[5], version = cmd[7];
    size_t inputn = length - (SCRD_REQUEST_BYTES + SCRD_COMMAND_BYTES);
    uint8_t served[SEP_ACM_VERIFY_REPLY_MAX]; /* a verify policy's answer is the largest */
    size_t servedn = 0;
    int unmodeled = 0, acm = 0; /* the acm status: 0 is success, errors are negative */
    switch (command) {
    case SCRD_GET_SUPPORTED_VERSION:
        if (inputn != 1) acm = SCRD_BAD_PARAMETER;
        else {
            served[0] = SCRD_SUPPORTED_VERSION;
            servedn = 1;
        }
        break;
    case SCRD_SET_LOGGING_LEVEL:
        s->acm_logging = argument;
        break;
    case SCRD_CONTEXT_CREATE:
    case SCRD_CONTEXT_CREATE_WITH_TRACKING:
    case SCRD_CONTEXT_CREATE_PINNED: {
        /* acm.rs create(): the session UID is kept by nobody here, the
           pinned-set cap refuses, a fresh handle is drawn against the pool,
           and a full pool gives way to its least recently used
           auto-disposable set. */
        if (inputn != 4) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        int non_auto = command == SCRD_CONTEXT_CREATE_PINNED;
        int pinned = 0, used = 0, oldest = -1, slot = -1;
        for (int i = 0; i < HV_SEP_ACM_SETS; i++) {
            if (!s->acm_sets[i].in_use) {
                if (slot < 0) slot = i;
                continue;
            }
            used++;
            if (s->acm_sets[i].non_auto_disposable) {
                pinned++;
            } else if (oldest < 0 || s->acm_sets[i].used_at < s->acm_sets[oldest].used_at) {
                oldest = i;
            }
        }
        if (non_auto && pinned >= SCRD_NON_AUTO_SETS) {
            acm = SCRD_POOL_FULL;
            break;
        }
        int fresh = 0;
        for (int tries = 0; tries < 8 && !fresh; tries++) {
            sep_fill(served, 16);
            if (handle_is(served, 0) || handle_is(served, 0xff)) continue;
            if (sk_acm_find(s, served) >= 0) continue;
            fresh = 1;
        }
        if (!fresh) {
            unmodeled = 1; /* no fresh handle: the pool is lost */
            break;
        }
        if (used >= HV_SEP_ACM_SETS) {
            if (oldest < 0) {
                acm = SCRD_BAD_PARAMETER; /* nothing gives way, nothing is deleted */
                break;
            }
            memset(&s->acm_sets[oldest], 0, sizeof s->acm_sets[oldest]);
            slot = oldest;
        }
        uint32_t tracking = s->acm_tracking % 99901 + 100;
        s->acm_tracking++;
        s->acm_uses++;
        HvSepAcmSet *set = &s->acm_sets[slot];
        memcpy(set->handle, served, 16);
        set->tracking = tracking;
        set->used_at = s->acm_uses;
        set->non_auto_disposable = non_auto;
        set->cred_count = 0;
        set->in_use = 1;
        served[16] = s->acm_logging;
        servedn = 17;
        if (command != SCRD_CONTEXT_CREATE) { /* tracked */
            served[17] = (uint8_t)tracking;
            served[18] = (uint8_t)(tracking >> 8);
            served[19] = (uint8_t)(tracking >> 16);
            served[20] = (uint8_t)(tracking >> 24);
            servedn = 21;
        }
        break;
    }
    case SCRD_CONTEXT_DELETE: {
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        if (inputn != 16) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        if (handle_is(rq, 0) || handle_is(rq, 0xff)) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        int at = sk_acm_find(s, rq);
        if (at < 0) {
            acm = SCRD_NO_CONTEXT;
            break;
        }
        memset(&s->acm_sets[at], 0, sizeof s->acm_sets[at]);
        break; /* success: the head alone */
    }
    case SCRD_CONTAINS_CREDENTIAL_TYPE:
    case SCRD_REMOVE_CREDENTIAL_BY_TYPE: {
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        if (inputn != SCRD_TYPE_AND_SCOPE_INPUT) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        uint32_t kind = le32(rq + 16), scope = le32(rq + 20);
        if (handle_is(rq, 0)) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        if (scope != SCRD_SCOPE_CONTEXT || handle_is(rq, 0xff)) {
            unmodeled = 1; /* the global credential set is not modeled */
            break;
        }
        int r = sk_acm_usable(s, rq);
        if (r < 0) {
            acm = r;
            break;
        }
        HvSepAcmSet *set = &s->acm_sets[r];
        if (command == SCRD_REMOVE_CREDENTIAL_BY_TYPE) {
            int w = 0;
            for (int i = 0; i < set->cred_count; i++)
                if (set->creds[i].kind != kind) set->creds[w++] = set->creds[i];
            set->cred_count = w;
            break; /* success: the head alone */
        }
        uint32_t found = 0;
        for (int i = 0; i < set->cred_count; i++)
            if (set->creds[i].kind == kind) found = 1;
        served[0] = (uint8_t)found;
        served[1] = served[2] = served[3] = 0;
        servedn = 4;
        break;
    }
    case SCRD_ADD_CREDENTIAL: {
        /* acm.rs add(): the handle, the 32-byte credential header and the
           0x88-byte data; only the PassphraseEntered type is modeled, and
           only in a context's own set. */
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        if (inputn < SCRD_ADD_INPUT_MIN) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        uint32_t kind = le32(rq + 16), domain = le32(rq + 20), count = le32(rq + 24);
        size_t length = le32(rq + 16 + SCRD_CRED_HEADER);
        if (kind < 1 || kind > 0x17 || domain >= 4 || count > 0x100) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        if (kind != SCRD_CRED_PASSPHRASE) {
            unmodeled = 1; /* adding this credential type is not modeled */
            break;
        }
        size_t data_at = 16 + SCRD_CRED_HEADER;
        if (length != SCRD_PASSPHRASE_DATA || inputn < data_at + length + 4) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        const uint8_t *data = rq + data_at;
        if (le32(data + 4) > SCRD_PASSPHRASE_MAX) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        uint32_t scope = le32(rq + data_at + length);
        if (handle_is(rq, 0)) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        if (scope != SCRD_SCOPE_CONTEXT || handle_is(rq, 0xff)) {
            unmodeled = 1; /* the global credential set is not modeled */
            break;
        }
        int r = sk_acm_usable(s, rq);
        if (r < 0) {
            acm = r;
            break;
        }
        HvSepAcmSet *set = &s->acm_sets[r];
        if (set->cred_count >= SCRD_CREDS_PER_SET) {
            memmove(&set->creds[0], &set->creds[1], sizeof set->creds[0] * (SCRD_CREDS_PER_SET - 1));
            set->cred_count--;
        }
        set->creds[set->cred_count].kind = kind;
        memcpy(set->creds[set->cred_count].data, data, length);
        set->creds[set->cred_count].len = length;
        set->cred_count++;
        break; /* success: the head alone */
    }
    case SCRD_HANDLE_EXISTS:
    case SCRD_HANDLE_EXISTS_WITH_TRACKING: {
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        if (inputn != 16) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        if (handle_is(rq, 0xff)) {
            unmodeled = 1; /* the global credential set is not modeled */
            break;
        }
        int r = sk_acm_usable(s, rq);
        if (r < 0) {
            acm = r;
            break;
        }
        if (!s->acm_sets[r].externalized) {
            acm = SCRD_NOT_EXTERNALIZED;
            break;
        }
        served[0] = 1;
        served[1] = served[2] = served[3] = served[4] = 0; /* byte 4 is not written */
        servedn = 5;
        if (command == SCRD_HANDLE_EXISTS_WITH_TRACKING) {
            uint32_t tracking = s->acm_sets[r].tracking;
            served[5] = (uint8_t)tracking;
            served[6] = (uint8_t)(tracking >> 8);
            served[7] = (uint8_t)(tracking >> 16);
            served[8] = (uint8_t)(tracking >> 24);
            servedn = 9;
        }
        break;
    }
    case SCRD_EXTERNALIZE_CONTEXT: {
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        if (inputn != 16) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        if (handle_is(rq, 0) || handle_is(rq, 0xff)) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        int r = sk_acm_usable(s, rq);
        if (r < 0) {
            acm = r;
            break;
        }
        s->acm_sets[r].externalized = 1;
        break; /* success: the head alone */
    }
    case SCRD_VERIFY_POLICY: {
        /* acm.rs verify_policy(): the request's handle, policy name, preflight
           byte and parameters; a known policy over an existing context answers
           the satisfied u32 and the requirement the head's version serializes.
           The ACL parameters are reported, never evaluated. */
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        SepAcmVerifyRequest vr;
        if (sep_acm_verify_parse(rq, inputn, &vr) != 0) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        int kind = sep_acm_policy_named(vr.name, vr.namelen);
        if (kind == SEP_ACM_POLICY_UNKNOWN) {
            unmodeled = 1; /* this policy is not modeled */
            break;
        }
        if (handle_is(vr.handle, 0xff)) {
            acm = SCRD_BAD_PARAMETER;
            break;
        }
        int r = sk_acm_usable(s, vr.handle);
        if (r < 0) {
            acm = r;
            break;
        }
        int passcode = 0;
        const HvSepAcmSet *set = &s->acm_sets[r];
        for (int i = 0; i < set->cred_count; i++)
            if (set->creds[i].kind == SCRD_CRED_PASSCODE_VALIDATED) passcode = 1;
        int satisfied = 0;
        size_t reqn = kind == SEP_ACM_POLICY_BIOMETRICS
                          ? sep_acm_policy_biometrics(served + 4, sizeof served - 4, version)
                          : sep_acm_policy_owner(served + 4, sizeof served - 4, version, passcode,
                                                 &satisfied);
        if (reqn == 0) {
            acm = SCRD_BAD_PARAMETER; /* the answer cannot happen not to fit */
            break;
        }
        served[0] = (uint8_t)(satisfied != 0);
        served[1] = served[2] = served[3] = 0;
        servedn = 4 + reqn;
        break;
    }
    case SCRD_GET_ENVIRONMENT_VARIABLE: {
        /* acm.rs environment_variable(): the variable's data, or the
           executor's code; Lockdown Mode reads as off (sep_acm.c). */
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        size_t outlen = 0;
        int32_t code = 0;
        SepAcmStatus st =
            sep_acm_env_command_get(&s->env, rq, inputn, served, sizeof served, &outlen, &code);
        if (st == SEP_ACM_REFUSED) {
            acm = code;
            break;
        }
        if (st == SEP_ACM_UNMODELED) {
            unmodeled = 1;
            break;
        }
        servedn = outlen;
        break;
    }
    case SCRD_SET_ENVIRONMENT_VARIABLE:
    case SCRD_SET_ENVIRONMENT_VARIABLE_EXTENDED: {
        /* acm.rs set_environment_variable(): command 24 takes the variable
           and the rest as the data (none clears), command 44 the extended
           layout; success answers with the head alone. */
        const uint8_t *rq = cmd + SCRD_COMMAND_BYTES;
        int32_t code = 0;
        SepAcmStatus st = sep_acm_env_command_set(&s->env,
                                                  command == SCRD_SET_ENVIRONMENT_VARIABLE_EXTENDED, rq,
                                                  inputn, &code);
        if (st == SEP_ACM_REFUSED) {
            acm = code;
            break;
        }
        if (st == SEP_ACM_UNMODELED) {
            unmodeled = 1;
            break;
        }
        break; /* success: the head alone */
    }
    default:
        unmodeled = 1;
        break;
    }
    uint8_t output[SCRD_HEAD_BYTES + SEP_ACM_VERIFY_REPLY_MAX];
    size_t outputn = SCRD_HEAD_BYTES;
    memcpy(output, head, outputn);
    uint32_t status;
    if (unmodeled) {
        status = SCRD_UNSUPPORTED;
        uint8_t *out = sep_ool_write(s, SVC_SCRD, outputn);
        if (!out) return; /* the answer is dropped once its bytes cannot be written */
        memcpy(out, output, outputn);
        sep_push(s, (HvSepFrame){SVC_SCRD, f.tag, SCRD_HEAD_BYTES, 0, SCRD_UNSUPPORTED});
        return;
    }
    if (acm) status = (uint32_t)(int32_t)acm;
    else {
        status = 0;
        memcpy(output + outputn, served, servedn);
        outputn += servedn;
    }
    uint8_t *out = sep_ool_write(s, SVC_SCRD, outputn);
    if (!out) {
        /* the failed output write answers with the bare failure frame */
        sep_push(s, (HvSepFrame){SVC_SCRD, f.tag, 0, 0, SCRD_UNSUPPORTED});
        return;
    }
    memcpy(out, output, outputn);
    sep_push(s, (HvSepFrame){SVC_SCRD, f.tag, (uint8_t)(outputn & 0xff), (uint8_t)(outputn >> 8), status});
}

/* ------------------------------------------------------------- registers */

/* The wrapper's registers (asc.rs read): naturally sized pieces only — the
   four status/control words at width 4, the mailbox words at width 8.
   Anything else is refused: a logged zero on reads, a no-op on writes. */
static uint64_t sep_read(void *opaque, uint64_t off, unsigned size) {
    HvSep *s = opaque;
    if (!s->noted_access) {
        s->noted_access = 1;
        fprintf(stderr, "hengevm: sep: first AP access, read of register +%llx (size %u)\n",
                (unsigned long long)off, size);
    }
    if (size == 4) {
        switch (off) {
        case CPU_CONTROL:
            return s->cpu_control;
        case IDLE_STATUS:
            /* _isIdle consumes (v & 3) != 0: quiescent means no posted word
               and no pending response. */
            return !s->send0_set && !s->outbox_count;
        case A2I_CONTROL:
            return s->a2i_control | CONTROL_EMPTY;
        case I2A_CONTROL: {
            uint64_t waiting = visible(s) ? (uint64_t)s->outbox_count : 0;
            if (waiting > OCCUPANCY_MAX) waiting = OCCUPANCY_MAX;
            return (uint64_t)s->outbox_enabled | waiting << 20 | (waiting ? 0 : CONTROL_EMPTY);
        }
        default:
            if (s->log)
                fprintf(stderr, "hengevm: sep: read of unknown register +%llx (size %u)\n",
                        (unsigned long long)off, size);
            return 0;
        }
    }
    if (size == 8) {
        switch (off) {
        case I2A_RECV0: /* the peek */
            if (!visible(s)) {
                if (s->log) fprintf(stderr, "hengevm: sep: load of an empty outbox\n");
                return 0;
            }
            return s->outbox[s->outbox_head].payload;
        case I2A_RECV1: { /* the pop: the endpoint, the pre-pop occupancy */
            if (!visible(s)) {
                if (s->log) fprintf(stderr, "hengevm: sep: load of an empty outbox\n");
                return 0;
            }
            uint64_t waiting = s->outbox_count < OCCUPANCY_MAX ? (uint64_t)s->outbox_count : OCCUPANCY_MAX;
            HvSepMsg msg = s->outbox[s->outbox_head];
            s->outbox_head = (s->outbox_head + 1) % (int)(sizeof s->outbox / sizeof *s->outbox);
            s->outbox_count--;
            sep_update_lines(s);
            return (uint64_t)msg.endpoint | waiting << 52;
        }
        default:
            if (s->log)
                fprintf(stderr, "hengevm: sep: read of unknown register +%llx (size %u)\n",
                        (unsigned long long)off, size);
            return 0;
        }
    }
    if (s->log)
        fprintf(stderr, "hengevm: sep: read of unknown register +%llx (size %u)\n", (unsigned long long)off, size);
    return 0;
}

static void sep_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvSep *s = opaque;
    if (!s->noted_access) {
        s->noted_access = 1;
        fprintf(stderr, "hengevm: sep: first AP access, write of register +%llx = %llx (size %u)\n",
                (unsigned long long)off, (unsigned long long)v, size);
    }
    if (size == 4) {
        switch (off) {
        case CPU_CONTROL: {
            if (v & ~(RUN | CPU_CONTROL_HELD)) {
                if (s->log) fprintf(stderr, "hengevm: sep: CPU control bit is not modeled (%llx)\n",
                                    (unsigned long long)v);
                return;
            }
            int run = v & RUN;
            if (s->running && !run) {
                s->running = 0;
                s->halted = 1;
            }
            if (run && !s->running) {
                if (!s->halted && !s->started) {
                    s->started = 1; /* SEPROM's start: from here on it answers */
                    if (s->log) fprintf(stderr, "hengevm: sep: started\n");
                }
                s->running = 1;
                s->halted = 0;
            }
            s->cpu_control = v;
            break;
        }
        case A2I_CONTROL:
            if (v & ~(CONTROL_ENABLE | CONTROL_STATUS)) {
                if (s->log) fprintf(stderr, "hengevm: sep: mailbox control field without a model\n");
                return;
            }
            s->a2i_control = v & CONTROL_ENABLE;
            break;
        case I2A_CONTROL:
            if (v & ~(CONTROL_ENABLE | CONTROL_STATUS)) {
                if (s->log) fprintf(stderr, "hengevm: sep: mailbox control field without a model\n");
                return;
            }
            s->outbox_enabled = v & CONTROL_ENABLE;
            break;
        default:
            if (s->log)
                fprintf(stderr, "hengevm: sep: write of unknown register +%llx = %llx (size %u)\n",
                        (unsigned long long)off, (unsigned long long)v, size);
            return;
        }
        sep_update_lines(s);
        return;
    }
    if (size == 8) {
        switch (off) {
        case A2I_SEND0:
            s->send0 = v;
            s->send0_set = 1;
            sep_update_lines(s);
            return;
        case A2I_SEND1: {
            /* The endpoint word commits the message (asc.rs send): the gates
               run first and leave a posted payload standing. */
            if (!s->running) {
                if (s->log) fprintf(stderr, "hengevm: sep: mailbox send to a stopped coprocessor\n");
                return;
            }
            if (v & ~0xffull) {
                if (s->log)
                    fprintf(stderr, "hengevm: sep: mailbox message bits above the endpoint (%llx)\n",
                            (unsigned long long)v);
                return;
            }
            if (!s->send0_set) {
                if (s->log) fprintf(stderr, "hengevm: sep: mailbox send without its payload word\n");
                return;
            }
            uint64_t payload = s->send0;
            s->send0_set = 0;
            if ((uint8_t)v == 0)
                sep_receive(s, frame_from(payload));
            else if (s->log)
                fprintf(stderr, "hengevm: sep: message on endpoint %u (not modelled)\n", (unsigned)v);
            sep_update_lines(s);
            return;
        }
        default:
            if (s->log)
                fprintf(stderr, "hengevm: sep: write of unknown register +%llx = %llx (size %u)\n",
                        (unsigned long long)off, (unsigned long long)v, size);
            return;
        }
    }
    if (s->log)
        fprintf(stderr, "hengevm: sep: write of unknown register +%llx = %llx (size %u)\n",
                (unsigned long long)off, (unsigned long long)v, size);
}

/* ------------------------------------------------------------- lifecycle */

HvSep *hv_sep_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid, uint64_t ecid) {
    HvSep *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->m = m;
    s->gic = gic;
    s->intid = intid;
    s->log = hv_sep_env_on("HV_SEP_LOG");
    s->state = 1;          /* SEPROM */
    s->acm_logging = 0x28; /* the credential manager's initial logging level */
    sep_acm_env_init(&s->env); /* the variables InitCredentialEngine sets */
    for (int i = 0; i < 4; i++) s->levels[i] = -1;
    /* Provision the machine roots (sep_keys.c): Stela's roots are provisioned
       per machine at the factory; Henge derives them from the ECID instead.
       An ECID of zero cannot be provisioned and leaves the roots unvalidated,
       which refuses 0x22 exactly like Stela's unprovisioned keystore. */
    s->ecid = ecid;
    if (sep_keys_provision(ecid, s->system_key_root) == 0)
        s->roots_valid = 1;
    /* The user keybags live under the same machine root (Stela's keystore
       owns them exactly when the roots are provisioned), with the
       production passcode iterations. */
    if (s->roots_valid &&
        sep_keybags_init(&s->kb, s->system_key_root, SEP_KB_ITERATIONS, sk_kb_fill, s) == 0)
        s->kb_ready = 1;
    hv_machine_add_mmio(m, pa, HV_SEP_BYTES, s, sep_read, sep_write, "sep");
    sep_update_lines(s);
    if (s->log)
        fprintf(stderr, "hengevm: sep: ASC wrapper at %llx, lines %d..%d\n", (unsigned long long)pa, intid,
                intid + 3);
    return s;
}

void hv_sep_poll(HvSep *s) {
    if (!s) return;
    /* Replies are computed when the message is sent (Stela's
       fastest-permitted completion, within every AP latency budget); the
       one queued exception is a keybag passcode derivation, which steps
       one bounded slice per tick until it completes. */
    if (s->kb_deferred.active) sep_kbd_resume(s);
    sep_update_lines(s);
}

void hv_sep_destroy(HvSep *s) {
    if (!s) return;
    sep_keybags_pending_free(&s->kb_deferred.pending); /* a derivation may own a secret copy */
    free(s);
}
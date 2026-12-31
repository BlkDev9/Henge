#include "dt_fixup.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* See dt_fixup.h. A background thread (hv_dt_fixup_run) scans guest RAM while
   iBoot runs, so a pass over even 8 GB never stalls the guest's CPU. It looks
   two ways: the tree's magic (page-aligned anywhere, 16-byte aligned in the low
   heap), and the exact address boot_args names (DeviceTreeP) — the final blob
   the kernel takes, wherever iBoot put it. Once boot_args names it, that one
   blob is re-patched every millisecond until the caller stops us at the first
   GPU frame, by which point the kernel has the tree in its registry. The
   dispatcher's kernel-entry hook (hv_dt_fixup_kernel_entry) runs before XNU's
   first high-VA block, finishes the tree and republishes its length before
   XNU's DTEnd is fixed, then freezes growth so no later poll can grow the tree
   past that DTEnd. */

#define STOCK_NAME "Apple Virtual Machine 1"
#define STOCK_MODEL "VirtualMac2,1"
#define STOCK_SOC "Apple M1 (Virtual)"
#define STOCK_BOARD "vma2macosap"
#define STOCK_COMPAT_FAMILY "AppleVirtualPlatformARM"
#define SCAN_WINDOW (256ull << 20)
#define SCAN_EVERY 0.05
#define GIVE_UP 120.0

static uint8_t *ram;
static uint64_t ram_size, ram_base;
/* want_name holds Apple's own product name, which is longer than the firmware's stock
   twenty-three characters ("MacBook Pro (13-inch, M2, 2022)" is thirty-one). The longest one
   the profiles name is 31, and a name past this buffer's end is refused in start() rather
   than written cut short, so nothing here depends on the stock length. */
static char want_name[40], want_model[32], want_soc[32], want_board[16];
/* The model's own panel display identity for /product (set in start from the
   chosen model, via hv_platform_model_display and
   hv_platform_model_display_keys): the cut-out height in points
   (island-notch-location), the panel's native height in pixels
   (artwork-device-subtype: 1986 on the 14-inch trees, 2266 on the 16-inch),
   which of the display keys the model's real tree carries
   (want_display_keys, one bit per group: see devices/platform.h), and
   whether the panel has a cut-out at all. Only the keys the model's own tree
   names are written -- all of them on Mac17,13, the occlusion key and the two
   artwork keys on the other notched MacBooks, the artwork keys alone on the
   13-inch Pro and the Neo -- and nothing on a model whose tree names none. */
static uint32_t want_island_pt, want_subtype;
static unsigned want_display_keys;
/* The display identity switch for this start (hv_dt_fixup_set_display_identity
   below): 1 writes /product's display keys where the tree carries the slots,
   0 writes none of them. Set before start, taken there; a start with no call
   writes them, so the command-line tool and the tests keep the old behaviour. */
static int display_pending = 1, display_ready, display_on = 1;
/* The display's own corner radius in points (hv_dt_fixup_set_display_corner below): the
   host device's screen corner, which every Mac tree's /chosen carries as
   display-corner-radius (a u32, 0 on Apple's own trees: square corners). Set before
   start, taken there; a start with no call writes 0, as Apple's own trees do. */
static uint32_t display_corner_pending, display_corner;
/* The vCPU cluster split (hv_dt_fixup_set_cpu_clusters below): the host's performance-core
   count for this start. With more vCPUs than that, the finished tree's CPU nodes are marked
   as Apple's are -- cluster-type 'P' on CPUs 0..perf-1 and 'E' on the rest, cluster-id and
   reg's Aff1 following -- so XNU builds two psets and keeps low-priority work off the
   performance cluster. One shot, like the identity; 0 leaves the tree flat. */
static int cpu_ncpus_pending, cpu_perf_pending, cpu_ready;
static int cpu_ncpus, cpu_perf;
static int cpu_diag;
/* The machine's identity (hv_dt_fixup_set_identity): taken by start() and cleared there, so it
   applies to the machine it was set for and no other. */
static HvPlatformId id_pending, identity;
static int id_ready;  /* set by hv_dt_fixup_set_identity, taken (and cleared) by start */
static int id_active; /* this machine's identity is in `identity` */
/* The model and product name are real values already (the ECID profile's Mac13,1 / Mac Studio),
   not the firmware's stock strings. The chosen identity must replace them, but only in the
   machine's own tree: a copy of some other machine's tree in RAM keeps its name. The boot_args
   tree, and the trees found by their serial-number or own product name, set this; a tree found
   only by its magic in the scan does not. */
static int patch_real;
static _Atomic int active; /* the scan thread reads it; stop() clears it from the guest thread */
static pthread_mutex_t fixup_lock = PTHREAD_MUTEX_INITIALIZER; /* serializes the scan thread and the kernel-entry hook */
static int kernel_entered; /* XNU has reached its first high-VA block: the tree may no longer grow (DTEnd is fixed) */
static _Atomic int scan_busy; /* 1 while the scan thread is inside a pass; stop() waits for it, so the RAM the
                                 thread reads is never freed under it (a guest restart tore the machine down
                                 while the thread still scanned -> SIGSEGV in hv_dt_fixup_poll) */
static int total_changed, diag, identity_logged;
static double started, last_pass;
static uint64_t tracked[64];
static int ntracked;
static uint64_t final_off, final_len; /* the tree boot_args names, once known */
static int have_final, final_adt; /* final_adt: Apple's magic-less ADT, not an FDT blob */
static uint64_t passes, magic_seen, magic_valid, string_hits; /* what the scan saw, for the stop summary */
/* The scan pass is sliced (see scan_slice): a page scan of a multi-gigabyte guest
   takes hundreds of milliseconds, and running it in one call held the thread for
   all of it while iBoot wrote boot_args and the kernel took the tree it names.
   Each poll does at most SCAN_SLICE seconds of the pass and reads boot_args at
   every tick; a small buffer (the tests) still finishes a whole pass in one poll. */
#define SCAN_SLICE 0.004
enum { SCAN_DONE = 0, SCAN_TRACKED, SCAN_PAGES, SCAN_FINE, SCAN_STRING, SCAN_PROPERTY };
static int scan_phase = SCAN_DONE;
static uint64_t scan_cursor; /* offset within the current phase */
static int scan_hits;        /* product-name hits seen in this pass's string anchor */
static int prop_running;     /* the property anchor scan is in progress */
static uint64_t prop_cursor;
static int prop_hits;
static int magic_logged, ba_logged;
static uint64_t ba_logged_off[3]; /* the boot_args copies already said in the log */
static uint32_t ba_logged_len[3];
static uint64_t final_span; /* the held ADT's walked size; a short slot can grow it */
static uint64_t final_pub_len; /* DeviceTree length as boot_args publishes it */
/* The boot_args deviceTreeLength fields that name the held tree (up to this many copies seen). The
   length is written back to each one only when the tree grew past what that field publishes: XNU
   uses it as its DTEnd radius, so shrinking iBoot's page-rounded value buys nothing and risks
   cutting what the kernel reads. */
#define FINAL_LEN_OFFS 8
static uint64_t final_len_offs[FINAL_LEN_OFFS];
static int n_final_len_offs;
/* ADTs found by the scan anchors (not boot_args): patched once is not enough, because iBoot
   writes its placeholders (the eight-character serial, the stock target-type) into the buffer
   when it finalizes the tree, after an early patch. Remembered and re-patched every pass. */
static uint64_t tracked_adt[64], tracked_adt_span[64];
static int ntracked_adt;
/* A tree found by boot_args sits in a buffer whose size the firmware published, so a value too
   long for its slot can grow in place. These say which buffer a patch may grow, and by how much. */
static uint8_t *grow_root;
static uint64_t grow_span, grow_room;
/* Only the finished tree `boot_args` names may grow by the inserts
   (the display identity's about 296 bytes, and the root's six-byte rom of 44):
   that tree exists after iBootStage1, so iBoot never walks it while its tail
   moves. Every tree the scan finds during stage 1 keeps its size. Set by
   adt_patch for the one tree in question, 0 everywhere else. */
static int grow_final_only;
/* Whether the tree being walked may move its tail at all. Only the tree
   `boot_args` names may: every other copy is one iBoot is still building in
   iBootStage1, and iBoot walks it, so its tail must never move under it. A
   value too long for its slot is then cut to a NUL-terminated prefix where the
   property is a string (replace_identity's may_truncate), or left as the
   firmware wrote it. */
static int grow_ok;
/* Whether the finished tree gains the root's six-byte rom (the second insert;
   the /product display identity is inserted either way, at the first poll
   after `boot_args` names the tree or in hv_dt_fixup_kernel_entry before XNU
   reads it -- the tall menu bar it gives worked since 30814ab). This insert
   waits for iBoot's finalize (grow_ok, the ready gate), so before 41c18ae it
   could land after the kernel had the tree: in the log of 22:01 `root gains
   rom` (the root's rom moved every child node by 44 bytes, /chosen among them)
   was logged, and the kernel's own vmm-present answer at the hook's block
   turned 0 right after -- the hook took it for not being the handler, stood
   out of the way, and the guest, answering bare metal, died in Image4's
   manifest check with "non-sensical crypto hash method" (syspolicyd). So it is
   off unless HV_DT_INSERTS=1 (or "on") asks for it, set per start in
   hv_dt_fixup_start. Now the kernel-entry hook inserts it before XNU's first
   instruction too. It is belt to braces: the guest's ROM already comes from
   /chosen's mac-address-ethernet0, which iBoot resolves from the config
   region vm.c fills with the same NIC address. */
static int rom_insert;
/* The /product display identity is inserted where the tree carries none of the
   keys -- but only on the finished tree `boot_args` names, which exists after
   iBootStage1: the insert moves the tree's tail (about 296 bytes), and an old
   build ran it on every copy the scan found while iBootStage1 was still
   building them. Whether that ever killed a boot is now doubtful (the panic
   those boots died of was the walk cache, mmu.c), but the finished tree is
   still the only place a tail may move that much. Slots the tree already
   carries are set in place only. The insert happens at the latest in
   hv_dt_fixup_kernel_entry (before XNU runs) and never after it: XNU's DTEnd
   is then fixed and a grown tree panics in device_tree.c. The root's rom
   follows the same rule (see the insert in adt_walk): no tree Apple ships
   carries one, so where no slot is carried the finished tree gains it, and
   nowhere else. */
static double property_scan_at; /* find_by_property's throttle, reset for each new machine */
static double settled_at; /* when the final tree's last syscfg reference was seen resolved */

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* adt_find_path reads a child's name. Declared here so that call never sees an
   implicit declaration, whatever order the two functions keep below. */
static const char *adt_node_name(const uint8_t *p, uint64_t avail);
static uint8_t *adt_find_path(uint8_t *root, uint64_t avail, const char *path, uint64_t *out_off);

/* A flattened device tree (v17 header), whole within avail. */
static int is_dtb(const uint8_t *b, uint64_t avail) {
    if (avail < 40 || be32(b) != 0xd00dfeed) return 0;
    uint32_t total = be32(b + 4), off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t version = be32(b + 20), size_strings = be32(b + 32), size_struct = be32(b + 36);
    if (version < 16 || version > 18 || total < 40 || total > (1u << 20) || total > avail) return 0;
    return off_struct < total && off_strings < total && size_struct <= total - off_struct &&
           size_strings <= total - off_strings;
}

/* The stock-only replacement: a tree that is not the machine's keeps its own model and name. */
static int replace(uint8_t *data, uint32_t len, const char *stock, const char *want) {
    uint32_t sl = (uint32_t)strlen(stock), n = (uint32_t)strlen(want) + 1;
    if (n > len || len < sl || memcmp(data, stock, sl)) return 0;
    if (len > sl && data[sl] != 0) return 0; /* the stock string must end here */
    memcpy(data, want, n);
    memset(data + n, 0, len - n);
    return 1;
}

/* The serial properties, by name, replaced whatever the firmware left there when the slot has
   room. macOS reads both as strings, and iBoot's tree does not always hold one: its serial-number
   is an eight-character prefix and then bytes it never set, which a guest prints as the serial
   followed by symbols (`C02D5T2M` then `ё$ æ≥;…`) -- the printable-string test below left that
   alone, so that is the value a Mac reported. A slot too short for the value is said once and left.
   The check is only for the log: what is written is this machine's identity either way. */
static int replace_identity(uint8_t *data, uint32_t len, const char *prop, const char *want, uint32_t *grown,
                            int may_truncate) {
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len < wl) {
        /* iBoot sometimes writes an eight-character serial into a slot only that big: a guest then
           prints those characters and whatever follows them in the tree, often the next property's
           name, as the serial. A tree found by boot_args publishes the buffer's size, so move the
           rest of the tree along and take the extra bytes from that buffer's slack. */
        uint32_t oldpad = (len + 3) & ~3u, newpad = (wl + 3) & ~3u;
        uint64_t delta = (uint64_t)newpad - oldpad;
        uint64_t at = grow_root ? (uint64_t)(data - grow_root) : 0;
        if (!grow_root || !grow_ok || at + oldpad > grow_span || grow_span + delta > grow_room || delta > 64) {
            /* No room to grow. A serial slot iBoot made eight bytes wide then keeps the
               firmware's bytes, and the guest prints them and the next property's name as
               the serial (Sonoma, 2026-12-09). A NUL-terminated prefix is still a string. */
            if (may_truncate && len >= 2) {
                uint32_t take = len - 1;
                memcpy(data, want, take);
                data[take] = 0;
                if (!diag) {
                    diag = 1;
                    fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; wrote \"%.*s\"\n",
                            prop, len, want, (int)take, want);
                }
                if (grown) *grown = len;
                return 1;
            }
            if (!diag) {
                diag = 1;
                fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; leaving it\n", prop, len, want);
            }
            return 0;
        }
        memmove(grow_root + at + newpad, grow_root + at + oldpad, grow_span - (at + oldpad));
        const uint8_t size_le[4] = {(uint8_t)wl, (uint8_t)(wl >> 8), (uint8_t)(wl >> 16), (uint8_t)(wl >> 24)};
        memcpy(data - 4, size_le, 4); /* the property's size field, just before its value */
        memcpy(data, want, wl);
        memset(data + wl, 0, newpad - wl);
        grow_span += delta;
        if (!diag) {
            diag = 1;
            fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; grew it to %u\n",
                    prop, len, want, wl);
        }
        if (grown) *grown = wl;
        return 1;
    }
    if (memcmp(data, want, wl) == 0) return 0; /* already this machine's */
    if (!diag) {
        uint32_t i = 0;
        while (i < len && data[i] >= 0x20 && data[i] <= 0x7e) i++;
        if (i < len && data[i] != 0) {
            diag = 1;
            if (len >= 8)
                fprintf(stderr, "hengevm: device tree: %s is %u bytes and not a string (\"%.8s...\"); replaced with \"%s\"\n",
                        prop, len, (const char *)data, want);
            else
                fprintf(stderr, "hengevm: device tree: %s is %u bytes and not a string; replaced with \"%s\"\n", prop, len, want);
        }
    }
    memcpy(data, want, wl);
    memset(data + wl, 0, len - wl);
    return 1;
}

/* The root node's `compatible` list, rewritten to a real Mac's shape:
   {board-id, model-identifier, family}. A real Mac's root carries exactly that
   ("J714sAP","Mac14,5","AppleARM" on a 14-inch Pro) -- the board hardware ID first,
   the product identifier second, then the platform family. The VM firmware's list
   is the same shape with its own values ("vma2macosap","VirtualMac2,1",
   "AppleVirtualPlatformARM").
   Only the two identity entries follow the choice; the family entry is the platform
   the guest's drivers match on, so it stays. That is the benefit of keeping it
   virtual: matching by name (IOKit's compareNames, XNU IOService.cpp) tries each
   string in order, so a driver whose IONameMatch names the family still matches,
   while one naming the board or product now matches the real machine instead of
   the virtual placeholder.

   Guards, all checked before anything is written: this machine's own tree only
   (patch_real -- a scan-found copy of another tree keeps its list), both board and
   model chosen, the list is exactly three NUL-separated strings (NUL padding to
   the slot's end allowed -- a property's length field rounds up for the next
   one's alignment), the first is the
   stock board and the second the stock model, and the rebuilt list fits the slot
   (growing it the way replace_identity grows a short slot when it does not, in an
   ADT -- an FDT has no room to grow, so a too-long list is left alone there).
   Anything else is left exactly as the firmware wrote it. */
static int replace_compatible_root(uint8_t *data, uint32_t len, uint32_t *grown, int may_grow) {
    if (!patch_real || !want_board[0] || !want_model[0] || len < 2) return 0;
    const char *s1 = (const char *)data;
    uint32_t n1 = (uint32_t)strlen(s1);
    if (n1 + 1 >= len || strcmp(s1, STOCK_BOARD)) return 0;
    const char *s2 = s1 + n1 + 1;
    uint32_t n2 = (uint32_t)strlen(s2);
    if (n2 + 1 + n1 + 1 >= len || strcmp(s2, STOCK_MODEL)) return 0;
    const char *s3 = s2 + n2 + 1;
    uint32_t n3 = (uint32_t)strnlen(s3, len - (n1 + 1 + n2 + 1));
    uint32_t used = n1 + 1 + n2 + 1 + n3;
    if (used + 1 > len) return 0; /* the third string runs to the end without its NUL */
    for (uint32_t i = used + 1; i < len; i++) /* NUL padding to the slot's end, or not three strings */
        if (data[i]) return 0;
    char rebuilt[64];
    int rn = snprintf(rebuilt, sizeof rebuilt, "%s%c%s%c%s", want_board, '\0', want_model, '\0', s3);
    uint32_t need = (uint32_t)rn + 1;
    if (need == len && !memcmp(data, rebuilt, len)) return 0; /* already this machine's */
    if (need <= len) {
        memcpy(data, rebuilt, need);
        memset(data + need, 0, len - need);
        return 1;
    }
    if (!may_grow) return 0;
    /* Rebuild through the grow path replace_identity uses for a short slot: point it
       at a scratch copy of the rebuilt list. The slot grows, the tail moves along,
       and the property's size field follows (ADT only -- `taken` carries the new
       size to the walk, which this wrapper reports through *grown). */
    return replace_identity(data, len, "compatible", rebuilt, grown, 0);
}

/* The chosen model's display identity, written into /product's own properties
   where the firmware's tree already carries those slots, and inserted where it
   does not -- in an ADT only, and only on the finished tree `boot_args` names
   (see grow_final_only: inserting into a tree copy iBoot is still building in
   iBootStage1 is what 30814ab's rule guarded against; the insert was taken out
   whole in 76ed1f5 while the macOS 27 iBootStage1 panic had no name, and the
   panic has since turned out to be the walk cache answering before the tables
   were built, not the tree growth). An FDT has no room to insert, so there
   only existing slots are rewritten. The values are each model's own real tree's
   (the macOS 27.2 restore image's DeviceTree.j413ap &c., and Mac17,13's
   DeviceTree.k114sap from 27.2.1): every notched model carries
   partially-occluded-display = 1 -- the camera housing the menu bar wraps and
   the Dynamic Island sits in -- and artwork-device-subtype (the panel's native
   height in pixels, 1986 on Mac17,13) with artwork-scale-factor = 2; Mac17,13
   alone also carries has-round-cornered-mac-display = 1, oled-display = 1,
   supports-burnin-mitigation = 1 for the PROLED panel, and
   front-cam-offset-from-center, the 20-byte blob the 2026 trees carry. Those
   three are the rest of the /product identity UniXNU's macOS profile boots with
   (Jakjjeong's UniXNU-gts8wifi); with only the first four the guest drew the
   generic menu bar. macOS reads these for the taller menu bar and the island;
   the display page carries no such field (see docs/architecture.md). The
   iPhone's own island keys (island-notch-location, thin-bezel,
   display-corner-radius, from UniXNU's D94AP profile) are rewritten too when a
   notched model's tree already has them, but nothing inserts them: macOS never
   reads them for the island. Only the keys a model's real tree names are
   written or inserted (hv_platform_model_display_keys): the Neo and the
   13-inch Pro get their artwork keys and no occlusion key, and the desktops
   get none. */
static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24);
}

static int display_identity_prop(const char *name, uint8_t *data, uint32_t len) {
    if (!display_on || !want_display_keys) return 0;
    if (!strcmp(name, "partially-occluded-display") && (want_display_keys & HV_DISPLAY_OCCLUDED) && len >= 4) {
        if (le32(data) == 1) return 0;
        put_le32(data, 1);
        return 1;
    }
    if ((!strcmp(name, "has-round-cornered-mac-display") ||
         !strcmp(name, "oled-display") ||
         !strcmp(name, "supports-burnin-mitigation")) && (want_display_keys & HV_DISPLAY_PANEL_FLAGS) && len >= 4) {
        if (le32(data) == 1) return 0;
        put_le32(data, 1);
        return 1;
    }
    if (!strcmp(name, "artwork-device-subtype") && (want_display_keys & HV_DISPLAY_ARTWORK) && len >= 4) {
        if (le32(data) == want_subtype) return 0;
        put_le32(data, want_subtype);
        return 1;
    }
    if (!strcmp(name, "artwork-scale-factor") && (want_display_keys & HV_DISPLAY_ARTWORK) && len >= 4) {
        if (le32(data) == 2) return 0;
        put_le32(data, 2);
        return 1;
    }
    if (!strcmp(name, "front-cam-offset-from-center") && (want_display_keys & HV_DISPLAY_FRONT_CAMERA) && len >= 20) {
        static const uint8_t want[20] = {0x00, 0x00, 0x00, 0x00, 0xe1, 0x2a, 0x00, 0x00,
                                         0xe2, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00};
        if (!memcmp(data, want, 20)) return 0;
        memcpy(data, want, 20);
        return 1;
    }
    if (!want_island_pt) return 0; /* the iPhone-shaped keys need a cut-out */
    if (!strcmp(name, "island-notch-location") && len >= 4) {
        if (le32(data) == want_island_pt) return 0;
        put_le32(data, want_island_pt);
        return 1;
    }
    if (!strcmp(name, "thin-bezel") && len >= 4) {
        if (le32(data) == 1) return 0;
        put_le32(data, 1);
        return 1;
    }
    if (!strcmp(name, "display-corner-radius") && len >= 8) {
        uint32_t r = display_corner ? display_corner : 55;
        if (le32(data) == r && le32(data + 4) == 1) return 0;
        put_le32(data, r);
        put_le32(data + 4, 1);
        return 1;
    }
    return 0;
}

/* The identity properties, by name, in one place: the ADT walk and the FDT walk both use it. */
static int identity_prop(const char *name, uint8_t *data, uint32_t len, uint32_t *grown) {
    if (!id_active) return 0;
    if (!strcmp(name, "serial-number")) return replace_identity(data, len, name, identity.serial, grown, 1);
    if (!strcmp(name, "mlb-serial-number")) return replace_identity(data, len, name, identity.mlb, grown, 1);
    /* The part number System Information shows beside the model identifier. The firmware's tree
       may leave it as a reference into its own configuration ("syscfg/Mod#/..."), which no guest
       reads as a model number, so it is replaced by name like the serials -- and like them, a
       slot too short for the whole value takes a NUL-terminated prefix instead of keeping the
       firmware's bytes. */
    if (!strcmp(name, "model-number") && identity.model_number[0])
        return replace_identity(data, len, name, identity.model_number, grown, 1);
    if (!strcmp(name, "system-id") && len == 16 && memcmp(data, identity.uuid, 16)) {
        memcpy(data, identity.uuid, 16); /* sixteen raw bytes, as the firmware writes it */
        return 1;
    }
    /* ROM: the primary interface's address, six raw bytes. It is the NIC's own
       address (hv_platform_from_ecid stores the MAC vm.c gives the NIC), so the
       tree and the card report one address instead of two: the firmware's ROM
       is a locally administered placeholder the same on every virtual Mac,
       while the card reports this Mac's. An all-zero ROM (an identity built
       without a MAC) is not written over the firmware's. */
    if (!strcmp(name, "rom") && len == 6 && memcmp(data, identity.rom, 6) &&
        (identity.rom[0] | identity.rom[1] | identity.rom[2] | identity.rom[3] | identity.rom[4] | identity.rom[5])) {
        memcpy(data, identity.rom, 6); /* a slot the tree carries: set it in place */
        return 1;
    }
    /* The display's corner radius: the host device's screen corner (in points) where the tree
       carries the slot -- every Mac tree's /chosen carries display-corner-radius (a u32,
       0 on Apple's own trees: square corners). The iPhone-shaped /product key (8 bytes:
       the radius and 1) is set in display_identity_prop; a Mac tree carries none. The Mac's
       own display identity switch (display_on: hv_dt_fixup_set_display_identity) turns this
       write off with the product keys, so a start with the switch off leaves the tree the
       firmware's: one run that way says whether any of the display identity is what a guest
       trips over. */
    if (display_on && !strcmp(name, "display-corner-radius") && len >= 4) {
        if (le32(data) == display_corner && (len < 8 || le32(data + 4) == 1)) return 0;
        put_le32(data, display_corner);
        if (len >= 8) put_le32(data + 4, 1);
        return 1;
    }
    return 0;
}

/* Apple's ADT (m1n1 proxyclient/m1n1/adt.py): no magic. A node is {u32 prop_count,
   u32 child_count, prop_count properties, child_count child nodes}; a property is
   {char name[32], u32 size, u8 value[size & 0x7fffffff]}, each property 4-aligned.
   Patch identity properties by name and stock value — "model" by name leaves the
   "compatible" array's family entry (driver matching) alone, rewriting only its
   board and product entries. Returns bytes consumed, 0 on error.
   apply=0 only measures the node: the same walk checks a candidate root before
   anything is written to it. */
static uint64_t adt_walk(uint8_t *p, uint64_t avail, int depth, int *changed, int apply, int parent_is_product) {
    if (depth > 64 || avail < 8) return 0;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        uint32_t taken = size;
        if (apply && memchr(name, 0, 32)) {
            /* The model identifier lives in the root's model (what hw.model reads) and,
               on a real Mac's tree, in /device-tree's sub-product-type and fdr-product-type
               beside it (a Mac mini's tree: all three "Mac16,11"). target-type is the board's
               own name there ("J773sap"), not the identifier -- but it is the field the
               display stack keys built-in-panel behaviour off, and iBoot's placeholder
               ("vma2macosap", the virtual board) is what macOS 27's System Information was
               seen showing. So target-type follows the board, not the model: a notched
               Mac17,13 whose target-type still named the virtual board drew the generic
               menu bar however the page flags were set. */
            if (want_model[0] && (!strcmp(name, "model") ||
                                  !strcmp(name, "sub-product-type") || !strcmp(name, "fdr-product-type")))
                *changed += patch_real ? replace_identity(p + off, size, name, want_model, &taken, 0)
                                       : replace(p + off, size, STOCK_MODEL, want_model);
            else if (want_board[0] && !strcmp(name, "target-type"))
                *changed += patch_real ? replace_identity(p + off, size, name, want_board, &taken, 0)
                                       : replace(p + off, size, STOCK_BOARD, want_board);
            else if (want_name[0] && !strcmp(name, "product-name"))
                *changed += patch_real ? replace_identity(p + off, size, name, want_name, &taken, 0)
                                       : replace(p + off, size, STOCK_NAME, want_name);
            /* The chip: /product/product-soc-name is XNU's brand string, and the one
               identity string the tree still carried as the firmware's virtual chip
               ("Apple M1 (Virtual)") while model and name said Mac17,13. The display
               stack keys built-in-panel behaviour (notch menu bar, Dynamic Island) off
               the machine the tree describes, so the chip follows the model too. */
            else if (want_soc[0] && !strcmp(name, "product-soc-name"))
                *changed += patch_real ? replace_identity(p + off, size, name, want_soc, &taken, 0)
                                       : replace(p + off, size, STOCK_SOC, want_soc);
            /* The root node's compatible list (depth 0 only): {board, model, family}
               -> {chosen board, chosen model, same family}. See
               replace_compatible_root for the guards; a child node's compatible
               (e.g. arm-io's) is a device match and never follows the machine. */
            else if (depth == 0 && !strcmp(name, "compatible"))
                *changed += replace_compatible_root(p + off, size, &taken, 1);
            else if (display_on && want_display_keys && depth == 1 && parent_is_product)
                *changed += display_identity_prop(name, p + off, size);
            else
                *changed += identity_prop(name, p + off, size, &taken);
        }
        off += (taken + 3) & ~3u;
    }
    /* The /product display identity, inserted where the tree carries none of the
       slots (the VM firmware's tree does not): a notched model's keys are appended
       after its last property, moving its children along in the grow slack the
       same way a grown value does. The node's prop_count rises to match, and the
       walk's returned size grows with it, so the published length follows
       (patch_final republishes it). The Mac's occlusion key goes first: it is the
       one that turns the tall menu bar and the island on. Only on the finished
       tree `boot_args` names (grow_final_only), never on a copy iBoot still
       builds in iBootStage1: patch_final passes final_only=1 and does not wait
       for iBoot's finalize, so this insert runs at the first poll after
       `boot_args` names the tree or, if no poll catches it first, in
       hv_dt_fixup_kernel_entry before XNU's first high-VA block; after that
       patch_final passes final_only=0 because XNU's DTEnd is fixed and a tree
       grown past it panics in device_tree.c. The iBootStage1 panic the insert
       was twice blamed for was the walk cache (mmu.c) and then the guest's
       RAM size (6cb12d4: b52410ccdddf740:497 is the 2 GB-or-less panic), not
       this growth. */
    if (apply && display_on && parent_is_product && want_display_keys && grow_root && grow_final_only) {
        static const struct { const char *name; unsigned bit; } keys[] = {
            {"partially-occluded-display", HV_DISPLAY_OCCLUDED},
            {"artwork-device-subtype", HV_DISPLAY_ARTWORK},
            {"artwork-scale-factor", HV_DISPLAY_ARTWORK},
            {"front-cam-offset-from-center", HV_DISPLAY_FRONT_CAMERA},
            {"has-round-cornered-mac-display", HV_DISPLAY_PANEL_FLAGS},
            {"oled-display", HV_DISPLAY_PANEL_FLAGS},
            {"supports-burnin-mitigation", HV_DISPLAY_PANEL_FLAGS},
        };
        uint64_t at = (uint64_t)(p - grow_root);
        for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
            if (!(want_display_keys & keys[k].bit)) continue;
            const char *nm = keys[k].name;
            uint8_t *q = p + 8;
            int have = 0;
            for (uint32_t i = 0; i < nprop && q + 36 <= p + off; i++) {
                uint32_t sz = le32(q + 32) & 0x7fffffff;
                if (!memcmp(q, nm, strlen(nm) + 1)) have = 1;
                q += 36 + ((sz + 3) & ~3u);
            }
            if (have) continue;
            uint32_t vsz = !strcmp(nm, "front-cam-offset-from-center") ? 20 : 4;
            uint64_t need = 36 + ((vsz + 3) & ~3u);
            if (at + off > grow_span || grow_span + need > grow_room) continue;
            memmove(p + off + need, p + off, grow_span - (at + off));
            uint8_t *slot = p + off;
            memset(slot, 0, 32);
            memcpy(slot, nm, strlen(nm));
            put_le32(slot + 32, vsz);
            memset(slot + 36, 0, (vsz + 3) & ~3u);
            if (!strcmp(nm, "artwork-device-subtype"))
                put_le32(slot + 36, want_subtype); /* the panel's native height in pixels */
            else if (!strcmp(nm, "artwork-scale-factor"))
                put_le32(slot + 36, 2);
            else if (!strcmp(nm, "front-cam-offset-from-center")) {
                static const uint8_t blob[20] = {0x00, 0x00, 0x00, 0x00, 0xe1, 0x2a, 0x00, 0x00,
                                                 0xe2, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00,
                                                 0x00, 0x00, 0x00, 0x00};
                memcpy(slot + 36, blob, 20);
            } else
                put_le32(slot + 36, 1); /* the flag keys are 1 */
            put_le32(p, nprop + 1);
            nprop++;
            off += need;
            grow_span += need;
            (*changed)++;
            if (!diag) {
                diag = 1;
                fprintf(stderr, "hengevm: device tree: /product gains %s\n", nm);
            }
        }
    }
    /* The root's rom, where the tree carries no slot for it. No tree Apple ships
       has one -- the firmware's DeviceTree.vma2macosap (checked against the macOS
       27.2 restore image) and a real Mac's (DeviceTree.j714sap) alike carry the
       primary address only as /chosen's mac-address-ethernet0 syscfg reference,
       which iBoot resolves in place at finalize -- so identity_prop's in-place
       write never fires on a tree the guest boots. iBoot finalizes that reference
       from the config region's mac_en0 slot (devices/cfg.c), which vm.c already
       fills with this Mac's address, so the resolved value and the NIC's agree;
       the guest's ROM, which macOS reads on IOPlatformExpertDevice, is still
       that reference's resolution, not a root property. This insert is the
       belt to those braces: on the finished tree boot_args names -- the same
       grow_final_only gate the display insert uses, and the only place a tail
       may move -- the root gains a six-byte rom holding the NIC's own address,
       so a reader of the root finds the same value either way. It is not done
       on a copy iBoot is still building in iBootStage1, and an identity built
       without a MAC (an all-zero rom) gains nothing. It waits for iBoot's
       finalize (grow_ok, the ready gate: the root's rom moves every child
       node, so iBoot's own references into /chosen would be left at where
       they were before the move), and is off unless HV_DT_INSERTS=1 asks for
       it (see rom_insert). The grow slack covers it: slack_after's cap
       carries the display insert's 296 bytes and this one's 44. */
    if (apply && depth == 0 && id_active && grow_root && grow_final_only && grow_ok && rom_insert &&
        (identity.rom[0] | identity.rom[1] | identity.rom[2] | identity.rom[3] | identity.rom[4] | identity.rom[5])) {
        uint64_t at = (uint64_t)(p - grow_root);
        static const char rom_name[] = "rom";
        uint8_t *q = p + 8;
        int have = 0;
        for (uint32_t i = 0; i < nprop && q + 36 <= p + off; i++) {
            uint32_t sz = le32(q + 32) & 0x7fffffff;
            if (!memcmp(q, rom_name, sizeof rom_name)) have = 1; /* "rom\\0" */
            q += 36 + ((sz + 3) & ~3u);
        }
        if (!have) {
            uint64_t need = 36 + 8; /* the six bytes, padded to four */
            if (!(at + off > grow_span || grow_span + need > grow_room)) {
                memmove(p + off + need, p + off, grow_span - (at + off));
                uint8_t *slot = p + off;
                memset(slot, 0, 32);
                memcpy(slot, rom_name, sizeof rom_name - 1);
                put_le32(slot + 32, 6);
                memset(slot + 36, 0, 8);
                memcpy(slot + 36, identity.rom, 6);
                put_le32(p, nprop + 1);
                nprop++;
                off += need;
                grow_span += need;
                (*changed)++;
                if (!diag) {
                    diag = 1;
                    fprintf(stderr, "hengevm: device tree: root gains rom\n");
                }
            }
        }
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        /* /product is the root's child named "product": only there do the
           display-identity properties belong, so the walk marks its node. */
        int is_product = 0;
        if (apply && display_on && want_display_keys && depth == 0) {
            const char *cn = adt_node_name(p + off, avail - off);
            is_product = cn && !strcmp(cn, "product");
        }
        uint64_t used = adt_walk(p + off, avail - off, depth + 1, changed, apply, is_product);
        if (!used) return 0;
        off += used;
    }
    return off;
}

/* Read a node's name from its "name" property. Returns the name or NULL. */
static const char *adt_node_name(const uint8_t *p, uint64_t avail) {
    if (avail < 8) return NULL;
    uint32_t nprop = le32(p);
    if (nprop > 4096) return NULL;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return NULL;
        const char *pname = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return NULL;
        if (memchr(pname, 0, 32) && !strcmp(pname, "name")) return (const char *)(p + off);
        off += (size + 3) & ~3u;
    }
    return NULL;
}

/* The value of a node's property `want`, or NULL; sets *out_size when found. */
static const uint8_t *adt_prop_value(const uint8_t *p, uint64_t avail, const char *want, uint32_t *out_size) {
    if (avail < 8) return NULL;
    uint32_t nprop = le32(p);
    if (nprop > 4096) return NULL;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return NULL;
        const char *pname = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return NULL;
        if (memchr(pname, 0, 32) && !strcmp(pname, want)) {
            if (out_size) *out_size = size;
            return p + off;
        }
        off += (size + 3) & ~3u;
    }
    return NULL;
}

/* Say what the machine's tree holds for the identity, once: the next log then shows which
   property a guest reads a value from, instead of leaving it to guesswork. */
static void log_identity_node(uint8_t *p, uint64_t avail, int depth, int *left) {
    if (depth > 64 || avail < 8 || *left <= 0) return;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop && *left > 0; i++) {
        if (off + 36 > avail) return;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return;
        static const char *wanted[] = {"model", "target-type", "sub-product-type", "fdr-product-type",
                                       "product-name", "product-soc-name", "serial-number",
                                       "mlb-serial-number", "model-number", "system-id", "rom"};
        for (size_t k = 0; k < sizeof wanted / sizeof wanted[0]; k++) {
            if (strcmp(name, wanted[k])) continue;
            char value[40];
            uint32_t n = 0;
            while (n < size && n < sizeof value - 1 && p[off + n] >= 0x20 && p[off + n] <= 0x7e) {
                value[n] = (char)p[off + n];
                n++;
            }
            value[n] = 0;
            fprintf(stderr, "hengevm: device tree:   %s = \"%s\" (%u bytes)\n", name, value, size);
            (*left)--;
            break;
        }
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild && *left > 0; i++) {
        if (off >= avail) return;
        uint64_t before = off;
        log_identity_node(p + off, avail - off, depth + 1, left);
        int dummy = 0;
        uint64_t used = adt_walk(p + off, avail - off, 0, &dummy, 0, 0);
        if (!used) return;
        off += used;
        if (off <= before) return;
    }
}

/* What the final tree says about its CPUs, printed once, the first time the
   tree is held: the machine's CPU count against the CPU nodes iBoot built. A
   Mac17,13 booted with 3 CPUs stalls where 4 is fine and another SMBIOS with 3
   is fine, and no engine code is count-specific there, so the question is what
   the tree the kernel actually takes advertises. The dump is read-only and a
   handful of lines. */
static int cpus_logged;

static void dump_cpus_prop(const char *pname, const uint8_t *v, uint32_t size) {
    if (size == 4)
        fprintf(stderr, "hengevm: device tree:     %s = 0x%08x\n", pname, le32(v));
    else if (size == 8) {
        uint64_t q = (uint64_t)le32(v) | (uint64_t)le32(v + 4) << 32;
        fprintf(stderr, "hengevm: device tree:     %s = 0x%llx\n", pname, (unsigned long long)q);
    } else {
        fprintf(stderr, "hengevm: device tree:     %s (%u bytes) =", pname, size);
        for (uint32_t i = 0; i < size && i < 24; i++) fprintf(stderr, " %02x", v[i]);
        fprintf(stderr, "\n");
    }
}

static void dump_cpus_adt(uint8_t *root, uint64_t avail) {
    /* The tree's top-level nodes first, one line: where /cpus sits, and what else
       the guest's kernel gets to work with. */
    uint32_t nprop = le32(root), nchild = le32(root + 4);
    char names[512];
    size_t n = 0;
    names[0] = 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) { /* past the root's own properties */
        if (off + 36 > avail) return;
        uint32_t size = le32(root + off + 32) & 0x7fffffff;
        off += 36 + ((size + 3) & ~3u);
    }
    for (uint32_t i = 0; i < nchild && off < avail; i++) {
        const char *cn = adt_node_name(root + off, avail - off);
        int dummy = 0;
        uint64_t used = adt_walk(root + off, avail - off, 0, &dummy, 0, 0);
        if (!used) return;
        if (cn) n += (size_t)snprintf(names + n, sizeof names - n, "%s%s", n ? ", " : "", cn);
        off += used;
    }
    fprintf(stderr, "hengevm: device tree: top-level nodes: %s\n", names);
    /* Then /cpus itself: its own properties, then every CPU node's. */
    uint64_t cpus_off = 0;
    uint8_t *cpus = adt_find_path(root, avail, "/cpus", &cpus_off);
    if (!cpus) {
        fprintf(stderr, "hengevm: device tree: the final tree has no /cpus node\n");
        return;
    }
    uint64_t cavail = avail - cpus_off;
    nprop = le32(cpus);
    nchild = le32(cpus + 4);
    fprintf(stderr, "hengevm: device tree: /cpus holds %u propert%s and %u CPU node%s\n",
            nprop, nprop == 1 ? "y" : "ies", nchild, nchild == 1 ? "" : "s");
    off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > cavail) return;
        const char *pname = (const char *)(cpus + off);
        uint32_t size = le32(cpus + off + 32) & 0x7fffffff;
        off += 36;
        if (size > cavail - off) return;
        if (memchr(pname, 0, 32)) dump_cpus_prop(pname, cpus + off, size);
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild && off < cavail; i++) {
        uint8_t *child = cpus + off;
        const char *cn = adt_node_name(child, cavail - off);
        int dummy = 0;
        uint64_t used = adt_walk(child, cavail - off, 0, &dummy, 0, 0);
        if (!used) return;
        uint32_t cp = le32(child);
        fprintf(stderr, "hengevm: device tree:   node \"%s\" (%u propert%s)\n",
                cn ? cn : "?", cp, cp == 1 ? "y" : "ies");
        uint64_t poff = 8;
        for (uint32_t k = 0; k < cp; k++) {
            if (poff + 36 > cavail - off) break;
            const char *pname = (const char *)(child + poff);
            uint32_t size = le32(child + poff + 32) & 0x7fffffff;
            poff += 36;
            if (size > cavail - off - poff) break;
            if (memchr(pname, 0, 32)) dump_cpus_prop(pname, child + poff, size);
            poff += (size + 3) & ~3u;
        }
        off += used;
    }
}

static void dump_cpus_fdt(const uint8_t *b) {
    uint32_t off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t size_struct = be32(b + 36);
    const uint8_t *strings = b + off_strings, *stop = b + off_struct + size_struct;
    const uint8_t *p = b + off_struct;
    const char *node[20] = {0}; /* the node name at each depth, for the /cpus check */
    int depth = 0, in_cpus = 0;
    while (p + 4 <= stop) {
        uint32_t tok = be32(p);
        p += 4;
        if (tok == 9) break;    /* FDT_END */
        if (tok == 4) continue; /* FDT_NOP */
        if (tok == 1) {         /* FDT_BEGIN_NODE */
            const char *name = (const char *)p;
            while (p < stop && *p) p++;
            if (p >= stop) break;
            p++;
            p += (4 - ((uintptr_t)p & 3)) & 3;
            if (p > stop) break;
            depth++;
            node[depth & 19] = name;
            if (depth == 2 && !strcmp(name, "cpus")) {
                in_cpus = 1;
                fprintf(stderr, "hengevm: device tree: /cpus (FDT)\n");
            }
            continue;
        }
        if (tok == 2) { /* FDT_END_NODE */
            if (depth == 2 && in_cpus) in_cpus = 0;
            depth--;
            continue;
        }
        if (tok != 3 || p + 8 > stop) break;
        uint32_t len = be32(p), nameoff = be32(p + 4);
        p += 8;
        if (len > (uint64_t)(stop - p) || nameoff >= be32(b + 32)) return;
        if (in_cpus && memchr(strings + nameoff, 0, be32(b + 32) - nameoff))
            dump_cpus_prop((const char *)(strings + nameoff), p, len);
        p += (len + 3) & ~3u;
    }
}

/* Called once per boot, when the final tree is first held. */
static void dump_cpus(void) {
    if (!ram || final_off + 8 > ram_size) return;
    if (final_adt)
        dump_cpus_adt(ram + final_off, final_span ? final_span : final_len);
    else
        dump_cpus_fdt(ram + final_off);
}

/* Find a node by path (for "/arm-io"): the first child at each step whose name matches. */
static uint8_t *adt_find_path(uint8_t *root, uint64_t avail, const char *path, uint64_t *out_off) {
    if (!path || path[0] != '/') return NULL;
    uint8_t *cur = root;
    uint64_t cur_off = 0;
    const char *p = path + 1;
    while (*p) {
        const char *slash = strchr(p, '/');
        uint32_t namelen = slash ? (uint32_t)(slash - p) : (uint32_t)strlen(p);
        if (namelen > 31) return NULL;
        char name[32];
        memcpy(name, p, namelen);
        name[namelen] = 0;
        if (cur_off + 8 > avail) return NULL;
        uint32_t nprop = le32(cur), nchild = le32(cur + 4);
        if (nprop > 4096 || nchild > 4096) return NULL;
        uint64_t off = 8;
        for (uint32_t i = 0; i < nprop; i++) {
            if (off + 36 > avail) return NULL;
            uint32_t size = le32(cur + off + 32) & 0x7fffffff;
            off += 36;
            if (size > avail - off) return NULL;
            off += (size + 3) & ~3u;
        }
        int found = 0;
        for (uint32_t i = 0; i < nchild; i++) {
            if (cur_off + off + 8 > avail) return NULL;
            uint8_t *child = cur + off;
            const char *cname = adt_node_name(child, avail - (cur_off + off));
            if (cname && !strcmp(cname, name)) { cur = child; cur_off += off; found = 1; break; }
            int dummy = 0;
            uint64_t child_size = adt_walk(child, avail - (cur_off + off), 0, &dummy, 0, 0);
            if (!child_size) return NULL;
            off += child_size;
        }
        if (!found) return NULL;
        p = slash ? slash + 1 : p + namelen;
    }
    if (out_off) *out_off = cur_off;
    return cur;
}

/* The CPU nodes of the held tree, marked as Apple's trees mark them: cpu-id keeps the
   logical index, reg carries the MPIDR affinity (Aff1 1 on the efficiency cluster), and
   cluster-type ('P'/'E', a 4-byte 'P'/'E' value) and cluster-id (Aff1) name the cluster.
   AVPBooter builds the tree flat (reg = cpu-id = index, no cluster keys); the two keys take
   the place of its generic peripheral-frequency and memory-frequency slots, so no node grows
   and the patch needs none of the tree's growth slack. In place only: safe on every poll and
   after XNU's DTEnd is fixed. */
static int patch_cpu_clusters(uint8_t *root, uint64_t avail) {
    if (!cpu_ncpus || !cpu_perf || cpu_perf >= cpu_ncpus) return 0;
    uint64_t cpus_off = 0;
    uint8_t *cpus = adt_find_path(root, avail, "/cpus", &cpus_off);
    if (!cpus) {
        if (!cpu_diag) {
            cpu_diag = 1;
            fprintf(stderr, "hengevm: device tree: no /cpus node to mark the CPU clusters\n");
        }
        return 0;
    }
    uint64_t cavail = avail - cpus_off;
    if (cavail < 8) return 0;
    uint32_t nprop = le32(cpus), nchild = le32(cpus + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t k = 0; k < nprop; k++) {
        if (off + 36 > cavail) return 0;
        uint32_t sz = le32(cpus + off + 32) & 0x7fffffff;
        off += 36;
        if (sz > cavail - off) return 0;
        off += (sz + 3) & ~3u;
    }
    int changed = 0;
    uint32_t marked = 0;
    for (uint32_t idx = 0; idx < nchild && off < cavail; idx++) {
        uint8_t *node = cpus + off;
        int dummy = 0;
        uint64_t used = adt_walk(node, cavail - off, 0, &dummy, 0, 0);
        if (!used) break;
        uint64_t nspan = used;
        uint32_t np = le32(node);
        if (np > 4096) break;
        uint64_t reg_off = 0, cpuid_off = 0, ct_off = 0, cid_off = 0, rename_ct = 0, rename_cid = 0;
        uint32_t ct_size = 0;
        int have_ct = 0, have_cid = 0;
        uint64_t po = 8;
        for (uint32_t k = 0; k < np; k++) {
            if (po + 36 > nspan) break;
            const char *pn = (const char *)(node + po);
            uint32_t sz = le32(node + po + 32) & 0x7fffffff;
            uint64_t vo = po + 36;
            if (sz > nspan - vo) break;
            if (memchr(pn, 0, 32)) {
                if (!strcmp(pn, "reg") && sz == 4) reg_off = po;
                else if (!strcmp(pn, "cpu-id") && sz == 4) cpuid_off = po;
                else if (!strcmp(pn, "cluster-type")) { ct_off = po; ct_size = sz; have_ct = 1; }
                else if (!strcmp(pn, "cluster-id") && sz == 4) { cid_off = po; have_cid = 1; }
                else if (!strcmp(pn, "peripheral-frequency") && sz == 4) rename_ct = po;
                else if (!strcmp(pn, "memory-frequency") && sz == 4) rename_cid = po;
            }
            po = vo + ((sz + 3) & ~3u);
        }
        int is_e = (int)idx >= cpu_perf;
        uint32_t want_reg = (uint32_t)idx | (is_e ? 0x100u : 0u);
        if (reg_off && le32(node + reg_off + 36) != want_reg) {
            put_le32(node + reg_off + 36, want_reg);
            changed++;
        }
        if (cpuid_off && le32(node + cpuid_off + 36) != idx) {
            put_le32(node + cpuid_off + 36, idx);
            changed++;
        }
        if (!have_ct && rename_ct) {
            memset(node + rename_ct, 0, 32);
            memcpy(node + rename_ct, "cluster-type", 12);
            ct_off = rename_ct;
            ct_size = 4;
            have_ct = 1;
            changed++;
        }
        if (have_ct && (ct_size == 1 || ct_size == 2 || ct_size == 4 || ct_size == 8)) {
            uint32_t want = is_e ? (uint32_t)'E' : (uint32_t)'P';
            uint8_t *vp = node + ct_off + 36;
            int same = 1;
            for (uint32_t b = 0; b < ct_size; b++)
                if (vp[b] != (b < 4 ? (uint8_t)(want >> (8 * b)) : 0)) same = 0;
            if (!same) {
                for (uint32_t b = 0; b < ct_size; b++) vp[b] = b < 4 ? (uint8_t)(want >> (8 * b)) : 0;
                changed++;
            }
        } else if (!cpu_diag) {
            cpu_diag = 1;
            fprintf(stderr, "hengevm: device tree: cpu%u has no cluster-type slot to mark\n", idx);
        }
        if (!have_cid && rename_cid) {
            memset(node + rename_cid, 0, 32);
            memcpy(node + rename_cid, "cluster-id", 10);
            cid_off = rename_cid;
            have_cid = 1;
            changed++;
        }
        if (have_cid) {
            uint32_t want = is_e ? 1u : 0u;
            if (le32(node + cid_off + 36) != want) {
                put_le32(node + cid_off + 36, want);
                changed++;
            }
        }
        marked++;
        off += used;
    }
    if (changed && !cpu_diag) {
        cpu_diag = 1;
        fprintf(stderr, "hengevm: device tree: CPU clusters: %u CPU node%s, CPUs 0-%d performance, %d-%d efficiency\n",
                marked, marked == 1 ? "" : "s", cpu_perf - 1, cpu_perf, cpu_ncpus - 1);
    }
    return changed;
}

int hv_dt_fixup_blob(uint8_t *b, uint64_t avail) {
    if (!is_dtb(b, avail)) return 0;
    uint32_t off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t size_strings = be32(b + 32), size_struct = be32(b + 36);
    const uint8_t *strings = b + off_strings, *stop = b + off_struct + size_struct;
    const uint8_t *p = b + off_struct;
    int depth = 0, in_product = 0, changed = 0;
    while (p + 4 <= stop) {
        uint32_t tok = be32(p);
        p += 4;
        if (tok == 9) break;    /* FDT_END */
        if (tok == 4) continue; /* FDT_NOP */
        if (tok == 1) {         /* FDT_BEGIN_NODE: name, NUL-terminated, padded to 4 */
            const uint8_t *name = p;
            while (p < stop && *p) p++;
            if (p >= stop) break;
            p++;
            p += (4 - ((uintptr_t)p & 3)) & 3;
            if (p > stop) break;
            depth++;
            if (depth == 2) in_product = !strcmp((const char *)name, "product");
            continue;
        }
        if (tok == 2) { /* FDT_END_NODE */
            if (depth == 2) in_product = 0;
            depth--;
            continue;
        }
        if (tok != 3 || p + 8 > stop) break; /* FDT_PROP: {len, nameoff, data} */
        uint32_t len = be32(p), nameoff = be32(p + 4);
        p += 8;
        if (len > (uint64_t)(stop - p) || nameoff >= size_strings ||
            !memchr(strings + nameoff, 0, size_strings - nameoff)) break;
        uint8_t *data = (uint8_t *)p;
        p += (len + 3) & ~3u;
        if (p > stop) break;
        const char *pname = (const char *)(strings + nameoff);
        if (want_model[0] && (!strcmp(pname, "sub-product-type") ||
                              !strcmp(pname, "fdr-product-type") || (depth == 1 && !strcmp(pname, "model")))) {
            int r = patch_real ? replace_identity(data, len, pname, want_model, NULL, 0)
                               : replace(data, len, STOCK_MODEL, want_model);
            if (r) changed += r;
        } else if (want_board[0] && !strcmp(pname, "target-type")) {
            int r = patch_real ? replace_identity(data, len, pname, want_board, NULL, 0)
                               : replace(data, len, STOCK_BOARD, want_board);
            if (r) changed += r;
        } else if (depth == 2 && in_product && want_name[0] && !strcmp(pname, "product-name")) {
            int r = patch_real ? replace_identity(data, len, pname, want_name, NULL, 0)
                               : replace(data, len, STOCK_NAME, want_name);
            if (r) changed += r;
        } else if (depth == 2 && in_product && want_soc[0] && !strcmp(pname, "product-soc-name")) {
            int r = patch_real ? replace_identity(data, len, pname, want_soc, NULL, 0)
                               : replace(data, len, STOCK_SOC, want_soc);
            if (r) changed += r;
        } else if (depth == 2 && in_product && display_on && want_display_keys) {
            /* /product's display identity, rewritten in place where the blob
               carries the slots (an FDT property cannot grow or be inserted). */
            if (display_identity_prop(pname, data, len)) changed++;
        } else if (depth == 1 && !strcmp(pname, "compatible")) {
            /* An FDT cannot grow a property in place (no size field to move the tail
               with), so the root list is rewritten only when the new one fits. */
            if (replace_compatible_root(data, len, NULL, 0)) changed++;
        } else {
            changed += identity_prop(pname, data, len, NULL);
        }
    }
    return changed;
}

void hv_dt_fixup_set_display_corner(uint32_t radius) { display_corner_pending = radius; }

void hv_dt_fixup_set_cpu_clusters(int ncpus, int perf) {
    cpu_ready = 0;
    cpu_ncpus_pending = cpu_perf_pending = 0;
    if (ncpus < 1 || perf < 1 || perf >= ncpus) return;
    cpu_ncpus_pending = ncpus;
    cpu_perf_pending = perf;
    cpu_ready = 1;
}

void hv_dt_fixup_set_display_identity(int enabled) {
    display_pending = enabled != 0;
    display_ready = 1;
}

void hv_dt_fixup_set_identity(const HvPlatformId *id) {
    id_ready = 0;
    if (!id) return;
    memcpy(&id_pending, id, sizeof id_pending);
    id_ready = 1;
}

static void wait_thread_done(void);

int hv_dt_fixup_start(uint8_t *r, uint64_t size, uint64_t base, const char *product_name, const char *model_id,
                      const char *soc_name, const char *board_id) {
    wait_thread_done(); /* never re-point ram under a thread that still reads the old one */
    ram = r;
    ram_size = size;
    ram_base = base;
    want_name[0] = want_model[0] = want_soc[0] = want_board[0] = 0;
    want_island_pt = want_subtype = 0;
    want_display_keys = 0;
    display_on = display_ready ? display_pending : 1; /* the switch, or on: as before */
    display_ready = 0;
    display_corner = display_corner_pending; /* 0 when no call: Apple's own value */
    display_corner_pending = 0;
    cpu_ncpus = cpu_perf = 0;
    cpu_diag = 0;
    if (cpu_ready) {
        cpu_ready = 0;
        if (cpu_perf_pending > 0 && cpu_perf_pending < cpu_ncpus_pending) {
            cpu_ncpus = cpu_ncpus_pending;
            cpu_perf = cpu_perf_pending;
        }
        cpu_ncpus_pending = cpu_perf_pending = 0;
    }
    patch_real = 0;
    active = total_changed = ntracked = have_final = final_adt = diag = identity_logged = 0;
    kernel_entered = 0;
    cpus_logged = 0;
    /* The identity set for this machine, or none. One shot: a later start does not inherit it. */
    memset(&identity, 0, sizeof identity);
    if (id_ready) {
        memcpy(&identity, &id_pending, sizeof identity);
        id_ready = 0;
        memset(&id_pending, 0, sizeof id_pending);
    }
    /* id_active, not id_ready: the pending copy is spent above, and the walks below read the
       identity this machine started with. */
    int have_identity = identity.serial[0] || identity.mlb[0] || identity.uuid[0];
    id_active = have_identity ? 1 : 0;
    final_off = final_len = final_span = 0;
    final_pub_len = 0;
    n_final_len_offs = 0;
    ntracked_adt = 0;
    grow_root = NULL;
    grow_final_only = 0;
    grow_ok = 0;
    property_scan_at = 0;
    settled_at = 0;
    scan_phase = SCAN_DONE;
    scan_cursor = 0;
    scan_hits = 0;
    prop_running = 0;
    prop_cursor = 0;
    prop_hits = 0;
    passes = magic_seen = magic_valid = string_hits = 0;
    magic_logged = ba_logged = 0;
    memset(ba_logged_off, 0, sizeof ba_logged_off);
    memset(ba_logged_len, 0, sizeof ba_logged_len);
    started = last_pass = 0;
    /* One switch for the whole tree pass, for the A/B boot: HV_DT_FIXUP=0 (or
       "off") leaves the firmware's tree exactly as it wrote it, so a guest that
       still stops with this pass off says the fault is not in the tree. */
    const char *env = getenv("HV_DT_FIXUP");
    if (env && (!strcmp(env, "0") || !strcmp(env, "off"))) {
        fprintf(stderr, "hengevm: device tree: off (HV_DT_FIXUP=%s)\n", env);
        return 0;
    }
    /* The root's rom is the insert that waits for iBoot's finalize, and so lands
       after the kernel has the tree (see rom_insert above): off unless
       HV_DT_INSERTS=1 (or "on") asks for it. The /product display identity is
       inserted either way, at the first poll after boot_args names the tree. */
    const char *ins = getenv("HV_DT_INSERTS");
    rom_insert = ins && (!strcmp(ins, "1") || !strcmp(ins, "on"));
    if (!r) return 0;
    if (product_name && *product_name) {
        /* Longer than the firmware's slot is fine, and is what Apple's own names are: where the
           tree can grow (the ADT iBoot builds -- replace_identity moves the rest of it along
           and the property's size field follows), the whole name goes in. Where it cannot (an
           FDT blob, or a bare string with no tree found) the firmware's name stays, said once.
           Past this buffer there is nothing to write with, so the name is refused rather than
           cut short: a cut name is a different Mac's. */
        if (strlen(product_name) > sizeof want_name - 1)
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the %u characters the fixup writes; leaving it\n",
                    product_name, (unsigned)(sizeof want_name - 1));
        else snprintf(want_name, sizeof want_name, "%s", product_name);
    }
    if (model_id && *model_id) {
        if (strlen(model_id) > strlen(STOCK_MODEL))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the model slot; leaving it\n", model_id);
        else snprintf(want_model, sizeof want_model, "%s", model_id);
    }
    if (soc_name && *soc_name) {
        if (strlen(soc_name) > strlen(STOCK_SOC))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the chip slot; leaving it\n", soc_name);
        else snprintf(want_soc, sizeof want_soc, "%s", soc_name);
    }
    if (board_id && *board_id) {
        if (strlen(board_id) > strlen(STOCK_BOARD))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the board slot; leaving it\n", board_id);
        else snprintf(want_board, sizeof want_board, "%s", board_id);
    }
    /* The model's own display identity for /product: which keys its real tree
       carries (hv_platform_model_display_keys), the panel's artwork-device-subtype
       value, and -- for a panel with a cut-out -- the cut-out height in points that
       stays the island-notch-location value an iPhone-shaped tree expects. */
    if (want_model[0] && display_on) {
        uint32_t cpx_w = 0, cpx_h = 0, cmm_w = 0, cmm_h = 0, cut_w = 0, cut_h = 0;
        hv_platform_model_display(want_model, &cpx_w, &cpx_h, &cmm_w, &cmm_h, &cut_w, &cut_h);
        (void)cpx_w; (void)cpx_h; (void)cmm_w; (void)cmm_h;
        want_display_keys = hv_platform_model_display_keys(want_model);
        want_subtype = hv_platform_model_artwork(want_model); /* as the model's real tree names it */
        if (cut_h && cut_w) want_island_pt = (cut_h + 1) / 2;
    }
    active = want_name[0] || want_model[0] || want_soc[0] || want_board[0] || want_island_pt ||
             want_display_keys || have_identity || cpu_perf > 0;
    if (active) {
        started = now();
        fprintf(stderr, "hengevm: device tree: watching for the guest's tree (name \"%s\", model \"%s\", chip \"%s\", board \"%s\")\n",
                want_name[0] ? want_name : "-", want_model[0] ? want_model : "-", want_soc[0] ? want_soc : "-",
                want_board[0] ? want_board : "-");
        if (cpu_perf > 0)
            fprintf(stderr, "hengevm: device tree: CPU clusters: CPUs 0-%d performance, %d-%d efficiency\n",
                    cpu_perf - 1, cpu_perf, cpu_ncpus - 1);
    }
    return active;
}

/* Patch an ADT, measuring it first so a value can grow within `room` bytes of root (0: only the
   tree's own span, so nothing outside it can move). `final_only` allows the /product display
   identity insert (see grow_final_only); only patch_final passes it, so a tree copy iBoot is
   still building in iBootStage1 never grows past its own span here. The root's rom insert
   also needs grow_ok and rom_insert (see rom_insert). `may_grow` allows a value too long for
   its slot to move the tail: only the tree `boot_args` names may (grow_ok). Returns strings
   changed, or -1 for no tree. */
static int adt_patch(uint8_t *root, uint64_t avail, uint64_t room, uint64_t *span_out, int final_only,
                     int may_grow) {
    int dummy = 0;
    uint64_t span = adt_walk(root, avail, 0, &dummy, 0, 0);
    if (!span) return -1;
    if (!room) room = span;
    grow_root = root;
    grow_span = span;
    grow_room = room;
    grow_final_only = final_only;
    grow_ok = may_grow;
    int changed = 0;
    adt_walk(root, room, 0, &changed, 1, 0); /* room >= span: a value grown past the tree's old span still walks */
    if (span_out) *span_out = grow_span;
    grow_root = NULL;
    grow_final_only = 0;
    grow_ok = 0;
    return changed;
}

/* Remember a scan-found ADT so every pass re-patches it (see tracked_adt above). */
static void track_adt(uint64_t off, uint64_t span) {
    for (int i = 0; i < ntracked_adt; i++) {
        if (tracked_adt[i] != off) continue;
        if (span > tracked_adt_span[i]) tracked_adt_span[i] = span;
        return;
    }
    if (ntracked_adt < 64) {
        tracked_adt[ntracked_adt] = off;
        tracked_adt_span[ntracked_adt++] = span;
        return;
    }
    /* More copies than the table holds: forget the oldest, which iBoot has
       already moved on from, so the copies built last stay re-patched every poll. */
    memmove(&tracked_adt[0], &tracked_adt[1], 63 * sizeof tracked_adt[0]);
    memmove(&tracked_adt_span[0], &tracked_adt_span[1], 63 * sizeof tracked_adt_span[0]);
    tracked_adt[63] = off;
    tracked_adt_span[63] = span;
}

static int in_tracked_adt(uint64_t hoff) {
    for (int i = 0; i < ntracked_adt; i++)
        if (hoff >= tracked_adt[i] && hoff < tracked_adt[i] + tracked_adt_span[i]) return 1;
    return 0;
}

/* Whether a tree root starts exactly at this tracked copy. A later copy can
   reuse memory inside an earlier tree's old span, so consider_adt must not
   skip a root just because its address lies inside another tracked tree. */
static int is_tracked_adt_start(uint64_t off) {
    for (int i = 0; i < ntracked_adt; i++)
        if (tracked_adt[i] == off) return 1;
    return 0;
}

/* An ADT root, cheaply: {u32 prop_count, u32 child_count}. Nothing marks an ADT (no magic),
   so the counts are the only gate the scan can afford at every position; the walk and the
   path check behind it do the real work. */
static int looks_like_adt_root(const uint8_t *b, uint64_t avail) {
    if (avail < 16) return 0;
    uint32_t nprop = le32(b), nchild = le32(b + 4);
    return nprop > 0 && nprop <= 256 && nchild > 0 && nchild <= 256;
}

/* A copy of the boot tree the scan meets at its own root instead of at an anchor.
   iBoot builds one copy after another, and the copy the kernel takes is not always
   the one an anchor or an early boot_args named: on a Sonoma guest a later copy
   reached the kernel and the guest printed iBoot's eight-character serial and the
   bytes behind it, ending in "target-type" (2026-12-14). The walk must reach the
   tree's end, and /product and /arm-io say it is the boot tree rather than a block
   that happens to look like one. Patched and tracked like an anchored copy, so a
   value iBoot writes back is restored on the next poll. */
static void consider_adt(uint64_t off, uint64_t avail) {
    if (off + 16 > ram_size || is_tracked_adt_start(off)) return;
    if (have_final && off == final_off) return; /* the held tree has its own 1 ms re-patch */
    uint8_t *root = ram + off;
    int dummy = 0;
    uint64_t span = adt_walk(root, avail, 0, &dummy, 0, 0);
    if (!span) return;
    if (!adt_find_path(root, span, "/product", NULL) || !adt_find_path(root, span, "/arm-io", NULL)) return;
    uint64_t room = off + span + 64 <= ram_size ? span + 64 : span;
    uint64_t after = span;
    patch_real = 1; /* its /product and /arm-io name this machine's tree */
    int changed = adt_patch(root, room, room, &after, 0, 0); /* in place only: iBoot still walks this copy */
    if (changed < 0) return;
    track_adt(off, after);
    if (changed) {
        fprintf(stderr, "hengevm: device tree at RAM +%llx: an ADT root with /product and /arm-io; "
                "rewrote %d identity string%s\n", (unsigned long long)off, changed, changed == 1 ? "" : "s");
        total_changed += changed;
    }
}

/* The slack a tree copy iBoot is still building (or its template) may grow
   into: the 64 bytes a longer serial needs. Nothing here may move a live
   tree's tail by more than that in iBootStage1. The finished tree `boot_args`
   names gets the bigger allowance from slack_after. Counted from the tree's
   own end, with no unchecked head start: a byte right behind the tree may be
   another structure, and growing over it would overwrite it. */
static uint64_t room_after(uint64_t off, uint64_t len) {
    uint64_t room = 0, cap = 64;
    while (room < cap && off + len + room < ram_size && ram[off + len + room] == 0) room++;
    return room;
}

/* The slack the finished tree may grow into: the seven display identity
   properties are about 296 bytes and the root's rom is 44 more, so up to 368
   bytes of zero padding after the published length -- the firmware's tree
   buffer is page-padded (the log read 112 bytes to the 16K page end; a buffer
   above that may carry more). A nonzero byte past the tree may be another
   structure, so the growth stops there. Only patch_final uses this: by then
   `boot_args` names the tree, so iBootStage1 is over. */
static uint64_t slack_after(uint64_t off, uint64_t len) {
    uint64_t room = 0, cap = 368;
    while (room < cap && off + len + room < ram_size && ram[off + len + room] == 0) room++;
    return room;
}

/* Whether iBoot is still to finalize the tree: its template carries property values that point
   into its own configuration ("syscfg/...", alone or beside a "macaddr/..." part: /chosen's
   mac-address-ethernet0 and software-behavior, the root's config-number and region-info), which
   iBoot resolves into bytes when it finalizes the tree. While one is left iBoot still walks the
   tree and writes resolved values into it, so the tail must not move under it: an insert or a
   grown slot would leave iBoot writing at where the property was before the move (over the
   bytes now there -- the next property's, or /chosen's crypto-hash-method; the AppleImage4
   "non-sensical crypto hash method" panic, 2026-12-15, and the iBootStage1 reset loop that
   followed). So a tree is only moved once none is left. */
static int adt_unresolved(const uint8_t *p, uint64_t avail, int depth) {
    if (depth > 64 || avail < 8) return 0;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        if (size >= 7 && memmem(p + off, size, "syscfg/", 7)) return 1;
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        int dummy = 0;
        uint64_t used = adt_walk((uint8_t *)p + off, avail - off, 0, &dummy, 0, 0);
        if (!used) return 0;
        if (adt_unresolved(p + off, used, depth + 1)) return 1;
        off += used;
    }
    return 0;
}

/* The largest valid deviceTreeLength any boot_args copy naming the held tree publishes: the length
   iBoot (or a previous grow) put there. 0 when none was found or none is valid yet. */
static uint32_t final_published_len(void) {
    uint32_t best = 0;
    for (int i = 0; i < n_final_len_offs; i++) {
        uint64_t o = final_len_offs[i];
        if (o + 4 > ram_size) continue;
        uint32_t pub = 0;
        memcpy(&pub, ram + o, 4);
        if (pub >= 40 && pub <= (1u << 20) && pub <= ram_size - final_off && pub > best) best = pub;
    }
    return best;
}

/* Rewrite the held final tree in its own format. finalize: called at the kernel's first
   high-VA block, before XNU reads boot_args; iBoot is certainly finished by then, so the
   inserts and a grown slot may run even if the tree has not stood settled for 20 ms, and
   this is the last moment the tree's tail may move. */
static int patch_final(int finalize) {
    patch_real = 1; /* the final tree is this machine's, named by boot_args */
    if (final_adt) {
        /* Walk it fresh: iBoot may rewrite the tree at finalize (resolving its own
           syscfg references, changing a property's size), leaving it longer than
           the length seen when it was held. The old bound then fell short and the
           walk failed, so the final tree stopped being patched at all. */
        uint64_t avail = ram_size - final_off;
        if (avail > (1u << 20)) avail = 1u << 20; /* a boot tree is far smaller */
        int dummy = 0;
        uint64_t walked = adt_walk(ram + final_off, avail, 0, &dummy, 0, 0);
        if (!walked) return 0; /* not a tree at the moment */
        int settled = !adt_unresolved(ram + final_off, walked, 0);
        /* iBoot may still be writing its last placeholders after the references are gone:
           once the tree has been settled for 20 ms (a boot_args-named tree only; a tree the
           tests hand over settled is moved at once), its tail may move. */
        if (!settled) settled_at = 0;
        else if (!settled_at) settled_at = now();
        int have_len = n_final_len_offs > 0;
        int ready = finalize || (settled && (!have_len || now() - settled_at >= 0.02));
        /* The length boot_args publishes now (iBoot updates it at finalize too): a uint32 at
           +104 (deviceTreeLength), with the first bytes of CommandLine right behind it at
           +108. Reading or writing eight bytes there took CommandLine's first four
           characters for the length's high half. */
        if (have_len) {
            uint32_t pub = final_published_len();
            if (pub) {
                final_pub_len = pub;
                final_len = pub;
            }
        }
        uint64_t span = walked;
        /* The room a grown value (and the inserts) may use is the zero run from
           the tree's real end, walked: not from the length boot_args publishes.
           iBoot's finalize can write a length shorter or longer than the tree
           really spans (a page-rounded buffer, or the serialized tree's own
           padding), and counting from max(published, walked) missed the zero gap
           between the two when the published length was past the tree's end: on
           the 0.3.5 (101) second 27 boot only one 40-byte key fit and the rest of
           the model's keys never went in. */
        uint64_t bound = walked + slack_after(final_off, walked);
        if (bound > ram_size - final_off) bound = ram_size - final_off;
        if (bound < walked) bound = walked;
        /* The inserts run while the tree may still grow: on the held tree at each poll
           until the kernel is entered, and certainly in hv_dt_fixup_kernel_entry, which
           runs before XNU's first instruction and freezes the tree. After that only
           in-place writes are made: a tree that grew past the DTEnd XNU fixed from
           boot_args' deviceTreeLength panics in device_tree.c ("Device tree pointer
           outside of device tree region"). A grown slot or the root's rom waits for
           iBoot's references to be resolved and the tree to stand settled for a moment
           (may_grow=ready), except at kernel entry where iBoot is known finished. */
        int ch = adt_patch(ram + final_off, bound, bound, &span, finalize || !kernel_entered,
                           finalize || (!kernel_entered && ready));
        if (ch < 0) return 0;
        {
            int cch = patch_cpu_clusters(ram + final_off, span);
            if (cch > 0) ch += cch;
        }
        /* A grown tree is longer than the length boot_args published: publish the new length
           there too, or the kernel copies a tree missing its tail. Checked every poll, so a
           value iBoot wrote from before the move is put right again. A length already at least
           the tree's span is left as iBoot wrote it (never shrunk). */
        if (have_len) {
            uint32_t want = span > 0xffffffffu ? 0xffffffffu : (uint32_t)span;
            for (int i = 0; i < n_final_len_offs; i++) {
                uint64_t o = final_len_offs[i];
                if (o + 4 > ram_size) continue;
                uint32_t pub = 0;
                memcpy(&pub, ram + o, 4);
                int valid = pub >= 40 && pub <= (1u << 20) && pub <= ram_size - final_off;
                if (valid && pub >= want) continue;
                memcpy(ram + o, &want, 4);
                if (pub != want) final_pub_len = span;
            }
        }
        if (span > final_len) final_len = span;
        final_span = span;
        return ch;
    }
    return hv_dt_fixup_blob(ram + final_off, final_len);
}

int hv_dt_fixup_tree(uint64_t offset, uint64_t len) {
    if (!active) return 0;
    if (have_final && offset == final_off) {
        /* boot_args names the held tree again, maybe with the length iBoot updated
           at finalize: take the longer one so the next patch_final can walk it. */
        if (len >= 40 && len <= (1u << 20) && offset + len <= ram_size && len > final_len) final_len = len;
        return 1;
    }
    if (have_final && !len) return 1;
    if (offset + 40 > ram_size || len < 40 || len > (1u << 20) || offset + len > ram_size) return 0;
    patch_real = 1; /* boot_args names this tree: it is this machine's */
    uint8_t *b = ram + offset;
    int adt = 0, n = 0;
    uint64_t span = 0;
    if (is_dtb(b, len)) {
        n = hv_dt_fixup_blob(b, len);
    } else {
        /* Room past the published length: a short slot (the eight-byte serial) grows
           into the buffer's slack, and patch_final publishes the longer length. */
        uint64_t room = len + room_after(offset, len);
        if (room > ram_size - offset) room = ram_size - offset;
        /* Only a tree iBoot has finished finalizing may move its tail: while a "syscfg/"
           reference is left, iBoot still holds its own references into the tree and a moved
           tail leaves it writing over the wrong bytes. patch_final grows the slot and inserts
           once those are resolved; here an unresolved tree is only patched in place, and the
           inserts wait for patch_final (grow_final_only). */
        int dummy = 0;
        uint64_t measured = adt_walk(b, room, 0, &dummy, 0, 0);
        int may_grow = !kernel_entered && measured && !adt_unresolved(b, measured, 0);
        int ch = adt_patch(b, room, room, &span, 0, may_grow);
        if (ch < 0) return 0; /* neither an FDT blob nor an ADT */
        adt = 1;
        n = ch;
        if (!identity_logged) {
            identity_logged = 1;
            int left = 8;
            log_identity_node(b, len, 0, &left);
        }
    }
    if (have_final) {
        /* A second copy (iBoot's template, or a tree it built from one): patch and
           track it, but the tree boot_args named stays the held final one. */
        if (adt) track_adt(offset, span);
        else {
            int known = 0;
            for (int i = 0; i < ntracked; i++) known |= tracked[i] == offset;
            if (!known && ntracked < 64) tracked[ntracked++] = offset;
        }
        if (n) {
            fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)offset, n, n == 1 ? "" : "s");
            total_changed += n;
        }
        return 1;
    }
    have_final = 1;
    final_off = offset;
    final_len = len;
    final_pub_len = len;
    n_final_len_offs = 0;
    final_span = span;
    final_adt = adt;
    if (adt) {
        int cch = patch_cpu_clusters(b, span);
        if (cch > 0) n += cch;
    }
    fprintf(stderr, "hengevm: device tree: holding the final tree at RAM +%llx (%llu bytes, %s)\n",
            (unsigned long long)offset, (unsigned long long)len, adt ? "Apple ADT" : "FDT");
    if (!cpus_logged) { /* read-only look at what iBoot built, once, after the identity is in */
        cpus_logged = 1;
        dump_cpus();
    }
    if (n) {
        fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                (unsigned long long)offset, n, n == 1 ? "" : "s");
        total_changed += n;
    }
    return 1;
}

/* Patch a tree found by the scan, remembering it so a value iBoot puts back is
   replaced again. */
static void consider(uint64_t off, uint64_t avail) {
    if (!is_dtb(ram + off, avail)) return;
    patch_real = 0; /* only the stock strings: this may be another machine's tree */
    int known = 0;
    for (int i = 0; i < ntracked; i++) known |= tracked[i] == off;
    if (!known && ntracked < 64) tracked[ntracked++] = off;
    int n = hv_dt_fixup_blob(ram + off, avail);
    if (n) {
        fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d identity string%s\n",
                (unsigned long long)off, n, n == 1 ? "" : "s");
        total_changed += n;
    }
}

/* boot_args names the final tree's exact address: DeviceTreeP at +96 (q[12]),
   length at +104 (q[13]); try +88 (q[11]) too in case this revision has no
   machineType. DeviceTreeP is a kASLR-slid VIRTUAL address (0xfffffe…): physical
   is vaddr - virt_base + phys_base, as m1n1's boot protocol documents. The magic
   check decides which candidate is right. */
static uint64_t dt_phys(uint64_t v, uint64_t virt_base, uint64_t phys_base) {
    if (v >> 40 == 0xfffffe && virt_base) return v - virt_base + phys_base;
    return v; /* already physical */
}

/* A quick gate before the full parse: an FDT magic, or an ADT root with sane
   nonzero counts. Keeps the walker off obvious garbage. */
static int looks_like_tree(const uint8_t *b, uint64_t avail) {
    if (avail < 40) return 0;
    if (be32(b) == 0xd00dfeed) return 1;
    uint32_t nprop = le32(b), nchild = le32(b + 4);
    return nprop > 0 && nprop <= 4096 && nchild <= 4096;
}

static void find_boot_args_tree(void) {
    for (uint64_t off = 0; off + 0x1000 <= ram_size; off += 0x4000) {
        const uint64_t *q = (const uint64_t *)(ram + off);
        const uint16_t *h = (const uint16_t *)(ram + off);
        if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* revision, version */
        if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size)
            continue;
        if (ba_logged < 3) {
            int seen = 0;
            for (int i = 0; i < ba_logged; i++)
                if (ba_logged_off[i] == off && ba_logged_len[i] == (uint32_t)q[13]) seen = 1;
            if (!seen) {
                ba_logged_off[ba_logged] = off;
                ba_logged_len[ba_logged] = (uint32_t)q[13];
                ba_logged++;
                uint64_t pa = dt_phys(q[12], q[1], q[2]);
                fprintf(stderr, "hengevm: device tree: boot_args at RAM +%llx: virt_base=%llx phys_base=%llx devtree=%llx -> phys %llx, len %u\n",
                        (unsigned long long)off, (unsigned long long)q[1], (unsigned long long)q[2],
                        (unsigned long long)q[12], (unsigned long long)pa, (uint32_t)q[13]);
                if (pa >= ram_base && pa - ram_base + 16 <= ram_size) {
                    const uint8_t *d = ram + (pa - ram_base);
                    fprintf(stderr, "hengevm: device tree:   bytes at the tree: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                            d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
                }
            }
        }
        const uint64_t cand[2] = {q[12], q[11]};
        const uint32_t clen[2] = {(uint32_t)q[13], (uint32_t)q[12]};
        for (int c = 0; c < 2; c++) {
            uint64_t dt_pa = dt_phys(cand[c], q[1], q[2]);
            uint32_t dt_len = clen[c];
            if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
                dt_pa - ram_base + dt_len > ram_size) continue;
            uint64_t dt_off = dt_pa - ram_base;
            if (looks_like_tree(ram + dt_off, dt_len) && hv_dt_fixup_tree(dt_off, dt_len)) {
                /* Every boot_args copy naming the held tree has its length field remembered, so a
                   tree that grows is published in the copy XNU reads, whichever one that is. */
                if (c == 0 && dt_off == final_off && n_final_len_offs < FINAL_LEN_OFFS) {
                    uint64_t lo = off + 104;
                    int seen = 0;
                    for (int i = 0; i < n_final_len_offs; i++) seen |= final_len_offs[i] == lo;
                    if (!seen && lo + 4 <= ram_size) final_len_offs[n_final_len_offs++] = lo;
                }
                break; /* keep looking: iBoot may write a later boot_args naming another tree */
            }
        }
    }
}

/* The surest anchor: the product-name string the kernel displays. boot_args may
   point at a wrapped tree, and the magic may sit at any alignment, so find the
   string itself, then the tree header before it. If the tree parses, both strings
   are rewritten through it; if its format is opaque, the display string is patched
   in place (safe for product-name; the model identifier is left to a real tree).
   A bare string has no slot to grow: a name longer than the stock one ends here, and
   the firmware's own stays. */
static void patch_name_in_place(uint64_t off) {
    uint32_t sl = (uint32_t)strlen(STOCK_NAME) + 1, n = (uint32_t)strlen(want_name) + 1;
    if (!want_name[0] || n > sl || memcmp(ram + off, STOCK_NAME, sl)) return;
    memcpy(ram + off, want_name, n);
    memset(ram + off + n, 0, sl - n);
    total_changed++;
    fprintf(stderr, "hengevm: device tree: patched product-name in place at RAM +%llx\n", (unsigned long long)off);
}

/* The final tree is not always one boot_args names. On macOS 27's installer and recovery stages
   (field log, 2026-12-09: five boots, the tree found on one of them) no readable boot_args names
   an ADT, the scan sees no FDT magic because the tree is an ADT, and only the product name's
   string is anchored. Patching that string alone leaves a Mac whose name says one thing while its
   model, serial, board serial and UUID are still the stock VirtualMac2,1 ones — a different machine
   from the one the previous boot showed, and the machine identity is what account, FileVault and
   activation state are tied to. Every identity property is in the same ADT, so find the node that
   owns the string, check that it is the boot tree (/product's product-name, /arm-io beside it), and
   rewrite the whole identity in place. Values only: the tree keeps its size and address, so no
   length has to be published. */
static int patch_adt_containing(uint64_t hoff) {
    uint64_t floor = hoff > (1u << 21) ? hoff - (1u << 21) : 0; /* a boot tree is under 1 MB */
    for (uint64_t r = hoff & ~3ull; r > floor; r -= 4) {
        uint32_t nprop = le32(ram + r), nchild = le32(ram + r + 4);
        if (!nprop || nprop > 256 || !nchild || nchild > 256) continue;
        int dummy = 0;
        uint64_t span = adt_walk(ram + r, ram_size - r, 0, &dummy, 0, 0);
        if (!span || span > ram_size - r || r + span <= hoff) continue;
        uint8_t *product = adt_find_path(ram + r, span, "/product", NULL);
        uint32_t psz = 0;
        if (!product) continue;
        const uint8_t *name = adt_prop_value(product, span - (uint64_t)(product - (ram + r)),
                                             "product-name", &psz);
        if (name != ram + hoff) continue;
        if (!adt_find_path(ram + r, span, "/arm-io", NULL)) continue;
        /* A tree found by its name has no published buffer size. iBoot's tree buffers carry a few
           kilobytes more than the tree itself, so a short serial may use a little of that; values
           that already fit never touch a byte past the tree. */
        uint64_t room = r + span + 64 <= ram_size ? span + 64 : span;
        uint64_t after = span;
        patch_real = 1; /* the tree that owns this product name is this machine's */
        int changed = adt_patch(ram + r, room, room, &after, 0, 0);
        if (changed < 0) changed = 0;
        else track_adt(r, after); /* iBoot may write its placeholders into it later: keep patching */
        fprintf(stderr, "hengevm: device tree: the name sits in an ADT at RAM +%llx (%llu bytes, no boot_args "
                "naming it): rewrote %d identity string%s in place\n", (unsigned long long)r,
                (unsigned long long)span, changed, changed == 1 ? "" : "s");
        total_changed += changed;
        return 1;
    }
    return 0;
}

/* The same backward walk, but anchored by a property name rather than a value: a tree whose
   product name is not the stock one still carries serial-number and the rest. */
static int patch_adt_containing_prop(uint64_t hoff) {
    uint64_t floor = hoff > (1u << 21) ? hoff - (1u << 21) : 0;
    for (uint64_t r = hoff & ~3ull; r > floor; r -= 4) {
        uint32_t nprop = le32(ram + r), nchild = le32(ram + r + 4);
        if (!nprop || nprop > 256 || !nchild || nchild > 256) continue;
        int dummy = 0;
        uint64_t span = adt_walk(ram + r, ram_size - r, 0, &dummy, 0, 0);
        if (!span || hoff < r || hoff >= r + span) continue;
        if (!adt_find_path(ram + r, span, "/product", NULL) ||
            !adt_find_path(ram + r, span, "/arm-io", NULL)) continue;
        uint64_t room = r + span + 64 <= ram_size ? span + 64 : span;
        uint64_t after = span;
        patch_real = 1; /* its serial-number names this machine's tree */
        int changed = adt_patch(ram + r, room, room, &after, 0, 0);
        if (changed < 0) changed = 0;
        else track_adt(r, after);
        fprintf(stderr, "hengevm: device tree: an ADT at RAM +%llx (%llu bytes) carries serial-number; "
                "rewrote %d identity string%s in place\n", (unsigned long long)r,
                (unsigned long long)span, changed, changed == 1 ? "" : "s");
        total_changed += changed;
        return 1;
    }
    return 0;
}

/* The magic of an FDT whose strings block holds the hit. */
static int patch_fdt_containing(uint64_t hoff) {
    uint64_t floor = hoff > (1u << 20) ? hoff - (1u << 20) : 0;
    for (uint64_t b = hoff & ~3ull; b > floor; b -= 4) {
        const uint8_t *c = ram + b;
        if (c[0] != 0xd0 || c[1] != 0x0d || c[2] != 0xfe || c[3] != 0xed) continue;
        if (!is_dtb(c, ram_size - b) || b + be32(c + 4) <= hoff) continue;
        patch_real = 1; /* its stock name or serial-number names this machine's tree */
        hv_dt_fixup_tree(b, be32(c + 4));
        return 1;
    }
    return 0;
}

/* A tree is not always found by its product name: iBoot on a Sonoma guest builds one whose name
   is already the chosen one, while its serial, board serial, model number and UUID are still the
   firmware's. Every one of those trees has a serial-number property, so its name anchors the tree
   even when no stock string is left. */
/* One slice of the property anchor scan: every copy in RAM, not the first. iBoot's
   template precedes the tree it builds the final one from, and patching the template
   alone left the guest with the firmware's eight-character serial and stock
   target-type written in afterwards (Sonoma's garbled serial; macOS 27's
   VirtualMac2,1 model identifier). Copies already tracked or held need no search,
   so their hits are skipped. Returns 1 when the scan is done, 0 on the deadline
   with its cursor kept for the next poll. */
static int property_scan_slice(double deadline) {
    static const char marker[] = "serial-number";
    while (prop_cursor + sizeof marker <= ram_size && prop_hits < 4096) {
        if (now() >= deadline) return 0;
        uint64_t win = 8ull << 20;
        uint64_t avail = ram_size - prop_cursor;
        uint64_t len = avail < win + sizeof marker - 1 ? avail : win + sizeof marker - 1;
        const uint8_t *hit = memmem(ram + prop_cursor, (size_t)len, marker, sizeof marker);
        if (!hit) {
            prop_cursor += win;
            continue;
        }
        uint64_t hoff = (uint64_t)(hit - ram);
        prop_hits++;
        prop_cursor = hoff + sizeof marker;
        if (in_tracked_adt(hoff)) continue;
        if (have_final && hoff >= final_off && hoff < final_off + final_span) continue;
        int tracked_fdt = 0;
        for (int i = 0; i < ntracked; i++) {
            uint64_t t = tracked[i];
            if (t + 40 <= ram_size && is_dtb(ram + t, ram_size - t) &&
                hoff >= t && hoff < t + be32(ram + t + 4))
                tracked_fdt = 1;
        }
        if (tracked_fdt) continue;
        patch_fdt_containing(hoff);
        patch_adt_containing_prop(hoff);
    }
    return 1;
}

/* One slice of the product-name anchor search. No have_final early-out: a held
   final tree does not cover the other copies iBoot built (or its template), and
   those are the ones a later finalization overwrites. The anchors below skip what
   patch_final already owns. Returns 1 when the search is over (a tree was patched,
   or no stock name is left), 0 when the deadline came first with its cursor kept
   for the next poll. */
static int string_scan_slice(double deadline) {
    size_t nlen = strlen(STOCK_NAME) + 1; /* the property value, NUL included */
    while (scan_cursor + nlen <= ram_size) {
        /* Once boot_args names the final tree, the copies the string anchor would patch
           are no longer what the kernel takes: patch_final owns the named tree and the
           property anchor (1 Hz) covers later copies. On a ≤3 GB boot this scan reached
           iBoot's template at RAM +40e00000 during handoff and rewrote it while the
           kernel was starting its CPUs; on 4 GB its slower page scan let boot_args
           arrive first and the string phase was skipped. */
        if (have_final) return 1;
        if (now() >= deadline) return 0;
        uint64_t win = 8ull << 20;
        uint64_t avail = ram_size - scan_cursor;
        uint64_t len = avail < win + nlen - 1 ? avail : win + nlen - 1;
        const uint8_t *hit = memmem(ram + scan_cursor, (size_t)len, STOCK_NAME, nlen);
        if (!hit) {
            scan_cursor += win;
            continue;
        }
        uint64_t hoff = (uint64_t)(hit - ram);
        string_hits++;
        scan_hits++;
        if (scan_hits <= 3)
            fprintf(stderr, "hengevm: device tree: product-name string at RAM +%llx\n", (unsigned long long)hoff);
        /* The tree's magic precedes the string; walk back to the nearest valid
           header whose span reaches the string. */
        uint64_t floor = hoff > (1u << 20) ? hoff - (1u << 20) : 0;
        int found = 0;
        for (uint64_t b = hoff & ~3ull; b > floor; b -= 4) {
            const uint8_t *c = ram + b;
            if (c[0] != 0xd0 || c[1] != 0x0d || c[2] != 0xfe || c[3] != 0xed) continue;
            if (!is_dtb(c, ram_size - b) || b + be32(c + 4) <= hoff) continue;
            fprintf(stderr, "hengevm: device tree: the string sits in a tree at RAM +%llx (%u bytes)\n",
                    (unsigned long long)b, be32(c + 4));
            hv_dt_fixup_tree(b, be32(c + 4));
            found = 1;
            break;
        }
        if (found) return 1; /* the property anchor still gets its pass, as before */
        if (patch_adt_containing(hoff)) return 1;
        if (scan_hits <= 3)
            fprintf(stderr, "hengevm: device tree: no tree magic before the string at +%llx; patching the string\n",
                    (unsigned long long)hoff);
        patch_name_in_place(hoff);
        scan_cursor = hoff + nlen;
    }
    return 1;
}

/* One scan pass, in slices. The poll loop starts a pass (SCAN_TRACKED) when
   SCAN_EVERY has elapsed since the last one started, and then calls this once per
   poll with a deadline a few milliseconds out; it returns at the deadline with the
   phase and cursor kept, so boot_args is read and the final tree patched between
   slices. A small buffer (the tests) finishes the whole pass in one call. The order
   is the one the single-call pass had: tracked FDT copies, the page-aligned and
   16-byte scans (which recognise ADT roots), then the name or property anchor.
   boot_args itself is read by the poll loop, not here. */
static void scan_slice(double deadline) {
    for (;;) {
        if (scan_phase != SCAN_DONE && now() >= deadline) return;
        if (scan_phase == SCAN_TRACKED) {
            passes++;
            /* Trees already found may have had a value put back. */
            for (int i = 0; i < ntracked; i++) {
                if (tracked[i] + 40 > ram_size || !is_dtb(ram + tracked[i], ram_size - tracked[i])) continue;
                int n = hv_dt_fixup_blob(ram + tracked[i], ram_size - tracked[i]);
                if (n) {
                    fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s again\n",
                            (unsigned long long)tracked[i], n, n == 1 ? "" : "s");
                    total_changed += n;
                }
            }
            scan_cursor = 0;
            scan_hits = 0;
            scan_phase = SCAN_PAGES;
            continue;
        }
        if (scan_phase == SCAN_PAGES) {
            /* Page-aligned trees anywhere in RAM: iBoot may load the tree high. An ADT
               carries no magic, so a page that starts one is recognised by its root and
               patched the same way, anchors or not (see consider_adt). */
            uint64_t n = 0;
            while (scan_cursor + 40 <= ram_size) {
                uint64_t off = scan_cursor;
                const uint8_t *b = ram + off;
                if (b[0] != 0xd0 || b[1] != 0x0d || b[2] != 0xfe || b[3] != 0xed) {
                    if (looks_like_adt_root(b, ram_size - off)) consider_adt(off, ram_size - off);
                } else {
                    magic_seen++;
                    if (!is_dtb(b, ram_size - off)) {
                        if (magic_logged < 5) {
                            magic_logged++;
                            fprintf(stderr, "hengevm: device tree: magic at RAM +%llx, header rejected (ver %u, total %u, struct@%u, strings@%u)\n",
                                    (unsigned long long)off, be32(b + 20), be32(b + 4), be32(b + 8), be32(b + 12));
                        }
                    } else {
                        magic_valid++;
                        consider(off, ram_size - off);
                    }
                }
                scan_cursor += 0x1000;
                if ((++n & 255) == 0 && now() >= deadline) return;
            }
            scan_cursor = 0;
            scan_phase = SCAN_FINE;
            continue;
        }
        if (scan_phase == SCAN_FINE) {
            /* Finer: iBoot's heap allocations are 16-byte aligned, not always page-aligned. */
            uint64_t limit = ram_size < SCAN_WINDOW ? ram_size : SCAN_WINDOW;
            uint64_t n = 0;
            while (scan_cursor + 40 <= limit) {
                uint64_t off = scan_cursor;
                const uint8_t *b = ram + off;
                if (b[0] == 0xd0 && b[1] == 0x0d && b[2] == 0xfe && b[3] == 0xed) consider(off, limit - off);
                else if (looks_like_adt_root(b, limit - off)) consider_adt(off, limit - off);
                scan_cursor += 16;
                if ((++n & 65535) == 0 && now() >= deadline) return;
            }
            scan_cursor = 0;
            scan_hits = 0;
            prop_running = 0;
            /* The string anchors are the expensive part (a whole-RAM search per pass). While no
               tree is held they can find the only copy; once one is held, its copies are tracked
               and the root scan above reaches a later one, so the property anchor runs at its
               own 1 Hz pace. */
            scan_phase = have_final ? SCAN_PROPERTY : SCAN_STRING;
            continue;
        }
        if (scan_phase == SCAN_STRING) {
            /* The named final tree takes over as soon as boot_args names it: skip the
               whole-RAM string anchor then, as a pass that ended after boot_args arrived
               always did. */
            if (!have_final && !string_scan_slice(deadline)) return;
            scan_phase = SCAN_PROPERTY;
            continue;
        }
        if (scan_phase == SCAN_PROPERTY) {
            if (!prop_running) {
                double t = now();
                if (t - property_scan_at < 1) { /* the scan repeats; this need not run on each pass */
                    scan_phase = SCAN_DONE;
                    return;
                }
                property_scan_at = t;
                prop_running = 1;
                prop_cursor = 0;
                prop_hits = 0;
            }
            if (!property_scan_slice(deadline)) return;
            prop_running = 0;
            scan_phase = SCAN_DONE;
            return;
        }
        return; /* SCAN_DONE */
    }
}

/* Re-patch the tracked ADTs. The scan's anchors patch each copy once and
   remember it, and iBoot then writes its placeholders (the eight-character
   serial, the stock target-type) into the same buffer when it finalizes the
   tree -- the garbled serial and the missing chip a Sonoma guest printed,
   because the next pass came up to 50 ms later and the kernel copies the tree
   within milliseconds of the finalize. The boot_args-named final tree gets
   this treatment at the poll's own cadence; the tracked copies get it too. */
static int repatch_tracked_adts(void) {
    patch_real = 1; /* every tracked copy is this machine's */
    int changed = 0;
    for (int i = 0; i < ntracked_adt; i++) {
        uint64_t span = tracked_adt_span[i];
        if (tracked_adt[i] + span > ram_size) continue;
        uint64_t room = tracked_adt[i] + span + 64 <= ram_size ? span + 64 : span;
        uint64_t after = span;
        int n = adt_patch(ram + tracked_adt[i], room, room, &after, 0, 0);
        if (n < 0) continue;
        tracked_adt_span[i] = after;
        if (n) {
            fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s again\n",
                    (unsigned long long)tracked_adt[i], n, n == 1 ? "" : "s");
            total_changed += n;
            changed += n;
        }
    }
    return changed;
}

static void poll_locked(void) {
    if (!atomic_load(&active)) return;
    double t = now();
    if (t - started > GIVE_UP) {
        fprintf(stderr, "hengevm: device tree: giving up after %.0f s (%d rewritten)\n", GIVE_UP, total_changed);
        active = 0;
        return;
    }
    if (ntracked_adt) repatch_tracked_adts();
    /* Read boot_args at every poll, before the scan slices: iBoot writes it while it
       still finalizes the tree it names, and the kernel takes the tree within
       milliseconds. Reading it only once at the end of a scan pass over gigabytes of
       RAM put the hold of the final tree after the kernel had started on the 0.3.5
       (101) second macOS 27 boot. */
    find_boot_args_tree();
    /* The final tree, once boot_args has named it: re-patch at once, no throttle. */
    if (have_final) {
        int n = patch_final(0);
        if (n) {
            fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)final_off, n, n == 1 ? "" : "s");
            total_changed += n;
        }
    }
    /* The scan runs in slices so the next poll can patch the final tree and read
       boot_args again within SCAN_SLICE; a new pass starts SCAN_EVERY after the last
       one began (a pass that took longer runs back to back, as before). A held tree is
       not the last word: iBoot builds copies after the one an earlier boot_args named,
       and the copy the kernel takes keeps the firmware's serial when nothing ever finds
       it (Sonoma's garbled serial). The scan knows an ADT by its root, so a later copy
       needs no anchor, and everything it finds is tracked and re-patched every poll
       until stop() ends the window. */
    if (scan_phase == SCAN_DONE) {
        if (t - last_pass < SCAN_EVERY) return;
        last_pass = t;
        scan_phase = SCAN_TRACKED;
    }
    scan_slice(now() + SCAN_SLICE);
}

void hv_dt_fixup_poll(void) {
    if (!atomic_load(&active)) return;
    pthread_mutex_lock(&fixup_lock);
    poll_locked();
    pthread_mutex_unlock(&fixup_lock);
}

void hv_dt_fixup_kernel_entry(void) {
    if (!atomic_load(&active) || kernel_entered) return;
    pthread_mutex_lock(&fixup_lock);
    if (atomic_load(&active) && !kernel_entered) {
        /* boot_args is in RAM by now (iBoot writes it before it jumps to the kernel): find it
           and finish the tree synchronously, before the kernel's first instruction reads its
           length into DTEnd. From here on the tree may not grow, except for the final patch
           below: freezing before the scan keeps other copies the scan finds in place only. */
        kernel_entered = 1;
        find_boot_args_tree();
        if (have_final) {
            int n = patch_final(1);
            if (n) {
                fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s at kernel entry\n",
                        (unsigned long long)final_off, n, n == 1 ? "" : "s");
                total_changed += n;
            }
        }
        fprintf(stderr, "hengevm: device tree: kernel entry: tree %s, %llu bytes\n",
                have_final ? "frozen" : "not found (no boot_args tree)", (unsigned long long)final_span);
    }
    pthread_mutex_unlock(&fixup_lock);
}

static void *scan_thread(void *arg) {
    (void)arg;
    while (atomic_load(&active)) {
        hv_dt_fixup_poll();
        usleep(1000);
    }
    atomic_store(&scan_busy, 0);
    return NULL;
}

/* Wait until no scan thread is reading ram any more. */
static void wait_thread_done(void) {
    while (atomic_load(&scan_busy)) usleep(1000);
}

void hv_dt_fixup_run(void) {
    wait_thread_done(); /* a previous thread may still be draining from an earlier boot */
    pthread_t t;
    atomic_store(&scan_busy, 1); /* before create: the thread may finish before this call looks */
    if (pthread_create(&t, NULL, scan_thread, NULL) != 0) atomic_store(&scan_busy, 0);
    else pthread_detach(t);
}

void hv_dt_fixup_stop(void) {
    int was_active = atomic_exchange(&active, 0);
    wait_thread_done();
    if (!was_active) return;
    fprintf(stderr, "hengevm: device tree: scan stopped after %llu passes (%llu tree magic seen, %llu valid, %llu name strings); %d string%s rewritten%s\n",
            (unsigned long long)passes, (unsigned long long)magic_seen, (unsigned long long)magic_valid,
            (unsigned long long)string_hits, total_changed, total_changed == 1 ? "" : "s",
            total_changed ? "" : ", the guest keeps its own name");
}
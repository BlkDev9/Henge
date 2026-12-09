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
   GPU frame, by which point the kernel has the tree in its registry. */

#define STOCK_NAME "Apple Virtual Machine 1"
#define STOCK_MODEL "VirtualMac2,1"
#define SCAN_WINDOW (256ull << 20)
#define SCAN_EVERY 0.05
#define GIVE_UP 120.0

static uint8_t *ram;
static uint64_t ram_size, ram_base;
static char want_name[32], want_model[32];
/* The machine's identity (hv_dt_fixup_set_identity): taken by start() and cleared there, so it
   applies to the machine it was set for and no other. */
static HvPlatformId id_pending, identity;
static int id_ready;  /* set by hv_dt_fixup_set_identity, taken (and cleared) by start */
static int id_active; /* this machine's identity is in `identity` */
static _Atomic int active; /* the scan thread reads it; stop() clears it from the guest thread */
static _Atomic int scan_busy; /* 1 while the scan thread is inside a pass; stop() waits for it, so the RAM the
                                 thread reads is never freed under it (a guest restart tore the machine down
                                 while the thread still scanned -> SIGSEGV in hv_dt_fixup_poll) */
static int total_changed, diag;
static double started, last_pass;
static uint64_t tracked[8];
static int ntracked;
static uint64_t final_off, final_len; /* the tree boot_args names, once known */
static int have_final, final_adt; /* final_adt: Apple's magic-less ADT, not an FDT blob */
/* SEP node injection (HV_SEP): the boot_args q-word holding the final tree's length, so a grown tree can
   tell boot_args its new size, and whether the one attempt has been made. */
static uint8_t *ba_len_slot;
static int sep_tried;
static int sep_decl = -1; /* cached answer from /chosen: -1 until the final tree is held */
static uint64_t passes, magic_seen, magic_valid, string_hits; /* what the scan saw, for the stop summary */
static int magic_logged, ba_logged;

/* HV_SEP as a switch: Settings > Performance writes "1" or "0", so presence alone cannot mean on. */
static int want_sep(void) {
    const char *v = getenv("HV_SEP");
    return v && *v && strcmp(v, "0") != 0 && strcmp(v, "off") != 0 && strcmp(v, "false") != 0;
}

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

/* A flattened device tree (v17 header), whole within avail. */
static int is_dtb(const uint8_t *b, uint64_t avail) {
    if (avail < 40 || be32(b) != 0xd00dfeed) return 0;
    uint32_t total = be32(b + 4), off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t version = be32(b + 20), size_strings = be32(b + 32), size_struct = be32(b + 36);
    if (version < 16 || version > 18 || total < 40 || total > (1u << 20) || total > avail) return 0;
    return off_struct < total && off_strings < total && size_struct <= total - off_struct &&
           size_strings <= total - off_strings;
}

/* A shorter string is NUL-padded to the property's length: the tree is edited
   in place, and device-tree strings are read as C strings. The slot may be
   larger than the stock string (a fixed-size field), so only its prefix needs
   to match. Only the stock value is replaced, so another pass changes nothing,
   and a value iBoot put back is replaced again. */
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
static int replace_identity(uint8_t *data, uint32_t len, const char *prop, const char *want) {
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len < wl) {
        if (!diag) {
            diag = 1;
            fprintf(stderr, "hengevm: device tree: %s is %u bytes, too short for \"%s\"; leaving it\n", prop, len, want);
        }
        return 0;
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

/* The identity properties, by name, in one place: the ADT walk and the FDT walk both use it. */
static int identity_prop(const char *name, uint8_t *data, uint32_t len) {
    if (!id_active) return 0;
    if (!strcmp(name, "serial-number")) return replace_identity(data, len, name, identity.serial);
    if (!strcmp(name, "mlb-serial-number")) return replace_identity(data, len, name, identity.mlb);
    /* The part number System Information shows beside the model identifier. The firmware's tree
       may leave it as a reference into its own configuration ("syscfg/Mod#/..."), which no guest
       reads as a model number, so it is replaced by name like the serials. */
    if (!strcmp(name, "model-number") && identity.model_number[0])
        return replace_identity(data, len, name, identity.model_number);
    if (!strcmp(name, "system-id") && len == 16 && memcmp(data, identity.uuid, 16)) {
        memcpy(data, identity.uuid, 16); /* sixteen raw bytes, as the firmware writes it */
        return 1;
    }
    return 0;
}

/* One mismatch is worth the whole story: the slot's real size and value say
   whether the firmware differs from what this expects. A value already rewritten
   is not a mismatch. */
static void mismatch(const char *prop, const uint8_t *data, uint32_t len, const char *stock, const char *want) {
    if (diag) return;
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len >= wl && memcmp(data, want, wl) == 0) return;
    diag = 1;
    fprintf(stderr, "hengevm: device tree: %s is %u bytes \"%.*s\" (stock \"%s\", wanted \"%s\"); leaving it\n",
            prop, len, (int)(len < 60 ? len : 60), (const char *)data, stock, want);
}

/* Apple's ADT (m1n1 proxyclient/m1n1/adt.py): no magic. A node is {u32 prop_count,
   u32 child_count, prop_count properties, child_count child nodes}; a property is
   {char name[32], u32 size, u8 value[size & 0x7fffffff]}, each property 4-aligned.
   Patch identity properties by name and stock value — "model" by name leaves the
   "compatible" array (driver matching) alone. Returns bytes consumed, 0 on error.
   apply=0 only measures the node: the same walk checks a candidate root before
   anything is written to it. */
static uint64_t adt_walk(uint8_t *p, uint64_t avail, int depth, int *changed, int apply) {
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
        if (apply && memchr(name, 0, 32)) {
            if (want_model[0] && !strcmp(name, "model"))
                *changed += replace(p + off, size, STOCK_MODEL, want_model);
            else if (want_name[0] && !strcmp(name, "product-name"))
                *changed += replace(p + off, size, STOCK_NAME, want_name);
            else
                *changed += identity_prop(name, p + off, size);
        }
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        uint64_t used = adt_walk(p + off, avail - off, depth + 1, changed, apply);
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
            uint64_t child_size = adt_walk(child, avail - (cur_off + off), 0, &dummy, 0);
            if (!child_size) return NULL;
            off += child_size;
        }
        if (!found) return NULL;
        p = slash ? slash + 1 : p + namelen;
    }
    if (out_off) *out_off = cur_off;
    return cur;
}

/* An ADT node parsed for a rebuild. The SEP node has to be added to /arm-io, which changes the tree's
   size, so unlike the in-place string edits the tree is re-serialized. Brought in from Rocket9876/Henge
   with the SEP emulation; the node convention is the one adt_walk already reads. */
typedef struct AdtNode {
    uint8_t *data;
    uint64_t size;
    uint32_t nprop, nchild;
    struct AdtNode **children;
} AdtNode;

static uint64_t adt_parse_node(uint8_t *p, uint64_t avail, AdtNode *node) {
    if (avail < 8) return 0;
    node->data = p;
    node->nprop = le32(p);
    node->nchild = le32(p + 4);
    if (node->nprop > 4096 || node->nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < node->nprop; i++) {
        if (off + 36 > avail) return 0;
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        off += (size + 3) & ~3u;
    }
    node->children = calloc(node->nchild ? node->nchild : 1, sizeof(AdtNode *));
    if (!node->children) return 0;
    for (uint32_t i = 0; i < node->nchild; i++) {
        if (off >= avail) return 0;
        AdtNode *child = calloc(1, sizeof(AdtNode));
        if (!child) return 0;
        uint64_t used = adt_parse_node(p + off, avail - off, child);
        if (!used) return 0;
        node->children[i] = child;
        off += used;
    }
    node->size = off;
    return off;
}

static void adt_free_node(AdtNode *node) {
    if (!node) return;
    for (uint32_t i = 0; i < node->nchild; i++) adt_free_node(node->children[i]);
    free(node->children);
    free(node);
}

static uint64_t adt_serialize_node(AdtNode *node, uint8_t *buf, uint8_t *base, uint64_t avail) {
    if (avail < 8) return 0;
    uint8_t *p = buf;
    uint32_t nprop = node->nprop, nchild = node->nchild;
    memcpy(p, &nprop, 4); p += 4;
    memcpy(p, &nchild, 4); p += 4;
    uint64_t src_off = 8;
    for (uint32_t i = 0; i < node->nprop; i++) {
        if (src_off + 36 > node->size) return 0;
        uint32_t size = le32(node->data + src_off + 32) & 0x7fffffff;
        if (src_off + 36 + size > node->size) return 0;
        if ((uint64_t)(p - buf) + 36 + size + 4 > avail) return 0;
        memcpy(p, node->data + src_off, 36 + size);
        p += 36 + size;
        while (((uint8_t *)p - base) & 3) *p++ = 0;
        src_off += 36 + ((size + 3) & ~3u);
    }
    for (uint32_t i = 0; i < node->nchild; i++) {
        uint64_t used = adt_serialize_node(node->children[i], p, base, avail - (uint64_t)(p - buf));
        if (!used) return 0;
        p += used;
    }
    return (uint64_t)(p - buf);
}

#define PROP_HDR 36
#define ALIGN4(x) (((x) + 3) & ~3u)

/* One-shot ground truth for the SEP node: the firmware's own /arm-io children, as the tree the guest
   will read has them. The node has to be shaped like its siblings (reg, interrupts, the
   interrupt-parent phandle the firmware actually wrote), and this is the only place that can show
   it: the tree is built by iBoot at boot, not baked into anything the app can read. */
static int arm_io_dumped;

static void dump_words(const uint8_t *node, uint64_t avail, const char *name, int words) {
    uint32_t sz = 0;
    const uint8_t *v = adt_prop_value(node, avail, name, &sz);
    if (!v || !sz) return;
    fprintf(stderr, " %s=<", name);
    for (uint32_t i = 0; i < sz && (int)(i / 4) < words; i += 4) {
        uint32_t w = 0;
        memcpy(&w, v + i, 4);
        fprintf(stderr, "%s%x", i ? " " : "", w);
    }
    if (sz > (uint32_t)(words * 4)) fprintf(stderr, " ...");
    fputc('>', stderr);
}

static void dump_arm_io(uint8_t *root, uint64_t avail) {
    if (arm_io_dumped) return;
    arm_io_dumped = 1;
    uint8_t *arm_io = adt_find_path(root, avail, "/arm-io", NULL);
    if (!arm_io) {
        fprintf(stderr, "hengevm: device tree: the tree has no /arm-io; the SEP node has no siblings to compare\n");
        return;
    }
    uint64_t aavail = avail - (uint64_t)(arm_io - root);
    uint32_t nprop = le32(arm_io), nchild = le32(arm_io + 4);
    if (nprop > 4096 || nchild > 4096) return;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) { /* the node's own properties come first */
        if (off + 36 > aavail) return;
        uint32_t size = le32(arm_io + off + 32) & 0x7fffffff;
        off += 36;
        if (size > aavail - off) return;
        off += (size + 3) & ~3u;
    }
    fprintf(stderr, "hengevm: device tree: /arm-io");
    dump_words(arm_io, aavail, "#address-cells", 1);
    dump_words(arm_io, aavail, "#size-cells", 1);
    dump_words(arm_io, aavail, "ranges", 8);
    fprintf(stderr, " has %u children\n", nchild);
    for (uint32_t i = 0; i < nchild && i < 32; i++) {
        if (off + 8 > aavail) break;
        uint8_t *child = arm_io + off;
        const char *name = adt_node_name(child, aavail - off);
        int dummy = 0;
        uint64_t csize = adt_walk(child, aavail - off, 0, &dummy, 0);
        if (!csize) break;
        fprintf(stderr, "hengevm: device tree:   /arm-io/%s", name ? name : "?");
        dump_words(child, csize, "reg", 4);
        dump_words(child, csize, "interrupts", 8);
        dump_words(child, csize, "interrupt-parent", 1);
        dump_words(child, csize, "AAPL,phandle", 1);
        uint32_t sz = 0;
        const uint8_t *v = adt_prop_value(child, csize, "compatible", &sz);
        if (v) {
            fprintf(stderr, " compatible=\"");
            for (uint32_t k = 0; k < sz && k < 64; k++) fputc(v[k] ? (char)v[k] : ',', stderr);
            fputc('"', stderr);
        }
        v = adt_prop_value(child, csize, "device_type", &sz);
        if (v && sz) fprintf(stderr, " device_type=\"%.*s\"", (int)(sz < 32 ? sz : 32), (const char *)v);
        fputc('\n', stderr);
        off += csize;
    }
}

/* Add a /arm-io/sep node (iop-sep,vpiop with an iop-sep-nub child) by rebuilding the whole tree.
   Returns the new tree size, or 0 on failure. room is the RAM available at root; the rebuilt tree must
   fit. Only with HV_SEP. */
static uint64_t adt_inject_sep_rebuild(uint8_t *root, uint64_t avail, uint64_t room,
                                       uint64_t sep_pa, uint32_t sep_size, uint32_t irq_base) {
    if (!want_sep()) return 0;
    AdtNode *tree = calloc(1, sizeof(AdtNode));
    if (!tree) return 0;
    if (!adt_parse_node(root, avail, tree)) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed to parse tree\n");
        free(tree);
        return 0;
    }
    AdtNode *arm_io = NULL;
    for (uint32_t i = 0; i < tree->nchild; i++) {
        const char *cname = adt_node_name(tree->children[i]->data, tree->children[i]->size);
        if (cname && !strcmp(cname, "arm-io")) { arm_io = tree->children[i]; break; }
    }
    if (!arm_io) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: no /arm-io\n");
        adt_free_node(tree);
        return 0;
    }
    for (uint32_t i = 0; i < arm_io->nchild; i++) {
        const char *cname = adt_node_name(arm_io->children[i]->data, arm_io->children[i]->size);
        if (cname && !strcmp(cname, "sep")) {
            adt_free_node(tree);
            return 0; /* already there */
        }
    }
    const char *sep_name = "sep", *sep_compat = "iop-sep,vpiop";
    const char *nub_name = "iop-sep-nub", *nub_compat = "iop-nub,sep";
    /* The node Apple's virtual boards carry (`iop-sep,vpiop`, the mailbox XNU's own AppleVPIOP
       drives) also has device_type, role and the GIC's phandle as its interrupt-parent, and its
       nub carries the tz image sizes AppleSEPManager allocates its sepOS boot buffers from.
       Without them the node is a bare mailbox with nothing to bind; with them it is the node
       the guest's driver expects. */
    const char *dev_type = "sep", *role = "SEP";
    uint32_t sep_name_len = (uint32_t)strlen(sep_name) + 1;
    uint32_t sep_compat_len = (uint32_t)strlen(sep_compat) + 1;
    uint32_t dev_type_len = (uint32_t)strlen(dev_type) + 1;
    uint32_t role_len = (uint32_t)strlen(role) + 1;
    uint32_t nub_name_len = (uint32_t)strlen(nub_name) + 1;
    uint32_t nub_compat_len = (uint32_t)strlen(nub_compat) + 1;
    uint32_t sep_props_size = PROP_HDR + ALIGN4(sep_name_len) + PROP_HDR + ALIGN4(sep_compat_len) +
                              PROP_HDR + ALIGN4(0) + PROP_HDR + ALIGN4(4) +
                              PROP_HDR + ALIGN4(16) + PROP_HDR + ALIGN4(8) +
                              PROP_HDR + ALIGN4(dev_type_len) + PROP_HDR + ALIGN4(role_len) +
                              PROP_HDR + ALIGN4(4) + PROP_HDR + ALIGN4(4);
    uint32_t nub_props_size = PROP_HDR + ALIGN4(nub_name_len) + PROP_HDR + ALIGN4(nub_compat_len) +
                              4 * (PROP_HDR + ALIGN4(4)); /* tz0/tz1 sizes and their set flags */
    uint32_t nub_node_size = 8 + nub_props_size;
    uint32_t sep_node_size = 8 + sep_props_size + nub_node_size;
    uint8_t *sep_buf = calloc(1, sep_node_size);
    if (!sep_buf) { adt_free_node(tree); return 0; }
    uint8_t *p = sep_buf;
    uint32_t sep_nprop = 10, sep_nchild = 1;
    memcpy(p, &sep_nprop, 4); p += 4;
    memcpy(p, &sep_nchild, 4); p += 4;
    memcpy(p, "name", 4); memset(p + 4, 0, 28); p += 32;
    uint32_t sz = sep_name_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, sep_name, sep_name_len); p += sep_name_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    memcpy(p, "compatible", 10); memset(p + 10, 0, 22); p += 32;
    sz = sep_compat_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, sep_compat, sep_compat_len); p += sep_compat_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    memcpy(p, "aarch64", 7); memset(p + 7, 0, 25); p += 32;
    sz = 0; memcpy(p, &sz, 4); p += 4;
    memcpy(p, "iop-version", 11); memset(p + 11, 0, 21); p += 32;
    sz = 4; memcpy(p, &sz, 4); p += 4;
    uint32_t one = 1; memcpy(p, &one, 4); p += 4;
    memcpy(p, "reg", 3); memset(p + 3, 0, 29); p += 32;
    sz = 16; memcpy(p, &sz, 4); p += 4;
    uint64_t pa = sep_pa, ssize = sep_size;
    memcpy(p, &pa, 8); p += 8;
    memcpy(p, &ssize, 8); p += 8;
    /* interrupts: one line, two cells as the siblings describe theirs (INTID, flags). This mailbox
       carries both events on that line, and XNU configures it edge (flags 1, as `aes` does), so the
       four level lines the hardware wrapper has would be three lines the guest never uses. */
    memcpy(p, "interrupts", 10); memset(p + 10, 0, 22); p += 32;
    sz = 8; memcpy(p, &sz, 4); p += 4;
    uint32_t irq = irq_base, flags = 1;
    memcpy(p, &irq, 4); p += 4;
    memcpy(p, &flags, 4); p += 4;
    memcpy(p, "device_type", 11); memset(p + 11, 0, 21); p += 32;
    sz = dev_type_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, dev_type, dev_type_len); p += dev_type_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    memcpy(p, "role", 4); memset(p + 4, 0, 28); p += 32;
    sz = role_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, role, role_len); p += role_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    /* interrupt-parent: the GIC's own phandle bytes, the ones its siblings copy. */
    uint8_t gic_ph[4] = {0x39, 0, 0, 0};
    for (uint32_t i = 0; i < arm_io->nchild; i++) {
        AdtNode *ch = arm_io->children[i];
        const char *cn = adt_node_name(ch->data, ch->size);
        if (cn && !strcmp(cn, "gic")) {
            uint32_t vsz = 0;
            const uint8_t *v = adt_prop_value(ch->data, ch->size, "AAPL,phandle", &vsz);
            if (v && vsz >= 4) memcpy(gic_ph, v, 4);
            break;
        }
    }
    memcpy(p, "interrupt-parent", 16); memset(p + 16, 0, 16); p += 32;
    sz = 4; memcpy(p, &sz, 4); p += 4;
    memcpy(p, gic_ph, 4); p += 4;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    memcpy(p, "AAPL,phandle", 12); memset(p + 12, 0, 20); p += 32;
    sz = 4; memcpy(p, &sz, 4); p += 4;
    uint32_t sep_ph = 0xf0; memcpy(p, &sep_ph, 4); p += 4;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    uint32_t nub_nprop = 6, nub_nchild = 0;
    memcpy(p, &nub_nprop, 4); p += 4;
    memcpy(p, &nub_nchild, 4); p += 4;
    memcpy(p, "name", 4); memset(p + 4, 0, 28); p += 32;
    sz = nub_name_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, nub_name, nub_name_len); p += nub_name_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    memcpy(p, "compatible", 10); memset(p + 10, 0, 22); p += 32;
    sz = nub_compat_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, nub_compat, nub_compat_len); p += nub_compat_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    /* The tz image sizes a real Mac's nub carries: AppleSEPManager reads them to size
       the sepOS image it loads into the SEP. */
    static const struct { const char *name; uint32_t val; } nub_props[4] = {
        {"tz0-size", 0x01db0000u}, {"tz1-size", 0x00800000u},
        {"tz0-size-set", 1}, {"tz1-size-set", 0},
    };
    for (int i = 0; i < 4; i++) {
        uint32_t nl = (uint32_t)strlen(nub_props[i].name);
        memcpy(p, nub_props[i].name, nl);
        memset(p + nl, 0, 32 - nl); p += 32;
        sz = 4; memcpy(p, &sz, 4); p += 4;
        uint32_t v = nub_props[i].val;
        memcpy(p, &v, 4); p += 4;
        while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    }
    AdtNode *sep_node = calloc(1, sizeof(AdtNode));
    if (!sep_node) { free(sep_buf); adt_free_node(tree); return 0; }
    if (!adt_parse_node(sep_buf, sep_node_size, sep_node) || sep_node->nprop != 10 || sep_node->nchild != 1) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed to parse built node\n");
        free(sep_buf);
        adt_free_node(sep_node);
        adt_free_node(tree);
        return 0;
    }
    AdtNode **new_children = realloc(arm_io->children, (arm_io->nchild + 1) * sizeof(AdtNode *));
    if (!new_children) { free(sep_buf); adt_free_node(sep_node); adt_free_node(tree); return 0; }
    arm_io->children = new_children;
    arm_io->children[arm_io->nchild] = sep_node;
    arm_io->nchild++;
    uint64_t new_size = avail + sep_node_size + 1024;
    uint8_t *new_tree = calloc(1, new_size);
    if (!new_tree) { free(sep_buf); adt_free_node(tree); return 0; }
    uint64_t written = adt_serialize_node(tree, new_tree, new_tree, new_size);
    if (!written) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed to serialize\n");
        free(new_tree); free(sep_buf); adt_free_node(tree);
        return 0;
    }
    if (written > room) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: rebuilt tree (%llu bytes) exceeds room (%llu bytes)\n",
                (unsigned long long)written, (unsigned long long)room);
        free(new_tree); free(sep_buf); adt_free_node(tree);
        return 0;
    }
    memcpy(root, new_tree, written);
    uint64_t tail = room - written;
    memset(root + written, 0, tail < 64 ? tail : 64);
    fprintf(stderr, "hengevm: device tree: injected SEP node via rebuild (%llu -> %llu bytes)\n",
            (unsigned long long)avail, (unsigned long long)written);
    free(new_tree);
    free(sep_buf);
    adt_free_node(tree);
    return written;
}

/* Whether /arm-io already has a "sep" child. */
static int has_sep_child(uint8_t *arm_io) {
    uint64_t avail = ram_size - (uint64_t)(arm_io - ram);
    if (avail < 8) return 1;
    uint32_t nprop = le32(arm_io), nchild = le32(arm_io + 4);
    if (nprop > 4096 || nchild > 4096) return 1;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 1;
        uint32_t size = le32(arm_io + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 1;
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off + 8 > avail) return 1;
        uint8_t *child = arm_io + off;
        const char *cname = adt_node_name(child, avail - off);
        if (cname && !strcmp(cname, "sep")) return 1;
        int dummy = 0;
        uint64_t child_size = adt_walk(child, avail - off, 0, &dummy, 0);
        if (!child_size) return 1;
        off += child_size;
    }
    return 0;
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
        if (depth == 1 && want_model[0] && !strcmp(pname, "model")) {
            int r = replace(data, len, STOCK_MODEL, want_model);
            if (r) changed += r;
            else mismatch("model", data, len, STOCK_MODEL, want_model);
        } else if (depth == 2 && in_product && want_name[0] && !strcmp(pname, "product-name")) {
            int r = replace(data, len, STOCK_NAME, want_name);
            if (r) changed += r;
            else mismatch("product-name", data, len, STOCK_NAME, want_name);
        } else {
            changed += identity_prop(pname, data, len);
        }
    }
    return changed;
}

void hv_dt_fixup_set_identity(const HvPlatformId *id) {
    id_ready = 0;
    if (!id) return;
    memcpy(&id_pending, id, sizeof id_pending);
    id_ready = 1;
}

static void wait_thread_done(void);

int hv_dt_fixup_start(uint8_t *r, uint64_t size, uint64_t base, const char *product_name, const char *model_id) {
    wait_thread_done(); /* never re-point ram under a thread that still reads the old one */
    ram = r;
    ram_size = size;
    ram_base = base;
    want_name[0] = want_model[0] = 0;
    active = total_changed = ntracked = have_final = final_adt = diag = 0;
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
    final_off = final_len = 0;
    ba_len_slot = NULL;
    sep_tried = 0;
    sep_decl = -1;
    arm_io_dumped = 0;
    passes = magic_seen = magic_valid = string_hits = 0;
    magic_logged = ba_logged = 0;
    started = last_pass = 0;
    if (!r) return 0;
    if (product_name && *product_name) {
        if (strlen(product_name) > strlen(STOCK_NAME))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the name slot; leaving it\n", product_name);
        else snprintf(want_name, sizeof want_name, "%s", product_name);
    }
    if (model_id && *model_id) {
        if (strlen(model_id) > strlen(STOCK_MODEL))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the model slot; leaving it\n", model_id);
        else snprintf(want_model, sizeof want_model, "%s", model_id);
    }
    /* HV_SEP needs the scan too: the SEP node is injected into the final tree by patch_final. */
    active = want_name[0] || want_model[0] || have_identity || want_sep();
    if (active) {
        started = now();
        fprintf(stderr, "hengevm: device tree: watching for the guest's tree (name \"%s\", model \"%s\")\n",
                want_name[0] ? want_name : "-", want_model[0] ? want_model : "-");
    }
    return active;
}

/* Whether the firmware itself says it loaded Secure Enclave firmware at boot, from the /chosen node:
   a real Mac's carries `sepfw-load-at-boot = 1` (with `effective-security-mode-sep`), the boot tree of
   a board with no enclave does not. A node that names a SEP nothing on the board can answer is worse
   than no node at all: the guest then believes the machine has an enclave it can never reach, and the
   first SEP request fails. So the node goes in only when the firmware declares one. The answer is
   cached: the same /chosen is read once, and logged once, per machine. */
static int sep_firmware_declared(void) {
    if (sep_decl >= 0) return sep_decl;
    uint8_t *chosen = adt_find_path(ram + final_off, final_len, "/chosen", NULL);
    uint32_t lsz = 0, msz = 0;
    const uint8_t *load = NULL, *mode = NULL;
    if (chosen) {
        uint64_t avail = ram_size - (uint64_t)(chosen - ram);
        load = adt_prop_value(chosen, avail, "sepfw-load-at-boot", &lsz);
        mode = adt_prop_value(chosen, avail, "effective-security-mode-sep", &msz);
    }
    if (!chosen) {
        fprintf(stderr, "hengevm: device tree: the tree has no /chosen: the firmware declares no SEP, no SEP node\n");
        return sep_decl = 0;
    }
    if (!load || !lsz) {
        fprintf(stderr, "hengevm: device tree: /chosen has no sepfw-load-at-boot: this board declares no SEP "
                        "firmware, no SEP node\n");
        return sep_decl = 0;
    }
    uint32_t loaded = lsz >= 4 ? le32(load) : load[0];
    if (mode && msz >= 4)
        fprintf(stderr, "hengevm: device tree: /chosen sepfw-load-at-boot=%u, effective-security-mode-sep=%u: %s SEP node\n",
                loaded, le32(mode), loaded ? "adding the" : "not adding a");
    else
        fprintf(stderr, "hengevm: device tree: /chosen sepfw-load-at-boot=%u: %s SEP node\n", loaded,
                loaded ? "adding the" : "not adding a");
    return sep_decl = loaded != 0;
}

/* Rewrite the held final tree in its own format. */
static int patch_final(void) {
    if (final_adt) {
        int ch = 0;
        adt_walk(ram + final_off, final_len, 0, &ch, 1);
        /* SEP node injection (HV_SEP): AppleSEPKeyStore only probes a SEP the device tree names. One
           attempt, and only for a tree boot_args named (ba_len_slot), because a grown tree must update
           that length or the kernel reads a truncated tree. */
        if (want_sep() && !sep_tried && sep_firmware_declared()) {
            uint8_t *arm_io = adt_find_path(ram + final_off, final_len, "/arm-io", NULL);
            if (arm_io && !has_sep_child(arm_io)) {
                sep_tried = 1;
                if (!ba_len_slot) {
                    fprintf(stderr, "hengevm: device tree: /arm-io has no sep node; skipping injection "
                            "(boot_args length slot unknown: the tree was found by scan, not by boot_args)\n");
                } else {
                    /* The firmware's own /arm-io children name every device 0x10000000 below the
                       address the machine serves it at (gfx 0x20200000 here, 0x30200000 there; gic
                       0x0 and 0x10000000; pcie 0x30000000 and 0x40000000), so the node is written in
                       that space too: 0x30250000 - 0x10000000. Written at 0x30250000 the guest
                       reaches a different window instead of the wrapper, and the PCIe ECAM covers
                       it. The interrupt cells are INTIDs, as the siblings' are (aes 0x32 is the AES
                       line at 32 + 0x12), and 0x34 is what is free and is the line this board's SEP
                       mailbox uses: the guest's own avp-rtc node already claims 0x33. */
                    uint64_t written = adt_inject_sep_rebuild(ram + final_off, final_len, ram_size - final_off,
                                                              0x20250000ull, 0x1000, 0x34);
                    if (written) {
                        final_len = written;
                        uint64_t nl = written;
                        memcpy(ba_len_slot, &nl, 8);
                        fprintf(stderr, "hengevm: device tree: SEP node injected; boot_args tree length now %llu bytes\n",
                                (unsigned long long)written);
                        int dummy = 0;
                        adt_walk(ram + final_off, final_len, 0, &dummy, 0);
                    }
                }
            }
        }
        dump_arm_io(ram + final_off, final_len);
        return ch;
    }
    return hv_dt_fixup_blob(ram + final_off, final_len);
}

int hv_dt_fixup_tree(uint64_t offset, uint64_t len) {
    if (!active || have_final) return have_final;
    if (offset + 40 > ram_size || len < 40 || len > (1u << 20) || offset + len > ram_size) return 0;
    uint8_t *b = ram + offset;
    int adt = 0, n = 0;
    if (is_dtb(b, len)) {
        n = hv_dt_fixup_blob(b, len);
    } else {
        int ch = 0;
        if (!adt_walk(b, len, 0, &ch, 1)) return 0; /* neither an FDT blob nor an ADT */
        adt = 1;
        n = ch;
    }
    have_final = 1;
    final_off = offset;
    final_len = len;
    final_adt = adt;
    fprintf(stderr, "hengevm: device tree: holding the final tree at RAM +%llx (%llu bytes, %s)\n",
            (unsigned long long)offset, (unsigned long long)len, adt ? "Apple ADT" : "FDT");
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
    int known = 0;
    for (int i = 0; i < ntracked; i++) known |= tracked[i] == off;
    if (!known && ntracked < 8) tracked[ntracked++] = off;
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
    if (have_final) return;
    for (uint64_t off = 0; off + 0x1000 <= ram_size; off += 0x4000) {
        const uint64_t *q = (const uint64_t *)(ram + off);
        const uint16_t *h = (const uint16_t *)(ram + off);
        if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* revision, version */
        if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size)
            continue;
        if (ba_logged < 3) {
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
        const uint64_t cand[2] = {q[12], q[11]};
        const uint32_t clen[2] = {(uint32_t)q[13], (uint32_t)q[12]};
        for (int c = 0; c < 2; c++) {
            uint64_t dt_pa = dt_phys(cand[c], q[1], q[2]);
            uint32_t dt_len = clen[c];
            if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
                dt_pa - ram_base + dt_len > ram_size) continue;
            uint64_t dt_off = dt_pa - ram_base;
            if (looks_like_tree(ram + dt_off, dt_len) && hv_dt_fixup_tree(dt_off, dt_len)) {
                /* Remember which boot_args q-word holds the tree's length: a rebuilt tree (the SEP node
                   injection) must update it, or the kernel reads a truncated tree. c==0: tree q[12],
                   length q[13]; c==1: tree q[11], length q[12]. */
                ba_len_slot = ram + off + (c == 0 ? 104 : 96);
                return;
            }
        }
    }
}

/* The surest anchor: the product-name string the kernel displays. boot_args may
   point at a wrapped tree, and the magic may sit at any alignment, so find the
   string itself, then the tree header before it. If the tree parses, both strings
   are rewritten through it; if its format is opaque, the display string is patched
   in place (safe for product-name; the model identifier is left to a real tree). */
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
        uint64_t span = adt_walk(ram + r, ram_size - r, 0, &dummy, 0);
        if (!span || span > ram_size - r || r + span <= hoff) continue;
        uint8_t *product = adt_find_path(ram + r, span, "/product", NULL);
        uint32_t psz = 0;
        if (!product) continue;
        const uint8_t *name = adt_prop_value(product, span - (uint64_t)(product - (ram + r)),
                                             "product-name", &psz);
        if (name != ram + hoff) continue;
        if (!adt_find_path(ram + r, span, "/arm-io", NULL)) continue;
        int changed = 0;
        adt_walk(ram + r, span, 0, &changed, 1);
        fprintf(stderr, "hengevm: device tree: the name sits in an ADT at RAM +%llx (%llu bytes, no boot_args "
                "naming it): rewrote %d identity string%s in place\n", (unsigned long long)r,
                (unsigned long long)span, changed, changed == 1 ? "" : "s");
        total_changed += changed;
        return 1;
    }
    return 0;
}

static void find_by_string(void) {
    if (have_final) return;
    size_t nlen = strlen(STOCK_NAME) + 1; /* the property value, NUL included */
    uint64_t pos = 0;
    int hits = 0;
    while (pos + nlen <= ram_size) {
        const uint8_t *hit = memmem(ram + pos, ram_size - pos, STOCK_NAME, nlen);
        if (!hit) break;
        uint64_t hoff = (uint64_t)(hit - ram);
        string_hits++;
        if (hits < 3)
            fprintf(stderr, "hengevm: device tree: product-name string at RAM +%llx\n", (unsigned long long)hoff);
        hits++;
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
        if (found) return;
        if (patch_adt_containing(hoff)) return; /* the tree itself, found by the name it carries */
        if (hits <= 3)
            fprintf(stderr, "hengevm: device tree: no tree magic before the string at +%llx; patching the string\n",
                    (unsigned long long)hoff);
        patch_name_in_place(hoff);
        pos = hoff + nlen;
    }
}

/* One scan pass. Runs on the background thread (or, in tests, inline). */
static void scan_pass(void) {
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
    /* Page-aligned trees anywhere in RAM: iBoot may load the tree high. */
    for (uint64_t off = 0; off + 40 <= ram_size; off += 0x1000) {
        const uint8_t *b = ram + off;
        if (b[0] != 0xd0 || b[1] != 0x0d || b[2] != 0xfe || b[3] != 0xed) continue;
        magic_seen++;
        if (!is_dtb(b, ram_size - off)) {
            if (magic_logged < 5) {
                magic_logged++;
                fprintf(stderr, "hengevm: device tree: magic at RAM +%llx, header rejected (ver %u, total %u, struct@%u, strings@%u)\n",
                        (unsigned long long)off, be32(b + 20), be32(b + 4), be32(b + 8), be32(b + 12));
            }
            continue;
        }
        magic_valid++;
        consider(off, ram_size - off);
    }
    /* Finer: iBoot's heap allocations are 16-byte aligned, not always page-aligned. */
    uint64_t limit = ram_size < SCAN_WINDOW ? ram_size : SCAN_WINDOW;
    for (uint64_t off = 0; off + 40 <= limit; off += 16) {
        const uint8_t *b = ram + off;
        if (b[0] == 0xd0 && b[1] == 0x0d && b[2] == 0xfe && b[3] == 0xed) consider(off, limit - off);
    }
    find_boot_args_tree();
    find_by_string();
}

void hv_dt_fixup_poll(void) {
    if (!atomic_load(&active)) return;
    double t = now();
    if (t - started > GIVE_UP) {
        fprintf(stderr, "hengevm: device tree: giving up after %.0f s (%d rewritten)\n", GIVE_UP, total_changed);
        active = 0;
        return;
    }
    /* The final tree, once boot_args has named it: re-patch at once, no throttle. */
    if (have_final) {
        int n = patch_final();
        if (n) {
            fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)final_off, n, n == 1 ? "" : "s");
            total_changed += n;
        }
        return;
    }
    if (t - last_pass < SCAN_EVERY) return;
    last_pass = t;
    scan_pass();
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
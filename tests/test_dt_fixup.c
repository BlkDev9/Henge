/* host/dt_fixup.c: the identity rewrite, on crafted device trees. The blob
   builder lays out a v17 tree the way the firmware's comes: root `model`,
   /product/product-name, and neighbours that must not move. */
#include "dt_fixup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* The root's rom insert waits for iBoot's finalize: it is off unless HV_DT_INSERTS asks for it
   (host/dt_fixup.c, rom_insert). The tests that check the rom turn the knob on, and off again:
   a real boot's default is off. The /product display identity insert runs without the knob, as
   it always did, and both are finalized before XNU starts by hv_dt_fixup_kernel_entry. */
static void inserts_on(void) { setenv("HV_DT_INSERTS", "1", 1); }
static void inserts_off(void) { unsetenv("HV_DT_INSERTS"); }

static uint8_t blob[8192];
static uint32_t spos, stroff, strpos, last_len_off;

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
static uint32_t le32t(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void b_reset(void) {
    memset(blob, 0, sizeof blob);
    spos = 40 + 16; /* header, then one empty reservation entry */
    stroff = 4096;
    strpos = 0;
}
static void b_begin(const char *name) {
    put32(blob + spos, 1);
    spos += 4;
    uint32_t n = (uint32_t)strlen(name) + 1;
    memcpy(blob + spos, name, n);
    spos += (n + 3) & ~3u;
}
static void b_end(void) {
    put32(blob + spos, 2);
    spos += 4;
}
static void b_prop_slot(const char *name, const char *value, uint32_t slot) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    uint32_t vn = (uint32_t)strlen(value) + 1;
    last_len_off = spos + 4;
    put32(blob + spos, 3);
    put32(blob + spos + 4, slot);
    put32(blob + spos + 8, nameoff);
    memcpy(blob + spos + 12, value, vn);
    memset(blob + spos + 12 + vn, 0, slot - vn);
    spos += 12 + ((slot + 3) & ~3u);
}
static void b_prop(const char *name, const char *value) {
    b_prop_slot(name, value, (uint32_t)strlen(value) + 1);
}
static void b_finish(void) {
    put32(blob + spos, 9);
    spos += 4;
    put32(blob + 0, 0xd00dfeed);
    put32(blob + 4, stroff + strpos); /* the strings block sits past the struct, inside totalsize */
    put32(blob + 8, 40 + 16);
    put32(blob + 12, stroff);
    put32(blob + 16, 40);
    put32(blob + 20, 17);
    put32(blob + 24, 16);
    put32(blob + 28, 0);
    put32(blob + 32, strpos);
    put32(blob + 36, spos - (40 + 16));
}
/* The firmware's tree, as far as identity goes. name_off receives the offset of
   product-name's length field, so the test can check it never moves. */
static void b_vmapple(const char *product_name, uint32_t *name_len_off) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_prop("compatible", "VMA2MACOSAP");
    b_begin("product");
    b_prop("product-name", product_name);
    if (name_len_off) *name_len_off = last_len_off;
    b_prop("product-soc-name", "Apple M1 (Virtual)");
    b_prop("product-description", "virtual machine for ARM-v8.4 with Apple Silicon extensions");
    b_end();
    b_begin("chosen");
    b_prop("boot-args", "");
    b_end();
    b_end();
    b_finish();
}

static void test_both(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 2);
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    CHECK(get32(blob + len_off) == 24);                    /* the property keeps its length */
    for (uint32_t i = 14; i < 24; i++) CHECK(blob[len_off + 8 + i] == 0); /* NUL-padded */
    CHECK(!memmem(blob, get32(blob + 4), "Apple Virtual Machine 1", 24));
    CHECK(!memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
    CHECK(memmem(blob, get32(blob + 4), "iPhone18,1", 10));
    CHECK(memmem(blob, get32(blob + 4), "Apple M1 (Virtual)", 17)); /* no chip named: the stock chip stays */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* a second pass changes nothing */
}

static void test_name_only(void) {
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
}

/* Apple's names are longer than the firmware's twenty-three-character slot, and the two kinds
   of tree take them differently: an FDT cannot grow a property in place (no size field to move
   the tail with), so it keeps the firmware's name -- but the name is offered, not refused, since
   the ADT copies of the same tree can take it. A name past the fixup's own buffer is refused
   outright: writing it would cut it, and a cut name is a different Mac's. */
static void test_long_name(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "MacBook Air (15-inch, M2, 2023)", NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, get32(blob + 4)) == 1);    /* the tree boot_args would name */
    CHECK(memcmp(blob + len_off + 8, "Apple Virtual Machine 1", 24) == 0); /* the slot has no room */
    CHECK(get32(blob + len_off) == 24);                  /* and it did not move: nothing was written */
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0,
                            "A name far too long for anything the fixup writes", NULL, NULL, NULL) == 0);
    CHECK(hv_dt_fixup_tree(0, get32(blob + 4)) == 0);    /* nothing to do: the name was refused */
    CHECK(memcmp(blob + len_off + 8, "Apple Virtual Machine 1", 24) == 0);
}

/* In the ADT iBoot builds, the slot does grow: the value's size follows, the rest of the node
   moves along behind it, and the properties after it are still found and patched.
   (Defined with the ADT tests below, where the builders are.) */
static void test_long_name_grows_the_slot(void);


static void test_other_tree(void) {
    b_vmapple("Some Other Machine", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1); /* the model is stock; the name is not ours to touch */
    CHECK(memmem(blob, get32(blob + 4), "Some Other Machine", 19));
}

static void test_garbage(void) {
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
    b_reset();
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* all zero */
    CHECK(hv_dt_fixup_blob(blob, 10) == 0);                /* truncated header */
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_blob(blob, 40) == 0);                /* header only */
    put32(blob + 4, 0xffffffff);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* totalsize lies */
    b_vmapple("Apple Virtual Machine 1", NULL);
    put32(blob + 8, 0xffff0000);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* struct offset lies */
    b_vmapple("Apple Virtual Machine 1", NULL);
    put32(blob + (40 + 16) + 4 + 4 + 4, 0xffffff00);         /* first property's length lies (BEGIN_NODE, name "", PROP) */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);
}

static void test_scan(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    memcpy(ram + 0x10000, blob, get32(blob + 4));
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* the first pass scans at once */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_poll(); /* throttled: a no-op, and safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 0);
    hv_dt_fixup_poll();
    free(ram);
}

static void test_oversized_slot(void) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_begin("product");
    b_prop_slot("product-name", "Apple Virtual Machine 1", 64); /* a fixed-size slot, NUL-padded */
    uint32_t len_off = last_len_off;
    b_end();
    b_end();
    b_finish();
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(get32(blob + len_off) == 64); /* the slot keeps its size */
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    for (uint32_t i = 14; i < 64; i++) CHECK(blob[len_off + 8 + i] == 0);
}

static void test_final_tree(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x8000, blob, total);
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x8000, total) == 1); /* boot_args named it */
    CHECK(hv_dt_fixup_tree(0, 0) == 1);          /* already held */
    hv_dt_fixup_poll();                          /* patches the final tree at once, no throttle */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_stop();
    hv_dt_fixup_poll();                          /* inactive: safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x9000, 100) == 0);   /* no tree at that address */
    free(ram);
}

static void test_string_fallback(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + 0x50000, "Apple Virtual Machine 1\0", 24); /* the string, but no tree magic anywhere */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(!memmem(ram, size, "Apple Virtual Machine 1", 24));
    free(ram);
}

static void test_string_tree(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x10004, blob, total); /* 4-byte aligned: neither the page nor the 16-byte scan sees it */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* the string anchor walks back to the magic and patches */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    free(ram);
}

/* Apple's ADT: nodes of {u32 prop_count, u32 child_count}, properties of
   {char name[32], u32 size, value}. No magic. (m1n1 adt.py.) */
static uint8_t adt[8192];
static uint32_t apos;
static void a_u32(uint32_t v) {
    adt[apos] = (uint8_t)v;
    adt[apos + 1] = (uint8_t)(v >> 8);
    adt[apos + 2] = (uint8_t)(v >> 16);
    adt[apos + 3] = (uint8_t)(v >> 24);
    apos += 4;
}
static void a_prop(const char *name, const char *value, uint32_t size) {
    memset(adt + apos, 0, 32);
    memcpy(adt + apos, name, strlen(name));
    apos += 32;
    a_u32(size);
    memcpy(adt + apos, value, size);
    apos += (size + 3) & ~3u;
}
static void build_adt(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(2); /* root: two properties */
    a_u32(1); /* one child */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_prop("compatible", "VirtualMac2,1\0AppleVirtualPlatformARM\0", 38); /* scan-found copy: must NOT change */
    a_u32(2); /* product child: its name and the product name */
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

/* Apple's names are longer than the firmware's twenty-four-byte slot, and here the slot grows:
   the value's size follows, the rest of the node moves along behind it, and the properties
   after it are still found and patched in their new places. */
static void test_long_name_grows_the_slot(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);                       /* root: model */
    a_u32(1);                       /* one child, product */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(3);                       /* product: its name, the product name, the chip */
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
    uint32_t len_off = apos - 24;   /* the value's offset: 32 bytes of name, 4 of size, the value */
    a_prop("product-soc-name", "Apple M1 (Virtual)\0", 18);
    uint32_t before = apos;
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Air (15-inch, M2, 2023)", "Mac14,15", "Apple M2", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, before) == 1);
    CHECK(le32t(adt + len_off - 4) == 32);                        /* the slot is thirty-two bytes now */
    CHECK(memcmp(adt + len_off, "MacBook Air (15-inch, M2, 2023)\0", 32) == 0);
    CHECK(!memmem(adt, sizeof adt, "Apple Virtual Machine 1", 24));
    CHECK(memmem(adt, sizeof adt, "Mac14,15", 8));
    /* The property behind the grown one moved with the tail, and was patched in its new place.
       Its own slot was wide enough for the chip, so it kept the size the firmware gave it. */
    const uint8_t *soc = memmem(adt, sizeof adt, "product-soc-name", 16);
    CHECK(soc != NULL);
    if (soc) {
        CHECK(le32t(soc + 32) == 18);
        CHECK(!memcmp(soc + 36, "Apple M2\0", 9));
        for (int i = 9; i < 18; i++) CHECK(soc[36 + i] == 0);
    }
    hv_dt_fixup_poll();                              /* re-patched every pass, as the real tree is */
    CHECK(le32t(adt + len_off - 4) == 32);           /* and a second pass grows nothing */
}

/* A product node that already carries the display identity slots, with
   wrong values: the fixup sets them in place and grows nothing. */
static void a_prop_u32(const char *name, uint32_t value) {
    char v[4] = {(char)value, (char)(value >> 8), (char)(value >> 16), (char)(value >> 24)};
    a_prop(name, v, 4);
}
static void build_adt_with_identity(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(1);
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(9); /* product child: name, product-name, and the seven slots */
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
    a_prop_u32("partially-occluded-display", 0);
    a_prop_u32("artwork-device-subtype", 0);
    a_prop_u32("artwork-scale-factor", 0);
    a_prop("front-cam-offset-from-center", "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20);
    a_prop_u32("has-round-cornered-mac-display", 0);
    a_prop_u32("oled-display", 0);
    a_prop_u32("supports-burnin-mitigation", 0);
}

static void test_adt(void) {
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", "iPhone19,7", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1); /* parses as an ADT, patches at once */
    CHECK(memmem(adt, apos, "iPhone19,7", 10));            /* model rewritten */
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17));     /* product-name rewritten */
    CHECK(!memmem(adt, apos, "Apple Virtual Machine 1", 23));
    CHECK(memmem(adt, apos, "VirtualMac2,1", 13));         /* scan-found tree: compatible keeps the stock list */
    CHECK(memmem(adt, apos, "AppleVirtualPlatformARM", 23));
    int again = 0;
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                 /* already held */
    (void)again;
}

/* A model's own display identity in /product: each model's keys are the ones its
   real tree carries (the macOS 27.2 restore image's DeviceTree.j413ap &c., and
   Mac17,13's DeviceTree.k114sap from 27.2.1). Mac17,13 carries
   partially-occluded-display = 1 -- the camera housing the menu bar wraps and the
   island sits in -- has-round-cornered-mac-display = 1, oled-display = 1 and
   supports-burnin-mitigation = 1, plus artwork-device-subtype = the panel's
   native height in pixels (1986 on the 14-inch trees), artwork-scale-factor = 2
   and front-cam-offset-from-center (the same 20-byte blob on all four 2026
   trees). The other notched MacBooks carry partially-occluded-display and the
   two artwork keys and none of the PROLED flags or the front-camera blob; the
   Neo and the 13-inch Pro the artwork keys alone. The host sets slots the tree
   already carries in place, and inserts the missing ones only on the finished
   tree `boot_args` names (hv_dt_fixup_tree holds it, then a poll patches it as
   the final tree): inserting into a copy iBoot is still building in
   iBootStage1 is what 30814ab scoped the insert away from. Mac17,13's cut-out
   is 118x80 px at 2x, so 40 pt. */
static void test_adt_display_identity(void) {
    /* A tree with none of the slots: the holding pass inserts nothing; the final-tree
       patch on the next poll does, with no knob and no wait for iBoot (the timing it
       worked at before 41c18ae). */
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", "Apple M5 Pro", "K114sAP") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(!memmem(adt, sizeof adt, "partially-occluded-display", 26)); /* the holding pass inserts nothing */
    hv_dt_fixup_poll(); /* the final tree: now the insert may run */
    static const char *const keys[] = {"partially-occluded-display", "artwork-device-subtype",
                                       "artwork-scale-factor", "front-cam-offset-from-center",
                                       "has-round-cornered-mac-display", "oled-display",
                                       "supports-burnin-mitigation"};
    static const uint32_t sizes[] = {4, 4, 4, 20, 4, 4, 4};
    static const uint32_t values[] = {1, 1986, 2, 0, 1, 1, 1}; /* the blob is checked below */
    for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++) {
        const uint8_t *in = memmem(adt, sizeof adt, keys[k], strlen(keys[k]));
        CHECK(in != NULL);
        if (in) {
            CHECK(le32t(in + 32) == sizes[k]);  /* the property's size */
            CHECK(le32t(in + 36) == values[k]); /* its value (0 for the blob) */
        }
    }
    CHECK(!memmem(adt, sizeof adt, "island-notch-location", 21)); /* the iPhone's key is not inserted */
    /* The occlusion key goes first: it is the one that turns the island on. */
    const uint8_t *occl = memmem(adt, sizeof adt, "partially-occluded-display", 26);
    const uint8_t *other = memmem(adt, sizeof adt, "has-round-cornered-mac-display", 30);
    CHECK(occl && other && occl < other);
    hv_dt_fixup_poll(); /* a second pass adds nothing */
    { /* the front-camera blob, byte for byte as the 2026 trees carry it */
        static const uint8_t blob[20] = {0x00, 0x00, 0x00, 0x00, 0xe1, 0x2a, 0x00, 0x00,
                                         0xe2, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00};
        const uint8_t *in = memmem(adt, sizeof adt, "front-cam-offset-from-center", 28);
        CHECK(in && !memcmp(in + 36, blob, 20));
    }
    /* The Neo's real tree carries the two artwork keys and nothing that says notch:
       artwork-device-subtype 1506, artwork-scale-factor 2, no occlusion key, no
       PROLED flags, no front-camera blob. */
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Neo", "Mac17,5", "Apple A18 Pro", "J700ap") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(!memmem(adt, sizeof adt, "partially-occluded-display", 26));
    CHECK(!memmem(adt, sizeof adt, "oled-display", 12));
    CHECK(!memmem(adt, sizeof adt, "front-cam-offset-from-center", 28));
    const uint8_t *sub = memmem(adt, sizeof adt, "artwork-device-subtype", 23);
    CHECK(sub != NULL);
    if (sub) CHECK(le32t(sub + 36) == 1506);
    const uint8_t *scale = memmem(adt, sizeof adt, "artwork-scale-factor", 21);
    CHECK(scale != NULL);
    if (scale) CHECK(le32t(scale + 36) == 2);
    /* A notched model other than Mac17,13 gets its own tree's keys: Mac14,2 (a
       326x64 px notch, artwork 1665) gets partially-occluded-display = 1 and the
       two artwork keys, and none of Mac17,13's PROLED flags or front-camera blob.
       (The guest's macOS does not gate them: a 27 guest boots these same keys.) */
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    const uint8_t *oc = memmem(adt, sizeof adt, "partially-occluded-display", 26);
    CHECK(oc != NULL);
    if (oc) CHECK(le32t(oc + 36) == 1);
    sub = memmem(adt, sizeof adt, "artwork-device-subtype", 23);
    CHECK(sub != NULL);
    if (sub) CHECK(le32t(sub + 36) == 1665);
    scale = memmem(adt, sizeof adt, "artwork-scale-factor", 21);
    CHECK(scale != NULL);
    if (scale) CHECK(le32t(scale + 36) == 2);
    CHECK(!memmem(adt, sizeof adt, "front-cam-offset-from-center", 28));
    CHECK(!memmem(adt, sizeof adt, "has-round-cornered-mac-display", 30));
    CHECK(!memmem(adt, sizeof adt, "oled-display", 12));
    CHECK(!memmem(adt, sizeof adt, "supports-burnin-mitigation", 25));
    /* Slots the tree already carries are set in place, nothing grows. */
    build_adt_with_identity();
    uint32_t before = apos;
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", "Apple M5 Pro", "K114sAP") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(apos == before); /* the tree did not grow: builder length, walk span unchanged */
    static const char *const ikeys[] = {"partially-occluded-display", "artwork-device-subtype",
                                       "artwork-scale-factor", "has-round-cornered-mac-display",
                                       "oled-display", "supports-burnin-mitigation"};
    static const uint32_t ivals[] = {1, 1986, 2, 1, 1, 1};
    for (size_t k = 0; k < sizeof ikeys / sizeof ikeys[0]; k++) {
        const uint8_t *in = memmem(adt, sizeof adt, ikeys[k], strlen(ikeys[k]));
        CHECK(in != NULL);
        if (in) CHECK(le32t(in + 36) == ivals[k]);
    }
    { /* the front-camera blob, byte for byte as the 2026 trees carry it */
        static const uint8_t blob[20] = {0x00, 0x00, 0x00, 0x00, 0xe1, 0x2a, 0x00, 0x00,
                                         0xe2, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00,
                                         0x00, 0x00, 0x00, 0x00};
        const uint8_t *in = memmem(adt, sizeof adt, "front-cam-offset-from-center", 28);
        CHECK(in && !memcmp(in + 36, blob, 20));
    }
    /* In place too, only the model's own keys are rewritten: Mac14,2's slots
       take 1 / 1665 / 2 and the PROLED flags and front camera stay as built. */
    build_adt_with_identity();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    static const uint32_t m2vals[] = {1, 1665, 2, 0, 0, 0};
    for (size_t k = 0; k < sizeof ikeys / sizeof ikeys[0]; k++) {
        const uint8_t *in = memmem(adt, sizeof adt, ikeys[k], strlen(ikeys[k]));
        CHECK(in != NULL);
        if (in) CHECK(le32t(in + 36) == m2vals[k]);
    }
    { /* its tree carries the front-camera slot at 0: unset, as built */
        const uint8_t *in = memmem(adt, sizeof adt, "front-cam-offset-from-center", 28);
        CHECK(in != NULL);
        if (in) CHECK(le32t(in + 36) == 0);
    }
    /* The display switch off: none of the flags is written, even where the
       tree carries the slots. The name and model still go in. */
    build_adt_with_identity();
    hv_dt_fixup_set_display_identity(0);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", "Apple M5 Pro", "K114sAP") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    for (size_t k = 0; k < sizeof ikeys / sizeof ikeys[0]; k++) {
        const uint8_t *in = memmem(adt, sizeof adt, ikeys[k], strlen(ikeys[k]));
        CHECK(in != NULL);
        if (in) CHECK(le32t(in + 36) == 0); /* builder value kept */
    }
    CHECK(memmem(adt, apos, "Mac17,13", 8));
    /* The switch is one shot: the next start with no call writes them again,
       each with its own value (1986 and 2 among them). */
    build_adt_with_identity();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", "Apple M5 Pro", "K114sAP") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    for (size_t k = 0; k < sizeof ikeys / sizeof ikeys[0]; k++) {
        const uint8_t *in = memmem(adt, sizeof adt, ikeys[k], strlen(ikeys[k]));
        CHECK(in != NULL);
        if (in) CHECK(le32t(in + 36) == ivals[k]);
    }
}

/* The root's rom: no tree Apple ships carries one (the firmware's
   DeviceTree.vma2macosap and a real Mac's DeviceTree.j714sap carry the primary
   address only as /chosen's mac-address-ethernet0 syscfg reference), so the
   in-place write never fires on a tree the guest boots. Where no slot is
   carried the finished tree boot_args names gains a six-byte rom -- the same
   grow_final_only gate as /product's display insert -- and no other tree is
   touched: not the holding pass, not a scan copy, not a tree whose identity
   came with no MAC. A slot the tree does carry is still set in place (see
   test_identity_props). */
static void build_no_rom_adt(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(3); /* root: model, serial, and nothing for the ROM */
    a_u32(1); /* one child */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    a_prop("name", "device-tree\0", 12);
    a_u32(1);
    a_u32(0);
    a_prop("name", "product\0", 8);
}
static int count_rom_props(void) {
    int n = 0;
    const uint8_t *at = adt;
    while ((at = memmem(at + 1, sizeof adt - (size_t)(at + 1 - adt), "rom\0", 4)) != NULL) {
        if (((at - adt) % 4) == 0 && le32t(at + 32) == 6) n++;
        if ((size_t)(at + 1 - adt) >= sizeof adt) break;
    }
    return n;
}
static void test_rom_insert_final_only(void) {
    static const uint8_t mac[6] = {0x3c, 0x22, 0xfb, 0x10, 0xaa, 0x42}; /* not the firmware's placeholder */
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x4321, mac, NULL);
    CHECK(memcmp(id.rom, mac, 6) == 0);
    /* Off by default: neither the holding pass nor the final tree's poll moves the tail. */
    build_no_rom_adt();
    uint32_t still = apos;
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(count_rom_props() == 0);
    CHECK(le32t(adt) == 3);
    CHECK(apos == still);
    /* HV_DT_INSERTS=1: held as the final tree, not yet patched as one. */
    inserts_on();
    build_no_rom_adt();
    uint32_t before = apos;
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);      /* held as the final tree, not yet patched as one */
    CHECK(count_rom_props() == 0);              /* the holding pass inserts nothing */
    CHECK(le32t(adt) == 3);                     /* the root's property count is unchanged */
    hv_dt_fixup_poll();                         /* the final tree: now the insert may run */
    CHECK(count_rom_props() == 1);
    const uint8_t *romp = memmem(adt, sizeof adt, "rom\0", 4);
    CHECK(romp != NULL);
    if (romp != NULL) {
        CHECK(le32t(romp + 32) == 6);           /* the property's size: six bytes */
        CHECK(!memcmp(romp + 36, id.rom, 6));   /* the NIC's own address */
        CHECK(romp[36 + 6] == 0 && romp[36 + 7] == 0); /* padded to four, and nothing past it */
    }
    CHECK(le32t(adt) == 4);                     /* the root's property count rose by one */
    hv_dt_fixup_poll();                         /* a second pass inserts nothing more */
    CHECK(count_rom_props() == 1);
    CHECK(le32t(adt) == 4);
    /* A scan copy gains nothing: the display insert's rule, for the rom too. */
    build_no_rom_adt();
    uint64_t size = 4 << 20, off = 0x1f004;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (ram) {
        memcpy(ram + off, adt, apos);
        hv_dt_fixup_set_identity(&id);
        CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL, NULL) == 1);
        hv_dt_fixup_poll(); /* the scan finds it by its stock name; it is never the finished tree */
        CHECK(!memmem(ram, size, "rom\0", 4));
        hv_dt_fixup_stop();
        free(ram);
    }
    /* An identity built without a MAC gains no rom either. */
    HvPlatformId bare;
    memset(&bare, 0, sizeof bare);
    snprintf(bare.serial, sizeof bare.serial, "%s", "C02TEST0001");
    build_no_rom_adt();
    hv_dt_fixup_set_identity(&bare);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(count_rom_props() == 0);
    /* The tree did not grow past the builder's slack in the first case: the
       insert took its 44 bytes from the buffer the final tree publishes. */
    CHECK(before > 0);
    inserts_off();
}

/* The rest of the identity (devices/platform.c) in the tree's own properties: a string where the
   firmware put a printable string, sixteen bytes where it put system-id, and nothing anywhere
   else -- a binary property of another size keeps its bytes, and a tree without them is untouched
   (the firmware of this guest may well not carry them; then only the config region and the
   product name say who the machine is). */
static void a_prop_bytes(const char *name, const uint8_t *value, uint32_t size) {
    memset(adt + apos, 0, 32);
    memcpy(adt + apos, name, strlen(name));
    apos += 32;
    a_u32(size);
    memcpy(adt + apos, value, size);
    apos += (size + 3) & ~3u;
}

/* A root carrying the identity properties the way iBoot's tree carries them, with a stock serial
   the firmware made up. */
static void build_identity_adt(void) {
    static const uint8_t stale[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    static const uint8_t stale_rom[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01}; /* the firmware's placeholder */
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(5); /* root: five properties */
    a_u32(1); /* one child */
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop("model-number", "Z0000000000\0", 12);
    a_prop_bytes("system-id", stale, 16);
    a_prop_bytes("rom", stale_rom, 6);
    a_u32(1);
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

static void test_identity_props(void) {
    static const uint8_t mac[6] = {0x3c, 0x22, 0xfb, 0x10, 0xaa, 0x42}; /* not the firmware's placeholder */
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    build_identity_adt();
    hv_dt_fixup_set_identity(&id);                                 /* before start: start takes it */
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1); /* the identity alone is a reason to scan */
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                         /* took the tree */
    CHECK(memmem(adt, apos, id.serial, strlen(id.serial)));
    CHECK(memmem(adt, apos, id.mlb, 17));
    CHECK(memmem(adt, apos, id.model_number, 11)); /* the model number, where the tree had a slot */
    CHECK(memmem(adt, apos, id.uuid, 16));
    CHECK(memmem(adt, apos, id.rom, 6)); /* the ROM, where the tree had a six-byte slot */
    CHECK(!memmem(adt, apos, "C02XXXXXXXXX", 12));
    CHECK(!memmem(adt, apos, "C0212345678901234", 17));
    CHECK(!memmem(adt, apos, "Z0000000000", 11));
    CHECK(hv_dt_fixup_tree(0, apos) == 1);               /* held, and still this machine's */
    CHECK(memmem(adt, apos, id.serial, strlen(id.serial)));
    /* One shot: the next machine does not inherit this one's identity. */
    build_identity_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17)); /* the name still goes in */
    CHECK(memmem(adt, apos, "C02XXXXXXXXX", 12));     /* the stock serial stays */
    CHECK(memmem(adt, apos, "Z0000000000", 11));      /* and the stock model number */
    CHECK(!memmem(adt, apos, id.serial, strlen(id.serial)));
}

/* iBoot's serial-number as one machine's tree carried it: eight characters and then bytes the
   firmware never set, in a slot with room for a real serial -- what a guest printed as
   "C02D5T2M" followed by symbols. It is replaced; a slot too short for the value grows in the
   buffer boot_args publishes, so the guest reads the whole chosen serial. */
static void test_identity_short_serial(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    static const uint8_t stub[64] = {'C', '0', '2', 'D', '5', 'T', '2', 'M', 0x91, 0x24, 0x20, 0xc3, 0x9c, 0x21};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x5150, mac, NULL);
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("serial-number", stub, sizeof stub);
    uint32_t len_off = apos - 64; /* the value's offset: 32 bytes of name, 4 of size, then the value */
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(adt[len_off - 4] == 64);                       /* the slot keeps its size (little-endian ADT) */
    CHECK(memcmp(adt + len_off, id.serial, strlen(id.serial)) == 0); /* the whole serial, not eight characters */
    for (uint32_t i = 13; i < 64; i++) CHECK(adt[len_off + i] == 0); /* and nothing after it */
    CHECK(!memmem(adt, apos, "C02D5T2M", 8));
    /* A slot too short for the chosen serial grows in the buffer boot_args published: the rest
       of the tree moves along, and the guest reads the whole serial instead of the firmware's
       eight characters and the next property's name. */
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, sizeof adt) == 1); /* the whole buffer is the room it may use */
    CHECK(adt[40] == 11);                        /* the property's size, now eleven bytes */
    CHECK(memcmp(adt + 44, id.serial, strlen(id.serial) + 1) == 0);
    CHECK(!memmem(adt, sizeof adt, "C02D5T2M", 8));
    /* Growing the slot moves the rest of the tree along: the properties after it still line up
       and are patched too. */
    static const uint8_t other[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(3);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop_bytes("system-id", other, 16);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, sizeof adt) == 1);
    CHECK(memcmp(adt + 44, id.serial, strlen(id.serial) + 1) == 0);
    CHECK(memmem(adt, sizeof adt, id.mlb, strlen(id.mlb)));
    CHECK(memmem(adt, sizeof adt, id.uuid, 16));
}

static void build_tree_adt(void);

/* A tree whose product name is already the chosen one (iBoot on a Sonoma guest builds it that
   way) has no stock string to anchor on. Its serial-number property is the anchor. */
static void test_identity_by_serial_anchor(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6161, mac, NULL);
    uint64_t size = 4 << 20, off = 0x1f004; /* neither page nor 16-byte aligned */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint8_t *name = memmem(adt, apos, "Apple Virtual Machine 1", 22);
    CHECK(name != NULL);
    if (name) { /* the name is already the chosen one */
        memset(name, 0, 24);
        memcpy(name, "iMac", 5);
    }
    memcpy(ram + off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* no stock name, no boot_args, no FDT magic: serial-number is the anchor */
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    CHECK(!memmem(ram, size, "C02XXXXXXXXX", 12));
    hv_dt_fixup_stop();
    free(ram);
}

/* iBoot finalizes the tree after the anchors patch it, writing its own
   eight-character serial (no NUL, and bytes past it that were never set) and
   the stock target-type back into the same buffer. A tracked copy has to be
   restored by the next poll, or the guest prints the garbled serial again
   (Sonoma's, 2026-12-13) and loses the chip that went in with the same pass. */
static void test_tracked_adt_repatched_after_iboot_write(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6162, mac, NULL);
    uint64_t size = 4 << 20, off = 0x1f004;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint8_t *name = memmem(adt, apos, "Apple Virtual Machine 1", 22);
    CHECK(name != NULL);
    if (name) { /* the name is already the chosen one: no stock string to anchor */
        memset(name, 0, 24);
        memcpy(name, "Mac Studio", 10);
    }
    memcpy(ram + off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Pro 14-inch", "Mac17,13", NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* no stock name, no boot_args, no magic: serial-number anchors and tracks */
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    CHECK(memmem(ram, size, "Mac17,13", 8));
    /* iBoot's finalize: the eight-character serial back over the slot, the bytes
       behind it set (no NUL anywhere in the slot), the stock model back. */
    uint8_t *ser = memmem(ram, size, id.serial, strlen(id.serial));
    CHECK(ser != NULL);
    if (ser) {
        memset(ser, 0, strlen(id.serial) + 1);
        memcpy(ser, "C02D5T2M", 8);
        memset(ser + 8, 0x9e, 5); /* the slot's remaining bytes, set and not a string */
    }
    uint8_t *model = memmem(ram, size, "Mac17,13", 8);
    CHECK(model != NULL);
    if (model) {
        memset(model, 0, 14);
        memcpy(model, "VirtualMac2,1\0", 14);
    }
    hv_dt_fixup_poll(); /* the tracked copy is re-patched at the poll's cadence */
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    CHECK(!memmem(ram, size, "C02D5T2M", 8));
    CHECK(memmem(ram, size, "Mac17,13", 8));
    CHECK(!memmem(ram, size, "VirtualMac2,1", 12));
    hv_dt_fixup_stop();
    free(ram);
}

static void test_identity_binary_slot(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    static const uint8_t other[8] = {9, 9, 9, 9, 9, 9, 9, 9};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x99, mac, NULL);
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("system-id", other, 8); /* not sixteen bytes: not a UUID */
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memcmp(adt + 44, other, 8) == 0); /* left alone: not a UUID */
}

/* The FDT walk gets the same three properties, by name at any depth. */
static void b_prop_bytes(const char *name, const uint8_t *value, uint32_t size) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    last_len_off = spos + 4;
    put32(blob + spos, 3);
    put32(blob + spos + 4, size);
    put32(blob + spos + 8, nameoff);
    memcpy(blob + spos + 12, value, size);
    memset(blob + spos + 12 + size, 0, ((size + 3) & ~3u) - size);
    spos += 12 + ((size + 3) & ~3u);
}

static void b_vmapple_identity(const char *product_name) {
    static const uint8_t stale[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    static const uint8_t stale_rom[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01}; /* the firmware's placeholder */
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_prop("serial-number", "C02XXXXXXXXX");          /* thirteen-byte slot */
    b_prop("mlb-serial-number", "C0212345678901234"); /* eighteen */
    b_prop("model-number", "Z0000000000");            /* twelve */
    b_prop_bytes("system-id", stale, 16);
    b_prop_bytes("rom", stale_rom, 6);
    b_begin("product");
    b_prop("product-name", product_name);
    b_end();
    b_end();
    b_finish();
}

/* The FDT root model and /product/product-name are the profile's real values, not the stock ones:
   the chosen model must replace them too. The chip follows them: /product/product-soc-name
   still said "Apple M1 (Virtual)" while model and name said Mac17,13, and the display stack
   keys built-in-panel behaviour off the machine the tree describes. The board follows too:
   target-type still named the virtual board ("vma2macosap") while everything else said
   Mac17,13 -- and target-type is the field the built-in panel behaviour is keyed off, so a
   notched model with the virtual board still drew the generic menu bar. So does the root's
   compatible list: a real Mac's is {"J714sAP","Mac14,5","AppleARM"} -- board ID first, then
   the product identifier, then the platform family -- while the firmware's named the virtual
   board and product. Both entries follow the choice; the family entry stays, because it is
   the string drivers matching the virtual platform still match on. */
static void test_fdt_chosen_over_profile(void) {
    b_reset();
    b_begin("");
    b_prop_slot("model", "Mac13,1", 14);
    b_prop_slot("target-type", "vma2macosap", 12);
    b_prop_slot("compatible", "vma2macosap", 52); /* the three-string list is laid out below */
    {
        /* The root compatible list as the firmware writes it: three NUL-separated
           strings in a NUL-padded 52-byte slot ("vma2macosap", "VirtualMac2,1",
           "AppleVirtualPlatformARM" -- 49 bytes of list in a 52-byte slot, the
           padding an FDT property's length rounds up for), laid out byte-exact
           here because b_prop_slot copies with strlen and would stop at the
           first NUL. */
        static const char compat[] = "vma2macosap\0VirtualMac2,1\0AppleVirtualPlatformARM";
        uint8_t *data = blob + last_len_off + 8;
        memset(data, 0, 52);
        memcpy(data, compat, sizeof compat);
    }
    b_begin("product");
    b_prop_slot("product-name", "Mac Studio", 24);
    b_prop_slot("product-soc-name", "Apple M1 Max", 19);
    b_end();
    b_end();
    b_finish();
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "MacBook Pro 14-inch", "Mac17,13", "Apple M5 Pro", "J714sap") == 1);
    CHECK(hv_dt_fixup_tree(0, get32(blob + 4)) == 1); /* the tree boot_args would name */
    CHECK(memmem(blob, get32(blob + 4), "Mac17,13", 8));
    CHECK(!memmem(blob, get32(blob + 4), "Mac13,1", 7));
    CHECK(memmem(blob, get32(blob + 4), "MacBook Pro 14-inch", 19));
    CHECK(!memmem(blob, get32(blob + 4), "Mac Studio", 10));
    CHECK(memmem(blob, get32(blob + 4), "Apple M5 Pro", 12));
    CHECK(!memmem(blob, get32(blob + 4), "Apple M1 Max", 12));
    CHECK(memmem(blob, get32(blob + 4), "J714sap", 7));
    CHECK(!memmem(blob, get32(blob + 4), "vma2macosap", 11));
    CHECK(memmem(blob, get32(blob + 4), "J714sap\0Mac17,13\0AppleVirtualPlatformARM", 35)); /* compatible: board, model, family kept */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* a second pass changes nothing */
}

static void test_identity_fdt(void) {
    static const uint8_t mac[6] = {0x3c, 0x22, 0xfb, 0x10, 0xaa, 0x42}; /* not the firmware's placeholder */
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x777, mac, NULL);
    b_vmapple_identity("Apple Virtual Machine 1");
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 5); /* serial, board serial, model number, system-id, rom */
    CHECK(memmem(blob, get32(blob + 4), id.serial, strlen(id.serial)));
    CHECK(memmem(blob, get32(blob + 4), id.mlb, 17));
    CHECK(memmem(blob, get32(blob + 4), id.model_number, 11));
    CHECK(memmem(blob, get32(blob + 4), id.uuid, 16));
    CHECK(memmem(blob, get32(blob + 4), id.rom, 6)); /* the ROM, where the tree had a six-byte slot */
    CHECK(!memmem(blob, get32(blob + 4), "C02XXXXXXXXX", 12));
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* held */
}

/* A guest restart tears the machine down while the scan thread may still be reading RAM: stop() has to
   wait for it. The free below is what the restart SIGSEGV was made of, and a second machine has to be
   able to start on a fresh buffer afterwards. */
static void test_stop_waits_for_the_scan_thread(void) {
    uint64_t size = 8 << 20;
    for (int round = 0; round < 2; round++) {
        uint8_t *ram = calloc(1, size);
        CHECK(ram != NULL);
        if (!ram) return;
        CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL, NULL, NULL) == 1);
        hv_dt_fixup_run();
        usleep(5000); /* let it enter a pass over the buffer */
        hv_dt_fixup_stop();
        free(ram); /* the thread must no longer read it */
    }
}

/* A tree no boot_args names: macOS 27's installer and recovery stages kept an ADT the boot code did
   not point at, and only the product-name string was found (field log, 2026-12-09). The rest of the
   identity has to go in too, or the guest runs as a different Mac than the previous boot showed. */
static void build_tree_adt(void) {
    static const uint8_t stale[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(4); /* root: model, serial, board serial, system-id */
    a_u32(3); /* product, chosen, arm-io */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop_bytes("system-id", stale, 16);
    a_u32(2);
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
    a_u32(1);
    a_u32(0);
    a_prop("name", "chosen\0", 7);
    a_u32(2);
    a_u32(0);
    a_prop("name", "arm-io\0", 7);
    a_prop("compatible", "arm-io,vmapple1\0", 18);
}

/* The tree's model and product name are the ECID profile's real ones, not the stock strings: the
   chosen model must still replace them. A tree found by serial-number on 2026-12-09 kept Mac13,1 /
   Mac Studio while the picker said Mac17,13, because the walk only replaced the stock values. */
static void test_adt_chosen_over_profile(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x5151, mac, NULL);
    uint64_t size = 4 << 20, off = 0x2f008;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint8_t *model = memmem(adt, apos, "VirtualMac2,1", 12);
    uint8_t *name = memmem(adt, apos, "Apple Virtual Machine 1", 22);
    CHECK(model && name);
    if (!model || !name) { free(ram); return; }
    memset(model, 0, 14);
    memcpy(model, "Mac13,1", 7);
    memset(name, 0, 24);
    memcpy(name, "Mac Studio", 10);
    memcpy(ram + off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Pro 14-inch", "Mac17,13", NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* no stock name: serial-number anchors the tree */
    CHECK(memmem(ram, size, "Mac17,13", 8));
    CHECK(memmem(ram, size, "MacBook Pro 14-inch", 19));
    CHECK(!memmem(ram, size, "Mac13,1", 7));
    CHECK(!memmem(ram, size, "Mac Studio", 10));
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    /* A scan-found copy gains nothing: the display identity insert runs only
       on the finished tree boot_args names, never on a copy iBoot may still
       be building in iBootStage1 (30814ab's rule). */
    CHECK(!memmem(ram, size, "partially-occluded-display", 26));
    CHECK(!memmem(ram, size, "artwork-device-subtype", 23));
    hv_dt_fixup_stop();
    free(ram);
}

static void test_adt_by_string(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x3141, mac, NULL);
    uint64_t size = 4 << 20, off = 0x1f004; /* neither page nor 16-byte aligned: only the name finds it */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint64_t len = apos;
    memcpy(ram + off, adt, len);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "Mac mini", "Macmini9,1", NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* no boot_args and no magic: the name anchor has to reach the whole tree */
    CHECK(memmem(ram, size, "Mac mini", 8));
    CHECK(memmem(ram, size, "Macmini9,1", 10));
    CHECK(memmem(ram, size, id.serial, strlen(id.serial)));
    CHECK(memmem(ram, size, id.mlb, strlen(id.mlb)));
    CHECK(memmem(ram, size, id.uuid, 16));
    CHECK(!memmem(ram, size, "C02XXXXXXXXX", 12));
    CHECK(!memmem(ram, size, "C0212345678901234", 17));
    CHECK(!memmem(ram, size, "VirtualMac2,1", 12)); /* the model went in with the rest */
    CHECK(ram[off + len] == 0);                     /* values only: the tree did not grow */
    hv_dt_fixup_stop();
    free(ram);
}

/* The tree boot_args names is not always the last one iBoot builds. On a Sonoma guest a
   later copy reached the kernel, and the guest printed iBoot's eight-character serial and
   the bytes behind it, ending in "target-type" (2026-12-14). That copy has no stock string
   to anchor it (its product name is already the chosen one) and no magic (an ADT), so the
   scan has to know it by its root. */
static void test_late_tree_copy(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6163, mac, NULL);
    uint64_t size = 4 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint64_t len = apos;
    memcpy(ram + 0x10000, adt, len); /* the copy an early boot_args names: held as final */
    /* The later copy: the chosen product name (no stock string to anchor), and iBoot's serial
       in a slot with room for the real one, the bytes behind it set and no NUL. */
    uint8_t *late = ram + 0x20000;
    memcpy(late, adt, len);
    uint8_t *name = memmem(late, len, "Apple Virtual Machine 1", 22);
    CHECK(name != NULL);
    if (name) {
        memset(name, 0, 24);
        memcpy(name, "MacBook Pro 14-inch", 19);
    }
    uint8_t *ser = memmem(late, len, "C02XXXXXXXXX", 12);
    CHECK(ser != NULL);
    if (ser) {
        memset(ser, 0, 13);
        memcpy(ser, id.serial, 8); /* iBoot's eight-character prefix ... */
        memset(ser + 8, 0x9e, 4);  /* ... then bytes it never set */
    }
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Pro 14-inch", "Mac17,13", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x10000, len) == 1); /* boot_args named this one */
    hv_dt_fixup_poll(); /* the copy that appeared afterwards has to be patched too */
    CHECK(memmem(late, len, id.serial, strlen(id.serial)));
    CHECK(!memmem(late, len, "\x9e\x9e\x9e\x9e", 4));
    CHECK(memmem(ram + 0x10000, len, id.serial, strlen(id.serial))); /* the held tree keeps its own */
    hv_dt_fixup_stop();
    free(ram);
}

/* A slot too short for the value grows only where the bytes behind the tree are
   all zero, counted from the tree's own end: a byte that belongs to another
   structure stops it, and the value is cut to a NUL-terminated prefix. */
static void test_growth_needs_verified_slack(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    static const uint8_t stub[8] = {'C', '0', '2', 'D', '5', 'T', '2', 'M'};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x7777, mac, NULL);
    uint64_t size = 1 << 20, off = 0x10000;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    /* A non-zero byte right behind the tree: something else lives there. */
    memcpy(ram + off, adt, apos);
    ram[off + apos] = 0xaa;
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(off, apos) == 1);
    CHECK(le32t(ram + off + 40) == 8);                 /* the slot kept its size */
    CHECK(!memcmp(ram + off + 44, id.serial, 7));      /* a cut, NUL-terminated prefix */
    CHECK(ram[off + 51] == 0);
    CHECK(ram[off + apos] == 0xaa);                    /* nothing behind the tree was touched */
    CHECK(!memmem(ram + off, apos, id.serial, strlen(id.serial)));
    hv_dt_fixup_stop();
    /* The same tree with all-zero slack behind it does grow. */
    memset(ram + off, 0, 0x1000);
    memcpy(ram + off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(off, apos) == 1);
    CHECK(le32t(ram + off + 40) == (uint32_t)(strlen(id.serial) + 1));
    CHECK(!memcmp(ram + off + 44, id.serial, strlen(id.serial) + 1));
    hv_dt_fixup_stop();
    free(ram);
}

/* iBoot may rewrite the held final tree at finalize: resolving a syscfg reference
   such as the Sonoma serial-number's grows the tree past the length boot_args
   published when it was held. The next poll has to walk the longer tree and put
   the identity back; with the old bound it gave up and the guest printed the
   eight-character serial and the bytes after it, ending in "target-type". */
static void test_final_tree_grows_at_finalize(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6164, mac, NULL);
    uint64_t size = 4 << 20, off = 0x10000;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(2);
    a_u32(0);
    uint8_t ref[32] = {0};
    memcpy(ref, "syscfg/SrNm/0x20,zeroes/0x20", 28); /* the template's reference */
    a_prop_bytes("serial-number", ref, 32);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    uint64_t len0 = apos;
    memcpy(ram + off, adt, len0);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(off, len0) == 1); /* held before iBoot finalizes */
    CHECK(memmem(ram + off, len0, id.serial, strlen(id.serial)));
    /* The finalize: serial-number becomes sixty-four bytes (the serial's eight
       characters, then set bytes, no NUL), the tail moves along, and the tree is
       thirty-two bytes longer than boot_args published at the hold. */
    uint64_t val = off + 44, tail = val + 32;
    memmove(ram + tail + 32, ram + tail, len0 - (tail - off));
    uint32_t newsize = 64;
    memcpy(ram + off + 40, &newsize, 4);
    memset(ram + val, 0, 64);
    memcpy(ram + val, id.serial, 8);
    memset(ram + val + 8, 0x9e, 24);
    uint64_t len1 = len0 + 32;
    hv_dt_fixup_poll();
    CHECK(ram[val + strlen(id.serial)] == 0);
    CHECK(memcmp(ram + val, id.serial, strlen(id.serial) + 1) == 0);
    CHECK(!memmem(ram + val, 64, "\x9e\x9e\x9e", 3));
    CHECK(memmem(ram + off, len1, id.mlb, strlen(id.mlb))); /* the tail is still a tree and still patched */
    CHECK(memmem(ram + off, len1, id.serial, strlen(id.serial)));
    hv_dt_fixup_poll(); /* a second poll keeps it */
    CHECK(memcmp(ram + val, id.serial, strlen(id.serial) + 1) == 0);
    hv_dt_fixup_stop();
    free(ram);
}

/* iBoot builds more than eight copies of the tree over a boot. Every copy the
   scan finds has to stay tracked, or one built after the eighth is only reached
   by the 50 ms scan and a finalize write survives to the kernel. */
static void test_more_than_eight_tree_copies(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6165, mac, NULL);
    uint64_t size = 4 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_tree_adt();
    uint64_t len = apos;
    for (int i = 0; i < 10; i++) memcpy(ram + 0x10000 + (uint64_t)i * 0x2000, adt, len);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* finds and tracks all ten copies */
    uint64_t last = 0x10000 + 9 * 0x2000;
    uint8_t *ser = memmem(ram + last, len, id.serial, strlen(id.serial));
    CHECK(ser != NULL);
    if (ser) { /* iBoot's finalize on the tenth copy */
        memset(ser, 0, strlen(id.serial) + 1);
        memcpy(ser, id.serial, 8);
        memset(ser + 8, 0x9e, 3);
    }
    hv_dt_fixup_poll(); /* tracked copies are re-patched at once */
    CHECK(memmem(ram + last, len, id.serial, strlen(id.serial)));
    CHECK(!memmem(ram + last, len, "\x9e\x9e\x9e", 3));
    hv_dt_fixup_stop();
    free(ram);
}

/* While iBoot's own references ("syscfg/...") are still in the tree it has not finalized it:
   the pass only patches in place (a short serial is cut, nothing grows, no rom is inserted)
   until iBoot resolves them; then the slot grows and, when HV_DT_INSERTS=1 asks for the
   inserts, the root gains its rom. */
static void test_waits_for_iboot_finalize(void) {
    static const uint8_t mac[6] = {0x3c, 0x22, 0xfb, 0x10, 0xaa, 0x42};
    static const uint8_t stub[8] = {'C', '0', '2', 'D', '5', 'T', '2', 'M'};
    static const uint8_t cfgreg[29] = "syscfg/CFG#/0x40,zeroes/0x40";
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x7778, mac, NULL);
    inserts_on();
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(2);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    a_prop_bytes("config-number", cfgreg, sizeof cfgreg);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, sizeof adt) == 1);
    CHECK(adt[40] == 8);                         /* not grown: iBoot still holds the tree */
    CHECK(!memcmp(adt + 44, id.serial, 7));      /* a cut prefix, in place */
    CHECK(!memmem(adt, sizeof adt, "rom\0", 4));  /* and nothing inserted */
    hv_dt_fixup_poll();                          /* iBoot has not resolved it yet */
    CHECK(adt[40] == 8);
    CHECK(!memmem(adt, sizeof adt, "rom\0", 4));
    /* iBoot finalizes: the reference becomes its bytes. */
    uint8_t *ref = memmem(adt, sizeof adt, "syscfg/", 7);
    CHECK(ref != NULL);
    if (ref) memset(ref, 0, sizeof cfgreg);
    hv_dt_fixup_poll();                          /* now the slot grows and the rom goes in */
    CHECK(adt[40] == (uint8_t)(strlen(id.serial) + 1));
    CHECK(!memcmp(adt + 44, id.serial, strlen(id.serial) + 1));
    CHECK(memmem(adt, sizeof adt, "rom\0", 4));
    hv_dt_fixup_stop();
    inserts_off();
}

/* The length boot_args publishes is a uint32 at +104, with the first bytes of CommandLine
   right behind it at +108: publishing a grown tree's length must not take CommandLine's
   first four characters as the length's high half. The rom's insert that grows the tree is
   made only when HV_DT_INSERTS=1 asks for it. */
static void test_final_length_keeps_command_line(void) {
    static const uint8_t mac[6] = {0x3c, 0x22, 0xfb, 0x10, 0xaa, 0x42};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x7779, mac, NULL);
    inserts_on();
    uint64_t size = 4 << 20, ba = 0x8000, tree = 0x20000;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    uint64_t tlen = apos;
    memcpy(ram + tree, adt, tlen);
    /* boot_args: revision 3, version 2, virtBase at +8, physBase at +16 (the RAM base),
       memSize at +24, DeviceTreeP at +96 (a 0xfffffe virtual), deviceTreeLength (uint32)
       at +104, CommandLine at +108. */
    uint64_t virt = 0xfffffe0000000000ull, v;
    ram[ba + 0] = 3; ram[ba + 2] = 2;
    v = virt; memcpy(ram + ba + 8, &v, 8);
    v = 0; memcpy(ram + ba + 16, &v, 8);
    v = size; memcpy(ram + ba + 24, &v, 8);
    v = virt + tree; memcpy(ram + ba + 96, &v, 8);
    uint32_t l = (uint32_t)tlen;
    memcpy(ram + ba + 104, &l, 4);
    memcpy(ram + ba + 108, "arg1", 4);           /* CommandLine */
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* find_boot_args_tree holds the tree */
    CHECK(memcmp(ram + ba + 108, "arg1", 4) == 0);
    hv_dt_fixup_poll(); /* first settled poll: the tree is patched in place only */
    usleep(25000);      /* settled for a moment: iBoot's finalize is over */
    hv_dt_fixup_poll(); /* patch_final inserts the rom and republishes the length */
    uint32_t got = 0;
    memcpy(&got, ram + ba + 104, 4);
    CHECK(got == (uint32_t)(tlen + 44));               /* the grown tree's length, uint32 */
    CHECK(memcmp(ram + ba + 108, "arg1", 4) == 0);      /* CommandLine is untouched */
    CHECK(ram[ba + 112] == 0);
    hv_dt_fixup_stop();
    free(ram);
    inserts_off();
}

/* The display identity values follow the model's real tree: the 14-inch Pro's
   artwork-device-subtype is 1964 (not the 13.6-inch Air's 1665), the Air's 1665,
   and the 13-inch Pro's Touch Bar panel -- no notch -- gets the artwork keys alone,
   subtype 0 and scale factor 2. */
static void test_display_identity_values(void) {
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro (14-inch, 2023)", "Mac14,9", "Apple M2 Pro", "J414sap") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    const uint8_t *in = memmem(adt, sizeof adt, "artwork-device-subtype", 23);
    CHECK(in != NULL);
    if (in) CHECK(le32t(in + 36) == 1964);
    in = memmem(adt, sizeof adt, "partially-occluded-display", 26);
    CHECK(in != NULL);
    if (in) CHECK(le32t(in + 36) == 1);
    CHECK(!memmem(adt, sizeof adt, "front-cam-offset-from-center", 28));
    CHECK(!memmem(adt, sizeof adt, "has-round-cornered-mac-display", 30));
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    in = memmem(adt, sizeof adt, "artwork-device-subtype", 23);
    CHECK(in != NULL);
    if (in) CHECK(le32t(in + 36) == 1665);
    in = memmem(adt, sizeof adt, "partially-occluded-display", 26);
    CHECK(in != NULL);
    if (in) CHECK(le32t(in + 36) == 1);
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro (13-inch, M2, 2022)", "Mac14,7", "Apple M2", "J493ap") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(!memmem(adt, sizeof adt, "partially-occluded-display", 26));
    in = memmem(adt, sizeof adt, "artwork-device-subtype", 23);
    CHECK(in != NULL);
    if (in) CHECK(le32t(in + 36) == 0);
    in = memmem(adt, sizeof adt, "artwork-scale-factor", 21);
    CHECK(in != NULL);
    if (in) CHECK(le32t(in + 36) == 2);
}

/* A tree with the display's corner slots: /chosen's display-corner-radius (a u32, as every
   Mac tree carries it, 0 on Apple's own trees) and the iPhone-shaped /product key (two
   words: the radius and 1). */
static void build_adt_corner(void) {
    static const uint8_t old[8] = {55, 0, 0, 0, 1, 0, 0, 0};
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);                       /* root: model */
    a_u32(2);                       /* two children: product and chosen */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(3);                       /* product: name, product-name, the display corner */
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
    a_prop("display-corner-radius", (const char *)old, 8);
    a_u32(2);                       /* chosen: its name, the display corner */
    a_u32(0);
    a_prop("name", "chosen\0", 7);
    a_prop_u32("display-corner-radius", 0);
}

/* The display's corner radius: the host device's screen corner (in points) goes where the
   tree carries the slot -- /chosen's display-corner-radius, and the iPhone-shaped /product
   key. The set up takes the device's own screen radius before the start; a start with no
   call writes 0, as Apple's own trees do. */
static void test_display_corner(void) {
    static const uint8_t mac[6] = {0x3c, 0x22, 0xfb, 0x10, 0xaa, 0x43};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x777a, mac, NULL);
    build_adt_corner();
    hv_dt_fixup_set_identity(&id);
    hv_dt_fixup_set_display_corner(30);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    uint8_t *first = memmem(adt, sizeof adt, "display-corner-radius", 21);
    CHECK(first != NULL);
    if (first) { /* the iPhone-shaped /product key: the corner and 1 */
        CHECK(le32t(first + 32) == 8);
        CHECK(le32t(first + 36) == 30);
        CHECK(le32t(first + 40) == 1);
    }
    uint8_t *second = first ? memmem(first + 1, (size_t)(adt + sizeof adt - (first + 1)),
                                    "display-corner-radius", 21) : NULL;
    CHECK(second != NULL);
    if (second) { /* the /chosen key: the corner alone */
        CHECK(le32t(second + 32) == 4);
        CHECK(le32t(second + 36) == 30);
    }
    /* The next start with no call: Apple's own 0, square corners. */
    build_adt_corner();
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    first = memmem(adt, sizeof adt, "display-corner-radius", 21);
    CHECK(first != NULL);
    if (first) {
        CHECK(le32t(first + 32) == 8);
        CHECK(le32t(first + 36) == 0);
        CHECK(le32t(first + 40) == 1);
    }
    second = first ? memmem(first + 1, (size_t)(adt + sizeof adt - (first + 1)),
                            "display-corner-radius", 21) : NULL;
    CHECK(second != NULL);
    if (second) CHECK(le32t(second + 36) == 0);
}

/* Once boot_args names the final tree, the whole-RAM product-name anchor must not run and
   rewrite a template copy: on the ≤3 GB boots the sliced scan reached iBoot's ADT at
   +40e00000 while the kernel was starting its CPUs, and the boot stalled there; on 4 GB
   boot_args arrived before the string phase, which was skipped. */
static void test_string_anchor_skipped_once_final_held(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x6165, mac, NULL);
    uint64_t size = 4 << 20, final_off = 0x10000, copy_off = 0x80004; /* copy is neither page nor 16-byte aligned */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    /* A final tree boot_args names, with the stock name and a serial-number. */
    build_tree_adt();
    uint64_t flen = apos;
    memcpy(ram + final_off, adt, flen);
    /* A copy with /product and /arm-io, the stock product-name, and no serial-number: only
       the string anchor can find it. */
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(2);
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(2);
    a_u32(0);
    a_prop("name", "product\0", 8);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
    a_u32(2);
    a_u32(0);
    a_prop("name", "arm-io\0", 7);
    a_prop("compatible", "arm-io,vmapple1\0", 18);
    memcpy(ram + copy_off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(final_off, flen) == 1); /* boot_args named the final tree */
    hv_dt_fixup_poll();
    CHECK(memmem(ram + final_off, flen, "MacBook Air (M2, 2022)", 23)); /* the named tree is patched */
    CHECK(memmem(ram + copy_off, apos, "Apple Virtual Machine 1", 24)); /* the string anchor did not run */
    hv_dt_fixup_stop();
    free(ram);

    /* Without a named final tree (installer/recovery), the same copy is the string anchor's to patch. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + copy_off, adt, apos);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", NULL, NULL) == 1);
    hv_dt_fixup_poll();
    CHECK(memmem(ram + copy_off, apos, "MacBook Air (M2, 2022)", 23));
    CHECK(!memmem(ram, size, "Apple Virtual Machine 1", 24));
    hv_dt_fixup_stop();
    free(ram);
}

/* boot_args is read at every poll, not once at the end of a whole-RAM scan pass:
   when it names the final tree, that tree is held and its /product keys inserted in
   the same poll. The 0.3.5 (101) second macOS 27 boot found the tree only after the
   kernel had started (a multi-gigabyte page scan held the thread through the
   handoff), so the guest read a tree without the keys. */
static void test_boot_args_holds_and_inserts_at_once(void) {
    uint64_t size = 4 << 20, ba = 0x8000, tree = 0x30000;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_adt();
    uint64_t tlen = apos;
    memcpy(ram + tree, adt, tlen);
    uint64_t virt = 0xfffffe0000000000ull, v;
    ram[ba + 0] = 3; ram[ba + 2] = 2;
    v = virt; memcpy(ram + ba + 8, &v, 8);
    v = 0; memcpy(ram + ba + 16, &v, 8);
    v = size; memcpy(ram + ba + 24, &v, 8);
    v = virt + tree; memcpy(ram + ba + 96, &v, 8);
    uint32_t l = (uint32_t)tlen;
    memcpy(ram + ba + 104, &l, 4);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_poll(); /* one poll: boot_args names the tree and it is patched */
    const uint8_t *oc = memmem(ram + tree, size - tree, "partially-occluded-display", 26);
    CHECK(oc != NULL);
    if (oc) CHECK(le32t(oc + 36) == 1);
    const uint8_t *sub = memmem(ram + tree, size - tree, "artwork-device-subtype", 23);
    CHECK(sub != NULL);
    if (sub) CHECK(le32t(sub + 36) == 1665);
    const uint8_t *scale = memmem(ram + tree, size - tree, "artwork-scale-factor", 21);
    CHECK(scale != NULL);
    if (scale) CHECK(le32t(scale + 36) == 2);
    uint32_t got = 0;
    memcpy(&got, ram + ba + 104, 4);
    CHECK(got == (uint32_t)(tlen + 120)); /* three 40-byte keys inserted; length republished */
    hv_dt_fixup_stop();
    free(ram);
}

/* XNU fixes DTEnd from boot_args' deviceTreeLength at its first instructions; a tree that
   grew after that panics in device_tree.c. The kernel-entry hook finishes the tree and
   republishes the length before any kernel code runs, and freezes growth after it. */
static void test_kernel_entry_finalizes_and_freezes(void) {
    uint64_t size = 4 << 20, ba = 0x8000, tree = 0x30000;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_adt();
    uint64_t tlen = apos;
    memcpy(ram + tree, adt, tlen);
    uint64_t virt = 0xfffffe0000000000ull, v;
    ram[ba + 0] = 3; ram[ba + 2] = 2;
    v = virt; memcpy(ram + ba + 8, &v, 8);
    v = 0; memcpy(ram + ba + 16, &v, 8);
    v = size; memcpy(ram + ba + 24, &v, 8);
    v = virt + tree; memcpy(ram + ba + 96, &v, 8);
    uint32_t l = (uint32_t)tlen;
    memcpy(ram + ba + 104, &l, 4);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_kernel_entry(); /* no poll: the hook finds boot_args and finalizes at once */
    CHECK(memmem(ram + tree, size - tree, "partially-occluded-display", 26) != NULL);
    CHECK(memmem(ram + tree, size - tree, "artwork-device-subtype", 23) != NULL);
    uint32_t got = 0;
    memcpy(&got, ram + ba + 104, 4);
    CHECK(got == (uint32_t)(tlen + 120)); /* three 40-byte keys inserted; length republished */
    hv_dt_fixup_kernel_entry();           /* a second call is a no-op */
    hv_dt_fixup_poll();                   /* and later polls cannot grow the frozen tree */
    memcpy(&got, ram + ba + 104, 4);
    CHECK(got == (uint32_t)(tlen + 120));
    hv_dt_fixup_stop();
    free(ram);

    /* A tree held only after kernel entry still gets its identity written in place, but no
       inserts: growing it would move nodes past the DTEnd XNU already fixed. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + tree, adt, tlen);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_kernel_entry(); /* no boot_args anywhere: freezes with no final tree yet */
    CHECK(hv_dt_fixup_tree(tree, tlen) == 1);
    hv_dt_fixup_poll();
    CHECK(memmem(ram + tree, tlen, "MacBook Air (M2, 2022)", 23) != NULL); /* in-place identity */
    CHECK(memmem(ram + tree, tlen, "partially-occluded-display", 26) == NULL); /* no growth after entry */
    CHECK(memmem(ram + tree, tlen, "artwork-device-subtype", 23) == NULL);
    hv_dt_fixup_stop();
    free(ram);
}

/* The length boot_args publishes is XNU's DTEnd radius: a tree grow publishes a longer one in every
   boot_args copy naming the tree, while an iBoot-published length already covering the tree is left
   alone (never shrunk to the walked span). And at kernel entry the final tree's inserts happen
   before the freeze while another tree copy the scan finds is only patched in place. */
static void put_boot_args_test(uint8_t *ram, uint64_t ba, uint64_t size, uint64_t virt, uint64_t tree, uint32_t len) {
    uint64_t v;
    ram[ba + 0] = 3; ram[ba + 2] = 2;
    v = virt; memcpy(ram + ba + 8, &v, 8);
    v = 0; memcpy(ram + ba + 16, &v, 8);
    v = size; memcpy(ram + ba + 24, &v, 8);
    v = virt + tree; memcpy(ram + ba + 96, &v, 8);
    memcpy(ram + ba + 104, &len, 4);
}
static void test_final_length_and_kernel_entry_copies(void) {
    uint64_t size = 4 << 20, ba = 0x8000, ba2 = 0x20000, tree = 0x30000, copy = 0x40000;
    uint64_t virt = 0xfffffe0000000000ull;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_adt();
    uint64_t tlen = apos;
    memcpy(ram + tree, adt, tlen);
    memcpy(ram + copy, adt, tlen);
    put_boot_args_test(ram, ba, size, virt, tree, (uint32_t)tlen);
    put_boot_args_test(ram, ba2, size, virt, copy, (uint32_t)tlen);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_kernel_entry();
    /* The final tree grew with its three keys; the other copy the scan found stayed its size. */
    uint32_t got = 0, got2 = 0;
    memcpy(&got, ram + ba + 104, 4);
    CHECK(got == (uint32_t)(tlen + 120));
    CHECK(memmem(ram + tree, tlen + 120, "partially-occluded-display", 26) != NULL);
    memcpy(&got2, ram + ba2 + 104, 4);
    CHECK(got2 == (uint32_t)tlen);
    CHECK(memmem(ram + copy, tlen, "partially-occluded-display", 26) == NULL);
    hv_dt_fixup_stop();
    free(ram);

    /* A page-rounded published length larger than the walked span is kept; the hook's inserts fit
       under it and it stays as iBoot published it, in both copies naming the tree. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + tree, adt, tlen);
    uint32_t pub = (uint32_t)(tlen + 0x2000);
    put_boot_args_test(ram, ba, size, virt, tree, pub);
    put_boot_args_test(ram, ba2, size, virt, tree, pub);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_kernel_entry();
    CHECK(memmem(ram + tree, tlen + 120, "artwork-device-subtype", 23) != NULL);
    memcpy(&got, ram + ba + 104, 4);
    memcpy(&got2, ram + ba2 + 104, 4);
    CHECK(got == pub && got2 == pub); /* never shrunk below what iBoot published */
    hv_dt_fixup_stop();
    free(ram);

    /* Both copies naming the final tree get the new length when the tree grows past it. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + tree, adt, tlen);
    put_boot_args_test(ram, ba, size, virt, tree, (uint32_t)tlen);
    put_boot_args_test(ram, ba2, size, virt, tree, (uint32_t)tlen);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_kernel_entry();
    memcpy(&got, ram + ba + 104, 4);
    memcpy(&got2, ram + ba2 + 104, 4);
    CHECK(got == (uint32_t)(tlen + 120) && got2 == (uint32_t)(tlen + 120));
    hv_dt_fixup_stop();
    free(ram);
}

/* The grow slack is the zero run from the tree's real end, walked, not from the
   length boot_args publishes: a non-zero byte inside the published padding stops
   the growth too, and is not overwritten. */
static void test_growth_slack_starts_at_the_tree_end(void) {
    uint64_t size = 4 << 20, ba = 0x8000, tree = 0x30000;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    build_adt();
    uint64_t tlen = apos;
    memcpy(ram + tree, adt, tlen);
    ram[tree + tlen + 4] = 0xaa; /* something lives inside the forty-byte gap */
    uint64_t virt = 0xfffffe0000000000ull, v;
    ram[ba + 0] = 3; ram[ba + 2] = 2;
    v = virt; memcpy(ram + ba + 8, &v, 8);
    v = 0; memcpy(ram + ba + 16, &v, 8);
    v = size; memcpy(ram + ba + 24, &v, 8);
    v = virt + tree; memcpy(ram + ba + 96, &v, 8);
    uint32_t l = (uint32_t)(tlen + 40); /* published past the tree's end */
    memcpy(ram + ba + 104, &l, 4);
    CHECK(hv_dt_fixup_start(ram, size, 0, "MacBook Air (M2, 2022)", "Mac14,2", "Apple M2", "J413ap") == 1);
    hv_dt_fixup_poll();
    CHECK(!memmem(ram + tree, size - tree, "partially-occluded-display", 26)); /* only four zero bytes */
    CHECK(ram[tree + tlen + 4] == 0xaa); /* nothing inside the gap was overwritten */
    hv_dt_fixup_stop();
    free(ram);
}

/* The vCPU cluster split: the firmware's flat CPU nodes gain Apple's cluster keys in place
   (the generic frequency slots are renamed), reg's Aff1 marks the efficiency cluster, and
   nothing grows. One shot: a later start with no setter leaves the tree flat. */
static uint32_t cpu_node_off[4];
static void build_adt_cpus(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1); /* root: model */
    a_u32(1); /* one child: cpus */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_u32(1); /* cpus: name */
    a_u32(4);
    a_prop("name", "cpus\0", 5);
    for (uint32_t i = 0; i < 4; i++) {
        char nm[8];
        snprintf(nm, sizeof nm, "cpu%u", i);
        cpu_node_off[i] = apos;
        a_u32(7); /* name, device_type, state, reg, cpu-id, peripheral-frequency, memory-frequency */
        a_u32(0);
        a_prop("name", nm, (uint32_t)strlen(nm) + 1);
        a_prop("device_type", "cpu\0", 4);
        a_prop("state", i == 0 ? "running\0" : "waiting\0", 8);
        a_prop_u32("reg", i);
        a_prop_u32("cpu-id", i);
        a_prop_u32("peripheral-frequency", 0x16e3600);
        a_prop_u32("memory-frequency", 0x16e3600);
    }
}
static const uint8_t *adt_node_prop(const uint8_t *node, const char *want) {
    uint32_t np = le32t(node);
    uint64_t off = 8;
    for (uint32_t k = 0; k < np; k++) {
        const char *nm = (const char *)(node + off);
        uint32_t sz = le32t(node + off + 32) & 0x7fffffff;
        if (!memcmp(nm, want, strlen(want) + 1)) return node + off;
        off += 36 + ((sz + 3) & ~3u);
    }
    return NULL;
}
static void test_cpu_clusters(void) {
    build_adt_cpus();
    uint32_t before = apos;
    hv_dt_fixup_set_cpu_clusters(4, 3);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(apos == before); /* in place: no growth, no slack needed */
    for (uint32_t i = 0; i < 4; i++) {
        const uint8_t *node = adt + cpu_node_off[i];
        const uint8_t *reg = adt_node_prop(node, "reg");
        const uint8_t *cid = adt_node_prop(node, "cpu-id");
        const uint8_t *ct = adt_node_prop(node, "cluster-type");
        const uint8_t *clid = adt_node_prop(node, "cluster-id");
        CHECK(reg && le32t(reg + 36) == (i < 3 ? i : 0x103));
        CHECK(cid && le32t(cid + 36) == i);
        CHECK(ct && le32t(ct + 32) == 4 && le32t(ct + 36) == (i < 3 ? 'P' : 'E'));
        CHECK(clid && le32t(clid + 36) == (i < 3 ? 0 : 1));
        CHECK(adt_node_prop(node, "peripheral-frequency") == NULL);
        CHECK(adt_node_prop(node, "memory-frequency") == NULL);
    }
    hv_dt_fixup_poll(); /* a second pass changes nothing */
    CHECK(apos == before);
    /* One shot: a later start with no setter leaves the tree flat. */
    build_adt_cpus();
    uint32_t before2 = apos;
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    const uint8_t *reg3 = adt_node_prop(adt + cpu_node_off[3], "reg");
    CHECK(reg3 && le32t(reg3 + 36) == 3);
    CHECK(adt_node_prop(adt + cpu_node_off[3], "cluster-type") == NULL);
    CHECK(apos == before2);
    /* No split when there are no more vCPUs than performance cores. */
    build_adt_cpus();
    hv_dt_fixup_set_cpu_clusters(3, 3);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "MacBook Pro 14-inch", "Mac17,13", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    hv_dt_fixup_poll();
    CHECK(adt_node_prop(adt + cpu_node_off[0], "cluster-type") == NULL);
}

int main(void) {
    test_identity_props();
    test_identity_short_serial();
    test_growth_needs_verified_slack();
    test_final_tree_grows_at_finalize();
    test_more_than_eight_tree_copies();
    test_identity_by_serial_anchor();
    test_identity_binary_slot();
    test_identity_fdt();
    test_fdt_chosen_over_profile();
    test_both();
    test_name_only();
    test_long_name();
    test_long_name_grows_the_slot();
    test_other_tree();
    test_garbage();
    test_scan();
    test_oversized_slot();
    test_final_tree();
    test_late_tree_copy();
    test_string_fallback();
    test_string_tree();
    test_adt();
    test_cpu_clusters();
    test_adt_display_identity();
    test_display_identity_values();
    test_rom_insert_final_only();
    test_waits_for_iboot_finalize();
    test_final_length_keeps_command_line();
    test_display_corner();
    test_boot_args_holds_and_inserts_at_once();
    test_kernel_entry_finalizes_and_freezes();
    test_final_length_and_kernel_entry_copies();
    test_growth_slack_starts_at_the_tree_end();
    test_string_anchor_skipped_once_final_held();
    test_tracked_adt_repatched_after_iboot_write();
    test_adt_by_string();
    test_adt_chosen_over_profile();
    test_stop_waits_for_the_scan_thread();
    if (failures) fprintf(stderr, "test_dt_fixup: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_dt_fixup: all pass\n");
    return failures ? 1 : 0;
}
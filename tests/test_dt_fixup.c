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
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 2);
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    CHECK(get32(blob + len_off) == 24);                    /* the property keeps its length */
    for (uint32_t i = 14; i < 24; i++) CHECK(blob[len_off + 8 + i] == 0); /* NUL-padded */
    CHECK(!memmem(blob, get32(blob + 4), "Apple Virtual Machine 1", 24));
    CHECK(!memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
    CHECK(memmem(blob, get32(blob + 4), "iPhone18,1", 10));
    CHECK(memmem(blob, get32(blob + 4), "Apple M1 (Virtual)", 17)); /* the chip is the cfg region's business */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* a second pass changes nothing */
}

static void test_name_only(void) {
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
}

static void test_too_long(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "A name far too long for the slot", NULL) == 0); /* nothing fits: nothing to do */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);
    CHECK(memcmp(blob + len_off + 8, "Apple Virtual Machine 1", 24) == 0);
}

static void test_other_tree(void) {
    b_vmapple("Some Other Machine", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1); /* the model is stock; the name is not ours to touch */
    CHECK(memmem(blob, get32(blob + 4), "Some Other Machine", 19));
}

static void test_garbage(void) {
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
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
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    hv_dt_fixup_poll(); /* the first pass scans at once */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_poll(); /* throttled: a no-op, and safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 0);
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
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL) == 1);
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
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
    CHECK(hv_dt_fixup_tree(0x8000, total) == 1); /* boot_args named it */
    CHECK(hv_dt_fixup_tree(0, 0) == 1);          /* already held */
    hv_dt_fixup_poll();                          /* patches the final tree at once, no throttle */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_stop();
    hv_dt_fixup_poll();                          /* inactive: safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x9000, 100) == 0);   /* no tree at that address */
    free(ram);
}

static void test_string_fallback(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + 0x50000, "Apple Virtual Machine 1\0", 24); /* the string, but no tree magic anywhere */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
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
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1") == 1);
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
    a_prop("compatible", "VirtualMac2,1\0AppleVirtualPlatformARM\0", 38); /* must NOT change */
    a_u32(1); /* product child: one property */
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

static void test_adt(void) {
    build_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", "iPhone19,7") == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1); /* parses as an ADT, patches at once */
    CHECK(memmem(adt, apos, "iPhone19,7", 10));            /* model rewritten */
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17));     /* product-name rewritten */
    CHECK(!memmem(adt, apos, "Apple Virtual Machine 1", 23));
    CHECK(memmem(adt, apos, "VirtualMac2,1", 13));         /* compatible keeps it: driver matching safe */
    CHECK(memmem(adt, apos, "AppleVirtualPlatformARM", 23));
    int again = 0;
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                 /* already held */
    (void)again;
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
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(4); /* root: four properties */
    a_u32(1); /* one child */
    a_prop("serial-number", "C02XXXXXXXXX\0", 13);
    a_prop("mlb-serial-number", "C0212345678901234\0", 18);
    a_prop("model-number", "Z0000000000\0", 12);
    a_prop_bytes("system-id", stale, 16);
    a_u32(1);
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

static void test_identity_props(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x1234, mac, NULL);
    build_identity_adt();
    hv_dt_fixup_set_identity(&id);                                 /* before start: start takes it */
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1); /* the identity alone is a reason to scan */
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                         /* took the tree */
    CHECK(memmem(adt, apos, id.serial, strlen(id.serial)));
    CHECK(memmem(adt, apos, id.mlb, 17));
    CHECK(memmem(adt, apos, id.model_number, 11)); /* the model number, where the tree had a slot */
    CHECK(memmem(adt, apos, id.uuid, 16));
    CHECK(!memmem(adt, apos, "C02XXXXXXXXX", 12));
    CHECK(!memmem(adt, apos, "C0212345678901234", 17));
    CHECK(!memmem(adt, apos, "Z0000000000", 11));
    CHECK(hv_dt_fixup_tree(0, apos) == 1);               /* held, and still this machine's */
    CHECK(memmem(adt, apos, id.serial, strlen(id.serial)));
    /* One shot: the next machine does not inherit this one's identity. */
    build_identity_adt();
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17)); /* the name still goes in */
    CHECK(memmem(adt, apos, "C02XXXXXXXXX", 12));     /* the stock serial stays */
    CHECK(memmem(adt, apos, "Z0000000000", 11));      /* and the stock model number */
    CHECK(!memmem(adt, apos, id.serial, strlen(id.serial)));
}

/* iBoot's serial-number as one machine's tree carried it: eight characters and then bytes the
   firmware never set, in a slot with room for a real serial -- what a guest printed as
   "C02D5T2M" followed by symbols. It is replaced; a slot too short for the value cannot take it
   and keeps its bytes. */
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
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(adt[len_off - 4] == 64);                       /* the slot keeps its size (little-endian ADT) */
    CHECK(memcmp(adt + len_off, id.serial, strlen(id.serial)) == 0); /* the whole serial, not eight characters */
    for (uint32_t i = 13; i < 64; i++) CHECK(adt[len_off + i] == 0); /* and nothing after it */
    CHECK(!memmem(adt, apos, "C02D5T2M", 8));
    /* A slot that cannot hold twelve characters is left as it was. */
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(1);
    a_u32(0);
    a_prop_bytes("serial-number", stub, 8);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(memcmp(adt + 44, stub, 8) == 0);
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
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, NULL, NULL) == 1);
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
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_prop("serial-number", "C02XXXXXXXXX");          /* thirteen-byte slot */
    b_prop("mlb-serial-number", "C0212345678901234"); /* eighteen */
    b_prop("model-number", "Z0000000000");            /* twelve */
    b_prop_bytes("system-id", stale, 16);
    b_begin("product");
    b_prop("product-name", product_name);
    b_end();
    b_end();
    b_finish();
}

static void test_identity_fdt(void) {
    static const uint8_t mac[6] = {0x02, 0x48, 0x56, 0x4d, 0x00, 0x01};
    HvPlatformId id;
    hv_platform_from_ecid(&id, 0x777, mac, NULL);
    b_vmapple_identity("Apple Virtual Machine 1");
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 4); /* serial, board serial, model number, system-id */
    CHECK(memmem(blob, get32(blob + 4), id.serial, strlen(id.serial)));
    CHECK(memmem(blob, get32(blob + 4), id.mlb, 17));
    CHECK(memmem(blob, get32(blob + 4), id.model_number, 11));
    CHECK(memmem(blob, get32(blob + 4), id.uuid, 16));
    CHECK(!memmem(blob, get32(blob + 4), "C02XXXXXXXXX", 12));
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* held */
}

/* SEP node injection (Rocket9876/Henge): a synthetic boot_args names an ADT with an /arm-io node; with
   HV_SEP=1 the rebuild adds /arm-io/sep and updates the boot_args tree length, without HV_SEP it does not. */
static void s_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void s_setenv(const char *name, const char *val) {
#ifdef _WIN32
    if (!val) _putenv(name);
    else { char buf[64]; snprintf(buf, sizeof buf, "%s=%s", name, val); _putenv(buf); }
#else
    if (!val) unsetenv(name);
    else setenv(name, val, 1);
#endif
}
/* Builds a minimal ADT (root -> chosen, arm-io -> console) at ram+tree_off, a synthetic
   boot_args at ram+ba_off naming it, and returns the tree's length. sepfw is the value of
   /chosen's sepfw-load-at-boot, or -1 to leave that property out: the firmware's own word on
   whether this board has a SEP. */
static uint64_t build_sep_test_env(uint8_t *ram, uint64_t size, uint64_t tree_off, uint64_t ba_off,
                                   int sepfw) {
    uint8_t *t = ram + tree_off;
    uint32_t o = 0;
    #define SPROP(dst, off, nm, val, vl) do { \
        memset((dst) + (off), 0, 32); memcpy((dst) + (off), nm, strlen(nm)); \
        (off) += 32; \
        uint32_t _s = (vl); memcpy((dst) + (off), &_s, 4); (off) += 4; \
        memcpy((dst) + (off), val, (vl)); (off) += ((vl) + 3) & ~3u; \
    } while (0)
    uint32_t one = 1, two = 2, zero = 0;
    memcpy(t, &one, 4); memcpy(t + 4, &two, 4); o = 8;
    SPROP(t, o, "name", "root\0", 5);
    uint32_t cnprop = sepfw < 0 ? 1 : 2;
    memcpy(t + o, &cnprop, 4); memcpy(t + o + 4, &zero, 4); o += 8;
    SPROP(t, o, "name", "chosen\0", 7);
    if (sepfw >= 0) {
        uint32_t v = (uint32_t)sepfw;
        SPROP(t, o, "sepfw-load-at-boot", &v, 4);
    }
    memcpy(t + o, &one, 4); memcpy(t + o + 4, &one, 4); o += 8;
    SPROP(t, o, "name", "arm-io\0", 7);
    memcpy(t + o, &one, 4); memcpy(t + o + 4, &zero, 4); o += 8;
    SPROP(t, o, "name", "console\0", 8);
    uint64_t len = o;
    uint8_t *ba = ram + ba_off;
    ba[0] = 2; ba[1] = 0;
    ba[2] = 1; ba[3] = 0;
    s_le64(ba + 8, 0xfffffe0000000000ull);
    s_le64(ba + 16, 0);
    s_le64(ba + 24, 0x1000);
    s_le64(ba + 96, 0xfffffe0000008000ull);
    s_le64(ba + 104, len);
    #undef SPROP
    (void)size;
    return len;
}

static void test_sep_injection(void) {
    uint64_t size = 2 << 20;
    uint64_t tree_off = 0x8000, ba_off = 0x4000;

    /* Without HV_SEP: no injection. */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    uint64_t len = build_sep_test_env(ram, size, tree_off, ba_off, 1);
    s_setenv("HV_SEP", NULL);
    /* Unlike the fork, start() is active only when it has something to do; a name stands in for the
       identity rewrite that would normally keep the scan running, so this still exercises "HV_SEP off". */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
    hv_dt_fixup_poll();
    hv_dt_fixup_poll();
    CHECK(!memmem(ram, size, "iop-sep,vpiop", 14));
    uint64_t slot = 0;
    for (int i = 0; i < 8; i++) slot |= (uint64_t)ram[ba_off + 104 + i] << (8 * i);
    CHECK(slot == len); /* untouched */
    hv_dt_fixup_stop();
    free(ram);

    /* With HV_SEP=1: injection happens, boot_args length is updated. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    len = build_sep_test_env(ram, size, tree_off, ba_off, 1);
    s_setenv("HV_SEP", "1");
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    hv_dt_fixup_poll(); /* patch_final: injection via rebuild */
    CHECK(memmem(ram + tree_off, size - tree_off, "iop-sep,vpiop", 14));
    CHECK(memmem(ram + tree_off, size - tree_off, "iop-nub,sep", 11));
    CHECK(memmem(ram + tree_off, size - tree_off, "console", 7)); /* the old child survives */
    slot = 0;
    for (int i = 0; i < 8; i++) slot |= (uint64_t)ram[ba_off + 104 + i] << (8 * i);
    CHECK(slot > len); /* boot_args now names the bigger tree */
    CHECK(slot < 4096);
    CHECK(memmem(ram + tree_off, slot, "iop-sep,vpiop", 14)); /* new tree fits the new length */
    /* The node a real Mac carries, not just a wrapper: the driver's device_type and role,
       the GIC as interrupt-parent, and the nub's tz image sizes. */
    CHECK(memmem(ram + tree_off, slot, "device_type", 12));
    CHECK(memmem(ram + tree_off, slot, "interrupt-parent", 17));
    /* The property is "interrupts": the driver looks it up by that name, so a node whose name was
       truncated to "interrupt" has no interrupt at all. */
    CHECK(memmem(ram + tree_off, slot, "interrupts\0", 11));
    CHECK(!memmem(ram + tree_off, slot, "interrupt\0", 10));
    /* The node is written where the firmware names its siblings: every /arm-io child sits 0x10000000
       below the address the machine serves it at, so the SEP is 0x20250000, not 0x30250000. */
    const uint8_t sep_reg[8] = {0x00, 0x00, 0x25, 0x20, 0, 0, 0, 0};
    CHECK(memmem(ram + tree_off, slot, sep_reg, 8));
    /* And its cells are INTIDs, as the siblings' are: 0x34, clear of the avp-rtc's 0x33, and the
       only line the mailbox uses. Two cells, {INTID, flags}, and flags 1 is edge, as `aes` has. */
    const uint8_t sep_irqs[8] = {0x34, 0, 0, 0, 1, 0, 0, 0};
    CHECK(memmem(ram + tree_off, slot, sep_irqs, 8));
    CHECK(memmem(ram + tree_off, slot, "tz0-size", 9));
    CHECK(memmem(ram + tree_off, slot, "tz1-size-set", 12));
    hv_dt_fixup_poll(); /* a second pass: sep exists now, no further injection */
    CHECK(memmem(ram + tree_off, size - tree_off, "iop-sep,vpiop", 14));
    hv_dt_fixup_stop();
    free(ram);

    /* The firmware's word decides: sepfw-load-at-boot = 0 means this board has no enclave, so the
       tree stays exactly as iBoot built it and boot_args keeps its length. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    len = build_sep_test_env(ram, size, tree_off, ba_off, 0);
    s_setenv("HV_SEP", "1");
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    hv_dt_fixup_poll();
    CHECK(!memmem(ram + tree_off, size - tree_off, "iop-sep,vpiop", 14));
    slot = 0;
    for (int i = 0; i < 8; i++) slot |= (uint64_t)ram[ba_off + 104 + i] << (8 * i);
    CHECK(slot == len);
    hv_dt_fixup_stop();
    free(ram);

    /* And no declaration at all is the same answer: no enclave, no node. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    len = build_sep_test_env(ram, size, tree_off, ba_off, -1);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    hv_dt_fixup_poll();
    CHECK(!memmem(ram + tree_off, size - tree_off, "iop-sep,vpiop", 14));
    slot = 0;
    for (int i = 0; i < 8; i++) slot |= (uint64_t)ram[ba_off + 104 + i] << (8 * i);
    CHECK(slot == len);
    hv_dt_fixup_stop();
    s_setenv("HV_SEP", NULL);
    free(ram);
}

/* A guest restart tears the machine down while the scan thread may still be reading RAM: stop() has to
   wait for it. The free below is what the restart SIGSEGV was made of, and a second machine has to be
   able to start on a fresh buffer afterwards. */
static void test_stop_waits_for_the_scan_thread(void) {
    uint64_t size = 8 << 20;
    s_setenv("HV_SEP", NULL);
    for (int round = 0; round < 2; round++) {
        uint8_t *ram = calloc(1, size);
        CHECK(ram != NULL);
        if (!ram) return;
        CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL) == 1);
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
    uint32_t zero = 0;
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
    a_u32(2);
    a_u32(0);
    a_prop("name", "chosen\0", 7);
    a_prop_bytes("sepfw-load-at-boot", (const uint8_t *)&zero, 4);
    a_u32(2);
    a_u32(0);
    a_prop("name", "arm-io\0", 7);
    a_prop("compatible", "arm-io,vmapple1\0", 18);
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
    s_setenv("HV_SEP", NULL);
    hv_dt_fixup_set_identity(&id);
    CHECK(hv_dt_fixup_start(ram, size, 0, "Mac mini", "Macmini9,1") == 1);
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

int main(void) {
    test_identity_props();
    test_identity_short_serial();
    test_identity_binary_slot();
    test_identity_fdt();
    test_both();
    test_name_only();
    test_too_long();
    test_other_tree();
    test_garbage();
    test_scan();
    test_oversized_slot();
    test_final_tree();
    test_string_fallback();
    test_string_tree();
    test_adt();
    test_adt_by_string();
    test_sep_injection();
    test_stop_waits_for_the_scan_thread();
    if (failures) fprintf(stderr, "test_dt_fixup: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_dt_fixup: all pass\n");
    return failures ? 1 : 0;
}
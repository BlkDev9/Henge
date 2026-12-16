/* host/diskgrow.c: hv_aux_clear_boot_failure clears the failed-boot record from a Mac's NVRAM, the
   "3VVN" variable store in auxiliary.bin (iokit/Kernel/IONVRAMV3Handler.cpp) after its 16 KB header.
   The store's bank headers, records and CRCs are laid out here as the kernel lays them out. */
#include "hvsparse.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

#define AUX_HEAD 16384u
#define BANK 0x10000u
#define STORE_HEAD 24u
#define RECORD_HEAD 36u
#define ACTIVE 0x7Fu
#define DELETED 0xFDu
#define DELETING 0x7Cu
#define CHRP_BANK 0x4000u
#define CHRP_HEAD 32u
#define CHRP_PART 16u
#define CHRP_COMMON 0x2000u

enum { OFF_OLD, OFF_FAILURE, OFF_ARGS, OFF_VOLUME, OFF_DONGLE, OFF_UPPER, OFF_COUNT };

static uint8_t image[AUX_HEAD + 2 * BANK];
static uint32_t offsets[2][OFF_COUNT];

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint32_t crc(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}

/* A bank's store header: "3VVN", size, generation, state, flags, version 1, reserved, and the system
   and common regions' sizes (the common region holds the header: common_size - 24 is its room). */
static void bank_header(uint32_t base, uint32_t generation) {
    uint8_t *h = image + base;
    memcpy(h, "3VVN", 4);
    put32(h + 4, BANK);
    put32(h + 8, generation);
    h[14] = 1;
    put32(h + 16, 0x4000);
    put32(h + 20, BANK - 0x4000);
}

/* One record at base + at: header (start id 0x55AA, state, sizes, GUID, CRC over the data), name (its
   NUL included) and data. Returns the offset after it. */
static uint32_t add(uint32_t base, uint32_t at, const char *name, const char *value, uint8_t state) {
    uint8_t *r = image + base + at;
    uint32_t nn = (uint32_t)strlen(name) + 1, dn = (uint32_t)strlen(value);
    put16(r, 0x55AA);
    r[2] = state;
    put32(r + 8, nn);
    put32(r + 12, dn);
    for (int i = 0; i < 16; i++) r[16 + i] = (uint8_t)(0x10 + i);
    memcpy(r + RECORD_HEAD, name, nn);
    memcpy(r + RECORD_HEAD + nn, value, dn);
    put32(r + 32, crc(r + RECORD_HEAD + nn, dn));
    return at + RECORD_HEAD + nn + dn;
}

/* A Mac's auxiliary storage with `banks` banks of the store, each with the same variables; with
   `failure`, boot-failure and Boot-Failure-Count are in use (0x7F), below an older boot-failure
   already deleted (0xFD). */
static void build(int banks, int failure) {
    memset(image, 0x11, AUX_HEAD); /* Virtualization.framework's header, not the store */
    memset(image + AUX_HEAD, 0, sizeof image - AUX_HEAD);
    for (int k = 0; k < banks; k++) {
        uint32_t base = AUX_HEAD + (uint32_t)k * BANK, at = STORE_HEAD;
        bank_header(base, (uint32_t)(k + 1));
        offsets[k][OFF_OLD] = at;
        at = add(base, at, "boot-failure", "1", DELETED);
        offsets[k][OFF_FAILURE] = at;
        if (failure) at = add(base, at, "boot-failure", "2", ACTIVE);
        offsets[k][OFF_ARGS] = at;
        at = add(base, at, "boot-args", "-v", ACTIVE);
        offsets[k][OFF_VOLUME] = at;
        at = add(base, at, "boot-volume", "disk1s5", ACTIVE);
        offsets[k][OFF_DONGLE] = at;
        at = add(base, at, "bluetoothExternalDongleFailed", "0", ACTIVE);
        offsets[k][OFF_UPPER] = at;
        if (failure) at = add(base, at, "Boot-Failure-Count", "2", ACTIVE);
    }
}

/* A CHRP header: signature, its checksum, the length in 16-byte blocks, and 12 bytes of name
   (zero padded, as the kernel compares it). */
static void chrp_header(uint8_t *h, uint8_t sig, const char *name, uint32_t size) {
    uint8_t full[12] = {0};
    uint32_t sum;
    memcpy(full, name, strlen(name));
    h[0] = sig;
    put16(h + 2, (uint16_t)(size / 16));
    memcpy(h + 4, full, 12);
    sum = h[0];
    for (int i = 2; i < 16; i++) sum += h[i];
    while (sum > 0xFF) sum = (sum & 0xFF) + (sum >> 8);
    h[1] = (uint8_t)sum;
}

static uint32_t adler(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    while (n--) { a = (a + *p++) % 65521u; b = (b + a) % 65521u; }
    return (b << 16) | a;
}

/* One CHRP entry: name=value and the NUL that ends it. Returns the offset after it. */
static uint32_t chrp_add(uint8_t *data, uint32_t at, const char *name, const char *value) {
    uint32_t nn = (uint32_t)strlen(name), vn = (uint32_t)strlen(value);
    memcpy(data + at, name, nn);
    data[at + nn] = '=';
    memcpy(data + at + nn + 1, value, vn);
    data[at + nn + 1 + vn] = 0;
    return at + nn + 1 + vn + 1;
}

/* A Mac's auxiliary storage with CHRP NVRAM banks (16 KB each, "2nvram" or v1's "nvram"): a common
   partition holding boot-failure (when `failure`), boot-args, the boot volume and
   bluetoothExternalDongleFailed, and a system partition holding Boot-Failure-Count and
   boot-failure-reason (when `failure`), a data value with 0xFF in it, and krn.some. */
static void chrp_build(int banks, int failure, int v2) {
    memset(image, 0x11, AUX_HEAD); /* Virtualization.framework's header, not the store */
    memset(image + AUX_HEAD, 0, sizeof image - AUX_HEAD);
    for (int k = 0; k < banks; k++) {
        uint32_t base = AUX_HEAD + (uint32_t)k * CHRP_BANK, at;
        uint8_t *bank = image + base, *common, *system;
        chrp_header(bank, 0x5A, v2 ? "2nvram" : "nvram", CHRP_HEAD);
        chrp_header(bank + CHRP_HEAD, 0x70, v2 ? "2common" : "common", CHRP_COMMON - CHRP_HEAD);
        chrp_header(bank + CHRP_COMMON, 0x70, v2 ? "2system" : "system", CHRP_BANK - CHRP_COMMON);
        common = bank + CHRP_HEAD + CHRP_PART;
        system = bank + CHRP_COMMON + CHRP_PART;
        at = 0;
        if (failure) at = chrp_add(common, at, "boot-failure", "2");
        at = chrp_add(common, at, "boot-args", "-v");
        at = chrp_add(common, at, "boot-volume", "disk1s5");
        at = chrp_add(common, at, "bluetoothExternalDongleFailed", "0");
        at = 0;
        if (failure) at = chrp_add(system, at, "Boot-Failure-Count", "3");
        if (failure) at = chrp_add(system, at, "boot-failure-reason", "install");
        at = chrp_add(system, at, "test-data", "\xff\x7f");
        at = chrp_add(system, at, "krn.some", "x");
        put32(bank + 20, (uint32_t)(k + 1));
        put32(bank + 16, adler(bank + 20, CHRP_BANK - 20));
    }
}

static int chrp_has(const uint8_t *data, uint32_t room, const char *name) {
    uint32_t at = 0, n = (uint32_t)strlen(name);
    while (at < room && data[at]) {
        uint32_t eq = at, end;
        while (eq < room && data[eq] != '=') eq++;
        if (eq >= room) break;
        end = eq + 1;
        while (end < room && data[end]) end++;
        if (end >= room) break;
        if (eq - at == n && !memcmp(data + at, name, n)) return 1;
        at = end + 1;
    }
    return 0;
}

static int chrp_tail_zero(const uint8_t *data, uint32_t room) {
    uint32_t at = 0;
    while (at < room && data[at]) {
        uint32_t eq = at, end;
        while (eq < room && data[eq] != '=') eq++;
        if (eq >= room) break;
        end = eq + 1;
        while (end < room && data[end]) end++;
        if (end >= room) break;
        at = end + 1;
    }
    for (; at < room; at++) if (data[at]) return 0;
    return 1;
}

static void write_image(const char *path, const uint8_t *bytes, size_t n) {
    int fd = open(path, O_WRONLY | O_TRUNC);
    if (fd < 0 || write(fd, bytes, n) != (ssize_t)n) { perror("write"); exit(2); }
    close(fd);
}

static size_t read_image(const char *path, uint8_t *bytes, size_t n) {
    int fd = open(path, O_RDONLY);
    ssize_t got;
    if (fd < 0) { perror("open"); exit(2); }
    got = read(fd, bytes, n);
    close(fd);
    return got < 0 ? 0 : (size_t)got;
}

/* Both banks of the store carry the records, the newer generation too: both are cleared. Only an active
   record whose name holds both "boot" and "fail" (in any case) is marked deleted; a deleted copy, a
   variable with only one of the words (bluetoothExternalDongleFailed) and everything else stay. */
static void test_clears_both_banks(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    build(2, 1);
    write_image(path, image, sizeof image);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == 0);
    CHECK(read_image(path, back, sizeof back) == sizeof image);
    size_t differ = 0;
    for (size_t i = 0; i < sizeof image; i++) {
        if (back[i] == image[i]) continue;
        differ++;
        CHECK(back[i] == DELETING && image[i] == ACTIVE);
    }
    CHECK(differ == 4); /* boot-failure and Boot-Failure-Count in each of the two banks */
    for (int k = 0; k < 2; k++) {
        uint32_t base = AUX_HEAD + (uint32_t)k * BANK;
        CHECK(back[base + offsets[k][OFF_OLD] + 2] == DELETED);
        CHECK(back[base + offsets[k][OFF_FAILURE] + 2] == DELETING);
        CHECK(back[base + offsets[k][OFF_ARGS] + 2] == ACTIVE);
        CHECK(back[base + offsets[k][OFF_VOLUME] + 2] == ACTIVE);
        CHECK(back[base + offsets[k][OFF_DONGLE] + 2] == ACTIVE);
        CHECK(back[base + offsets[k][OFF_UPPER] + 2] == DELETING);
        CHECK(memcmp(back + base, image + base, STORE_HEAD) == 0); /* the store's header stays */
    }
    CHECK(memcmp(back, image, AUX_HEAD) == 0); /* Virtualization.framework's header stays */
}

static void test_no_failed_boot_record(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    build(2, 0);
    write_image(path, image, sizeof image);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == -1);
    CHECK(strstr(err, "No failed-boot record") != NULL);
    CHECK(read_image(path, back, sizeof back) == sizeof image);
    CHECK(memcmp(back, image, sizeof image) == 0); /* an already deleted copy is left as it is */
}

static void test_no_store(const char *path) {
    static uint8_t aux[AUX_HEAD + BANK];
    char err[256] = "";
    memset(aux, 0x5A, AUX_HEAD);
    memset(aux + AUX_HEAD, 0, BANK); /* as henge_make_aux leaves it: zeroed after the 16 KB header */
    write_image(path, aux, sizeof aux);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == -1);
    CHECK(strstr(err, "3VVN") != NULL);
    write_image(path, aux, 1024); /* a file too short even for the 16 KB header */
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == -1);
    CHECK(strstr(err, "3VVN") != NULL);
}

static void test_store_later_in_the_file(const char *path) {
    enum { SHIFT = 4096 };
    char err[256] = "";
    uint8_t back[sizeof image];
    build(1, 1);
    memmove(image + AUX_HEAD + SHIFT, image + AUX_HEAD, BANK);
    memset(image + AUX_HEAD, 0x33, SHIFT);
    write_image(path, image, AUX_HEAD + SHIFT + BANK);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == 0);
    memset(back, 0, sizeof back);
    CHECK(read_image(path, back, sizeof back) == AUX_HEAD + SHIFT + BANK);
    CHECK(back[AUX_HEAD + SHIFT + offsets[0][OFF_FAILURE] + 2] == DELETING);
    CHECK(back[AUX_HEAD + SHIFT + offsets[0][OFF_UPPER] + 2] == DELETING);
    CHECK(back[AUX_HEAD + SHIFT + offsets[0][OFF_ARGS] + 2] == ACTIVE);
}

static void test_erased_second_bank(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    build(1, 1);
    memset(image + AUX_HEAD + BANK, 0xFF, BANK); /* the other bank, erased */
    write_image(path, image, sizeof image);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == 0);
    CHECK(read_image(path, back, sizeof back) == sizeof image);
    CHECK(back[AUX_HEAD + offsets[0][OFF_FAILURE] + 2] == DELETING);
    int erased = 1;
    for (size_t i = AUX_HEAD + BANK; i < sizeof image; i++) erased &= back[i] == 0xFF;
    CHECK(erased);
}

static void test_bad_record_stops(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    build(1, 1);
    put32(image + AUX_HEAD + STORE_HEAD + 8, 0x7FFFFFFFu); /* the first record's name cannot fit the bank */
    write_image(path, image, AUX_HEAD + BANK);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == -1);
    CHECK(strstr(err, "No failed-boot record") != NULL);
    CHECK(read_image(path, back, AUX_HEAD + BANK) == AUX_HEAD + BANK);
    CHECK(memcmp(back, image, AUX_HEAD + BANK) == 0);
}

/* Two CHRP banks, the newer generation too: both are compacted. boot-failure and
   boot-failure-reason (and Boot-Failure-Count) are removed; boot-args, the boot volume,
   bluetoothExternalDongleFailed, the data value with 0xFF and krn.some stay, packed with the
   rest of each partition zeroed, and adler32 is recounted. The banks' generation, the
   partitions' headers and Virtualization.framework's header stay. */
static void test_chrp_clears_both_banks(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    chrp_build(2, 1, 1);
    write_image(path, image, AUX_HEAD + 2 * CHRP_BANK);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == 0);
    memset(back, 0, sizeof back);
    CHECK(read_image(path, back, sizeof back) == AUX_HEAD + 2 * CHRP_BANK);
    CHECK(memcmp(back, image, AUX_HEAD) == 0); /* Virtualization.framework's header stays */
    for (int k = 0; k < 2; k++) {
        uint32_t base = AUX_HEAD + (uint32_t)k * CHRP_BANK;
        const uint8_t *bank = back + base;
        CHECK(memcmp(bank, image + base, 16) == 0); /* the bank's CHRP header stays */
        CHECK(memcmp(bank + 20, image + base + 20, 12) == 0); /* its generation and padding too */
        CHECK(get32(bank + 16) == adler(bank + 20, CHRP_BANK - 20)); /* adler32 recounted */
        CHECK(get32(bank + 20) == (uint32_t)(k + 1));
        CHECK(memcmp(bank + CHRP_HEAD, image + base + CHRP_HEAD, 16) == 0); /* both partitions' headers stay */
        CHECK(memcmp(bank + CHRP_COMMON, image + base + CHRP_COMMON, 16) == 0);
        CHECK(chrp_has(bank + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART, "boot-args"));
        CHECK(chrp_has(bank + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART, "boot-volume"));
        CHECK(chrp_has(bank + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART, "bluetoothExternalDongleFailed"));
        CHECK(!chrp_has(bank + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART, "boot-failure"));
        CHECK(chrp_tail_zero(bank + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART));
        CHECK(!chrp_has(bank + CHRP_COMMON + CHRP_PART, CHRP_BANK - CHRP_COMMON - CHRP_PART, "Boot-Failure-Count"));
        CHECK(!chrp_has(bank + CHRP_COMMON + CHRP_PART, CHRP_BANK - CHRP_COMMON - CHRP_PART, "boot-failure-reason"));
        CHECK(chrp_has(bank + CHRP_COMMON + CHRP_PART, CHRP_BANK - CHRP_COMMON - CHRP_PART, "test-data"));
        CHECK(chrp_has(bank + CHRP_COMMON + CHRP_PART, CHRP_BANK - CHRP_COMMON - CHRP_PART, "krn.some"));
        CHECK(chrp_tail_zero(bank + CHRP_COMMON + CHRP_PART, CHRP_BANK - CHRP_COMMON - CHRP_PART));
    }
}

static void test_chrp_no_record(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    chrp_build(2, 0, 1);
    write_image(path, image, AUX_HEAD + 2 * CHRP_BANK);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == -1);
    CHECK(strstr(err, "No failed-boot record") != NULL);
    memset(back, 0, sizeof back);
    CHECK(read_image(path, back, sizeof back) == AUX_HEAD + 2 * CHRP_BANK);
    CHECK(memcmp(back, image, AUX_HEAD + 2 * CHRP_BANK) == 0);
}

static void test_chrp_v1(const char *path) {
    char err[256] = "";
    uint8_t back[sizeof image];
    chrp_build(1, 1, 0);
    write_image(path, image, AUX_HEAD + CHRP_BANK);
    CHECK(hv_aux_clear_boot_failure(path, err, sizeof err) == 0);
    memset(back, 0, sizeof back);
    CHECK(read_image(path, back, sizeof back) == AUX_HEAD + CHRP_BANK);
    CHECK(!chrp_has(back + AUX_HEAD + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART, "boot-failure"));
    CHECK(chrp_has(back + AUX_HEAD + CHRP_HEAD + CHRP_PART, CHRP_COMMON - CHRP_HEAD - CHRP_PART, "boot-args"));
    CHECK(get32(back + AUX_HEAD + 16) == adler(back + AUX_HEAD + 20, CHRP_BANK - 20));
}

int main(void) {
    /* Where TMPDIR says: a sandboxed build machine has no writable /tmp. */
    const char *root = getenv("TMPDIR");
    char path[280];
    if (!root || !*root) root = "/tmp";
    snprintf(path, sizeof path, "%s%shenge-aux-XXXXXX", root, root[strlen(root)-1] == '/' ? "" : "/");
    int fd = mkstemp(path);
    if (fd < 0) { perror("mkstemp"); return 2; }
    close(fd);
    test_clears_both_banks(path);
    test_no_failed_boot_record(path);
    test_no_store(path);
    test_store_later_in_the_file(path);
    test_erased_second_bank(path);
    test_bad_record_stops(path);
    test_chrp_clears_both_banks(path);
    test_chrp_no_record(path);
    test_chrp_v1(path);
    unlink(path);
    if (failures) fprintf(stderr, "test_aux_nvram: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_aux_nvram: all pass\n");
    return failures ? 1 : 0;
}

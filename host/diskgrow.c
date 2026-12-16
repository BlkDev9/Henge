/* hv_disk_grow (hvsparse.h): a bigger disk for a Mac that is already installed. */
#include "hvsparse.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SECTOR 512u
#define ENTRIES 128u
#define ESIZE 128u
#define TABLE (ENTRIES * ESIZE)
#define STEP (8u << 20)

/* As they lie on disk. */
static const uint8_t APFS[16] = {0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};
static const uint8_t RECOVERY[16] = {0x72, 0x76, 0x63, 0x52, 0x00, 0x79, 0xAA, 0x11, 0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC};

static uint32_t crc(const uint8_t *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    while (n--) {
        c ^= *p++;
        for (int k = 0; k < 8; k++) c = c >> 1 ^ (0xEDB88320u & -(c & 1));
    }
    return ~c;
}
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }

int hv_disk_grow(const char *path, uint64_t new_size, char *err, unsigned long errlen) {
#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); goto done; } while (0)
    int fd = open(path, O_RDWR), rc = -1, grew = 0;
    struct stat st;
    uint8_t h[SECTOR], *table = malloc(TABLE), *buf = malloc(STEP);
    uint64_t old = 0;
    if (fd < 0 || fstat(fd, &st) != 0 || !table || !buf) FAIL("The disk could not be opened.");
    old = (uint64_t)st.st_size;
    if (new_size % (1u << 20) || new_size <= old) FAIL("The new size must be bigger than the disk.");
    if (pread(fd, h, SECTOR, SECTOR) != SECTOR || memcmp(h, "EFI PART", 8)) FAIL("The disk has no GUID partition table.");
    uint32_t hlen = get32(h + 12), want = get32(h + 16);
    if (hlen < 92 || hlen > SECTOR) FAIL("The partition table's header is not understood.");
    put32(h + 16, 0);
    if (crc(h, hlen) != want) FAIL("The partition table's header is damaged.");
    if (get64(h + 72) != 2 || get32(h + 80) != ENTRIES || get32(h + 84) != ESIZE) FAIL("The partition table is not laid out as macOS's.");
    if (pread(fd, table, TABLE, 2 * SECTOR) != (ssize_t)TABLE || crc(table, TABLE) != get32(h + 88)) FAIL("The partition table is damaged.");
    uint8_t *main_p = NULL, *rec = NULL;
    uint64_t top = 0;
    for (unsigned i = 0; i < ENTRIES; i++) {
        uint8_t *e = table + i * ESIZE;
        static const uint8_t none[16];
        if (!memcmp(e, none, 16)) continue;
        uint64_t last = get64(e + 40);
        if (get64(e + 32) > last || (last + 1) * SECTOR > old) FAIL("A partition lies outside the disk.");
        if (last > top) top = last;
        if (!memcmp(e, APFS, 16)) {
            if (main_p) FAIL("There is more than one main partition.");
            main_p = e;
        }
        if (!memcmp(e, RECOVERY, 16)) {
            if (rec) FAIL("There is more than one Recovery partition.");
            rec = e;
        }
    }
    if (!main_p) FAIL("The main partition was not found.");
    uint64_t main_first = get64(main_p + 32), main_last = get64(main_p + 40);
    uint64_t sectors = new_size / SECTOR, usable = sectors - 34; /* the last one a partition may use */
    uint64_t new_last = usable & ~7ull; /* 4 KB aligned, exclusive */
    uint64_t rfirst = 0, rlen = 0, rnew = 0;
    if (rec) {
        rfirst = get64(rec + 32), rlen = get64(rec + 40) - rfirst + 1;
        if (get64(rec + 40) != top || rfirst < main_last) FAIL("Recovery is not the last partition.");
        rnew = (new_last - rlen) & ~7ull;
        if (rnew < rfirst + rlen) FAIL("The new size must be at least %llu GB bigger.", (unsigned long long)(rlen * SECTOR / 1000000000 + 2));
    } else if (main_last != top) FAIL("The main partition is not the last.");
    /* Nothing may lie between the main partition and Recovery. */
    for (unsigned i = 0; i < ENTRIES; i++) {
        uint8_t *e = table + i * ESIZE;
        if (e != main_p && e != rec && get64(e + 40) > main_first && get64(e + 32) < (rec ? rfirst : sectors) && get64(e + 40)) FAIL("Another partition follows the main one.");
    }
    if (ftruncate(fd, (off_t)new_size) != 0) FAIL("The disk could not be made bigger: %s", strerror(errno));
    grew = 1;
    /* Recovery's copy first (its old place stays whole until the table says otherwise); holes stay holes. */
    for (uint64_t at = 0; at < rlen * SECTOR;) {
        size_t n = rlen * SECTOR - at < STEP ? (size_t)(rlen * SECTOR - at) : STEP;
        if (pread(fd, buf, n, (off_t)(rfirst * SECTOR + at)) != (ssize_t)n) FAIL("Reading Recovery failed: %s", strerror(errno));
        size_t z = 0;
        while (z < n && !buf[z]) z++;
        if (z < n && pwrite(fd, buf, n, (off_t)(rnew * SECTOR + at)) != (ssize_t)n) FAIL("Writing Recovery failed: %s", strerror(errno));
        at += n;
    }
    if (fsync(fd) != 0) FAIL("Writing failed: %s", strerror(errno));
    if (rec) put64(rec + 32, rnew), put64(rec + 40, rnew + rlen - 1);
    /* The main partition's own entry stays: diskutil grows the partition and the container together, into the free
       space after it, and refuses a partition that was made bigger than its container beforehand. */
    uint32_t tcrc = crc(table, TABLE);
    uint8_t back[SECTOR];
    put64(h + 48, usable);
    put32(h + 88, tcrc);
    memcpy(back, h, SECTOR);
    put64(h + 24, 1), put64(h + 32, sectors - 1);
    put64(back + 24, sectors - 1), put64(back + 32, 1), put64(back + 72, sectors - 33);
    put32(h + 16, crc(h, hlen)), put32(back + 16, crc(back, hlen));
    /* The backup at the new end first, then the primary's entries and header, 16.5 KB together. */
    if (pwrite(fd, table, TABLE, (off_t)((sectors - 33) * SECTOR)) != (ssize_t)TABLE ||
        pwrite(fd, back, SECTOR, (off_t)((sectors - 1) * SECTOR)) != SECTOR || fsync(fd) != 0) FAIL("Writing the partition table failed: %s", strerror(errno));
    /* The protective MBR's size, when it has room to say it. */
    uint8_t mbr[SECTOR], head[2 * SECTOR + TABLE];
    if (pread(fd, mbr, SECTOR, 0) != SECTOR) FAIL("Reading failed: %s", strerror(errno));
    if (mbr[446 + 4] == 0xEE) put32(mbr + 446 + 12, sectors - 1 > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)(sectors - 1));
    memcpy(head, mbr, SECTOR), memcpy(head + SECTOR, h, SECTOR), memcpy(head + 2 * SECTOR, table, TABLE);
    if (pwrite(fd, head, sizeof head, 0) != (ssize_t)sizeof head || fsync(fd) != 0) {
        snprintf(err, errlen, "Writing the partition table failed: %s", strerror(errno));
        grew = 0; /* the new table may be half there: the backup at the new end is whole, so the file stays as it is */
        goto done;
    }
    rc = 0;
done:
    if (rc != 0 && grew) ftruncate(fd, (off_t)old);
    free(table), free(buf);
    if (fd >= 0) close(fd);
    return rc;
#undef FAIL
}

/* The NVRAM store in auxiliary storage. XNU reads either Apple's v3 variable store ("3VVN",
   iokit/Kernel/IONVRAMV3Handler.cpp) or Apple's CHRP NVRAM ("nvram" or "2nvram", the one Apple Silicon
   Macs use; iokit/Kernel/IONVRAMCHRPHandler.cpp).

   V3: a bank is a 24-byte store header -- "3VVN", its size, its generation, a state, flags, version
   1, a reserved byte, and the sizes of the system and common regions -- and then records: a 36-byte
   header (start id 0x55AA, state, a reserved byte, attributes, the name and data sizes, a GUID and
   the data's CRC), the name (its NUL included) and the data. A record in use has state 0x7F; marking
   one deleted sets 0x7C (VAR_ADDED & VAR_DELETED & VAR_IN_DELETED_TRANSITION), as the kernel does;
   0xFD is a deleted record, 0xFE one deleted in transition, 0xFB one whose CRC failed.

   CHRP: a bank is a 32-byte header -- a CHRP header (signature, checksum, length in 16-byte blocks,
   the name), then adler32 (of the bank from the generation field on), the generation and 8 bytes of
   padding -- then partitions, each a CHRP header (length in 16-byte blocks) named "common"/"system"
   ("2common"/"2system" in v2), whose entries are "name=data" ended by a NUL. Deleting one compacts
   the partition and zero-fills the rest, then adler32 is recounted. The generation stays as it is:
   the bank with the newer one is the one iBoot and the kernel read.

   The banks are written in turn (two of them), the first after the 16 KB header Virtualization.framework
   keeps for itself. */
#define AUX_HEAD 16384u
#define STORE_HEAD 24u
#define RECORD_HEAD 36u
#define RECORD_START 0x55AAu
#define RECORD_ACTIVE 0x7Fu
#define RECORD_DELETING 0x7Cu
#define V3_BANK_MIN 0x1000u
#define BANK_MAX 0x100000u
#define STORE_BANKS 8
#define SCAN_STEP (1u << 20)
#define WINDOW 32u /* the longest header a store starts with: v3's 24 bytes, CHRP's 32 */

static uint16_t get16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* The bank size a v3 store header gives, if it is one (valid_store_header and unserializeImage's checks). */
static uint32_t v3_bank_size(const uint8_t *h, uint64_t left) {
    if (left < STORE_HEAD || memcmp(h, "3VVN", 4) || h[14] != 1) return 0;
    uint32_t size = get32(h + 4), sys = get32(h + 16), common = get32(h + 20);
    if (size < V3_BANK_MIN || size > BANK_MAX || size > left) return 0;
    if (sys > size || common < STORE_HEAD || common > size - sys) return 0;
    return size;
}

/* A CHRP header's checksum: an 8-bit sum with end-around carry of the signature, length and name,
   skipping the checksum byte (IONVRAMCHRPHandler.cpp's chrp_checksum). */
static int chrp_checksum(const uint8_t *h) {
    uint32_t sum = h[0];
    for (int i = 2; i < 16; i++) sum += h[i];
    while (sum > 0xFF) sum = (sum & 0xFF) + (sum >> 8);
    return (int)(sum & 0xFF);
}

/* A CHRP bank header's name ("nvram" v1, "2nvram" v2); the kernel compares its letters only. */
static int chrp_name(const uint8_t *name, int v2) {
    return !memcmp(name, v2 ? "2nvram" : "nvram", v2 ? 6 : 5);
}

/* A partition's name ("common" or "system", with a 2 in front in v2), zero padded to 12 bytes, as
   the kernel compares it. */
static int chrp_part_name(const uint8_t *name, int v2, int system) {
    uint8_t want[12] = {0};
    const char *p = v2 ? (system ? "2system" : "2common") : (system ? "system" : "common");
    memcpy(want, p, strlen(p));
    return !memcmp(name, want, 12);
}

/* Adler-32 (zlib's): the CHRP bank's check over the bank from its generation field on. */
static uint32_t adler32_le(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        size_t k = n < 5552 ? n : 5552;
        n -= k;
        while (k--) { a += *p++; b += a; }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}

/* The bank size a CHRP NVRAM bank gives, if bank (room bytes at most) is one: its header is "nvram"
   or "2nvram" with its CHRP checksum, its partitions run from offset 32 on (common and/or system
   among them), and adler32 matches from offset 20 on. The partitions' end is the bank size; a size
   rounded up to a power of two is tried too, for a bank padded after its last partition. */
static uint32_t chrp_bank_size(const uint8_t *bank, uint32_t room, int v2) {
    if (room < WINDOW || !chrp_name(bank + 4, v2) || chrp_checksum(bank) != bank[1]) return 0;
    uint64_t at = WINDOW, end = 0;
    int found = 0;
    while (at + 16 <= room) {
        const uint8_t *h = bank + at;
        uint32_t blocks = get16(h + 2);
        uint64_t psize = (uint64_t)blocks * 16;
        if (h[0] != 0x70 || !blocks || psize < 16 || at + psize > room) break; /* a partition starts with 0x70, not a bank */
        if (chrp_part_name(h + 4, v2, 0) || chrp_part_name(h + 4, v2, 1)) found++;
        at += psize;
        end = at;
    }
    if (!found || end < WINDOW + 16 || end > BANK_MAX) return 0;
    static const uint32_t round[] = {0x800, 0x1000, 0x2000, 0x4000, 0x8000, 0x10000, 0x20000, 0x40000, 0x80000, 0x100000};
    for (unsigned i = 0; i <= sizeof round / sizeof *round; i++) {
        uint32_t s = i ? round[i - 1] : (uint32_t)end;
        if (s < end || s > room || s > BANK_MAX) continue;
        if (adler32_le(bank + 20, s - 20) == get32(bank + 16)) return s;
    }
    return 0;
}

/* Clears a CHRP bank: in its common and system partitions, an entry whose name holds "boot" and
   "fail" is dropped and the entries after it move left, the rest of the partition is zeroed, and
   the bank's adler32 is recounted. Returns how many entries were dropped. */
static int holds(const uint8_t *name, uint32_t name_size, const char *word);
static int chrp_clear(uint8_t *bank, uint32_t size, int v2) {
    int cleared = 0, modified = 0;
    uint64_t at = WINDOW;
    while (at + 16 <= size) {
        uint8_t *h = bank + at;
        uint32_t blocks = get16(h + 2);
        uint64_t psize = (uint64_t)blocks * 16;
        if (h[0] != 0x70 || !blocks || psize < 16 || at + psize > size) break;
        if (chrp_part_name(h + 4, v2, 0) || chrp_part_name(h + 4, v2, 1)) {
            uint8_t *data = h + 16;
            uint32_t room = (uint32_t)psize - 16, read = 0, write = 0;
            while (read < room) {
                uint32_t eq = read, end;
                if (!data[read]) break; /* zeroed: the end of the entries */
                while (eq < room && data[eq] != '=') eq++;
                if (eq >= room) break;
                end = eq + 1;
                while (end < room && data[end]) end++;
                if (end >= room) break;
                end++;
                if (holds(data + read, eq - read, "boot") && holds(data + read, eq - read, "fail")) {
                    cleared++; /* dropped: what follows moves left */
                } else {
                    if (write != read) memmove(data + write, data + read, end - read);
                    write += end - read;
                }
                read = end;
            }
            if (read > write) {
                memset(data + write, 0, room - write);
                modified = 1;
            }
        }
        at += psize;
    }
    if (modified) put32(bank + 16, adler32_le(bank + 20, (size_t)size - 20));
    return cleared;
}

/* Erased (0xFF) or zeroed (0x00): a bank nothing has been written to, or the end of a bank's records. */
static int blank(const uint8_t *p, size_t n) {
    size_t ff = 0, zero = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == 0xFF) ff++;
        if (p[i] == 0x00) zero++;
    }
    return ff == n || zero == n;
}

static int fold(int c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c; }

/* Whether a record's name (nameSize bytes, its NUL included) holds word, in any case. */
static int holds(const uint8_t *name, uint32_t name_size, const char *word) {
    uint32_t n = name_size, w = (uint32_t)strlen(word);
    for (uint32_t i = 0; i < name_size; i++) if (!name[i]) { n = i; break; }
    for (uint32_t i = 0; i + w <= n; i++) {
        uint32_t k = 0;
        while (k < w && fold(name[i + k]) == word[k]) k++;
        if (k == w) return 1;
    }
    return 0;
}

int hv_aux_clear_boot_failure(const char *path, char *err, unsigned long errlen) {
#define FAIL(...) do { snprintf(err, errlen, __VA_ARGS__); goto done; } while (0)
    int fd = open(path, O_RDWR), rc = -1, cleared = 0, kind = 0, v2 = 0;
    struct stat st;
    uint8_t *chunk = NULL, *bank = NULL;
    if (fd < 0 || fstat(fd, &st) != 0) FAIL("The auxiliary storage could not be opened: %s", strerror(errno));
    uint64_t file_size = st.st_size > 0 ? (uint64_t)st.st_size : 0;
    uint64_t base = 0;
    uint32_t size = 0;
    if (!(chunk = malloc(SCAN_STEP)) || !(bank = malloc(BANK_MAX))) FAIL("Not enough memory to read the NVRAM store.");
    /* The store starts after the 16 KB header Virtualization.framework keeps for itself. */
    for (uint64_t at = AUX_HEAD; !kind && at + WINDOW <= file_size; ) {
        size_t want = file_size - at < SCAN_STEP ? (size_t)(file_size - at) : SCAN_STEP;
        if (pread(fd, chunk, want, (off_t)at) != (ssize_t)want) FAIL("The auxiliary storage could not be read: %s", strerror(errno));
        for (size_t i = 0; i + WINDOW <= want; i++) {
            uint64_t p = at + i;
            uint32_t s;
            if (chunk[i] == '3' && !memcmp(chunk + i, "3VVN", 4) && (s = v3_bank_size(chunk + i, file_size - p))) {
                base = p; size = s; kind = 1;
                break;
            }
            if (!memcmp(chunk + i + 4, "2nvram", 6) || !memcmp(chunk + i + 4, "nvram", 5)) {
                size_t room = file_size - p < BANK_MAX ? (size_t)(file_size - p) : BANK_MAX;
                v2 = chunk[i + 4] == '2';
                if (chrp_checksum(chunk + i) == chunk[i + 1] && pread(fd, bank, room, (off_t)p) == (ssize_t)room &&
                    (s = chrp_bank_size(bank, (uint32_t)room, v2))) {
                    base = p; size = s; kind = 2;
                    break;
                }
            }
        }
        at += want - (WINDOW - 1); /* the next read overlaps this one's last bytes */
    }
    if (!kind) FAIL("This Mac's auxiliary storage has no NVRAM store (neither 3VVN nor 2nvram); nothing was changed.");
    for (unsigned k = 0; k < STORE_BANKS; k++) {
        uint64_t b = base + (uint64_t)k * size;
        uint8_t h[WINDOW];
        int changed = 0;
        if (b + size > file_size) break;
        if (pread(fd, h, WINDOW, (off_t)b) != WINDOW) FAIL("The NVRAM store could not be read: %s", strerror(errno));
        if (kind == 1) {
            if (k && v3_bank_size(h, file_size - b) != size) {
                if (blank(h, STORE_HEAD)) continue; /* another bank, erased or zeroed */
                break;
            }
            if (pread(fd, bank, size, (off_t)b) != (ssize_t)size) FAIL("The NVRAM store could not be read: %s", strerror(errno));
            for (uint32_t at = STORE_HEAD; at + RECORD_HEAD < size; ) {
                uint8_t *r = bank + at;
                uint16_t start;
                memcpy(&start, r, 2);
                if (blank(r, RECORD_HEAD)) break; /* erased or zeroed: the end of the records */
                if (start != RECORD_START) { at += RECORD_HEAD; continue; } /* as the kernel skips one */
                uint32_t name_size = get32(r + 8), data_size = get32(r + 12);
                if (!name_size || name_size > size - at - RECORD_HEAD || data_size > size - at - RECORD_HEAD - name_size) break;
                uint8_t *name = r + RECORD_HEAD;
                if (r[2] == RECORD_ACTIVE && holds(name, name_size, "boot") && holds(name, name_size, "fail")) {
                    r[2] = RECORD_DELETING;
                    changed++;
                }
                at += RECORD_HEAD + name_size + data_size;
            }
        } else {
            if (k) {
                if (!chrp_name(h + 4, v2) || chrp_checksum(h) != h[1]) {
                    if (blank(h, WINDOW)) continue; /* another bank, erased or zeroed */
                    break;
                }
            }
            if (pread(fd, bank, size, (off_t)b) != (ssize_t)size) FAIL("The NVRAM store could not be read: %s", strerror(errno));
            if (chrp_bank_size(bank, size, v2) != size) break; /* not a bank of this store */
            changed = chrp_clear(bank, size, v2);
        }
        cleared += changed;
        if (changed && pwrite(fd, bank, size, (off_t)b) != (ssize_t)size) FAIL("The NVRAM store could not be written: %s", strerror(errno));
    }
    if (!cleared) FAIL("No failed-boot record is in this Mac's NVRAM; nothing was changed.");
    if (fsync(fd) != 0) FAIL("The NVRAM store could not be written: %s", strerror(errno));
    rc = 0;
done:
    free(bank);
    free(chunk);
    if (fd >= 0) close(fd);
    return rc;
#undef FAIL
}

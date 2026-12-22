/* auxdump (a debug tool, not part of the app): what a Mac's auxiliary storage (auxiliary.bin)
   holds. The guest's macOS keeps its NVRAM there -- CHRP "nvram"/"2nvram" banks or the v3 "3VVN"
   store, after the 16 KB header Virtualization.framework keeps for itself -- and iBoot reads it
   through the bdif at every boot, before anything else. Where hv_aux_clear_boot_failure refuses
   anything but a well-formed bank and changes nothing, this shows the malformed ones too: a store
   the guest wrote that the app's scanner does not accept and iBoot Stage 2 does not survive
   parsing is what a Mac that boots once through Setup and panics in iBoot ever after has left
   there. The parsers are host/diskgrow.c's own, included whole, so what this calls a bank is what
   Clear Errors calls one.
     make build/auxdump
     build/auxdump auxiliary.bin
     build/auxdump --make-chrp aux.bin   a known-good CHRP store, to read the dump against
     build/auxdump --make-v3 aux.bin     the same for the v3 "3VVN" store */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "diskgrow.c"

static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

/* The bytes as text, stopping at the first NUL; anything unprintable becomes a dot. */
static void text_of(const uint8_t *p, size_t n, char *out, size_t outn) {
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < outn; i++) {
        if (!p[i]) break;
        out[o++] = p[i] >= 0x20 && p[i] < 0x7f ? (char)p[i] : '.';
    }
    out[o] = 0;
}

static const char *record_state(uint8_t s) {
    switch (s) {
    case RECORD_ACTIVE: return "in use";
    case RECORD_DELETING: return "marked deleted";
    case 0xFD: return "deleted";
    case 0xFE: return "deleted in transition";
    case 0xFB: return "CRC failed";
    case 0xFF: return "erased";
    default: return "?";
    }
}

static void dump_v3(const uint8_t *bank, uint32_t size) {
    printf("      header: size %u, generation %u, state %u, flags %u, version %u, reserved %u, system 0x%x, common 0x%x\n",
           get32(bank + 4), get32(bank + 8), bank[12], bank[13], bank[14], bank[15], get32(bank + 16), get32(bank + 20));
    for (uint32_t r = STORE_HEAD; r + RECORD_HEAD <= size; ) {
        const uint8_t *rec = bank + r;
        if (blank(rec, RECORD_HEAD)) {
            printf("    0x%05x: erased or zeroed: the records end here\n", r);
            break;
        }
        uint16_t start;
        memcpy(&start, rec, 2);
        if (start != RECORD_START) {
            printf("    0x%05x: no 0x55AA start (bytes %02x %02x, state %02x): the kernel skips it\n", r, rec[0], rec[1], rec[2]);
            r += RECORD_HEAD;
            continue;
        }
        uint32_t name_size = get32(rec + 8), data_size = get32(rec + 12);
        if (!name_size || name_size > size - r - RECORD_HEAD || data_size > size - r - RECORD_HEAD - name_size) {
            printf("    0x%05x: name %u data %u run past the bank: the records stop here\n", r, name_size, data_size);
            break;
        }
        char nm[96];
        text_of(rec + RECORD_HEAD, name_size, nm, sizeof nm);
        uint32_t stored = get32(rec + 32), want = crc(rec + RECORD_HEAD + name_size, data_size);
        printf("    0x%05x: %s (state %02x), attributes %08x, name %u, data %u, crc %s: \"%s\"",
               r, record_state(rec[2]), rec[2], get32(rec + 4), name_size, data_size,
               stored == want ? "good" : "BAD", nm);
        if (data_size) {
            char val[128];
            text_of(rec + RECORD_HEAD + name_size, data_size, val, sizeof val);
            printf(" = \"%s\"", val);
        }
        printf("\n");
        r += RECORD_HEAD + name_size + data_size;
    }
}

/* The partitions a CHRP bank holds, with their entries, as far as they read as one. Returns where
   the walk stopped, which is the partitions' end when they ran to it. */
static uint64_t dump_chrp_parts(const uint8_t *bank, uint32_t limit, int v2) {
    uint64_t at = WINDOW;
    while (at + 16 <= limit) {
        const uint8_t *h = bank + at;
        uint32_t blocks = get16(h + 2);
        uint64_t psize = (uint64_t)blocks * 16;
        if (h[0] != 0x70 || !blocks || at + psize > limit) {
            printf("    0x%05llx: the partitions stop here (signature byte %02x)\n", (unsigned long long)at, h[0]);
            return at;
        }
        char nm[16];
        memcpy(nm, h + 4, 12);
        nm[12] = 0;
        printf("    0x%05llx: partition \"%s\", %u blocks (0x%llx bytes), checksum %s\n",
               (unsigned long long)at, nm, blocks, (unsigned long long)psize,
               chrp_checksum(h) == h[1] ? "good" : "BAD");
        if (chrp_part_name(h + 4, v2, 0) || chrp_part_name(h + 4, v2, 1)) {
            const uint8_t *data = h + 16;
            uint32_t room = (uint32_t)psize - 16, read = 0;
            int entries = 0;
            while (read < room) {
                uint32_t eq = read, end;
                if (!data[read]) break; /* zeroed: the end of the entries */
                while (eq < room && data[eq] != '=') eq++;
                if (eq >= room) break;
                end = eq + 1;
                while (end < room && data[end]) end++;
                if (end >= room) break;
                end++;
                char line[240];
                text_of(data + read, end - read, line, sizeof line);
                printf("      \"%s\"\n", line);
                entries++;
                read = end;
            }
            if (!entries) printf("      no entries\n");
        }
        at += psize;
    }
    return at;
}

/* The bank slots after the first, exactly as hv_aux_clear_boot_failure walks them. */
static void slot_check(int fd, uint64_t base, uint32_t size, int kind, int v2, uint64_t file_size, uint8_t *bank) {
    for (unsigned k = 1; k < STORE_BANKS; k++) {
        uint64_t b = base + (uint64_t)k * size;
        if (b + size > file_size) {
            printf("      bank %u: past the file's end (%u bank(s) of the store are in it)\n", k, k);
            break;
        }
        uint8_t h[WINDOW];
        if (pread(fd, h, WINDOW, (off_t)b) != WINDOW) break;
        if (blank(h, WINDOW)) {
            printf("      bank %u at 0x%llx: erased or zeroed\n", k, (unsigned long long)b);
            continue;
        }
        if (kind == 1) {
            uint32_t s = v3_bank_size(h, file_size - b);
            if (s == size) {
                printf("      bank %u at 0x%llx: a valid bank of this store\n", k, (unsigned long long)b);
                if (pread(fd, bank, size, (off_t)b) == (ssize_t)size) dump_v3(bank, size);
            } else {
                printf("      bank %u at 0x%llx: a \"3VVN\" header, but not this store's size (0x%x of 0x%x)\n",
                       k, (unsigned long long)b, s, size);
            }
        } else {
            if (!chrp_name(h + 4, v2) || chrp_checksum(h) != h[1]) {
                printf("      bank %u at 0x%llx: not a \"%s\" bank (signature %02x, checksum %s)\n",
                       k, (unsigned long long)b, v2 ? "2nvram" : "nvram", h[0],
                       chrp_checksum(h) == h[1] ? "good" : "BAD");
                break;
            }
            if (pread(fd, bank, size, (off_t)b) != (ssize_t)size) break;
            uint32_t s = chrp_bank_size(bank, size, v2);
            printf("      bank %u at 0x%llx: %s\n", k, (unsigned long long)b,
                   s == size ? "a valid bank of this store" : "a CHRP bank the scanner refuses");
            if (s != size) printf("      stored adler32 0x%08x\n", get32(bank + 16));
            else dump_chrp_parts(bank, size, v2);
        }
    }
}

static void why_v3(const uint8_t *h, uint64_t left) {
    if (h[14] != 1) printf("      version byte %u, not 1\n", h[14]);
    uint32_t size = get32(h + 4);
    if (size < V3_BANK_MIN || size > BANK_MAX)
        printf("      bank size 0x%x is outside [0x%x, 0x%x]\n", size, V3_BANK_MIN, BANK_MAX);
    else if (size > left)
        printf("      bank size 0x%x runs past the file (%llu bytes left)\n", size, (unsigned long long)left);
    uint32_t sys = get32(h + 16), common = get32(h + 20);
    if (sys > size)
        printf("      system region 0x%x is past the bank's size 0x%x\n", sys, size);
    else if (common < STORE_HEAD || common > size - sys)
        printf("      common region 0x%x is not inside the bank after the system one\n", common);
}

static int dump_file(const char *path) {
    int fd = open(path, O_RDONLY), rc = 1;
    struct stat st;
    uint8_t *chunk = NULL, *bank = NULL;
    if (fd < 0 || fstat(fd, &st) != 0) {
        fprintf(stderr, "auxdump: cannot open %s: %s\n", path, strerror(errno));
        goto done;
    }
    uint64_t file_size = (uint64_t)st.st_size;
    printf("%s: %llu bytes\n", path, (unsigned long long)file_size);
    if (!(chunk = malloc(SCAN_STEP)) || !(bank = malloc(BANK_MAX))) {
        fprintf(stderr, "auxdump: out of memory\n");
        goto done;
    }
    {
        uint8_t head[AUX_HEAD];
        size_t got = file_size < AUX_HEAD ? (size_t)file_size : AUX_HEAD;
        if (pread(fd, head, got, 0) != (ssize_t)got) {
            fprintf(stderr, "auxdump: read failed: %s\n", strerror(errno));
            goto done;
        }
        size_t nz = 0, first = got;
        for (size_t i = 0; i < got; i++)
            if (head[i]) {
                nz++;
                if (first == got) first = i;
            }
        if (nz) printf("  the 16 KB Virtualization.framework header: %u non-zero byte(s), the first at +0x%llx\n",
                       (unsigned)nz, (unsigned long long)first);
        else printf("  the 16 KB Virtualization.framework header: all zero (a blank auxiliary storage)\n");
    }
    unsigned candidates = 0, accepted = 0;
    uint64_t covered = 0; /* a valid store's span: its later banks are the slots' business */
    for (uint64_t at = AUX_HEAD; at + WINDOW <= file_size; ) {
        size_t want = file_size - at < SCAN_STEP ? (size_t)(file_size - at) : SCAN_STEP;
        if (pread(fd, chunk, want, (off_t)at) != (ssize_t)want) {
            fprintf(stderr, "auxdump: read failed: %s\n", strerror(errno));
            goto done;
        }
        for (size_t i = 0; i + WINDOW <= want; i++) {
            uint64_t p = at + i;
            if (p < covered) continue;
            if (chunk[i] == '3' && !memcmp(chunk + i, "3VVN", 4)) {
                candidates++;
                uint32_t s = v3_bank_size(chunk + i, file_size - p);
                printf("  v3 \"3VVN\" candidate at 0x%llx: %s\n", (unsigned long long)p,
                       s ? "a valid bank" : "refused by the scanner");
                if (!s) {
                    why_v3(chunk + i, file_size - p);
                    continue;
                }
                accepted++;
                covered = p + (uint64_t)STORE_BANKS * s;
                if (pread(fd, bank, s, (off_t)p) != (ssize_t)s) goto read_fail;
                printf("    bank 0 at 0x%llx, size 0x%x:\n", (unsigned long long)p, s);
                dump_v3(bank, s);
                slot_check(fd, p, s, 1, 0, file_size, bank);
                continue;
            }
            if (!memcmp(chunk + i + 4, "2nvram", 6) || !memcmp(chunk + i + 4, "nvram", 5)) {
                candidates++;
                int v2 = chunk[i + 4] == '2';
                int cs = chrp_checksum(chunk + i);
                printf("  CHRP %s candidate at 0x%llx: signature %02x, checksum stored %02x computed %02x (%s), header length %u blocks\n",
                       v2 ? "2nvram" : "nvram", (unsigned long long)p, chunk[i], chunk[i + 1], cs,
                       cs == chunk[i + 1] ? "good" : "BAD", get16(chunk + i + 2));
                uint32_t room = file_size - p < BANK_MAX ? (uint32_t)(file_size - p) : BANK_MAX;
                if (pread(fd, bank, room, (off_t)p) != (ssize_t)room) goto read_fail;
                uint32_t s = cs == chunk[i + 1] ? chrp_bank_size(bank, room, v2) : 0;
                if (s) {
                    accepted++;
                    covered = p + (uint64_t)STORE_BANKS * s;
                    printf("    a valid bank, size 0x%x: adler32 over [0x14, 0x%x) matches the stored 0x%08x\n",
                           s, s, get32(bank + 16));
                    printf("    bank 0 at 0x%llx:\n", (unsigned long long)p);
                    dump_chrp_parts(bank, s, v2);
                    slot_check(fd, p, s, 2, v2, file_size, bank);
                } else {
                    /* The guest wrote something here all the same: show it, header or no header. */
                    uint64_t end = dump_chrp_parts(bank, room, v2);
                    uint32_t stored_adler = get32(chunk + i + 16);
                    uint32_t over_end = end > 20 ? adler32_le(bank + 20, (size_t)end - 20) : 0;
                    printf("    not a bank the scanner accepts: stored adler32 0x%08x; over the partitions' span "
                           "(0x%llx): 0x%08x (%s)\n", stored_adler, (unsigned long long)end, over_end,
                           end > 20 && stored_adler == over_end ? "the checksum is only stale" : "the bytes and the checksum disagree");
                }
            }
        }
        at += want - (WINDOW - 1); /* the next read overlaps this one's last bytes */
    }
    printf("%u candidate(s), %u the Clear Errors scanner accepts\n", candidates, accepted);
    if (!candidates) printf("  nothing that starts a NVRAM bank after the 16 KB header: the guest has never written NVRAM\n");
    rc = 0;
    goto done;
read_fail:
    fprintf(stderr, "auxdump: read failed: %s\n", strerror(errno));
done:
    free(bank);
    free(chunk);
    if (fd >= 0) close(fd);
    return rc;
}

/* A known-good CHRP store, two 16 KB banks, the way tests/test_aux_nvram.c lays one out. */
static int make_chrp(const char *path) {
    enum { BANK = 0x4000, HEAD = 32, PART = 16, COMMON = 0x2000, SYSTEM = BANK - HEAD - COMMON };
    static uint8_t file[AUX_HEAD + 2 * BANK];
    memset(file, 0, sizeof file);
    memset(file, 0x11, AUX_HEAD); /* Virtualization.framework's header, not the store */
    for (int k = 0; k < 2; k++) {
        uint8_t *b = file + AUX_HEAD + k * BANK;
        b[0] = 0x5a;
        memcpy(b + 4, "2nvram", 6);
        put16(b + 2, BANK / 16);
        b[1] = (uint8_t)chrp_checksum(b);
        uint8_t *c = b + HEAD; /* common */
        c[0] = 0x70;
        memcpy(c + 4, "2common", 7);
        put16(c + 2, COMMON / 16);
        c[1] = (uint8_t)chrp_checksum(c);
        uint8_t *s = c + COMMON; /* system */
        s[0] = 0x70;
        memcpy(s + 4, "2system", 7);
        put16(s + 2, SYSTEM / 16);
        s[1] = (uint8_t)chrp_checksum(s);
        uint8_t *d = c + PART;
        uint32_t at = 0;
        at += (uint32_t)(sprintf((char *)d + at, "boot-failure=panic (iBoot stage 2)") + 1);
        at += (uint32_t)(sprintf((char *)d + at, "boot-args=") + 1);
        at += (uint32_t)(sprintf((char *)d + at, "boot-volume=1A2B-3C4D-5E6F") + 1);
        uint8_t *e = s + PART;
        at = 0;
        at += (uint32_t)(sprintf((char *)e + at, "Boot-Failure-Count=2") + 1);
        sprintf((char *)e + at, "boot-failure-reason=iBoot Panic: stack corrupted");
        put32(b + 16, adler32_le(b + 20, BANK - 20));
    }
    FILE *f = fopen(path, "wb");
    if (!f) return fprintf(stderr, "auxdump: cannot write %s: %s\n", path, strerror(errno)), 1;
    size_t n = fwrite(file, 1, sizeof file, f);
    fclose(f);
    if (n != sizeof file) return fprintf(stderr, "auxdump: the write was cut short\n"), 1;
    printf("wrote %s: a CHRP 2nvram store, two 0x4000 banks after a 16 KB header\n", path);
    return 0;
}

/* The same for the v3 "3VVN" store: two 64 KB banks. */
static uint32_t v3_record(uint8_t *r, const char *name, const char *data, uint8_t state) {
    put16(r, RECORD_START);
    r[2] = state;
    r[3] = 0;
    put32(r + 4, 0); /* attributes */
    uint32_t nn = (uint32_t)strlen(name) + 1, dn = (uint32_t)strlen(data);
    put32(r + 8, nn);
    put32(r + 12, dn);
    memset(r + 16, 0, 16); /* GUID */
    memcpy(r + RECORD_HEAD, name, nn);
    memcpy(r + RECORD_HEAD + nn, data, dn);
    put32(r + 32, crc(r + RECORD_HEAD + nn, dn));
    return RECORD_HEAD + nn + dn;
}

static int make_v3(const char *path) {
    enum { BANK = 0x10000 };
    static uint8_t file[AUX_HEAD + 2 * BANK];
    memset(file, 0, sizeof file);
    memset(file, 0x11, AUX_HEAD);
    for (int k = 0; k < 2; k++) {
        uint8_t *b = file + AUX_HEAD + k * BANK;
        memcpy(b, "3VVN", 4);
        put32(b + 4, BANK);
        put32(b + 8, 1); /* generation */
        b[13] = 0;
        b[14] = 1; /* version */
        b[15] = 0;
        put32(b + 16, 0x4000);          /* system */
        put32(b + 20, BANK - 0x4000);   /* common */
        uint8_t *r = b + STORE_HEAD;
        uint32_t at = 0;
        at += v3_record(r + at, "boot-failure", "panic (iBoot stage 2)", RECORD_ACTIVE);
        v3_record(r + at, "boot-args", "", RECORD_ACTIVE);
    }
    FILE *f = fopen(path, "wb");
    if (!f) return fprintf(stderr, "auxdump: cannot write %s: %s\n", path, strerror(errno)), 1;
    size_t n = fwrite(file, 1, sizeof file, f);
    fclose(f);
    if (n != sizeof file) return fprintf(stderr, "auxdump: the write was cut short\n"), 1;
    printf("wrote %s: a v3 3VVN store, two 0x10000 banks after a 16 KB header\n", path);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--make-chrp")) return make_chrp(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--make-v3")) return make_v3(argv[2]);
    if (argc != 2) {
        fprintf(stderr, "usage: auxdump auxiliary.bin | --make-chrp file | --make-v3 file\n");
        return 2;
    }
    return dump_file(argv[1]);
}

/* Debug tool, not part of the app: decode the virtual Mac's boot ROM
   (AVPBooter.vmapple2.bin) out of the one LZFSE block tools/romfetch.py
   brings down. ios/Henge/BootROM.swift does the same on the device; this is
   its fork-and-LZVN walk in C, so the ROM can be disassembled on a Mac.
     clang -O1 -o romdec romdec.c -lcompression
     ./romdec rom-block.bin AVPBooter.vmapple2.bin
   Then:  shasum -a 256 AVPBooter.vmapple2.bin  (expect fd4973e4...)
*/
#include <compression.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK_UNPACKED (1 << 20)
#define FORK_OFFSET 876544
#define ROM_LENGTH 214904

static uint32_t word(const uint8_t *s) {
    return (uint32_t)s[0] | (uint32_t)s[1] << 8 | (uint32_t)s[2] << 16 | (uint32_t)s[3] << 24;
}

/* LZVN, which Apple's compression library does not offer publicly. Each
   opcode gives some literal bytes to copy and a match to repeat from what is
   already out, at a distance that may be the same as the last one. */
static size_t lzvn(const uint8_t *s, size_t n, uint8_t *out, size_t want) {
    size_t o = 0, distance = 0;
    for (size_t i = 0; i < n;) {
        uint8_t op = s[i];
        size_t literal = 0, match = 0, length = 1;
        switch (op) {
        case 0x06: return o == want ? o : 0;
        case 0x0e: case 0x16: i += 1; continue;
        case 0x1e: case 0x26: case 0x2e: case 0x36: case 0x3e:
        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75:
        case 0x76: case 0x77: case 0x78: case 0x79: case 0x7a: case 0x7b:
        case 0x7c: case 0x7d: case 0x7e: case 0x7f:
        case 0xd0: case 0xd1: case 0xd2: case 0xd3: case 0xd4: case 0xd5:
        case 0xd6: case 0xd7: case 0xd8: case 0xd9: case 0xda: case 0xdb:
        case 0xdc: case 0xdd: case 0xde: case 0xdf: return 0;
        case 0xe0: if (i + 1 >= n) return 0; literal = (size_t)s[i + 1] + 16; length = 2; break;
        case 0xe1: case 0xe2: case 0xe3: case 0xe4: case 0xe5: case 0xe6: case 0xe7:
        case 0xe8: case 0xe9: case 0xea: case 0xeb: case 0xec: case 0xed:
        case 0xee: case 0xef: literal = op & 15; break;
        case 0xf0: if (i + 1 >= n) return 0; match = (size_t)s[i + 1] + 16; length = 2; break;
        case 0xf1: case 0xf2: case 0xf3: case 0xf4: case 0xf5: case 0xf6: case 0xf7:
        case 0xf8: case 0xf9: case 0xfa: case 0xfb: case 0xfc: case 0xfd:
        case 0xfe: case 0xff: match = op & 15; break;
        default:
            if (op >= 0xa0 && op <= 0xbf) {
                if (i + 2 >= n) return 0;
                uint32_t w = (uint32_t)s[i + 1] | (uint32_t)s[i + 2] << 8;
                literal = (op >> 3) & 3;
                match = (((op & 7) << 2) | (w & 3)) + 3;
                distance = w >> 2;
                length = 3;
            } else {
                literal = (op >> 6) & 3;
                match = ((op >> 3) & 7) + 3;
                switch (op & 7) {
                case 6: break; /* the same distance as last time */
                case 7:
                    if (i + 2 >= n) return 0;
                    distance = (size_t)s[i + 1] | (size_t)s[i + 2] << 8;
                    length = 3;
                    break;
                default:
                    if (i + 1 >= n) return 0;
                    distance = (size_t)(op & 7) << 8 | s[i + 1];
                    length = 2;
                }
            }
        }
        if (i + length > n || literal > n - i - length || o + literal + match > want) return 0;
        memcpy(out + o, s + i + length, literal);
        o += literal;
        i += length + literal;
        if (match > 0) {
            if (distance == 0 || distance > o) return 0;
            for (size_t k = 0; k < match; k++) out[o + k] = out[o + k - distance]; /* may overlap */
            o += match;
        }
    }
    return o == want ? o : 0;
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s rom-block.bin out.bin\n", argv[0]); return 2; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *block = malloc((size_t)n);
    if (!block || fread(block, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "read\n"); return 1; }
    fclose(f);

    static uint8_t whole[BLOCK_UNPACKED];
    size_t got = compression_decode_buffer(whole, BLOCK_UNPACKED, block, (size_t)n, NULL, COMPRESSION_LZFSE);
    if (got != BLOCK_UNPACKED) { fprintf(stderr, "lzfse gave %zu, want %d\n", got, BLOCK_UNPACKED); return 1; }

    const uint8_t *fork = whole + FORK_OFFSET;
    size_t fork_len = got - FORK_OFFSET; /* the fork runs to the block's end */
    uint32_t table = word(fork);
    if (table < 8 || table % 4 || table > fork_len) { fprintf(stderr, "no fork table (%u)\n", table); return 1; }
    uint8_t *rom = malloc(ROM_LENGTH);
    size_t pieces = table / 4 - 1;
    for (size_t p = 0; p < pieces; p++) {
        uint32_t start = word(fork + p * 4), end = word(fork + p * 4 + 4);
        if (start >= end || end > fork_len) { fprintf(stderr, "piece %zu: %u..%u\n", p, start, end); return 1; }
        size_t want = p * 65536 < ROM_LENGTH ? (ROM_LENGTH - p * 65536 < 65536 ? ROM_LENGTH - p * 65536 : 65536) : 0;
        if (!want) break;
        if (fork[start] == 0x06) {
            if ((size_t)(end - start) - 1 < want) { fprintf(stderr, "piece %zu stored short\n", p); return 1; }
            memcpy(rom + p * 65536, fork + start + 1, want);
        } else {
            size_t gotp = lzvn(fork + start, end - start, rom + p * 65536, want);
            if (gotp != want) { fprintf(stderr, "piece %zu lzvn gave %zu, want %zu\n", p, gotp, want); return 1; }
        }
    }
    f = fopen(argv[2], "wb");
    if (!f) { perror(argv[2]); return 1; }
    fwrite(rom, 1, ROM_LENGTH, f);
    fclose(f);
    printf("wrote %s: %d bytes\n", argv[2], ROM_LENGTH);
    return 0;
}

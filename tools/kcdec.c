/* Debug tool, not part of the app: decompress the lzfse payload of an im4p
   kernelcache (mesu restore image) on the build Mac. Build and run there with
   xcode_run_command; not compiled into any target.
     clang -O1 -o dec dec.c && ./dec kernelcache.release.vma2 out.bin
   The im4p is an ASN.1-wrapped {IM4P, type, description, payload}: it walks the
   top-level tags, takes the last 0x04 (payload) element, and decompresses its
   lzfse stream with Apple's compression_stream in chunks (output size unknown). */
#include <compression.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static size_t read_all(const char *path, uint8_t **out) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) exit(1);
    fclose(f);
    *out = b;
    return (size_t)n;
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s im4p out\n", argv[0]); return 1; }
    uint8_t *b; size_t n = read_all(argv[1], &b);
    /* SEQUENCE header: 0x30, long length (0x84 + 4 bytes). Then elements. */
    size_t at = 0;
    if (b[0] != 0x30) { fprintf(stderr, "not an ASN.1 SEQUENCE\n"); return 1; }
    if ((b[1] & 0x80) == 0) at = 2; else at = 2 + (b[1] & 0x7f);
    uint8_t *payload = NULL;
    size_t payload_len = 0;
    while (at + 2 <= n && b[at] == 0x16) { /* text elements: IM4P, krnl, description */
        uint8_t l = b[at + 1];
        at += 2 + l;
    }
    if (at < n && b[at] == 0x04) { /* payload */
        uint8_t first = b[at + 1];
        size_t hdr;
        if (first == 0x84) hdr = 6;
        else if ((first & 0x80)) hdr = 2 + (first & 0x7f);
        else hdr = 2;
        if (first == 0x84) payload_len = (size_t)b[at + 2] << 24 | b[at + 3] << 16 | b[at + 4] << 8 | b[at + 5];
        else if (first & 0x80) { size_t len = 0; for (int i = 0; i < (first & 0x7f); i++) len = len << 8 | b[at + 2 + i]; payload_len = len; }
        else payload_len = first;
        payload = b + at + hdr;
    }
    if (!payload || at + 2 + payload_len > n) { fprintf(stderr, "payload not found (at %zu/%zu)\n", at, n); return 1; }
    fprintf(stderr, "payload at +%zu, %zu bytes, magic %.4s\n", at + (payload - b) - (payload - b), payload_len, (char *)payload);
    fprintf(stderr, "payload off %zu len %zu\n", (size_t)(payload - b), payload_len);

    compression_stream s;
    if (compression_stream_init(&s, COMPRESSION_STREAM_DECODE, COMPRESSION_LZFSE) == COMPRESSION_STATUS_ERROR) {
        fprintf(stderr, "compression_stream_init failed\n"); return 1;
    }
    size_t cap = 64u << 20;
    uint8_t *out = malloc(cap);
    size_t have = 0, in_at = 0;
    for (;;) {
        if (s.src_size == 0 && in_at < payload_len) {
            s.src_size = payload_len - in_at > (1u << 20) ? (1u << 20) : payload_len - in_at;
            s.src_ptr = payload + in_at;
            in_at += s.src_size;
        }
        if (s.dst_size == 0) {
            if (have + (1u << 20) > cap) { cap <<= 1; out = realloc(out, cap); }
            s.dst_size = 1u << 20;
            s.dst_ptr = out + have;
        }
        compression_stream_flags flags = in_at >= payload_len ? COMPRESSION_STREAM_FINALIZE : 0;
        compression_status r = compression_stream_process(&s, flags);
        have = (size_t)(s.dst_ptr - out);
        if (r == COMPRESSION_STATUS_OK) continue;
        if (r == COMPRESSION_STATUS_END) break;
        fprintf(stderr, "decompress stopped: %d at in %zu out %zu\n", r, in_at, have);
        break;
    }
    compression_stream_destroy(&s);
    FILE *o = fopen(argv[2], "wb");
    fwrite(out, 1, have, o);
    fclose(o);
    fprintf(stderr, "wrote %zu bytes\n", have);
    return 0;
}

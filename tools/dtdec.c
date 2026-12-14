/* Debug tool, not part of the app: print what Apple's own device trees name a
   Mac. Input is one DeviceTree.<board> member fetched from a macOS restore
   IPSW (tools/kcfetch.py "DeviceTree.<board>"), the same tree the previous
   session read `DeviceTree.k114sap` from. It unwraps the im4p (kcdec.c's ASN.1
   walk), LZFSE-decompresses the payload and walks the ADT (the format
   core/dt_fixup.c's tests build and host/dt_fixup.c parses), printing the root's
   model and target-type and /product's product-name and product-soc-name.
      clang -O1 -o dtdec tools/dtdec.c && ./dtdec DeviceTree.j413ap
   Run on the build Mac; not compiled into any target. */
#include <compression.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint8_t *tree;
static size_t tsize;

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static const char *prop_str(const uint8_t *p, const char *name) {
    uint32_t nprops = le32(p), nchild = le32(p + 4);
    (void)nchild;
    size_t off = 8;
    for (uint32_t i = 0; i < nprops; i++) {
        if (off + 36 > tsize) return NULL;
        const char *pn = (const char *)(tree + off);
        uint32_t size = le32(tree + off + 32) & 0x7fffffff;
        off += 36;
        if (size > tsize - off) return NULL;
        if (!strcmp(pn, name) && size && tree[off + size - 1] == 0 && size < 4096)
            return (const char *)(tree + off);
        off = (off + size + 3) & ~(size_t)3;
    }
    return NULL;
}

/* Depth-first with a node path, printing the two nodes the identity lives in. */
static void walk(const uint8_t *p, int depth, const char *nodename) {
    if (depth > 4 || (size_t)(p - tree) + 8 > tsize) return;
    uint32_t nprops = le32(p), nchild = le32(p + 4);
    size_t off = 8;
    for (uint32_t i = 0; i < nprops; i++) {
        if (off + 36 > tsize) return;
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off = (off + 36 + size + 3) & ~(size_t)3;
    }
    int want = depth == 0 || (depth == 1 && nodename && !strcmp(nodename, "product"));
    if (want) {
        const char *m = prop_str(p, "model"), *tt = prop_str(p, "target-type"),
                   *pn = prop_str(p, "product-name"), *soc = prop_str(p, "product-soc-name"),
                   *pd = prop_str(p, "product-description");
        if (m) printf("  root model: \"%s\"\n", m);
        if (tt) printf("  root target-type: \"%s\"\n", tt);
        if (pn) printf("  /product product-name: \"%s\"\n", pn);
        if (soc) printf("  /product product-soc-name: \"%s\"\n", soc);
        if (pd) printf("  /product product-description: \"%s\"\n", pd);
    }
    for (uint32_t i = 0; i < nchild && off + 4 <= tsize; i++) {
        const char *name = (const char *)(tree + off);
        walk(tree + off + 32, depth + 1, name);
        uint32_t nprops2 = le32(tree + off + 32), nchild2 = le32(tree + off + 36);
        off += 64;
        for (uint32_t k = 0; k < nprops2 && off + 36 <= tsize; k++) {
            uint32_t size = le32(tree + off + 32) & 0x7fffffff;
            off = (off + 36 + size + 3) & ~(size_t)3;
        }
        off += (size_t)nchild2 * 64;
    }
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) { fprintf(stderr, "usage: %s DeviceTree.<board> [out] (im4p from tools/kcfetch.py)\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)n);
    if (fread(b, 1, (size_t)n, f) != (size_t)n) return 1;
    fclose(f);
    /* The im4p: ASN.1 SEQUENCE { text elements (IM4P, type, description), payload 0x04 }.
       kcdec.c's walk, kept to the payload. */
    size_t at = 0;
    if (b[0] != 0x30) { fprintf(stderr, "not an ASN.1 SEQUENCE\n"); return 1; }
    at = 2 + ((b[1] & 0x80) ? (b[1] & 0x7f) : 0);
    while (at + 2 <= (size_t)n && b[at] == 0x16) at += 2 + b[at + 1];
    if (at >= (size_t)n || b[at] != 0x04) { fprintf(stderr, "no payload element\n"); return 1; }
    uint8_t first = b[at + 1];
    size_t hdr = first == 0x84 ? 6 : first & 0x80 ? 2 + (first & 0x7f) : 2;
    size_t payload_len = 0;
    if (first == 0x84) payload_len = (size_t)b[at + 2] << 24 | b[at + 3] << 16 | b[at + 4] << 8 | b[at + 5];
    else if (first & 0x80) for (int i = 0; i < (first & 0x7f); i++) payload_len = payload_len << 8 | b[at + 2 + i];
    else payload_len = first;
    uint8_t *payload = b + at + hdr;
    fprintf(stderr, "payload %zu bytes, magic %.4s\n", payload_len, (const char *)payload);

    compression_stream s;
    if (compression_stream_init(&s, COMPRESSION_STREAM_DECODE, COMPRESSION_LZFSE) == COMPRESSION_STATUS_ERROR) {
        fprintf(stderr, "compression_stream_init failed\n"); return 1;
    }
    size_t cap = 16u << 20;
    tree = malloc(cap);
    size_t have = 0, in_at = 0;
    for (;;) {
        if (s.src_size == 0 && in_at < payload_len) {
            s.src_size = payload_len - in_at > (1u << 20) ? (1u << 20) : payload_len - in_at;
            s.src_ptr = payload + in_at;
            in_at += s.src_size;
        }
        if (s.dst_size == 0) {
            if (have + (1u << 20) > cap) { cap <<= 1; tree = realloc(tree, cap); }
            s.dst_size = 1u << 20;
            s.dst_ptr = tree + have;
        }
        compression_stream_flags flags = in_at >= payload_len ? COMPRESSION_STREAM_FINALIZE : 0;
        compression_status r = compression_stream_process(&s, flags);
        have = (size_t)(s.dst_ptr - tree);
        if (r == COMPRESSION_STATUS_OK) continue;
        if (r == COMPRESSION_STATUS_END) break;
        fprintf(stderr, "decompress stopped: %d at in %zu out %zu\n", r, in_at, have);
        break;
    }
    compression_stream_destroy(&s);
    tsize = have;
    fprintf(stderr, "tree %zu bytes\n", tsize);
    if (argc == 3) { /* save the decompressed tree for poking at */
        FILE *o = fopen(argv[2], "wb");
        fwrite(tree, 1, tsize, o);
        fclose(o);
        return 0;
    }
    walk(tree, 0, "");
    return 0;
}

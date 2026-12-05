#include "trans_cache.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Reading a little-endian-ish fixed record keeps the format trivially
   portable between the iOS host and the Mac bench: no host pointers, no
   platform-dependent sizes. */
static int write_u32(FILE *f, uint32_t v) {
    unsigned char b[4] = { (unsigned char)(v & 0xff), (unsigned char)((v >> 8) & 0xff),
                           (unsigned char)((v >> 16) & 0xff), (unsigned char)((v >> 24) & 0xff) };
    return fwrite(b, 1, 4, f) == 4 ? 0 : -1;
}

static int write_u64(FILE *f, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        unsigned char b = (unsigned char)((v >> (i * 8)) & 0xff);
        if (fwrite(&b, 1, 1, f) != 1) return -1;
    }
    return 0;
}

static int read_u32(FILE *f, uint32_t *v) {
    unsigned char b[4];
    if (fread(b, 1, 4, f) != 4) return -1;
    *v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
    return 0;
}

static int read_u64(FILE *f, uint64_t *v) {
    unsigned char b[8];
    if (fread(b, 1, 8, f) != 8) return -1;
    uint64_t r = 0;
    for (int i = 0; i < 8; i++) r |= (uint64_t)b[i] << (i * 8);
    *v = r;
    return 0;
}

int hv_trans_cache_init(HvTransCache *c, size_t capacity) {
    if (!c) return -1;
    memset(c, 0, sizeof *c);
    if (capacity == 0) return 0;
    c->entries = calloc(capacity, sizeof *c->entries);
    if (!c->entries) return -1;
    c->capacity = capacity;
    return 0;
}

void hv_trans_cache_free(HvTransCache *c) {
    if (!c) return;
    free(c->entries);
    memset(c, 0, sizeof *c);
}

void hv_trans_cache_reset(HvTransCache *c) {
    if (!c) return;
    c->count = 0;
}

int hv_trans_cache_add(HvTransCache *c, const HvTransCacheEntry *e) {
    if (!c || !e) return -1;
    if (c->count >= c->capacity) return -1;
    c->entries[c->count++] = *e;
    return 0;
}

int hv_trans_cache_find(const HvTransCache *c, uint64_t va, uint64_t pa,
                        uint32_t flags, uint32_t gen, uint32_t jit_gen) {
    if (!c || !c->entries) return -1;
    for (size_t i = 0; i < c->count; i++) {
        const HvTransCacheEntry *e = &c->entries[i];
        if (e->va == va && e->pa == pa && e->flags == flags &&
            e->gen == gen && e->jit_gen == jit_gen) return (int)i;
    }
    return -1;
}

int hv_trans_cache_dump(const HvTransCache *c, const char *path) {
    if (!c || !path || !*path) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    int ok = 1;
    if (write_u32(f, HV_TRANS_CACHE_MAGIC) != 0) ok = 0;
    if (ok && write_u32(f, HV_TRANS_CACHE_VERSION) != 0) ok = 0;
    if (ok && write_u64(f, (uint64_t)c->count) != 0) ok = 0;
    if (ok) {
        for (size_t i = 0; i < c->count; i++) {
            const HvTransCacheEntry *e = &c->entries[i];
            if (write_u64(f, e->va) != 0 || write_u64(f, e->pa) != 0 ||
                write_u32(f, e->flags) != 0) { ok = 0; break; }
            unsigned char n = e->ninsns;
            if (fwrite(&n, 1, 1, f) != 1) { ok = 0; break; }
            /* three bytes of padding, kept zero for a stable record size */
            unsigned char pad[3] = { 0, 0, 0 };
            if (fwrite(pad, 1, 3, f) != 3) { ok = 0; break; }
            if (write_u32(f, e->gen) != 0 || write_u32(f, e->jit_gen) != 0) { ok = 0; break; }
        }
    }
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    return ok ? 0 : -1;
}

int hv_trans_cache_load(HvTransCache *c, const char *path) {
    if (!c || !path || !*path) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int ok = 1;
    uint32_t magic = 0, version = 0;
    uint64_t count = 0;
    if (read_u32(f, &magic) != 0 || magic != HV_TRANS_CACHE_MAGIC) ok = 0;
    if (ok && (read_u32(f, &version) != 0 || version != HV_TRANS_CACHE_VERSION)) ok = 0;
    if (ok && read_u64(f, &count) != 0) ok = 0;
    /* A count larger than a plausible cache is corrupt; refuse rather than
       allocate gigabytes. */
    if (ok && count > (1ull << 24)) ok = 0;
    /* Make sure there is nothing trailing. */
    size_t n = (size_t)count;
    /* Reuse or grow the allocation. */
    HvTransCacheEntry *buf = NULL;
    if (ok && n > 0) {
        buf = calloc(n, sizeof *buf);
        if (!buf) ok = 0;
    }
    if (ok) {
        for (size_t i = 0; i < n; i++) {
            HvTransCacheEntry *e = &buf[i];
            if (read_u64(f, &e->va) != 0 || read_u64(f, &e->pa) != 0 ||
                read_u32(f, &e->flags) != 0) { ok = 0; break; }
            unsigned char nb = 0;
            if (fread(&nb, 1, 1, f) != 1) { ok = 0; break; }
            e->ninsns = nb;
            unsigned char pad[3];
            if (fread(pad, 1, 3, f) != 3) { ok = 0; break; }
            if (read_u32(f, &e->gen) != 0 || read_u32(f, &e->jit_gen) != 0) { ok = 0; break; }
        }
    }
    /* Trailing bytes mean the file is not exactly one cache dump. */
    if (ok) {
        int c2 = fgetc(f);
        if (c2 != EOF) ok = 0;
    }
    fclose(f);
    if (!ok) {
        free(buf);
        hv_trans_cache_reset(c);
        return -1;
    }
    /* Commit. */
    free(c->entries);
    c->entries = buf;
    c->capacity = n;
    c->count = n;
    return 0;
}

static const char *env_first(const char **names, size_t nnames) {
    for (size_t i = 0; i < nnames; i++) {
        const char *v = getenv(names[i]);
        if (v && *v) return v;
    }
    return NULL;
}

const char *hv_trans_cache_env_path(void) {
    static const char *names[] = { "HV_TRANS_CACHE", "HV_TRANS_CACHE_PATH", "HV_CACHE_FILE" };
    return env_first(names, 3);
}

const char *hv_trans_cache_dump_env(void) {
    static const char *names[] = { "HV_TRANS_CACHE_DUMP", "HV_TRANS_CACHE" };
    const char *v = env_first(names, 2);
    return v;
}

const char *hv_trans_cache_load_env(void) {
    static const char *names[] = { "HV_TRANS_CACHE_LOAD", "HV_TRANS_CACHE" };
    const char *v = env_first(names, 2);
    return v;
}
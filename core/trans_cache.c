#include "trans_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* The guest page whose plans a dump keeps together (core/machine.h HV_TLB_PAGE_BITS, 16 KB). It
   only decides the order blobs are written in; a plan's own offsets are what read it back. */
#define PLAN_PAGE_BITS 14u
#define FILE_HEADER     32u   /* magic+version, fingerprint, count, arena length */
#define ENTRY_BYTES     40u

/* The format is written by hand, little-endian, fixed-width: no host pointers, no padding from
   the compiler, and the same bytes from the iOS build and the Mac bench. A plan blob is laid out
   by plan_bytes() and read back by parse_plan(), which both use the same offsets: 28 bytes of
   counts, npool kind bytes, then (8-aligned) the pool, the hot words, the cold words, the
   cross-part branches and (8-aligned) the exits. */

#define PLAN_HEADER 28u

static void put_u32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static void put_u64(unsigned char *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)((v >> (i * 8)) & 0xff);
}

static uint32_t get_u32(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (i * 8);
    return v;
}

static size_t align8(size_t n) { return (n + 7u) & ~(size_t)7u; }

/* How many bytes a plan takes, given its counts. Both sides of the format call this. */
static size_t plan_bytes(uint32_t nhot, uint32_t pool_at, uint32_t npool, uint32_t nrel, uint32_t nsite) {
    size_t n = PLAN_HEADER + npool;
    n = align8(n) + (size_t)npool * 8;
    n += (size_t)nhot * 4 + (size_t)pool_at * 4;
    n += (size_t)nrel * 12;
    n = align8(n) + (size_t)nsite * 32;
    return n;
}

/* The largest plan this format can hold: what the emitter's own buffers allow. */
static int plan_counts_ok(const HvTransCachePlan *p) {
    return p->nhot <= HV_TRANS_CACHE_MAX_WORDS && p->ncold <= HV_TRANS_CACHE_MAX_WORDS &&
           p->pool_at <= p->ncold && p->npool <= HV_TRANS_CACHE_MAX_POOL &&
           p->nrel <= HV_TRANS_CACHE_MAX_RELS && p->nsite <= HV_TRANS_CACHE_MAX_SITES && p->flat <= 1;
}

int hv_trans_cache_init(HvTransCache *c, size_t capacity, size_t arena_capacity) {
    if (!c) return -1;
    memset(c, 0, sizeof *c);
    pthread_mutex_init(&c->lock, NULL);
    if (capacity) {
        c->entries = calloc(capacity, sizeof *c->entries);
        if (!c->entries) return -1;
        c->capacity = capacity;
    }
    if (arena_capacity) {
        c->arena = calloc(arena_capacity, 1);
        if (!c->arena) { free(c->entries); memset(c, 0, sizeof *c); return -1; }
        c->arena_capacity = arena_capacity;
    }
    return 0;
}

/* The arena is either heap or a view inside the file mapping a load made (see the header). */
static void release_arena(HvTransCache *c) {
    if (c->map_base) munmap(c->map_base, c->map_len);
    else free(c->arena);
    c->arena = NULL;
    c->map_base = NULL;
    c->map_len = 0;
    c->mapped = 0;
}

void hv_trans_cache_free(HvTransCache *c) {
    if (!c) return;
    pthread_mutex_destroy(&c->lock);
    free(c->entries);
    release_arena(c);
    free(c->index);
    free(c->hot_seen);
    memset(c, 0, sizeof *c);
}

void hv_trans_cache_reset(HvTransCache *c) {
    if (!c) return;
    c->count = 0;
    c->arena_len = 0;
    free(c->index);
    c->index = NULL;
    c->index_size = 0;
    if (c->hot_seen) memset(c->hot_seen, 0, c->hot_bits / 8);
}

static uint64_t key_of(uint64_t va, uint64_t pa, uint32_t flags);

int hv_trans_cache_add(HvTransCache *c, const HvTransCacheEntry *e) {
    if (!c || !e) return -1;
    pthread_mutex_lock(&c->lock);
    int rc = -1;
    if (c->count < c->capacity) {
        c->entries[c->count] = *e;
        c->entries[c->count].plan_off = 0;
        c->entries[c->count].plan_len = 0;
        c->count++;
        rc = 0;
    }
    pthread_mutex_unlock(&c->lock);
    return rc;
}

/* Make room for one more plan of `need` bytes, with the lock held. A cache that loaded a full file
   used to stop recording on its first miss and keep that first boot's plans for ever. Instead the
   oldest plans go: first the ones this boot has not replayed (nothing asked for those bytes here),
   and only if that cannot free enough, the oldest of the rest. The arena is compacted in place --
   the blobs keep their order and their contents -- and the index is built again, because it holds
   entry numbers and arena offsets that both just moved. */
static int make_room_locked(HvTransCache *c, size_t need) {
    if (!c->entries || !c->count) return -1;
    /* Free the new plan's bytes, and a quarter of the arena in one go: otherwise every single plan
       from here on would pay for a compaction. */
    size_t room = (size_t)c->arena_capacity - c->arena_len;
    size_t target = need > room ? need - room : 0;
    /* Only a full arena pays for a quarter of it: a full entry table with room in the arena just
       frees entries, or every plan would compact a 24 MB arena. */
    if (target && c->arena_capacity / 4 > target) target = c->arena_capacity / 4;
    /* And entries go in a batch, for the same reason. Zero when the table has room. */
    size_t need_entries = c->count < c->capacity ? 0 : c->count / 8 + 1;
    unsigned char *drop = calloc(c->count, 1);
    if (!drop) return -1;
    size_t freed = 0, ndropped = 0;
    /* Two passes: what nothing replayed, then (if that was not enough) the oldest replayed plans. */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < c->count; i++) {
            if (drop[i] || (pass == 0 && c->entries[i].used)) continue;
            if (freed >= target && ndropped >= need_entries) break;
            drop[i] = 1;
            freed += c->entries[i].plan_len;
            ndropped++;
        }
        if (freed >= target && ndropped >= need_entries) break;
    }
    if (!ndropped) { free(drop); return -1; }
    size_t w = 0, k = 0;
    for (size_t i = 0; i < c->count; i++) {
        HvTransCacheEntry x = c->entries[i];
        if (drop[i]) { c->evicted++; continue; }
        if (x.plan_len) {
            size_t at = align8(w);
            if (at != x.plan_off) memmove(c->arena + at, c->arena + x.plan_off, x.plan_len);
            x.plan_off = (uint32_t)at;
            w = at + x.plan_len;
        }
        c->entries[k++] = x;
    }
    c->count = k;
    c->arena_len = w;
    free(drop);
    free(c->index);
    c->index = NULL;
    c->index_size = 0;
    hv_trans_cache_index(c);
    /* The arena turned over: what came back starts again from here (hv_trans_cache_hot). */
    if (c->hot_seen) memset(c->hot_seen, 0, c->hot_bits / 8);
    return 0;
}

int hv_trans_cache_add_plan(HvTransCache *c, const HvTransCacheEntry *e, const HvTransCachePlan *p) {
    if (!c || !e || !p || !c->arena || !plan_counts_ok(p)) return -1;
    size_t need = plan_bytes(p->nhot, p->pool_at, p->npool, p->nrel, p->nsite);
    if (need > HV_TRANS_CACHE_MAX_PLAN || need > c->arena_capacity) return -1;
    pthread_mutex_lock(&c->lock);
    if (c->count >= c->capacity || align8(c->arena_len) + need > c->arena_capacity) {
        /* A loaded cache arrives with its entry table exactly as full as the file: making room has
           to be asked, not skipped. It used to skip it whenever the table was full, so a boot that
           loaded a cache recorded nothing at all. */
        if (make_room_locked(c, need) != 0 || c->count >= c->capacity ||
            align8(c->arena_len) + need > c->arena_capacity) {
            pthread_mutex_unlock(&c->lock);
            return -1;
        }
    }
    size_t at = align8(c->arena_len);
    unsigned char *b = c->arena + at;
    memset(b, 0, need);
    put_u32(b + 0, p->nhot);
    put_u32(b + 4, p->ncold);
    put_u32(b + 8, p->pool_at);
    put_u32(b + 12, p->npool);
    put_u32(b + 16, p->nrel);
    put_u32(b + 20, p->nsite);
    put_u32(b + 24, p->flat);
    if (p->npool) memcpy(b + PLAN_HEADER, p->kinds, p->npool);
    unsigned char *q = b + align8(PLAN_HEADER + p->npool);
    for (uint32_t k = 0; k < p->npool; k++, q += 8) put_u64(q, p->pool[k]);
    for (uint32_t k = 0; k < p->nhot; k++, q += 4) put_u32(q, p->hot[k]);
    for (uint32_t k = 0; k < p->pool_at; k++, q += 4) put_u32(q, p->cold[k]);
    for (uint32_t k = 0; k < p->nrel; k++, q += 12) {
        put_u32(q + 0, p->rel[k].at);
        put_u32(q + 4, p->rel[k].target);
        put_u32(q + 8, p->rel[k].from_cold);
    }
    q = b + align8((size_t)(q - b));
    for (uint32_t k = 0; k < p->nsite; k++, q += 32) {
        put_u32(q + 0, p->site[k].at);
        put_u32(q + 4, p->site[k].flags);
        put_u32(q + 8, p->site[k].stub);
        put_u32(q + 12, p->site[k].cond_at);
        put_u64(q + 16, p->site[k].target);
        q[24] = p->site[k].cold;
        q[25] = p->site[k].stub_cold;
        q[26] = p->site[k].has_cond;
        q[27] = p->site[k].patched;
    }
    c->arena_len = at + need;
    HvTransCacheEntry x = *e;
    x.plan_off = (uint32_t)at;
    x.plan_len = (uint32_t)need;
    x.used = 0;
    c->entries[c->count++] = x;
    /* The lookup index has to know about it: replay asks on every block the JIT wants a miss for,
       and once a boot records a few thousand plans the linear walk it falls back to costs more than
       the translation the plan saves. Keeping it current also means a block the JIT drops (a flush,
       an eviction) is replayed from its own plan instead of being decoded again. */
    if (!c->index || !c->index_size || (c->count + 1) * 2 > c->index_size) {
        hv_trans_cache_index(c);   /* no index yet, or too many entries for the one there: build it */
    } else {
        size_t mask = c->index_size - 1;
        size_t slot = key_of(x.va, x.pa, x.flags) & mask;
        while (c->index[slot]) slot = (slot + 1) & mask;
        c->index[slot] = (uint32_t)c->count;   /* entry number + 1, as the index holds them */
    }
    pthread_mutex_unlock(&c->lock);
    return 0;
}

/* Read a blob back, after checking that every count fits the buffer it came with. */
static int parse_plan(const unsigned char *b, size_t len, HvTransCachePlan *out) {
    if (!b || !out || len < PLAN_HEADER) return -1;
    HvTransCachePlan p;
    memset(&p, 0, sizeof p);
    p.nhot = get_u32(b + 0);
    p.ncold = get_u32(b + 4);
    p.pool_at = get_u32(b + 8);
    p.npool = get_u32(b + 12);
    p.nrel = get_u32(b + 16);
    p.nsite = get_u32(b + 20);
    p.flat = (uint8_t)get_u32(b + 24);
    if (get_u32(b + 24) > 1u || !plan_counts_ok(&p)) return -1;
    if (plan_bytes(p.nhot, p.pool_at, p.npool, p.nrel, p.nsite) != len) return -1;
    const unsigned char *q = b + PLAN_HEADER;
    p.kinds = p.npool ? q : NULL;
    q = b + align8(PLAN_HEADER + p.npool);
    p.pool = (const uint64_t *)q;   /* the blob is 8-aligned within the arena and laid out so this is too */
    q += (size_t)p.npool * 8;
    p.hot = (const uint32_t *)q;
    q += (size_t)p.nhot * 4;
    p.cold = (const uint32_t *)q;
    q += (size_t)p.pool_at * 4;
    p.rel = (const HvTransCacheRel *)q;
    q = b + align8((size_t)(q - b) + (size_t)p.nrel * 12);
    p.site = (const HvTransCacheSite *)q;
    *out = p;
    return 0;
}

int hv_trans_cache_plan(const HvTransCache *c, size_t i, HvTransCachePlan *out) {
    if (!c || !c->entries || i >= c->count || !c->arena) return -1;
    const HvTransCacheEntry *e = &c->entries[i];
    if (!e->plan_len) return -1;
    if ((size_t)e->plan_off + e->plan_len > c->arena_len) return -1;
    return parse_plan(c->arena + e->plan_off, e->plan_len, out);
}

static uint64_t key_of(uint64_t va, uint64_t pa, uint32_t flags) {
    uint64_t k = (va >> 2) * UINT64_C(0x9e3779b97f4a7c15) ^ pa * UINT64_C(0xc2b2ae3d27d4eb4f) ^ (uint64_t)flags * UINT64_C(0x165667b19e3779f9);
    return k ^ (k >> 29);
}

int hv_trans_cache_find_key(const HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags) {
    if (!c || !c->entries) return -1;
    if (c->index && c->index_size) {
        size_t mask = c->index_size - 1;
        for (size_t probe = 0; probe <= mask; probe++) {
            uint32_t slot = c->index[(key_of(va, pa, flags) + probe) & mask];
            if (!slot) return -1;
            const HvTransCacheEntry *e = &c->entries[slot - 1];
            if (e->va == va && e->pa == pa && e->flags == flags) return (int)(slot - 1);
        }
        return -1;
    }
    for (size_t i = 0; i < c->count; i++) {
        const HvTransCacheEntry *e = &c->entries[i];
        if (e->va == va && e->pa == pa && e->flags == flags) return (int)i;
    }
    return -1;
}

int hv_trans_cache_find(const HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash) {
    int i = hv_trans_cache_find_key(c, va, pa, flags);
    if (i < 0 || c->entries[i].hash != hash) return -1;
    return i;
}

/* 1 MB for up to a few hundred thousand keys between turn-overs (a 64 MiB segment of the ring fills in
   about ten seconds of a boot); a key that collides with one already set only keeps a plan. */
#define HV_TRANS_CACHE_HOT_BITS (1u << 23)

int hv_trans_cache_hot(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags) {
    if (!c) return 0;
    pthread_mutex_lock(&c->lock);
    if (!c->hot_seen) {
        c->hot_seen = calloc(HV_TRANS_CACHE_HOT_BITS / 64, sizeof *c->hot_seen);
        if (!c->hot_seen) {
            pthread_mutex_unlock(&c->lock);
            return 0;
        }
        c->hot_bits = HV_TRANS_CACHE_HOT_BITS;
    }
    size_t bit = (size_t)(key_of(va, pa, flags) >> 6) & (c->hot_bits - 1);
    int seen = (int)((c->hot_seen[bit >> 6] >> (bit & 63)) & 1);
    c->hot_seen[bit >> 6] |= 1ull << (bit & 63);
    pthread_mutex_unlock(&c->lock);
    return seen;
}

int hv_trans_cache_index(HvTransCache *c) {
    if (!c) return -1;
    free(c->index);
    c->index = NULL;
    c->index_size = 0;
    if (c->count == 0) return 0;
    size_t size = 16;
    while (size < c->count * 2) size *= 2;
    uint32_t *table = calloc(size, sizeof *table);
    if (!table) return -1;
    size_t mask = size - 1;
    for (size_t i = 0; i < c->count; i++) {
        const HvTransCacheEntry *e = &c->entries[i];
        size_t at = key_of(e->va, e->pa, e->flags) & mask;
        while (table[at]) at = (at + 1) & mask;   /* metadata-only entries are added once per (va, pa, flags) */
        table[at] = (uint32_t)i + 1u;
    }
    c->index = table;
    c->index_size = size;
    return 0;
}

uint64_t hv_trans_cache_hash(const void *bytes, size_t len) {
    const unsigned char *p = bytes;
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < len; i++) {
        h ^= p[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

uint64_t hv_trans_cache_fingerprint(const int *knobs, size_t nknobs, const void *extra, size_t extralen) {
    uint64_t h = hv_trans_cache_hash(HV_TRANS_CACHE_FORMAT, sizeof HV_TRANS_CACHE_FORMAT - 1);
    unsigned char word[4];
    for (size_t i = 0; i < nknobs; i++) {
        put_u32(word, (uint32_t)(knobs ? knobs[i] : 0));
        h = hv_trans_cache_hash(word, sizeof word) ^ (h * UINT64_C(0x100000001b3));
    }
    if (extra && extralen) h = hv_trans_cache_hash(extra, extralen) ^ (h * UINT64_C(0x100000001b3));
    return h;
}

/* Where a blob goes in the file: grouped by guest page, then by VA. A load maps the arena, so the
   plans a page shares should be one fault apart rather than 20 MB, and before this they came out in
   the order they were translated -- a process's code pages interleaved with everything else. */
struct blob_order {
    uint64_t page, va;
    uint32_t idx;
    uint32_t old_off, len;
};

static int blob_order_cmp(const void *a, const void *b) {
    const struct blob_order *x = a, *y = b;
    if (x->page != y->page) return x->page < y->page ? -1 : 1;
    if (x->va != y->va) return x->va < y->va ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

/* The plan blobs are copied out under the lock and written after it is released: a 24 MB write to
   flash on the CPU that is placing blocks would be a hitch the guest can see, and while an eviction
   moves the arena a read of it without the lock would see a plan twice or in halves. */
int hv_trans_cache_dump(HvTransCache *c, const char *path) {
    if (!c || !path || !*path) return -1;
    if (!c->entries && c->count) return -1;
    pthread_mutex_lock(&c->lock);
    size_t count = c->count, arena_len = c->arena_len;
    uint64_t fingerprint = c->fingerprint;
    HvTransCacheEntry *entries = count ? malloc(count * sizeof *entries) : NULL;
    unsigned char *arena = arena_len ? malloc(arena_len) : NULL;
    if ((count && !entries) || (arena_len && !arena)) {
        pthread_mutex_unlock(&c->lock);
        free(entries);
        free(arena);
        return -1;
    }
    struct blob_order *order = count ? malloc(count * sizeof *order) : NULL;
    if (count && !order) {
        pthread_mutex_unlock(&c->lock);
        free(entries);
        free(arena);
        return -1;
    }
    if (count) memcpy(entries, c->entries, count * sizeof *entries);
    if (arena_len) memcpy(arena, c->arena, arena_len);
    pthread_mutex_unlock(&c->lock);
    size_t written_len = 0;
    for (size_t i = 0; i < count; i++) {
        const HvTransCacheEntry *e = &entries[i];
        order[i].page = e->pa >> PLAN_PAGE_BITS;
        order[i].va = e->va;
        order[i].idx = (uint32_t)i;
        order[i].old_off = e->plan_off;
        order[i].len = e->plan_len;
    }
    if (count) qsort(order, count, sizeof *order, blob_order_cmp);
    /* The entry table keeps its order; only the blobs move, so each entry's plan_off is rewritten
       to where its blob will be written. */
    for (size_t k = 0; k < count; k++) {
        if (!order[k].len) continue;
        size_t at = align8(written_len);
        entries[order[k].idx].plan_off = (uint32_t)at;
        written_len = at + order[k].len;
    }
    /* Written beside the file and renamed over it: a write the process does not finish (a kill,
       jetsam, a guest panic on the way out) leaves the previous cache whole rather than truncated. */
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 5);
    if (!tmp) { free(entries); free(arena); free(order); return -1; }
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    FILE *f = fopen(tmp, "wb");
    if (!f) { free(tmp); free(entries); free(arena); free(order); return -1; }
    int ok = 1;
    unsigned char head[8], word[8];
    put_u32(head, HV_TRANS_CACHE_MAGIC);
    put_u32(head + 4, HV_TRANS_CACHE_VERSION);
    if (fwrite(head, 1, 8, f) != 8) ok = 0;
    if (ok) { put_u64(word, fingerprint); if (fwrite(word, 1, 8, f) != 8) ok = 0; }
    if (ok) { put_u64(word, (uint64_t)count); if (fwrite(word, 1, 8, f) != 8) ok = 0; }
    if (ok) { put_u64(word, (uint64_t)written_len); if (fwrite(word, 1, 8, f) != 8) ok = 0; }
    for (size_t i = 0; ok && i < count; i++) {
        const HvTransCacheEntry *e = &entries[i];
        unsigned char rec[40];
        memset(rec, 0, sizeof rec);
        put_u64(rec + 0, e->va);
        put_u64(rec + 8, e->pa);
        put_u64(rec + 16, e->hash);
        put_u32(rec + 24, e->flags);
        put_u32(rec + 28, e->plan_off);
        put_u32(rec + 32, e->plan_len);
        rec[36] = e->ninsns;
        if (fwrite(rec, 1, sizeof rec, f) != sizeof rec) { ok = 0; break; }
    }
    /* The blobs, in the grouped order: the gap before each one is at most 7 bytes of alignment. */
    size_t written = 0;
    for (size_t k = 0; ok && k < count; k++) {
        if (!order[k].len) continue;
        size_t at = entries[order[k].idx].plan_off;
        for (; written < at; written++)
            if (fputc(0, f) == EOF) { ok = 0; break; }
        if (!ok) break;
        if (fwrite(arena + order[k].old_off, 1, order[k].len, f) != order[k].len) { ok = 0; break; }
        written = at + order[k].len;
    }
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) unlink(tmp);
    free(tmp);
    free(entries);
    free(arena);
    free(order);
    return ok ? 0 : -1;
}

int hv_trans_cache_load(HvTransCache *c, const char *path) {
    if (!c || !path || !*path) return -1;
    /* A dump that was killed mid-write leaves its half beside the file; it is never read, so it is
       only wasted space, and picking it up here keeps a device from carrying 24 MB of it for ever. */
    {
        size_t plen = strlen(path);
        char *tmp = malloc(plen + 5);
        if (tmp) {
            memcpy(tmp, path, plen);
            memcpy(tmp + plen, ".tmp", 5);
            unlink(tmp);
            free(tmp);
        }
    }
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    int ok = 1;
    unsigned char head[8], word[8];
    uint64_t fingerprint = 0, count = 0, arena_len = 0;
    if (fread(head, 1, 8, f) != 8 || get_u32(head) != HV_TRANS_CACHE_MAGIC ||
        get_u32(head + 4) != HV_TRANS_CACHE_VERSION) ok = 0;
    if (ok && (fread(word, 1, 8, f) != 8)) ok = 0;
    if (ok) fingerprint = get_u64(word);
    if (ok && (fread(word, 1, 8, f) != 8)) ok = 0;
    if (ok) count = get_u64(word);
    if (ok && (fread(word, 1, 8, f) != 8)) ok = 0;
    if (ok) arena_len = get_u64(word);
    /* A count or a plan arena larger than this build could ever write is not one of ours. */
    if (ok && (count > (1u << 20) || count * 40ull + arena_len > (256ull << 20))) ok = 0;
    if (ok && fingerprint != c->fingerprint) ok = 0;
    /* Exactly header, entries and plans, and nothing else. The length is checked here rather than
       by reading one byte past the arena, because the plans are mapped below, not read. */
    size_t arena_off = (size_t)FILE_HEADER + (size_t)count * ENTRY_BYTES;
    if (ok) {
        if (fseek(f, 0, SEEK_END) != 0) ok = 0;
        else {
            long end = ftell(f);
            if (end < 0 || (size_t)end != arena_off + (size_t)arena_len) ok = 0;
        }
    }
    HvTransCache n;
    memset(&n, 0, sizeof n);
    if (ok) {
        n.fingerprint = fingerprint;
        n.recording = c->recording;
        size_t cap = (size_t)count + (size_t)count / 8 + 256;   /* room to keep learning this boot */
        if (cap > (1u << 16)) cap = 1u << 16;
        if (cap < (size_t)count) cap = (size_t)count;
        n.entries = calloc(cap, sizeof *n.entries);
        if (!n.entries) ok = 0;
        else n.capacity = cap;
        if (ok && fseek(f, (long)FILE_HEADER, SEEK_SET) != 0) ok = 0;
    }
    for (size_t i = 0; ok && i < (size_t)count; i++) {
        unsigned char rec[40];
        HvTransCacheEntry *e = &n.entries[i];
        if (fread(rec, 1, sizeof rec, f) != sizeof rec) { ok = 0; break; }
        e->va = get_u64(rec + 0);
        e->pa = get_u64(rec + 8);
        e->hash = get_u64(rec + 16);
        e->flags = get_u32(rec + 24);
        e->plan_off = get_u32(rec + 28);
        e->plan_len = get_u32(rec + 32);
        e->ninsns = rec[36];
        if (e->plan_len == 0) continue;
        if (e->plan_len > HV_TRANS_CACHE_MAX_PLAN || (size_t)e->plan_off + e->plan_len > arena_len) { ok = 0; break; }
    }
    if (ok) {
        size_t want = c->arena_capacity;   /* the room this boot asked for */
        if (arena_len && (size_t)arena_len >= want) {
            /* The file holds at least what this boot keeps: map it, entries and plans together, and
               read none of it. A plan is a fault into the file's own page when it is replayed, and
               a page that makes room has to move is copied once (MAP_PRIVATE). */
            void *base = mmap(NULL, arena_off + (size_t)arena_len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(f), 0);
            if (base == MAP_FAILED) ok = 0;
            else {
                n.map_base = base;
                n.map_len = arena_off + (size_t)arena_len;
                n.mapped = 1;
                n.arena = (unsigned char *)base + arena_off;
                n.arena_capacity = (size_t)arena_len;
            }
        } else if (want) {
            /* A smaller file, or none at all, goes into the arena this boot configured: a boot that
               asks for 24 MB keeps recording into 24 MB instead of the few megabytes the file holds. */
            n.arena = calloc(want, 1);
            if (!n.arena) ok = 0;
            else {
                n.arena_capacity = want;
                if (arena_len && fread(n.arena, 1, (size_t)arena_len, f) != (size_t)arena_len) ok = 0;
            }
        }
    }
    if (ok) n.count = (size_t)count;
    n.arena_len = (size_t)arena_len;
    /* Every plan must parse: one that does not means the file is not one of ours. */
    for (size_t i = 0; ok && i < n.count; i++) {
        if (!n.entries[i].plan_len) continue;
        HvTransCachePlan p;
        if (parse_plan(n.arena + n.entries[i].plan_off, n.entries[i].plan_len, &p) != 0) ok = 0;
    }
    fclose(f);
    if (ok && hv_trans_cache_index(&n) != 0) ok = 0;   /* nothing is placed at load time: the index is all */
    if (!ok) {
        free(n.entries);
        if (n.map_base) munmap(n.map_base, n.map_len);
        else free(n.arena);
        free(n.index);
        hv_trans_cache_reset(c);
        return -1;
    }
    /* Commit into c, keeping its lock and its recording flag: those belong to this run, not to the
       file that was just read. */
    free(c->entries);
    release_arena(c);
    free(c->index);
    c->entries = n.entries;
    c->capacity = n.capacity;
    c->count = n.count;
    c->arena = n.arena;
    c->arena_capacity = n.arena_capacity;
    c->arena_len = n.arena_len;
    c->map_base = n.map_base;
    c->map_len = n.map_len;
    c->mapped = n.mapped;
    c->index = n.index;
    c->index_size = n.index_size;
    c->fingerprint = n.fingerprint;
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
    return env_first(names, 2);
}

const char *hv_trans_cache_load_env(void) {
    static const char *names[] = { "HV_TRANS_CACHE_LOAD", "HV_TRANS_CACHE" };
    return env_first(names, 2);
}

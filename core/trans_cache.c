#include "trans_cache.h"

#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* The guest page whose plans a dump keeps together (core/machine.h HV_TLB_PAGE_BITS, 16 KB). It
   only decides the order blobs are written in; a plan's own offsets are what read it back. */
#define PLAN_PAGE_BITS 14u
#define FILE_HEADER     32u   /* magic+version, fingerprint, count, arena length */
#define ENTRY_BYTES     48u   /* va, pa, hash, flags, plan offsets, ninsns, used, the recording boot's text anchor */

/* The format is written by hand, little-endian, fixed-width: no host pointers, no padding from
   the compiler, and the same bytes from the iOS build and the Mac bench. A plan blob is laid out
   by plan_bytes() and read back by parse_plan(), which both use the same offsets: 16 bytes of
   counts and flags, npool kind bytes, then (8-aligned) the pool, the hot words, the cold words,
   6-byte cross-part branches and (8-aligned) 24-byte exits. The site, link and count widths are
   the emitter's own limits (MAX_WORDS 16384, MAX_OOL 1024); the old 28-byte header, 12-byte link
   and 32-byte site cost every one of the millions of plans in a macOS boot enough to matter. */

#define PLAN_HEADER 16u

/* ---- The spill file: what making room drops, kept instead of lost ------------------------------

   The arena is what one boot keeps in RAM (1.5 GB by default, or the code cache's own size above
   1.5 GB; core/machine.c), and the code cache is 1 GB by default: a boot drops millions of blocks at
   the ring's segment boundaries, and the arena holds only part of their plans. So every plan it
   drops is appended to a file instead, and a replay that misses the arena asks that file before it
   decodes anything. A block that comes back is
   then placed -- patched, chained, given a slot -- without one guest instruction being decoded or one
   word emitted.

   The file is a fixed size ring: a page of header, a directory, then the records. A record is the
   entry's key and hash, its length, and the plan blob exactly as the arena holds it, so a hit is a
   parse of the mapping and a copy, never an allocation. The directory is a mapped open-addressing
   table of 16-byte slots -- the key's low 32 bits, the record's offset, and the stamp it was written
   with. A record overwritten by the ring changes its stamp, so a slot that still names its old offset
   can never hand back another block's plan: the lookup compares the stamp, the VA, the PA, the flags
   and the guest bytes' hash, and refuses what does not match.

   Nothing is read when it is opened and nothing is rewritten when a plan goes in: the mapping is
   MAP_SHARED, so a record costs a copy into a page and a slot costs a few bytes, and the kernel writes
   them back. A plan is written once in the boot that drops it. That is what makes a file the size of
   the code cache affordable to keep, which a file rewritten whole (the snapshot dump) is not. */

#define SPILL_HEADER 4096u   /* magic+version, fingerprint, slots, data start and end, at, stamp */
#define SPILL_SLOT   16u     /* key32, record offset / 8, stamp, unused */
#define SPILL_REC    56u     /* stamp, ninsns, flags, blob length, va, pa, hash, the recording boot's text anchor, the record's own sum; then the blob */
#define SPILL_PROBES 64      /* slots a lookup or an insert walks before it gives up */

struct HvTransSpill {
    unsigned char *base;
    size_t len;
    uint64_t data_off, data_end;  /* the ring's bytes, both page-aligned */
    uint64_t slots;               /* a power of two */
    uint64_t at;                  /* where the next record goes */
    uint64_t sync_lo, sync_hi;    /* the record range written since the last msync */
    uint64_t dirty;               /* written since the pages were last given back: the app's memory limit counts them */
    uint64_t rel_lo, rel_hi;      /* the record range written since then too, 0 when none: that is what is given back */
    uint32_t stamp;
    uint32_t unsynced;            /* records appended since the last spill_sync (direct puts sync every 256) */
    int fd;
};

/* The content-addressed view's chain bound: a block key usually holds one plan, and past this
   many variants for one (VA, flags) the rest are ignored and the block is translated as usual.
   (The dump still groups blobs by 16 KB guest page, the order a boot's plans are written in.) */
#define HV_TC_PAGE_PROBES 128u

static int spill_add(HvTransCache *c, const HvTransCacheEntry *e, const unsigned char *blob, size_t len);
static void spill_sync(HvTransCache *c);
static int spill_find(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                      const uint32_t *code, uint32_t avail, int any_pa, uint64_t anchor,
                      HvTransCachePlan *out, uint64_t *found_pa,
                      HvTransCacheEntry *found);

static void put_u16(unsigned char *p, uint16_t v) {
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)(v >> 8);
}

static void put_u32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xff);
    p[1] = (unsigned char)((v >> 8) & 0xff);
    p[2] = (unsigned char)((v >> 16) & 0xff);
    p[3] = (unsigned char)((v >> 24) & 0xff);
}

static void put_u64(unsigned char *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)((v >> (i * 8)) & 0xff);
}

static uint16_t get_u16(const unsigned char *p) {
    return (uint16_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8));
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
    n += (size_t)nrel * sizeof(HvTransCacheRel);
    n = align8(n) + (size_t)nsite * sizeof(HvTransCacheSite);
    return n;
}

/* The largest plan this format can hold: what the emitter's own buffers allow. A flat plan (HV_K2, one part)
   has its pool inside its hot words: pool_at counts into nhot, not ncold (which is 0), so the check is on the
   part the pool follows. */
static int plan_counts_ok(const HvTransCachePlan *p) {
    return p->nhot <= HV_TRANS_CACHE_MAX_WORDS && p->ncold <= HV_TRANS_CACHE_MAX_WORDS &&
           p->pool_at <= (p->flat ? p->nhot : p->ncold) && p->npool <= HV_TRANS_CACHE_MAX_POOL &&
           p->nrel <= HV_TRANS_CACHE_MAX_RELS && p->nsite <= HV_TRANS_CACHE_MAX_SITES && p->flat <= 1;
}

/* One plan's bytes, in the layout parse_plan reads back. Both sides of the format call this (record_plan's
   arena path, and the spill's direct put for a plan the arena's gate did not keep), so the two cannot
   drift apart. `b` holds plan_bytes(...) bytes. */
static void plan_write(unsigned char *b, const HvTransCachePlan *p) {
    put_u16(b + 0, (uint16_t)p->nhot);
    put_u16(b + 2, (uint16_t)p->ncold);
    put_u16(b + 4, (uint16_t)p->pool_at);
    put_u16(b + 6, (uint16_t)p->npool);
    put_u16(b + 8, (uint16_t)p->nrel);
    put_u16(b + 10, (uint16_t)p->nsite);
    put_u32(b + 12, p->flat);
    if (p->npool) memcpy(b + PLAN_HEADER, p->kinds, p->npool);
    unsigned char *q = b + align8(PLAN_HEADER + p->npool);
    for (uint32_t k = 0; k < p->npool; k++, q += 8) put_u64(q, p->pool[k]);
    for (uint32_t k = 0; k < p->nhot; k++, q += 4) put_u32(q, p->hot[k]);
    for (uint32_t k = 0; k < p->pool_at; k++, q += 4) put_u32(q, p->cold[k]);
    for (uint32_t k = 0; k < p->nrel; k++, q += 6) {
        put_u16(q + 0, p->rel[k].at);
        put_u16(q + 2, p->rel[k].target);
        q[4] = p->rel[k].from_cold;
        q[5] = 0;
    }
    q = b + align8((size_t)(q - b));
    for (uint32_t k = 0; k < p->nsite; k++, q += 24) {
        put_u64(q + 0, p->site[k].target);
        put_u32(q + 8, p->site[k].slot == HV_TC_SITE_UNIT ? HV_TC_SITE_UNIT : 0); /* a slot number is one run's; a unit link keeps its marker */
        put_u16(q + 12, p->site[k].at);
        put_u16(q + 14, p->site[k].stub);
        put_u16(q + 16, p->site[k].cond_at);
        q[18] = p->site[k].flags;
        q[19] = p->site[k].cold;
        q[20] = p->site[k].stub_cold;
        q[21] = p->site[k].has_cond;
        q[22] = p->site[k].patched;
        q[23] = 0;
    }
}

/* The arena's free map works in these units: eight bytes, which is the grain a plan is laid out at
   (plan_bytes is a multiple of eight and a dump packs blobs at align8 offsets), so a unit never
   straddles two plans and a plan's bytes are exactly the bits it gives back. */
#define HV_TC_UNIT 8u

static size_t map_words(const HvTransCache *c) { return (c->map_units + 63u) / 64u; }

/* The exact-size free lists that sit over the free map. A run of free arena units is a record on
   one list per exact size (its units), and the summary's bit for that size says the list is not
   empty: a plan asks for its own size and gets a run in O(1), else the next non-empty size above
   it is split. A map scan per plan under the cache's lock is what collapsed a boot after its first
   turn-over: free_map was 24 MB for the 1.5 GB arena and every translation after it searched the
   map bit by bit while every other CPU waited on the lock. Adjacent runs are merged on the give
   path through a boundary table (start and end unit -> record), kept beside the records so no
   arena page is written to free a plan; a mark given only to the bit map (a test) is still found
   by the scan below when free_units != free_tracked. */
#define HV_TC_MAX_UNITS (HV_TRANS_CACHE_MAX_PLAN / HV_TC_UNIT)
#define HV_TC_BUCKETS (HV_TC_MAX_UNITS + 1u)
#define HV_TC_SUMMARY_WORDS ((HV_TC_BUCKETS + 63u) / 64u)
#define HV_TC_BMAP_END 0x80000000u
#define HV_TC_BMAP_IDX 0x7fffffffu

struct tc_free_rec {
    uint32_t start;       /* first unit */
    uint32_t units;       /* exact size, and its bucket; 0 when the slot is on free_head */
    uint32_t next, prev;  /* the bucket's list, record index + 1 */
};

struct tc_free_map {
    uint32_t *head;       /* one list per exact size in units, record index + 1 */
    uint64_t *summary;    /* bit per size: head[size] is not empty */
    struct tc_free_rec *rec;
    size_t n, cap;        /* slots used so far; dead ones are on free_head (record index + 1) */
    uint32_t free_head;
    uint32_t *bmap;       /* open addressing: a run's start and end unit -> its record */
    size_t bcap;          /* a power of two, 0 until the first record */
    size_t live;          /* records on the lists */
};

static struct tc_free_map *free_map_of(HvTransCache *c) { return (struct tc_free_map *)c->free_alloc; }

static struct tc_free_map *free_map_state(HvTransCache *c) {
    struct tc_free_map *s = free_map_of(c);
    if (s) return s;
    s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->head = calloc(HV_TC_BUCKETS, sizeof *s->head);
    s->summary = calloc(HV_TC_SUMMARY_WORDS, sizeof *s->summary);
    if (!s->head || !s->summary) {
        free(s->head);
        free(s->summary);
        free(s);
        return NULL;
    }
    c->free_alloc = s;
    return s;
}

/* Forget every free run the lists hold: the map is packed or replaced, so nothing is in them. */
static void free_map_clear(HvTransCache *c) {
    struct tc_free_map *s = free_map_of(c);
    c->free_tracked = 0;
    if (!s) return;
    if (s->n) memset(s->head, 0, HV_TC_BUCKETS * sizeof *s->head);
    memset(s->summary, 0, HV_TC_SUMMARY_WORDS * sizeof *s->summary);
    if (s->bmap) memset(s->bmap, 0, s->bcap * sizeof *s->bmap);
    s->n = 0;
    s->live = 0;
    s->free_head = 0;
}

static void free_map_release(HvTransCache *c) {
    struct tc_free_map *s = free_map_of(c);
    if (!s) return;
    free(s->head);
    free(s->summary);
    free(s->rec);
    free(s->bmap);
    free(s);
    c->free_alloc = NULL;
    c->free_tracked = 0;
}

static size_t tc_bmap_hash(uint32_t off, int end, size_t cap) {
    uint64_t x = ((uint64_t)off << 1) | (uint64_t)(end ? 1u : 0u);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    return (size_t)x & (cap - 1);
}

static uint32_t tc_bmap_key(const struct tc_free_map *s, uint32_t e) {
    const struct tc_free_rec *r = &s->rec[(e & HV_TC_BMAP_IDX) - 1];
    return (e & HV_TC_BMAP_END) ? r->start + r->units : r->start;
}

static void tc_bmap_place(struct tc_free_map *s, uint32_t e) {
    if (!s->bmap || !s->bcap) return;
    size_t mask = s->bcap - 1;
    size_t i = tc_bmap_hash(tc_bmap_key(s, e), (e & HV_TC_BMAP_END) != 0, s->bcap);
    for (size_t k = 0; k < s->bcap; k++, i = (i + 1) & mask)
        if (!s->bmap[i]) {
            s->bmap[i] = e;
            return;
        }
}

static int tc_bmap_rehash(struct tc_free_map *s, size_t cap) {
    uint32_t *nw = calloc(cap, sizeof *nw);
    if (!nw) return -1;
    uint32_t *old = s->bmap;
    size_t oldcap = s->bcap;
    s->bmap = nw;
    s->bcap = cap;
    if (old) {
        for (size_t i = 0; i < oldcap; i++)
            if (old[i]) tc_bmap_place(s, old[i]);
        free(old);
    }
    return 0;
}

static uint32_t tc_bmap_find(const struct tc_free_map *s, uint32_t off, int end) {
    if (!s->bmap || !s->bcap) return 0;
    size_t mask = s->bcap - 1;
    size_t i = tc_bmap_hash(off, end, s->bcap);
    for (size_t k = 0; k < s->bcap; k++, i = (i + 1) & mask) {
        uint32_t e = s->bmap[i];
        if (!e) return 0;
        if (((e & HV_TC_BMAP_END) != 0) == (end != 0) && tc_bmap_key(s, e) == off)
            return e & HV_TC_BMAP_IDX;
    }
    return 0;
}

static void tc_bmap_erase_key(struct tc_free_map *s, uint32_t off, int end) {
    if (!s->bmap || !s->bcap) return;
    size_t mask = s->bcap - 1;
    size_t i = tc_bmap_hash(off, end, s->bcap);
    size_t k = 0;
    for (; k < s->bcap; k++, i = (i + 1) & mask) {
        uint32_t e = s->bmap[i];
        if (!e) return;
        if (((e & HV_TC_BMAP_END) != 0) == (end != 0) && tc_bmap_key(s, e) == off) break;
    }
    if (k == s->bcap) return;
    /* Backward shift: the slot after an empty one is only moved if the empty slot lies on its
       probe path, so no tombstones accumulate. */
    size_t hole = i, j = (i + 1) & mask;
    while (s->bmap[j]) {
        uint32_t e = s->bmap[j];
        size_t home = tc_bmap_hash(tc_bmap_key(s, e), (e & HV_TC_BMAP_END) != 0, s->bcap);
        if (((hole - home) & mask) < ((j - home) & mask)) {
            s->bmap[hole] = e;
            hole = j;
        }
        j = (j + 1) & mask;
    }
    s->bmap[hole] = 0;
}

static void tc_bmap_insert(struct tc_free_map *s, uint32_t i) {
    tc_bmap_place(s, i);
    tc_bmap_place(s, i | HV_TC_BMAP_END);
}

static void tc_bmap_erase(struct tc_free_map *s, uint32_t i) {
    const struct tc_free_rec *r = &s->rec[i - 1];
    tc_bmap_erase_key(s, r->start, 0);
    tc_bmap_erase_key(s, r->start + r->units, 1);
}

static uint32_t tc_rec_new(struct tc_free_map *s) {
    if (s->bcap == 0 || (s->live + 1) * 4 > s->bcap) {
        size_t nc = 1024;
        while (nc < (s->live + 1) * 4 && nc < (size_t)1 << 28) nc <<= 1;
        (void)tc_bmap_rehash(s, nc);   /* no table means no merging; the lists still answer */
    }
    if (s->free_head) {
        uint32_t i = s->free_head;
        s->free_head = s->rec[i - 1].next;
        s->live++;
        return i;
    }
    if (s->n >= HV_TC_BMAP_IDX) return 0;
    if (s->n == s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 1024;
        if (nc > HV_TC_BMAP_IDX) nc = HV_TC_BMAP_IDX;
        struct tc_free_rec *p = realloc(s->rec, nc * sizeof *p);
        if (!p) return 0;
        s->rec = p;
        s->cap = nc;
    }
    s->n++;
    s->live++;
    return (uint32_t)s->n;
}

static void tc_rec_put(struct tc_free_map *s, uint32_t i) {
    struct tc_free_rec *r = &s->rec[i - 1];
    r->units = 0;
    r->next = s->free_head;
    r->prev = 0;
    s->free_head = i;
    s->live--;
}

static void tc_bucket_add(struct tc_free_map *s, uint32_t i) {
    struct tc_free_rec *r = &s->rec[i - 1];
    uint32_t b = r->units;
    r->prev = 0;
    r->next = s->head[b];
    if (s->head[b]) s->rec[s->head[b] - 1].prev = i;
    s->head[b] = i;
    s->summary[b >> 6] |= UINT64_C(1) << (b & 63);
}

static void tc_bucket_remove(struct tc_free_map *s, uint32_t i) {
    struct tc_free_rec *r = &s->rec[i - 1];
    uint32_t b = r->units;
    if (r->prev) s->rec[r->prev - 1].next = r->next;
    else s->head[b] = r->next;
    if (r->next) s->rec[r->next - 1].prev = r->prev;
    if (!s->head[b]) s->summary[b >> 6] &= ~(UINT64_C(1) << (b & 63));
    r->next = r->prev = 0;
}

/* The lowest non-empty size at or above `from`, or 0. */
static size_t tc_size_at_or_above(const struct tc_free_map *s, size_t from) {
    if (from >= HV_TC_BUCKETS) return 0;
    size_t w = from >> 6;
    uint64_t bits = s->summary[w] & (~0ull << (from & 63));
    for (;;) {
        if (bits) {
            size_t b = (w << 6) + (size_t)__builtin_ctzll(bits);
            return b < HV_TC_BUCKETS ? b : 0;
        }
        if (++w >= HV_TC_SUMMARY_WORDS) return 0;
        bits = s->summary[w];
    }
}

static int map_bit_free(const HvTransCache *c, size_t unit) {
    return (int)((c->free_map[unit >> 6] >> (unit & 63)) & 1u);
}

/* A map that claims a unit of free arena must be able to set its bit: a cache with too little arena
   for one unit has none. */
static int map_open(HvTransCache *c, size_t arena_capacity) {
    c->map_units = arena_capacity / HV_TC_UNIT;
    c->free_map = NULL;
    c->free_units = 0;
    c->map_cursor = 0;
    if (!c->map_units) return 0;
    size_t words = (c->map_units + 63u) / 64u;
    c->free_map = calloc(words, sizeof *c->free_map);   /* all zero: every unit is held to start with */
    return c->free_map ? 0 : -1;
}

int hv_trans_cache_init(HvTransCache *c, size_t capacity, size_t arena_capacity) {
    if (!c) return -1;
    memset(c, 0, sizeof *c);
    pthread_mutex_init(&c->lock, NULL);
    {
        const char *g = getenv("HV_TRANS_WARM_PCT");
        c->warm_pct = g ? atoi(g) : 90;
        if (c->warm_pct < 5) c->warm_pct = 5;
        if (c->warm_pct > 100) c->warm_pct = 100;
    }
    if (capacity) {
        c->entries = calloc(capacity, sizeof *c->entries);
        c->used_bits = calloc((capacity + 63u) / 64u, sizeof *c->used_bits);
        if (!c->entries || !c->used_bits) {
            free(c->entries);
            free(c->used_bits);
            return -1;
        }
        c->capacity = capacity;
        c->used_words = (capacity + 63u) / 64u;
    }
    if (arena_capacity) {
        c->arena = calloc(arena_capacity, 1);
        if (!c->arena || map_open(c, arena_capacity) != 0) {
            free(c->arena);
            free(c->free_map);
            free(c->entries);
            free(c->used_bits);
            memset(c, 0, sizeof *c);
            return -1;
        }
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
    hv_trans_cache_spill_close(c);
    free(c->entries);
    free(c->used_bits);
    release_arena(c);
    free(c->index);
    free(c->content);
    free(c->content_next);
    free(c->hot_seen);
    free(c->free_map);
    free_map_release(c);
    memset(c, 0, sizeof *c);
}

/* Clear the rate-limited hot-seen filter. Other CPUs set bits with atomic ORs while placement
   runs (hv_trans_cache_hot is lock-free once the bitmap exists), so the clear uses atomic
   stores: a bit set while this runs may be lost, which only costs a plan kept or not. */
static void hot_clear(HvTransCache *c) {
    uint64_t *h = __atomic_load_n(&c->hot_seen, __ATOMIC_ACQUIRE);
    if (!h) return;
    size_t words = c->hot_bits / 64;
    for (size_t w = 0; w < words; w++) __atomic_store_n(&h[w], 0, __ATOMIC_RELAXED);
}

void hv_trans_cache_reset(HvTransCache *c) {
    if (!c) return;
    c->count = 0;
    c->tombstones = 0;
    c->change_epoch++;
    if (c->used_bits) memset(c->used_bits, 0, c->used_words * sizeof *c->used_bits);
    c->arena_len = 0;
    c->arena_live = 0;
    if (c->free_map) memset(c->free_map, 0, map_words(c) * sizeof *c->free_map);
    c->free_units = 0;
    c->map_cursor = 0;
    free_map_clear(c);
    free(c->index);
    c->index = NULL;
    c->index_size = 0;
    free(c->content);
    c->content = NULL;
    c->content_size = 0;
    free(c->content_next);
    c->content_next = NULL;
    c->index_next_size = 0;
    hot_clear(c);
    c->warm = 0;   /* an emptied arena is cold again: the next boot fills it */
    c->loaded_warm = 0;
    c->loaded_plans = 0;
    c->loaded_bytes = 0;
    c->anchor = 0; /* and no slide is known: the next boot's own lands when its kernel does */
    c->content_legacy = 0;
}

static uint64_t key_of(uint64_t va, uint64_t pa, uint32_t flags);
static uint64_t entry_iv(const HvTransCacheEntry *e);
static int index_reset(HvTransCache *c);
static void index_insert_at(HvTransCache *c, size_t i);

/* A plan a turn-over dropped while the entry table had room: the entry stays, plan-less, and
   keeps its key. plan_off names no arena offset then -- every real offset is below the arena's
   length, which a 32-bit plan_off bounds under 4 GB -- so this value marks one. */
#define HV_TC_DEAD_OFF 0xffffffffu

static inline int entry_dead(const HvTransCacheEntry *e) {
    return e->plan_len == 0 && e->plan_off == HV_TC_DEAD_OFF;
}

/* The content table's key for a block: the in-page address, which space it is in (anchored or not),
   flags, and the 24-bit fingerprint of the block's first instructions. A user mapping anchored to
   a single 16 KB page makes the invariant va - anchor just the in-page offset; a mapping whose
   anchor is a run whose base moves as pages fault in gave every block an anchor the next boot
   could not reproduce, so a plan recorded under the old base was not found at the new one even
   though the bytes and their offset in the page were the same. The page offset does not depend
   on the anchor's base (a mapping slides as one piece, and every slide is a multiple of the page),
   so the content lookup now keys on it and the caller's slide is the block's VA less the plan's.
   A plan with no fingerprint (0) keeps the old fingerprint-less key and lookups fall back to it. */
static uint64_t content_key(uint64_t va, int space, uint32_t flags, uint32_t fp) {
    uint64_t off = va & ((1ull << PLAN_PAGE_BITS) - 1u);
    uint64_t key = key_of(off, (uint64_t)(space != 0), flags);
    if (fp) key ^= (uint64_t)fp * UINT64_C(0x9e3779b97f4a7c15);
    return key;
}

/* The slot of the content table that names this exact block key (the in-page address, which
   space it is in -- anchored or not -- and flags, plus the fingerprint): the first empty slot
   when the key has no slot yet, or the slot that holds it. `ctable` holds the head of each key's
   chain as an entry number + 1, and `entries` are where those heads are read from. It used to be
   keyed by the 16 KB page, so a lookup for one block walked every other block's plan on that page
   (up to 128 entries, each a random line of the entries array, under the cache lock); then by
   the anchor-relative address, which a mapping's faulting order could change from boot to boot.
   The chain is still verified by the bytes' hash in the walk below. */
static size_t content_slot(const uint32_t *ctable, size_t csize, const HvTransCacheEntry *entries,
                           uint64_t va, int space, uint32_t flags, uint32_t fp) {
    size_t mask = csize - 1;
    uint64_t poff = va & ((1ull << PLAN_PAGE_BITS) - 1u);
    size_t slot = content_key(va, space, flags, fp) & mask;
    for (size_t probe = 0; probe < csize; probe++) {
        uint32_t head = ctable[slot];
        if (!head) return slot;
        const HvTransCacheEntry *e = &entries[head - 1];
        if ((e->anchor != 0) == (space != 0) && e->flags == flags &&
            (e->va & ((1ull << PLAN_PAGE_BITS) - 1u)) == poff && hv_trans_cache_entry_fp(e) == fp) return slot;
        slot = (slot + 1) & mask;
    }
    return (size_t)-1;
}

void hv_trans_cache_set_used(HvTransCache *c, size_t i, int used) {
    if (!c || !c->used_bits || (i >> 6) >= c->used_words) return;
    uint64_t *w = &c->used_bits[i >> 6];
    uint64_t bit = UINT64_C(1) << (i & 63);
    int was = (int)((*w & bit) != 0);
    if (used) *w |= bit;
    else *w &= ~bit;
    /* The mark is written to the file (the top bit of plan_len) and decides what the next boot's
       first turn-over keeps: a save after it must not be skipped as unchanged. */
    if (was != (used != 0)) c->change_epoch++;
}

int hv_trans_cache_used(const HvTransCache *c, size_t i) {
    if (!c || !c->used_bits || (i >> 6) >= c->used_words) return 0;
    return (int)((c->used_bits[i >> 6] >> (i & 63)) & 1);
}

int hv_trans_cache_add(HvTransCache *c, const HvTransCacheEntry *e) {
    if (!c || !e) return -1;
    pthread_mutex_lock(&c->lock);
    int rc = -1;
    if (c->count < c->capacity) {
        c->entries[c->count] = *e;
        c->entries[c->count].plan_off = 0;
        c->entries[c->count].plan_len = 0;
        hv_trans_cache_set_used(c, c->count, 0);
        c->count++;
        rc = 0;
    }
    pthread_mutex_unlock(&c->lock);
    return rc;
}

/* Whether the plans making room drops are appended to the ring, HV_SPILL_DROPS. Off unless asked,
   because the boot of build 7f4c466faa98 says what that costs and what it buys. It wrote 1538211
   plans to the ring, of which only the gate's cold ones were 64 MB (about 100k): 1.4M were the
   arena's drops, ~900 MB of flash during one boot, and they are written where making room runs,
   with the cache's lock held -- the `making room took` lines of that boot are 2600, 3827, 2312,
   1914, 1596 and 1479 ms, and the ones that took 108 ms are the same turn-over with less behind it.
   What it bought: 963730 replays, each of a plan used once, against some 30M blocks the boot
   translated -- about 3% of the work for the stall and the flash. The ring still keeps what the
   recording gate appends (bounded by HV_TRANS_COLD_MB), and what an earlier boot left in it is
   still reachable: nothing is written over until the ring wraps. HV_SPILL_DROPS=1 (or on) restores
   the old behaviour for a boot that would rather have the replays. */
static int spill_drops(void) {
    const char *v = getenv("HV_SPILL_DROPS");   /* a turn-over is rare: read it, do not cache it */
    return v && (v[0] == '1' || v[0] == 'o' || v[0] == 'O' || v[0] == 'y' || v[0] == 'Y');
}

/* Whether the packing pass runs when no free run is the size of the plan that is waiting,
   HV_TRANS_CACHE_PACK. Off unless asked. The pass moves the whole live arena under the cache's lock,
   and on a device it moves it by faulting: the log of 2026-12-22 (build 0929f69c968d) paid
   `packed a scattered arena in 3067 ms (192352 entries, 111.1 MB held)` once, and 25 and 27 ms twice
   after, for the same 111 MB. A plan that finds no run is worth a re-translation the next time its
   block runs; three seconds of every guest CPU parked on this lock is not. The exact-size lists
   answer any run they hold; what reaches the pass is the plan whose size no free run anywhere holds.
   HV_TRANS_CACHE_PACK=1 (or on) restores it. */
static int pack_on(void) {
    const char *v = getenv("HV_TRANS_CACHE_PACK");   /* the failed-take path only: read it, do not cache it */
    return v && (v[0] == '1' || v[0] == 'o' || v[0] == 'O' || v[0] == 'y' || v[0] == 'Y');
}

/* Make room for one more plan of `need` bytes, with the lock held. A cache that loaded a full file
   used to stop recording on its first miss and keep that first boot's plans for ever. Instead the
   oldest plans go: first the ones nothing has asked for since the last turn-over, and only if that
   cannot free enough, the oldest of the rest. The marks are spent by the turn-over that honoured
   them: what came back since the last one is what this one keeps, and it is asked for again before
   the next one keeps it a second time. A mark set once and never cleared would leave nothing but
   plans that had never come back for the first pass to drop.

   What a drop costs is a bit in the turn-over's scratch and, afterwards, the bits of the bytes it
   held (see arena_give_locked): the surviving plans keep the offsets they were written at, so the
   arena is not read or written here at all -- only the entry table, which is what stays in one
   piece, and the index, which names entry numbers and is built in step with the table's move (the
   survivors are hot in the cache lines the memmove just wrote, so the rebuild's second read of the
   whole table is not paid). It used to compact the arena in place: every surviving plan above the
   hole moved down, three quarters of 256 MB, on a single thread holding this lock, over pages the
   memory compressor had taken -- `making room took 8746 ms (... move 8743 ms)` in the log of
   2026-12-23, with blocks/s 0 through the window and nine guest CPUs waiting for the lock. A
   plan's bytes are only ever read now by a replay and by a dump. */
/* Where a plan that is no longer wanted used to be, one bit per unit of arena: 1 when no plan holds
   those bytes. A dropped plan sets its bits, and the holes beside it are then one run by themselves,
   so nothing is sorted, merged or moved (HV_TC_UNIT, at the top of this file). */

/* A survivor, for the one path that still packs the arena (compact_locked). */
struct tc_move {
    uint32_t off, idx;
};

/* A dropped plan's arena range, for freeing a turn-over's plans in coalesced runs (see
   arena_give_ranges below). */
struct tc_range {
    uint32_t off, len;
};

static void map_give_range(HvTransCache *c, size_t unit, size_t units);
static void arena_give_locked(HvTransCache *c, size_t off, size_t len);

static int tc_range_cmp(const void *a, const void *b) {
    const struct tc_range *x = a, *y = b;
    if (x->off != y->off) return x->off < y->off ? -1 : 1;
    return x->len < y->len ? -1 : x->len > y->len;
}

/* Sort by offset and merge adjacent/overlapping ranges, then give each run back in one pass. The
   turn-over drops ranges of the arena in entry order, which after any hole reuse is scattered; the
   per-plan bit clearing was the largest phase of a loaded cache's turn-over (2026-12-26 log: free
   82-100 ms of 115-137 ms for 393K plans). Radix is two 16-bit passes over uint32 offsets rather
   than qsort's comparisons; any allocation failure falls back to the per-range bit clear. */
static void arena_give_ranges(HvTransCache *c, struct tc_range *r, size_t n) {
    if (!c->free_map || !n) return;
    if (n > 1) {
        struct tc_range *tmp = malloc(n * sizeof *tmp);
        uint32_t *counts = malloc(65536u * sizeof *counts);
        if (tmp && counts) {
            for (int pass = 0; pass < 2; pass++) {
                int shift = pass * 16;
                memset(counts, 0, 65536u * sizeof *counts);
                for (size_t i = 0; i < n; i++) counts[(r[i].off >> shift) & 0xffffu]++;
                uint32_t sum = 0;
                for (uint32_t k = 0; k < 65536u; k++) {
                    uint32_t kc = counts[k];
                    counts[k] = sum;
                    sum += kc;
                }
                for (size_t i = 0; i < n; i++) tmp[counts[(r[i].off >> shift) & 0xffffu]++] = r[i];
                memcpy(r, tmp, n * sizeof *r);
            }
        } else {
            qsort(r, n, sizeof *r, tc_range_cmp);
        }
        free(tmp);
        free(counts);
    }
    size_t i = 0;
    while (i < n) {
        uint64_t end = (uint64_t)r[i].off + r[i].len;
        size_t j = i + 1;
        while (j < n && r[j].off <= end) {
            uint64_t e2 = (uint64_t)r[j].off + r[j].len;
            if (e2 > end) end = e2;
            j++;
        }
        if ((r[i].off & 7u) == 0 && ((end - r[i].off) & 7u) == 0)
            map_give_range(c, r[i].off / HV_TC_UNIT, (size_t)(end - r[i].off) / HV_TC_UNIT);
        else
            for (size_t k = i; k < j; k++) arena_give_locked(c, r[k].off, r[k].len);
        i = j;
    }
}

static int tc_move_cmp(const void *a, const void *b) {
    const struct tc_move *x = a, *y = b;
    if (x->off != y->off) return x->off < y->off ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

/* How far one allocation searches for a run before it gives up and lets making room run: 256 words
   is 128 KB of arena, and a turn-over that was going to happen anyway is cheaper than a scan of the
   whole map on the translation path. A window that finds nothing moves the cursor past itself, so
   the next look covers the next window rather than the front of the map again; a wider window
   (2 MB of arena) is tried before a turn-over while the table still has room, and the whole map
   after it. The packing pass is only asked for when the whole map holds no run of the size. */
#define HV_TC_SCAN_WORDS 256u
#define HV_TC_SCAN_WIDE 4096u

static void map_set_range(HvTransCache *c, size_t unit, size_t units) {
    size_t end = unit + units;
    size_t first = unit >> 6, last = (end - 1) >> 6;
    if (first == last) {
        size_t lo = unit & 63, hi = (end - 1) & 63;
        c->free_map[first] |= (~0ull << lo) & (~0ull >> (63 - hi));
    } else {
        c->free_map[first] |= ~0ull << (unit & 63);
        for (size_t w = first + 1; w < last; w++) c->free_map[w] = ~0ull;
        c->free_map[last] |= ~0ull >> (63 - ((end - 1) & 63));
    }
}

static void map_clear_range(HvTransCache *c, size_t unit, size_t units) {
    size_t end = unit + units;
    size_t first = unit >> 6, last = (end - 1) >> 6;
    if (first == last) {
        size_t lo = unit & 63, hi = (end - 1) & 63;
        c->free_map[first] &= ~((~0ull << lo) & (~0ull >> (63 - hi)));
    } else {
        c->free_map[first] &= ~(~0ull << (unit & 63));
        for (size_t w = first + 1; w < last; w++) c->free_map[w] = 0;
        c->free_map[last] &= ~(~0ull >> (63 - ((end - 1) & 63)));
    }
}

/* Give `len` bytes at `off` back to the arena. Word at a time: a plan is a few units, so this is a
   couple of masks per plan rather than a bit per unit. The run is merged with the free runs beside
   it (the boundary table names the record ending at its start and the one starting at its end) and
   put on its exact-size list, split at the largest plan the format can ask for (a merged turn-over
   range can be larger). A run the lists cannot hold (no memory for a record) is left to the map
   scan. */
static void map_give_range(HvTransCache *c, size_t unit, size_t units) {
    if (!c->free_map || !units) return;
    if (unit + units > c->map_units) return;   /* not this arena's bytes: nothing to give back */
    size_t start = unit, end = unit + units;
    struct tc_free_map *s = free_map_state(c);
    if (s) {
        while (start > 0 && map_bit_free(c, start - 1)) {
            uint32_t i = tc_bmap_find(s, (uint32_t)start, 1);
            if (!i) break;
            struct tc_free_rec *r = &s->rec[i - 1];
            size_t rs = r->start, ru = r->units;
            if (rs + ru != start) break;
            tc_bucket_remove(s, i);
            tc_bmap_erase(s, i);
            tc_rec_put(s, i);
            c->free_tracked -= ru;
            start = rs;
        }
        while (end < c->map_units && map_bit_free(c, end)) {
            uint32_t i = tc_bmap_find(s, (uint32_t)end, 0);
            if (!i) break;
            struct tc_free_rec *r = &s->rec[i - 1];
            size_t ru = r->units;
            if (r->start != end) break;
            tc_bucket_remove(s, i);
            tc_bmap_erase(s, i);
            tc_rec_put(s, i);
            c->free_tracked -= ru;
            end += ru;
        }
    }
    map_set_range(c, unit, units);
    c->free_units += units;
    if (!s) return;
    size_t at = start, left = end - start;
    while (left) {
        size_t part = left > HV_TC_MAX_UNITS ? HV_TC_MAX_UNITS : left;
        uint32_t i = tc_rec_new(s);
        if (!i) break;
        struct tc_free_rec *r = &s->rec[i - 1];
        r->start = (uint32_t)at;
        r->units = (uint32_t)part;
        tc_bucket_add(s, i);
        tc_bmap_insert(s, i);
        c->free_tracked += part;
        at += part;
        left -= part;
    }
}

static void arena_give_locked(HvTransCache *c, size_t off, size_t len) {
    if (!c->free_map || !len) return;
    map_give_range(c, off / HV_TC_UNIT, align8(len) / HV_TC_UNIT);
}

/* Take a run from the exact-size lists: the request's own size if there is one, else the lowest
   size above it split down. Returns 1 and the unit taken, 0 when no run the lists hold fits. */
static int free_take(HvTransCache *c, struct tc_free_map *s, size_t units, size_t *unit_at) {
    if (!units || units > HV_TC_MAX_UNITS) return 0;
    uint32_t i = s->head[units];
    if (!i) {
        size_t b = tc_size_at_or_above(s, units + 1);
        if (!b) return 0;
        i = s->head[b];
    }
    struct tc_free_rec *r = &s->rec[i - 1];
    size_t start = r->start, size = r->units;
    tc_bucket_remove(s, i);
    tc_bmap_erase(s, i);
    map_clear_range(c, start, units);
    c->free_units -= units;
    c->free_tracked -= units;
    if (size > units) {
        r->start = (uint32_t)(start + units);
        r->units = (uint32_t)(size - units);
        tc_bucket_add(s, i);
        tc_bmap_insert(s, i);
    } else {
        tc_rec_put(s, i);
    }
    c->map_cursor = start + units < c->map_units ? start + units : 0;
    *unit_at = start;
    return 1;
}

/* Take `units` consecutive free units, from the cursor onwards and round the end of the map back to
   its start. Returns 0 and the first unit, or -1. The exact-size lists answer first; the bit map
   is scanned only for units the lists do not hold (a test's marks, or a run no record fit). */
static int map_take(HvTransCache *c, size_t units, size_t *unit_at, size_t scan_words) {
    if (!c->free_map || !c->map_units || units > c->free_units) return -1;
    struct tc_free_map *s = free_map_of(c);
    if (s && c->free_tracked) {
        size_t at = 0;
        if (free_take(c, s, units, &at)) {
            *unit_at = at;
            return 0;
        }
    }
    if (c->free_units == (s ? c->free_tracked : 0)) return -1;   /* every free unit is in the lists, none fits */
    /* Free units the lists do not hold: scan the map for those, with the lists let go so a run
       that spans a tracked block and an untracked one cannot leave the block in a bucket too. */
    free_map_clear(c);
    size_t words = map_words(c), run = 0, start = 0;
    size_t limit = scan_words && scan_words < words ? scan_words : words;
    size_t begin = (c->map_cursor >> 6) % words;
    size_t turn = words - begin;   /* the word the walk wraps round at (never, when begin is 0) */
    for (size_t scanned = 0; scanned < limit; scanned++) {
        size_t w = begin + scanned;
        if (w >= words) w -= words;
        /* The word at the wrap is not next to the one before it: what is free at the map's end and at
           its start are two runs, not one. Only that one word breaks a run. */
        if (scanned == turn) run = 0;
        uint64_t bits = c->free_map[w];
        if (!bits) {
            run = 0;
            continue;
        }
        size_t base = w << 6;
        size_t maxb = c->map_units > base ? c->map_units - base : 0;
        if (maxb > 64) maxb = 64;
        if (maxb < 64) bits &= (UINT64_C(1) << maxb) - 1;
        size_t pos = 0;
        while (pos < maxb) {
            uint64_t avail = bits >> pos;
            if (!avail) {
                run = 0;
                break;
            }
            size_t z = (size_t)__builtin_ctzll(avail);
            if (z) {
                run = 0;
                pos += z;
            }
            uint64_t inv = ~(bits >> pos);
            size_t len = inv ? (size_t)__builtin_ctzll(inv) : 64 - pos;
            if (len > maxb - pos) len = maxb - pos;
            if (!run) start = base + pos;
            run += len;
            if (run >= units) {
                size_t first = start, last = first + units - 1;
                map_clear_range(c, first, units);
                c->free_units -= units;
                c->map_cursor = last + 1 < c->map_units ? last + 1 : 0;
                *unit_at = first;
                return 0;
            }
            pos += len;
            if (pos < maxb) {
                run = 0;   /* the zero bit after the run */
                pos++;
            }
        }
    }
    /* A limited scan that finds nothing starts the next one where it ended: resetting the cursor to
       the front made every allocation look at the same window while every hole behind it was missed,
       and each miss paid a turn-over. A full scan that finds nothing leaves the cursor at the front. */
    if (scan_words && scan_words < words) c->map_cursor = ((begin + limit) % words) << 6;
    else c->map_cursor = 0;
    return -1;
}

/* What the arena can still give a plan: the tail it has not grown into, and every free unit. */
static size_t arena_free_locked(const HvTransCache *c) {
    size_t bytes = c->arena_capacity > c->arena_len ? c->arena_capacity - c->arena_len : 0;
    return bytes + c->free_units * HV_TC_UNIT;
}

/* Pack the plans to the front of the arena, from the lowest source up, so every destination is below
   every source still to move. This is the one thing that moves a plan: it runs only when the whole
   free map holds no run of the size the waiting plan wants, and only when HV_TRANS_CACHE_PACK asks
   for it (pack_on above) -- on a device it is a faulting move of the whole live arena under this
   lock, which is why the default answers that plan by not recording it. */
static int compact_locked(HvTransCache *c) {
    size_t nmove = 0;
    for (size_t i = 0; i < c->count; i++)
        if (c->entries[i].plan_len) nmove++;
    struct tc_move *mv = nmove ? malloc(nmove * sizeof *mv) : NULL;
    if (nmove && !mv) return -1;
    size_t m = 0;
    for (size_t i = 0; i < c->count; i++)
        if (c->entries[i].plan_len) mv[m++] = (struct tc_move){ c->entries[i].plan_off, (uint32_t)i };
    qsort(mv, nmove, sizeof *mv, tc_move_cmp);
    size_t moved = 0;
    for (size_t j = 0; j < nmove; j++) {
        HvTransCacheEntry *x = &c->entries[mv[j].idx];
        size_t at = align8(moved);
        if (at != x->plan_off) memmove(c->arena + at, c->arena + x->plan_off, x->plan_len);
        x->plan_off = (uint32_t)at;
        moved = at + align8(x->plan_len);
    }
    free(mv);
    c->arena_len = moved;
    c->arena_live = moved;   /* packed: the bytes the plans hold are what the arena holds */
    if (c->free_map) memset(c->free_map, 0, map_words(c) * sizeof *c->free_map);
    c->free_units = 0;   /* the arena is packed: every hole there was is gone */
    c->map_cursor = 0;
    free_map_clear(c);
    return 0;
}

/* Take `need` bytes of arena: the first run of free units that holds them within `scan_words` words
   of the cursor, else the tail. Returns 0 and *at, or -1 when neither has room. */
static int arena_take_locked(HvTransCache *c, size_t need, size_t *at, size_t scan_words) {
    size_t units = align8(need) / HV_TC_UNIT;
    size_t unit = 0;
    if (map_take(c, units, &unit, scan_words) == 0) {
        *at = (size_t)unit * HV_TC_UNIT;
        return 0;
    }
    /* align8 and the unit agree: a plan is a whole number of eight-byte units, and so is the tail. */
    size_t tail = align8(c->arena_len);
    if (tail + units * HV_TC_UNIT > c->arena_capacity) return -1;
    *at = tail;
    c->arena_len = tail + units * HV_TC_UNIT;
    return 0;
}

/* The turn-over's scratch, per thread (two caches can be turning over at once, on different
   placing CPUs): the drop marks as bits -- a byte an entry had the pick, the spill walk and the
   compaction each reading eight times more memory than they needed, and a calloc of a few MB
   faulted in at every turn-over -- and the runs of bytes the dropped plans hold, collected while
   the pick reads each victim anyway. */
static __thread uint64_t *drop_bits;
static __thread size_t drop_cap;      /* entries the bitmap holds */
static __thread struct tc_range *give_runs;
static __thread size_t give_cap;      /* runs it holds */

static int drop_grow(size_t count) {
    size_t words = (count + 63) / 64;
    size_t have = (drop_cap + 63) / 64;
    if (words > have) {
        uint64_t *grown = realloc(drop_bits, words * sizeof *grown);
        if (!grown) return -1;
        drop_bits = grown;
        drop_cap = count;
    }
    memset(drop_bits, 0, words * sizeof *drop_bits);
    return 0;
}

static inline int drop_marked(size_t i) { return (int)((drop_bits[i >> 6] >> (i & 63)) & 1u); }
static inline void drop_mark(size_t i) { drop_bits[i >> 6] |= (uint64_t)1 << (i & 63); }

static int make_room_locked(HvTransCache *c, size_t need) {
    if (!c->entries || !c->count) return -1;
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    /* Free the new plan's bytes, and a quarter of the arena in one go: otherwise every single plan
       from here on would pay for a turn-over. It was half: a turn-over's `free` phase scales with
       the batch and the 2026-12-27 log (build 4af7f0d, macOS 27) spent 391-396 ms on it for a
       quarter-drop of 1,048,577 plans under memory pressure, so a half-drop would double the guest-
       visible stall. A quarter also matches the entry-table drop below and keeps three quarters of
       the retention window. */
    size_t room = arena_free_locked(c);
    size_t target = need > room ? need - room : 0;
    /* Only a full arena pays for a quarter of it: a full entry table with room in the arena just frees
       entries, or every plan would turn over a 24 MB arena. */
    if (target && c->arena_capacity / 4 > target) target = c->arena_capacity / 4;
    /* And entries go in a batch, for the same reason. Zero when the table has room. A full table
       drops a quarter, not an eighth: with the gate at 90% of the table, dropping only 1/8 leaves
       the table at 87.5% -- only 2.5% above the gate -- so nearly every first-seen plan after a
       turn-over is diverted to the spill or dropped while the arena still has hundreds of MB free
       (the 2026-12-26 log dropped 2.2-3.7M plans with the arena at 72-79% of 1.5 GB). A quarter
       leaves 25% of the table (and room for the arena's bytes) before the gate engages. */
    size_t need_entries = c->count < c->capacity ? 0 : c->count / 4 + 1;
    /* The entry table full is what makes this a moving turn-over: its entries must leave for the
       new ones, the survivors move down and the index is built again. With room in the table the
       victims' entries stay, plan-less (a tombstone that keeps its key), and neither the table nor
       the index is touched at all -- the drop costs the bytes and the entry line the pick already
       read, and the turn-over that follows while the table still has room costs the same. */
    int heavy = need_entries > 0;
    /* Here with room to spare means the free lists found no run of the size and the tail is spent:
       the run may simply not exist, so the retry after this finds the newly freed blocks before
       anything is asked to move. Dropping a batch rather than one plan keeps that turn-over's
       index rebuild amortized: a single plan's bytes are often too few or too scattered to hold the
       waiting plan anyway, and dropping one plan per allocation rebuilt a multi-million-entry index
       every time. */
    if (!target && !need_entries) target = align8(need), need_entries = c->count / 32 + 1;
    if (drop_grow(c->count) != 0) return -1;
    size_t freed = 0, ndropped = 0, nruns = 0;
    /* Two passes: what nothing replayed, then (if that was not enough) the oldest replayed plans.
       The marks are bits in scratch the passes below share, and each victim's run of bytes is
       collected here, where the entry is read anyway -- the pass that moves the survivors does not
       read the dropped entries again. Nothing has been changed when the scratch for the runs
       cannot grow: the next turn-over tries again. */
    for (int pass = 0; pass < 2; pass++) {
        for (size_t i = 0; i < c->count; i++) {
            if (drop_marked(i) || entry_dead(&c->entries[i]) ||
                (pass == 0 && hv_trans_cache_used(c, i))) continue;
            if (freed >= target && ndropped >= need_entries) break;
            uint32_t plen = c->entries[i].plan_len;
            drop_mark(i);
            freed += align8(plen);
            ndropped++;
            if (plen) {
                if (nruns == give_cap) {
                    size_t want = give_cap ? give_cap * 2 : 4096;
                    struct tc_range *grown = realloc(give_runs, want * sizeof *grown);
                    if (!grown) return -1;
                    give_runs = grown;
                    give_cap = want;
                }
                give_runs[nruns++] = (struct tc_range){ (uint32_t)c->entries[i].plan_off, (uint32_t)align8(plen) };
            }
        }
        if (freed >= target && ndropped >= need_entries) break;
    }
    if (!ndropped && !c->tombstones) return -1;
    c->arena_live = c->arena_live > freed ? c->arena_live - freed : 0;
    uint64_t t_pick = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    /* What is going can be appended to the spill file before the arena hands its bytes to the free
       list: a block the ring takes back must still be placeable from its plan, and this is the only
       moment the plan's bytes are known to be where the entry says they are. That write is off
       unless HV_SPILL_DROPS asks for it (see spill_drops above): it is the turn-over's stall and
       1.4M plans of flash a boot for replays worth about 3% of the translation. Gating it on `used`
       (replayed from the arena this boot) instead is what a whole field log (2026-12-10, 250 s)
       showed cannot work -- it wrote 0 plans and replayed 0, because the arena turns over in seconds
       while the code cache keeps a block for minutes, so a plan is dropped long before anything asks
       for its bytes again, and nothing is ever marked used. When it does run it is one copy each into
       the mapping and one writeback for the batch (spill_sync), not one system call a plan. */
    size_t nspilled = 0;
    if (c->spill && spill_drops()) {
        for (size_t i = 0; i < c->count; i++)
            if (drop_marked(i) && c->entries[i].plan_len &&
                spill_add(c, &c->entries[i], c->arena + c->entries[i].plan_off, c->entries[i].plan_len) == 0)
                nspilled++;
        spill_sync(c);
    }
    uint64_t t_ring = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!heavy) {
        /* The light turn-over: the entry table has room, so the victims' entries stay where they
            are, plan-less. They keep their key (the lookup answers them; a replay that draws one
            translates the block, and a plan recorded again for the same bytes appends after them,
            which is the entry the newest-match rule takes). Nothing moves and the index stands:
            the cost is the bytes, the tombstone line the pick already read, and the free runs. */
        for (size_t i = 0; i < c->count; i++) {
            if (!drop_marked(i)) continue;
            c->evicted++;
            c->tombstones++;
            c->entries[i].plan_len = 0;
            c->entries[i].plan_off = HV_TC_DEAD_OFF;
        }
        arena_give_ranges(c, give_runs, nruns);
    } else {
        /* The moving turn-over: the table is full, so its entries leave for the new ones. The
            entries move down; the plans do not -- a dropped plan's bytes become a run of set bits
            (arena_give_ranges below, the runs the pick collected) that the next plan of that size
            finds, and every survivor keeps the offset it was written at. The tombstones the light
            turn-overs left are purged as the table moves, which is what keeps them from piling up.
            The used marks live in their own bitmap, cleared with one memset below. */
        size_t k = 0;
        for (size_t i = 0; i < c->count; ) {
            if (drop_marked(i) || entry_dead(&c->entries[i])) {
                if (drop_marked(i)) c->evicted++;
                i++;
                continue;
            }
            size_t run = i + 1;
            while (run < c->count && !drop_marked(run) && !entry_dead(&c->entries[run])) run++;
            if (k != i) memmove(&c->entries[k], &c->entries[i], (run - i) * sizeof *c->entries);
            k += run - i;
            i = run;
        }
        c->count = k;
        c->tombstones = 0;
        arena_give_ranges(c, give_runs, nruns);
        if (hv_trans_cache_index(c) != 0) return -1;
    }
    if (c->used_bits) memset(c->used_bits, 0, c->used_words * sizeof *c->used_bits);
    uint64_t t_free = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t t_index = t_free;
    /* A turn-over is a quarter of the arena handed to the free lists (unless HV_SPILL_DROPS asked
       for the ring), the drop choice over the whole entry table, the survivors moved down and the
       index built in step -- all with the cache's lock held, which every CPU placing a block waits
       on: a turn-over that takes a guest-visible time says so, with what it cost, rather than being
       read off a stopped clock. It used to move the surviving plans down the arena as well
       (`moved 192.0 MB ... move 8743 ms` in the log of 2026-12-23), and it used to read the whole
       entry table a second time to build the index after the move; both are the move+index phase
       now, so a run of turn-overs that reads in the hundreds of milliseconds is the pick or the
       move, not the arena. */
    uint64_t took = t_index - t0;
    c->turn_overs++;
    c->turn_over_ns += took;
    if (took > 100ull * 1000ull * 1000ull)
        fprintf(stderr, "hengevm: trans cache: making room took %llu ms (dropped %zu plans, %zu to the ring, "
                        "freed %.1f MB, holding %.1f MB of %zu free units, %zu/%zu entries; pick %llu ms, ring %llu ms, "
                        "move+index %llu ms)\n",
                (unsigned long long)(took / 1000000ull), ndropped, nspilled, (double)freed / (1024.0 * 1024.0),
                (double)c->arena_live / (1024.0 * 1024.0), c->free_units, c->count, c->capacity,
                (unsigned long long)((t_pick - t0) / 1000000ull), (unsigned long long)((t_ring - t_pick) / 1000000ull),
                (unsigned long long)((t_free - t_ring) / 1000000ull));
    /* The arena turned over: what came back starts again from here (hv_trans_cache_hot), and it is
       no longer cold -- recording is gated on the arena's warm threshold from now on (record_plan).
       The `used` marks were spent above: the next turn-over's first pass drops what is not asked
       for again between the two. */
    c->warm = 1;
    hot_clear(c);
    c->change_epoch++;
    return 0;
}

/* The body of add_plan with the lock held, so a replay that is promoting what the spill handed it
   (hv_trans_cache_promote, under the lock replay_fill already holds) can use the same placement in
   the arena. `used` marks the plan as one something asked for this boot. */
static int add_plan_locked(HvTransCache *c, const HvTransCacheEntry *e, const HvTransCachePlan *p, int used) {
    if (c->saving) return -1;   /* a dump is reading the arena: keep its entries and bytes still */
    size_t need = plan_bytes(p->nhot, p->pool_at, p->npool, p->nrel, p->nsite);
    /* A plan is a whole number of the arena's eight-byte units, which is the grain the free map works
       in: the bytes it takes and the bytes it gives back are the same ones. */
    size_t alloc = align8(need);
    if (need > HV_TRANS_CACHE_MAX_PLAN || alloc > c->arena_capacity) return -1;
    size_t at = 0;
    if (c->count < c->capacity && arena_take_locked(c, alloc, &at, HV_TC_SCAN_WORDS) == 0) {
        memset(c->arena + at, 0, need);
        plan_write(c->arena + at, p);
    } else {
        /* A warm spill replay already succeeded. Don't scan or rebuild the arena under
           the cache lock just to keep a second copy. */
        if (used && c->warm) return -1;
        /* Making room may write the plans it drops into the spill, and the plan being added can be
           one of those: a plan the spill handed back and the replay is promoting views its record
           there, and the ring appending what the arena drops wraps over its oldest records. So the
           blob is built in the thread's own buffer before that, and copied in once the room is made.
           A loaded cache arrives with its entry table exactly as full as the file: making room has to
           be asked, not skipped. It used to skip it whenever the table was full, so a boot that
           loaded a cache recorded nothing at all. */
        static __thread unsigned char *blob;
        static __thread size_t blob_cap;
        if (need > blob_cap) {
            unsigned char *grown = realloc(blob, need);
            if (!grown) return -1;
            blob = grown, blob_cap = need;
        }
        memset(blob, 0, need);
        plan_write(blob, p);
        int placed = 0;
        if (c->count < c->capacity && arena_free_locked(c) >= alloc) {
            /* The table has room and the free bytes are there, just not in one run the lists hold
               (a mark only the bit map has, or a run split across tracked and untracked units):
               let map_take scan for it before paying for a turn-over. */
            size_t words = map_words(c), wide = words > HV_TC_SCAN_WIDE ? HV_TC_SCAN_WIDE : words;
            if (arena_take_locked(c, alloc, &at, wide) == 0) placed = 1;
            else if (wide < words && arena_take_locked(c, alloc, &at, words) == 0) placed = 1;
        }
        if (!placed) {
            if (make_room_locked(c, alloc) != 0 || c->count >= c->capacity) return -1;
            /* The lists' miss is what asked for the turn-over; the retry asks them again, now with
               the dropped plans' runs merged and listed. */
            if (arena_take_locked(c, alloc, &at, map_words(c)) == 0) placed = 1;
        }
        if (!placed) {
            /* No run anywhere is the plan's size: the packing pass answers that, and it is a knob
               now (pack_on above). Without it the plan is simply not recorded, which the block pays
               for as a re-translation the next time it runs. */
            if (!pack_on()) return -1;
            uint64_t tc = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (compact_locked(c) != 0 || arena_take_locked(c, alloc, &at, map_words(c)) != 0) return -1;
            fprintf(stderr, "hengevm: trans cache: packed a scattered arena in %llu ms (%zu entries, %.1f MB held)\n",
                    (unsigned long long)((clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - tc) / 1000000ull), c->count,
                    (double)c->arena_live / (1024.0 * 1024.0));
        }
        memcpy(c->arena + at, blob, need);
    }
    c->arena_live += alloc;
    HvTransCacheEntry x = *e;
    x.plan_off = (uint32_t)at;
    x.plan_len = (uint32_t)need;
    hv_trans_cache_set_used(c, c->count, used != 0);
    c->entries[c->count++] = x;
    /* The lookup index has to know about it: replay asks on every block the JIT wants a miss for,
       and once a boot records a few thousand plans the linear walk it falls back to costs more than
       the translation the plan saves. Keeping it current also means a block the JIT drops (a flush,
       an eviction) is replayed from its own plan instead of being decoded again. */
    if (!c->index || !c->index_size || !c->content || !c->content_size || !c->content_next ||
        c->count * 2 > c->index_size) {
        hv_trans_cache_index(c);   /* no index yet, or too many entries for the one there: build it */
    } else {
        size_t mask = c->index_size - 1;
        size_t slot = key_of(entry_iv(&x), x.pa, x.flags) & mask;
        while (c->index[slot]) slot = (slot + 1) & mask;
        c->index[slot] = (uint32_t)c->count;   /* entry number + 1, as the index holds them */
        /* The new plan goes to the head of its key's chain: the newest is what a replay wants first. */
        if (!hv_trans_cache_entry_fp(&x)) c->content_legacy = 1;
        size_t cslot = content_slot(c->content, c->content_size, c->entries, x.va, x.anchor != 0, x.flags,
                                    hv_trans_cache_entry_fp(&x));
        if (cslot != (size_t)-1) {
            c->content_next[c->count - 1] = c->content[cslot];
            c->content[cslot] = (uint32_t)c->count;
        }
    }
    c->change_epoch++;
    return 0;
}

int hv_trans_cache_add_plan(HvTransCache *c, const HvTransCacheEntry *e, const HvTransCachePlan *p) {
    if (!c || !e || !p || !c->arena || !plan_counts_ok(p)) return -1;
    pthread_mutex_lock(&c->lock);
    int rc = add_plan_locked(c, e, p, 0);
    pthread_mutex_unlock(&c->lock);
    return rc;
}

/* A plan the spill handed back goes into the arena as well, marked as one that came back. The
   arena was a FIFO window the spill knew nothing about: a block replayed a thousand times from the
   file was a map probe, a hash, a parse and a copy every one of those thousand times, and never
   once promoted -- so the hot set of a session stayed scattered through 2 GB of ring instead of
   collecting in the 256 MB the replay path reads first. `x` is the record's own entry (its VA, PA,
   flags, length and hash are the ones the plan was made from). The caller holds c->lock. */
int hv_trans_cache_promote_locked(HvTransCache *c, const HvTransCacheEntry *x, const HvTransCachePlan *p) {
    if (!c || !x || !p || !c->arena || !plan_counts_ok(p)) return -1;
    /* Already here under this key (another CPU promoted it while this one was reading the record,
       or a fresh translation recorded it): nothing to do, and a second copy would be a second hit. */
    /* The record's VA is in the boot that appended it; the arena answers in this boot's space. */
    uint64_t qva = x->anchor && c->anchor ? x->va + (c->anchor - x->anchor) : x->va;
    if (hv_trans_cache_find_key(c, qva, x->pa, x->flags, c->anchor, NULL) >= 0) return -1;
    if (add_plan_locked(c, x, p, 1) != 0) return -1;
    __atomic_add_fetch(&c->promoted, 1, __ATOMIC_RELAXED);
    return 0;
}

int hv_trans_cache_promote(HvTransCache *c, const HvTransCacheEntry *x, const HvTransCachePlan *p) {
    if (!c) return -1;
    pthread_mutex_lock(&c->lock);
    int rc = hv_trans_cache_promote_locked(c, x, p);
    pthread_mutex_unlock(&c->lock);
    return rc;
}

/* Read a blob back, after checking that every count fits the buffer it came with. */
static int parse_plan(const unsigned char *b, size_t len, HvTransCachePlan *out) {
    if (!b || !out || len < PLAN_HEADER) return -1;
    HvTransCachePlan p;
    memset(&p, 0, sizeof p);
    p.nhot = get_u16(b + 0);
    p.ncold = get_u16(b + 2);
    p.pool_at = get_u16(b + 4);
    p.npool = get_u16(b + 6);
    p.nrel = get_u16(b + 8);
    p.nsite = get_u16(b + 10);
    p.flat = (uint8_t)get_u32(b + 12);
    if (get_u32(b + 12) > 1u || !plan_counts_ok(&p)) return -1;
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
    q = b + align8((size_t)(q - b) + (size_t)p.nrel * sizeof(HvTransCacheRel));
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

/* A plan's addresses in the space that does not move: the guest slides its kernel image a new
   offset every boot, and the anchor the plan was recorded under is what takes the slide back out.
   va - anchor is the same value every boot computes for the same block, whatever the image's
   position that boot; a plan recorded under no anchor (nothing was known yet, or the block is
   outside the image) stays in its own boot's space and can only be answered there. Both spaces
   live in one index: the lookup probes twice, once for each. */
static uint64_t entry_iv(const HvTransCacheEntry *e) {
    return e->anchor ? e->va - e->anchor : e->va;
}

void hv_trans_cache_set_anchor(HvTransCache *c, uint64_t anchor) {
    if (!c || !anchor || c->anchor == anchor) return;
    c->anchor = anchor;
    /* One line, once a boot, when there is something it changes: a plan from an earlier boot's
       anchor is found by the invariant now, and placed at this boot's addresses. */
    if (c->count)
        fprintf(stderr, "hengevm: trans cache: this boot's text anchor is %llx; %zu plans in the arena, replayed at this boot's addresses\n",
                (unsigned long long)anchor, c->count);
}

uint64_t hv_trans_cache_entry_anchor(uint64_t anchor, uint64_t va) {
    if (!anchor || !va) return 0;
    uint64_t d = va > anchor ? va - anchor : anchor - va;
    return d < HV_TRANS_SLIDE_WINDOW ? anchor : 0;
}

int hv_trans_cache_find_key(const HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags,
                            uint64_t anchor, uint64_t *matched) {
    if (!c || !c->entries) return -1;
    if (c->index && c->index_size) {
        size_t mask = c->index_size - 1;
        /* Two spaces in one table: this boot's own plans (and anything with no anchor) by their
           VA, plans from an earlier boot by the invariant. A run ends at the first empty slot; the
           other space's entries interleave with this one's and are stepped past. Several entries
           can hold one key (a plan recorded again for the same bytes, as a one-shot plain
           translation does over a grouped plan): the newest -- the largest entry number, entries
           being appended in time order -- is the one a replay must take. The invariant space's
           probe anchor is the caller's: the kernel image's text anchor, or a user mapping's own
           base for this boot (core/anchor.c), whichever holds va. */
        for (int space = 0; space < 2; space++) {
            if (space && !anchor) return -1;
            uint64_t qva = space ? va - anchor : va;
            int best = -1, best_live = -1;
            for (size_t probe = 0; probe <= mask; probe++) {
                uint32_t slot = c->index[(key_of(qva, pa, flags) + probe) & mask];
                if (!slot) break;
                const HvTransCacheEntry *e = &c->entries[slot - 1];
                if ((space ? e->anchor != 0 : e->anchor == 0) && !entry_dead(e) && e->pa == pa && e->flags == flags &&
                    entry_iv(e) == qva && (int)(slot - 1) > best) {
                    best = (int)(slot - 1);
                    /* A plan-less entry (a turn-over's tombstone, or a metadata-only one) is not a
                       plan: the newest one with bytes to place is what a replay wants, and an older
                       live entry under the same key is the one that can still answer. */
                    if (e->plan_len) best_live = best;
                }
            }
            if (best >= 0) {
                if (matched) *matched = space ? anchor : 0;
                return best_live >= 0 ? best_live : best;
            }
        }
        return -1;
    }
    for (size_t i = c->count; i-- > 0;) {
        const HvTransCacheEntry *e = &c->entries[i];
        if (e->pa != pa || e->flags != flags || !e->plan_len) continue;
        if (e->anchor ? (anchor && entry_iv(e) == va - anchor) : e->va == va) {
            if (matched) *matched = e->anchor ? anchor : 0;
            return (int)i;
        }
    }
    return -1;
}

int hv_trans_cache_find(const HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                        uint64_t anchor) {
    int i = hv_trans_cache_find_key(c, va, pa, flags, anchor, NULL);
    if (i < 0 || c->entries[i].hash != hash) return -1;
    return i;
}

/* The directory holds key32 and offset>>3, so a 32 GB file still fits each of them in 32 bits. */
static uint32_t *spill_dir(struct HvTransSpill *s) { return (uint32_t *)(s->base + SPILL_HEADER); }

/* What a record holds, over its header and its blob. The file is a mapping the kernel writes back a page at a
   time, in no order: a process that dies in the middle of a record (killed, jetsam, a panic on the way out) can
   leave the header's page on disk and a blob page of an older record there, and the stamp, key and hash the
   header carries would all match. The sum is written after the blob, so a record whose pages are not all its
   own fails here, and the lookup goes on to the next slot instead of placing words that are not its plan. */
static uint64_t spill_record_sum(const unsigned char *r, size_t len) {
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < 48; i++) h = (h ^ r[i]) * UINT64_C(0x100000001b3);
    const unsigned char *p = r + SPILL_REC;
    size_t left = len;
    for (; left >= 8; p += 8, left -= 8) {
        uint64_t w;
        memcpy(&w, p, 8); /* every target this builds for is little-endian */
        h = (h ^ w) * UINT64_C(0x100000001b3);
        h ^= h >> 32;
    }
    for (; left; left--) h = (h ^ *p++) * UINT64_C(0x100000001b3);
    return h;
}

static size_t spill_record_len(size_t blob) { return (SPILL_REC + blob + 7u) & ~(size_t)7u; }

/* The directory's 32-bit key for a block and its fingerprint: a record filed with a fingerprint
   sits apart from the shared in-page offset its one-page anchor would give it, and one filed
   without keeps the old fingerprint-less key (fp 0). */
static uint32_t spill_k32(uint64_t key, uint32_t fp) {
    if (fp) key ^= (uint64_t)fp * UINT64_C(0x9e3779b97f4a7c15);
    return (uint32_t)(key ^ (key >> 32));
}

/* Publish a record under one key. The oldest slot in the probe window is reused when the window is
   full, so repeated writes to one key keep the newest records reachable. */
static void spill_publish(struct HvTransSpill *s, uint64_t key, uint32_t fp, uint64_t at, uint32_t stamp) {
    uint32_t k32 = spill_k32(key, fp);
    uint32_t *dir = spill_dir(s);
    uint64_t mask = s->slots - 1;
    uint32_t *slot = NULL;
    for (int probe = 0; probe < SPILL_PROBES; probe++) {
        uint32_t *q = dir + ((k32 + (uint64_t)probe) & mask) * 4;
        if (!q[2]) { slot = q; break; }                                  /* empty: the chain ends here */
        if (!slot || q[2] < slot[2]) slot = q;                           /* else the oldest seen so far */
    }
    if (slot) {
        slot[0] = k32;
        slot[1] = (uint32_t)(at >> 3);
        slot[2] = stamp;
        slot[3] = fp;
    }
}

/* Append one plan, then publish it. The record is written before the slot that names it, so a
   process that dies between the two leaves a record nothing points at: a hit has to match the
   slot's stamp and the record's own key, which a torn record cannot do. The key is (VA, flags), not
   (VA, PA, flags): a page that was mapped again keeps its plan, and the record's hash decides. */
static int spill_add(HvTransCache *c, const HvTransCacheEntry *e, const unsigned char *blob, size_t len) {
    struct HvTransSpill *s = c->spill;
    if (!s || !e || !blob || !len || len > HV_TRANS_CACHE_MAX_PLAN) return -1;
    size_t need = spill_record_len(len);
    if (need > s->data_end - s->data_off) return -1;   /* a plan larger than the whole ring is not kept */
    uint64_t at = (s->at + 7u) & ~7ull;
    if (at < s->data_off || at + need > s->data_end) at = s->data_off;   /* the ring wraps here */
    unsigned char *r = s->base + at;
    uint32_t stamp = ++s->stamp;
    put_u32(r + 0, stamp);
    put_u32(r + 4, e->ninsns);
    put_u32(r + 8, e->flags);
    put_u32(r + 12, (uint32_t)len);
    put_u64(r + 16, e->va);
    put_u64(r + 24, e->pa);
    put_u64(r + 32, e->hash);
    put_u64(r + 40, e->anchor);
    memcpy(r + SPILL_REC, blob, len);
    put_u64(r + 48, spill_record_sum(r, len)); /* last: a record that reaches the disk in halves is not its plan */
    spill_publish(s, key_of(e->va & ((1ull << PLAN_PAGE_BITS) - 1u), (uint64_t)(e->anchor != 0), e->flags),
                  hv_trans_cache_entry_fp(e), at, stamp);
    /* A full probe window is not a failure: the record is in the ring, and the slot that names it
       comes with the next plan that hashes nearby. */
    s->at = at + need;
    put_u64(s->base + 40, s->at);      /* where the next record goes, so a reopen continues the ring */
    put_u64(s->base + 48, stamp);      /* the newest stamp: an older one in a slot is stale */
    if (s->sync_hi <= s->sync_lo || at < s->sync_lo) s->sync_lo = at;
    if (at + need > s->sync_hi) s->sync_hi = at + need;
    s->unsynced++;
    c->spill_written++;
    return 0;
}

/* Start the writeback of what this batch added. The header's page goes too: it names where the ring
   is, so a reopen after a kill does not append over records that are still named by their slots.
   MS_ASYNC: this returns before the flash does, which is what a translation path needs.

   Dirty pages of the mapping are what the app's memory limit counts (phys_footprint), and the app
   sizes the spill in gigabytes: without giving them back the process's footprint climbs for the
   whole session until iOS kills it, pausing and saving among the casualties. So once what has been
   written since the last release is past the threshold, pages are given back (MADV_DONTNEED) -- from
   the low end of what is still owed, and at most a threshold's worth per call. What a call gives
   back was written at least a threshold of records ago, so its writeback, queued here with MS_ASYNC,
   has had that long to reach the file: nothing on this path waits for the flash. Waiting was the
   stall: MS_SYNC of the range at the threshold waited for 64 MB, and once the ring wrapped the range
   it covered was the ring itself (2 GB), which froze the guest for seconds while the device wrote --
   the boot of build 0929f69, unusable for it. A page still dirty when it is given back is kept by
   the kernel, not lost, and a record torn by a kill is refused by its own sum when it is read back.
   Only the record region is given back: the directory is hit on every add and find.
   HV_SPILL_RELEASE_MB=0 releases everything owed on every batch, which is how the tests read the
   path back. */
static uint64_t spill_release_bytes(void) {
    static int mb = -2;
    if (mb == -2) mb = getenv("HV_SPILL_RELEASE_MB") ? atoi(getenv("HV_SPILL_RELEASE_MB")) : 64;
    return (uint64_t)mb << 20;
}

/* Give back one release's worth of what is owed, from its low end. A ring that wrapped in between
   leaves a range from its start to the highest written: this walks it a threshold at a time rather
   than handing the whole of it to madvise at once. */
static void spill_release(HvTransCache *c) {
    struct HvTransSpill *s = c->spill;
    uint64_t span = s->rel_hi - s->rel_lo, cap = spill_release_bytes();
    size_t give = (cap && span > cap) ? (size_t)cap : (size_t)span;
    madvise(s->base + s->rel_lo, give, MADV_DONTNEED);
    s->rel_lo += give;
    if (s->rel_hi <= s->rel_lo) { s->rel_lo = s->rel_hi = 0; s->dirty = 0; }
    else s->dirty = s->dirty > give ? s->dirty - give : 0;
}

static void spill_sync(HvTransCache *c) {
    struct HvTransSpill *s = c->spill;
    if (!s) return;
    msync(s->base, SPILL_HEADER, MS_ASYNC);
    if (s->sync_hi > s->sync_lo) {
        uintptr_t from = (uintptr_t)(s->base + s->sync_lo) & ~(uintptr_t)(SPILL_HEADER - 1);
        size_t len = (size_t)(s->base + s->sync_hi - (unsigned char *)from);
        msync((void *)from, len, MS_ASYNC);
        uintptr_t base = (uintptr_t)s->base;
        if (from >= base + (uintptr_t)s->data_off) {
            /* What is owed is everything written since the last release: a ring that wrapped in
               between gives a range from its start to the highest written. */
            uint64_t lo = (uint64_t)(from - base), hi = lo + len;
            if (!s->rel_hi) s->rel_lo = lo, s->rel_hi = hi;
            else {
                if (lo < s->rel_lo) s->rel_lo = lo;
                if (hi > s->rel_hi) s->rel_hi = hi;
            }
            s->dirty += len;
            if (s->rel_hi > s->rel_lo && s->dirty >= spill_release_bytes()) spill_release(c);
        }
        s->sync_lo = s->sync_hi = 0;
    }
    s->unsynced = 0;
}

/* Cold plans -- a block the arena's recording gate did not keep -- are the ones a boot can afford
   only so many of. The gate does not slow recording down, it moves it here, so without a budget
   every block the guest translates is appended to the ring: a macOS boot is about 4M blocks, 2.4 GB
   of writes, the 2 GB ring wrapped inside the boot, and the guest's own disk waiting behind the
   host's writes on the same flash. That is the boot of build 0929f69 being slower with a cache file
   in front of it than without one, and it is what the budget bounds; 0 keeps the ring to what making
   room drops. What the arena drops is not counted here: the arena turning over is the rate the ring
   is sized for.
   Half the ring, 64 MB at least and 512 MB at most: the old eighth-of-the-ring rule put both the
   app's 256 MB and 512 MB spill choices at the 64 MB floor (the 2026-12-26 macOS 27 log spent it in
   the first half of the boot while the arena still had 430 MB free, and dropped every later plan it
   did not see twice). A cold plan written this boot is what the next boot finds first -- plans are
   rebased to any boot's slide now, so they replay wherever the guest chose to put the same bytes.
   The writes that buys are bounded by the ring anyway: a boot that spent 2.4 GB of cold appends
   would wrap even this. HV_SPILL_COLD_MB names it exactly. */
static uint64_t spill_cold_bytes(const HvTransCache *c) {
    return c && c->spill ? c->spill_cold_cap : 0;
}

uint64_t hv_trans_cache_spill_cold_budget(const HvTransCache *c) {
    return spill_cold_bytes(c);
}

size_t hv_trans_cache_spill_bytes(const HvTransCache *c) {
    return c && c->spill ? c->spill->len : 0;
}

int hv_trans_cache_spill_full(const HvTransCache *c) {
    return !c || !c->spill || c->spill_cold >= spill_cold_bytes(c);
}

/* The recording gate's policy: a cold cache records everything into the arena; a warm cache records
   first-seen plans into the arena while both its live plans and its entry count are below warm_pct of
   their capacities, and past either threshold only blocks that came back once (hv_trans_cache_hot).
   The entry table fills before the bytes gate can when plans are smaller than the 352 bytes an entry is
   sized for (the 2026-12-26 Sequoia log filled all 3.1M entries at 80% of the arena live), so gating on
   both keeps the table from packing with first-seen plans and turning over on every allocation past it.
   What does not go into the arena goes to the spill until the boot's cold budget is spent, then is
   dropped. The threshold is a percentage of the arena the app configured rather than a fixed half so
   the reserve for hot plans scales with the arena (1.5 GB by default): the 2026-12-26 log sat at 1104
   MB of 1536 MB with `evicted 0` while fresh plans went to the spill or were dropped. Every first
   sighting is marked in the hot filter, included while the gate is open: a plan admitted while the
   arena was below the gate and asked for again after it closed is a block that came back and goes
   into the arena then, instead of being spilled or dropped until its third sighting. */
int hv_trans_cache_admit(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags) {
    if (!c || !c->warm || !c->arena_capacity) return 0;
    int hot = hv_trans_cache_hot(c, va, pa, flags);
    int bytes_below = c->arena_live * 100u < c->arena_capacity * (uint64_t)c->warm_pct;
    /* The entries the gate measures are the ones that hold plans: a light turn-over's tombstones
       sit in the table until the turn-over that moves it purges them, and they are not plans. */
    size_t live_entries = c->count > c->tombstones ? c->count - c->tombstones : 0;
    int entries_below = !c->capacity || live_entries * 100u < c->capacity * (uint64_t)c->warm_pct;
    if (bytes_below && entries_below) return 0;
    if (hot) return 0;
    if (hv_trans_cache_spill_full(c)) {
        __atomic_add_fetch(&c->gate_dropped, 1, __ATOMIC_RELAXED);
        return 2;
    }
    return 1;
}

/* A plan the arena's recording gate did not keep, straight into the spill. The arena is a window of what came
   back (record_plan stops recording what it has not seen twice past its warm threshold); the code cache
   still takes every block back, and the ring is where a plan can wait for a block to come back without the arena
   turning over for it. The blob is built in a per-thread buffer (the recorder is the CPU translating, and only
   one block is placed at a time per CPU), appended under the cache's lock, and written back in batches of 256
   records like the ones making room drops (spill_sync) -- same-boot replays read the mapping, not the flash. */
int hv_trans_cache_spill_put(HvTransCache *c, const HvTransCacheEntry *e, const HvTransCachePlan *p) {
    if (!c || !e || !p || !plan_counts_ok(p)) return -1;
    if (hv_trans_cache_spill_full(c)) return -1;   /* the boot's cold budget is spent: the plan is not built */
    size_t need = plan_bytes(p->nhot, p->pool_at, p->npool, p->nrel, p->nsite);
    if (need > HV_TRANS_CACHE_MAX_PLAN) return -1;
    static __thread unsigned char *blob;
    static __thread size_t blob_cap;
    if (need > blob_cap) {
        unsigned char *grown = realloc(blob, need);
        if (!grown) return -1;
        blob = grown, blob_cap = need;
    }
    memset(blob, 0, need);
    plan_write(blob, p);
    pthread_mutex_lock(&c->lock);
    int rc = -1;
    if (!hv_trans_cache_spill_full(c)) {
        rc = spill_add(c, e, blob, need);
        if (rc == 0) {
            c->spill_cold += need;
            c->gate_spilled++;
            if (c->spill->unsynced >= 256) spill_sync(c);
        }
    }
    pthread_mutex_unlock(&c->lock);
    return rc;
}

/* A spilled plan, as a view into the mapping: the caller has the cache's lock, which is what keeps a
   spill on another CPU from wrapping the ring under it. `found` receives the record's own entry --
   its key, its length and the hash of the bytes it was made from -- which is what promoting it into
   the arena needs, since the arena has to be able to answer the next lookup for the same block. */
static int spill_find(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                      const uint32_t *code, uint32_t avail, int any_pa, uint64_t anchor,
                      HvTransCachePlan *out, uint64_t *found_pa,
                      HvTransCacheEntry *found) {
    struct HvTransSpill *s = c->spill;
    if (!s || !out) return -1;
    uint32_t *dir = spill_dir(s);
    uint64_t mask = s->slots - 1;
    uint32_t fp = code ? hv_trans_cache_code_fp(code, avail) : 0;
    /* Two spaces, as the arena's index: a record appended under this boot's space (anchored, or
       with none). The ring keeps records of several boots at once, so both are probed. The key
       is the in-page address, not va - anchor: a mapping's anchor base can differ from boot to
       boot as pages fault in, and the record's bytes sit at the same offset in their page. The
       second pass with no fingerprint finds records filed before fingerprints (q[3] 0). */
    uint64_t poff = va & ((1ull << PLAN_PAGE_BITS) - 1u);
    for (int space = 0; space < 2; space++) {
        if (space && !anchor) break;
        uint64_t key = key_of(poff, (uint64_t)(space != 0), flags);
        for (int pass = 0; pass < 2; pass++) {
            if (pass && !fp) break;
            uint32_t usefp = pass == 0 ? fp : 0;
            uint32_t k32 = spill_k32(key, usefp);
            for (int probe = 0; probe < SPILL_PROBES; probe++) {
                uint32_t *q = dir + ((k32 + (uint64_t)probe) & mask) * 4;
                if (!q[2]) break;                     /* nothing was ever published past this slot */
                if (q[0] != k32 || q[3] != usefp) continue;
                uint64_t at = (uint64_t)q[1] << 3;
                if (at < s->data_off || at + SPILL_REC > s->data_end) continue;
                const unsigned char *r = s->base + at;
                uint32_t stamp = get_u32(r + 0), ninsns = get_u32(r + 4), len = get_u32(r + 12);
                if (stamp != q[2]) continue;              /* the ring wrote over this record */
                if (len == 0 || len > HV_TRANS_CACHE_MAX_PLAN || at + SPILL_REC + len > s->data_end) continue;
                uint64_t rec_anchor = get_u64(r + 40);
                if (space ? rec_anchor == 0 : rec_anchor != 0) continue;   /* the other space's key */
                /* The record's VA less the caller's is the slide placement applies (use_plan): the
                   same bytes at this page offset are the same block wherever the mapping slid. */
                if ((get_u64(r + 16) & ((1ull << PLAN_PAGE_BITS) - 1u)) != poff) continue;
                if (get_u32(r + 8) != flags) continue;
                if (!any_pa && get_u64(r + 24) != pa) continue;
                /* The record's own sum: one whose header's page and blob's pages do not both belong to it is refused
                   before any of its words are read as a plan. */
                if (get_u64(r + 48) != spill_record_sum(r, len)) continue;
                /* The record's own key and hash are what is checked: the caller has not read a length yet, so
                   the bytes it has are hashed with the length the record claims, and must match the hash the
                   record keeps. A torn or overwritten record cannot pass both. */
                if (code) {
                    if (ninsns == 0 || ninsns > avail || ninsns > HV_TRANS_CACHE_MAX_WORDS ||
                        hv_trans_cache_hash(code, (size_t)ninsns * 4) != get_u64(r + 32)) continue;
                } else if (get_u64(r + 32) != hash) continue;
                if (parse_plan(r + SPILL_REC, len, out) != 0) continue;
                if (found_pa) *found_pa = get_u64(r + 24);
                if (found) {
                    *found = (HvTransCacheEntry){ .va = get_u64(r + 16), .pa = get_u64(r + 24), .hash = get_u64(r + 32),
                                                  .flags = get_u32(r + 8), .plan_len = len,
                                                  .ninsns = (uint8_t)(ninsns > UINT8_MAX ? UINT8_MAX : ninsns),
                                                  .anchor = rec_anchor };
                    hv_trans_cache_entry_set_fp(found, usefp);
                }
                return (int)ninsns;
            }
        }
    }
    return -1;
}

int hv_trans_cache_spill_replay(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                                const uint32_t *code, uint32_t avail, HvTransCachePlan *out, uint32_t *ninsns,
                                HvTransCacheEntry *found, uint64_t anchor) {
    if (!c || !c->spill) return -1;
    int n = spill_find(c, va, pa, flags, hash, code, avail, 0, anchor, out, NULL, found);
    if (n < 0) return -1;
    if (ninsns) *ninsns = (uint32_t)n;
    return 0;
}

/* The lookup without the lock, for a caller that already holds it (hv_translate_replay holds
   c->lock across the whole replay: the entries, the arena and the spill must not move under the
   plan it is reading). Taking it again here is a deadlock, not a nested wait: the lock is a
   plain mutex, and the first block of a boot with a spill file stopped on exactly that.
   `found`, when given, receives the record's own entry, for promoting it into the arena. */
int hv_trans_cache_spill_replay_content_locked(HvTransCache *c, uint64_t va, uint32_t flags,
                                               const uint32_t *code, uint32_t avail,
                                               HvTransCachePlan *out, uint32_t *ninsns, uint64_t *pa,
                                               HvTransCacheEntry *found, uint64_t anchor) {
    if (!c || !c->spill || !code || avail == 0) return -1;
    int n = spill_find(c, va, 0, flags, 0, code, avail, 1, anchor, out, pa, found);
    if (n < 0) return -1;
    if (ninsns) *ninsns = (uint32_t)n;
    return 0;
}

int hv_trans_cache_spill_replay_content(HvTransCache *c, uint64_t va, uint32_t flags,
                                        const uint32_t *code, uint32_t avail,
                                        HvTransCachePlan *out, uint32_t *ninsns, uint64_t *pa,
                                        uint64_t anchor) {
    if (!c || !c->spill || !code || avail == 0) return -1;
    pthread_mutex_lock(&c->lock);
    int rc = hv_trans_cache_spill_replay_content_locked(c, va, flags, code, avail, out, ninsns, pa, NULL, anchor);
    pthread_mutex_unlock(&c->lock);
    return rc;
}

int hv_trans_cache_spill_plan(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                              const uint32_t *code, uint32_t avail, HvTransCachePlan *out, uint64_t anchor) {
    if (!c || !c->spill) return -1;
    pthread_mutex_lock(&c->lock);
    int rc = hv_trans_cache_spill_replay(c, va, pa, flags, hash, code, avail, out, NULL, NULL, anchor);
    pthread_mutex_unlock(&c->lock);
    return rc;
}

/* The file is fixed once made: header, directory, ring. It is made again only when it cannot be
   read (another format, another emitter, another size), because what it holds is a cache and a
   reformat costs only the translations it had. */
int hv_trans_cache_spill(HvTransCache *c, const char *path, size_t mb) {
    if (!c || !path || !*path || mb < 8) return -1;
    if (mb > 4096) mb = 4096;
    size_t plen = strlen(path);
    char *spill_path = malloc(plen + 7);
    if (!spill_path) return -1;
    memcpy(spill_path, path, plen);
    memcpy(spill_path + plen, ".spill", 7);
    uint64_t len = ((uint64_t)mb << 20) & ~4095ull;
    uint64_t body = len - SPILL_HEADER;
    /* About two slots a record, at the plan size the arena measured (roughly 300 bytes a plan,
       plus the 56-byte record header). The old 640-byte estimate left a 256 MB ring's table
       three-quarters full (793K records in 1.05M slots; `spilled 793221`, the 2026-12-31 log),
       where an unsuccessful lookup probes to the 64-slot cap on every space and fingerprint
       pass of both the exact and content spill lookups. Plan size has only gone down since
       with the outlined emitter, so use 384: a 256 MB spill gets 2.1M slots (16 MB more
       directory, ~32% load), a 1 GB spill 8.4M. The header carries `slots`, so an existing
       spill with the old count is reformatted on open, like any changed settings file. */
    uint64_t slots = 1024;
    while (slots < (body / 384) * 2) slots <<= 1;
    uint64_t data_off = (SPILL_HEADER + slots * SPILL_SLOT + 4095) & ~4095ull;
    if (data_off + 4096 > len) { free(spill_path); return -1; }
    int fd = open(spill_path, O_RDWR | O_CREAT, 0600);
    int reuse = 0;
    if (fd >= 0) {
        struct stat st;
        unsigned char head[56];
        if (fstat(fd, &st) == 0 && (uint64_t)st.st_size == len && pread(fd, head, sizeof head, 0) == (ssize_t)sizeof head &&
            get_u32(head) == HV_TRANS_SPILL_MAGIC && get_u32(head + 4) == HV_TRANS_SPILL_VERSION &&
            get_u64(head + 8) == c->fingerprint && get_u64(head + 16) == slots &&
            get_u64(head + 24) == data_off && get_u64(head + 32) == len)
            reuse = 1;
    }
    struct HvTransSpill *s = calloc(1, sizeof *s);
    if (fd < 0 || !s) { free(s); if (fd >= 0) close(fd); free(spill_path); return -1; }
    if (!reuse) {
        if (ftruncate(fd, 0) != 0 || ftruncate(fd, (off_t)len) != 0) { close(fd); free(s); free(spill_path); return -1; }
        unsigned char head[56];
        memset(head, 0, sizeof head);
        put_u32(head + 0, HV_TRANS_SPILL_MAGIC);
        put_u32(head + 4, HV_TRANS_SPILL_VERSION);
        put_u64(head + 8, c->fingerprint);
        put_u64(head + 16, slots);
        put_u64(head + 24, data_off);
        put_u64(head + 32, len);
        put_u64(head + 40, data_off);
        if (pwrite(fd, head, sizeof head, 0) != (ssize_t)sizeof head) { close(fd); free(s); free(spill_path); return -1; }
    }
    void *base = mmap(NULL, (size_t)len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (base == MAP_FAILED) { close(fd); free(s); free(spill_path); return -1; }
    s->base = base;
    s->len = (size_t)len;
    s->data_off = data_off;
    s->data_end = len;
    s->slots = slots;
    s->fd = fd;
    /* A reopen continues the ring where the last boot stopped; the header was written beside every
       record it names (see spill_add), so a killed process restarts at the last published point. */
    s->at = reuse ? get_u64((unsigned char *)base + 40) : data_off;
    s->stamp = reuse ? (uint32_t)get_u64((unsigned char *)base + 48) : 0;
    if (s->at < data_off || s->at > len) s->at = data_off;
    s->sync_lo = 0;
    s->sync_hi = SPILL_HEADER;   /* the header's page goes out with the first batch */
    hv_trans_cache_spill_close(c);
    c->spill = s;
    {
        const char *cm = getenv("HV_SPILL_COLD_MB");
        uint64_t cap;
        if (cm) cap = (uint64_t)(atoi(cm) > 0 ? atoi(cm) : 0) << 20;
        else {
            uint64_t ring_mb = len >> 20;
            uint64_t mb = len >> 21; /* half the ring in MB */
            /* A larger arena needs cold plans too: with the gate at 90% and the table sized from
               the arena, 256 MB was spent well before a 1.5 GB boot stopped translating and every
               later first-seen plan was dropped (2026-12-26 log, spill 512 MB: 3.7M dropped). Scale
               with the arena as well (a quarter of it), and with the ring when the ring is larger;
               bounded 64..512 MB and never beyond a ring that itself holds at least 64 MB. */
            uint64_t arena_mb = c->arena_capacity >> 20;
            if (arena_mb / 4 > mb) mb = arena_mb / 4;
            if (mb < 64) mb = 64;
            if (mb > 512) mb = 512;
            if (ring_mb >= 64 && mb > ring_mb) mb = ring_mb;
            cap = mb << 20;
        }
        c->spill_cold_cap = cap;
    }
    free(spill_path);
    return 0;
}

void hv_trans_cache_spill_close(HvTransCache *c) {
    if (!c || !c->spill) return;
    struct HvTransSpill *s = c->spill;
    if (s->base) {
        spill_sync(c);
        msync(s->base, s->len, MS_SYNC);
        munmap(s->base, s->len);
    }
    if (s->fd >= 0) close(s->fd);
    free(s);
    c->spill = NULL;
    c->spill_cold_cap = 0;
}

/* 1 MB for up to a few hundred thousand keys between turn-overs (a 64 MiB segment of the ring fills in
   about ten seconds of a boot); a key that collides with one already set only keeps a plan. */
#define HV_TRANS_CACHE_HOT_BITS (1u << 23)

int hv_trans_cache_hot(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags) {
    if (!c) return 0;
    uint64_t *h = __atomic_load_n(&c->hot_seen, __ATOMIC_ACQUIRE);
    if (!h) {
        pthread_mutex_lock(&c->lock);
        h = c->hot_seen;
        if (!h) {
            h = calloc(HV_TRANS_CACHE_HOT_BITS / 64, sizeof *h);
            if (h) {
                c->hot_bits = HV_TRANS_CACHE_HOT_BITS;
                __atomic_store_n(&c->hot_seen, h, __ATOMIC_RELEASE);
            }
        }
        pthread_mutex_unlock(&c->lock);
        if (!h) return 0;
    }
    size_t bit = (size_t)(key_of(va, pa, flags) >> 6) & (c->hot_bits - 1);
    uint64_t old = __atomic_fetch_or(&h[bit >> 6], UINT64_C(1) << (bit & 63), __ATOMIC_RELAXED);
    return (int)((old >> (bit & 63)) & 1);
}

static int index_reset(HvTransCache *c);
static void index_insert_at(HvTransCache *c, size_t i);

int hv_trans_cache_index(HvTransCache *c) {
    if (!c) return -1;
    if (c->count == 0) {
        free(c->index);
        free(c->content);
        free(c->content_next);
        c->index = NULL;
        c->content = NULL;
        c->content_next = NULL;
        c->index_size = 0;
        c->content_size = 0;
        c->index_next_size = 0;
        c->content_legacy = 0;
        return 0;
    }
    if (index_reset(c) != 0) return -1;
    for (size_t i = 0; i < c->count; i++) index_insert_at(c, i);
    return 0;
}

/* The tables the lookups read, sized for the whole entry table and cleared: shared by the full
   rebuild above and the turn-over's pass, which inserts the survivors as it moves them (they are
   hot in the cache lines the memmove just wrote). */
static int index_reset(HvTransCache *c) {
    /* Sized for the whole entry table, not for the entries in it now: growing it again at every power
       of two was another full rebuild under the cache's lock in the middle of a boot. A turn-over
       rebuilds at the same capacity, so its arrays are reused (cleared) rather than freed and faulted
       in again: the 2026-12-26 log's index phase was 32-35 ms a turn-over with 2.75M entries. */
    size_t want = c->capacity > c->count ? c->capacity : c->count;
    size_t size = 16;
    while (size < want * 2) size *= 2;
    if (c->index && c->index_size != size) {
        free(c->index);
        c->index = NULL;
        c->index_size = 0;
    }
    if (c->content && c->content_size != size) {
        free(c->content);
        c->content = NULL;
        c->content_size = 0;
    }
    if (c->content_next && c->index_next_size != want) {
        free(c->content_next);
        c->content_next = NULL;
        c->index_next_size = 0;
    }
    if (c->index) memset(c->index, 0, size * sizeof *c->index);
    else if ((c->index = calloc(size, sizeof *c->index)) != NULL) c->index_size = size;
    if (c->content) memset(c->content, 0, size * sizeof *c->content);
    else if ((c->content = calloc(size, sizeof *c->content)) != NULL) c->content_size = size;
    /* content_next is written for every entry the pass that follows inserts, so its clear is the
       callers' to skip: the full rebuild needs it, the turn-over's pass covers the table it moved. */
    if (c->content_next) memset(c->content_next, 0, want * sizeof *c->content_next);
    else if ((c->content_next = calloc(want, sizeof *c->content_next)) != NULL) c->index_next_size = want;
    c->content_legacy = 0;
    if (!c->index || !c->content || !c->content_next) {
        free(c->index);
        free(c->content);
        free(c->content_next);
        c->index = NULL;
        c->content = NULL;
        c->content_next = NULL;
        c->index_size = c->content_size = c->index_next_size = 0;
        return -1;
    }
    return 0;
}

/* One entry into the tables (the rebuild's loop body, and the turn-over's per moved entry). */
static void index_insert_at(HvTransCache *c, size_t i) {
    const HvTransCacheEntry *e = &c->entries[i];
    size_t mask = c->index_size - 1;
    size_t at = key_of(entry_iv(e), e->pa, e->flags) & mask;
    while (c->index[at]) at = (at + 1) & mask;   /* metadata-only entries are added once per (va, pa, flags) */
    c->index[at] = (uint32_t)i + 1u;
    uint32_t fp = hv_trans_cache_entry_fp(e);
    if (!fp) c->content_legacy = 1;
    size_t cat = content_slot(c->content, c->index_size, c->entries, e->va, e->anchor != 0, e->flags, fp);
    if (cat == (size_t)-1) return;   /* the table could not take the key: the key index still answers */
    c->content_next[i] = c->content[cat];
    c->content[cat] = (uint32_t)i + 1u;
}

/* Walk one fingerprint's key space (space 0 raw, space 1 anchored): the slot names that key's
   chain of plans, whose newest few are hashed at their own length until one matches the bytes.
   The key is the in-page address, not va - anchor: a user mapping's anchor can be a run whose
   base differs from boot to boot as pages fault in, and the bytes at this offset in the page are
   the same plan wherever the mapping sits. */
static int content_find_fp(const HvTransCache *c, uint64_t va, uint32_t flags,
                           const uint32_t *code, uint32_t avail, uint64_t anchor, uint32_t fp,
                           uint32_t *ninsns, uint64_t *matched) {
    size_t mask = c->content_size - 1;
    uint64_t poff = va & ((1ull << PLAN_PAGE_BITS) - 1u);
    /* Two spaces, as the index: a plan filed under this boot's space by its own address, one
       from an earlier boot by the anchored space. The chain a slot names is entirely in one
       space; the other space is still asked after this one comes up empty. */
    for (int space = 0; space < 2; space++) {
        if (space && !anchor) return -1;
        size_t slot = content_key(va, space, flags, fp) & mask;
        for (size_t probe = 0; probe < c->content_size; probe++) {
            uint32_t head = c->content[slot];
            if (!head) break;
            const HvTransCacheEntry *e = &c->entries[head - 1];
            if ((e->anchor != 0) == (space != 0) && e->flags == flags &&
                (e->va & ((1ull << PLAN_PAGE_BITS) - 1u)) == poff &&
                hv_trans_cache_entry_fp(e) == fp) {
                for (uint32_t walk = 0; walk < HV_TC_PAGE_PROBES && head; walk++) {
                    const HvTransCacheEntry *x = &c->entries[head - 1];
                    if ((x->anchor != 0) == (space != 0) && x->flags == flags &&
                        (x->va & ((1ull << PLAN_PAGE_BITS) - 1u)) == poff &&
                        hv_trans_cache_entry_fp(x) == fp &&
                        x->plan_len && x->ninsns && x->ninsns <= avail &&
                        hv_trans_cache_hash(code, (size_t)x->ninsns * 4) == x->hash) {
                        if (ninsns) *ninsns = x->ninsns;
                        if (matched) *matched = space ? anchor : 0;
                        return (int)(head - 1);
                    }
                    head = c->content_next[head - 1];
                }
                break;   /* the chain answered for its key; the other space may hold it too */
            }
            slot = (slot + 1) & mask;
        }
    }
    return -1;
}

/* The content-addressed lookup, by the block's in-page address, flags and bytes (the content key
   without the physical page or the anchor's base, so a plan recorded at these bytes in another
   physical page or under a mapping's old anchor still matches). The table slot names that key's
   chain of plans (usually one) and its newest few are walked. Each candidate is hashed at its own
   length, so a page that moved to another physical page still matches and a page whose bytes
   changed does not. The caller slides the plan by the block's current VA less the plan's own VA
   (core/translate.c use_plan), which is exact whatever the anchor was. A plan whose pool names
   the page it was made in is refused by the caller when the page differs. */
int hv_trans_cache_find_content(const HvTransCache *c, uint64_t va, uint32_t flags,
                                const uint32_t *code, uint32_t avail, uint32_t *ninsns,
                                uint64_t anchor, uint64_t *matched) {
    if (!c || !c->entries || !code || avail == 0) return -1;
    if (c->content && c->content_size && c->content_next) {
        uint32_t fp = hv_trans_cache_code_fp(code, avail);
        int hit = content_find_fp(c, va, flags, code, avail, anchor, fp, ninsns, matched);
        /* Entries filed without a fingerprint (tests, metadata) live under the old key. */
        if (hit < 0 && fp && c->content_legacy)
            hit = content_find_fp(c, va, flags, code, avail, anchor, 0, ninsns, matched);
        return hit;
    }
    uint64_t poff = va & ((1ull << PLAN_PAGE_BITS) - 1u);
    for (size_t i = 0; i < c->count; i++) {   /* no index (an allocation failure): the same rule, slower */
        const HvTransCacheEntry *e = &c->entries[i];
        if (e->flags != flags || !e->plan_len || !e->ninsns || e->ninsns > avail) continue;
        if (e->anchor && !anchor) continue;
        if ((e->va & ((1ull << PLAN_PAGE_BITS) - 1u)) != poff) continue;
        if (hv_trans_cache_hash(code, (size_t)e->ninsns * 4) != e->hash) continue;
        if (ninsns) *ninsns = e->ninsns;
        if (matched) *matched = e->anchor ? anchor : 0;
        return (int)i;
    }
    return -1;
}

/* FNV-1a over eight bytes a round rather than one: the byte-at-a-time form is a serial dependency
   chain of 512 multiply-and-xor rounds for an ordinary block, and a lookup that has to ask four
   places (the arena, then the spill, each twice) paid it four times before the decoder even started.
   A word is folded in whole and mixed with its own high half; the multiply is a bijection and the
   XOR is injective in the word, so nothing is introduced that a byte-at-a-time value would not --
   and the whole file refuses a cache whose hash this build would compute differently
   (HV_TRANS_CACHE_VERSION 6).

   The memo below is why a lookup costs one hash rather than four: the guesses are all made on the
   same bytes for the same block. It may only answer a buffer nothing has written since it was hashed,
   because the memo does not look at the bytes -- a caller that hashes, changes the buffer and hashes
   again (hv_trans_cache_fingerprint reuses one four-byte word) would be handed the old value. So it
   is armed by its owner, not by the call: hv_translate_replay arms it for the one block it is about
   to look up, and the rest of the process is never served from it. */
static __thread const void *memo_ptr;
static __thread size_t memo_len;
static __thread uint64_t memo_val;
static __thread int memo_armed;

void hv_trans_cache_hash_memo_reset(void) {
    memo_armed = 0;
    memo_ptr = NULL;
    memo_len = 0;
}

/* Inside one lookup the bytes are the block's own and nothing writes them: only the replay path
   asks, and it holds the cache's lock and the block's code across it. */
void hv_trans_cache_hash_memo_arm(void) { memo_armed = 1; }

uint64_t hv_trans_cache_hash(const void *bytes, size_t len) {
    if (memo_armed && bytes && memo_ptr == bytes && memo_len == len) return memo_val;
    const unsigned char *p = bytes;
    size_t left = len;
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (; left >= 8; p += 8, left -= 8) {
        uint64_t w;
        memcpy(&w, p, 8); /* every target this builds for is little-endian */
        h = (h ^ w) * UINT64_C(0x100000001b3);
        h ^= h >> 32;
    }
    for (; left; left--) {
        h ^= *p++;
        h *= UINT64_C(0x100000001b3);
    }
    memo_ptr = bytes;
    memo_len = len;
    memo_val = h;
    return h;
}

/* Quick fingerprint of up to four guest instructions (avail words readable at code): a 24-bit
   never-zero mix, the same for the recording and replay sides because both read the same page's
   words. It is part of the content and spill keys so plans of different code pages at the same
   in-page offset (one-page anchors) no longer share a chain or directory cluster. */
uint32_t hv_trans_cache_code_fp(const uint32_t *code, uint32_t avail) {
    if (!code || !avail) return 1;
    uint32_t n = avail < 4 ? avail : 4;
    uint64_t h = UINT64_C(0x9e3779b97f4a7c15);
    for (uint32_t i = 0; i < n; i++) {
        h ^= (uint64_t)code[i] + UINT64_C(0x9e3779b9) + (h << 6) + (h >> 2);
        h *= UINT64_C(0x100000001b3);
        h ^= h >> 29;
    }
    h ^= h >> 32;
    uint32_t fp = (uint32_t)h & 0xffffffu;
    return fp ? fp : 1;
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
    uint32_t off;   /* where the plan is written in the file */
};

static int blob_order_cmp(const void *a, const void *b) {
    const struct blob_order *x = a, *y = b;
    if (x->page != y->page) return x->page < y->page ? -1 : 1;
    if (x->va != y->va) return x->va < y->va ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx;
}

/* The plans are read straight out of the arena into the file while `saving` holds recording and
   promotion off the arena: that is what lets a save hold no second copy of the live plans. On a
   device near the app's memory limit that copy was the save's whole cost -- a 1 GB arena made the
   cache cost two while the dump was live -- and the moment jetsam took the process
   (docs/trans-cache.md, "Writing it out"). The entry order is the file's entry order; the blobs are
   written in page order, and each blob's offset is taken from the order that was sorted here. */
int hv_trans_cache_dump(HvTransCache *c, const char *path) {
    if (!c || !path || !*path) return -1;
    if (!c->entries && c->count) return -1;
    size_t plen = strlen(path);
    char *tmp = malloc(plen + 5);
    if (!tmp) return -1;
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    pthread_mutex_lock(&c->lock);
    if (c->saving) {
        pthread_mutex_unlock(&c->lock);
        free(tmp);
        return -1;
    }
    size_t count = c->count, arena_len = c->arena_len;
    uint64_t fingerprint = c->fingerprint;
    uint64_t epoch = c->change_epoch; /* what the file will hold: a save that finds it unchanged skips the dump */
    c->dump_fingerprint = fingerprint; /* what this dump writes; the image beside it embeds the same */
    size_t live = 0;
    int whole = 1;
    for (size_t i = 0; whole && i < count; i++) {
        const HvTransCacheEntry *e = &c->entries[i];
        if (!e->plan_len) continue;
        /* A plan that does not lie in this cache's own arena is not one of ours to write. */
        if ((size_t)e->plan_off + e->plan_len > arena_len) whole = 0;
        else live += e->plan_len;
    }
    struct blob_order *order = NULL;
    uint32_t *file_off = NULL;
    unsigned char *used = NULL;
    if (whole && count) {
        order = malloc(count * sizeof *order);
        file_off = malloc(count * sizeof *file_off);
        used = malloc(count);
        if (!order || !file_off || !used) whole = 0;
    }
    if (!whole || (live && !c->arena)) {
        pthread_mutex_unlock(&c->lock);
        free(order);
        free(file_off);
        free(used);
        free(tmp);
        return -1;
    }
    for (size_t i = 0; i < count; i++) {
        const HvTransCacheEntry *e = &c->entries[i];
        order[i] = (struct blob_order){ .page = e->pa >> PLAN_PAGE_BITS, .va = e->va,
                                        .idx = (uint32_t)i, .off = 0 };
        if (!e->plan_len) file_off[i] = e->plan_off;
        /* A replay marks an entry `used` under the lock while the dump streams: it is the one entry
           state that changes, so it is copied here, under the lock. Everything else the file reads
           is still until `saving` is cleared. */
        used[i] = (unsigned char)hv_trans_cache_used(c, i);
    }
    c->saving = 1;
    pthread_mutex_unlock(&c->lock);
    if (count) qsort(order, count, sizeof *order, blob_order_cmp);
    /* The entry table keeps its order; only the blobs move, so each entry's file offset is worked
       out here and written below, while its bytes stay where the arena already has them. */
    size_t written_len = 0;
    for (size_t k = 0; k < count; k++) {
        const HvTransCacheEntry *e = &c->entries[order[k].idx];
        if (!e->plan_len) continue;
        size_t at = align8(written_len);
        order[k].off = (uint32_t)at;
        file_off[order[k].idx] = (uint32_t)at;
        written_len = at + e->plan_len;
    }
    /* Written beside the file and renamed over it: a write the process does not finish (a kill,
       jetsam, a guest panic on the way out) leaves the previous cache whole rather than truncated. */
    int ok = 1;
    FILE *f = fopen(tmp, "wb");
    if (!f) ok = 0;
    /* A megabyte of stdio buffer: the records and blobs are written in small pieces, and the
       default 4 KB buffer turned a 1.5 GB dump into hundreds of thousands of write calls. */
    char *iobuf = NULL;
    if (f && (iobuf = malloc(1u << 20))) setvbuf(f, iobuf, _IOFBF, 1u << 20);
    unsigned char head[8], word[8];
    if (ok) {
        put_u32(head, HV_TRANS_CACHE_MAGIC);
        put_u32(head + 4, HV_TRANS_CACHE_VERSION);
        if (fwrite(head, 1, 8, f) != 8) ok = 0;
    }
    if (ok) { put_u64(word, fingerprint); if (fwrite(word, 1, 8, f) != 8) ok = 0; }
    if (ok) { put_u64(word, (uint64_t)count); if (fwrite(word, 1, 8, f) != 8) ok = 0; }
    if (ok) { put_u64(word, (uint64_t)written_len); if (fwrite(word, 1, 8, f) != 8) ok = 0; }
    /* The 48-byte records go out in batches: one fwrite a few hundred entries instead of one an
       entry (3.4M stdio calls on a full table). */
    enum { REC_BATCH = 512 };
    unsigned char *ebuf = ok && count ? malloc((size_t)REC_BATCH * 48) : NULL;
    size_t en = 0;
    if (ok && count && !ebuf) ok = 0;
    for (size_t i = 0; ok && i < count; i++) {
        const HvTransCacheEntry *e = &c->entries[i];
        unsigned char *rec = ebuf + en * 48;
        memset(rec, 0, 48);
        put_u64(rec + 0, e->va);
        put_u64(rec + 8, e->pa);
        put_u64(rec + 16, e->hash);
        put_u32(rec + 24, e->flags);
        put_u32(rec + 28, file_off[i]);
        put_u32(rec + 32, e->plan_len | (used[i] ? 0x80000000u : 0u));
        rec[36] = e->ninsns;
        /* The one bit of this boot's bookkeeping that earns its place in the file: a plan something
           replayed here is one making room must not drop first on the next boot. Without it a loaded
           cache is dropped by insertion order -- its first boot's oldest plans, which are exactly the
           ones a boot runs first and so exactly the ones worth keeping -- because the eviction's first
           pass ("the oldest plan nothing replayed this boot") finds nothing replayed yet. It rides
           the top bit of plan_len so the three bytes after ninsns can carry the fingerprint. */
        {
            uint32_t fp = hv_trans_cache_entry_fp(e);
            rec[37] = (unsigned char)fp;
            rec[38] = (unsigned char)(fp >> 8);
            rec[39] = (unsigned char)(fp >> 16);
        }
        /* The anchor the plan's addresses are stated in: the boot that recorded it. A plan under no
           anchor (recorded before this boot's was known, or outside the slid image) carries 0 and is
           answered only by a boot whose addresses are the same. */
        put_u64(rec + 40, e->anchor);
        if (++en == REC_BATCH) {
            if (fwrite(ebuf, 1, (size_t)REC_BATCH * 48, f) != (size_t)REC_BATCH * 48) ok = 0;
            en = 0;
        }
    }
    if (ok && en && fwrite(ebuf, 1, en * 48, f) != en * 48) ok = 0;
    free(ebuf);
    /* The blobs, in the grouped order: the gap before each one is at most 7 bytes of alignment. */
    size_t written = 0;
    for (size_t k = 0; ok && k < count; k++) {
        const HvTransCacheEntry *e = &c->entries[order[k].idx];
        if (!e->plan_len) continue;
        size_t at = order[k].off;
        for (; written < at; written++)
            if (fputc(0, f) == EOF) { ok = 0; break; }
        if (!ok) break;
        if (fwrite(c->arena + e->plan_off, 1, e->plan_len, f) != e->plan_len) { ok = 0; break; }
        written = at + e->plan_len;
    }
    /* Nothing reads the arena after the last blob copy: recording may put plans back in it while
       the file is still being flushed and renamed. */
    pthread_mutex_lock(&c->lock);
    c->saving = 0;
    pthread_mutex_unlock(&c->lock);
    if (f) {
        if (fflush(f) != 0) ok = 0;
        if (fclose(f) != 0) ok = 0;
    }
    free(iobuf);
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) unlink(tmp);
    if (ok) {
        pthread_mutex_lock(&c->lock);
        c->dumped_epoch = epoch; /* the file on disk now holds this state: a save before the next change can skip */
        pthread_mutex_unlock(&c->lock);
    }
    free(tmp);
    free(order);
    free(file_off);
    free(used);
    return ok ? 0 : -1;
}

int hv_trans_cache_load_why(HvTransCache *c, const char *path, int *refused) {
    if (refused) *refused = HV_TRANS_CACHE_LOADED;
    if (!c || !path || !*path) {
        if (refused) *refused = HV_TRANS_CACHE_LOAD_MISSING;
        return -1;
    }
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
    if (!f) {
        if (refused) *refused = HV_TRANS_CACHE_LOAD_MISSING;
        return -1;
    }
    int ok = 1;
    unsigned char head[8], word[8];
    uint64_t fingerprint = 0, count = 0, arena_len = 0;
    if (fread(head, 1, 8, f) != 8 || get_u32(head) != HV_TRANS_CACHE_MAGIC ||
        get_u32(head + 4) != HV_TRANS_CACHE_VERSION) {
        ok = 0;
        if (refused) *refused = HV_TRANS_CACHE_LOAD_FORMAT;
    }
    if (ok && (fread(word, 1, 8, f) != 8)) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_HEADER; }
    if (ok) fingerprint = get_u64(word);
    if (ok && (fread(word, 1, 8, f) != 8)) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_HEADER; }
    if (ok) count = get_u64(word);
    if (ok && (fread(word, 1, 8, f) != 8)) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_HEADER; }
    if (ok) arena_len = get_u64(word);
    /* A count or a plan arena larger than this build could ever write is not one of ours (the arena's
        ceiling is machine.c's, 4 GB, the most a 32-bit plan offset can point into). */
    if (ok && (count > (1u << 23) || count * 48ull + arena_len > (4096ull << 20))) {
        ok = 0;
        if (refused) *refused = HV_TRANS_CACHE_LOAD_COUNT;
    }
    if (ok && fingerprint != c->fingerprint) {
        ok = 0;
        if (refused) *refused = HV_TRANS_CACHE_LOAD_FINGERPRINT;
    }
    /* Exactly header, entries and plans, and nothing else. The length is checked here rather than
       by reading one byte past the arena, because the plans are mapped below, not read. */
    size_t arena_off = (size_t)FILE_HEADER + (size_t)count * ENTRY_BYTES;
    if (ok) {
        int seeked = fseek(f, 0, SEEK_END) == 0;
        long end = seeked ? ftell(f) : -1;
        if (!seeked || end < 0 || (size_t)end != arena_off + (size_t)arena_len) {
            ok = 0;
            if (refused) *refused = seeked && end >= 0 ? HV_TRANS_CACHE_LOAD_LENGTH : HV_TRANS_CACHE_LOAD_OPEN;
        }
    }
    HvTransCache n;
    memset(&n, 0, sizeof n);
    if (ok) {
        n.fingerprint = fingerprint;
        n.recording = c->recording;
        size_t cap = (size_t)count + (size_t)count / 8 + 256;   /* room to keep learning this boot */
        /* A boot that configured an entry table for its arena (HV_TRANS_CACHE_MB / 512) keeps exactly
           that capacity, whatever the file says: the table stays where the arena sized it, so the
           gate's percentages hold from boot to boot. Taking the file's own count plus an eighth
           whenever it was larger crept the table (and with it the gate threshold) up a boot at a time
           -- 3,595,117, then 3,706,029 -- while the arena could not grow to match. The +1/8 form is
           only the fallback for a caller that configured no table. (The log of 2026-12-25 showed
           1115470 plans in 514.1 MB of a 1024 MB arena evicting 150778 at a time because the loaded
           table stopped at the file's own size plus an eighth; a configured table answers that the
           same way, by being at least the arena's plan budget.) */
        if (c->capacity) cap = c->capacity;
        if (cap > (1u << 23)) cap = 1u << 23;
        if (cap < (size_t)count) cap = (size_t)count;
        n.entries = calloc(cap, sizeof *n.entries);
        if (!n.entries) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY; }
        else {
            n.capacity = cap;
            n.used_words = (cap + 63u) / 64u;
            n.used_bits = calloc(n.used_words, sizeof *n.used_bits);
            if (!n.used_bits) {
                ok = 0;
                if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY;
            }
        }
        if (ok && fseek(f, (long)FILE_HEADER, SEEK_SET) != 0) {
            ok = 0;
            if (refused) *refused = HV_TRANS_CACHE_LOAD_OPEN;
        }
    }
    for (size_t i = 0; ok && i < (size_t)count; i++) {
        unsigned char rec[48];
        HvTransCacheEntry *e = &n.entries[i];
        if (fread(rec, 1, sizeof rec, f) != sizeof rec) {
            ok = 0;
            if (refused) *refused = HV_TRANS_CACHE_LOAD_LENGTH;
            break;
        }
        e->va = get_u64(rec + 0);
        e->pa = get_u64(rec + 8);
        e->hash = get_u64(rec + 16);
        e->flags = get_u32(rec + 24);
        e->plan_off = get_u32(rec + 28);
        {
            uint32_t plen = get_u32(rec + 32);
            e->plan_len = plen & 0x7fffffffu;
            hv_trans_cache_set_used(&n, i, (plen >> 31) & 1u); /* what came back in the boot that wrote the file */
        }
        e->ninsns = rec[36];
        hv_trans_cache_entry_set_fp(e, (uint32_t)rec[37] | (uint32_t)rec[38] << 8 | (uint32_t)rec[39] << 16);
        e->anchor = get_u64(rec + 40);
        if (e->plan_len == 0) {
            if (e->plan_off == HV_TC_DEAD_OFF) n.tombstones++;   /* a light turn-over's plan-less entry */
            continue;
        }
        if (e->plan_len > HV_TRANS_CACHE_MAX_PLAN || (size_t)e->plan_off + e->plan_len > arena_len) {
            ok = 0;
            if (refused) *refused = HV_TRANS_CACHE_LOAD_ENTRY;
            break;
        }
    }
    if (ok) {
        size_t want = c->arena_capacity;   /* the room this boot asked for */
        if (arena_len && (size_t)arena_len >= want) {
            /* The file holds at least what this boot keeps: map it, entries and plans together, and
               read none of it. A plan is a fault into the file's own page when it is replayed, and
               a page that makes room has to move is copied once (MAP_PRIVATE). */
            void *base = mmap(NULL, arena_off + (size_t)arena_len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(f), 0);
            if (base == MAP_FAILED) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY; }
            else {
                n.map_base = base;
                n.map_len = arena_off + (size_t)arena_len;
                n.mapped = 1;
                n.arena = (unsigned char *)base + arena_off;
                n.arena_capacity = (size_t)arena_len;
            }
        } else if (want && arena_len) {
            /* A smaller file that still holds plans: map its arena where it is and put the room
               this boot configured after it as anonymous pages. A start then costs no read of the
               file into a heap arena and no dirty footprint for pages never replayed; recording
               appends into the tail (or a hole a turn-over frees) and a page the guest writes is
               copied once (MAP_PRIVATE), as the full-file map above is. One reservation covers the
               anonymous tail and the file's pages mapped over its front. */
            size_t page = (size_t)getpagesize();
            size_t aligned_off = arena_off & ~(page - 1);
            size_t pad = arena_off - aligned_off;
            size_t reserve = pad + want;
            void *base = mmap(NULL, reserve, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
            if (base == MAP_FAILED) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY; }
            else {
                size_t file_span = pad + (size_t)arena_len;
                void *mapped = mmap(base, file_span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED,
                                    fileno(f), (off_t)aligned_off);
                if (mapped == MAP_FAILED) {
                    munmap(base, reserve);
                    ok = 0;
                    if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY;
                } else {
                    n.map_base = base;
                    n.map_len = reserve;
                    n.mapped = 1;
                    n.arena = (unsigned char *)base + pad;
                    n.arena_capacity = want;
                }
            }
        } else if (want) {
            /* An empty file has no arena pages to map: the heap arena is the same lazy zero pages,
               and recording grows into them as before. */
            n.arena = calloc(want, 1);
            if (!n.arena) { ok = 0; if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY; }
            else {
                n.arena_capacity = want;
                if (arena_len && fread(n.arena, 1, (size_t)arena_len, f) != (size_t)arena_len) {
                    ok = 0;
                    if (refused) *refused = HV_TRANS_CACHE_LOAD_LENGTH;
                }
            }
        }
    }
    if (ok) n.count = (size_t)count;
    n.arena_len = (size_t)arena_len;
    /* The map covers the arena this load just made, and the file is packed: every unit of it is held,
       so it opens all zero. */
    if (ok && map_open(&n, n.arena_capacity) != 0) {
        ok = 0;
        if (refused) *refused = HV_TRANS_CACHE_LOAD_MEMORY;
    }
    /* What the plans occupy -- which the file packs, so it is the arena minus the gaps alignment
       leaves -- is what the warm-coverage check measures against the configured capacity from
       here on. The plans themselves are not read here: this validation used to touch every
       plan's page, and a warm boot faulted the whole file in before the first block ran -- a
       90% full arena of a few million plans is its 1.75 GB read at the moment the guest's first
       picture is wanted. A plan that does not parse is skipped where it is asked for instead
       (hv_trans_cache_plan answers -1, and the replay translates that block as if it were never
       recorded), which is the same answer the replay gives a plan a turn-over dropped while it
       was being read. */
    for (size_t i = 0; i < n.count; i++) {
        if (!n.entries[i].plan_len) continue;
        n.arena_live += align8(n.entries[i].plan_len);
    }
    fclose(f);
    if (ok && hv_trans_cache_index(&n) != 0) {
        ok = 0;
        if (refused) *refused = HV_TRANS_CACHE_LOAD_INDEX;
    }   /* nothing is placed at load time: the index is all */
    if (!ok) {
        free(n.entries);
        free(n.used_bits);
        if (n.map_base) munmap(n.map_base, n.map_len);
        else free(n.arena);
        free(n.index);
        free(n.content);
        free(n.content_next);
        free(n.free_map);
        hv_trans_cache_reset(c);
        return -1;
    }
    /* Commit into c, keeping its lock and its recording flag: those belong to this run, not to the
       file that was just read. */
    free(c->entries);
    free(c->used_bits);
    release_arena(c);
    free(c->index);
    free(c->content);
    free(c->content_next);
    free(c->free_map);   /* the file is packed: its map is the one this load just made */
    free_map_clear(c);
    c->free_map = n.free_map;
    c->map_units = n.map_units;
    c->free_units = n.free_units;
    c->map_cursor = 0;
    c->entries = n.entries;
    c->capacity = n.capacity;
    c->used_bits = n.used_bits;
    c->used_words = n.used_words;
    c->count = n.count;
    c->tombstones = n.tombstones;
    c->arena = n.arena;
    c->arena_capacity = n.arena_capacity;
    c->arena_len = n.arena_len;
    c->arena_live = n.arena_live;
    c->map_base = n.map_base;
    c->map_len = n.map_len;
    c->mapped = n.mapped;
    c->index = n.index;
    c->index_size = n.index_size;
    c->content = n.content;
    c->content_size = n.content_size;
    c->content_next = n.content_next;
    c->index_next_size = n.index_next_size;
    c->content_legacy = n.content_legacy;
    c->fingerprint = n.fingerprint;
    c->loaded_plans = n.count;
    c->loaded_bytes = n.arena_live;
    /* A file is warm only when it covered at least half the arena: a tiny leftover file (the logs'
       iBoot-only cache from failed boots) has nothing worth defending, and marking it warm stopped a
       cold boot from filling the arena like it should. A smaller file leaves the boot in cold-fill
       mode. */
    c->warm = n.arena_live > 0 && n.arena_live * 2 >= n.arena_capacity;
    c->loaded_warm = c->warm;
    /* The file on disk is this cache as it stands (and carries the fingerprint it was written
       with): a save before the next change has nothing to write. */
    c->dump_fingerprint = n.fingerprint;
    c->change_epoch++;
    c->dumped_epoch = c->change_epoch;
    return 0;
}

int hv_trans_cache_load(HvTransCache *c, const char *path) {
    return hv_trans_cache_load_why(c, path, NULL);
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

/* core/trans_cache.c: translation plans, their file and the lookup index. */
#define _GNU_SOURCE
#include "trans_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

/* A writable fixture root: a sandboxed build machine has no writable /tmp. */
static const char *fixture_root(void) {
    static char with_slash[280];
    const char *root = getenv("TMPDIR");
    if (!root || !*root) root = "/tmp";
    snprintf(with_slash, sizeof with_slash, "%s%s", root, root[strlen(root)-1] == '/' ? "" : "/");
    return with_slash;
}

static const char *tmp_path(void) {
    static char path[280];
    snprintf(path, sizeof path, "%shenge-trans-cache-test.bin", fixture_root());
    return path;
}

static uint64_t le64(const unsigned char *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}
static uint32_t le32(const unsigned char *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The spill's record layout (core/trans_cache.c): a plan blob's length, and the record that holds it. */
static size_t blob_bytes(const HvTransCachePlan *p) {
    size_t n = 16 + p->npool;
    n = (n + 7) & ~(size_t)7;
    n += (size_t)p->npool * 8 + (size_t)p->nhot * 4 + (size_t)p->pool_at * 4 + (size_t)p->nrel * 6;
    n = (n + 7) & ~(size_t)7;
    return n + (size_t)p->nsite * 24;
}
static size_t record_bytes(size_t blob) { return (56 + blob + 7) & ~(size_t)7; }

/* A plan shaped like a small block: two exits, one branch between the parts, one pool pointer. */
static const uint32_t hot_words[5] = { 0xd503201f, 0x14000002, 0x35000015, 0x91000007, 0x14000001 };
static const uint32_t cold_words[4] = { 0xd61f01cf, 0x14000010, 0xd503201f, 0xd503201f };
static const uint64_t pool_values[2] = { 0x4000, 0x1180 };  /* a guest PC, and an offset into the page's code map */
static const uint8_t pool_kinds[2] = { HV_TC_POOL_PC, HV_TC_POOL_CODEPAGES(0) };
static const HvTransCacheRel rels[1] = { { .at = 3, .target = 2, .from_cold = 0 } };
static HvTransCacheSite sites[2] = {
    { .at = 1, .flags = 1, .stub = 4, .cond_at = 2, .target = 0x10080, .cold = 0, .stub_cold = 1, .has_cond = 1, .patched = 0 },
    { .at = 0, .flags = 3, .stub = 0, .cond_at = 0, .target = 0x20000, .cold = 1, .stub_cold = 0, .has_cond = 0, .patched = 1 },
};

static HvTransCachePlan sample_plan(void) {
    HvTransCachePlan p;
    memset(&p, 0, sizeof p);
    p.nhot = 5;
    p.ncold = 6;
    p.pool_at = 4;
    p.npool = 2;
    p.nrel = 1;
    p.nsite = 2;
    p.flat = 0;
    p.hot = hot_words;
    p.cold = cold_words;
    p.pool = pool_values;
    p.kinds = pool_kinds;
    p.rel = rels;
    p.site = sites;
    return p;
}

int main(void) {
    /* init/free */
    HvTransCache c;
    CHECK(hv_trans_cache_init(&c, 4, 4096) == 0);
    CHECK(c.capacity == 4 && c.count == 0 && c.entries != NULL && c.arena_capacity == 4096);
    hv_trans_cache_free(&c);
    CHECK(c.entries == NULL && c.capacity == 0 && c.arena == NULL);

    /* zero capacity is legal (holds nothing) */
    CHECK(hv_trans_cache_init(&c, 0, 0) == 0);
    HvTransCacheEntry e = { .va = 0x1000, .pa = 0x2000, .flags = 3, .ninsns = 7, .hash = 9 };
    CHECK(hv_trans_cache_add(&c, &e) == -1); /* full */
    CHECK(hv_trans_cache_add_plan(&c, &e, NULL) == -1);
    hv_trans_cache_free(&c);

    /* a plan goes in and comes back byte for byte */
    CHECK(hv_trans_cache_init(&c, 8, 1 << 16) == 0);
    HvTransCachePlan p = sample_plan();
    HvTransCacheEntry x = { .va = 0x4000, .pa = 0x8000, .flags = 1, .ninsns = 5, .hash = 0xdeadbeef };
    CHECK(hv_trans_cache_add_plan(&c, &x, &p) == 0);
    CHECK(c.count == 1);
    HvTransCachePlan back;
    CHECK(hv_trans_cache_plan(&c, 0, &back) == 0);
    CHECK(back.nhot == p.nhot && back.ncold == p.ncold && back.pool_at == p.pool_at);
    CHECK(back.npool == p.npool && back.nrel == p.nrel && back.nsite == p.nsite && back.flat == 0);
    CHECK(memcmp(back.hot, hot_words, sizeof hot_words) == 0);
    CHECK(memcmp(back.cold, cold_words, sizeof cold_words) == 0);
    CHECK(back.pool[0] == 0x4000 && back.pool[1] == 0x1180);
    CHECK(back.kinds[0] == HV_TC_POOL_PC && back.kinds[1] == HV_TC_POOL_CODEPAGES(0));
    CHECK(HV_TC_POOL_IS_MAP(back.kinds[1]) && !HV_TC_POOL_IS_MAP(back.kinds[0]));
    CHECK(HV_TC_POOL_PC != HV_TC_POOL_PLAIN && HV_TC_POOL_EXEC_KEY != HV_TC_POOL_PLAIN &&
          HV_TC_POOL_EXEC_KEY != HV_TC_POOL_PC);   /* the kinds are their own, apart from the host pointers */
    CHECK((back.kinds[1] & HV_TC_POOL_RAM_MASK) == 0 && HV_TC_POOL_RAM_HOST(2) - 1u == 2u);
    CHECK(back.rel[0].at == 3 && back.rel[0].target == 2 && back.rel[0].from_cold == 0);
    CHECK(back.site[1].target == 0x20000 && back.site[1].cold == 1 && back.site[1].patched == 1);
    CHECK(back.site[1].slot == 0);   /* never in the file: handed out again on replay */

    /* a metadata-only entry has no plan */
    HvTransCacheEntry y = { .va = 0x5000, .pa = 0x9000, .flags = 1, .ninsns = 3, .hash = 0x55 };
    CHECK(hv_trans_cache_add(&c, &y) == 0);
    CHECK(c.count == 2);
    CHECK(hv_trans_cache_plan(&c, 1, &back) == -1);

    /* the pool's two pointers stay offsets; nothing host-side is written */
    CHECK(c.arena_len > 0 && c.arena != NULL);

    /* dump/load */
    c.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "test", 4);
    CHECK(c.fingerprint != 0);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    HvTransCache c2;
    memset(&c2, 0, sizeof c2);
    CHECK(hv_trans_cache_init(&c2, 0, 0) == 0);
    c2.fingerprint = c.fingerprint;
    CHECK(hv_trans_cache_load(&c2, tmp_path()) == 0);
    CHECK(c2.count == 2 && c2.capacity == 2 + 2 / 8 + 256);   /* room to keep recording this boot */
    CHECK(c2.entries[0].va == 0x4000 && c2.entries[0].hash == 0xdeadbeef && c2.entries[0].ninsns == 5);
    CHECK(c2.entries[1].plan_len == 0);
    CHECK(hv_trans_cache_plan(&c2, 0, &back) == 0 && back.nsite == 2 && back.site[0].target == 0x10080);
    CHECK(hv_trans_cache_find(&c2, 0x4000, 0x8000, 1, 0xdeadbeef, 0) == 0);   /* found through the index */
    CHECK(hv_trans_cache_find(&c2, 0x4000, 0x8000, 1, 0xdeadbeee, 0) == -1);  /* same place, other bytes */
    CHECK(hv_trans_cache_find(&c2, 0x4000, 0x8000, 2, 0xdeadbeef, 0) == -1);  /* other flags */
    CHECK(hv_trans_cache_find(&c2, 0x4001, 0x8000, 1, 0xdeadbeef, 0) == -1);  /* other VA */
    /* A boot whose arena configured a larger entry table keeps it across the load: the file's
       own count plus an eighth is a floor for recording, not a ceiling under the configured room. */
    {
        HvTransCache wide;
        CHECK(hv_trans_cache_init(&wide, 100000, 1 << 16) == 0);
        wide.fingerprint = c.fingerprint;
        CHECK(hv_trans_cache_load(&wide, tmp_path()) == 0);
        CHECK(wide.count == 2 && wide.capacity == 100000);
        hv_trans_cache_free(&wide);
    }

    /* And a boot that configured a smaller table than the file's count plus an eighth keeps its
       configured capacity too: the file's own growth must not creep the table (and with it the
       gate's percentage thresholds) up a boot at a time (2 + 2/8 + 256 would be 258). */
    {
        HvTransCache snug;
        CHECK(hv_trans_cache_init(&snug, 3, 1 << 16) == 0);
        snug.fingerprint = c.fingerprint;
        CHECK(hv_trans_cache_load(&snug, tmp_path()) == 0);
        CHECK(snug.count == 2 && snug.capacity == 3);
        hv_trans_cache_free(&snug);
    }

    /* content-addressed: the same VA and bytes in another physical page keep their plan, the
       entry's own length decides how much is hashed, and another version of the page does not */
    {
        static const uint32_t code_a[5] = { 1, 2, 3, 4, 5 }, code_b[5] = { 1, 2, 3, 4, 6 }, code_c[5] = { 1, 2, 3, 4, 7 };
        HvTransCache cc;
        CHECK(hv_trans_cache_init(&cc, 8, 1 << 12) == 0);
        HvTransCachePlan q = sample_plan();
        HvTransCacheEntry ea = { .va = 0x7000, .pa = 0x9000, .flags = 1, .ninsns = 5,
                                 .hash = hv_trans_cache_hash(code_a, sizeof code_a) };
        HvTransCacheEntry eb = { .va = 0x7000, .pa = 0xA000, .flags = 1, .ninsns = 5,
                                 .hash = hv_trans_cache_hash(code_b, sizeof code_b) };
        CHECK(hv_trans_cache_add_plan(&cc, &ea, &q) == 0);
        CHECK(hv_trans_cache_add_plan(&cc, &eb, &q) == 0);
        /* Another block on the same 16 KB page (0x5000 and 0x7000 share 0x4000): the content
           lookup is keyed by the block's exact VA, not its page, so neither answers for the other
           and a third VA on the page misses without walking them. */
        HvTransCacheEntry es = { .va = 0x5000, .pa = 0xB000, .flags = 1, .ninsns = 5,
                                 .hash = hv_trans_cache_hash(code_b, sizeof code_b) };
        CHECK(hv_trans_cache_add_plan(&cc, &es, &q) == 0);
        uint32_t n = 0;
        CHECK(hv_trans_cache_find_content(&cc, 0x7000, 1, code_a, 5, &n, 0, NULL) == 0 && n == 5);
        CHECK(hv_trans_cache_find_content(&cc, 0x7000, 1, code_b, 5, &n, 0, NULL) == 1 && n == 5);
        CHECK(hv_trans_cache_find_content(&cc, 0x5000, 1, code_b, 5, &n, 0, NULL) == 2 && n == 5);
        CHECK(hv_trans_cache_find_content(&cc, 0x6000, 1, code_b, 5, &n, 0, NULL) == -1); /* nothing at this VA */
        CHECK(hv_trans_cache_find_content(&cc, 0x7000, 1, code_b, 4, &n, 0, NULL) == -1); /* not enough words */
        CHECK(hv_trans_cache_find_content(&cc, 0x7000, 3, code_a, 5, &n, 0, NULL) == -1); /* other flags */
        CHECK(hv_trans_cache_find_content(&cc, 0x7000, 1, code_c, 5, &n, 0, NULL) == -1); /* other bytes */
        CHECK(hv_trans_cache_find_key(&cc, 0x7000, 0xA000, 1, 0, NULL) == 1);            /* the exact index too */
        free(cc.content); cc.content = NULL; cc.content_size = 0;              /* no index: the same rule, walked */
        CHECK(hv_trans_cache_find_content(&cc, 0x7000, 1, code_b, 5, &n, 0, NULL) == 1);
        hv_trans_cache_free(&cc);
    }

    /* One-page anchors: a mapping's anchor is its single 16 KB page, so entry_iv is the in-page
       offset for every page's plans at that offset. The content key carries a fingerprint of the
       first words, so 160 different code pages at one offset each stay findable (without it the
       oldest past the chain cap of 128 were lost) and a page not cached misses at once. */
    {
        enum { NP = 160 };
        HvTransCache pc;
        CHECK(hv_trans_cache_init(&pc, NP + 16, 1 << 20) == 0);
        HvTransCachePlan q = sample_plan();
        static uint32_t code[NP][5];
        for (int i = 0; i < NP; i++) {
            code[i][0] = 0x90000000u + (uint32_t)i;
            code[i][1] = 0x14000002u;
            code[i][2] = 0x35000015u;
            code[i][3] = 0x91000007u;
            code[i][4] = 0x14000001u;
            HvTransCacheEntry x = { .va = 0x1000000ull + (uint64_t)i * 0x4000 + 0x100,
                                    .pa = 0x2000000ull + (uint64_t)i * 0x4000 + 0x100,
                                    .flags = 1, .ninsns = 5, .hash = hv_trans_cache_hash(code[i], sizeof code[i]),
                                    .anchor = 0x1000000ull + (uint64_t)i * 0x4000 };
            hv_trans_cache_entry_set_fp(&x, hv_trans_cache_code_fp(code[i], 4));
            CHECK(hv_trans_cache_add_plan(&pc, &x, &q) == 0);
        }
        uint32_t n = 0;
        for (int i = 0; i < NP; i++) {
            uint64_t va = 0x1000000ull + (uint64_t)i * 0x4000 + 0x100;
            uint64_t anchor = 0x1000000ull + (uint64_t)i * 0x4000;
            CHECK(hv_trans_cache_find_content(&pc, va, 1, code[i], 5, &n, anchor, NULL) == i && n == 5);
        }
        uint32_t fresh[5] = { 0x9f000000u, 0x14000002u, 0x35000015u, 0x91000007u, 0x14000001u };
        CHECK(hv_trans_cache_find_content(&pc, 0x1000000ull + (uint64_t)NP * 0x4000 + 0x100, 1, fresh, 5, &n,
                                          0x1000000ull + (uint64_t)NP * 0x4000, NULL) == -1);
        CHECK(hv_trans_cache_code_fp(NULL, 0) != 0 && hv_trans_cache_code_fp(code[0], 4) != 0);
        hv_trans_cache_free(&pc);
    }

    /* a file from another emitter is refused whole */
    HvTransCache c3;
    memset(&c3, 0, sizeof c3);
    CHECK(hv_trans_cache_init(&c3, 0, 0) == 0);
    c3.fingerprint = c.fingerprint ^ 1;
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == -1);
    CHECK(c3.count == 0 && c3.arena_len == 0);

    hv_trans_cache_free(&c);
    hv_trans_cache_free(&c2);
    hv_trans_cache_free(&c3);

    /* corrupt: bad magic */
    FILE *f = fopen(tmp_path(), "rb+");
    CHECK(f != NULL);
    if (f) { fputc(0, f); fclose(f); }
    CHECK(hv_trans_cache_init(&c3, 0, 0) == 0);
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == -1);
    hv_trans_cache_free(&c3);
    CHECK(hv_trans_cache_dump(&c3, tmp_path()) == 0); /* an empty cache is still a file: header only */

    /* A file from an earlier version is refused for its version, even when every other thing the
       header carries matches: 3 can hold plans written before replay stopped placing what it
       filled (a patched branch into that run's host address), 4 holds the exit stub's slot
       address in its words, and 5 holds a byte-at-a-time hash and no `used` bit. All are of a run
       that is gone, or of values this build would never compute. */
    for (int ver = 3; ver <= 5; ver++) {
        f = fopen(tmp_path(), "rb+");
        CHECK(f != NULL);
        if (f) {
            unsigned char v[4] = {(unsigned char)ver, 0, 0, 0};
            fseek(f, 4, SEEK_SET);   /* magic+version: the version is the second word */
            CHECK(fwrite(v, 1, 4, f) == 4);
            fclose(f);
        }
        CHECK(hv_trans_cache_init(&c3, 0, 0) == 0);
        CHECK(hv_trans_cache_load(&c3, tmp_path()) == -1);   /* c3's fingerprint is 0, as the file's is */
        hv_trans_cache_free(&c3);
    }

    /* corrupt: trailing byte */
    CHECK(hv_trans_cache_init(&c, 2, 1 << 12) == 0);
    c.fingerprint = 7;
    p = sample_plan();
    HvTransCacheEntry z = { .va = 1, .pa = 2, .flags = 0, .ninsns = 1, .hash = 3 };
    CHECK(hv_trans_cache_add_plan(&c, &z, &p) == 0);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    hv_trans_cache_free(&c);
    f = fopen(tmp_path(), "ab");
    CHECK(f != NULL);
    if (f) { fputc(0, f); fclose(f); }
    CHECK(hv_trans_cache_init(&c3, 0, 0) == 0);
    c3.fingerprint = 7;
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == -1);
    hv_trans_cache_free(&c3);

    /* corrupt: a plan that does not parse (its length made too short) is skipped, not refused:
        the load no longer reads every plan (that faulted the whole file in), so the bad plan is
        answered -1 when the replay asks for it, and the block translates. */
    CHECK(hv_trans_cache_init(&c, 2, 1 << 12) == 0);
    c.fingerprint = 7;
    CHECK(hv_trans_cache_add_plan(&c, &z, &p) == 0);
    uint32_t plan_len = c.entries[0].plan_len;
    CHECK(plan_len > 12);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    hv_trans_cache_free(&c);
    f = fopen(tmp_path(), "rb+");
    CHECK(f != NULL);
    if (f) { /* the plan_len field of the only entry: 8 header + 8+8+8 + 32 into the file */
        fseek(f, 32 + 32, SEEK_SET);
        unsigned char b[4];
        for (int i = 0; i < 4; i++) b[i] = (unsigned char)((plan_len - 4) >> (i * 8));
        CHECK(fwrite(b, 1, 4, f) == 4);
        fclose(f);
    }
    CHECK(hv_trans_cache_init(&c3, 0, 0) == 0);
    c3.fingerprint = 7;
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == 0);
    CHECK(c3.count == 1);
    HvTransCachePlan bad_plan;
    CHECK(hv_trans_cache_plan(&c3, 0, &bad_plan) == -1);   /* the replay skips it and translates */
    hv_trans_cache_free(&c3);

    /* arena full: the plan is not added and the count does not move */
    CHECK(hv_trans_cache_init(&c, 4, 64) == 0);   /* smaller than one plan */
    CHECK(hv_trans_cache_add_plan(&c, &z, &p) == -1);
    CHECK(c.count == 0 && c.arena_len == 0);
    CHECK(hv_trans_cache_add(&c, &z) == 0);       /* metadata still fits */
    hv_trans_cache_free(&c);

    /* a full arena makes room instead of freezing for ever: the plans nothing replayed go first,
       the plan something did replay stays, and every surviving plan still parses where it lay. The
       fill stops at the plan that leaves less than one plan's room in the tail -- a cache that never
       fills now (a turn-over is a run of set bits, not a compaction) would otherwise keep turning
       over as it is filled, and the count this test reads is the one before the turn-over it makes. */
    CHECK(hv_trans_cache_init(&c, 64, 1024) == 0);
    size_t unit = 0;
    HvTransCacheEntry k = { .flags = 1, .ninsns = 5 };
    for (int i = 0; i < 64; i++) {
        k.va = 0x10000 + (uint64_t)i * 4, k.pa = 0x20000 + (uint64_t)i * 4, k.hash = (uint64_t)i + 1;
        if (hv_trans_cache_add_plan(&c, &k, &p) != 0) break;
        if (!unit) unit = c.entries[0].plan_len;
        if (c.arena_capacity - c.arena_len < unit) break;   /* the next one has to make room */
    }
    CHECK(unit > 0 && c.count > 1);
    CHECK(c.arena_capacity - c.arena_len < unit); /* full to the last plan that fit */
    size_t filled = c.count;
    uint64_t replayed_va = c.entries[0].va, replayed_pa = c.entries[0].pa;
    hv_trans_cache_set_used(&c, 0, 1); /* what replay_fill marks */
    HvTransCacheEntry extra = { .va = 0xabcdef0, .pa = 0x1234560, .flags = 2, .ninsns = 5, .hash = 99 };
    CHECK(hv_trans_cache_add_plan(&c, &extra, &p) == 0);
    /* The table had room, so the dropped plans' entries stay, plan-less: the count holds (plus the
       one plan that asked), what dropped is the tombstones, and the arena has its bytes back. */
    CHECK(c.count == filled + 1 && c.evicted > 0 && c.tombstones > 0 && c.arena_len <= c.arena_capacity);
    int kept = 0, newest = 0;
    for (size_t i = 0; i < c.count; i++) {
        if (c.entries[i].va == replayed_va) kept = 1;
        if (c.entries[i].va == extra.va) newest = 1;
        if (c.entries[i].plan_len) CHECK(hv_trans_cache_plan(&c, i, &back) == 0);
    }
    CHECK(kept && newest);
    CHECK(!hv_trans_cache_used(&c, c.count - 1)); /* a new plan is not marked as replayed */
    CHECK(hv_trans_cache_find_key(&c, replayed_va, replayed_pa, 1, 0, NULL) >= 0); /* the index was built again */
    CHECK(hv_trans_cache_find_key(&c, extra.va, extra.pa, 2, 0, NULL) >= 0);
    hv_trans_cache_free(&c);

    /* the mark is spent by the turn-over that honoured it: a plan that came back before it is kept
       through that one and goes first in the next unless it came back again since -- what makes room
       keeps is what was asked for since its last turn-over, not what was asked for once */
    CHECK(hv_trans_cache_init(&c, 64, 1024) == 0);
    for (int i = 0; i < 64; i++) {
        k.va = 0x30000 + (uint64_t)i * 4, k.pa = 0x40000 + (uint64_t)i * 4, k.hash = (uint64_t)i + 1;
        if (hv_trans_cache_add_plan(&c, &k, &p) != 0) break;
        if (c.arena_capacity - c.arena_len < c.entries[0].plan_len) break;   /* full, as above */
    }
    CHECK(c.count > 1);
    uint64_t came_va = c.entries[0].va, came_pa = c.entries[0].pa;
    hv_trans_cache_set_used(&c, 0, 1);                 /* it came back before this turn-over */
    HvTransCacheEntry came = { .va = 0xabcdef8, .pa = 0x1234568, .flags = 2, .ninsns = 5, .hash = 97 };
    CHECK(hv_trans_cache_add_plan(&c, &came, &p) == 0); /* the arena is full: making room runs */
    int at = hv_trans_cache_find_key(&c, came_va, came_pa, 1, 0, NULL);
    CHECK(at >= 0);                                    /* what came back is kept ... */
    CHECK(!hv_trans_cache_used(&c, at));               /* ... and its mark went with the turn-over */
    uint64_t ev0 = c.evicted;
    for (int i = 0; i < 256 && c.evicted == ev0; i++) {
        HvTransCacheEntry more = { .va = 0x50000 + (uint64_t)i * 4, .pa = 0x60000 + (uint64_t)i * 4,
                                   .flags = 3, .ninsns = 5, .hash = 300 + (uint64_t)i };
        if (hv_trans_cache_add_plan(&c, &more, &p) != 0) break;
    }
    CHECK(c.evicted > ev0);
    CHECK(hv_trans_cache_find_key(&c, came_va, came_pa, 1, 0, NULL) < 0); /* not asked for again: it goes first */
    hv_trans_cache_free(&c);

    /* A turn-over moves no plan: what it keeps stays at the offset it was written at, and what it
       drops is the arena the next plans are placed in. The compaction it used to do is the stall this
       replaced -- three quarters of a 256 MB arena moved under the cache's lock, 1.2 to 8.7 s of a
       stopped guest (`making room took 8746 ms (... move 8743 ms)`, log of 2026-12-23). */
    {
        HvTransCache mv;
        CHECK(hv_trans_cache_init(&mv, 64, 1024) == 0);
        HvTransCachePlan mp = sample_plan();
        HvTransCacheEntry me = { .flags = 1, .ninsns = 5 };
        size_t filled = 0;
        for (int i = 0; i < 64; i++) {
            me.va = 0x10000 + (uint64_t)i * 4, me.pa = 0x20000 + (uint64_t)i * 4, me.hash = (uint64_t)i + 1;
            if (hv_trans_cache_add_plan(&mv, &me, &mp) != 0) break;
            filled++;
            if (mv.arena_capacity - mv.arena_len < mv.entries[0].plan_len) break;   /* full */
        }
        CHECK(filled > 2 && mv.arena_capacity - mv.arena_len < mv.entries[0].plan_len);
        uint32_t off[64];
        for (size_t i = 0; i < filled; i++) off[i] = mv.entries[i].plan_off;
        hv_trans_cache_set_used(&mv, 1, 1);   /* what a replay marks */
        HvTransCacheEntry mex = { .va = 0xabcdef0, .pa = 0x1234560, .flags = 2, .ninsns = 5, .hash = 99 };
        CHECK(hv_trans_cache_add_plan(&mv, &mex, &mp) == 0);
        CHECK(mv.evicted > 0);
        int kept = hv_trans_cache_find_key(&mv, 0x10004, 0x20004, 1, 0, NULL);   /* entries[1]'s key */
        CHECK(kept >= 0 && mv.entries[kept].plan_off == off[1]);        /* not moved: where it was */
        CHECK(mv.entries[mv.count - 1].plan_off < off[filled - 1]);     /* the new one took a hole */
        for (size_t i = 0; i < mv.count; i++)
            if (mv.entries[i].plan_len) CHECK(hv_trans_cache_plan(&mv, i, &back) == 0);
        hv_trans_cache_free(&mv);
    }

    /* No run anywhere is the size of the plan that is waiting: the packing pass used to answer that
       on the record path, and it is a knob now. The boot of 2026-12-22 (build 0929f69c968d) paid
       `packed a scattered arena in 3067 ms` for one -- the whole live arena moved under the cache's
       lock, by faulting, while every guest CPU waited on it -- for a plan that is worth a
       re-translation the next time its block runs. The retry that looks over the whole free map runs
       before the pass is even asked for, so what reaches the question is a plan no run anywhere can
       hold. */
    {
        HvTransCache sc;
        CHECK(hv_trans_cache_init(&sc, 512, 1 << 16) == 0);   /* 64 KB of arena, the table never the limit */
        HvTransCachePlan sp = sample_plan();
        size_t filled = 0;
        for (int i = 0; i < 512; i++) {
            HvTransCacheEntry f = { .va = 0x70000 + (uint64_t)i * 4, .pa = 0x80000 + (uint64_t)i * 4,
                                    .flags = 1, .ninsns = 5, .hash = 400 + (uint64_t)i };
            if (hv_trans_cache_add_plan(&sc, &f, &sp) != 0) break;
            filled++;
            if (sc.arena_capacity - sc.arena_len < sc.entries[0].plan_len) break;   /* the tail is spent */
        }
        CHECK(filled > 8);
        /* every other plan came back this boot, so the turn-over keeps them and drops the rest: the
           holes are one plan wide, and after it no run anywhere is more than one plan */
        for (size_t i = 0; i < filled; i += 2) hv_trans_cache_set_used(&sc, i, 1);
        static const uint32_t big_hot[1024] = { 0xd503201f };   /* nops, and the test reads them back */
        HvTransCachePlan big = sample_plan();
        big.nhot = 1024, big.hot = big_hot, big.ncold = 0, big.cold = NULL;
        big.pool_at = 0, big.npool = 0, big.pool = NULL, big.kinds = NULL;
        big.nrel = 0, big.rel = NULL, big.nsite = 0, big.site = NULL;
        HvTransCacheEntry bige = { .va = 0x90000, .pa = 0xa0000, .flags = 1, .ninsns = 8, .hash = 777 };
        unsetenv("HV_TRANS_CACHE_PACK");   /* the default this test starts from */
        CHECK(hv_trans_cache_add_plan(&sc, &bige, &big) == -1);  /* no run fits: not recorded, no pass */
        CHECK(hv_trans_cache_find_key(&sc, 0x90000, 0xa0000, 1, 0, NULL) == -1);
        setenv("HV_TRANS_CACHE_PACK", "1", 1);
        CHECK(hv_trans_cache_add_plan(&sc, &bige, &big) == 0);   /* the pass packs, and the plan is placed */
        HvTransCachePlan bigback;
        int bat = hv_trans_cache_find_key(&sc, 0x90000, 0xa0000, 1, 0, NULL);
        CHECK(bat >= 0 && hv_trans_cache_plan(&sc, (size_t)bat, &bigback) == 0);
        CHECK(bigback.nhot == 1024 && memcmp(bigback.hot, big_hot, sizeof big_hot) == 0);
        unsetenv("HV_TRANS_CACHE_PACK");
        hv_trans_cache_free(&sc);
    }

    /* A plan recorded under one boot's text anchor is answered in another whose image sits
       elsewhere: the guest slides its kernel image every boot (the logs of 2026-12-23 read five
       different virtual bases over one physical one), so a plan keyed on the bare VA is dead
       weight the moment the next boot starts. The lookup keys are published in the invariant --
       the VA less the anchor the plan was recorded under -- which is the same value every boot
       computes for the same block, and placement moves the plan's guest addresses by the slide;
       the bytes' hash still decides. */
    {
        uint64_t anchor_a = 0xfffffe0020000000ull, anchor_b = 0xfffffe0034000000ull;
        static const uint32_t ab_code[5] = { 0xd503201f, 0x14000002, 0x35000015, 0x91000007, 0x14000001 };
        uint64_t ab_print = hv_trans_cache_fingerprint(NULL, 0, "anchor", 6);   /* the writer's and the reader's fingerprint: the same */
        /* inside and outside the slid image: the image moves as one piece, and anything far from
           it (user space) does not move with it at all */
        CHECK(hv_trans_cache_entry_anchor(anchor_a, anchor_a + 0x123000) == anchor_a);
        CHECK(hv_trans_cache_entry_anchor(anchor_a, 0x1000) == 0);
        CHECK(hv_trans_cache_entry_anchor(0, anchor_a + 0x123000) == 0);
        HvTransCache ab;
        CHECK(hv_trans_cache_init(&ab, 8, 1 << 16) == 0);
        hv_trans_cache_set_anchor(&ab, anchor_a);
        CHECK(ab.anchor == anchor_a);
        HvTransCachePlan ap = sample_plan();
        HvTransCacheSite ap_sites[2];
        memcpy(ap_sites, ap.site, sizeof ap_sites);
        uint64_t ap_pool[2];
        memcpy(ap_pool, ap.pool, sizeof ap_pool);
        ap_sites[0].target = anchor_a + 0x456000;   /* a branch target inside the image */
        ap_sites[1].target = anchor_a + 0x789000;
        ap_pool[0] = anchor_a + 0xabc000;           /* a pooled symbol address, which moves with it */
        /* ap_pool[1] is a code-map offset by its kind, and the kind decides, not the value's range */
        ap.site = ap_sites, ap.pool = ap_pool;
        HvTransCacheEntry ae = { .va = anchor_a + 0x123000, .pa = 0x70123000, .flags = 1, .ninsns = 5,
                                 .hash = hv_trans_cache_hash(ab_code, sizeof ab_code),
                                 .anchor = hv_trans_cache_entry_anchor(anchor_a, anchor_a + 0x123000) };
        CHECK(ae.anchor == anchor_a);
        CHECK(hv_trans_cache_add_plan(&ab, &ae, &ap) == 0);
        CHECK(hv_trans_cache_find_key(&ab, anchor_a + 0x123000, 0x70123000, 1, ab.anchor, NULL) == 0);  /* this boot's space */
        ab.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "anchor", 6);
        CHECK(hv_trans_cache_dump(&ab, tmp_path()) == 0);
        hv_trans_cache_free(&ab);
        HvTransCache ab2;
        memset(&ab2, 0, sizeof ab2);
        CHECK(hv_trans_cache_init(&ab2, 0, 0) == 0);
        ab2.fingerprint = ab_print;
        CHECK(hv_trans_cache_load(&ab2, tmp_path()) == 0);
        CHECK(ab2.entries[0].anchor == anchor_a);   /* the anchor crossed the file with the plan */
        CHECK(hv_trans_cache_find_key(&ab2, anchor_a + 0x123000, 0x70123000, 1, 0, NULL) < 0);  /* the old space: not answered */
        hv_trans_cache_set_anchor(&ab2, anchor_b);
        CHECK(hv_trans_cache_find_key(&ab2, anchor_b + 0x123000, 0x70123000, 1, ab2.anchor, NULL) == 0); /* the invariant: answered */
        uint32_t ninsns = 0;
        CHECK(hv_trans_cache_find_content(&ab2, anchor_b + 0x123000, 1, ab_code, 5, &ninsns, ab2.anchor, NULL) == 0 && ninsns == 5);
        CHECK(hv_trans_cache_find_content(&ab2, anchor_a + 0x123000, 1, ab_code, 5, &ninsns, 0, NULL) == -1);
        hv_trans_cache_free(&ab2);

        /* the ring holds records of several boots: a record appended under one boot's anchor is
           answered in another's at the invariant address, and keeps its own anchor for placement to
           slide its addresses from (use_plan, core/translate.c). */
        char apath[280], afile[288];
        snprintf(apath, sizeof apath, "%shenge-trans-cache-test-anchor", fixture_root());
        snprintf(afile, sizeof afile, "%s.spill", apath);
        remove(afile);
        setenv("HV_SPILL_RELEASE_MB", "0", 1);
        HvTransCache s1;
        CHECK(hv_trans_cache_init(&s1, 2, 4096) == 0);
        s1.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "anchor", 6);
        CHECK(hv_trans_cache_spill(&s1, apath, 8) == 0);
        hv_trans_cache_set_anchor(&s1, anchor_a);
        HvTransCachePlan q = sample_plan();
        HvTransCacheSite q_sites[2];
        memcpy(q_sites, q.site, sizeof q_sites);
        q_sites[0].target = anchor_a + 0x456000;
        q_sites[1].target = anchor_a + 0x789000;
        q.site = q_sites;
        HvTransCacheEntry se = { .va = anchor_a + 0x123000, .pa = 0x70123000, .flags = 1, .ninsns = 5,
                                 .hash = hv_trans_cache_hash(ab_code, sizeof ab_code), .anchor = anchor_a };
        CHECK(hv_trans_cache_spill_put(&s1, &se, &q) == 0);
        hv_trans_cache_free(&s1);   /* closes the ring: the record is on the disk */
        HvTransCache s2;
        CHECK(hv_trans_cache_init(&s2, 2, 4096) == 0);
        s2.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "anchor", 6);
        CHECK(hv_trans_cache_spill(&s2, apath, 8) == 0);   /* the same ring, reopened */
        hv_trans_cache_set_anchor(&s2, anchor_b);
        HvTransCachePlan out;
        CHECK(hv_trans_cache_spill_plan(&s2, anchor_b + 0x123000, 0x70123000, 1,
                                        hv_trans_cache_hash(ab_code, sizeof ab_code), NULL, 0, &out, s2.anchor) == 0);
        CHECK(out.nsite == q.nsite && out.site[0].target == anchor_a + 0x456000);   /* the recording boot's addresses */
        HvTransCacheEntry rec;
        CHECK(hv_trans_cache_spill_replay(&s2, anchor_b + 0x123000, 0x70123000, 1, 0,
                                          ab_code, 5, &out, NULL, &rec, s2.anchor) == 0);
        CHECK(rec.anchor == anchor_a);   /* the plan's own anchor, for promoting it and for the slide */
        /* the raw address of the recording boot is another key: not answered in the invariant space */
        CHECK(hv_trans_cache_spill_plan(&s2, anchor_a + 0x123000, 0x70123000, 1,
                                        hv_trans_cache_hash(ab_code, sizeof ab_code), NULL, 0, &out, 0) < 0);
        hv_trans_cache_free(&s2);
        remove(afile);
    }

    /* a dump over the file that is there replaces it whole, and leaves no temporary beside it */
    CHECK(hv_trans_cache_init(&c, 4, 1 << 12) == 0);
    c.fingerprint = 11;
    CHECK(hv_trans_cache_add_plan(&c, &z, &p) == 0);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    {
        char tmp[256];
        snprintf(tmp, sizeof tmp, "%s.tmp", tmp_path());
        FILE *t = fopen(tmp, "rb");
        CHECK(t == NULL); /* renamed away, not left */
        if (t) fclose(t);
    }
    /* "used" is the one piece of this boot's bookkeeping that goes in the file: what came back in the
       boot that wrote it is what making room on the next one must not drop first */
    hv_trans_cache_set_used(&c, 0, 1);
    CHECK(hv_trans_cache_dump(&c, tmp_path()) == 0);
    hv_trans_cache_free(&c);
    CHECK(hv_trans_cache_init(&c3, 0, 0) == 0);
    c3.fingerprint = 11;
    CHECK(hv_trans_cache_load(&c3, tmp_path()) == 0);
    CHECK(c3.count == 1 && hv_trans_cache_used(&c3, 0));
    hv_trans_cache_free(&c3);

    /* reset keeps the allocation and drops the plans */
    CHECK(hv_trans_cache_init(&c, 4, 1 << 12) == 0);
    CHECK(hv_trans_cache_add_plan(&c, &z, &p) == 0);
    hv_trans_cache_reset(&c);
    CHECK(c.count == 0 && c.arena_len == 0 && c.capacity == 4 && c.arena != NULL && c.index == NULL);
    hv_trans_cache_free(&c);

    /* the bytes' hash: stable, and one byte matters */
    {
        const char a[] = "a translated block";
        const char b[] = "a translated blocK";
        CHECK(hv_trans_cache_hash(a, sizeof a - 1) == hv_trans_cache_hash(a, sizeof a - 1));
        CHECK(hv_trans_cache_hash(a, sizeof a - 1) != hv_trans_cache_hash(b, sizeof b - 1));
        uint64_t h = hv_trans_cache_hash(a, sizeof a - 1);
        CHECK(h == ((h ^ 0) * 1) + 0 || h != 0);
    }

    /* the fingerprint covers the knobs and whatever the caller adds */
    {
        int knobs[3] = { 1, 2, 3 };
        uint64_t a = hv_trans_cache_fingerprint(knobs, 3, "x", 1);
        knobs[2] = 4;
        uint64_t b = hv_trans_cache_fingerprint(knobs, 3, "x", 1);
        CHECK(a != b);
        knobs[2] = 3;
        CHECK(hv_trans_cache_fingerprint(knobs, 3, "x", 1) == a);
        CHECK(hv_trans_cache_fingerprint(knobs, 3, "y", 1) != a);
    }

    /* the hash is memoized while armed, and only then: a lookup asks four places and pays one pass, and
       a caller that reuses its buffer between calls (the fingerprint does) is never handed an old value */
    {
        static uint32_t bytes_a[4] = { 1, 2, 3, 4 }, bytes_b[4] = { 1, 2, 3, 5 };
        uint64_t ha = hv_trans_cache_hash(bytes_a, sizeof bytes_a);
        hv_trans_cache_hash_memo_arm();
        CHECK(hv_trans_cache_hash(bytes_a, sizeof bytes_a) == ha);   /* armed: one pass, then the memo */
        CHECK(hv_trans_cache_hash(bytes_a, sizeof bytes_a) == ha);
        hv_trans_cache_hash_memo_reset();
        bytes_b[0] = 9;
        CHECK(hv_trans_cache_hash(bytes_b, sizeof bytes_b) == hv_trans_cache_hash(bytes_b, sizeof bytes_b));
        /* the same buffer, rewritten, is not the old value: never served from the memo when disarmed */
        uint64_t hb = hv_trans_cache_hash(bytes_b, sizeof bytes_b);
        hv_trans_cache_hash_memo_arm();
        CHECK(hv_trans_cache_hash(bytes_b, sizeof bytes_b) == hb);
        bytes_b[1] = 7;
        hv_trans_cache_hash_memo_reset();
        CHECK(hv_trans_cache_hash(bytes_b, sizeof bytes_b) != hb);
    }

    /* env hook */
    setenv("HV_TRANS_CACHE", "/tmp/henge-cache.bin", 1);
    CHECK(hv_trans_cache_env_path() != NULL);
    CHECK(strcmp(hv_trans_cache_env_path(), "/tmp/henge-cache.bin") == 0);
    CHECK(hv_trans_cache_dump_env() != NULL);
    CHECK(hv_trans_cache_load_env() != NULL);
    unsetenv("HV_TRANS_CACHE");
    unsetenv("HV_TRANS_CACHE_PATH");
    unsetenv("HV_CACHE_FILE");

    /* a load maps the file's plans (nothing is read into the heap) and writes grouped by page:
       the two plans a guest page has were translated apart and are written beside each other */
    {
        HvTransCache big, mapped;
        CHECK(hv_trans_cache_init(&big, 8, 1 << 16) == 0);
        big.fingerprint = 21;
        static const uint32_t acode[5] = { 0xaaaa0001, 0xaaaa0002, 0xaaaa0003, 0xaaaa0004, 0xaaaa0005 };
        HvTransCacheEntry a = { .va = 0x1000, .pa = 0x20000, .flags = 1, .ninsns = 5,
                                .hash = hv_trans_cache_hash(acode, sizeof acode) };
        HvTransCacheEntry b = { .va = 0x3000, .pa = 0x60000, .flags = 1, .ninsns = 5, .hash = 0xb1 };
        HvTransCacheEntry a2 = { .va = 0x1004, .pa = 0x20004, .flags = 1, .ninsns = 5, .hash = 0xa2 };
        HvTransCachePlan q = sample_plan();
        CHECK(hv_trans_cache_add_plan(&big, &a, &q) == 0);   /* page 8 */
        CHECK(hv_trans_cache_add_plan(&big, &b, &q) == 0);   /* page 24 */
        CHECK(hv_trans_cache_add_plan(&big, &a2, &q) == 0);  /* page 8, translated after page 24 */
        CHECK(hv_trans_cache_dump(&big, tmp_path()) == 0);
        hv_trans_cache_free(&big);

        CHECK(hv_trans_cache_init(&mapped, 0, 0) == 0);      /* this boot asked for no heap arena */
        mapped.fingerprint = 21;
        CHECK(hv_trans_cache_load(&mapped, tmp_path()) == 0);
        CHECK(mapped.mapped == 1 && mapped.map_base != NULL && mapped.map_len > 0);
        CHECK(((uintptr_t)mapped.arena & 7u) == 0);          /* a plan's pool is read as uint64_t */
        CHECK(mapped.arena_capacity == mapped.arena_len);
        {
            int ia = hv_trans_cache_find_key(&mapped, a.va, a.pa, 1, 0, NULL);
            int ia2 = hv_trans_cache_find_key(&mapped, a2.va, a2.pa, 1, 0, NULL);
            CHECK(ia >= 0 && ia2 >= 0);
            uint32_t n = 0;
            CHECK(hv_trans_cache_find_content(&mapped, a.va, 1, acode, 5, &n, 0, NULL) == ia && n == 5);
            uint32_t oa = mapped.entries[ia].plan_off, oa2 = mapped.entries[ia2].plan_off;
            uint32_t la = mapped.entries[ia].plan_len, la2 = mapped.entries[ia2].plan_len;
            CHECK(oa < oa2 ? oa2 == ((oa + la + 7u) & ~7u) : oa == ((oa2 + la2 + 7u) & ~7u));
        }
        HvTransCachePlan back2;
        CHECK(hv_trans_cache_plan(&mapped, 0, &back2) == 0 && memcmp(back2.hot, hot_words, sizeof hot_words) == 0);
        /* recording into a mapping makes room inside it and the file is still one cache */
        static const uint32_t fcode[5] = { 0xbbbb0001, 0xbbbb0002, 0xbbbb0003, 0xbbbb0004, 0xbbbb0005 };
        HvTransCacheEntry fresh = { .va = 0x9000, .pa = 0x20080, .flags = 1, .ninsns = 5,
                                    .hash = hv_trans_cache_hash(fcode, sizeof fcode) };
        CHECK(hv_trans_cache_add_plan(&mapped, &fresh, &q) == 0);
        CHECK(hv_trans_cache_find_key(&mapped, fresh.va, fresh.pa, 1, 0, NULL) >= 0);
        CHECK(hv_trans_cache_dump(&mapped, tmp_path()) == 0);
        hv_trans_cache_free(&mapped);

        HvTransCache again;
        CHECK(hv_trans_cache_init(&again, 0, 0) == 0);
        again.fingerprint = 21;
        CHECK(hv_trans_cache_load(&again, tmp_path()) == 0);
        CHECK(hv_trans_cache_find_key(&again, fresh.va, fresh.pa, 1, 0, NULL) >= 0);
        uint32_t n = 0;
        CHECK(hv_trans_cache_find_content(&again, fresh.va, 1, fcode, 5, &n, 0, NULL) >= 0);
        hv_trans_cache_free(&again);
    }

    /* a file smaller than the arena this boot asked for is read into that arena, so recording keeps
       the room it configured -- and an empty file is not "no room at all" */
    {
        HvTransCache tiny, roomy;
        CHECK(hv_trans_cache_init(&tiny, 2, 1 << 12) == 0);
        tiny.fingerprint = 22;
        CHECK(hv_trans_cache_dump(&tiny, tmp_path()) == 0);   /* empty: header only */
        hv_trans_cache_free(&tiny);
        CHECK(hv_trans_cache_init(&roomy, 0, 1 << 16) == 0);
        roomy.fingerprint = 22;
        CHECK(hv_trans_cache_load(&roomy, tmp_path()) == 0);
        CHECK(roomy.mapped == 0 && roomy.count == 0 && roomy.arena != NULL && roomy.arena_capacity == (1 << 16));
        HvTransCacheEntry z2 = { .va = 0x1000, .pa = 0x2000, .flags = 1, .ninsns = 5, .hash = 5 };
        HvTransCachePlan q = sample_plan();
        CHECK(hv_trans_cache_add_plan(&roomy, &z2, &q) == 0);  /* recording goes on */
        hv_trans_cache_free(&roomy);
    }

    /* a non-empty file smaller than the arena this boot asked for is mapped where it is, with the
       configured room added as an anonymous tail, so loading costs no heap copy of the plans and
       recording still grows past the file's own bytes into the tail */
    {
        HvTransCache src, grown;
        CHECK(hv_trans_cache_init(&src, 4, 1 << 12) == 0);
        src.fingerprint = 23;
        HvTransCachePlan q = sample_plan();
        HvTransCacheEntry s1 = { .va = 0x11000, .pa = 0x22000, .flags = 1, .ninsns = 5, .hash = 11 };
        CHECK(hv_trans_cache_add_plan(&src, &s1, &q) == 0);
        CHECK(hv_trans_cache_dump(&src, tmp_path()) == 0);
        size_t file_arena = src.arena_len;
        hv_trans_cache_free(&src);
        CHECK(file_arena > 0);
        CHECK(hv_trans_cache_init(&grown, 64, 1 << 16) == 0);
        grown.fingerprint = 23;
        CHECK(hv_trans_cache_load(&grown, tmp_path()) == 0);
        CHECK(grown.mapped == 1 && grown.map_base != NULL && grown.arena_capacity == (1 << 16));
        CHECK(grown.arena_len == file_arena && grown.count == 1);
        HvTransCachePlan back;
        CHECK(hv_trans_cache_plan(&grown, 0, &back) == 0 && back.nhot == q.nhot && back.hot[0] == hot_words[0]);
        /* Add enough plans to pass the file's last mapped page into the anonymous tail. */
        for (int i = 0; i < 40; i++) {
            HvTransCacheEntry more = { .va = 0x20000 + (uint64_t)i * 0x40, .pa = 0x30000 + (uint64_t)i * 0x40,
                                       .flags = 1, .ninsns = 5, .hash = (uint64_t)(100 + i) };
            CHECK(hv_trans_cache_add_plan(&grown, &more, &q) == 0);
        }
        CHECK(grown.arena_len > 4096 && grown.count == 41);
        CHECK(hv_trans_cache_plan(&grown, 0, &back) == 0 && back.hot[0] == hot_words[0]);
        CHECK(hv_trans_cache_plan(&grown, 40, &back) == 0 && back.nhot == q.nhot);
        CHECK(hv_trans_cache_find_key(&grown, s1.va, s1.pa, 1, 0, NULL) == 0);
        CHECK(hv_trans_cache_dump(&grown, tmp_path()) == 0);
        hv_trans_cache_free(&grown);
        HvTransCache regrown;
        CHECK(hv_trans_cache_init(&regrown, 0, 0) == 0);
        regrown.fingerprint = 23;
        CHECK(hv_trans_cache_load(&regrown, tmp_path()) == 0);
        CHECK(regrown.count == 41 && hv_trans_cache_plan(&regrown, 40, &back) == 0 && back.hot[0] == hot_words[0]);
        hv_trans_cache_free(&regrown);
    }

    /* the hot window: a key is new once and hot after, the flags are part of the key, and a reset forgets it */
    {
        HvTransCache h;
        CHECK(hv_trans_cache_init(&h, 4, 4096) == 0);
        CHECK(hv_trans_cache_hot(&h, 0x4000, 0x8000, 1) == 0);
        CHECK(hv_trans_cache_hot(&h, 0x4000, 0x8000, 1) == 1);
        CHECK(hv_trans_cache_hot(&h, 0x4000, 0x8000, 3) == 0);
        CHECK(h.hot_seen != NULL && h.hot_bits != 0);
        hv_trans_cache_reset(&h);
        CHECK(hv_trans_cache_hot(&h, 0x4000, 0x8000, 1) == 0);
        hv_trans_cache_free(&h);
        CHECK(h.hot_seen == NULL);
    }

    /* the spill file: what making room drops is appended to it instead of being lost, a replay finds
       it there, and it survives a close and a reopen -- which is what makes it a cache across the
       ring's evictions and across boots. The release is on every batch here (HV_SPILL_RELEASE_MB=0):
       the pages written since the last release are given back, and every record after that is read
       back in from the file again, which is the path the log's release walks. */
    {
        char spill[280], spill_file[288];
        snprintf(spill, sizeof spill, "%shenge-trans-cache-test", fixture_root());
        snprintf(spill_file, sizeof spill_file, "%s.spill", spill);
        remove(spill_file);
        setenv("HV_SPILL_RELEASE_MB", "0", 1);
        HvTransCache s;
        CHECK(hv_trans_cache_init(&s, 2, 4096) == 0);
        CHECK(s.spill == NULL);   /* off until asked for */
        s.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "spill", 5);
        CHECK(hv_trans_cache_spill(&s, spill, 8) == 0);
        CHECK(s.spill != NULL);
        HvTransCachePlan q = sample_plan();
        static const uint32_t sp_code[5] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444, 0x55555555 };
        static const uint32_t sp_other[5] = { 0x11111111, 0x22222222, 0x33333333, 0x44444444, 0x55555556 };
        HvTransCacheEntry e[3] = {
            { .va = 0x1000, .pa = 0x20000, .flags = 1, .ninsns = 5,
              .hash = hv_trans_cache_hash(sp_code, sizeof sp_code) },
            { .va = 0x2000, .pa = 0x30000, .flags = 1, .ninsns = 5, .hash = 0x52 },
            { .va = 0x3000, .pa = 0x40000, .flags = 1, .ninsns = 5, .hash = 0x53 },
        };
        /* what making room drops is written to the ring only when HV_SPILL_DROPS asks for it (the
           boot of build 7f4c466faa98 wrote 1.4M of them, ~900 MB of flash, for 963k replays and a
           turn-over of 2.6 to 3.8 s), and is written when it does: the arena drops a plan seconds
           after it was recorded and the code cache gives its block back minutes later */
        {
            static char unused[280], unused_file[288];
            snprintf(unused, sizeof unused, "%shenge-trans-cache-test-unused", fixture_root());
            snprintf(unused_file, sizeof unused_file, "%s.spill", unused);
            remove(unused_file);
            HvTransCache u;
            CHECK(hv_trans_cache_init(&u, 2, 4096) == 0);
            u.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "spill", 5);
            CHECK(hv_trans_cache_spill(&u, unused, 8) == 0);
            unsetenv("HV_SPILL_DROPS");   /* off unless asked: the default this test starts from */
            for (int i = 0; i < 3; i++) CHECK(hv_trans_cache_add_plan(&u, &e[i], &q) == 0);
            CHECK(u.count == 2 && u.evicted == 1 && u.spill_written == 0);   /* dropped, not written */
            setenv("HV_SPILL_DROPS", "1", 1);
            CHECK(hv_trans_cache_add_plan(&u, &e[0], &q) == 0);               /* another turn-over, this one written */
            CHECK(u.evicted == 2 && u.spill_written == 1);
            /* the plan that went this time is e[1]: the first entry nothing has replayed */
            HvTransCachePlan kept;
            CHECK(hv_trans_cache_spill_plan(&u, e[1].va, e[1].pa, 1, e[1].hash, NULL, 0, &kept, 0) == 0);
            hv_trans_cache_free(&u);
            remove(unused_file);
            /* the rest of the spill tests are about the write path, so the knob stays on */
        }
        /* a plan the arena's recording gate did not keep goes straight to the spill: the block is still one
           the code cache takes back, and a replay finds it there though the arena never held it */
        {
            static char gated[280], gated_file[288];
            snprintf(gated, sizeof gated, "%shenge-trans-cache-test-gated", fixture_root());
            snprintf(gated_file, sizeof gated_file, "%s.spill", gated);
            remove(gated_file);
            HvTransCache g;
            CHECK(hv_trans_cache_init(&g, 2, 4096) == 0);
            g.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "spill", 5);
            CHECK(hv_trans_cache_spill(&g, gated, 8) == 0);
            CHECK(hv_trans_cache_spill_put(&g, &e[0], &q) == 0);
            CHECK(g.count == 0 && g.evicted == 0 && g.spill_written == 1);   /* the arena holds nothing */
            HvTransCachePlan out;
            CHECK(hv_trans_cache_spill_plan(&g, e[0].va, e[0].pa, 1, e[0].hash, NULL, 0, &out, 0) == 0);
            CHECK(out.nhot == q.nhot && memcmp(out.hot, q.hot, (size_t)q.nhot * 4) == 0);
            CHECK(hv_trans_cache_spill_replay(&g, e[0].va, e[0].pa, 1, 0, sp_code, 5, &out, NULL, NULL, 0) == 0);
            /* the cold budget: what the gate appends is counted here, and a boot that has spent
               HV_SPILL_COLD_MB appends no more of them (the gate asks spill_full before it builds one) */
            CHECK(g.spill_cold > 0 && hv_trans_cache_spill_full(&g) == 0);
            g.spill_cold = 1ull << 40;
            CHECK(hv_trans_cache_spill_full(&g) == 1);
            CHECK(hv_trans_cache_spill_put(&g, &e[0], &q) == -1 && g.spill_written == 1);
            CHECK(hv_trans_cache_spill_replay(&g, e[0].va, e[0].pa, 1, 0, sp_code, 5, &out, NULL, NULL, 0) == 0); /* what went in before stays */
            g.spill_cold = 0;
            CHECK(hv_trans_cache_spill_full(&g) == 0);
            /* no spill (or one that cannot take the plan): a miss, nothing recorded anywhere */
            HvTransCache n;
            CHECK(hv_trans_cache_init(&n, 2, 4096) == 0);
            CHECK(hv_trans_cache_spill_full(&n) == 1);   /* no spill is no room for a cold plan */
            CHECK(hv_trans_cache_spill_put(&n, &e[0], &q) == -1 && n.count == 0 && n.spill_written == 0);
            hv_trans_cache_free(&n);
            hv_trans_cache_free(&g);
            remove(gated_file);
        }
        /* one-page anchors in the spill: 100 plans of different code pages at the same in-page
           offset share the invariant key; the fingerprint in the directory key keeps each in its
           own probe window instead of evicting the others out of the 64-slot one. */
        {
            static char fpfile[280], fpspill[296];
            snprintf(fpfile, sizeof fpfile, "%shenge-trans-cache-test-fp", fixture_root());
            snprintf(fpspill, sizeof fpspill, "%s.spill", fpfile);
            remove(fpspill);
            HvTransCache fs;
            CHECK(hv_trans_cache_init(&fs, 4, 4096) == 0);
            fs.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "spill", 5);
            CHECK(hv_trans_cache_spill(&fs, fpfile, 8) == 0);
            HvTransCachePlan q = sample_plan();
            enum { SFN = 100 };
            static uint32_t sc[SFN][5];
            for (int i = 0; i < SFN; i++) {
                sc[i][0] = 0x91000000u + (uint32_t)i;
                sc[i][1] = 0x14000002u;
                sc[i][2] = 0x35000015u;
                sc[i][3] = 0x91000007u;
                sc[i][4] = 0x14000001u;
                HvTransCacheEntry x = { .va = 0x3000000ull + (uint64_t)i * 0x4000 + 0x80,
                                        .pa = 0x4000000ull + (uint64_t)i * 0x4000 + 0x80,
                                        .flags = 1, .ninsns = 5, .hash = hv_trans_cache_hash(sc[i], sizeof sc[i]),
                                        .anchor = 0x3000000ull + (uint64_t)i * 0x4000 };
                hv_trans_cache_entry_set_fp(&x, hv_trans_cache_code_fp(sc[i], 4));
                CHECK(hv_trans_cache_spill_put(&fs, &x, &q) == 0);
            }
            for (int i = 0; i < SFN; i++) {
                HvTransCachePlan out;
                uint32_t nn = 0;
                uint64_t fpa = 0;
                uint64_t va = 0x3000000ull + (uint64_t)i * 0x4000 + 0x80;
                uint64_t anchor = 0x3000000ull + (uint64_t)i * 0x4000;
                CHECK(hv_trans_cache_spill_replay_content(&fs, va, 1, sc[i], 5, &out, &nn, &fpa, anchor) == 0 && nn == 5);
                CHECK(fpa == 0x4000000ull + (uint64_t)i * 0x4000 + 0x80);
            }
            HvTransCachePlan out;
            uint32_t nn = 0;
            uint32_t absent[5] = { 0x91999999u, 0x14000002u, 0x35000015u, 0x91000007u, 0x14000001u };
            CHECK(hv_trans_cache_spill_replay_content(&fs, 0x3000000ull + 0x80, 1, absent, 5, &out, &nn, NULL,
                                                       0x3000000ull) == -1);
            hv_trans_cache_free(&fs);
            remove(fpspill);
        }
        for (int i = 0; i < 3; i++) {
            /* the two in the table came back: worth keeping when they go */
            if (i == 2) for (size_t k = 0; k < s.count; k++) hv_trans_cache_set_used(&s, k, 1);
            CHECK(hv_trans_cache_add_plan(&s, &e[i], &q) == 0);
        }
        /* the table holds two, so the oldest was dropped -- and spilled, not lost */
        CHECK(s.count == 2 && s.evicted == 1 && s.spill_written == 1 && s.spill_hits == 0);
        CHECK(hv_trans_cache_find_key(&s, e[0].va, e[0].pa, 1, 0, NULL) < 0);
        HvTransCachePlan back;
        CHECK(hv_trans_cache_spill_plan(&s, e[0].va, e[0].pa, 1, e[0].hash, NULL, 0, &back, 0) == 0);
        CHECK(back.nhot == 5 && back.nsite == 2 && back.site[0].target == 0x10080);
        CHECK(memcmp(back.hot, hot_words, sizeof hot_words) == 0);
        /* another key, other bytes, or another mapping are not it */
        CHECK(hv_trans_cache_spill_plan(&s, e[0].va, e[0].pa, 1, e[0].hash ^ 1, NULL, 0, &back, 0) == -1);
        CHECK(hv_trans_cache_spill_plan(&s, e[0].va, e[1].pa, 1, e[0].hash, NULL, 0, &back, 0) == -1);
        CHECK(hv_trans_cache_spill_plan(&s, e[0].va, e[0].pa, 3, e[0].hash, NULL, 0, &back, 0) == -1);
        /* the same bytes at the same VA, in another physical page, are found by content */
        {
            uint32_t n = 0;
            uint64_t from = 0;
            CHECK(hv_trans_cache_spill_replay_content(&s, e[0].va, 1, sp_code, 5, &back, &n, &from, 0) == 0 && n == 5);
            CHECK(from == e[0].pa);   /* the page the plan was made in: the replay moves its pointers from it */
            CHECK(memcmp(back.hot, hot_words, sizeof hot_words) == 0);
            CHECK(hv_trans_cache_spill_replay_content(&s, e[0].va, 1, sp_other, 5, &back, &n, NULL, 0) == -1);
            CHECK(hv_trans_cache_spill_replay_content(&s, e[0].va, 3, sp_code, 5, &back, &n, NULL, 0) == -1);
        }
        /* the exact lookup hands back the record's own entry too, which is what promoting it needs */
        {
            HvTransCachePlan out;
            HvTransCacheEntry rec;
            CHECK(hv_trans_cache_spill_replay(&s, e[0].va, e[0].pa, 1, 0, sp_code, 5, &out, NULL, &rec, 0) == 0);
            CHECK(rec.va == e[0].va && rec.pa == e[0].pa && rec.flags == 1 && rec.ninsns == 5);
            CHECK(rec.hash == e[0].hash);
            CHECK(hv_trans_cache_spill_replay(&s, e[0].va, e[0].pa, 1, 0, sp_other, 5, &out, NULL, &rec, 0) == -1);
        }
        hv_trans_cache_free(&s);
        CHECK(s.spill == NULL);
        /* the next boot opens the same file and finds the plan in it */
        HvTransCache s2;
        CHECK(hv_trans_cache_init(&s2, 2, 4096) == 0);
        s2.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "spill", 5);
        CHECK(hv_trans_cache_spill(&s2, spill, 8) == 0);
        CHECK(hv_trans_cache_spill_plan(&s2, e[0].va, e[0].pa, 1, e[0].hash, NULL, 0, &back, 0) == 0);
        CHECK(hv_trans_cache_spill_replay_content(&s2, e[0].va, 1, sp_code, 5, &back, NULL, NULL, 0) == 0);
        hv_trans_cache_free(&s2);
        /* a file from another emitter is made again rather than replayed */
        HvTransCache s3;
        CHECK(hv_trans_cache_init(&s3, 2, 4096) == 0);
        s3.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "other", 5);
        CHECK(hv_trans_cache_spill(&s3, spill, 8) == 0);
        CHECK(hv_trans_cache_spill_plan(&s3, e[0].va, e[0].pa, 1, e[0].hash, NULL, 0, &back, 0) == -1);
        hv_trans_cache_free(&s3);

        /* the ring wraps: the newest plans are there after it has, the oldest are not, and a slot
           left naming an overwritten record cannot hand back another block's plan */
        {
            HvTransCache w;
            CHECK(hv_trans_cache_init(&w, 1, 1 << 16) == 0);
            w.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "wrap", 4);
            CHECK(hv_trans_cache_spill(&w, spill, 8) == 0);
            static uint32_t big[512];
            for (uint32_t i = 0; i < 512; i++) big[i] = 0xd503201f + i;
            HvTransCachePlan bp = sample_plan();
            bp.nhot = 512;
            bp.hot = big;
            HvTransCachePlan out;
            uint32_t added = 0;
            /* 2232 bytes a record, so about 3500 fill the ring: 4000 wraps it */
            for (uint32_t i = 0; i < 4000; i++) {
                HvTransCacheEntry x = { .va = 0x100000 + (uint64_t)i * 4, .pa = 0x200000 + (uint64_t)i * 4,
                                        .flags = 1, .ninsns = 5, .hash = 0x1000 + i };
                if (hv_trans_cache_add_plan(&w, &x, &bp) != 0) break;
                hv_trans_cache_set_used(&w, w.count - 1, 1);   /* stands for a plan that came back */
                added++;
            }
            CHECK(added == 4000);
            CHECK(w.spill_written >= 3900);
            uint64_t last = 0x100000 + (uint64_t)(added - 2) * 4;
            CHECK(hv_trans_cache_spill_plan(&w, last, 0x200000 + (uint64_t)(added - 2) * 4, 1, 0x1000 + added - 2, NULL, 0, &out, 0) == 0);
            CHECK(out.nhot == 512 && out.hot[511] == big[511]);
            CHECK(hv_trans_cache_spill_plan(&w, 0x100000, 0x200000, 1, 0x1000, NULL, 0, &out, 0) == -1);
            hv_trans_cache_free(&w);

            /* A record the kernel wrote back in part (a process that died between its header's page and
               its blob's pages) is refused: its stamp, key and hash all match, and its own sum over
               those and the blob says the pages are not one record's. It costs a translation, not the
               words of an older record placed as this block's plan. */
            unsigned char rec[48];
            FILE *f = fopen(spill_file, "r+b");
            CHECK(f != NULL);
            if (f) {
                unsigned char head[56];
                size_t got = fread(head, 1, sizeof head, f);
                uint64_t next = got == sizeof head ? le64(head + 40) : 0; /* where the last record ends */
                size_t need = record_bytes(blob_bytes(&bp));
                uint64_t at = next >= need ? next - need : 0;
                CHECK(at != 0 && fseek(f, (long)at, SEEK_SET) == 0 && fread(rec, 1, sizeof rec, f) == sizeof rec);
                CHECK(le32(rec + 12) == blob_bytes(&bp));   /* the record's blob length */
                unsigned char byte;
                CHECK(fseek(f, (long)(at + 48 + 4 * 300), SEEK_SET) == 0 && fread(&byte, 1, 1, f) == 1);
                unsigned char flipped = (unsigned char)(byte ^ 0x40);
                CHECK(fseek(f, (long)(at + 48 + 4 * 300), SEEK_SET) == 0 && fwrite(&flipped, 1, 1, f) == 1);
                fclose(f);
                HvTransCache torn;
                CHECK(hv_trans_cache_init(&torn, 1, 1 << 16) == 0);
                torn.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "wrap", 4);
                CHECK(hv_trans_cache_spill(&torn, spill, 8) == 0);
                CHECK(hv_trans_cache_spill_plan(&torn, last, 0x200000 + (uint64_t)(added - 2) * 4, 1,
                                                0x1000 + added - 2, NULL, 0, &out, 0) == -1);
                hv_trans_cache_free(&torn);
                /* put the byte back: the record is one again and the plan is found */
                f = fopen(spill_file, "r+b");
                CHECK(f != NULL);
                if (f) {
                    CHECK(fseek(f, (long)(at + 48 + 4 * 300), SEEK_SET) == 0 && fwrite(&byte, 1, 1, f) == 1);
                    fclose(f);
                }
                CHECK(hv_trans_cache_init(&torn, 1, 1 << 16) == 0);
                torn.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "wrap", 4);
                CHECK(hv_trans_cache_spill(&torn, spill, 8) == 0);
                CHECK(hv_trans_cache_spill_plan(&torn, last, 0x200000 + (uint64_t)(added - 2) * 4, 1,
                                                0x1000 + added - 2, NULL, 0, &out, 0) == 0);
                hv_trans_cache_free(&torn);
            }
        }
        remove(spill_file);
        unsetenv("HV_SPILL_RELEASE_MB"); /* spill_release_bytes keeps what it read: the release stays on */
    }

    /* a plan the spill hands back goes into the arena and is marked as one that came back: the next
       lookup for those bytes is one index probe, and making room keeps it */
    {
        HvTransCache p2;
        CHECK(hv_trans_cache_init(&p2, 4, 1 << 16) == 0);
        HvTransCachePlan q = sample_plan();
        static const uint32_t pc[5] = { 0x77000001, 0x77000002, 0x77000003, 0x77000004, 0x77000005 };
        HvTransCacheEntry hit = { .va = 0x44000, .pa = 0x88000, .flags = 1, .ninsns = 5,
                                  .hash = hv_trans_cache_hash(pc, sizeof pc) };
        CHECK(hv_trans_cache_promote(&p2, &hit, &q) == 0);
        CHECK(p2.count == 1 && p2.promoted == 1);
        CHECK(hv_trans_cache_used(&p2, 0));                                 /* it came back */
        CHECK(hv_trans_cache_find_key(&p2, hit.va, hit.pa, 1, 0, NULL) == 0);     /* the arena answers now */
        uint32_t n = 0;
        CHECK(hv_trans_cache_find_content(&p2, hit.va, 1, pc, 5, &n, 0, NULL) == 0 && n == 5);
        /* promoting the same key again is not a second copy, and not a second hit */
        CHECK(hv_trans_cache_promote(&p2, &hit, &q) == -1);
        CHECK(p2.count == 1 && p2.promoted == 1);
        /* an arena that cannot hold it leaves the replay working from the spill: nothing went in */
        HvTransCache small;
        CHECK(hv_trans_cache_init(&small, 4, 64) == 0);
        CHECK(hv_trans_cache_promote(&small, &hit, &q) == -1);
        CHECK(small.count == 0 && small.promoted == 0);
        hv_trans_cache_free(&small);
        hv_trans_cache_free(&p2);
    }

    /* the spill promotes through the replay path: a hit there puts the plan in the arena, so the
       second lookup of those bytes does not walk the ring again */
    {
        char ppath[280], pfile[288];
        snprintf(ppath, sizeof ppath, "%shenge-trans-cache-test-promote", fixture_root());
        snprintf(pfile, sizeof pfile, "%s.spill", ppath);
        remove(pfile);
        HvTransCache pr;
        CHECK(hv_trans_cache_init(&pr, 1, 4096) == 0);
        pr.fingerprint = hv_trans_cache_fingerprint(NULL, 0, "promote", 5);
        CHECK(hv_trans_cache_spill(&pr, ppath, 8) == 0);
        HvTransCachePlan q = sample_plan();
        static const uint32_t pcode[5] = { 0x66000001, 0x66000002, 0x66000003, 0x66000004, 0x66000005 };
        HvTransCacheEntry a = { .va = 0x5000, .pa = 0x90000, .flags = 1, .ninsns = 5,
                                .hash = hv_trans_cache_hash(pcode, sizeof pcode) };
        HvTransCacheEntry b = { .va = 0x6000, .pa = 0xa0000, .flags = 1, .ninsns = 5, .hash = 0x61 };
        CHECK(hv_trans_cache_add_plan(&pr, &a, &q) == 0);   /* the table holds one, so `a` is dropped ... */
        CHECK(hv_trans_cache_add_plan(&pr, &b, &q) == 0);
        CHECK(pr.evicted == 1 && pr.spill_written == 1);
        CHECK(hv_trans_cache_find_key(&pr, a.va, a.pa, 1, 0, NULL) < 0);
        /* ... and the spill hands it back, which is what the replay promotes */
        HvTransCachePlan out;
        HvTransCacheEntry rec;
        CHECK(hv_trans_cache_spill_replay(&pr, a.va, a.pa, 1, 0, pcode, 5, &out, NULL, &rec, 0) == 0);
        pr.warm = 1;
        CHECK(hv_trans_cache_promote_locked(&pr, &rec, &out) != 0);
        CHECK(pr.evicted == 1 && pr.promoted == 0);
        CHECK(hv_trans_cache_find_key(&pr, b.va, b.pa, 1, 0, NULL) >= 0);
        pr.warm = 0;
        CHECK(hv_trans_cache_promote_locked(&pr, &rec, &out) == 0);
        CHECK(pr.promoted == 1 && hv_trans_cache_used(&pr, pr.count - 1));
        CHECK(hv_trans_cache_find_key(&pr, a.va, a.pa, 1, 0, NULL) >= 0);   /* the arena answers from now on */
        {
            uint32_t n = 0;
            CHECK(hv_trans_cache_find_content(&pr, a.va, 1, pcode, 5, &n, 0, NULL) >= 0 && n == 5);
        }
        hv_trans_cache_free(&pr);
        remove(pfile);
    }

    /* the content index is per page: a page's plans are one short run, whatever order they came back
       in, and a block is still found only at its own VA */
    {
        HvTransCache pg;
        CHECK(hv_trans_cache_init(&pg, 16, 1 << 16) == 0);
        HvTransCachePlan q = sample_plan();
        static const uint32_t w[8][5] = {
            { 0x10000001, 1, 2, 3, 4 }, { 0x20000001, 1, 2, 3, 4 }, { 0x30000001, 1, 2, 3, 4 },
            { 0x40000001, 1, 2, 3, 4 }, { 0x50000001, 1, 2, 3, 4 }, { 0x60000001, 1, 2, 3, 4 },
            { 0x70000001, 1, 2, 3, 4 }, { 0x80000001, 1, 2, 3, 4 },
        };
        /* eight blocks of one 16 KB page, then one from the next page, then two more of the first */
        for (int i = 0; i < 8; i++) {
            HvTransCacheEntry x = { .va = 0x10000 + (uint64_t)i * 0x40, .pa = 0x80000 + (uint64_t)i * 0x40,
                                    .flags = 1, .ninsns = 5, .hash = hv_trans_cache_hash(w[i], sizeof w[i]) };
            CHECK(hv_trans_cache_add_plan(&pg, &x, &q) == 0);
        }
        {
            HvTransCacheEntry other = { .va = 0x14000, .pa = 0x84000, .flags = 1, .ninsns = 5, .hash = 0x11 };
            CHECK(hv_trans_cache_add_plan(&pg, &other, &q) == 0);
        }
        uint32_t n = 0;
        for (int i = 0; i < 8; i++) {
            uint64_t va = 0x10000 + (uint64_t)i * 0x40;
            CHECK(hv_trans_cache_find_content(&pg, va, 1, w[i], 5, &n, 0, NULL) == i && n == 5);
            /* the same bytes at another VA of the same page are not those bytes' plan */
            CHECK(hv_trans_cache_find_content(&pg, va + 4, 1, w[i], 5, &n, 0, NULL) == -1);
        }
        /* the content lookup is by the block's bytes and in-page offset, not by its anchor-relative
           VA: the same bytes at the next page's same offset are that plan, slid by the page delta
           (a mapping's anchor base can change between boots as its pages fault in). The page's
           own different bytes are not it. */
        CHECK(hv_trans_cache_find_content(&pg, 0x14000, 1, w[0], 5, &n, 0, NULL) == 0); /* 16 KB page = 0x4000 */
        hv_trans_cache_free(&pg);
    }

    /* a turn-over after a load keeps every plan it keeps: a dump groups the blobs by page and VA while
       the entry table stays in translation order, so compaction must move from the lowest source up
       (or from a prefix), not in entry order over a blob that has not moved yet. Each plan keeps its
       own words through repeated turn-overs, and the index names its entry again after each one. */
    {
        HvTransCache src, back;
        enum { TN = 30 };
        uint64_t tva[TN], tpa[TN];
        uint32_t mark[TN];
        CHECK(hv_trans_cache_init(&src, 64, 1 << 16) == 0);
        src.fingerprint = 41;
        HvTransCachePlan base = sample_plan();
        for (int i = 0; i < TN; i++) {
            int page = (i * 2 + i / 5) % 5, slot = i / 5;   /* five pages, their blocks interleaved */
            tva[i] = 0xa0000 + (uint64_t)page * 0x4000 + (uint64_t)slot * 0x40;
            tpa[i] = 0xb0000 + (uint64_t)page * 0x4000 + (uint64_t)slot * 0x40;
            uint32_t hw[5] = { 0x44000000u + (uint32_t)i, 0x14000002, 0x35000015, 0x91000007, 0x14000001 };
            HvTransCachePlan pp = base;
            pp.hot = hw;
            pp.nsite = (uint32_t)(i % 3);
            HvTransCacheEntry te = { .va = tva[i], .pa = tpa[i], .flags = 1, .ninsns = 13, .hash = (uint64_t)(i + 1) };
            CHECK(hv_trans_cache_add_plan(&src, &te, &pp) == 0);
            mark[i] = 0x44000000u + (uint32_t)i;
        }
        CHECK(hv_trans_cache_dump(&src, tmp_path()) == 0);
        hv_trans_cache_free(&src);
        CHECK(hv_trans_cache_init(&back, 0, 0) == 0);   /* a mapped load: the arena is the file exactly */
        back.fingerprint = 41;
        CHECK(hv_trans_cache_load(&back, tmp_path()) == 0);
        for (size_t i = 0; i < back.count; i++) hv_trans_cache_set_used(&back, i, i >= 3);   /* the three oldest go first */
        uint64_t ex_va[16];
        size_t last_ev = back.evicted;
        for (int r = 0; r < 12; r++) {
            uint32_t hw[5] = { 0x55000000u + (uint32_t)r, 0x14000002, 0x35000015, 0x91000007, 0x14000001 };
            HvTransCachePlan pp = base;
            pp.hot = hw;
            pp.nsite = (uint32_t)(r % 3);
            HvTransCacheEntry te = { .va = 0xc0000 + (uint64_t)r * 0x40, .pa = 0xd0000 + (uint64_t)r * 0x40,
                                     .flags = 1, .ninsns = 13, .hash = 1000 + (uint64_t)r };
            CHECK(hv_trans_cache_add_plan(&back, &te, &pp) == 0);
            ex_va[r] = te.va;
            if (back.evicted == last_ev) continue;
            last_ev = back.evicted;
            int bad = 0;
            for (size_t i = 0; i < back.count; i++) {
                HvTransCachePlan got;
                if (!back.entries[i].plan_len) continue;   /* a light turn-over's tombstone: no plan to read */
                if (hv_trans_cache_plan(&back, i, &got) != 0) { bad++; continue; }
                uint32_t want = 0;
                int known = 0;
                for (int k = 0; k < TN; k++)
                    if (tva[k] == back.entries[i].va) want = mark[k], known = 1;
                for (int k = 0; k <= r; k++)
                    if (ex_va[k] == back.entries[i].va) want = 0x55000000u + (uint32_t)k, known = 1;
                if (!known || got.nhot != 5 || got.hot[0] != want || got.hot[4] != 0x14000001) bad++;
                CHECK(hv_trans_cache_find_key(&back, back.entries[i].va, back.entries[i].pa, 1, 0, NULL) == (int)i);
            }
            CHECK(bad == 0);
        }
        CHECK(back.evicted > 0);
        hv_trans_cache_free(&back);
    }

    /* the top bit of the record's plan_len carries "something replayed it" across a boot, so a warm boot's first eviction does not
       throw away what the last one proved worth keeping ... */
    {
        HvTransCache keep, warm;
        CHECK(hv_trans_cache_init(&keep, 4, 1 << 12) == 0);
        keep.fingerprint = 31;
        HvTransCachePlan q = sample_plan();
        HvTransCacheEntry k1 = { .va = 0x1000, .pa = 0x2000, .flags = 1, .ninsns = 5, .hash = 1 };
        HvTransCacheEntry k2 = { .va = 0x2000, .pa = 0x3000, .flags = 1, .ninsns = 5, .hash = 2 };
        CHECK(hv_trans_cache_add_plan(&keep, &k1, &q) == 0);
        CHECK(hv_trans_cache_add_plan(&keep, &k2, &q) == 0);
        hv_trans_cache_set_used(&keep, 0, 1);   /* the first one came back in that boot */
        CHECK(hv_trans_cache_dump(&keep, tmp_path()) == 0);
        hv_trans_cache_free(&keep);
        CHECK(hv_trans_cache_init(&warm, 4, 1 << 12) == 0);
        warm.fingerprint = 31;
        CHECK(hv_trans_cache_load(&warm, tmp_path()) == 0);
        CHECK(warm.count == 2);
        CHECK(hv_trans_cache_used(&warm, 0) && !hv_trans_cache_used(&warm, 1));   /* read back, not zeroed */
        /* make room: nothing was replayed yet this boot, and the one that came back in the boot that
           wrote the file stays while the one that did not goes */
        warm.capacity = warm.count;   /* the file filled it, as a loaded file does */
        HvTransCacheEntry k3 = { .va = 0x3000, .pa = 0x4000, .flags = 1, .ninsns = 5, .hash = 3 };
        CHECK(hv_trans_cache_add_plan(&warm, &k3, &q) == 0);
        CHECK(warm.evicted >= 1);
        CHECK(hv_trans_cache_find_key(&warm, k1.va, k1.pa, 1, 0, NULL) >= 0);      /* the one that came back */
        CHECK(hv_trans_cache_find_key(&warm, k3.va, k3.pa, 1, 0, NULL) >= 0);      /* and the new one */
        hv_trans_cache_free(&warm);
    }

    /* ... and the arena is cold only until making room has run (or a file gives it plans), which is
       what lets a cold boot fill it instead of stopping at half */
    {
        HvTransCache t;
        CHECK(hv_trans_cache_init(&t, 2, 4096) == 0);
        CHECK(t.warm == 0);
        HvTransCachePlan q = sample_plan();
        HvTransCacheEntry x1 = { .va = 0x1000, .pa = 0x2000, .flags = 1, .ninsns = 5, .hash = 1 };
        CHECK(hv_trans_cache_add_plan(&t, &x1, &q) == 0);
        CHECK(t.warm == 0);
        CHECK(hv_trans_cache_add_plan(&t, &x1, &q) == 0);
        CHECK(hv_trans_cache_add_plan(&t, &x1, &q) == 0);   /* the third makes room */
        CHECK(t.warm == 1);
        hv_trans_cache_free(&t);
    }

    /* a load makes the arena warm from the first block, as the boot that wrote the file was */
    {
        HvTransCache w;
        CHECK(hv_trans_cache_init(&w, 0, 0) == 0);
        w.fingerprint = 31;
        CHECK(hv_trans_cache_load(&w, tmp_path()) == 0);
        CHECK(w.warm == 1);
        hv_trans_cache_free(&w);
    }

    /* a dump reads the live plans straight out of the arena instead of copying them into a second
       allocation, so recording skips the arena while it runs; the flag clears on success and on a
       failed write, and what the dump writes loads back whole */
    {
        HvTransCache sv;
        CHECK(hv_trans_cache_init(&sv, 4, 1 << 12) == 0);
        sv.fingerprint = 77;
        HvTransCachePlan q = sample_plan();
        HvTransCacheEntry e1 = { .va = 0x1000, .pa = 0x2000, .flags = 1, .ninsns = 5, .hash = 1 };
        HvTransCacheEntry e2 = { .va = 0x2000, .pa = 0x3000, .flags = 1, .ninsns = 5, .hash = 2 };
        CHECK(hv_trans_cache_add_plan(&sv, &e1, &q) == 0);
        sv.saving = 1;
        CHECK(hv_trans_cache_add_plan(&sv, &e2, &q) == -1);
        CHECK(sv.count == 1 && hv_trans_cache_find_key(&sv, e2.va, e2.pa, 1, 0, NULL) == -1);
        sv.saving = 0;
        CHECK(hv_trans_cache_add_plan(&sv, &e2, &q) == 0);
        CHECK(hv_trans_cache_dump(&sv, tmp_path()) == 0);
        CHECK(sv.saving == 0);
        char missing[280];
        snprintf(missing, sizeof missing, "%shenge-no-such-dir/cache.bin", fixture_root());
        CHECK(hv_trans_cache_dump(&sv, missing) == -1);
        CHECK(sv.saving == 0);
        HvTransCache back;
        CHECK(hv_trans_cache_init(&back, 0, 0) == 0);
        back.fingerprint = 77;
        CHECK(hv_trans_cache_load(&back, tmp_path()) == 0);
        CHECK(back.count == 2 && hv_trans_cache_find_key(&back, e2.va, e2.pa, 1, 0, NULL) == 1);
        HvTransCachePlan got;
        CHECK(hv_trans_cache_plan(&back, 0, &got) == 0 && got.nhot == 5 && got.hot[0] == hot_words[0]);
        hv_trans_cache_free(&back);
        hv_trans_cache_free(&sv);
    }

    /* The warm gate: a file that covers less than half the arena leaves the boot cold (a tiny leftover
       cache is not worth defending), the default gate starts at 90% live, and a warm cache past it sends
       first-seen plans to the spill until the cold budget is spent, then drops them. A key seen before is
       admitted even past the gate. */
    {
        HvTransCache f;
        CHECK(hv_trans_cache_init(&f, 4, 1 << 20) == 0);   /* 1 MB configured arena */
        f.fingerprint = 51;
        HvTransCachePlan q = sample_plan();
        HvTransCacheEntry k1 = { .va = 0x1000, .pa = 0x2000, .flags = 1, .ninsns = 5, .hash = 1 };
        CHECK(hv_trans_cache_add_plan(&f, &k1, &q) == 0);
        CHECK(hv_trans_cache_dump(&f, tmp_path()) == 0);
        hv_trans_cache_free(&f);
        HvTransCache tiny;
        CHECK(hv_trans_cache_init(&tiny, 4, 1 << 20) == 0);
        tiny.fingerprint = 51;
        CHECK(hv_trans_cache_load(&tiny, tmp_path()) == 0);
        CHECK(tiny.count == 1 && tiny.loaded_plans == 1 && tiny.loaded_bytes > 0);
        CHECK(tiny.warm == 0 && tiny.loaded_warm == 0);     /* 160 bytes in 1 MB: cold fill */
        hv_trans_cache_free(&tiny);

        HvTransCache g;
        unsetenv("HV_TRANS_WARM_PCT");
        CHECK(hv_trans_cache_init(&g, 8, 4096) == 0);
        CHECK(g.warm_pct == 90);
        g.warm = 1;
        g.arena_live = 4096 * 89 / 100;
        HvTransCacheEntry e1 = { .va = 0x2000, .pa = 0x3000, .flags = 1, .ninsns = 5, .hash = 2 };
        CHECK(hv_trans_cache_admit(&g, e1.va, e1.pa, e1.flags) == 0);   /* below the gate (and marked seen) */
        g.arena_live = (4096 * 90 + 99) / 100;
        CHECK(hv_trans_cache_admit(&g, e1.va, e1.pa, e1.flags) == 0);   /* came back: admitted past the gate */
        HvTransCacheEntry e1b = { .va = 0x2800, .pa = 0x3800, .flags = 1, .ninsns = 5, .hash = 22 };
        CHECK(hv_trans_cache_admit(&g, e1b.va, e1b.pa, e1b.flags) == 2); /* first seen past the gate: no spill, dropped */
        CHECK(g.gate_dropped == 1);
        char gp[280], gf[288];
        snprintf(gp, sizeof gp, "%shenge-trans-cache-test-gate", fixture_root());
        snprintf(gf, sizeof gf, "%s.spill", gp);
        remove(gf);
        setenv("HV_SPILL_COLD_MB", "3", 1);
        CHECK(hv_trans_cache_spill(&g, gp, 8) == 0);
        CHECK(hv_trans_cache_spill_cold_budget(&g) == (3ull << 20));   /* HV_SPILL_COLD_MB names it exactly */
        HvTransCacheEntry e2 = { .va = 0x3000, .pa = 0x4000, .flags = 1, .ninsns = 5, .hash = 3 };
        CHECK(hv_trans_cache_admit(&g, e2.va, e2.pa, e2.flags) == 1);   /* past the gate: spill only */
        CHECK(hv_trans_cache_spill_put(&g, &e2, &q) == 0 && g.gate_spilled == 1);
        CHECK(hv_trans_cache_spill_full(&g) == 0);
        g.spill_cold = 3ull << 20;
        HvTransCacheEntry e3 = { .va = 0x4000, .pa = 0x5000, .flags = 1, .ninsns = 5, .hash = 4 };
        CHECK(hv_trans_cache_admit(&g, e3.va, e3.pa, e3.flags) == 2 && g.gate_dropped == 2); /* budget spent; key now marked hot */
        g.spill_cold = 0;
        CHECK(hv_trans_cache_admit(&g, e3.va, e3.pa, e3.flags) == 0);    /* came back: arena */
        hv_trans_cache_free(&g);
        remove(gf);
        unsetenv("HV_SPILL_COLD_MB");

        /* The default cold budget is half the ring, clamped to 64..512 MB: the 8 MB ring gives 64 MB
           and a 160 MB ring gives 80 MB (the old eighth-of-ring rule pinned 256/512 MB spills at 64). */
        char bp[280], bf[288];
        snprintf(bp, sizeof bp, "%shenge-trans-cache-test-budget", fixture_root());
        snprintf(bf, sizeof bf, "%s.spill", bp);
        remove(bf);
        HvTransCache b1;
        CHECK(hv_trans_cache_init(&b1, 2, 4096) == 0);
        b1.fingerprint = 52;
        CHECK(hv_trans_cache_spill(&b1, bp, 8) == 0);
        CHECK(hv_trans_cache_spill_cold_budget(&b1) == (64ull << 20));
        hv_trans_cache_free(&b1);
        remove(bf);
        HvTransCache b2;
        CHECK(hv_trans_cache_init(&b2, 2, 4096) == 0);
        b2.fingerprint = 52;
        CHECK(hv_trans_cache_spill(&b2, bp, 160) == 0);
        CHECK(hv_trans_cache_spill_cold_budget(&b2) == (80ull << 20));
        hv_trans_cache_free(&b2);
        remove(bf);
        /* The arena scales the budget when the ring alone would leave it too small, and the ring still
           caps a budget larger than itself. */
        HvTransCache b3;
        CHECK(hv_trans_cache_init(&b3, 2, 4096) == 0);
        b3.fingerprint = 52;
        b3.arena_capacity = 512ull << 20;   /* only the budget formula reads this here */
        CHECK(hv_trans_cache_spill(&b3, bp, 160) == 0);
        CHECK(hv_trans_cache_spill_cold_budget(&b3) == (128ull << 20));
        hv_trans_cache_free(&b3);
        remove(bf);
        HvTransCache b4;
        CHECK(hv_trans_cache_init(&b4, 2, 4096) == 0);
        b4.fingerprint = 52;
        b4.arena_capacity = 1536ull << 20;
        CHECK(hv_trans_cache_spill(&b4, bp, 96) == 0);
        CHECK(hv_trans_cache_spill_cold_budget(&b4) == (96ull << 20));
        hv_trans_cache_free(&b4);
        remove(bf);
    }

    /* A hole beyond the short scan's window is found by the wider look before any turn-over: the
       table has room and the free bytes are there, so evicting plans would be pure loss. */
    {
        HvTransCache w;
        CHECK(hv_trans_cache_init(&w, 4, 512 * 512) == 0); /* 512 map words: two short windows */
        w.arena_len = w.arena_capacity;                    /* tail spent */
        w.arena_live = 0;
        w.count = 1;
        w.entries[0] = (HvTransCacheEntry){ .va = 0x1000, .pa = 0x2000, .flags = 1, .ninsns = 5, .hash = 1, .plan_len = 0 };
        size_t unit = 25000, words = (w.map_units + 63) / 64;
        CHECK(words == 512);
        for (size_t k = 0; k < 20; k++) {
            size_t u = unit + k;
            w.free_map[u >> 6] |= UINT64_C(1) << (u & 63);
        }
        w.free_units = 20;
        HvTransCachePlan wp = sample_plan();
        HvTransCacheEntry we = { .va = 0x3000, .pa = 0x4000, .flags = 1, .ninsns = 5, .hash = 2 };
        CHECK(hv_trans_cache_add_plan(&w, &we, &wp) == 0);
        CHECK(w.evicted == 0 && w.count == 2 && w.entries[1].plan_off == unit * 8);
        hv_trans_cache_free(&w);
    }

    /* The gate also reads the entry table: a warm cache whose entries reach the threshold sends
       first-seen plans past the arena even while the arena's bytes are below theirs. Plans average
       less than the 352 bytes an entry is sized for, so the table can fill first. */
    {
        HvTransCache gt;
        CHECK(hv_trans_cache_init(&gt, 10, 1 << 20) == 0);
        gt.warm = 1;
        HvTransCacheEntry te = { .va = 0x9000, .pa = 0xa000, .flags = 1, .ninsns = 5, .hash = 0x77 };
        gt.count = 9; /* 90% of 10 entries: at the gate */
        CHECK(hv_trans_cache_admit(&gt, te.va, te.pa, te.flags) == 2);
        CHECK(gt.gate_dropped == 1);
        gt.count = 8; /* below both thresholds */
        CHECK(hv_trans_cache_admit(&gt, te.va, te.pa, te.flags) == 0);
        hv_trans_cache_free(&gt);
    }

    /* No run for the waiting plan while free bytes exist: making room drops a batch (count/32+1
       entries), not one plan. Dropping one entry at a time rebuilt the whole entry index on every
       allocation of a scattered arena. */
    {
        HvTransCache bt;
        CHECK(hv_trans_cache_init(&bt, 256, 128 * 176) == 0); /* 128 slots of 160 B plan + 16 B gap */
        for (int i = 0; i < 128; i++) {
            size_t slot = (size_t)((i * 37) % 128); /* entry order is not arena order, as after a turn-over */
            bt.entries[i] = (HvTransCacheEntry){ .va = 0x10000 + (uint64_t)i * 4, .pa = 0x20000 + (uint64_t)i * 4,
                                                 .flags = 1, .ninsns = 5, .hash = (uint64_t)i + 1,
                                                 .plan_off = (uint32_t)(slot * 176), .plan_len = 160 };
            size_t u0 = slot * 22 + 20; /* the 16-byte gap after the plan */
            for (size_t k = 0; k < 2; k++) bt.free_map[(u0 + k) >> 6] |= UINT64_C(1) << ((u0 + k) & 63);
        }
        bt.count = 128;
        bt.arena_len = bt.arena_capacity; /* tail spent */
        bt.arena_live = 128 * 160;
        bt.free_units = 256; /* 2048 bytes in 16-byte gaps: enough bytes, no run of 400 */
        static const uint32_t bhot[65] = { 0xd503201f }; /* plan_bytes = 376 */
        HvTransCachePlan bp = sample_plan();
        bp.nhot = 65, bp.hot = bhot;
        HvTransCacheEntry be = { .va = 0x99000, .pa = 0xa9000, .flags = 1, .ninsns = 8, .hash = 0x77 };
        unsetenv("HV_TRANS_CACHE_PACK");
        CHECK(hv_trans_cache_add_plan(&bt, &be, &bp) == -1); /* no run of 376 anywhere, even after the drop */
        CHECK(bt.evicted == 128 / 32 + 1);                  /* the fragmentation branch's batch, not one */
        hv_trans_cache_free(&bt);
    }

    /* Free-list stress: random plan sizes through many turn-overs, splits and merges. Every plan
       that went in still parses at its entry, the index still names every entry, and the arena's
       bytes are all accounted for (live plans + free holes + unused tail). */
    {
        HvTransCache st;
        CHECK(hv_trans_cache_init(&st, 256, 1 << 16) == 0);
        uint32_t hot[64], cold[8] = { 0 };
        for (size_t i = 0; i < 64; i++) hot[i] = 0xd503201f;
        HvTransCachePlan sp = sample_plan();
        sp.hot = hot, sp.cold = cold, sp.ncold = 4, sp.pool_at = 2;
        uint64_t rng = 0x9e3779b97f4a7c15ull;
        size_t added = 0, refused = 0;
        for (int op = 0; op < 4000; op++) {
            rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
            uint32_t r = (uint32_t)(rng >> 32);
            sp.nhot = 5 + r % 60;
            sp.nsite = (r >> 8) % 3;
            HvTransCacheEntry se = { .va = 0x40000 + (uint64_t)op * 4, .pa = 0x50000 + (uint64_t)op * 4,
                                     .flags = 1, .ninsns = 5, .hash = 0x1000 + (uint64_t)op };
            if (hv_trans_cache_add_plan(&st, &se, &sp) == 0) added++;
            else refused++;
            if (op % 7 == 0 && st.count) hv_trans_cache_set_used(&st, r % st.count, 1);
            if (op % 113 == 0) {
                CHECK(st.free_units == st.free_tracked);
                CHECK(st.arena_live + st.free_units * 8 + (st.arena_capacity - st.arena_len) == st.arena_capacity);
                for (size_t i = 0; i < st.count; i++) {
                    CHECK(hv_trans_cache_plan(&st, i, &back) == 0);
                    CHECK(hv_trans_cache_find_key(&st, st.entries[i].va, st.entries[i].pa, st.entries[i].flags, 0, NULL) == (int)i);
                }
            }
        }
        CHECK(added + refused == 4000 && added > 500 && st.evicted > 0);
        hv_trans_cache_free(&st);
    }

    remove(tmp_path());
    printf("trans_cache: %d failures\n", failures);
    return failures != 0;
}

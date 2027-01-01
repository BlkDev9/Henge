/* The translation cache's turn-over at device scale: fill a cache and force turn-overs, letting the
   engine's own phase print (pick/ring/move+index) say where the time is. Stands in for a device
   log's `making room took ...` lines, on a Mac: build/bench_turnover [arena MB] [entries] [turn-overs]. */
#include "trans_cache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t hot_words[200];
static const uint32_t cold_words[6] = { 0xd61f01cf, 0x14000010, 0xd503201f, 0xd503201f, 0xd503201f, 0xd503201f };
static const uint64_t pool_values[2] = { 0x4000, 0x1180 };
static const uint8_t pool_kinds[2] = { HV_TC_POOL_PC, HV_TC_POOL_CODEPAGES(0) };
static const HvTransCacheRel rels[1] = { { .at = 3, .target = 2, .from_cold = 0 } };
static HvTransCacheSite sites[2] = {
    { .at = 1, .flags = 1, .stub = 4, .cond_at = 2, .target = 0x10080, .cold = 0, .stub_cold = 1, .has_cond = 1, .patched = 0 },
    { .at = 0, .flags = 3, .stub = 0, .cond_at = 0, .target = 0x20000, .cold = 1, .stub_cold = 0, .has_cond = 0, .patched = 1 },
};

static HvTransCachePlan sample_plan(void) {
    HvTransCachePlan p;
    memset(&p, 0, sizeof p);
    p.nhot = 200;   /* ~0.9 KB a plan, as a boot's average is: the arena fills before the entry table */
    p.ncold = 6;
    p.pool_at = 4;
    p.npool = 2;
    p.nrel = 1;
    p.nsite = 2;
    p.flat = 0;
    for (int i = 0; i < 200; i++) hot_words[i] = 0x91000000u | (uint32_t)i;
    p.hot = hot_words;
    p.cold = cold_words;
    p.pool = pool_values;
    p.kinds = pool_kinds;
    p.rel = rels;
    p.site = sites;
    return p;
}

int main(int argc, char **argv) {
    size_t arena_mb = argc > 1 ? (size_t)atoi(argv[1]) : 1536;
    size_t entries = argc > 2 ? (size_t)atoi(argv[2]) : (4u << 20);
    size_t turnovers = argc > 3 ? (size_t)atoi(argv[3]) : 3;
    HvTransCache c;
    if (hv_trans_cache_init(&c, entries, arena_mb << 20) != 0) { printf("init failed\n"); return 1; }
    HvTransCachePlan p = sample_plan();
    uint64_t key = 0;
    while (c.turn_overs < turnovers) {
        HvTransCacheEntry e = { .flags = 1, .ninsns = 5, .hash = 0x1234 + key };
        e.va = 0x100000000ull + key * 4;
        e.pa = 0x200000000ull + key * 4;
        if (hv_trans_cache_add_plan(&c, &e, &p) != 0) break;
        key++;
    }
    printf("added %llu plans, turn-overs %llu (average %.1f ms), arena_live %.1f MB, count %zu\n",
           (unsigned long long)key, (unsigned long long)c.turn_overs,
           c.turn_overs ? (double)c.turn_over_ns / (double)c.turn_overs / 1e6 : 0.0,
           (double)c.arena_live / (1024.0 * 1024.0), c.count);
    hv_trans_cache_free(&c);
    return 0;
}

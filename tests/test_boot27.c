// Benchmarks for the macOS 27 boot workload and the fixes aimed at it:
// translation-cache content lookups on full pages, warm plan replay, return
// table collisions 32 KB apart, indirect-branch cache thrash, kept stores to
// translated code pages, and a grouped memory mix. Timings are printed for
// comparison across builds; correctness checks gate the run.
#include "harness.h"

#include <mach/mach_time.h>
#include <stdlib.h>

#include "mmu.h"
#include "trans_cache.h"
#include "translate.h"

DECLARE_PROGRAM(boot27_returns);
DECLARE_PROGRAM(boot27_ibc);
DECLARE_PROGRAM(boot27_kept_writes);
DECLARE_PROGRAM(boot27_island_writes);
DECLARE_PROGRAM(boot27_island_alias);
DECLARE_PROGRAM(boot27_mem_mix);
DECLARE_PROGRAM(boot27_blocks);
extern const char boot27_programs_begin[], boot27_programs_finish[];
extern const char boot27_leaf[]; /* mov x0, #7; ret, copied to a writable page */
extern const char boot27_ret_outer[], boot27_ret_inner[];

static HvMachine m;
static uint8_t *stack_buf, *data_buf, *data_buf2, *code_page, *ibc_buf, *pt_buf, *alias_buf;
static int failures, checks;
static volatile long sink;

/* The MMU-on benchmark's guest layout: the program and stack stay at their host
   addresses (identity mapped), the data buffers sit at one guest VA in two address
   spaces, and the page tables live at B27_PT_PA in guest RAM. */
#define B27_DATA_VA 0x40000000ull
#define B27_ALIAS_VA1 0x300000000ull
#define B27_ALIAS_VA2 (B27_ALIAS_VA1 + (1ull << 30)) /* same TLB slot as VA1 */
#define B27_PT_PA 0x70000000ull
#define B27_PT_SIZE (2u << 20)
#define B27_DATA_SIZE (1024u * 1024u)
static uint64_t b27_ttbr[2], b27_alias_ttbr, b27_pt_next;

static void check(const char *bench, const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("  FAIL %s: %s = %llu, expected %llu\n", bench, what, (unsigned long long)got,
               (unsigned long long)want);
        failures++;
    }
}

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static void fill_data(void) {
    for (size_t i = 0; i < 1024 * 1024; i++) data_buf[i] = (uint8_t)(i * 131u + 7u);
}

static void fill_pattern(uint8_t *buf) {
    for (size_t i = 0; i < B27_DATA_SIZE; i++) buf[i] = (uint8_t)(i * 131u + 7u);
}

static int pattern_ok(const uint8_t *buf) {
    for (size_t i = 0; i < B27_DATA_SIZE; i += 32) {
        for (int k = 0; k < 16; k++)
            if (buf[i + 16 + (size_t)k] != (uint8_t)((i + (size_t)k) * 131u + 7u)) return 0;
    }
    return 1;
}

static uint64_t *b27_pt_host(uint64_t pa) { return (uint64_t *)(pt_buf + (pa - B27_PT_PA)); }

static uint64_t b27_pt_alloc(void) {
    uint64_t pa = B27_PT_PA + b27_pt_next;
    b27_pt_next += 16384;
    if (b27_pt_next > B27_PT_SIZE) return 0;
    memset(b27_pt_host(pa), 0, 16384);
    return pa;
}

/* 16 KB granule, 48-bit VA: four levels, level 0 indexed by bit 47. */
static int b27_map_page(uint64_t ttbr, uint64_t va, uint64_t pa) {
    uint64_t table = ttbr;
    for (int level = 0; level < 3; level++) {
        int shift = 14 + 11 * (3 - level);
        uint64_t *e = &b27_pt_host(table)[(va >> shift) & 0x7ff];
        if (!(*e & 1)) {
            uint64_t t = b27_pt_alloc();
            if (!t) return -1;
            *e = t | 3;
        }
        table = *e & 0x0000ffffffffc000ull;
    }
    /* page, AttrIndx 0 (normal), AP=00 (EL1 RW), inner shareable, AF */
    b27_pt_host(table)[(va >> 14) & 0x7ff] = pa | 3 | 3u << 8 | 1u << 10;
    return 0;
}

static int b27_map_range(uint64_t ttbr, uint64_t va, uint64_t pa, size_t size) {
    for (size_t off = 0; off < size; off += 16384)
        if (b27_map_page(ttbr, va + off, pa + off) != 0) return -1;
    return 0;
}

static int build_b27_page_tables(void) {
    uint64_t code = (uint64_t)(uintptr_t)boot27_programs_begin;
    size_t code_len = (size_t)(boot27_programs_finish - boot27_programs_begin);
    b27_pt_next = 0;
    for (int s = 0; s < 2; s++) {
        uint64_t t = b27_pt_alloc();
        if (!t) return -1;
        b27_ttbr[s] = t | ((uint64_t)(s + 1) << 48); /* distinct ASIDs, as two processes have */
        if (b27_map_range(t, code, code, code_len) != 0) return -1;
        if (b27_map_range(t, (uint64_t)(uintptr_t)stack_buf, (uint64_t)(uintptr_t)stack_buf, 65536) != 0) return -1;
        uint64_t dpa = (uint64_t)(uintptr_t)(s ? data_buf2 : data_buf);
        if (b27_map_range(t, B27_DATA_VA, dpa, B27_DATA_SIZE) != 0) return -1;
    }
    return 0;
}

static int build_b27_alias_table(void) {
    uint64_t t = b27_pt_alloc();
    if (!t) return -1;
    b27_alias_ttbr = t | 0x33ull << 48;
    uint64_t code = (uint64_t)(uintptr_t)boot27_programs_begin;
    size_t code_len = (size_t)(boot27_programs_finish - boot27_programs_begin);
    if (b27_map_range(t, code, code, code_len) != 0) return -1;
    if (b27_map_range(t, (uint64_t)(uintptr_t)stack_buf, (uint64_t)(uintptr_t)stack_buf, 65536) != 0) return -1;
    if (b27_map_page(t, B27_ALIAS_VA1, (uint64_t)(uintptr_t)code_page) != 0) return -1;
    if (b27_map_page(t, B27_ALIAS_VA2, (uint64_t)(uintptr_t)alias_buf) != 0) return -1;
    return 0;
}

static void b27_mmu_common(HvCpu *cpu, int space) {
    cpu->mair_el1 = 0xff;                                       /* attr 0: normal write-back */
    cpu->tcr_el1 = 16 | 2u << 14 | 1u << 23 | 5ull << 32;      /* T0SZ 16, TG0 16K, EPD1, IPS 48 bits */
    cpu->ttbr0_el1 = b27_ttbr[space];
    cpu->sctlr_el1 |= 1 | 1u << 2 | 1u << 12;                   /* M, C, I */
    cpu->wc_armed = 1;                                          /* open the walk cache as the guest's first frame does */
    hv_tlb_flush(cpu);
}
static void b27_mmu_setup_a(HvCpu *cpu) { b27_mmu_common(cpu, 0); }

/* The content lookup by exact block key: a full page of 128 plans used to make
   a content hit on the oldest plan and a content miss walk the whole page's
   chain (up to 128 entries, each a random line of the entries array) under the
   cache lock; the exact-VA table answers both in one probe. */
static int bench_trans_cache_lookup(void) {
    enum { PER_PAGE = 128, PAGES = 512 };
    const size_t n = (size_t)PER_PAGE * PAGES;
    HvTransCache c;
    if (hv_trans_cache_init(&c, n, 16u << 20) != 0) return 1;
    static const uint32_t one[1] = { 0xd503201f };
    const uint64_t hash = hv_trans_cache_hash(one, sizeof one);
    HvTransCachePlan p;
    memset(&p, 0, sizeof p);
    p.nhot = 1;
    p.hot = one;
    const uint64_t vbase = 0x100000000ull, pbase = 0x200000000ull;
    int bad = 0;
    for (size_t pg = 0; pg < PAGES && !bad; pg++) {
        for (int j = 0; j < PER_PAGE; j++) {
            HvTransCacheEntry e = { .va = vbase + pg * 16384 + (uint64_t)j * 4,
                                    .pa = pbase + pg * 16384 + (uint64_t)j * 4,
                                    .flags = 1, .ninsns = 1, .hash = hash };
            if (hv_trans_cache_add_plan(&c, &e, &p) != 0) {
                bad = 1;
                break;
            }
        }
    }
    if (bad) {
        printf("  FAIL trans cache lookup: could not fill the arena\n");
        hv_trans_cache_free(&c);
        return 1;
    }
    const uint64_t kva = vbase + (uint64_t)(PAGES / 2) * 16384 + 100 * 4;
    const uint64_t kpa = pbase + (uint64_t)(PAGES / 2) * 16384 + 100 * 4;
    const uint64_t cva = vbase;                 /* the first (oldest) plan on page 0 */
    const uint64_t mva = vbase + 0x1000;        /* a block VA absent from page 0 */
    uint32_t nins = 0;
    const int kh = hv_trans_cache_find_key(&c, kva, kpa, 1, 0, NULL);
    const int km = hv_trans_cache_find_key(&c, vbase + 0x3fff0000ull, pbase, 1, 0, NULL);
    const int ch = hv_trans_cache_find_content(&c, cva, 1, one, 1, &nins, 0, NULL);
    const int cm = hv_trans_cache_find_content(&c, mva, 1, one, 1, &nins, 0, NULL);
    check("trans cache lookup", "key hit", kh >= 0, 1);
    check("trans cache lookup", "key miss", km == -1, 1);
    check("trans cache lookup", "content hit", ch >= 0, 1);
    check("trans cache lookup", "content miss", cm == -1, 1);
    const int iters = 200000;
    double t0, t1;
    int acc = 0;
    t0 = now_ms();
    for (int i = 0; i < iters; i++) acc += hv_trans_cache_find_key(&c, kva, kpa, 1, 0, NULL);
    t1 = now_ms();
    printf("  trans cache key hit        %6.1f ns/op\n", (t1 - t0) * 1e6 / iters);
    t0 = now_ms();
    for (int i = 0; i < iters; i++) acc += hv_trans_cache_find_key(&c, vbase + 0x3fff0000ull, pbase, 1, 0, NULL);
    t1 = now_ms();
    printf("  trans cache key miss       %6.1f ns/op\n", (t1 - t0) * 1e6 / iters);
    t0 = now_ms();
    for (int i = 0; i < iters; i++) acc += hv_trans_cache_find_content(&c, cva, 1, one, 1, &nins, 0, NULL);
    t1 = now_ms();
    printf("  trans cache content hit    %6.1f ns/op\n", (t1 - t0) * 1e6 / iters);
    t0 = now_ms();
    for (int i = 0; i < iters; i++) acc += hv_trans_cache_find_content(&c, mva, 1, one, 1, &nins, 0, NULL);
    t1 = now_ms();
    printf("  trans cache content miss   %6.1f ns/op\n", (t1 - t0) * 1e6 / iters);
    sink += acc;
    hv_trans_cache_free(&c);
    return bad ? 1 : 0;
}

/* A warm boot's plans when the guest slid its image and moved every block's physical page:
   the (VA, PA) key misses, so the exact-key content lookup must answer, placement must add
   the slide to PC-built addresses and move the RAM pointers by the page delta. */
static int bench_warm_slide(void) {
    static const TestProgram blocks = TEST_PROGRAM(boot27_blocks);
    static HvMachine tm;
    static HvCpu init, out;
    const uint64_t slide = 1u << 20;
    const size_t blob = (size_t)(boot27_programs_finish - boot27_programs_begin);
    const size_t blen = (size_t)((const char *)blocks.end - (const char *)blocks.start);
    const size_t off = (size_t)((const char *)blocks.start - boot27_programs_begin);
    if (blob + slide > (2u << 20)) return 1;
    uint8_t *buf = aligned_alloc(16384, 2u << 20);
    if (!buf) return 1;
    memset(buf, 0, 2u << 20);
    memcpy(buf, boot27_programs_begin, blob);
    memcpy(buf + slide, boot27_programs_begin, blob);
    const uint64_t base = (uint64_t)(uintptr_t)buf;
    TestProgram p1 = {"blocks-old", NULL, (const void *)(uintptr_t)(base + off),
                      (const void *)(uintptr_t)(base + off + blen)};
    TestProgram p2 = {"blocks-slid", NULL, (const void *)(uintptr_t)(base + slide + off),
                      (const void *)(uintptr_t)(base + slide + off + blen)};
    if (hv_machine_init(&tm, 8u << 20) != 0) { free(buf); return 1; }
    hv_trans_cache_free(&tm.trans_cache);
    int bad = hv_trans_cache_init(&tm.trans_cache, 65536, 32u << 20) != 0;
    bad |= hv_machine_add_ram(&tm, base, 2u << 20, buf, 0) != 0;
    bad |= hv_machine_add_ram(&tm, (uint64_t)(uintptr_t)stack_buf, 65536, stack_buf, 0) != 0;
    tm.trans_cache.recording = 1;
    tm.chain = 1;
    tm.text_anchor = base + 0x1000;
    hv_trans_cache_set_anchor(&tm.trans_cache, tm.text_anchor);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 4243, (uint64_t)(uintptr_t)stack_buf + 32768);
    double t0 = now_ms();
    bad |= run_jit(&tm, &p1, &init, &out, NULL);
    double t1 = now_ms();
    uint64_t xcold = out.x[0];
    size_t plans = tm.trans_cache.count;
    bad |= tm.trans_cache.count == 0;
    hv_flush_blocks(&tm);
    tm.text_anchor += slide;
    hv_trans_cache_set_anchor(&tm.trans_cache, tm.text_anchor);
    tm.stats_interval = 1000000;
    tm.stats.cache_replays = tm.stats.replay_key_hits = tm.stats.replay_key_bad = 0;
    tm.stats.replay_content_hits = tm.stats.replay_content_miss = tm.stats.replay_anchor0 = 0;
    double t2 = now_ms();
    bad |= run_jit(&tm, &p2, &init, &out, NULL);
    double t3 = now_ms();
    tm.stats_interval = 0;
    uint64_t replays = tm.stats.cache_replays;
    printf("  warm slide replay 4096 blocks (1 MB slide, moved PAs): cold %.3f ms (%zu plans), "
           "warm %.3f ms (%llu replays: %llu content, %llu key, %llu anchor0)\n",
           t1 - t0, plans, t3 - t2, (unsigned long long)replays,
           (unsigned long long)tm.stats.replay_content_hits, (unsigned long long)tm.stats.replay_key_hits,
           (unsigned long long)tm.stats.replay_anchor0);
    check("warm slide", "cold result", xcold, 4096);
    check("warm slide", "slid result", out.x[0], 4096);
    checks++;
    if (replays < 1024 || tm.stats.replay_content_hits < 512) {
        printf("  FAIL warm slide: the moved blocks did not replay from content (%llu replays, %llu content)\n",
               (unsigned long long)replays, (unsigned long long)tm.stats.replay_content_hits);
        failures++;
    }
    hv_machine_free(&tm);
    free(buf);
    return bad;
}

/* Cache pressure and the warm gate: many plans into a small arena (turn-overs and evictions),
   and how many first-seen plans a warm cache 70% full admits into its free space before the
   gate closes (the plan compaction leaves a loaded file below the 90% gate instead of above it). */
static int bench_cache_pressure(void) {
    static uint32_t hot[32], cold[4];
    static const uint64_t pool[2] = {0x1000, 0x24};
    static const uint8_t kinds[2] = {HV_TC_POOL_PC, HV_TC_POOL_PLAIN};
    static const HvTransCacheRel rel[2] = {{ .at = 3, .target = 2, .from_cold = 0 },
                                           { .at = 1, .target = 0, .from_cold = 2 } /* pool patch link */};
    static const HvTransCacheSite site[1] = {
        { .target = 0x10080, .at = 1, .stub = 4, .cond_at = 2, .flags = 1, .cold = 0, .stub_cold = 1, .has_cond = 1 } };
    HvTransCachePlan p = { .nhot = 32, .ncold = 4, .pool_at = 4, .npool = 2, .nrel = 2, .nsite = 1,
                           .hot = hot, .cold = cold, .pool = pool, .kinds = kinds, .rel = rel, .site = site };
    HvTransCache c;
    if (hv_trans_cache_init(&c, 4096, 1u << 20) != 0) return 1;
    double t0 = now_ms();
    int added = 0;
    for (int i = 0; i < 20000; i++) {
        HvTransCacheEntry e = { .va = 0x100000 + (uint64_t)i * 4, .pa = 0x200000 + (uint64_t)i * 4,
                                .flags = 1, .ninsns = 8, .hash = 0x5000 + (uint64_t)i };
        if (hv_trans_cache_add_plan(&c, &e, &p) != 0) break;
        added++;
    }
    double ms = now_ms() - t0;
    printf("  cache pressure %d plans (32-word hot): %.2f ms, %zu held, %llu evicted, %llu turn-overs, %.2f MB live\n",
           added, ms, c.count, (unsigned long long)c.evicted, (unsigned long long)c.turn_overs,
           (double)c.arena_live / (1024.0 * 1024.0));
    check("cache pressure", "all plans offered", added, 20000);
    check("cache pressure", "evictions happened", c.evicted > 0, 1);
    checks++;
    if (c.count > c.capacity || c.arena_live > c.arena_capacity) {
        printf("  FAIL cache pressure: count %zu/%zu, live %zu/%zu\n", c.count, c.capacity, c.arena_live,
               c.arena_capacity);
        failures++;
    }
    hv_trans_cache_free(&c);
    HvTransCache g;
    if (hv_trans_cache_init(&g, 16384, 1u << 20) != 0) return 1;
    g.warm = 1;
    g.warm_pct = 90;
    int warm_added = 0;
    for (int i = 0; i < 16384 && g.arena_live * 100u < g.arena_capacity * 70u; i++) {
        HvTransCacheEntry e = { .va = 0x400000 + (uint64_t)i * 4, .pa = 0x500000 + (uint64_t)i * 4,
                                .flags = 1, .ninsns = 8, .hash = 0x9000 + (uint64_t)i };
        if (hv_trans_cache_add_plan(&g, &e, &p) != 0) break;
        warm_added++;
    }
    int admitted = 0;
    double live_before_pct = 100.0 * (double)g.arena_live / (double)g.arena_capacity;
    for (int i = 0; i < 16384; i++) {
        uint64_t va = 0x800000 + (uint64_t)i * 4, pa = 0x900000 + (uint64_t)i * 4;
        if (hv_trans_cache_admit(&g, va, pa, 1) != 0) break;
        HvTransCacheEntry e = { .va = va, .pa = pa, .flags = 1, .ninsns = 8, .hash = 0xa000 + (uint64_t)i };
        if (hv_trans_cache_add_plan(&g, &e, &p) != 0) break;
        admitted++;
    }
    printf("  warm gate from %.0f%% live admitted %d first-seen plans before closing (90%% gate)\n", live_before_pct,
           admitted);
    check("warm gate", "filled to 70%", warm_added > 0, 1);
    checks++;
    if (admitted < 100) {
        printf("  FAIL warm gate: admitted only %d first-seen plans into free space\n", admitted);
        failures++;
    }
    hv_trans_cache_free(&g);
    return 0;
}

/* A warm boot's whole replay path: translate 4096 small blocks with recording,
   flush the code cache (the plans stay), and run again with everything served
   from the plan cache. */
static int bench_warm_replay(void) {
    static HvMachine tm;
    static HvCpu init, out;
    static const TestProgram blocks = TEST_PROGRAM(boot27_blocks);
    if (hv_machine_init(&tm, 8u << 20) != 0) return 1;
    hv_trans_cache_free(&tm.trans_cache);
    if (hv_trans_cache_init(&tm.trans_cache, 65536, 32u << 20) != 0) return 1;
    tm.trans_cache.recording = 1;
    tm.chain = 1;
    int bad = hv_machine_add_ram(&tm, (uint64_t)(uintptr_t)boot27_programs_begin,
                                 (size_t)(boot27_programs_finish - boot27_programs_begin),
                                 (void *)boot27_programs_begin, 1) != 0;
    bad |= hv_machine_add_ram(&tm, (uint64_t)(uintptr_t)stack_buf, 65536, stack_buf, 0) != 0;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 4242, (uint64_t)(uintptr_t)stack_buf + 32768);
    tm.stats_interval = 1000000;
    double t0 = now_ms();
    bad |= run_jit(&tm, &blocks, &init, &out, NULL);
    double t1 = now_ms();
    uint64_t xcold = out.x[0];
    size_t plans = tm.trans_cache.count;
    size_t plan_bytes = 0;
    for (size_t i = 0; i < plans; i++) plan_bytes += tm.trans_cache.entries[i].plan_len;
    HvStats before, after;
    hv_stats_total(&tm, &before);
    hv_flush_blocks(&tm); /* the code cache is emptied; the persistent plans stay */
    hv_stats_total(&tm, &before);
    double t2 = now_ms();
    bad |= run_jit(&tm, &blocks, &init, &out, NULL);
    double t3 = now_ms();
    hv_stats_total(&tm, &after);
    uint64_t replays = after.cache_replays - before.cache_replays;
    printf("  warm replay 4096 blocks: cold %.3f ms (%zu plans, %zu B, mean %.0f B), warm %.3f ms (%llu replays)\n",
           t1 - t0, plans, plan_bytes, plans ? (double)plan_bytes / (double)plans : 0.0, t3 - t2,
           (unsigned long long)replays);
    check("warm replay", "cold result", xcold, 4096);
    check("warm replay", "warm result", out.x[0], 4096);
    checks++;
    if (plans < 2048 || replays < 1024) {
        printf("  FAIL warm replay: too few plans replayed (%zu plans, %llu replays)\n", plans,
               (unsigned long long)replays);
        failures++;
    }
    hv_machine_free(&tm);
    return bad ? 1 : 0;
}

static int bench_returns(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_returns);
    static HvCpu init, out;
    uintptr_t d = (uintptr_t)boot27_ret_inner - (uintptr_t)boot27_ret_outer;
    check("return table", "call sites 32 KB apart", (d & 32767) == 0, 1);
    check("return table", "same 8192-entry slot", (((uintptr_t)boot27_ret_outer + 8) >> 2 & 8191) ==
                                                       (((uintptr_t)boot27_ret_inner + 8) >> 2 & 8191), 1);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 101, (uint64_t)(uintptr_t)stack_buf + 32768);
    if (run_jit(&m, &p, &init, &out, NULL)) return 1;
    HvStats before, after;
    m.stats_interval = 1000000;
    hv_stats_total(&m, &before);
    double t0 = now_ms();
    int bad = run_jit(&m, &p, &init, &out, NULL);
    double ms = now_ms() - t0;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    uint64_t raw = after.ijc_light_raw - before.ijc_light_raw;
    printf("  return table 100000 calls, 32 KB collision: %.2f ms, %llu raw-return fills\n", ms,
           (unsigned long long)raw);
    check("return table", "iterations", out.x[20], 0);
    /* With an 8192-entry table the inner call overwrites the outer call site's slot every
       iteration, so nearly every return is a raw fill; the 32768-entry table has none. */
    checks++;
    if (raw > 5000) {
        printf("  FAIL return table: returns missed the table (%llu raw fills)\n", (unsigned long long)raw);
        failures++;
    }
    return bad;
}

static int bench_ibc(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_ibc);
    static HvCpu init, out;
    const uint64_t base = (uint64_t)(uintptr_t)ibc_buf;
    const uint64_t deltas[3] = { (UINT64_C(1) << 19) | (UINT64_C(1) << 3),
                                 (UINT64_C(1) << 20) | (UINT64_C(1) << 4),
                                 (UINT64_C(1) << 21) | (UINT64_C(1) << 5) };
    uint64_t table[8];
    uint64_t first_idx = 0;
    int collide = 1;
    for (int k = 0; k < 8; k++) {
        uint64_t a = base;
        for (int b = 0; b < 3; b++)
            if ((k >> b) & 1) a ^= deltas[b];
        table[k] = a;
        *(uint32_t *)(uintptr_t)a = 0xd61f03c0u; /* br x30 */
        uint64_t idx = (((a ^ (a >> 16) ^ (a >> 46)) >> 2) & ((1u << HV_IJC_SET_BITS) - 1));
        if (!k) first_idx = idx;
        else if (idx != first_idx) collide = 0;
    }
    check("ibc", "targets collide in one set", collide, 1);
    memcpy(data_buf, table, sizeof table);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 202, (uint64_t)(uintptr_t)stack_buf + 32768);
    init.x[0] = (uint64_t)(uintptr_t)data_buf;
    init.x[1] = 50000;
    if (run_jit(&m, &p, &init, &out, NULL)) return 1;
    HvStats before, after;
    m.stats_interval = 1000000;
    hv_stats_total(&m, &before);
    double t0 = now_ms();
    int bad = run_jit(&m, &p, &init, &out, NULL);
    double ms = now_ms() - t0;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    uint64_t fills = after.ijc_light_lookup - before.ijc_light_lookup;
    printf("  ibc 50000 branches over 8 colliding targets: %.2f ms, %llu lookup fills\n", ms,
           (unsigned long long)fills);
    check("ibc", "iterations", out.x[0], 50000);
    checks++;
    /* Eight ways keep all eight targets of one set: only the first visits fill. */
    if (fills > 64) {
        printf("  FAIL ibc: colliding targets still missed (%llu fills)\n", (unsigned long long)fills);
        failures++;
    }
    return bad;
}

static int bench_kept_writes(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_kept_writes);
    static HvCpu init, out;
    const uint32_t iters = 50000;
    const uint64_t word = 0x1122334455667788ull;
    memcpy(code_page, boot27_leaf, 8);
    memset(code_page + 8, 0, 16384 - 8);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 303, (uint64_t)(uintptr_t)stack_buf + 32768);
    init.x[0] = (uint64_t)(uintptr_t)code_page;
    init.x[1] = iters;
    int saved = hv_knob[HV_K_SMCFINE];
    hv_knob[HV_K_SMCFINE] = 1 << 20; /* keep the page's code for the whole run */
    if (run_jit(&m, &p, &init, &out, NULL)) {
        hv_knob[HV_K_SMCFINE] = saved;
        return 1;
    }
    HvStats before, after;
    m.stats_interval = 1000000;
    hv_stats_total(&m, &before);
    double t0 = now_ms();
    int bad = run_jit(&m, &p, &init, &out, NULL);
    double ms = now_ms() - t0;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    hv_knob[HV_K_SMCFINE] = saved;
    uint64_t helpers = after.helper[HV_OP_MEM] - before.helper[HV_OP_MEM];
    uint64_t kept = after.smc_kept - before.smc_kept;
    printf("  kept code-page stores 50000: %.2f ms, %llu MEM helpers, %llu kept\n", ms,
           (unsigned long long)helpers, (unsigned long long)kept);
    check("kept writes", "value", out.x[0], word);
    HvRam *cr = hv_ram_lookup(&m, (uint64_t)(uintptr_t)code_page);
    check("kept writes", "still code", cr && cr->code_pages[0] ? 1 : 0, 1);
    return bad;
}

static int bench_island_writes(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_island_writes);
    static HvCpu init, out;
    const uint32_t iters = 50000;
    const uint64_t word = 0x1122334455667788ull;
    memcpy(code_page, boot27_leaf, 8);
    memset(code_page + 8, 0, 16384 - 8);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 305, (uint64_t)(uintptr_t)stack_buf + 32768);
    init.x[0] = (uint64_t)(uintptr_t)code_page;
    init.x[1] = iters;
    int saved = hv_knob[HV_K_SMCFINE];
    hv_knob[HV_K_SMCFINE] = 1 << 20; /* keep the page's code for the whole run */
    if (run_jit(&m, &p, &init, &out, NULL)) { /* translate the blocks */
        hv_knob[HV_K_SMCFINE] = saved;
        return 1;
    }
    HvStats before, after;
    m.stats_interval = 1000000;
    hv_stats_total(&m, &before);
    double t0 = now_ms();
    int bad = run_jit(&m, &p, &init, &out, NULL);
    double ms = now_ms() - t0;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    hv_knob[HV_K_SMCFINE] = saved;
    uint64_t helpers = after.helper[HV_OP_MEM] - before.helper[HV_OP_MEM];
    uint64_t kept = after.smc_kept - before.smc_kept;
    printf("  island code-page stores 50000: %.2f ms, %llu MEM helpers, %llu kept\n", ms,
           (unsigned long long)helpers, (unsigned long long)kept);
    check("island writes", "value", out.x[0], word);
    HvRam *cr = hv_ram_lookup(&m, (uint64_t)(uintptr_t)code_page);
    check("island writes", "still code", cr && cr->code_pages[0] ? 1 : 0, 1);
    /* The island answered every store in the block: no MEM helper ran, and the kept count
       (the island's own, folded into smc_kept) is the loop's whole count. */
    check("island writes", "no MEM helpers", helpers, 0);
    check("island writes", "island kept the stores", kept, iters);
    /* A write whose part is noted as code still leaves for the helper, which drops the page:
       the island's check falls through, the block is gone and the store is still made. */
    if (cr) {
        uint64_t gen0 = __atomic_load_n(&cr->page_gen[0], __ATOMIC_RELAXED);
        __atomic_store_n(&cr->smc[0].mask, hv_code_bits(0x400, 8), __ATOMIC_SEQ_CST);
        m.stats_interval = 1000000;
        hv_stats_total(&m, &before);
        bad |= run_jit(&m, &p, &init, &out, NULL);
        hv_stats_total(&m, &after);
        m.stats_interval = 0;
        uint64_t helpers2 = after.helper[HV_OP_MEM] - before.helper[HV_OP_MEM];
        checks++;
        if (out.x[0] != word || cr->code_pages[0] ||
            __atomic_load_n(&cr->page_gen[0], __ATOMIC_RELAXED) == gen0 || helpers2 == 0) {
            printf("  FAIL island writes: a write on noted code did not take the fallback "
                   "(value %llx, code %u, gen %llu -> %llu, %llu helpers)\n",
                   (unsigned long long)out.x[0], cr->code_pages[0], (unsigned long long)gen0,
                   (unsigned long long)__atomic_load_n(&cr->page_gen[0], __ATOMIC_RELAXED),
                   (unsigned long long)helpers2);
            failures++;
        }
    }
    return bad;
}

/* A code-page entry in a TLB slot must not answer a store to another page that aliases the
   slot: the island checks the read tag as well as the sentinel, or it stores through the
   other page's addend. VA1 holds the translated leaf (its entry gets the write sentinel);
   VA2 is another page in the same slot and receives the store. */
static int bench_island_alias(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_island_alias);
    static HvCpu cpu, init;
    memcpy(code_page, boot27_leaf, 8);
    memset(code_page + 8, 0, 16384 - 8);
    memset(alias_buf, 0, 16384);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 406, (uint64_t)(uintptr_t)stack_buf + 32768);
    hv_cpu_reset(&cpu, &m);
    cpu.mair_el1 = 0xff;
    cpu.tcr_el1 = 16 | 2u << 14 | 1u << 23 | 5ull << 32;
    cpu.ttbr0_el1 = b27_alias_ttbr;
    cpu.sctlr_el1 |= 1 | 1u << 2 | 1u << 12;
    cpu.wc_armed = 1;
    hv_tlb_flush(&cpu);
    int bad = 0;
    for (int run = 0; run < 2; run++) {
        memcpy(cpu.x, init.x, sizeof cpu.x);
        memcpy(cpu.v, init.v, sizeof cpu.v);
        cpu.sp = init.sp;
        cpu.nzcv = init.nzcv;
        cpu.fpcr = init.fpcr;
        cpu.fpsr = init.fpsr;
        cpu.x[0] = B27_ALIAS_VA1;
        cpu.x[1] = B27_ALIAS_VA2;
        cpu.pc = (uint64_t)(uintptr_t)p.start;
        cpu.exit_reason = 0;
        m.stop_pc = (uint64_t)(uintptr_t)p.end;
        m.stop_pc2 = ~0ull;
        if (hv_run(&cpu) != HV_EXIT_HALT) bad = 1;
        check("island alias", "stored to the alias page", *(uint32_t *)(void *)alias_buf, 0x1234);
        check("island alias", "loaded result", cpu.x[0], 0x1234);
        check("island alias", "code page intact", memcmp(code_page, boot27_leaf, 8) == 0, 1);
    }
    m.stop_pc = ~0ull;
    return bad;
}

static int bench_mem_mix(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_mem_mix);
    static HvCpu init, out;
    fill_data();
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 404, (uint64_t)(uintptr_t)stack_buf + 32768);
    init.x[0] = (uint64_t)(uintptr_t)data_buf;
    init.x[1] = 1;
    if (run_jit(&m, &p, &init, &out, NULL)) return 1; /* translate the blocks */
    fill_data();
    init.x[0] = (uint64_t)(uintptr_t)data_buf;
    init.x[1] = 4;
    HvStats before, after;
    m.stats_interval = 1000000;
    hv_stats_total(&m, &before);
    double t0 = now_ms();
    int bad = run_jit(&m, &p, &init, &out, NULL);
    double ms = now_ms() - t0;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    /* The program copies bytes 0..15 of every 32-byte block to 16..31. */
    int ok = 1;
    for (size_t i = 0; i < 1024 * 1024 && ok; i += 32) {
        uint8_t want[16];
        for (int k = 0; k < 16; k++) want[k] = (uint8_t)((i + (size_t)k) * 131u + 7u);
        for (int k = 0; k < 16; k++)
            if (data_buf[i + 16 + (size_t)k] != want[k]) { ok = 0; break; }
    }
    uint64_t helpers = after.helper[HV_OP_MEM] - before.helper[HV_OP_MEM];
    uint64_t refills = after.refills - before.refills;
    uint64_t failed_refills = after.refill_failed - before.refill_failed;
    printf("  memory mix 4 x 1 MB (groups, TLB, pages): %.2f ms, %llu slow mem, %llu TLB refills "
           "(%llu failed)\n", ms, (unsigned long long)helpers, (unsigned long long)refills,
           (unsigned long long)failed_refills);
    check("memory mix", "buffer copied", ok, 1);
    check("memory mix", "result", out.x[0], 0);
    return bad;
}

/* MMU-on memory mix: the same grouped program, code/stack identity-mapped and the
   1 MB buffer at another guest VA, with a cold TLB and the walk cache open. Every
   data page takes one TLB miss and one page-table walk in the first pass. */
static int bench_mmu_mix(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_mem_mix);
    static HvCpu init, out;
    fill_data();
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 404, (uint64_t)(uintptr_t)stack_buf + 32768);
    init.x[0] = B27_DATA_VA;
    init.x[1] = 1;
    if (run_jit(&m, &p, &init, &out, b27_mmu_setup_a)) return 1; /* translate the blocks */
    fill_data();
    init.x[0] = B27_DATA_VA;
    init.x[1] = 4;
    HvStats before, after;
    m.stats_interval = 1000000;
    hv_stats_total(&m, &before);
    double t0 = now_ms();
    int bad = run_jit(&m, &p, &init, &out, b27_mmu_setup_a);
    double ms = now_ms() - t0;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    uint64_t refills = after.refills - before.refills;
    uint64_t wch = after.wc_hits - before.wc_hits, wcm = after.wc_misses - before.wc_misses;
    uint64_t failed = after.refill_failed - before.refill_failed;
    printf("  mmu mix 4 x 1 MB (EL1, MMU on, cold TLB): %.2f ms, %llu TLB refills, walk cache %llu hits / "
           "%llu misses, %llu failed refills\n", ms, (unsigned long long)refills,
           (unsigned long long)wch, (unsigned long long)wcm, (unsigned long long)failed);
    check("mmu mix", "buffer copied", pattern_ok(data_buf), 1);
    check("mmu mix", "result", out.x[0], 0);
    checks++;
    if (refills < 64 || wcm < 64) {
        printf("  FAIL mmu mix: the MMU path was not exercised (%llu refills, %llu walk misses)\n",
               (unsigned long long)refills, (unsigned long long)wcm);
        failures++;
    }
    return bad;
}

static int b27_run_segment(HvCpu *cpu, const TestProgram *p, const HvCpu *init) {
    memcpy(cpu->x, init->x, sizeof cpu->x);
    memcpy(cpu->v, init->v, sizeof cpu->v);
    cpu->sp = init->sp;
    cpu->nzcv = init->nzcv;
    cpu->fpcr = init->fpcr;
    cpu->fpsr = init->fpsr;
    cpu->x[0] = B27_DATA_VA;
    cpu->x[1] = 1;
    cpu->pc = (uint64_t)(uintptr_t)p->start;
    cpu->exit_reason = 0;
    m.stop_pc = (uint64_t)(uintptr_t)p->end;
    m.stop_pc2 = ~0ull;
    return hv_run(cpu);
}

/* A process switch as sysreg.c does one, optionally dropping the live user TLB and
   the stashes (a TLBI) while keeping the walk cache as the address-space-tagged
   cache does across a switch. */
static void b27_select_space(HvCpu *cpu, int space, int drop) {
    uint64_t now = b27_ttbr[space], old = cpu->ttbr0_el1;
    if (old != now) {
        cpu->ttbr0_el1 = now;
        hv_tlb_switch_user(cpu, old, now);
        hv_ijc_switch(cpu);
    }
    if (drop) {
        hv_tlb_flush_user(cpu);
        hv_tlb_stash_drop(cpu, -1);
    }
}

/* Process-switch churn over two address spaces: the same program and stack in both,
   the data VA mapped to data_buf in one and data_buf2 in the other. With drop=0 the
   stash brings each space's TLB entries back (the steady-state switch path); with
   drop=1 a TLBI drops the TLB entries but the walk cache still holds each space's
   pages, so every pass refills them without walking the tables. */
static int bench_mmu_switch(void) {
    static const TestProgram p = TEST_PROGRAM(boot27_mem_mix);
    static HvCpu cpu, init;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 405, (uint64_t)(uintptr_t)stack_buf + 32768);
    fill_pattern(data_buf);
    fill_pattern(data_buf2);
    hv_cpu_reset(&cpu, &m);
    b27_mmu_common(&cpu, 0);
    int bad = 0;
    const int passes = 64;
    m.stats_interval = 0;
    for (int w = 0; w < 2; w++) {
        b27_select_space(&cpu, w, 0);
        if (b27_run_segment(&cpu, &p, &init) != HV_EXIT_HALT) bad = 1;
    }
    /* Same loop in one address space with its TLB entries live: the execution baseline
       the switch and TLB-drop numbers are measured against. */
    {
        double t0 = now_ms();
        for (int i = 0; i < passes && !bad; i++)
            if (b27_run_segment(&cpu, &p, &init) != HV_EXIT_HALT) bad = 1;
        double ms = now_ms() - t0;
        printf("  mmu loop %d x 1 MB (same space, TLB live): %.2f ms (%.1f us/pass)\n", passes, ms,
               ms * 1000.0 / passes);
        check("mmu loop", "64 passes", bad, 0);
    }
    for (int mode = 0; mode < 2 && !bad; mode++) {
        int drop = mode;
        HvStats before, after;
        m.stats_interval = 1000000;
        hv_stats_total(&m, &before);
        double t0 = now_ms();
        for (int i = 0; i < passes && !bad; i++) {
            b27_select_space(&cpu, i & 1, drop);
            if (b27_run_segment(&cpu, &p, &init) != HV_EXIT_HALT) bad = 1;
        }
        double ms = now_ms() - t0;
        hv_stats_total(&m, &after);
        m.stats_interval = 0;
        uint64_t refills = after.refills - before.refills;
        uint64_t wch = after.wc_hits - before.wc_hits, wcm = after.wc_misses - before.wc_misses;
        uint64_t saves = after.stash_saves - before.stash_saves, hits = after.stash_hits - before.stash_hits;
        printf("  mmu switch%s %d x 1 MB: %.2f ms (%zu us/pass), %llu refills, walk %llu hits / %llu misses, "
               "stash %llu saves / %llu hits\n", drop ? "+TLBI" : "", passes, ms, (size_t)(ms * 1000.0 / passes),
               (unsigned long long)refills, (unsigned long long)wch, (unsigned long long)wcm,
               (unsigned long long)saves, (unsigned long long)hits);
        if (drop) {
            checks++;
            if (refills < (uint64_t)passes * 32 || wch < (uint64_t)passes * 32) {
                printf("  FAIL mmu switch+TLBI: walk cache/TLB refill not exercised (%llu refills, %llu hits)\n",
                       (unsigned long long)refills, (unsigned long long)wch);
                failures++;
            }
        } else {
            checks++;
            if (hits == 0) {
                printf("  FAIL mmu switch: the stash did not carry entries across the switch\n");
                failures++;
            }
        }
    }
    check("mmu switch", "data space A", pattern_ok(data_buf), 1);
    check("mmu switch", "data space B", pattern_ok(data_buf2), 1);
    m.stop_pc = ~0ull;
    return bad;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (hv_machine_init(&m, 8 << 20) != 0) return 1;
    m.chain = 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)boot27_programs_begin,
                           (size_t)(boot27_programs_finish - boot27_programs_begin),
                           (void *)boot27_programs_begin, 1) != 0) return 1;
    stack_buf = aligned_alloc(16384, 65536);
    data_buf = aligned_alloc(16384, B27_DATA_SIZE);
    data_buf2 = aligned_alloc(16384, B27_DATA_SIZE);
    code_page = aligned_alloc(16384, 16384);
    alias_buf = aligned_alloc(16384, 16384);
    ibc_buf = aligned_alloc(1u << 22, 1u << 22);
    pt_buf = aligned_alloc(16384, B27_PT_SIZE);
    if (!stack_buf || !data_buf || !data_buf2 || !code_page || !alias_buf || !ibc_buf || !pt_buf) return 1;
    memset(code_page, 0, 16384);
    memset(alias_buf, 0, 16384);
    memset(ibc_buf, 0, 1u << 22);
    memset(pt_buf, 0, B27_PT_SIZE);
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack_buf, 65536, stack_buf, 0) != 0) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)data_buf, B27_DATA_SIZE, data_buf, 0) != 0) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)code_page, 16384, code_page, 0) != 0) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)alias_buf, 16384, alias_buf, 0) != 0) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)ibc_buf, 1u << 22, ibc_buf, 0) != 0) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)data_buf2, B27_DATA_SIZE, data_buf2, 0) != 0) return 1;
    if (hv_machine_add_ram(&m, B27_PT_PA, B27_PT_SIZE, pt_buf, 0) != 0) return 1;
    if (build_b27_page_tables() != 0) return 1;
    if (build_b27_alias_table() != 0) return 1;

    printf("boot27 benchmarks (mimicking the macOS 27 boot profile):\n");
    failures += bench_trans_cache_lookup();
    failures += bench_warm_replay();
    failures += bench_warm_slide();
    failures += bench_cache_pressure();
    failures += bench_returns();
    failures += bench_ibc();
    failures += bench_kept_writes();
    failures += bench_island_writes();
    failures += bench_island_alias();
    failures += bench_mem_mix();
    failures += bench_mmu_mix();
    failures += bench_mmu_switch();
    printf("boot27 benchmarks: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}

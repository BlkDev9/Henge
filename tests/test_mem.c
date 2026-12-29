#include "harness.h"

#include <stdlib.h>

#include "mmu.h"
#include "translate.h"

DECLARE_PROGRAM(single);
DECLARE_PROGRAM(stolen_mem);
DECLARE_PROGRAM(pairs);
DECLARE_PROGRAM(simd_mem);
DECLARE_PROGRAM(exclusive);
DECLARE_PROGRAM(atomics);
DECLARE_PROGRAM(literal);
DECLARE_PROGRAM(loops);
DECLARE_PROGRAM(epilogue);
DECLARE_PROGRAM(dczva);
DECLARE_PROGRAM(pageend);
DECLARE_PROGRAM(groups);
DECLARE_PROGRAM(mmio);
extern const char mem_programs_begin[], mem_programs_finish[];

static const TestProgram programs[] = {
    TEST_PROGRAM(single), TEST_PROGRAM(stolen_mem), TEST_PROGRAM(pairs),   TEST_PROGRAM(simd_mem),
    TEST_PROGRAM(exclusive), TEST_PROGRAM(atomics),  TEST_PROGRAM(literal), TEST_PROGRAM(loops), TEST_PROGRAM(epilogue),
    TEST_PROGRAM(dczva), TEST_PROGRAM(pageend), TEST_PROGRAM(groups),
};

#define DATA_SIZE 65536
#define STACK_SIZE 65536
#define PT_SIZE (256 * 1024)
#define DATA_PA 0x40000000ull /* where the data buffer sits in guest PA when the MMU is on */
#define PT_PA 0x80000000ull

static uint8_t *data, *stack, *pt;
static uint64_t data_seed;
static uint64_t ttbr0, ttbr0_el0, pt_next, map_ap;

static void reset_data(void) {
    uint64_t s = data_seed * 0x2545f4914f6cdd1dull + 7;
    for (size_t i = 0; i < DATA_SIZE; i += 8) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        memcpy(data + i, &s, 8);
    }
}

/* 16 KB granule, 48-bit VA: four levels, level 0 indexed by bit 47. */
static uint64_t *pt_host(uint64_t pa) {
    return (uint64_t *)(pt + (pa - PT_PA));
}

static uint64_t pt_alloc(void) {
    uint64_t pa = PT_PA + pt_next;
    pt_next += 16384;
    memset(pt_host(pa), 0, 16384);
    return pa;
}

static void map_page(uint64_t va, uint64_t pa) {
    uint64_t table = ttbr0;
    for (int level = 0; level < 3; level++) {
        int shift = 14 + 11 * (3 - level);
        uint64_t *e = &pt_host(table)[(va >> shift) & 0x7ff];
        if (!(*e & 1)) *e = pt_alloc() | 3;
        table = *e & 0x0000ffffffffc000ull;
    }
    /* page, AttrIndx 0 (normal), AP=00 (EL1 RW), inner shareable, AF */
    pt_host(table)[(va >> 14) & 0x7ff] = pa | 3 | 3u << 8 | 1u << 10 | map_ap;
}

static void map_range(uint64_t va, uint64_t pa, uint64_t size) {
    for (uint64_t off = 0; off < size; off += 16384) map_page(va + off, pa + off);
}

static void build_page_tables(void) {
    pt_next = 0;
    ttbr0 = pt_alloc();
    uint64_t code = (uint64_t)(uintptr_t)mem_programs_begin;
    map_range(code, code, mem_programs_finish - mem_programs_begin);
    map_range((uint64_t)(uintptr_t)stack, (uint64_t)(uintptr_t)stack, STACK_SIZE);
    map_range((uint64_t)(uintptr_t)data, DATA_PA, DATA_SIZE);
    /* The same for EL0: code read-only at both ELs (EL0-writable memory never runs at EL1), data and stack read-write. */
    ttbr0_el0 = pt_alloc();
    uint64_t root = ttbr0;
    ttbr0 = ttbr0_el0;
    map_ap = 3u << 6;
    map_range(code, code, mem_programs_finish - mem_programs_begin);
    map_ap = 1u << 6;
    map_range((uint64_t)(uintptr_t)stack, (uint64_t)(uintptr_t)stack, STACK_SIZE);
    map_range((uint64_t)(uintptr_t)data, DATA_PA, DATA_SIZE);
    map_ap = 0;
    ttbr0 = root;
}

static void mmu_on(HvCpu *cpu) {
    cpu->mair_el1 = 0xff;                                       /* attr 0: normal write-back */
    cpu->tcr_el1 = 16 | 2u << 14 | 1u << 23 | 5ull << 32;      /* T0SZ 16, TG0 16K, EPD1, IPS 48 bits */
    cpu->ttbr0_el1 = ttbr0;
    cpu->sctlr_el1 |= 1 | 1u << 2 | 1u << 12;                   /* M, C, I */
    hv_tlb_flush(cpu);
}

/* The program at EL0: its accesses through the user TLB table (the other modes run at EL1). */
static void mmu_on_el0(HvCpu *cpu) {
    mmu_on(cpu);
    cpu->ttbr0_el1 = ttbr0_el0;
    cpu->sctlr_el1 |= 1u << 14 | 1u << 15 | 1u << 26;          /* DZE, UCT, UCI: DC ZVA, CTR_EL0, cache ops at EL0 */
    cpu->el = 0;
    hv_tlb_flush(cpu);
}

/* A device that logs every access and answers reads with offset * 0x01010101 + size. */
typedef struct { uint64_t off, val; unsigned size, write; } DevAccess;
static DevAccess dev_log[32];
static int dev_n;

static uint64_t dev_read(void *opaque, uint64_t off, unsigned size) {
    (void)opaque;
    uint64_t v = off * 0x0101010101010101ull + size;
    if (size < 8) v &= (1ull << (size * 8)) - 1;
    dev_log[dev_n++] = (DevAccess){off, v, size, 0};
    return v;
}

static void dev_write(void *opaque, uint64_t off, uint64_t val, unsigned size) {
    (void)opaque;
    dev_log[dev_n++] = (DevAccess){off, val, size, 1};
}

/* The same device, answering reads through the SIMD-safe fast_read the TLB-miss slow path uses
   (hv_mem_fast_device): the values and the log are the same; only which reads bypass the helper
   differs. */
static int fast_read_n;
static int test_fast_read(void *opaque, uint64_t off, unsigned size, uint64_t *out) {
    (void)opaque;
    if (size > 8) return 0;
    fast_read_n++;
    uint64_t v = off * 0x0101010101010101ull + size;
    if (size < 8) v &= (1ull << (size * 8)) - 1;
    dev_log[dev_n++] = (DevAccess){off, v, size, 0};
    *out = v;
    return 1;
}

static int test_mmio(HvMachine *m, const char *label) {
    static const TestProgram p = TEST_PROGRAM(mmio);
    static HvCpu init, jit;
    const uint64_t base = 0x20000000;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 77, (uint64_t)(uintptr_t)stack + STACK_SIZE / 2);
    init.x[0] = base;
    dev_n = 0;
    if (run_jit(m, &p, &init, &jit, NULL)) return 1;
    const struct { uint64_t off; unsigned size, write; } want[] = {
        {0, 4, 1}, {4, 4, 0}, {3, 1, 1}, {6, 2, 0}, {16, 8, 1}, {24, 8, 1},
        {8, 8, 0}, {32, 8, 0}, {64, 8, 1}, {72, 8, 0},
    };
    int bad = dev_n != (int)(sizeof want / sizeof want[0]);
    for (int i = 0; i < dev_n && !bad; i++)
        if (dev_log[i].off != want[i].off || dev_log[i].size != want[i].size || dev_log[i].write != want[i].write) bad = 1;
    if (!bad) {
        bad |= dev_log[0].val != (uint32_t)init.x[1] || dev_log[2].val != (uint8_t)init.x[3];
        bad |= dev_log[4].val != init.x[5] || dev_log[5].val != init.x[6] || dev_log[8].val != base + 64;
        bad |= jit.x[2] != 4 * 0x01010101ull + 4 || jit.x[4] != 0x0606 + 2 || jit.x[7] != 8 * 0x0101010101010101ull + 8;
        /* LDP of two words from MMIO is one 8-byte read here */
        uint64_t pairv = 32 * 0x0101010101010101ull + 8;
        bad |= jit.x[8] != (uint32_t)pairv || jit.x[9] != pairv >> 32;
        bad |= jit.x[28] != 72 * 0x0101010101010101ull + 8;
    }
    if (bad)
        for (int i = 0; i < dev_n; i++)
            printf("  mmio: %s off %llu size %u val %llx\n", dev_log[i].write ? "write" : "read",
                   (unsigned long long)dev_log[i].off, dev_log[i].size, (unsigned long long)dev_log[i].val);
    printf("%-11s %-18s: %s\n", "mmio", label, bad ? "FAIL" : "ok");
    return bad;
}

int main(void) {
    setenv("HV_GROUPS", "1", 0); /* grouped accesses are off by default: test them here */
    setvbuf(stdout, NULL, _IONBF, 0);
    static HvMachine m;
    if (hv_machine_init(&m, 8 << 20) != 0) return 1;
    data = aligned_alloc(16384, DATA_SIZE);
    stack = aligned_alloc(16384, STACK_SIZE);
    pt = aligned_alloc(16384, PT_SIZE);
    uint64_t code = (uint64_t)(uintptr_t)mem_programs_begin;
    hv_machine_add_ram(&m, code, mem_programs_finish - mem_programs_begin, (void *)mem_programs_begin, 1);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, STACK_SIZE, stack, 0);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)data, DATA_SIZE, data, 0);
    hv_machine_add_ram(&m, DATA_PA, DATA_SIZE, data, 0); /* the same memory, at another PA */
    hv_machine_add_ram(&m, PT_PA, PT_SIZE, pt, 0);
    build_page_tables();
    m.trace = getenv("HV_TRACE") != NULL;

    static const char *mode_names[] = {"C slow path", "fast path", "fast path, MMU on", "fast path, EL0"};
    size_t count = sizeof programs / sizeof programs[0];
    int failed = 0;
    static uint8_t native_data[DATA_SIZE];
    for (int mode = 0; mode < 4; mode++) {
        m.slow_mem = mode == 0;
        hv_flush_blocks(&m);
        for (size_t i = 0; i < count; i++) {
            const TestProgram *p = &programs[i];
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i + 11, (uint64_t)(uintptr_t)stack + STACK_SIZE / 2);
            init.x[0] = (uint64_t)(uintptr_t)data;
            data_seed = i + 3;
            run_native(p, &init, &native, reset_data);
            memcpy(native_data, data, DATA_SIZE);
            reset_data();
            m.stats_interval = 1000000; /* counts helper calls; never long enough to print */
            HvStats before, after;
            hv_stats_total(&m, &before);
            int bad = run_jit(&m, p, &init, &jit, mode == 2 ? mmu_on : mode == 3 ? mmu_on_el0 : NULL);
            hv_stats_total(&m, &after);
            m.stats_interval = 0;
            if (!bad) bad = compare_cpus(p->name, &native, &jit);
            for (size_t off = 0; off < DATA_SIZE && !bad; off += 8)
                if (memcmp(native_data + off, data + off, 8) != 0) {
                    uint64_t a, b;
                    memcpy(&a, native_data + off, 8);
                    memcpy(&b, data + off, 8);
                    printf("  %s: data+%zu native %016llx jit %016llx\n", p->name, off, (unsigned long long)a,
                           (unsigned long long)b);
                    bad = 1;
                }
            printf("%-11s %-18s: %-4s (%llu slow-path accesses)\n", p->name, mode_names[mode], bad ? "FAIL" : "ok",
                   (unsigned long long)(after.helper[HV_OP_MEM] - before.helper[HV_OP_MEM]));
            failed += bad != 0;
        }
    }
    hv_machine_add_mmio(&m, 0x20000000, 0x1000, NULL, dev_read, dev_write, "test device");
    m.slow_mem = 0;
    failed += test_mmio(&m, "fast path");
    /* With a fast_read on the device, single GPR loads are completed by hv_mem_fast_device without
       the helper; the program's values, and its writes (which still take the helper), stay the same. */
    m.mmio[m.nmmio - 1].fast_read = test_fast_read;
    fast_read_n = 0;
    failed += test_mmio(&m, "fast_read path");
    if (!fast_read_n) {
        printf("  FAIL mmio fast_read: the slow path never used the device's fast_read\n");
        failed++;
    }
    m.mmio[m.nmmio - 1].fast_read = NULL;

    /* The shared TLB-miss slow path's descriptor must survive a plan: record the blocks, flush the code
       cache, and run the program again with an empty TLB so the replayed descriptor's placement-patched
       retry offset is the one used. */
    {
        const TestProgram *p = &programs[0];
        static HvCpu init, native, jit;
        hv_trans_cache_free(&m.trans_cache);
        if (hv_trans_cache_init(&m.trans_cache, 64, 1u << 20) != 0) return 1;
        m.trans_cache.recording = 1;
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 97, (uint64_t)(uintptr_t)stack + STACK_SIZE / 2);
        init.x[0] = (uint64_t)(uintptr_t)data;
        data_seed = 13;
        run_native(p, &init, &native, reset_data);
        static uint8_t native_data[DATA_SIZE];
        memcpy(native_data, data, DATA_SIZE);
        reset_data();
        int bad = m.trans_cache.count != 0;
        bad |= run_jit(&m, p, &init, &jit, NULL);
        bad |= m.trans_cache.count == 0;
        hv_flush_blocks(&m);
        reset_data();
        m.stats_interval = 1000000;
        m.stats.cache_replays = 0;
        m.stats.replay_key_hits = m.stats.replay_key_bad = 0;
        m.stats.replay_content_hits = m.stats.replay_content_miss = m.stats.replay_anchor0 = 0;
        if (!bad) bad = run_jit(&m, p, &init, &jit, NULL);
        bad |= m.stats.cache_replays == 0;
        /* The replay diagnostics agree with what happened: the same VA, PA and bytes answer through
           the direct key every time (no content lookup reached, none refused). */
        bad |= m.stats.replay_key_hits != m.stats.cache_replays || m.stats.replay_key_bad != 0;
        bad |= m.stats.replay_content_hits != 0 || m.stats.replay_content_miss != 0;
        m.stats_interval = 0;
        if (!bad) bad = compare_cpus("replay", &native, &jit);
        for (size_t off = 0; off < DATA_SIZE && !bad; off += 8)
            if (memcmp(native_data + off, data + off, 8) != 0) bad = 1;
        printf("%-11s %-18s: %s (%llu replayed)\n", "replay", "shared slow path", bad ? "FAIL" : "ok",
               (unsigned long long)m.stats.cache_replays);
        /* The same plan through the file: a plan's descriptor kinds and pool-patch link survive a dump
           and load into another machine, and place with a fresh retry offset there. */
        char path[512];
        const char *tmp = getenv("TMPDIR");
        if (!tmp || !*tmp) tmp = "/tmp";
        snprintf(path, sizeof path, "%s%stest-mem-replay.cache", tmp, tmp[strlen(tmp) - 1] == '/' ? "" : "/");
        remove(path);
        int bad_file = hv_trans_cache_dump(&m.trans_cache, path) != 0;
        static HvMachine m2;
        if (!bad_file && hv_machine_init(&m2, 4u << 20) != 0) bad_file = 1;
        if (!bad_file) {
            uint64_t code = (uint64_t)(uintptr_t)mem_programs_begin;
            hv_machine_add_ram(&m2, code, (uint64_t)(mem_programs_finish - mem_programs_begin), (void *)mem_programs_begin, 1);
            hv_machine_add_ram(&m2, (uint64_t)(uintptr_t)stack, STACK_SIZE, stack, 0);
            hv_machine_add_ram(&m2, (uint64_t)(uintptr_t)data, DATA_SIZE, data, 0);
            hv_trans_cache_free(&m2.trans_cache);
            if (hv_trans_cache_init(&m2.trans_cache, 64, 1u << 20) != 0) bad_file = 1;
            m2.trans_cache.fingerprint = m.trans_cache.fingerprint;
            if (!bad_file && hv_trans_cache_load(&m2.trans_cache, path) != 0) bad_file = 1;
            static HvCpu jit2;
            reset_data();
            m2.stats_interval = 1000000;
            m2.stats.cache_replays = 0;
            m2.stats.replay_key_hits = m2.stats.replay_key_bad = 0;
            m2.stats.replay_content_hits = m2.stats.replay_content_miss = m2.stats.replay_anchor0 = 0;
            if (!bad_file && run_jit(&m2, p, &init, &jit2, NULL) != 0) bad_file = 1;
            if (m2.stats.cache_replays == 0) bad_file = 1;
            /* The loaded file has no anchor and the plan was recorded under none, so every replay
               here is a direct key hit counted as an anchor0 plan. */
            bad_file |= m2.stats.replay_key_hits != m2.stats.cache_replays || m2.stats.replay_key_bad != 0;
            bad_file |= m2.stats.replay_content_hits != 0 || m2.stats.replay_content_miss != 0;
            bad_file |= m2.stats.replay_anchor0 != m2.stats.cache_replays;
            m2.stats_interval = 0;
            if (!bad_file && compare_cpus("replay-file", &native, &jit2) != 0) bad_file = 1;
            for (size_t off = 0; off < DATA_SIZE && !bad_file; off += 8)
                if (memcmp(native_data + off, data + off, 8) != 0) bad_file = 1;
            printf("%-11s %-18s: %s (%llu replayed)\n", "replay", "from file",
                   bad_file ? "FAIL" : "ok", (unsigned long long)m2.stats.cache_replays);
            failed += bad_file;
            hv_machine_free(&m2);
        } else {
            printf("%-11s %-18s: FAIL\n", "replay", "from file");
            failed++;
        }
        remove(path);
        failed += bad != 0;
        hv_trans_cache_free(&m.trans_cache);
    }
    printf("%zu programs x 4 modes + mmio, %d failures, %llu chained exits\n", count, failed,
           (unsigned long long)m.stats.chained);
    return failed != 0;
}

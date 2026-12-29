/* The translation pipeline's stages, on the same code (tests/test_aot.c).

   A guest block reaches execution through these stages, and a change to the translator, the
   placement or the persistent cache should be compared stage by stage:

     stage 0   decode + emit + place   the persistent cache has no plan: the whole translation
     stage 1   plan replay + place     the cache's plan fills the emitter's buffers; placement, its
                                       exits and its slots still run. A full flush keeps the plans
                                       (core/dispatch.c), so one flush and one more run measures
                                       this stage in this boot.
     stage 1'  plan replay + place     the same, from the file a previous boot wrote: a new machine
                                       that loads it runs what a warm boot pays per block, and the
                                       ratio to stage 0 is what a refused cache file cost the log.
     stage 2   pre-placed              nothing is placed: the dispatcher answers from the hash
                                       (the front cache and the branch caches sit in front of it).
     AOT       (HV_AOT)                the stage between 1' and 2: a page's other starts placed
                                       from the cache before the Mac asks for them.

   The bench programs (bench_programs.S) run through the whole pipeline, so stage 2 is the
   dispatcher's own cost, measured like test_bench times it. A real arm64 Mach-O named on the
   command line (as build/density takes one) gives the decode:place split over thousands of real
   blocks without running anything: stage 0 and stage 1' are driven by hand through the same
   emit+place and replay+place calls the dispatcher uses, and nothing is published, so stage 2 is
   not measured there.

   Usage: build/test_aot [mach-o ...]  (env knobs apply as in hengevm). */
#include "harness.h"

#include <fcntl.h>
#include <mach/mach_time.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <libkern/OSByteOrder.h>

#include "dispatch.h"
#include "translate.h"

DECLARE_PROGRAM(bench_calls);
DECLARE_PROGRAM(bench_mem);
DECLARE_PROGRAM(bench_dispatch);
DECLARE_PROGRAM(bench_loop);
extern const char bench_programs_begin[], bench_programs_finish[];

static int checks, failures;

#define CHECK(cond, ...) do { checks++; if (!(cond)) { printf("  FAIL "); printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static void at_el0(HvCpu *cpu) {
    cpu->el = 0;
    cpu->spsel = 0;
}

/* One stage = one run. Results are compared against the first stage's x0, so a stage that changed
   what the program computes fails loudly. */
typedef struct {
    double ms;
    uint64_t placed, replays, insns, words, entries;
    uint64_t x0;
} Stage;

static int run_stage(HvMachine *m, const TestProgram *p, Stage *s) {
    static HvCpu init, out;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 7, (uint64_t)(uintptr_t)m->ram[m->nram - 1].host + 32768);
    HvStats before, after;
    hv_stats_total(m, &before);
    double t0 = now_ms();
    if (run_jit(m, p, &init, &out, at_el0)) return 1;
    s->ms = now_ms() - t0;
    hv_stats_total(m, &after);
    s->placed = after.translations - before.translations;
    s->replays = after.cache_replays - before.cache_replays;
    s->insns = after.translated_insns - before.translated_insns;
    s->words = after.translated_words - before.translated_words;
    s->entries = after.blocks - before.blocks;
    s->x0 = out.x[0];
    return 0;
}

static int run_stage_min(HvMachine *m, const TestProgram *p, Stage *s, int tries) {
    Stage best, r;
    memset(&best, 0, sizeof best);
    for (int k = 0; k < tries; k++) {
        if (run_stage(m, p, &r)) return 1;
        if (!k || r.ms < best.ms) best = r;
    }
    *s = best;
    return 0;
}

static const TestProgram programs[] = {
    TEST_PROGRAM(bench_calls), TEST_PROGRAM(bench_mem), TEST_PROGRAM(bench_dispatch), TEST_PROGRAM(bench_loop),
};

static void add_regions(HvMachine *m, uint8_t *stack) {
    hv_machine_add_ram(m, (uint64_t)(uintptr_t)bench_programs_begin,
                       (size_t)(bench_programs_finish - bench_programs_begin), (void *)bench_programs_begin, 1);
    hv_machine_add_ram(m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
}

/* The stages of one bench program: 0, 1 (this boot, after a flush), 2 (hot), 1' (cross-boot), then
   the whole pipeline again with HV_AOT on, and that machine's hot stage. `cache` is the machine's
   cache file path; recording is on for every machine here (the app always sets a cache file). */
static void program_stages(const TestProgram *p, const char *cache) {
    unlink(cache); /* each program's stages start from a cold boot of its own: the programs share
                      pages, so the last one's precache plans would answer this one's stage 0 */
    static HvMachine a, b, c;
    static uint8_t *stack;
    Stage s0, s1, s2, s1x, a0, a2;
    memset(&a0, 0, sizeof a0);
    memset(&a2, 0, sizeof a2);
    uint64_t x0 = 0, aot_placed = 0;
    int mem_results = strcmp(p->name, "bench_mem") == 0; /* its x0 depends on the buffer's earlier contents */

    if (!stack) stack = aligned_alloc(16384, 65536);

    /* Stages 0, 1 and 2, one machine: the cache records (a dump path is set); the load at start
       finds no file the first time, which is an ordinary cold boot. */
    if (hv_machine_init(&a, 32 << 20) != 0) { failures++; return; }
    a.chain = 1;
    a.stats_interval = 1; /* the counters the stages are read from are only kept when it is on */
    add_regions(&a, stack);
    if (run_stage(&a, p, &s0)) { hv_machine_free(&a); failures++; return; }
    x0 = s0.x0;
    CHECK(s0.placed > 0, "%s: stage 0 placed nothing", p->name);
    CHECK(s0.replays == 0, "%s: stage 0 replayed %llu plans (a cold boot has none of its own)", p->name,
          (unsigned long long)s0.replays);
    hv_flush_blocks(&a); /* the plans stay: stage 1 answers from them */
    if (run_stage(&a, p, &s1)) { hv_machine_free(&a); failures++; return; }
    if (!mem_results) CHECK(s1.x0 == x0, "%s: stage 1 x0 %llx, stage 0 %llx", p->name,
                            (unsigned long long)s1.x0, (unsigned long long)x0);
    CHECK(s1.placed == s0.placed, "%s: stage 1 placed %llu, stage 0 placed %llu", p->name,
          (unsigned long long)s1.placed, (unsigned long long)s0.placed);
    CHECK(s1.replays == s1.placed, "%s: stage 1 placed %llu blocks but replayed %llu", p->name,
          (unsigned long long)s1.placed, (unsigned long long)s1.replays);
    if (run_stage_min(&a, p, &s2, 3)) { hv_machine_free(&a); failures++; return; }
    if (!mem_results) CHECK(s2.x0 == x0, "%s: stage 2 x0 %llx, stage 0 %llx", p->name,
                            (unsigned long long)s2.x0, (unsigned long long)x0);
    CHECK(s2.placed == 0 && s2.insns == 0, "%s: stage 2 (hot) still placed %llu blocks", p->name,
          (unsigned long long)s2.placed);
    hv_machine_free(&a); /* the cache file is written on the way down */

    /* Stage 1', a warm boot: a machine that loads the file. */
    if (hv_machine_init(&b, 32 << 20) != 0) { failures++; return; }
    b.chain = 1;
    b.stats_interval = 1;
    add_regions(&b, stack);
    CHECK(b.trans_cache.count > 0, "%s: the warm boot's machine loaded no plans", p->name);
    if (run_stage(&b, p, &s1x)) { hv_machine_free(&b); failures++; return; }
    if (!mem_results) CHECK(s1x.x0 == x0, "%s: stage 1' x0 %llx, stage 0 %llx", p->name,
                            (unsigned long long)s1x.x0, (unsigned long long)x0);
    CHECK(s1x.placed == s0.placed, "%s: stage 1' placed %llu, stage 0 placed %llu", p->name,
          (unsigned long long)s1x.placed, (unsigned long long)s0.placed);
    CHECK(s1x.replays == s1x.placed, "%s: stage 1' placed %llu blocks but replayed %llu", p->name,
          (unsigned long long)s1x.placed, (unsigned long long)s1x.replays);
    hv_machine_free(&b);

    /* The AOT pass: the same machine shape with HV_AOT on, then its hot stage. The knob is read at
       hv_machine_init, so it is set (and cleared again) around this machine. */
    setenv("HV_AOT", "1", 1);
    if (hv_machine_init(&c, 32 << 20) != 0) { failures++; goto done; }
    c.chain = 1;
    c.stats_interval = 1;
    add_regions(&c, stack);
    if (run_stage(&c, p, &a0)) { hv_machine_free(&c); failures++; goto done; }
    if (!mem_results) CHECK(a0.x0 == x0, "%s: AOT x0 %llx, stage 0 %llx", p->name,
                            (unsigned long long)a0.x0, (unsigned long long)x0);
    CHECK(a0.placed > s0.placed, "%s: HV_AOT placed no extra starts (%llu against stage 0's %llu)",
          p->name, (unsigned long long)a0.placed, (unsigned long long)s0.placed);
    aot_placed = c.stats.aot_placed;
    CHECK(aot_placed > 0, "%s: HV_AOT's pass placed nothing", p->name);
    if (run_stage_min(&c, p, &a2, 3)) { hv_machine_free(&c); failures++; goto done; }
    if (!mem_results) CHECK(a2.x0 == x0, "%s: AOT hot x0 %llx, stage 0 %llx", p->name,
                            (unsigned long long)a2.x0, (unsigned long long)x0);
    CHECK(a2.placed == 0, "%s: AOT hot still placed %llu blocks", p->name, (unsigned long long)a2.placed);
    hv_machine_free(&c);
done:
    unsetenv("HV_AOT");

    printf("%-15s stage 0 %8.3f ms (%llu blocks)   stage 1 %8.3f ms (%.2fx)   stage 1' %8.3f ms (%.2fx)   "
           "stage 2 %8.3f ms   AOT %8.3f ms (+%llu ahead, hot %8.3f ms)\n",
           p->name, s0.ms, (unsigned long long)s0.placed, s1.ms, s0.ms > 0 ? s1.ms / s0.ms : 0.0,
           s1x.ms, s0.ms > 0 ? s1x.ms / s0.ms : 0.0, s2.ms, a0.ms,
           (unsigned long long)aot_placed, a2.ms);
}

/* HV_ASYNC: the same AOT page pass, run by the worker thread. The bench program's page is handed
   over after its first block is placed; after a drain the worker must have queued and placed the
   page's other starts, with nothing left in its queue. */
static void async_stage(const char *cache) {
    unlink(cache);
    static HvMachine d;
    uint8_t *stack = aligned_alloc(16384, 65536);
    setenv("HV_AOT", "1", 1);
    setenv("HV_ASYNC", "1", 1);
    Stage s;
    memset(&s, 0, sizeof s);
    int ok = hv_machine_init(&d, 32 << 20) == 0;
    if (!ok) failures++;
    else {
        d.chain = 1;
        d.stats_interval = 1;
        add_regions(&d, stack);
        if (run_stage(&d, &programs[0], &s)) { failures++; ok = 0; }
        hv_page_async_drain(&d);
        CHECK(d.stats.aot_queued > 0, "HV_ASYNC queued no pages");
        CHECK(d.stats.aot_placed > 0, "the HV_ASYNC worker placed no starts");
        CHECK(d.async_n == 0 && d.async_busy == 0, "HV_ASYNC queue was not drained (%u queued)", d.async_n);
        uint64_t queued = d.stats.aot_queued, placed = d.stats.aot_placed;
        hv_machine_free(&d);
        printf("async pre-placement (HV_ASYNC): %s (queued %llu pages, placed %llu starts ahead)\n",
               ok ? "ok" : "FAIL", (unsigned long long)queued, (unsigned long long)placed);
    }
    unsetenv("HV_ASYNC");
    unsetenv("HV_AOT");
    free(stack);
    unlink(cache);
}

/* -- The corpus: real arm64 code, driven by hand through stage 0 and stage 1'. Every block of
   __TEXT,__text is emitted and placed, its slots discarded (nothing is published, as density does),
   then the machine is freed and a new one loads the file and replays and places the same blocks.
   The ratio of the two is the share of a warm block's first touch that is placement rather than
   decoding -- what persisting placed code (the AOT endgame) would remove. */
#define CORPUS_TEXT_CAP (4u << 20)
#define CORPUS_JIT_MB   256

static const uint8_t *arm64_slice(const uint8_t *p, size_t n) {
    uint32_t magic = *(const uint32_t *)p;
    if (magic == MH_MAGIC_64) return p;
    if (OSSwapBigToHostInt32(magic) == FAT_MAGIC) {
        const struct fat_header *fh = (const void *)p;
        const struct fat_arch *fa = (const void *)(fh + 1);
        for (uint32_t i = 0; i < OSSwapBigToHostInt32(fh->nfat_arch); i++)
            if ((cpu_type_t)OSSwapBigToHostInt32(fa[i].cputype) == CPU_TYPE_ARM64 && OSSwapBigToHostInt32(fa[i].offset) < n)
                return p + OSSwapBigToHostInt32(fa[i].offset);
    }
    return NULL;
}

static void corpus_stage(HvMachine *m, const uint32_t *code, uint64_t va, uint64_t n, int replay) {
    HvRam *ram = &m->ram[0];
    uint64_t insns = 0, blocks = 0, emits = 0, replays_ok = 0;
    HvStats before, after;
    hv_stats_total(m, &before);
    size_t used0 = m->jit.used;
    double t0 = now_ms();
    for (uint64_t i = 0; i < n && m->jit.used < (m->jit.capacity / 4) * 3;) {
        uint64_t pc = va + 4 * i;
        uint64_t page_end = (pc | ((1ull << HV_TLB_PAGE_BITS) - 1)) + 1;
        uint32_t avail = (uint32_t)((page_end - pc) / 4);
        if (avail > n - i) avail = (uint32_t)(n - i);
        HvBlock b = {.va = pc, .pa = pc, .flags = 0, .ram = ram,
                     .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST)};
        int failed = 0;
        if (replay) {
            int rp = hv_translate_replay(m, &b, code + i, avail);
            if (rp < 0) { i++; continue; }
            if (rp == 0) replays_ok++;
            else { emits++; failed = hv_translate_emit(m, &b, code + i, avail) != 0; }
        } else {
            failed = hv_translate_emit(m, &b, code + i, avail) != 0;
        }
        if (failed || !b.ninsns) { i++; continue; }
        if (hv_translate_place(m, &b) != 0) break; /* the code cache is full */
        hv_translate_discard_slots(m);
        blocks++;
        insns += b.ninsns;
        i += b.ninsns;
    }
    double ms = now_ms() - t0;
    if (!blocks) { printf("  FAIL corpus: no blocks %s\n", replay ? "replayed" : "emitted"); failures++; return; }
    printf("%-28s %8.3f ms  %6llu blocks  %8.1f ns/block  %5.2f words/insn\n",
           replay ? "stage 1' replay+place" : "stage 0 emit+place", ms, (unsigned long long)blocks,
           ms * 1e6 / blocks, (double)(m->jit.used - used0) / insns);
    if (replay) {
        hv_stats_total(m, &after);
        printf("                            of %llu blocks: %llu replayed, %llu emitted again (plan refused)\n",
               (unsigned long long)blocks, (unsigned long long)replays_ok, (unsigned long long)emits);
        printf("                            lookups: key hits %llu (bad %llu), content hits %llu (misses %llu), plan_bad %llu\n",
               (unsigned long long)(after.replay_key_hits - before.replay_key_hits),
               (unsigned long long)(after.replay_key_bad - before.replay_key_bad),
               (unsigned long long)(after.replay_content_hits - before.replay_content_hits),
               (unsigned long long)(after.replay_content_miss - before.replay_content_miss),
               (unsigned long long)(after.plan_bad - before.plan_bad));
    }
}

static void corpus(const char *path) {
    int fd = open(path, O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) { perror(path); failures++; return; }
    const uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (file == MAP_FAILED) { perror(path); failures++; return; }
    const uint8_t *mh = arm64_slice(file, (size_t)st.st_size);
    if (!mh) { fprintf(stderr, "%s: no arm64 slice\n", path); failures++; return; }
    const struct mach_header_64 *h = (const void *)mh;
    const uint8_t *lc = (const uint8_t *)(h + 1);
    const struct section_64 *text = NULL;
    for (uint32_t c = 0; c < h->ncmds && !text; c++, lc += ((const struct load_command *)lc)->cmdsize) {
        if (((const struct load_command *)lc)->cmd != LC_SEGMENT_64) continue;
        const struct segment_command_64 *sg = (const void *)lc;
        const struct section_64 *sec = (const void *)(sg + 1);
        for (uint32_t s = 0; s < sg->nsects; s++)
            if (!strcmp(sec[s].sectname, "__text") && !strcmp(sec[s].segname, "__TEXT")) { text = &sec[s]; break; }
    }
    if (!text || !text->size) { fprintf(stderr, "%s: no __TEXT,__text\n", path); failures++; return; }
    uint64_t n = text->size / 4;
    if (n > CORPUS_TEXT_CAP / 4) n = CORPUS_TEXT_CAP / 4;
    uint64_t va0 = text->addr & ~((1ull << HV_TLB_PAGE_BITS) - 1);
    size_t buf_size = ((size_t)(text->addr - va0) + (size_t)n * 4 + 16383) & ~(size_t)16383;
    uint8_t *buf = aligned_alloc(16384, buf_size);
    if (!buf) { failures++; return; }
    memset(buf, 0, buf_size);
    memcpy(buf + (text->addr - va0), mh + text->offset, (size_t)n * 4);

    static HvMachine a, b;
    if (hv_machine_init(&a, CORPUS_JIT_MB << 20) != 0) { failures++; return; }
    a.chain = 1;
    hv_machine_add_ram(&a, va0, buf_size, buf, 0);
    corpus_stage(&a, (const uint32_t *)(buf + (text->addr - va0)), text->addr, n, 0);
    uint64_t sum0 = 0;
    for (size_t z = 0; z < buf_size; z += 4096) sum0 = sum0 * 31 + buf[z];
    hv_machine_free(&a); /* writes the cache file */
    uint64_t sum1 = 0;
    for (size_t z = 0; z < buf_size; z += 4096) sum1 = sum1 * 31 + buf[z];
    if (sum0 != sum1)
        printf("  NOTE: the corpus code changed between stage 0 and stage 1' (%llx -> %llx)\n",
               (unsigned long long)sum0, (unsigned long long)sum1);

    if (hv_machine_init(&b, CORPUS_JIT_MB << 20) != 0) { failures++; return; }
    b.chain = 1;
    hv_machine_add_ram(&b, va0, buf_size, buf, 0);
    CHECK(b.trans_cache.count > 0, "%s: the corpus machine loaded no plans", path);
    corpus_stage(&b, (const uint32_t *)(buf + (text->addr - va0)), text->addr, n, 1);
    hv_machine_free(&b);
    free(buf);
    munmap((void *)file, (size_t)st.st_size);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    /* The build sandbox has no writable /tmp: the cache file lives in build/, which make owns. */
    char cache[] = "build/test-aot.cache";
    unlink(cache);
    setenv("HV_TRANS_CACHE", cache, 1);
    setenv("HV_TRANS_CACHE_SPILL_MB", "0", 1);
    setenv("HV_TRANS_CACHE_MB", "64", 1); /* a bench's cache: small, so the dump at free is quick */
    unsetenv("HV_UNIT");                  /* the AOT pass is what pre-places a page's starts here */

    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++)
        program_stages(&programs[i], cache);

    async_stage(cache);

    unlink(cache);
    for (int a = 1; a < argc; a++)
        corpus(argv[a]);
    unlink(cache);

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

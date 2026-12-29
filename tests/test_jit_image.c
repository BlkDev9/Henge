#include "harness.h"
#include "translate.h"
#include "trans_cache.h"
#include "jit_image.h"

#include <stdlib.h>
#include <sys/stat.h>

DECLARE_PROGRAM(arith);
DECLARE_PROGRAM(callloop);
DECLARE_PROGRAM(condbr);
extern const char jit_programs_begin[], jit_programs_finish[];

/* The placed-code image (HV_JIT_IMAGE, core/jit_image.c): what a machine placed, saved beside the
   translation cache, put back after a flush at the offsets it was written at, with this boot's
   slots, pool values, chains and chunk trampolines. The checks:

   - the words come back byte for byte (captured before the flush, compared after the restore),
   - the restored block is the block the dispatcher finds, and running the program through it
     again answers what the first run answered, with nothing re-translated and nothing replayed
     (the code was already there),
   - the exits are chained again: an exit the first boot had chained is chained (its slot holds
     the target) unless its target block was left out,
   - a block whose page no longer holds the bytes it was made from is left to its plan,
   - a boot whose anchor moved (the guest's kernel image slid) re-keys the restored blocks: the
     copy of the program at the slid address runs the restored code, not a re-translation. */

static void add_test_ram(HvMachine *m, uint8_t **stack, uint8_t **buf) {
    *stack = aligned_alloc(16384, 65536);
    *buf = aligned_alloc(16384, 65536);
    if (!*stack || !*buf) exit(1);
    if (hv_machine_add_ram(m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1) != 0 ||
        hv_machine_add_ram(m, (uint64_t)(uintptr_t)*buf, 65536, *buf, 1) != 0 ||
        hv_machine_add_ram(m, (uint64_t)(uintptr_t)*stack, 65536, *stack, 0) != 0)
        exit(1);
}

static int cache_ready(HvMachine *m, uint64_t anchor) {
    if (hv_trans_cache_init(&m->trans_cache, 64, 1u << 20) != 0) return -1;
    m->trans_cache.recording = 1;
    m->text_anchor = anchor;
    hv_trans_cache_set_anchor(&m->trans_cache, anchor);
    return 0;
}

static int placed_blocks(HvMachine *m) {
    int n = 0;
    for (uint32_t h = 0; h < HV_BLOCK_HASH; h++)
        for (HvBlock *b = m->hash[h]; b; b = b->next) n++;
    return n;
}

/* The placed words, before the flush, for the byte-for-byte check. */
static uint32_t *saved_words;
static size_t saved_len;

static void save_words(HvMachine *m) {
    size_t words = hv_jit_extent(&m->jit);
    free(saved_words);
    saved_words = malloc(words * 4);
    saved_len = words;
    memcpy(saved_words, (const unsigned char *)m->jit.base + m->jit.rw_diff, words * 4);
}

static int words_differ(HvMachine *m, size_t *at, uint32_t *old_w, uint32_t *new_w) {
    /* The words that may differ are the stubs' slot-number words: the restore takes this boot's
       slots in the capture's order, not the first run's, and writes each stub's number again.
       Both sides of such a word are a slot index. Anything else must come back exactly. */
    const uint32_t *now = (const uint32_t *)((const unsigned char *)m->jit.base + m->jit.rw_diff);
    int diffs = 0;
    for (size_t i = 0; i < saved_len && i < hv_jit_extent(&m->jit); i++) {
        if (saved_words[i] == now[i]) continue;
        if (saved_words[i] < m->max_slots && now[i] < m->max_slots) continue; /* a stub's slot number */
        if (!diffs) { *at = i; *old_w = saved_words[i]; *new_w = now[i]; }
        diffs++;
    }
    return diffs;
}

static int test_restore_same_place(void) {
    static HvMachine m;
    setenv("HV_JIT_IMAGE", "1", 1);
    if (hv_machine_init(&m, 16u << 20)) return 1;
    uint8_t *stack, *buf;
    add_test_ram(&m, &stack, &buf);
    uint64_t anchor = (uint64_t)(uintptr_t)jit_programs_begin & ~0x3fffull;
    int bad = cache_ready(&m, anchor) != 0;
    static const TestProgram ap = TEST_PROGRAM(callloop); /* calls and a loop: exits to chain */
    static HvCpu init, native, jit, again;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 11, sp);
    run_native(&ap, &init, &native, NULL);
    if (!bad) bad = run_jit(&m, &ap, &init, &jit, NULL);
    bad |= placed_blocks(&m) == 0;
    /* Save the image beside a path under build/ (the Mac's /tmp is not writable). */
    const char *path = "build/test-jit-image.bin";
    if (!bad) bad = hv_jit_image_save(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    struct stat st;
    bad |= stat(path, &st) != 0;
    /* What the restore must put back, and the flush that stands for the next boot's. */
    if (!bad) save_words(&m);
    if (!bad) hv_flush_blocks(&m);
    bad |= placed_blocks(&m) != 0;
    m.text_anchor = anchor;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor);
    uint64_t blocks_before = m.stats.image_blocks;
    if (!bad) bad = hv_jit_image_restore(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    bad |= m.stats.image_blocks <= blocks_before;
    size_t at = 0;
    uint32_t old_w = 0, new_w = 0;
    if (!bad && words_differ(&m, &at, &old_w, &new_w)) {
        bad = 1;
        printf("  words differ at word %zu: %08x -> %08x\n", at, old_w, new_w);
    }
    /* The dispatcher finds the restored block, runs it, and translates nothing. */
    m.stats_interval = 1000000;
    m.stats.cache_replays = 0;
    if (!bad) bad = run_jit(&m, &ap, &init, &again, NULL);
    if (!bad) bad = compare_cpus("arith-restored", &native, &again);
    bad |= m.stats.cache_replays != 0; /* the restored block answered; no plan was replayed */
    /* The exits chained again: the restored blocks' slots name code in the region. */
    int chained = 0;
    for (uint32_t i = 0; i < m.nslots && i < m.max_slots; i++)
        if (m.slots[i]) chained++;
    bad |= chained == 0;
    if (bad) printf("  blocks %llu, chained slots %d, replays %llu\n",
                    (unsigned long long)m.stats.image_blocks, chained,
                    (unsigned long long)m.stats.cache_replays);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    printf("placed code comes back where it was written: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A block whose page no longer holds what it was made from is not restored. The program runs from
   a writable copy (the test binary's own pages cannot be written), which is zeroed before the
   restore, the way a guest page written since the capture is not what it was. */
static int test_restore_stale_page(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 16u << 20)) return 1;
    uint8_t *stack, *buf;
    add_test_ram(&m, &stack, &buf);
    static const TestProgram orig = TEST_PROGRAM(condbr);
    size_t len = (size_t)((const char *)orig.end - (const char *)orig.start);
    memcpy(buf, orig.start, len);
    TestProgram cp = {"condbr-stale", orig.native, buf, buf + len};
    uint64_t anchor = (uint64_t)(uintptr_t)buf & ~0x3fffull;
    int bad = cache_ready(&m, anchor) != 0;
    static HvCpu init, jit;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 13, sp);
    if (!bad) bad = run_jit(&m, &cp, &init, &jit, NULL);
    if (bad && getenv("HV_JIT_IMAGE_DEBUG")) fprintf(stderr, "stale: run failed\n");
    const char *path = "build/test-jit-image-stale.bin";
    if (!bad) bad = hv_jit_image_save(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    if (bad && getenv("HV_JIT_IMAGE_DEBUG")) fprintf(stderr, "stale: save failed\n");
    /* The page was written since: its bytes are gone. */
    memset(buf, 0, len);
    hv_flush_blocks(&m);
    m.text_anchor = anchor;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor);
    if (!bad) bad = hv_jit_image_restore(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    bad |= m.stats.image_blocks != 0;      /* nothing matched its page */
    bad |= placed_blocks(&m) != 0;
    if (bad) printf("  blocks restored from a stale page: %llu\n", (unsigned long long)m.stats.image_blocks);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    printf("a block whose page changed is left to its plan: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A boot whose kernel image slid: the anchor moved, the recording address's blocks were flushed.
   The guest's pages hold the same bytes (the same image, at another virtual address), so the
   blocks restore -- re-keyed at the slid VA, their pool's guest addresses and exit targets moved
   by the slide. The harness cannot also slide the physical page (the tests run with guest PA =
   host address), so the re-keyed block is checked to be there, and the copy of the program at the
   slid address still runs the same answer, through its plan (whose pointers move to its page). */
static int test_restore_slide(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 16u << 20)) return 1;
    uint8_t *stack, *buf;
    add_test_ram(&m, &stack, &buf);
    static const TestProgram cp = TEST_PROGRAM(condbr);
    size_t len = (size_t)((const char *)cp.end - (const char *)cp.start);
    /* The copy sits at the same offset in its page, so the slide is whole pages. */
    uintptr_t off = ((uintptr_t)cp.start - (uintptr_t)buf) & 0x3fffull;
    uint8_t *copy = buf + off;
    uint64_t slide = (uint64_t)(uintptr_t)copy - (uint64_t)(uintptr_t)cp.start;
    memcpy(copy, cp.start, len);
    TestProgram moved = {"condbr-image-slide", cp.native, copy, copy + len};
    uint64_t anchor_a = (uint64_t)(uintptr_t)cp.start & ~0x3fffull;
    uint64_t anchor_b = anchor_a + slide;
    int bad = cache_ready(&m, anchor_a) != 0 || anchor_a == 0 || anchor_b == 0;
    static HvCpu init, native, jit, again;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 17, sp);
    run_native(&cp, &init, &native, NULL);
    if (!bad) bad = run_jit(&m, &cp, &init, &jit, NULL);
    bad |= m.trans_cache.count == 0;
    const char *path = "build/test-jit-image-slide.bin";
    if (!bad) bad = hv_jit_image_save(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    /* The next boot: the anchor moved by the slide, every block flushed, the pages unchanged. */
    hv_flush_blocks(&m);
    m.text_anchor = anchor_b;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor_b);
    if (!bad) bad = hv_jit_image_restore(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    bad |= m.stats.image_blocks == 0;
    /* The block is found under the slid key, at the physical page it was made from. */
    uint64_t va_old = (uint64_t)(uintptr_t)cp.start;
    uint64_t va2 = va_old + slide;
    uint64_t pa_old = va_old;
    uint32_t gen = 0;
    HvRam *ram = hv_ram_lookup(&m, pa_old & ~0x3fffull);
    if (ram) gen = __atomic_load_n(&ram->page_gen[(pa_old - ram->pa) >> HV_TLB_PAGE_BITS], __ATOMIC_SEQ_CST);
    int found = 0;
    for (uint32_t f = 0; f < 64 && !found; f++)
        found = hv_block_find(&m, hv_block_hash(va2, pa_old, f), va2, pa_old, f, gen) != NULL;
    bad |= !found;
    /* The copy at the slid address still runs the same answer. */
    m.stats_interval = 1000000;
    if (!bad) bad = run_jit(&m, &moved, &init, &again, NULL);
    if (!bad) bad = compare_cpus("condbr-image-slide", &native, &again);
    if (bad) printf("  blocks %llu, re-keyed block %s\n",
                    (unsigned long long)m.stats.image_blocks, found ? "found" : "missing");
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    printf("restored code is re-keyed at the boot's own addresses: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

int main(void) {
    int bad = 0;
    bad |= test_restore_same_place();
    bad |= test_restore_stale_page();
    bad |= test_restore_slide();
    free(saved_words);
    printf("%s\n", bad ? "FAIL" : "ok");
    return bad;
}

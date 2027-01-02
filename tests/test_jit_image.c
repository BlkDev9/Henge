#include "harness.h"
#include "translate.h"
#include "trans_cache.h"
#include "jit_image.h"
#include "anchor.h"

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
    if (!bad) bad = hv_jit_image_restore(&m, &jit, path, hv_machine_cache_fingerprint(&m)) != 0;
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
    if (!bad) bad = hv_jit_image_restore(&m, &jit, path, hv_machine_cache_fingerprint(&m)) != 0;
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
    if (!bad) bad = hv_jit_image_restore(&m, &jit, path, hv_machine_cache_fingerprint(&m)) != 0;
    bad |= m.stats.image_blocks == 0;
    /* The block is found under the slid key, at the physical address this boot walks the slid va
       to (MMU-off identity here: the slid va's own page, not the last boot's). */
    uint64_t va_old = (uint64_t)(uintptr_t)cp.start;
    uint64_t va2 = va_old + slide;
    uint64_t pa_now = va2;
    uint32_t gen = 0;
    HvRam *ram = hv_ram_lookup(&m, pa_now & ~0x3fffull);
    if (ram) gen = __atomic_load_n(&ram->page_gen[(pa_now - ram->pa) >> HV_TLB_PAGE_BITS], __ATOMIC_SEQ_CST);
    int found = 0;
    for (uint32_t f = 0; f < 64 && !found; f++)
        found = hv_block_find(&m, hv_block_hash(va2, pa_now, f), va2, pa_now, f, gen) != NULL;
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

/* The pinned tier (HV_PIN_MB): the kernel's high-VA EL1 text goes there, past the ring words, and
   the ring has not wrapped in a short session -- the capture's order check read "off >= ring.used"
   for it (the pin tier is always past the ring cursor) and left every one of its blocks out, which
   is what the 2026-12-31 field log's save did ("142110 placed after the snapshot", 258 blocks
   written): the kernel and shared cache never reached the file. The restore's own window check
   refused such a record the same way. The program runs as EL1 at a high VA (what pins), and the
   whole image still saves and comes back. */
static int run_jit_va(HvMachine *m, const TestProgram *p, const HvCpu *init, HvCpu *out, uint64_t va) {
    HvCpu *cpu = out;
    hv_cpu_reset(cpu, m);
    memcpy(cpu->x, init->x, sizeof cpu->x);
    memcpy(cpu->v, init->v, sizeof cpu->v);
    cpu->sp = init->sp;
    cpu->nzcv = init->nzcv;
    cpu->fpcr = init->fpcr;
    cpu->fpsr = init->fpsr;
    cpu->cpacr_el1 = 3u << 20; /* FP enabled */
    cpu->pc = va;
    m->stop_pc = va + ((const char *)p->end - (const char *)p->start);
    int r = hv_run(cpu);
    if (r != HV_EXIT_HALT) {
        printf("  %s: dispatcher returned %d at pc %llx (insn %08x)\n", p->name, r,
               (unsigned long long)cpu->pc, cpu->exit_insn);
        return 1;
    }
    return 0;
}

static int test_pinned_tier(void) {
    static HvMachine m;
    setenv("HV_JIT_IMAGE", "1", 1);
    setenv("HV_PIN_MB", "1", 1);
    if (hv_machine_init(&m, 16u << 20)) return 1;
    unsetenv("HV_PIN_MB");
    uint8_t *stack, *buf;
    add_test_ram(&m, &stack, &buf);
    /* The kernel image's copy, at a high VA: its blocks are EL1 high-VA code, which pins. */
    const uint64_t PIN_VA = 0xfffffe0010000000ull;
    uint8_t *pinhost = aligned_alloc(16384, 16384);
    if (!pinhost) exit(1);
    memset(pinhost, 0, 16384);
    if (hv_machine_add_ram(&m, PIN_VA, 16384, pinhost, 1) != 0) exit(1);
    uint64_t anchor = (uint64_t)(uintptr_t)jit_programs_begin & ~0x3fffull;
    int bad = m.jit.pin_words == 0;      /* the pin tier must exist for this test to mean anything */
    bad |= cache_ready(&m, anchor) != 0;
    static const TestProgram ap = TEST_PROGRAM(callloop);
    size_t len = (size_t)((const char *)ap.end - (const char *)ap.start);
    memcpy(pinhost, ap.start, len);
    TestProgram kp = {"callloop-pinned", ap.native, pinhost, pinhost + len};
static HvCpu init, native, jit, again, expect;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 19, sp);
    run_native(&ap, &init, &native, NULL);
    /* The copy runs one slide above the native original: a PC-derived register (x30 after its
       call) differs by exactly the slide. (HvCpu is tens of MB: no copy on the stack.) */
    memcpy(&expect, &native, sizeof expect);
    expect.x[30] += (uint64_t)PIN_VA - (uint64_t)(uintptr_t)ap.start;
    if (!bad) bad = run_jit_va(&m, &kp, &init, &jit, PIN_VA);
    if (!bad) bad = compare_cpus("callloop-pinned", &expect, &jit);
    bad |= placed_blocks(&m) == 0;
    bad |= m.jit.pin_used == 0;          /* the blocks did land in the pinned tier */
    const char *path = "build/test-jit-image-pinned.bin";
    if (!bad) bad = hv_jit_image_save(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    if (!bad) save_words(&m);
    if (!bad) hv_flush_blocks(&m);
    bad |= placed_blocks(&m) != 0;
    m.text_anchor = anchor;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor);
    uint64_t blocks_before = m.stats.image_blocks;
    if (!bad) bad = hv_jit_image_restore(&m, &jit, path, hv_machine_cache_fingerprint(&m)) != 0;
    bad |= m.stats.image_blocks <= blocks_before;
    size_t at = 0;
    uint32_t old_w = 0, new_w = 0;
    if (!bad && words_differ(&m, &at, &old_w, &new_w)) {
        bad = 1;
        printf("  words differ at word %zu: %08x -> %08x\n", at, old_w, new_w);
    }
    m.stats_interval = 1000000;
    m.stats.cache_replays = 0;
    if (!bad) bad = run_jit_va(&m, &kp, &init, &again, PIN_VA);
    if (!bad) bad = compare_cpus("callloop-pinned", &expect, &again);
    bad |= m.stats.cache_replays != 0;
    if (bad) {
        int seg = -1;
        for (uint32_t h = 0; h < HV_BLOCK_HASH && seg < 0; h++)
            for (HvBlock *b = m.hash[h]; b && seg < 0; b = b->next)
                seg = (int)hv_jit_seg_of(&m, b->code);
        printf("  pinned blocks %llu, pin_used %zu (pin_words %zu, first seg %d)\n",
               (unsigned long long)m.stats.image_blocks, m.jit.pin_used, m.jit.pin_words, seg);
    }
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    free(pinhost);
    printf("the pinned tier's blocks come back too: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* An image from a smaller region comes back in a bigger one: the region's geometry (its segments
   size with the budget) is taken from the image, and the pinned tier's records move as a whole to
   this boot's tier -- every word of a record by the same amount, so its PC-relative branches keep
   their reach. What the 2026-01-01 log lost: a boot whose budget grew from 768 to 1024 MB refused
   its own image whole ("another region's geometry"), and every block replayed. */
static int test_image_grow(void) {
    static HvMachine a, b;
    static HvCpu init, native, jit, again, expect;
    setenv("HV_JIT_IMAGE", "1", 1);
    setenv("HV_PIN_MB", "1", 1);
    if (hv_machine_init(&a, 8u << 20)) return 1;
    uint8_t *astack, *abuf, *apin;
    add_test_ram(&a, &astack, &abuf);
    const uint64_t PIN_VA = 0xfffffe0010000000ull;
    apin = aligned_alloc(16384, 16384);
    if (!apin) exit(1);
    memset(apin, 0, 16384);
    if (hv_machine_add_ram(&a, PIN_VA, 16384, apin, 1) != 0) exit(1);
    uint64_t anchor = (uint64_t)(uintptr_t)jit_programs_begin & ~0x3fffull;
    int bad = a.jit.pin_words == 0;
    bad |= cache_ready(&a, anchor) != 0;
    static const TestProgram ap = TEST_PROGRAM(callloop);
    size_t len = (size_t)((const char *)ap.end - (const char *)ap.start);
    memcpy(apin, ap.start, len);
    TestProgram kp = {"callloop-grow", ap.native, apin, apin + len};
    uint64_t sp = (uint64_t)(uintptr_t)astack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 23, sp);
    run_native(&ap, &init, &native, NULL);
    memcpy(&expect, &native, sizeof expect);
    expect.x[30] += PIN_VA - (uint64_t)(uintptr_t)ap.start;
    if (!bad) bad = run_jit_va(&a, &kp, &init, &jit, PIN_VA);
    if (!bad) bad = compare_cpus("callloop-grow", &expect, &jit);
    bad |= a.jit.pin_used == 0;
    uint64_t fp = hv_machine_cache_fingerprint(&a);
    uint64_t a_cfp = a.trans_cache.fingerprint; /* what the dumped file carries */
    uint64_t a_stop_pc = a.stop_pc;
    size_t a_seg = a.jit.seg_words;
    uint32_t a_nseg = a.jit.nseg;
    const char *cachepath = "build/test-jit-image-grow.cache";
    const char *imgpath = "build/test-jit-image-grow.bin";
    remove(cachepath);
    remove(imgpath);
    if (!bad) bad = hv_trans_cache_dump(&a.trans_cache, cachepath) != 0;
    if (!bad) bad = hv_jit_image_save(&a, imgpath, fp) != 0;
    hv_trans_cache_free(&a.trans_cache);
    hv_machine_free(&a);
    /* The next boot: a bigger region, the same pinned tier. Its own segments size differently. */
    if (hv_machine_init(&b, 16u << 20)) return 1;
    unsetenv("HV_PIN_MB");
    uint8_t *bstack, *bbuf, *bpin;
    add_test_ram(&b, &bstack, &bbuf);
    bpin = aligned_alloc(16384, 16384);
    if (!bpin) exit(1);
    memset(bpin, 0, 16384);
    if (hv_machine_add_ram(&b, PIN_VA, 16384, bpin, 1) != 0) exit(1);
    memcpy(bpin, ap.start, len);
    /* The run left its stop in A's shape (the fingerprint's "stopping" bit); B carries it too,
       so the two boots' fingerprints agree before B has run anything. */
    b.stop_pc = a_stop_pc;
    bad |= b.jit.seg_words == a_seg;     /* the test means something only when the tilings differ */
    if (!bad) bad = hv_trans_cache_init(&b.trans_cache, 64, 1u << 20) != 0;
    if (!bad) {
        b.trans_cache.fingerprint = a_cfp; /* the file is answered by what wrote it */
        bad = hv_trans_cache_load(&b.trans_cache, cachepath) != 0;
    }
    b.text_anchor = anchor;
    hv_trans_cache_set_anchor(&b.trans_cache, anchor);
    if (!bad) bad = hv_machine_cache_fingerprint(&b) != fp;
    if (!bad) bad = hv_jit_image_restore(&b, &jit, imgpath, fp) != 0;
    bad |= b.stats.image_blocks == 0;
    /* The pinned tier's records moved to this boot's tier, and the image's tiling is this boot's. */
    size_t shifted = 0;
    for (uint32_t h = 0; h < HV_BLOCK_HASH; h++)
        for (HvBlock *bl = b.hash[h]; bl; bl = bl->next)
            shifted += (size_t)(bl->code - b.jit.base) >= hv_jit_ring_words(&b.jit);
    bad |= shifted == 0;
    bad |= b.jit.seg_words != a_seg || b.jit.nseg != a_nseg;
    b.stats.cache_replays = 0;
    if (!bad) bad = run_jit_va(&b, &kp, &init, &again, PIN_VA);
    if (!bad) bad = compare_cpus("callloop-grow", &expect, &again);
    bad |= b.stats.cache_replays != 0;
    if (bad)
        printf("  blocks %llu, in this boot's pin tier %zu, seg %zu (was %zu), nseg %u\n",
               (unsigned long long)b.stats.image_blocks, shifted, b.jit.seg_words, a_seg, b.jit.nseg);
    hv_trans_cache_free(&b.trans_cache);
    hv_machine_free(&b);
    free(astack); free(abuf); free(apin);
    free(bstack); free(bbuf); free(bpin);
    printf("an image from a smaller region comes back in a bigger one: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The user blocks' second pass: at the text anchor's flush no user mapping is anchored yet, so
    their records are refused and they replay; once the dyld shared cache's anchor is published
    (core/anchor.c asks for it), the next stop-the-world flush runs the image again and the
    records whose mapping sits at the address it was recorded under go back too. The registry is
    set by hand here (the descent needs page tables the harness does not have): present while the
    image is recorded, gone at the first restore, back for the second. */
static void at_el0(HvCpu *cpu) {
    cpu->el = 0;
    cpu->spsel = 0;
}

static int test_user_second_pass(void) {
    static HvMachine m;
    static HvCpu init, native, jit, again;
    setenv("HV_JIT_IMAGE", "1", 1);
    unsetenv("HV_PIN_MB");
    if (hv_machine_init(&m, 16u << 20)) return 1;
    uint8_t *stack, *buf;
    add_test_ram(&m, &stack, &buf);
    static const TestProgram orig = TEST_PROGRAM(condbr);
    size_t len = (size_t)((const char *)orig.end - (const char *)orig.start);
    memcpy(buf, orig.start, len);
    TestProgram up = {"condbr-user", orig.native, buf, buf + len};
    /* The mapping's anchor, in the registry by hand: its base and span are what both the plan's
       recording and the restore's check read. */
    uint64_t base = (uint64_t)(uintptr_t)buf & ~0x3fffull;
    uint64_t span = 65536;
    m.map_anchors[0].base = base;
    m.map_anchors[0].span = span;
    m.map_anchors[0].pinned = 0;
    __atomic_store_n(&m.nmap_anchors, 1, __ATOMIC_RELEASE);
    /* The text anchor sits far from the user mapping, as a kernel's does from the shared cache:
       a user va near it would take the kernel rule's anchor (hv_trans_cache_entry_anchor's
       window) and the registry would never be asked. */
    uint64_t anchor = 0xfffffe0000000000ull;
    int bad = cache_ready(&m, anchor) != 0;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 29, sp);
    run_native(&up, &init, &native, NULL);
    if (!bad) bad = run_jit(&m, &up, &init, &jit, at_el0);
    if (!bad) bad = compare_cpus("condbr-user", &native, &jit);
    bad |= placed_blocks(&m) == 0;
    /* The image where due_stw looks for it: beside the machine's own cache path. */
    m.trans_cache_path = strdup("build/test-jit-image-user");
    if (!m.trans_cache_path) exit(1);
    const char *path = "build/test-jit-image-user.jit";
    remove(path);
    if (!bad) bad = hv_jit_image_save(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    if (!bad) hv_flush_blocks(&m);
    /* The first restore: the registry is empty (as it is at the text anchor's flush), so every
        user record is refused and nothing is written. */
    __atomic_store_n(&m.nmap_anchors, 0, __ATOMIC_RELEASE);
    m.anchor_epoch++;                    /* the thread's cached extents are gone with it */
    m.text_anchor = anchor;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor);
    if (!bad) {
        m.image_asked = 1;
        hv_jit_image_due_stw(&m, &jit); /* the restore runs; its answer is read off the stats */
    }
    bad |= m.image_done != 1;
    bad |= m.stats.image_blocks != 0;
    bad |= placed_blocks(&m) != 0;
    /* The anchor is published (as the shared cache's is): the ask goes out once, and the next
        stop-the-world flush runs the image again. */
    m.map_anchors[0].base = base;
    m.map_anchors[0].span = span;
    m.map_anchors[0].pinned = 0;
    __atomic_store_n(&m.nmap_anchors, 1, __ATOMIC_RELEASE);
    m.anchor_epoch++;
    hv_jit_image_user_anchor(&m);
    bad |= m.image_pass2 != 1 || m.image_asked != 1 || m.flush_pending != 1;
    hv_jit_image_due_stw(&m, &jit);
    m.flush_pending = 0;                 /* stop_the_world would have consumed the ask's flush */
    bad |= m.stats.image_blocks == 0;
    bad |= placed_blocks(&m) == 0;
    m.stats_interval = 1000000;
    m.stats.cache_replays = 0;
    if (!bad) bad = run_jit(&m, &up, &init, &again, at_el0);
    if (!bad) bad = compare_cpus("condbr-user", &native, &again);
    bad |= m.stats.cache_replays != 0;
    /* One pass a boot: a second publish asks for nothing. */
    hv_jit_image_user_anchor(&m);
    bad |= m.image_asked != 0;
    if (bad)
        printf("  pass1 blocks %llu done %d pass2 asked %d pass2 %d, blocks after %llu, replays %llu\n",
               (unsigned long long)m.stats.image_blocks, m.image_done, m.image_pass2,
               m.image_asked, (unsigned long long)placed_blocks(&m),
               (unsigned long long)m.stats.cache_replays);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    printf("the user blocks' second pass restores them once their anchor is published: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* An app block whose mapping is not there when the image restores: at the text anchor's flush
   (and the shared cache's) a user record with no mapping stays pending; when the app's page is
   later looked up at a new VA and a new physical page, the record matches its bytes and offset
   in the page, slides its pool/targets, and its native words run without a plan replay. */
static int test_user_lazy_restore(void) {
    static HvMachine m;
    static HvCpu init, expected, jit, again;
    setenv("HV_JIT_IMAGE", "1", 1);
    unsetenv("HV_PIN_MB");
    if (hv_machine_init(&m, 16u << 20)) return 1;
    uint8_t *stack, *buf;
    add_test_ram(&m, &stack, &buf);
    static const TestProgram orig = TEST_PROGRAM(condbr);
    size_t len = (size_t)((const char *)orig.end - (const char *)orig.start);
    memcpy(buf, orig.start, len);
    TestProgram up = {"condbr-app", orig.native, buf, buf + len};
    uint64_t base = (uint64_t)(uintptr_t)buf & ~0x3fffull;
    uint64_t span = 65536;
    m.map_anchors[0].base = base;
    m.map_anchors[0].span = span;
    m.map_anchors[0].pinned = 0;
    __atomic_store_n(&m.nmap_anchors, 1, __ATOMIC_RELEASE);
    uint64_t anchor = 0xfffffe0000000000ull;
    int bad = cache_ready(&m, anchor) != 0;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 31, sp);
    run_native(&up, &init, &expected, NULL);
    if (!bad) bad = run_jit(&m, &up, &init, &jit, at_el0);
    if (!bad) bad = compare_cpus("condbr-app", &expected, &jit);
    bad |= placed_blocks(&m) == 0;
    const char *path = "build/test-jit-image-app.jit";
    m.trans_cache_path = strdup("build/test-jit-image-app");
    if (!m.trans_cache_path) exit(1);
    remove(path);
    if (!bad) bad = hv_jit_image_save(&m, path, hv_machine_cache_fingerprint(&m)) != 0;
    if (!bad) hv_flush_blocks(&m);
    /* No mapping yet: every user record stays pending in the image kept for its app. */
    __atomic_store_n(&m.nmap_anchors, 0, __ATOMIC_RELEASE);
    m.anchor_epoch++;
    m.text_anchor = anchor;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor);
    uint64_t before = m.stats.image_blocks;
    m.image_asked = 1;
    if (!bad) hv_jit_image_due_stw(&m, &jit);
    bad |= m.stats.image_blocks != before || placed_blocks(&m) != 0;
    bad |= m.image_user == NULL;
    /* The app maps later: same bytes at a new VA and a new physical page. */
    uint8_t *nbuf = aligned_alloc(16384, 65536);
    if (!nbuf) exit(1);
    memset(nbuf, 0, 65536);
    memcpy(nbuf, orig.start, len);
    uint64_t nbase = (uint64_t)(uintptr_t)nbuf;
    bad |= nbase == base;
    if (hv_machine_add_ram(&m, nbase, 65536, nbuf, 1) != 0) exit(1);
    m.map_anchors[0].base = nbase & ~0x3fffull;
    m.map_anchors[0].span = span;
    m.map_anchors[0].pinned = 0;
    __atomic_store_n(&m.nmap_anchors, 1, __ATOMIC_RELEASE);
    m.anchor_epoch++;
    TestProgram moved = {"condbr-app-moved", orig.native, nbuf, nbuf + len};
    run_native(&moved, &init, &expected, NULL);
    m.stats_interval = 1000000;
    m.stats.cache_replays = 0;
    uint64_t ibefore = m.stats.image_blocks;
    if (!bad) bad = run_jit(&m, &moved, &init, &again, at_el0);
    if (!bad) bad = compare_cpus("condbr-app-moved", &expected, &again);
    bad |= m.stats.image_blocks <= ibefore;
    bad |= m.stats.cache_replays != 0; /* the retained image answered, not the plan */
    /* The block has no plan under this page's new physical address; the save finds its plan by
       content (core/trans_cache.c) and captures it again, so the next boot keeps the native code. */
    if (!bad) bad = hv_jit_image_save(&m, "build/test-jit-image-app2.bin", hv_machine_cache_fingerprint(&m)) != 0;
    if (bad)
        printf("  lazy app: blocks %llu, pending %d, replays %llu\n",
               (unsigned long long)(m.stats.image_blocks - ibefore), m.image_user != NULL,
               (unsigned long long)m.stats.cache_replays);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    free(nbuf);
    printf("an app's blocks come back from the retained image at its new mapping: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0); /* a crash's last line still shows */
    int bad = 0;
    bad |= test_restore_same_place();
    bad |= test_restore_stale_page();
    bad |= test_restore_slide();
    bad |= test_pinned_tier();
    bad |= test_image_grow();
    bad |= test_user_second_pass();
    bad |= test_user_lazy_restore();
    free(saved_words);
    printf("%s\n", bad ? "FAIL" : "ok");
    return bad;
}

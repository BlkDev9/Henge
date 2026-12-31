#include "harness.h"
#include "translate.h"

#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

DECLARE_PROGRAM(arith);
DECLARE_PROGRAM(loop);
DECLARE_PROGRAM(condbr);
DECLARE_PROGRAM(csel_ops);
DECLARE_PROGRAM(bl_sub);
DECLARE_PROGRAM(callloop);
DECLARE_PROGRAM(simd_fp);
DECLARE_PROGRAM(stolen);
DECLARE_PROGRAM(pcrel);
DECLARE_PROGRAM(long_block);
DECLARE_PROGRAM(pstate_bits);
DECLARE_PROGRAM(pac);
DECLARE_PROGRAM(hop);
DECLARE_PROGRAM(xpage);
DECLARE_PROGRAM(hoistkick);
DECLARE_PROGRAM(barrier);
extern const char jit_programs_begin[], jit_programs_finish[];

/* run_jit's setup: x0 names the CPU the run will use, for the store the
   hoistkick program makes into exit_req. */
static void hv_self_name(HvCpu *cpu) { cpu->x[0] = (uint64_t)(uintptr_t)cpu; }

static const TestProgram programs[] = {
    TEST_PROGRAM(arith),   TEST_PROGRAM(loop),   TEST_PROGRAM(condbr),
    TEST_PROGRAM(csel_ops), TEST_PROGRAM(bl_sub), TEST_PROGRAM(simd_fp),
    TEST_PROGRAM(stolen),  TEST_PROGRAM(pcrel),  TEST_PROGRAM(long_block), TEST_PROGRAM(pstate_bits),
    TEST_PROGRAM(hop), TEST_PROGRAM(xpage), TEST_PROGRAM(barrier),
};

/* The hot branch and its exit can straddle B's 128 MiB limit. Each word
   needs restoring independently, including a conditional close to the victim. */
static int test_eviction_branch_range(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 160u << 20)) return 1;
    m.evict_slice_us = 0; /* one visit: the timer below must not split the test */
    hv_jit_ring(&m.jit, 2);
    const int range = 1 << 25, split = m.jit.seg_words;
    const struct {
        int target, site, hot;
        uint32_t hot_op;
        int direct_site, direct_hot;
    } cases[] = {
        {32, range + 32, range + 33, 0x14000000, 1, 0},
        {64, range + 65, range + 64, 0x14000000, 0, 1},
        {96, range + 110, range + 109, 0x54000000, 0, 0},
        {split - 16, split + 8, split + 7, 0x54000000, 1, 1}
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        uint32_t *base = m.jit.base, *site = base + cases[i].site, *hot = base + cases[i].hot;
        m.slots[i] = hv_slot_enc(&m, base + cases[i].target);
        m.slot_site[i] = hv_slot_enc(&m, site);
        m.slot_stub[i] = hv_slot_enc(&m, site + 4);
        m.slot_cond[i] = hv_slot_enc(&m, hot);
        hv_slot_target_insert(&m, 0, hv_jit_seg_of(&m, site), i, cases[i].direct_site || cases[i].direct_hot);
        uint32_t branch = 0x14000004, hot_branch = cases[i].hot_op;
        if (cases[i].direct_site) bad |= !hv_branch_retarget(&branch, cases[i].target - cases[i].site);
        int to = cases[i].direct_hot ? cases[i].target : cases[i].site;
        bad |= !hv_branch_retarget(&hot_branch, to - cases[i].hot);
        hv_jit_write(&m.jit, site, &branch, 4);
        hv_jit_write(&m.jit, hot, &hot_branch, 4);
    }
    hv_jit_finish_words(&m.jit, NULL, 0); /* return MAP_JIT to executable before the eviction reads the branches */
    m.nslots = 4;
    hv_evict_blocks(&m);
    for (unsigned i = 0; i < sizeof cases / sizeof *cases; i++) {
        uint32_t hot_branch = cases[i].hot_op;
        bad |= !hv_branch_retarget(&hot_branch, cases[i].site - cases[i].hot);
        bad |= m.slots[i] != 0 || m.slot_tseg[i] != 0 || m.jit.base[cases[i].site] != 0x14000004 ||
               m.jit.base[cases[i].hot] != hot_branch;
    }
    bad |= m.stats.evict_unchained != 4 || m.stats.evict_slot_only != 1;
    hv_machine_free(&m);
    printf("eviction at branch range limits: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* Move an exit between segments, evict its old target, then reuse the slots after a full flush. */
static int test_incoming_slots(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 1u << 20)) return 1;
    m.evict_slice_us = 0; /* one visit: the timer below must not split the test */
    hv_jit_ring(&m.jit, 64);
    uint32_t last = m.max_slots - 1;
    m.slots[0] = m.slots[63] = m.slots[64] = m.slots[last] = 0xffffffffu;
    /* Site segments the flat scan would read (these slots' sites are unset: not own), so the
       lists the appends build name the same slots the scan finds, whatever the knob says. */
    hv_slot_target_insert(&m, 0, 1, 0, 0);
    hv_slot_target_insert(&m, 0, 1, 63, 0);
    hv_slot_target_insert(&m, 0, 1, 64, 0);
    hv_slot_target_insert(&m, 63, 0, last, 0);
    hv_slot_target_remove(&m, 63);
    hv_slot_target_insert(&m, 1, 0, 63, 0);
    m.nslots = last + 1;
    hv_evict_blocks(&m);
    int bad = m.stats.evict_unchained != 2 || m.slots[0] || m.slots[64] || !m.slots[63] || !m.slots[last];
    hv_evict_blocks(&m);
    bad |= m.stats.evict_unchained != 3 || m.slots[63] || !m.slots[last];
    hv_flush_blocks(&m);
    hv_jit_ring(&m.jit, 64);
    m.slots[last] = 0xffffffffu;
    hv_slot_target_insert(&m, 1, 0, last, 0);
    m.jit.end = (size_t)63 * m.jit.seg_words;
    hv_evict_blocks(&m);
    bad |= m.stats.evict_unchained != 3 || !m.slots[last];
    hv_machine_free(&m);
    printf("incoming slots across segments and full flush: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* Enter the fallback stubs directly so a short host branch cannot skip them. */
static int test_chain_stubs(HvMachine *m, uint64_t sp) {
    uint32_t ids[2], n = 0;
    for (uint32_t i = 0; i < m->nslots && n < 2; i++)
        if (m->slot_stub[i]) ids[n++] = i;
    if (n != 2) return 1;

    static HvCpu cpu;
    hv_cpu_reset(&cpu, m);
    seed_cpu(&cpu, 27, sp);
    uint64_t lr = cpu.x[30], target[2];
    uint32_t old[2];
    uint32_t *stub[2];
    int bad = 0;
    for (int i = 0; i < 2; i++) {
        old[i] = m->slots[ids[i]];
        m->slots[ids[i]] = 0;
        stub[i] = hv_slot_dec(m, m->slot_stub[ids[i]]);
        cpu.exit_req = 0;
        cpu.last_stub = 0;
        hv_enter(&cpu, stub[i]);
        target[i] = cpu.pc;
        bad |= cpu.x[30] != lr || cpu.last_stub != (uintptr_t)&m->slots[ids[i]];
    }
    m->slots[ids[0]] = hv_slot_enc(m, stub[1]);
    for (int requested = 0; requested <= 1; requested++) {
        cpu.exit_req = requested;
        cpu.last_stub = 0;
        hv_enter(&cpu, stub[0]);
        bad |= cpu.x[30] != lr || cpu.pc != target[requested ? 0 : 1] ||
               cpu.last_stub != (requested ? 0 : (uintptr_t)&m->slots[ids[1]]);
    }
    for (int i = 0; i < 2; i++) m->slots[ids[i]] = old[i];
    printf("linked, empty and interrupted branch stubs: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* Walk the buckets after the ring turns, including older translations of the same PC. */
static int block_chains_ok(HvMachine *m) {
    int count = 0;
    for (uint32_t h = 0; h < HV_BLOCK_HASH; h++) {
        uint32_t prev = 0;
        for (HvBlock *b = m->hash[h]; b; b = b->next) {
            if (b->hash_prev != prev || hv_block_hash(b->va, b->pa, b->flags) != h || ++count > m->nblocks)
                return 0;
            prev = (uint32_t)(b - m->blocks) + 1;
        }
    }
    return count == m->nblocks;
}

/* The same eviction in one visit and in many: the tables it leaves behind must be the same. */
static int evict_setup(HvMachine *m) {
    if (hv_machine_init(m, 4u << 20)) return 1;
    hv_jit_ring(&m->jit, 4);
    m->seg_slots[0] = calloc(1024, sizeof *m->seg_slots[0]);
    if (!m->seg_slots[0]) return 1;
    m->seg_slots_cap[0] = 1024;
    /* 512 slots whose own code is in segment 0, chained into segments 1 and 2, half of them patched. */
    for (uint32_t idx = 0; idx < 512; idx++) {
        uint32_t *site = m->jit.base + 8 + 4 * (size_t)idx;
        uint32_t *stub = m->jit.base + (1u << 18) + 8 + 4 * (size_t)idx;
        int patched = (int)(idx & 1);
        m->slots[idx] = hv_slot_enc(m, m->jit.base + 4 * (size_t)idx);
        m->seg_slots[0][m->seg_slots_len[0]++] = idx;
        m->slot_site[idx] = hv_slot_enc(m, site);
        m->slot_stub[idx] = hv_slot_enc(m, stub);
        if (patched) { /* the code as it was: a direct branch to the stub */
            uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
            hv_jit_write(&m->jit, site, &insn, 4);
        }
        hv_slot_target_insert(m, 1 + (idx & 2 ? 1 : 0), 0, idx, patched);
        if (idx & 3) m->slot_xpa[idx] = 0xffffffffu; /* no RAM region: skips the list */
    }
    /* 128 slots owned by segment 1, chained into segment 0: the exits an eviction has to unchain. */
    for (uint32_t k = 0; k < 128; k++) {
        uint32_t idx = 512 + k;
        uint32_t *site = m->jit.base + (1u << 19) + 8 + 4 * (size_t)k;
        uint32_t *stub = m->jit.base + (3u << 18) + 8 + 4 * (size_t)k;
        uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
        m->slots[idx] = hv_slot_enc(m, m->jit.base + 4 * (size_t)k);
        m->slot_site[idx] = hv_slot_enc(m, site);
        m->slot_stub[idx] = hv_slot_enc(m, stub);
        hv_jit_write(&m->jit, site, &insn, 4);
        hv_slot_target_insert(m, 0, 1, idx, (int)(k & 1));
        if (k & 1) m->slot_xpa[idx] = 0xffffffffu;
    }
    m->nslots = 640; /* as if the translator had handed every slot out: what the comparison walks */
    return 0;
}

static int evict_same(HvMachine *a, HvMachine *b) {
    int bad = 0;
    int trace = getenv("HV_TRACE_EVICT") != NULL;
#define EV_SAME(cond, name) do { if (cond) { bad = 1; if (trace) fprintf(stderr, "  evict_same: %s\n", name); } } while (0)
    EV_SAME(a->stats.evict_blocks != b->stats.evict_blocks, "evict_blocks");
    EV_SAME(a->stats.evict_unchained != b->stats.evict_unchained, "evict_unchained");
    EV_SAME(a->stats.evict_slot_only != b->stats.evict_slot_only, "evict_slot_only");
    EV_SAME(a->nblocks != b->nblocks || a->nslots != b->nslots, "nblocks/nslots");
    EV_SAME(a->nslot_free != b->nslot_free, "nslot_free");
    for (uint32_t w = 0; w < a->free_words; w++)
        if (a->free_bits[w] != b->free_bits[w]) { bad = 1; if (trace) fprintf(stderr, "  evict_same: free_bits[%u]\n", w); }
    for (int s = 0; s < HV_JIT_MAX_SEGS; s++)
        EV_SAME(a->seg_slots_len[s] != b->seg_slots_len[s], "seg_slots_len");
    for (uint32_t i = 0; i < a->nslots; i++) {
        EV_SAME(!a->slots[i] != !b->slots[i], "slots");
        EV_SAME(a->slot_tseg[i] != b->slot_tseg[i], "slot_tseg");
        EV_SAME(!a->slot_xpa[i] != !b->slot_xpa[i], "slot_xpa");
        EV_SAME(a->slot_xa[i] != b->slot_xa[i], "slot_xa");
    }
    for (size_t off = 0; off < (1u << 20); off++) /* the words the eviction patched back: the same in both */
        if (a->jit.base[off] != b->jit.base[off]) {
            bad = 1;
            if (trace) fprintf(stderr, "  evict_same: jit word %zu (%08x vs %08x)\n", off, a->jit.base[off], b->jit.base[off]);
            break;
        }
    return bad;
}

static int test_evict_slices(void) {
    static HvMachine a, b;
    int bad = evict_setup(&a) | evict_setup(&b);
    if (bad) {
        printf("an eviction in slices and in one: FAIL (setup)\n");
        return 1;
    }
    b.evict_slice_us = 0, b.evict_slice_slots = 0;
    hv_evict_blocks(&b);
    bad |= b.evict_state != 0 || b.stats.evict_slices != 1;
    /* Seven of the segment's own slots a visit, however slow the host is. */
    a.evict_slice_us = 0, a.evict_slice_slots = 7;
    int visits = 0;
    do { hv_evict_blocks(&a); visits++; } while (a.evict_state && visits < 4096);
    bad |= a.evict_state != 0 || visits < 8 || a.stats.evict_slices != (uint64_t)visits;
    bad |= evict_same(&a, &b);
    /* Again, with code placed in the segment between two visits. */
    static HvMachine c;
    bad |= evict_setup(&c);
    c.evict_slice_us = 0, c.evict_slice_slots = 7;
    visits = 0;
    do {
        hv_evict_blocks(&c);
        /* Code is placed in the segment while the rest of the eviction runs (the ring wraps round to it): an exit of
           a new block there, and one in another segment chained into that block. */
        if (++visits == 1) {
            c.seg_slots[0][c.seg_slots_len[0]++] = 640;
            c.slots[640] = hv_slot_enc(&c, c.jit.base + 4);
            c.slots[641] = hv_slot_enc(&c, c.jit.base + 8);
            hv_slot_target_insert(&c, 0, 1, 641, 0);
        }
    } while (c.evict_state && visits < 4096);
    bad |= visits < 8 || c.evict_state != 0 || c.stats.evict_slices != (uint64_t)visits;
    /* What was placed during the eviction is the next one's (its own exit's slot, and the chained bit), not lost. */
    bad |= c.seg_slots_len[0] != 1 || c.seg_slots[0][0] != 640 || !c.slots[640] || !c.slots[641];
    bad |= (c.slot_tseg[641] & ~HV_SLOT_PATCHED) != 1u;
    hv_machine_free(&c);
    /* The dispatcher path: the stop only begins the eviction, and hv_evict_run scans and unchains with the guest
       running. The tables it leaves behind are the ones the inline path left. */
    static HvMachine d;
    bad |= evict_setup(&d);
    d.evict_slice_us = 0, d.evict_slice_slots = 7, d.evict_background = 1;
    visits = 0;
    do {
        hv_evict_blocks(&d);
        if (d.evict_state == 1) hv_evict_run(&d);
        visits++;
    } while (d.evict_state && visits < 4096);
    bad |= d.evict_state != 0 || visits < 8;
    bad |= evict_same(&a, &d);
    hv_machine_free(&d);
    hv_machine_free(&a);
    hv_machine_free(&b);
    printf("an eviction in %d visits and in one: %s\n", visits, bad ? "FAIL" : "ok");
    return bad;
}

/* The ring takes a segment back a segment's filling before the writer needs it, and does not let the writer into it
   until the whole eviction is done: that is the room the chains into it are undone over visits in. */
static int test_evict_slack(void) {
    static HvMachine m;
    int bad = 0;
    if (evict_setup(&m)) {
        printf("an eviction a segment ahead of the writer: FAIL (setup)\n");
        return 1;
    }
    size_t seg = m.jit.seg_words;
    if (!seg || m.jit.nseg < 4) {
        hv_machine_free(&m);
        printf("an eviction a segment ahead of the writer: FAIL (no ring)\n");
        return 1;
    }
    size_t total = seg * m.jit.nseg;
    /* Due only while the writer is in the last segment it may use, where it still has that segment to fill. */
    m.jit.used = total - 3 * seg; /* three segments still to write */
    bad |= hv_jit_evict_due(&m.jit) != 0;
    m.jit.used = total - seg / 2;
    bad |= hv_jit_evict_due(&m.jit) != 1;
    /* The first lap takes the first segment back, and the writer is not let into it until the eviction is done. */
    m.evict_slice_us = 0, m.evict_slice_slots = 7;
    size_t end0 = m.jit.end;
    int visits = 0;
    do {
        hv_evict_blocks(&m);
        bad |= m.evict_state != 0 && m.jit.end != end0; /* part of the eviction is left: still out of reach */
        visits++;
    } while (m.evict_state && visits < 4096);
    bad |= m.evict_state != 0 || !m.jit.wrapped || m.jit.end != seg || m.jit.used != 0;
    /* Then one segment at a time: the end moves by one when the taking back says so, and by nothing else. */
    m.jit.used = seg, m.jit.end = 2 * seg;
    bad |= hv_jit_evict_due(&m.jit) != 1;
    bad |= hv_jit_evict_next(&m.jit) != 2 || m.jit.end != 2 * seg || m.jit.used != seg;
    hv_jit_evict_done(&m.jit);
    bad |= m.jit.end != 3 * seg || m.jit.used != seg;
    hv_machine_free(&m);
    printf("an eviction a segment ahead of the writer (%d visits): %s\n", visits, bad ? "FAIL" : "ok");
    return bad;
}

/* A block placed from the cache has its exits chained again. A replayed plan's sites carry no cross-page
   addend, and the slots they are handed may have been used before a flush: a stale addend left in a slot
   made chain() refuse every exit of the replayed block for ever (every dispatcher entry a chain fill). */
static int test_replayed_chain(void) {
    static HvMachine m;
    static uint8_t *stack;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    stack = aligned_alloc(16384, 65536);
    if (!stack) return 1;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    static const TestProgram lp = TEST_PROGRAM(loop);
    static HvCpu init, jit;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    int bad = hv_trans_cache_init(&m.trans_cache, 64, 1u << 20) != 0;
    if (!bad) m.trans_cache.recording = 1;
    if (!bad) {
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 5, sp);
        bad = run_jit(&m, &lp, &init, &jit, NULL);
    }
    bad |= m.trans_cache.count == 0 || m.slots[1] == 0; /* the first run chained the loop's exit */
    hv_flush_blocks(&m); /* the plans stay; the slots restart from 0 */
    /* What an exit before the flush left in the slots the replay is about to be handed. */
    for (uint32_t i = 0; i < 8; i++) m.slot_xa[i] = 0x500000000ull + (uint64_t)i * 0x2000;
    uint64_t chained = m.stats.chained;
    if (!bad) {
        static HvCpu again;
        memset(&again, 0, sizeof again);
        seed_cpu(&again, 5, sp);
        bad = run_jit(&m, &lp, &again, &jit, NULL);
    }
    bad |= m.stats.chained == chained; /* a replayed block's exit chained again */
    bad |= m.slots[1] == 0;             /* the taken exit of the loop's first block */
    for (uint32_t i = 0; i < 8; i++) bad |= m.slot_xa[i] != 0; /* every exit is in its block's own page */
    if (bad) printf("  replayed chain: plans %zu chained %llu to %llu, slot 1 %llx, addends %llx %llx %llx %llx\n",
                    m.trans_cache.count, (unsigned long long)chained, (unsigned long long)m.stats.chained,
                    (unsigned long long)m.slots[1], (unsigned long long)m.slot_xa[0], (unsigned long long)m.slot_xa[1],
                    (unsigned long long)m.slot_xa[2], (unsigned long long)m.slot_xa[3]);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    printf("a replayed block's exits chain again: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A guest address that falls inside a RAM region's host range is still guest data. The programs are guest RAM
   at PA = host address, so a call's return address is inside the region's host range: a plan must keep it as
   the guest address it is (put_lit_ptr marks the pool's host pointers, and only those are kept as offsets).
   Taken for a host pointer, it would be stored as an offset and moved by the difference between two runs'
   mappings when the next boot replays the plan. It is a PC-built address (HV_TC_POOL_PC), the kind placement
   slides. */
static int test_plain_pool(void) {
    static HvMachine m;
    static uint8_t *stack;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    stack = aligned_alloc(16384, 65536);
    if (!stack) return 1;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    static const TestProgram bp = TEST_PROGRAM(bl_sub);
    static HvCpu init, jit;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    int bad = hv_trans_cache_init(&m.trans_cache, 64, 1u << 20) != 0;
    if (!bad) m.trans_cache.recording = 1;
    if (!bad) {
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 5, sp);
        bad = run_jit(&m, &bp, &init, &jit, NULL);
    }
    /* The block at the call has its return address (the call's pc + 4) in its pool: plain, and the value
       itself, not an offset into the region whose host range it falls in. */
    uint64_t va = (uint64_t)(uintptr_t)bp.start, ret = va + 8; /* mov x0, #3; bl 1f */
    int plain = 0, moved = 0;
    for (size_t i = 0; !bad && i < m.trans_cache.count; i++) {
        const HvTransCacheEntry *e = &m.trans_cache.entries[i];
        if (e->va != va || !e->plan_len) continue;
        HvTransCachePlan p;
        if (hv_trans_cache_plan(&m.trans_cache, i, &p) != 0) continue;
        for (uint32_t k = 0; k < p.npool; k++) {
            /* The outlined call (HV_OUTLINE) keeps the return address in a packed POD_PC48 word
               (its low 48 bits; the flags sit above), the inline form in a plain POD_PC one. */
            uint64_t v = p.pool[k], lo = v & 0xffffffffffffull;
            if (lo == ret - (uint64_t)(uintptr_t)jit_programs_begin) moved = 1;
            if ((v == ret && p.kinds[k] == HV_TC_POOL_PC) || (lo == ret && p.kinds[k] == HV_TC_POOL_PC48)) plain = 1;
        }
    }
    if (!hv_knob[HV_K_MOVIMM]) bad |= !plain || moved; /* with HV_MOVIMM the address is built in a register, no pool entry */
    if (bad) printf("  plain pool: plan at %llx: plain %d, moved %d (plans %zu)\n", (unsigned long long)va, plain, moved,
                    m.trans_cache.count);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    printf("a guest address inside a host range stays plain: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A plan recorded in one boot replays in the next at the addresses the guest slid it to: the
   lookup is keyed by the invariant (VA less the anchor), and placement moves what the emitter
   built from the block's PC -- branch targets, exit PCs, and the target a chain-miss stub hands
   the dispatcher -- by the slide. The program is copied to another page-aligned address, the
   original's bytes are cleared, and the copy must still give the native run's answer, from
   replayed blocks. A stale target in a stub's data would take the dispatcher to the cleared
   original instead. */
static int test_cross_slide_replay(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    uint8_t *stack = aligned_alloc(16384, 65536), *buf = aligned_alloc(16384, 65536);
    if (!stack || !buf) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1) != 0 ||
        hv_machine_add_ram(&m, (uint64_t)(uintptr_t)buf, 65536, buf, 1) != 0 ||
        hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0) != 0) return 1;
    static const TestProgram cp = TEST_PROGRAM(condbr);
    size_t len = (size_t)((const char *)cp.end - (const char *)cp.start);
    /* The copy sits at the same offset in its page, so its slide is a whole number of pages as the
       guest's is. */
    uintptr_t off = ((uintptr_t)cp.start - (uintptr_t)buf) & 0x3fffull;
    uint8_t *copy = buf + off;
    uint64_t slide = (uint64_t)(uintptr_t)copy - (uint64_t)(uintptr_t)cp.start;
    memcpy(copy, cp.start, len);
    TestProgram moved = {"condbr-slide", cp.native, copy, copy + len};
    uint64_t anchor_a = (uint64_t)(uintptr_t)cp.start & ~0x3fffull;
    uint64_t anchor_b = anchor_a + slide;
    static HvCpu init, native, jit, again;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    int bad = hv_trans_cache_init(&m.trans_cache, 64, 1u << 20) != 0 || anchor_a == 0 || anchor_b == 0;
    if (!bad) m.trans_cache.recording = 1;
    m.text_anchor = anchor_a;
    if (!bad) hv_trans_cache_set_anchor(&m.trans_cache, anchor_a);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 5, sp);
    run_native(&cp, &init, &native, NULL);
    if (!bad) bad = run_jit(&m, &cp, &init, &jit, NULL);
    bad |= m.trans_cache.count == 0;
    /* the next boot: the original's bytes gone (its page is still mapped), every block flushed,
       and the anchor moved by the slide */
    memset((void *)cp.start, 0, len);
    hv_flush_blocks(&m);
    m.text_anchor = anchor_b;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor_b);
    m.stats_interval = 3600;   /* no stats line inside the test; cache_replays is counted */
    m.stats.cache_replays = 0;
    memset(&again, 0, sizeof again);
    if (!bad) bad = run_jit(&m, &moved, &init, &again, NULL);
    if (!bad) bad = compare_cpus("condbr-slide", &native, &again);
    bad |= m.stats.cache_replays == 0;   /* the copy ran from plans of the boot before */
    if (bad) printf("  cross slide: plans %zu, replays %llu, slide %llx\n", m.trans_cache.count,
                    (unsigned long long)m.stats.cache_replays, (unsigned long long)slide);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    printf("a plan replays at the addresses the next boot moved its block to: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A plan replayed at a slid VA (a user mapping moved between boots) must write its return-table
   entry in the slot of the address the return will carry in x30, not the one baked into the
   emitter's words from the recording boot: otherwise every return of a slid replay misses the
   table and goes through hv_ijc_resolve (the 2026-12-28 log's raw-return storm, nearly all of it
   in the dyld shared cache). The program calls and returns; the copy is made from plans. */
static int test_cross_slide_returns(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    uint8_t *stack = aligned_alloc(16384, 65536), *buf = aligned_alloc(16384, 65536);
    if (!stack || !buf) return 1;
    if (hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1) != 0 ||
        hv_machine_add_ram(&m, (uint64_t)(uintptr_t)buf, 65536, buf, 1) != 0 ||
        hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0) != 0) return 1;
    static const TestProgram bp = TEST_PROGRAM(callloop);
    size_t len = (size_t)((const char *)bp.end - (const char *)bp.start);
    /* A copy at the same offset in a page (the slide is whole pages), chosen so the return address's
       table slot moves. */
    uintptr_t off = (uintptr_t)bp.start & 0x3fffull;
    uint8_t *copy = NULL;
    uint64_t slide = 0;
    for (int k = 0; k < 4 && !copy; k++) {
        uint8_t *c = buf + (size_t)k * 0x4000 + off;
        uint64_t sl = (uint64_t)(uintptr_t)c - (uint64_t)(uintptr_t)bp.start;
        if (c + len <= buf + 65536 && ((sl >> 2) & ((1u << HV_RET_BITS) - 1)) != 0) copy = c, slide = sl;
    }
    if (!copy) return 1;
    memcpy(copy, bp.start, len);
    m.chain = 1; /* so a return-table miss resolves through hv_ijc_resolve and counts as a raw fill */
    TestProgram moved = {"callloop-slide", bp.native, copy, copy + len};
    uint64_t anchor_a = (uint64_t)(uintptr_t)bp.start & ~0x3fffull;
    uint64_t anchor_b = anchor_a + slide;
    static HvCpu init, native, jit, again;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    int bad = hv_trans_cache_init(&m.trans_cache, 64, 1u << 20) != 0 || anchor_a == 0 || anchor_b == 0;
    if (!bad) m.trans_cache.recording = 1;
    m.text_anchor = anchor_a;
    if (!bad) hv_trans_cache_set_anchor(&m.trans_cache, anchor_a);
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 7, sp);
    run_native(&bp, &init, &native, NULL);
    if (!bad) bad = run_jit(&m, &bp, &init, &jit, NULL);
    bad |= m.trans_cache.count == 0;
    /* the next boot: the original's bytes gone, every block flushed, the anchor moved by the slide */
    memset((void *)bp.start, 0, len);
    hv_flush_blocks(&m);
    m.text_anchor = anchor_b;
    hv_trans_cache_set_anchor(&m.trans_cache, anchor_b);
    m.stats_interval = 1000000;   /* count raw-return fills and replays; never long enough to print */
    m.stats.cache_replays = 0;
    HvStats before, after;
    hv_stats_total(&m, &before);
    memset(&again, 0, sizeof again);
    if (!bad) bad = run_jit(&m, &moved, &init, &again, NULL);
    /* x30 holds the guest return address, which the slide moved; the answer in x0 does not. */
    if (!bad && again.x[0] != native.x[0]) bad = 1;
    hv_stats_total(&m, &after);
    m.stats_interval = 0;
    uint64_t raw = after.ijc_light_raw - before.ijc_light_raw;
    bad |= m.stats.cache_replays == 0;   /* the copy ran from plans of the boot before */
    bad |= raw != 0;                     /* every return found its call's entry in the table */
    if (bad) printf("  cross slide returns: plans %zu, replays %llu, raw fills %llu, slide %llx\n", m.trans_cache.count,
                    (unsigned long long)m.stats.cache_replays, (unsigned long long)raw, (unsigned long long)slide);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(stack);
    free(buf);
    printf("a slid replay's returns find their return-table entries: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The ring takes back the least recently used segment kept, not the oldest outright: what the guest has run
   since a segment was filled stays (the segment taken back trades slots with the oldest), and the writer
   fills the cold one. All used alike (or never), the oldest is taken back as before. A live segment merely
   moved to another slot keeps its epoch: it is still live, so cached chunks in it stay valid until it is
   actually taken back later. */
static int test_evict_uses(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        for (uint32_t k = 0; k < 4; k++) bad |= m.jit.seg_map[k] != k;
        /* All unused: the oldest, as FIFO. */
        bad |= hv_jit_evict_next(&m.jit) != 0 || m.jit.evict_moved != 0;
        /* The writer fills the second slot; the third (the oldest next) has been run, the fourth has not. */
        m.jit.used = seg;
        m.jit.end = 2 * seg;
        m.jit.fill_seg = 1;
        hv_jit_use(&m.jit, m.jit.base + 2 * seg + 4);
        uint32_t taken = hv_jit_evict_next(&m.jit);
        if (taken != 3 || m.jit.evict_moved != 1) {
            printf("  evict_uses: taken %u (want 3), moved %llu (want 1), epochs %u %u %u %u\n", taken,
                   (unsigned long long)m.jit.evict_moved, m.jit.seg_epoch[0], m.jit.seg_epoch[1],
                   m.jit.seg_epoch[2], m.jit.seg_epoch[3]);
            bad = 1;
        }
        /* The fourth (cold) was taken back in the third's place: the hot third stays, at the fourth's slot, and
           the writer is handed the fourth's memory for the third slot. */
        bad |= m.jit.seg_map[2] != 3 || m.jit.seg_map[3] != 2;
        /* The moved live third segment keeps its epoch (cached chunks in it stay valid); the evicted fourth's
           moves. The untouched second segment keeps its epoch. */
        bad |= m.jit.seg_epoch[3] == m.jit.seg_epoch[1] || m.jit.seg_epoch[2] != m.jit.seg_epoch[1];
        bad |= m.jit.seg_used[2] == 0 || m.jit.seg_used[3] <= m.jit.seg_used[2];
        m.jit.used = 2 * seg;
        m.jit.end = 3 * seg;
        uint32_t *p = hv_jit_reserve(&m.jit, 2);
        bad |= p != m.jit.base + 3 * seg || m.jit.fill_seg != 3;
        /* What runs in the segment being filled now (3, after the reservation above) is not what keeps it;
           what runs in one kept (0) marks it used. */
        m.jit.seg_used[3] = 0;
        hv_jit_use(&m.jit, m.jit.base + 3 * seg + 8);
        bad |= m.jit.seg_used[3] != 0;
        hv_jit_use(&m.jit, m.jit.base + 0);
        bad |= m.jit.seg_used[0] != m.jit.use_clock;
        hv_jit_reset(&m.jit);
        for (uint32_t k = 0; k < 4; k++) bad |= m.jit.seg_map[k] != k;
        bad |= m.jit.used != 0 || m.jit.end != 4 * seg;
        for (uint32_t k = 0; k < 4; k++) bad |= m.jit.seg_used[k] != 0;
    }
    hv_machine_free(&m);
    printf("an eviction keeps what the guest is running: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A segment that held one address space's code is put at the front of the eviction order when the
   guest hands that ASID to another table; one holding a kernel block or two spaces' code is not. */
static int test_space_retire(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    uint64_t sp_a = 0x100000000ull | 3ull << 48, sp_b = 0x200000000ull | 4ull << 48;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        for (uint32_t k = 0; k < 4; k++) m.jit.seg_used[k] = 10;
        hv_seg_space_note(&m, m.jit.base + seg + 4, sp_a);          /* segment 1: one space */
        hv_seg_space_note(&m, m.jit.base + seg + 68, sp_a);         /* the same space again: still its own */
        hv_seg_space_note(&m, m.jit.base + 2 * seg + 8, sp_b);
        hv_seg_space_note(&m, m.jit.base + 2 * seg + 16, sp_a);     /* segment 2: two spaces */
        hv_seg_space_note(&m, m.jit.base + 3 * seg + 8, ~0ull);     /* segment 3: a kernel block */
        bad |= m.seg_space[1] != sp_a || m.seg_space[2] != ~0ull || m.seg_space[3] != ~0ull;
        hv_space_retire(&m, sp_a);
        bad |= m.jit.seg_used[1] != 0 || m.seg_space[1] != 0;       /* retired to the front */
        bad |= m.jit.seg_used[2] != 10 || m.jit.seg_used[3] != 10;  /* mixed and kernel untouched */
        bad |= hv_jit_evict_next(&m.jit) != 1;                      /* ... and taken back first */
        hv_jit_reset(&m.jit);
    }
    hv_machine_free(&m);
    printf("a dropped address space's segment is taken back first: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* Spare slots ahead of the writer are not kept code: the LRU scan must not move a live segment into one of them
   (or pick the segment being filled), or the writer refills it without another eviction. */
static int test_evict_skips_spares(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        /* Writer in slot 1, slot 2 is a spare handed over already, slot 3 is the oldest kept; slots 3 and 0
           are kept and used, slot 1 (being filled) and slot 2 (spare) are coldest. */
        m.jit.used = seg;
        m.jit.end = 3 * seg;
        m.jit.fill_seg = 1;
        for (uint32_t k = 0; k < 4; k++) m.jit.seg_used[k] = 1;
        m.jit.seg_used[1] = 0;
        m.jit.seg_used[2] = 0;
        m.jit.seg_used[0] = 1;
        m.jit.evict_seq = 1;
        m.jit.use_clock = 10;
        uint32_t taken = hv_jit_evict_next(&m.jit);
        if (taken != 3 || m.jit.seg_map[3] != 3 || m.jit.evict_moved != 0) {
            printf("  evict_spares: taken %u, map %u %u %u %u, moved %llu\n", taken, m.jit.seg_map[0],
                   m.jit.seg_map[1], m.jit.seg_map[2], m.jit.seg_map[3], (unsigned long long)m.jit.evict_moved);
            bad = 1;
        }
        /* With kept slot 0 colder than the oldest, it is moved to slot 3; neither the spare nor the current
           slot moves, the evicted slot 0's epoch bumps, the moved live slot 3's stays, and spare/current stay. */
        m.jit.seg_map[3] = 3;
        m.jit.seg_map[0] = 0;
        m.jit.seg_map[1] = 1;
        m.jit.seg_map[2] = 2;
        m.jit.seg_used[3] = 2;
        m.jit.seg_used[0] = 1;
        uint32_t ep[4];
        for (int k = 0; k < 4; k++) ep[k] = m.jit.seg_epoch[k];
        taken = hv_jit_evict_next(&m.jit);
        bad |= taken != 0 || m.jit.seg_map[3] != 0 || m.jit.seg_map[0] != 3 || m.jit.evict_moved != 1;
        bad |= m.jit.seg_map[1] != 1 || m.jit.seg_map[2] != 2;
        bad |= m.jit.seg_epoch[0] == ep[0] || m.jit.seg_epoch[3] != ep[3];
        bad |= m.jit.seg_epoch[1] != ep[1] || m.jit.seg_epoch[2] != ep[2];
        hv_jit_reset(&m.jit);
    }
    hv_machine_free(&m);
    printf("an eviction skips spare slots and the slot being filled: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A slot chained into the segment being taken back after the scan passed it (a chain into it as the eviction
   ran: its tag set after evict_scan read the slots) is unchained before the segment is handed back. Left,
   its site's B points into code the ring fills again, where the old address is another block's middle. */
static int test_evict_late_chain(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    setenv("HV_EVICT_SWEEP", "1", 1); /* this test is the net's own: the sweep is off unless asked */
    m.evict_slice_us = 0; /* one visit */
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        /* Segment 0 is the one the first eviction takes back (FIFO, all unused alike). The exit's block is in
           segment 1, its B chained into segment 0's code; the tag is set only after the scan has run. */
        uint32_t *target = m.jit.base + 4;
        uint32_t *site = m.jit.base + seg + 16, *stub = m.jit.base + seg + 64;
        uint32_t branch = 0x14000000u | (uint32_t)((target - site) & 0x3ffffff);
        hv_jit_write(&m.jit, site, &branch, 4);
        m.slots[0] = hv_slot_enc(&m, target);
        m.slot_site[0] = hv_slot_enc(&m, site);
        m.slot_stub[0] = hv_slot_enc(&m, stub);
        m.nslots = 1;
        m.evict_background = 1;
        hv_evict_blocks(&m); /* starts the eviction */
        hv_evict_run(&m);    /* the scan reads the tags: none */
        bad |= m.evict_state != 2;
        m.slot_tseg[0] = (uint8_t)(HV_SLOT_PATCHED | 1u); /* segment 0, chained after the scan */
        hv_evict_blocks(&m); /* the drain's late sweep catches what the scan missed */
        uint32_t back = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
        bad |= m.evict_state != 0 || m.slots[0] != 0 || m.slot_tseg[0] != 0 || m.jit.base[site - m.jit.base] != back;
        bad |= m.stats.evict_unchained != 0; /* the late one is not the scan's */
    }
    unsetenv("HV_EVICT_SWEEP");
    hv_machine_free(&m);
    printf("an exit chained into the segment after its tags were scanned: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A slot whose value still points into the segment being taken back while its tag does not name
   it at all (cleared, or another segment's) is not seen by the tag scan: the drain looks
   at every slot's value too, and takes those out before the writer fills the segment again. */
static int test_evict_untagged(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    setenv("HV_EVICT_SWEEP", "1", 1); /* the net's own test */
    m.evict_slice_us = 0; /* one visit */
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        /* Segment 0 is the one the first eviction takes back. Two exits of blocks in segment 1
           point into it: one with no tag, one tagged for segment 2. Each has its B patched. */
        uint32_t *target[2] = {m.jit.base + 4, m.jit.base + 8};
        uint32_t *site = m.jit.base + seg + 16, *stub = m.jit.base + seg + 64;
        const uint8_t tags[2] = {0, 3};
        for (uint32_t k = 0; k < 2; k++) {
            uint32_t *s = site + 8 * k, *b = stub + 8 * k;
            uint32_t branch = 0x14000000u | (uint32_t)((target[k] - s) & 0x3ffffff);
            hv_jit_write(&m.jit, s, &branch, 4);
            m.slots[k] = hv_slot_enc(&m, target[k]);
            m.slot_site[k] = hv_slot_enc(&m, s);
            m.slot_stub[k] = hv_slot_enc(&m, b);
            m.slot_tseg[k] = tags[k];
        }
        m.nslots = 2;
        hv_evict_blocks(&m);
        bad |= m.evict_state != 0;
        for (uint32_t k = 0; k < 2; k++) {
            uint32_t *s = site + 8 * k, *b = stub + 8 * k;
            uint32_t back = 0x14000000u | (uint32_t)((b - s) & 0x3ffffff);
            bad |= m.slots[k] != 0 || m.slot_tseg[k] != 0 || m.jit.base[s - m.jit.base] != back;
        }
    }
    unsetenv("HV_EVICT_SWEEP");
    hv_machine_free(&m);
    printf("an exit whose slot's tag lost the segment is unchained by its value: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The drain's late sweep is sliced like the slot reclaim: a visit reads a bounded number of slots
   and keeps its cursor in evict_late_at, and the segment is handed back only after the last of
   them, so a slot whose tag or value still names the segment is caught before the ring reuses it. */
static int test_evict_late_sweep_slices(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    setenv("HV_EVICT_SWEEP", "1", 1); /* the net's own test */
    m.evict_slice_us = 0; /* only the slot count slices this test */
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        uint32_t *target = m.jit.base + 4;
        uint32_t *site = m.jit.base + seg + 16, *stub = m.jit.base + seg + 64;
        uint32_t branch = 0x14000000u | (uint32_t)((target - site) & 0x3ffffff);
        hv_jit_write(&m.jit, site, &branch, 4);
        /* Two slots at the far end: one tagged into the segment, one whose tag lost it. */
        for (uint32_t k = 0; k < 2; k++) {
            uint32_t idx = 300 + k;
            m.slots[idx] = hv_slot_enc(&m, target);
            m.slot_site[idx] = hv_slot_enc(&m, site);
            m.slot_stub[idx] = hv_slot_enc(&m, stub);
        }
        m.slot_tseg[300] = (uint8_t)(HV_SLOT_PATCHED | 1u);
        m.nslots = 302;
        m.evict_slice_slots = 5;
        int visits = 0;
        do { hv_evict_blocks(&m); visits++; } while (m.evict_state && visits < 4096);
        uint32_t back = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
        bad |= m.evict_state != 0 || visits < 50;
        bad |= m.slots[300] != 0 || m.slot_tseg[300] != 0 || m.slots[301] != 0;
        bad |= m.jit.base[site - m.jit.base] != back;
    }
    unsetenv("HV_EVICT_SWEEP");
    hv_machine_free(&m);
    printf("a late sweep over many slots is sliced across visits: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The placement-side guard for the commit that arrives after the scan: an exit's early chain patched
   its B to a block in the segment being taken back before the eviction began (the async worker is
   not one of the stopped CPUs, so its publish can wait on the translation lock evict_begin holds and
   land after the scan), and the commit undoes the patch instead of tagging it into the segment.
   Without it, the site's B would point into the code the ring fills again until the segment's next
   eviction -- the 2026-12-29 field log's crash: a branch into the middle of a call's return-entry
   store, faulting at far 0x1008 with the address arithmetic skipped. */
static int test_evict_late_commit(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    m.evict_slice_us = 0; /* one visit */
    hv_jit_ring(&m.jit, 4);
    size_t seg = m.jit.seg_words;
    int bad = !seg || m.jit.nseg != 4;
    if (!bad) {
        uint32_t *target = m.jit.base + 4;
        uint32_t *site = m.jit.base + seg + 16, *stub = m.jit.base + seg + 64;
        uint32_t *cond = m.jit.base + seg + 24;
        uint32_t branch = 0x14000000u | (uint32_t)((target - site) & 0x3ffffff);
        hv_jit_write(&m.jit, site, &branch, 4);
        uint32_t cword = 0x5400000cu | (uint32_t)(((site - cond) & 0x7ffff) << 5); /* b.gt to the site */
        hv_jit_write(&m.jit, cond, &cword, 4);
        m.slots[0] = hv_slot_enc(&m, target);
        m.slot_site[0] = hv_slot_enc(&m, site);
        m.slot_stub[0] = hv_slot_enc(&m, stub);
        m.slot_cond[0] = hv_slot_enc(&m, cond);
        m.nslots = 1;
        /* No eviction: the guard is a no-op and the patch stands. */
        bad |= hv_slot_chain_undo_evict(&m, hv_jit_seg_of(&m, target), 0) != 0;
        bad |= m.slots[0] == 0;
        bad |= m.jit.base[site - m.jit.base] != branch;
        /* The eviction of segment 0 begins and its scan runs with nothing tagged; the commit
           arrives after (the publish waited on the lock evict_begin held). */
        m.evict_background = 1;
        hv_evict_blocks(&m); /* starts the eviction */
        hv_evict_run(&m);    /* the scan reads the tags: none */
        bad |= m.evict_state != 2;
        /* The late publish: the commit sees the eviction and undoes the patch. */
        bad |= hv_slot_chain_undo_evict(&m, hv_jit_seg_of(&m, target), 0) != 1;
        uint32_t back = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff);
        bad |= m.jit.base[site - m.jit.base] != back;  /* the site's B is back to its stub */
        bad |= m.jit.base[cond - m.jit.base] != cword; /* the conditional is back to the site */
        bad |= m.slots[0] != 0 || m.slot_xa[0] != 0;
        hv_evict_blocks(&m); /* the eviction finishes; the segment is handed back */
        bad |= m.evict_state != 0;
        bad |= m.jit.base[site - m.jit.base] != back; /* nothing led into the segment on the way out */
    }
    hv_machine_free(&m);
    printf("a commit into the segment being taken back is undone at the lock: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* A call in a block the guest still runs in the segment being evicted pushes its return entry after the
   eviction's first visit cleared the tables. Its address is the host code after the call, in that segment,
   which the writer fills again next: a return that still finds its tag would jump into another block's middle.
   The eviction clears the tables again before it hands the segment back. */
static int test_evict_return(void) {
    static HvMachine m;
    static HvCpu cpu;
    if (evict_setup(&m)) return 1;
    hv_cpu_reset(&cpu, &m);
    m.evict_slice_us = 0, m.evict_slice_slots = 7;
    const uint64_t ret[2] = {0x100004000ull, 0xfffffe0010004000ull};
    const uint8_t flags[2] = {0, (uint8_t)HV_BLOCK_EL1};
    hv_evict_blocks(&m); /* the first visit: the tables are cleared, and the chains into the segment are undone */
    int bad = m.evict_state == 0; /* it goes on: the guest runs, and pushes the entries below meanwhile */
    cpu.ret_salt[1] += 1ull << 48; /* a kernel mapping change (ret_new): the kernel half's salt moves on */
    for (int k = 0; k < 2; k++) {
        uint32_t idx = (uint32_t)(ret[k] >> 2) & ((1u << HV_RET_BITS) - 1);
        uint64_t *ent = (uint64_t *)(cpu.ret_tab[flags[k] & (HV_IJC_TABLES - 1)] + (size_t)idx * 16);
        ent[0] = cpu.ret_salt[flags[k] & HV_BLOCK_EL1] ^ ret[k]; /* as put_call writes them: tag, then address */
        ent[1] = (uint64_t)(uintptr_t)(m.jit.base + 4 * 32);     /* the host code after the call, in segment 0 */
    }
    int visits = 1;
    while (m.evict_state && visits < 4096) {
        hv_evict_blocks(&m);
        visits++;
    }
    bad |= m.evict_state != 0 || visits < 16; /* the drain takes visits: the entries were there for its end */
    for (int k = 0; k < 2; k++) {
        uint32_t idx = (uint32_t)(ret[k] >> 2) & ((1u << HV_RET_BITS) - 1);
        const uint64_t *ent = (const uint64_t *)(cpu.ret_tab[flags[k] & (HV_IJC_TABLES - 1)] + (size_t)idx * 16);
        /* Both halves were re-keyed, not cleared: the entry's old tag no longer answers under the
           salt in force now (the host address stays until the slot is refilled). A half whose
           generation ran out, or whose salt named no generation to bump, was cleared outright --
           a zero tag does not answer either, so the one check covers both shapes. */
        bad |= (ent[0] ^ cpu.ret_salt[flags[k] & HV_BLOCK_EL1]) == ret[k];
    }
    bad |= (cpu.ret_salt[1] >> 48) < 3; /* the kernel half moved on: at the begin and at the last visit */
    hv_machine_free(&m);
    printf("an eviction re-keys the return tables again before it hands the segment back (%d visits): %s\n", visits,
           bad ? "FAIL" : "ok");
    return bad;
}

/* The last visit's slot sweep is a correctness net, off unless asked: every writer moves a slot's
   value and its tag together (chain and placement set both, unchain, invalidation and the drain
   clear both), so at handover a slot whose value names the segment without its tag is a bug, not
   work -- 36 evictions of the Sequoia log swept ~216M slot-checks and caught nothing. Off, the
   eviction counts what it skipped; the env runs the net, which undoes the same exits. */
static int test_evict_sweep_gate(void) {
    static HvMachine m;
    unsetenv("HV_EVICT_SWEEP");
    if (hv_machine_init(&m, 1u << 20)) return 1;
    m.evict_slice_us = 0; /* one visit */
    hv_jit_ring(&m.jit, 4);
    m.slots[0] = 0xffffffffu;
    hv_slot_target_insert(&m, 0, 1, 0, 0);
    m.nslots = 1;
    hv_evict_blocks(&m);
    int bad = m.stats.evict_sweep_skipped != 1 || m.stats.evict_unchained != 1 ||
              m.slots[0] != 0 || m.slot_tseg[0] != 0;
    m.slots[0] = 0xffffffffu;
    hv_slot_target_insert(&m, 1, 0, 0, 0);
    setenv("HV_EVICT_SWEEP", "1", 1);
    hv_evict_blocks(&m);
    bad |= m.stats.evict_sweep_skipped != 1 || m.stats.evict_unchained != 2 ||
           m.slots[0] != 0 || m.slot_tseg[0] != 0;
    unsetenv("HV_EVICT_SWEEP");
    hv_machine_free(&m);
    printf("the eviction sweep is a net the env asks for: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

static int test_knob_cache_reset(void) {
    static HvMachine km;
    if (hv_machine_init(&km, 4u << 20)) return 1;
    HvTransCache *c = &km.trans_cache;
    c->count = 1;
    uint64_t fp0 = c->fingerprint;
    int sw = hv_knob[HV_K_SWITCHFLUSH], ho = hv_knob[HV_K_HOIST];
    hv_knob_set(&km, "HV_SWITCH_FLUSH", sw ^ 1); /* runtime-only: keeps the cache and its fingerprint */
    int bad = c->count != 1 || c->fingerprint != fp0;
    hv_knob_set(&km, "HV_HOIST_CHECK", ho ^ 1);   /* emitter knob: empties the cache, new fingerprint */
    bad |= c->count != 0 || c->fingerprint == fp0;
    hv_knob_set(&km, "HV_HOIST_CHECK", ho);
    bad |= c->fingerprint != fp0;
    hv_knob_set(&km, "HV_SWITCH_FLUSH", sw);
    hv_machine_free(&km);
    printf("runtime knobs keep the trans cache fingerprint: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* HV_PIN_MB: the pinned tier is the tail of the region, never touched by the ring's eviction, and the
   kernel's high-address EL1 text and the shared cache's read-only mapping are what it takes. */
static int test_pinned_tier(void) {
    static HvMachine m;
    setenv("HV_PIN_MB", "2", 1);
    int bad = hv_machine_init(&m, 8u << 20) != 0;
    unsetenv("HV_PIN_MB");
    if (bad) return 1;
    size_t ring = hv_jit_ring_words(&m.jit), pin = hv_jit_pin_words(&m.jit);
    bad |= !pin || !ring || ring + pin > m.jit.capacity || m.jit.pin_words != (2u << 20) / 4;
    uint32_t *p = hv_jit_reserve_pin(&m.jit, 64);
    uint32_t *r = hv_jit_reserve(&m.jit, 64);
    bad |= !p || !r || p < m.jit.base + ring || p >= m.jit.base + ring + pin;
    bad |= r >= m.jit.base + ring; /* the ring stays in its front */
    bad |= hv_jit_seg_of(&m, p) != HV_JIT_PIN_SEG || hv_jit_seg_of(&m, r) == HV_JIT_PIN_SEG;
    bad |= !hv_translate_block_pins(&m, 0xfffffe0000000000ull, HV_BLOCK_EL1);
    bad |= hv_translate_block_pins(&m, 0x1000000000ull, 0);
    /* A block of the kernel (high-VA EL1) really is placed in the pinned tier, not the ring. */
    uint32_t *codebuf = aligned_alloc(16384, 16384);
    if (!codebuf) return 1;
    for (int i = 0; i < 4096; i++) codebuf[i] = 0x91000400u; /* add x0, x0, #1 */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)codebuf, 16384, codebuf, 1);
    HvRam *ram = hv_ram_lookup(&m, (uint64_t)(uintptr_t)codebuf);
    HvBlock nb = {.va = 0xfffffe0010000000ull, .pa = (uint64_t)(uintptr_t)codebuf, .flags = HV_BLOCK_EL1,
                  .gen = 0, .ram = ram, .maker = 1};
    bad |= hv_translate_emit(&m, &nb, codebuf, 8) != 0;
    bad |= hv_translate_place(&m, &nb) != 0;
    bad |= !nb.code || hv_jit_seg_of(&m, nb.code) != HV_JIT_PIN_SEG || !hv_translate_placed_pinned();
    /* A pinned block is not dropped by the ring's eviction: its hash record is not in the evicted segment's
       chunk list (the eviction only walks the ring's segments). */
    size_t pin_used0 = __atomic_load_n(&m.jit.pin_used, __ATOMIC_RELAXED);
    bad |= pin_used0 == 0;
    /* A pinned reservation survives the ring's reset of its own words: only a full flush clears the pin
       tier (hv_jit_reset sets pin_used back to 0). */
    hv_jit_reset(&m.jit);
    bad |= m.jit.pin_used != 0;
    free(codebuf);
    hv_machine_free(&m);
    printf("pinned tier (ring %zu MB, pin %zu MB): %s\n", ring * 4 >> 20, pin * 4 >> 20, bad ? "FAIL" : "ok");
    return bad;
}

/* HV_UNIT: the page's other block starts are translated in the pass and their in-page exits linked as
   direct branches. The programs are copied to a 16 KB aligned RAM page so the page is whole within the
   region (the app's RAM is page aligned; the test section is not). */
static int test_unit_page(void) {
    static HvMachine m;
    setenv("HV_UNIT", "1", 1);
    int bad = hv_machine_init(&m, 8u << 20) != 0;
    unsetenv("HV_UNIT");
    if (bad) return 1;
    size_t len = (size_t)(jit_programs_finish - jit_programs_begin);
    size_t rlen = (len + 16383) & ~(size_t)16383;
    if (!rlen) rlen = 16384;
    uint8_t *buf = aligned_alloc(16384, rlen);
    uint8_t *stack = aligned_alloc(16384, 65536);
    if (!buf || !stack) return 1;
    memset(buf, 0, rlen);
    memcpy(buf, jit_programs_begin, len);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)buf, rlen, buf, 1);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    hv_trans_cache_init(&m.trans_cache, 512, 1u << 20);
    m.trans_cache.recording = 1;
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    static const TestProgram off[] = {TEST_PROGRAM(arith), TEST_PROGRAM(loop), TEST_PROGRAM(condbr)};
    for (int round = 0; round < 2; round++) {
        for (size_t i = 0; i < sizeof off / sizeof *off; i++) {
            TestProgram cp = off[i];
            cp.start = buf + ((const char *)off[i].start - jit_programs_begin);
            cp.end = buf + ((const char *)off[i].end - jit_programs_begin);
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, 21 + i, sp);
            run_native(&off[i], &init, &native, NULL);
            int failed = run_jit(&m, &cp, &init, &jit, NULL);
            if (!failed) failed = compare_cpus(off[i].name, &native, &jit);
            bad += failed != 0;
        }
        if (round == 0) hv_flush_blocks(&m); /* the plans stay: the second round replays the unit's sites */
    }
    bad |= m.stats.unit_passes == 0 || m.stats.unit_blocks == 0;
    uint64_t up = m.stats.unit_passes, ub = m.stats.unit_blocks, ul = m.stats.unit_links;
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(buf);
    free(stack);
    hv_knob[HV_K_UNIT] = 0;
    printf("page units (%llu passes, %llu blocks, %llu links): %s\n", (unsigned long long)up,
           (unsigned long long)ub, (unsigned long long)ul, bad ? "FAIL" : "ok");
    return bad;
}

/* A page-unit pass that places its blocks while an eviction is in flight must not publish them:
   the segment being taken back (or already handed to the writer) can be refilled under them,
   leaving a block whose code is another block's middle. The async worker is not one of the CPUs
   the eviction parks, so its publish checks the generation and the segment's epoch under the
   translation lock (placed_stale, core/translate.c). */
static int test_unit_stale_publish(void) {
    static HvMachine m;
    static HvCpu cpu;
    setenv("HV_UNIT", "1", 1);
    int bad = hv_machine_init(&m, 8u << 20) != 0;
    unsetenv("HV_UNIT");
    if (bad) return 1;
    uint32_t *code = aligned_alloc(16384, 16384);
    if (!code) return 1;
    for (int i = 0; i < 4096; i++) code[i] = 0xd503201f; /* nop */
    code[0] = 0x14000002u;   /* b +8: to word 2 */
    code[1] = 0xd65f03c0u;   /* ret */
    code[2] = 0xd65f03c0u;   /* ret */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)code, 16384, code, 1);
    hv_jit_ring(&m.jit, 4);
    HvRam *ram = hv_ram_lookup(&m, (uint64_t)(uintptr_t)code);
    memset(&cpu, 0, sizeof cpu); /* only m and index are read by the pass */
    cpu.m = &m;
    cpu.index = 0;
    bad |= !m.jit.seg_words;
    /* The first chunk is placed in segment 0; mark it as the one being taken back. */
    m.evict_state = 1;
    m.evict_seg = 0;
    uint64_t pa = (uint64_t)(uintptr_t)code;
    int rc = hv_translate_unit_try(&cpu, pa, pa, 0, 0, NULL);
    bad |= rc != 0 || m.nblocks != 0 || m.stats.unit_blocks != 0;
    /* With the eviction gone (and the page's pass stamp cleared) the same pass publishes. */
    m.evict_state = 0;
    if (ram && ram->unit) ram->unit[0] = 0;
    bad |= hv_translate_unit_try(&cpu, pa, pa, 0, 0, NULL) != 0;
    bad |= m.nblocks == 0 || m.stats.unit_blocks == 0;
    /* The placement's own state: a segment taken back after placing (epoch moved) or being taken
       back now is stale, and a new placement is not. */
    HvBlock nb = { .va = pa, .pa = pa, .flags = 0, .gen = 0, .ram = ram, .maker = 1,
                   .jit_gen = __atomic_load_n(&m.jit_gen, __ATOMIC_SEQ_CST) };
    bad |= hv_translate_emit(&m, &nb, code, 4096) != 0;
    bad |= hv_translate_place(&m, &nb) != 0;
    hv_translate_discard_slots(&m);
    uint32_t seg = hv_jit_seg_of(&m, nb.code);
    bad |= hv_translate_placed_stale(&m);
    m.evict_state = 1;
    m.evict_seg = seg;
    bad |= !hv_translate_placed_stale(&m);
    m.evict_state = 0;
    m.jit.seg_epoch[seg]++;
    bad |= !hv_translate_placed_stale(&m);
    hv_trans_cache_free(&m.trans_cache);
    hv_machine_free(&m);
    free(code);
    hv_knob[HV_K_UNIT] = 0;
    printf("a page unit's blocks are not published into the segment being taken back: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The async page worker is not one of the CPUs stop_the_world parks, so its placement takes the
   translation lock: it cannot reserve space or write code across evict_next's epoch bump, a flush's
   ring reset, or evict_done's handover (the writer refilling the segment under its stale placement). */
typedef struct {
    HvMachine *m;
    const uint32_t *code;
    HvRam *ram;
    uint64_t va, pa;
    int emitted, placed, failed;
} WorkerPlace;
static void *worker_place(void *arg) {
    WorkerPlace *w = arg;
    HvBlock nb = { .va = w->va, .pa = w->pa, .flags = 0, .gen = 0, .ram = w->ram, .maker = 1 };
    if (hv_translate_emit(w->m, &nb, w->code, 4096) != 0) { w->failed = 1; return NULL; }
    __atomic_store_n(&w->emitted, 1, __ATOMIC_RELEASE);
    if (hv_translate_place(w->m, &nb) != 0) { w->failed = 1; return NULL; }
    __atomic_store_n(&w->placed, 1, __ATOMIC_RELEASE);
    return NULL;
}
static int test_worker_place_lock(void) {
    static HvMachine m;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    uint32_t *code = aligned_alloc(16384, 16384);
    if (!code) return 1;
    for (int i = 0; i < 4096; i++) code[i] = 0x91000400u; /* add x0, x0, #1 */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)code, 16384, code, 1);
    hv_jit_ring(&m.jit, 4);
    uint64_t pa = (uint64_t)(uintptr_t)code;
    WorkerPlace w = {.m = &m, .code = code, .ram = hv_ram_lookup(&m, pa), .va = pa, .pa = pa};
    int bad = !w.ram;
    hv_tr_lock(&m, HV_TR_PUBLISH);
    pthread_t th;
    int made = pthread_create(&th, NULL, worker_place, &w) != 0;
    bad |= made;
    if (!made) {
        for (int n = 0; n < 2000 && !__atomic_load_n(&w.emitted, __ATOMIC_ACQUIRE); n++) usleep(1000);
        bad |= !__atomic_load_n(&w.emitted, __ATOMIC_ACQUIRE);
        usleep(20000);
        bad |= __atomic_load_n(&w.placed, __ATOMIC_ACQUIRE) != 0; /* the emit is done; the place waits on tr_mu */
    }
    hv_tr_unlock(&m);
    if (!made) {
        pthread_join(th, NULL);
        bad |= __atomic_load_n(&w.placed, __ATOMIC_ACQUIRE) != 1 || w.failed;
    }
    hv_machine_free(&m);
    free(code);
    printf("a worker's placement holds the translation lock: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* HV_UNIT over a ring of two segments: a unit link is a plain B with no slot to unchain it, so the
   unit's linker patches one only between blocks of the same JIT segment (its chunk's segment). A
   unit that outgrows its code chunk takes its next chunk from the ring (in the app every segment
   holds a whole number of chunks, so that boundary can be a segment's too) and its links across
   such a boundary keep the cold fallback; when the ring takes the older segment back while the
   newer segment's blocks stay live, a link into the recycled segment would run whatever code
   replaced it, while the fallback exits to the dispatcher at the target. */
static int test_unit_links_same_segment(void) {
    static HvMachine m;
    setenv("HV_UNIT", "1", 1);
    int bad = hv_machine_init(&m, 64u << 10) != 0;
    unsetenv("HV_UNIT");
    if (bad) return 1;
    m.evict_slice_us = 0; /* one visit: the timer must not split the test */
    hv_jit_ring(&m.jit, 2);
    size_t len = (size_t)(jit_programs_finish - jit_programs_begin);
    size_t rlen = (len + 16383) & ~(size_t)16383;
    if (!rlen) rlen = 16384;
    uint8_t *buf = aligned_alloc(16384, rlen);   /* the victim page: every program's text */
    uint8_t *fill = aligned_alloc(16384, 16384); /* filler: one program, its RAM without a unit table */
    uint8_t *stack = aligned_alloc(16384, 65536);
    if (!buf || !fill || !stack) return 1;
    memset(buf, 0, rlen);
    memcpy(buf, jit_programs_begin, len);
    memset(fill, 0, 16384);
    memcpy(fill, jit_programs_begin, len < 16384 ? len : 16384);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)buf, rlen, buf, 1);
    hv_knob[HV_K_UNIT] = 0; /* the filler RAM gets no page-unit table: each filler run places one block */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)fill, 16384, fill, 1);
    hv_knob[HV_K_UNIT] = 1;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;
    static const TestProgram off[] = {TEST_PROGRAM(arith), TEST_PROGRAM(loop), TEST_PROGRAM(condbr)};
    static const TestProgram arith_off = TEST_PROGRAM(arith);
    TestProgram victim[3], filler = arith_off;
    for (size_t i = 0; i < 3; i++) {
        victim[i] = off[i];
        victim[i].start = buf + ((const char *)off[i].start - jit_programs_begin);
        victim[i].end = buf + ((const char *)off[i].end - jit_programs_begin);
    }
    filler.start = fill + ((const char *)arith_off.start - jit_programs_begin);
    filler.end = fill + ((const char *)arith_off.end - jit_programs_begin);
    /* Translate filler code and rebuild the victim's unit repeatedly, so chunk boundaries, units
       and ring segment evictions come and go in every combination; every run must match native. */
    for (int attempt = 0; attempt < 400; attempt++) {
        for (int k = 0; k < 4; k++) {
            hv_invalidate_code(&m, (uint64_t)(uintptr_t)fill);
            static HvCpu init, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, 59 + attempt + k, sp);
            if (run_jit(&m, &filler, &init, &jit, NULL)) bad++;
        }
        hv_invalidate_code(&m, (uint64_t)(uintptr_t)buf);
        static HvCpu init, native, jit;
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 43, sp);
        run_native(&off[0], &init, &native, NULL);
        int failed = run_jit(&m, &victim[0], &init, &jit, NULL);
        if (!failed) failed = compare_cpus(off[0].name, &native, &jit);
        if (failed) printf("  %s in a 2-segment ring, round %d: FAIL\n", off[0].name, attempt);
        bad += failed != 0;
    }
    /* The unit just built is live: turn the ring over (filler only; the victim page is not
       invalidated), then run the page's programs again — every surviving block must still reach
       its targets, wherever the ring has taken its segment. */
    for (int i = 0; i < 4000; i++) {
        hv_invalidate_code(&m, (uint64_t)(uintptr_t)fill);
        static HvCpu init, jit;
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 67 + i, sp);
        if (run_jit(&m, &filler, &init, &jit, NULL)) bad++;
        if (m.stats.evictions >= 2 && i > 100) break;
    }
    for (size_t i = 0; i < 3; i++) {
        static HvCpu init, native, jit;
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 53 + i, sp);
        run_native(&off[i], &init, &native, NULL);
        int failed = run_jit(&m, &victim[i], &init, &jit, NULL);
        if (!failed) failed = compare_cpus(off[i].name, &native, &jit);
        if (failed) printf("  %s after a segment eviction: FAIL\n", off[i].name);
        bad += failed != 0;
    }
    bad |= m.stats.unit_passes == 0 || m.stats.unit_links == 0 || m.stats.evictions == 0;
    uint64_t up = m.stats.unit_passes, ul = m.stats.unit_links, ev = m.stats.evictions;
    uint64_t sk = m.stats.unit_links_skipped;
    hv_machine_free(&m);
    free(buf);
    free(fill);
    free(stack);
    hv_knob[HV_K_UNIT] = 0;
    printf("page units across ring segments (%llu passes, %llu links, %llu cross-segment left on the fallback, %llu evictions): %s\n",
           (unsigned long long)up, (unsigned long long)ul, (unsigned long long)sk, (unsigned long long)ev, bad ? "FAIL" : "ok");
    return bad;
}

/* HV_TLBI_DEFER: a DSB with no deferred acknowledgement pending is the guest's own DSB (no helper);
   with one pending it takes HV_OP_BARRIER, waits for it (hv_tlbi_sync_pending, which is what
   hv_tlbi_defer_sync's list is drained by) and only then completes. The barrier program's two DSBs
   run both ways; a parked second CPU stands in for the target of a posted TLBI (a target that is
   not running costs the sync nothing, and hv_cpu_sync finishes as soon as its tlb_live is clear). */
static int test_barrier_defer(void) {
    static HvMachine m;
    static HvCpu cpu, target;
    static const TestProgram bp = TEST_PROGRAM(barrier);
    static HvCpu init;
    if (hv_machine_init(&m, 4u << 20)) return 1;
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    m.chain = 1;
    m.stop_pc = (uint64_t)(uintptr_t)bp.end;
    m.stats_interval = 1000000;
    int bad = 0;
    /* parked target for the deferred list */
    hv_cpu_reset_index(&target, &m, 1);
    __atomic_store_n(&target.pc_state->tlb_live, 0, __ATOMIC_SEQ_CST);
    uint64_t before_barrier = m.stats.helper[HV_OP_BARRIER];
    HvStats s0, s1;
    hv_stats_total(&m, &s0);
    (void)before_barrier;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 61, 0x100000);
    /* fast path: nothing pending */
    hv_cpu_reset(&cpu, &m);
    cpu.x[0] = init.x[0];
    cpu.pc = (uint64_t)(uintptr_t)bp.start;
    int r = hv_run(&cpu);
    hv_stats_total(&m, &s1);
    bad |= r != HV_EXIT_HALT || cpu.x[0] != 3;
    bad |= s1.helper[HV_OP_BARRIER] != s0.helper[HV_OP_BARRIER];
    /* slow path: one deferred acknowledgement, taken by the first DSB */
    hv_cpu_reset(&cpu, &m);
    cpu.x[0] = init.x[0];
    cpu.pc = (uint64_t)(uintptr_t)bp.start;
    cpu.tlbi_pend = 1;
    cpu.npend_sync = 1;
    cpu.pend_sync[0].target = &target;
    cpu.pend_sync[0].seq = 0;
    r = hv_run(&cpu);
    hv_stats_total(&m, &s1);
    bad |= r != HV_EXIT_HALT || cpu.x[0] != 3;
    bad |= cpu.tlbi_pend != 0 || cpu.npend_sync != 0;
    bad |= s1.helper[HV_OP_BARRIER] == s0.helper[HV_OP_BARRIER];
    m.stats_interval = 0;
    hv_machine_free(&m);
    printf("deferred TLBI sync at DSB (fast inline, helper when pending): %s\n", bad ? "FAIL" : "ok");
    return bad;
}

/* The same eviction with the incoming slots taken from the segment's own list (HV_EVICT_INC) and
   from the flat walk of every slot's tag byte: the tables it leaves behind must be the same, and
   the list path in slices against the flat path in one visit, and the other way round. */
static int test_evict_incoming_list(void) {
    static HvMachine a, b, c;
    int bad = evict_setup(&c); /* flat: the knob reads the unset env at init */
    setenv("HV_EVICT_INC", "1", 1);
    bad |= evict_setup(&a) | evict_setup(&b);
    unsetenv("HV_EVICT_INC");
    if (bad) {
        printf("the incoming list's eviction: FAIL (setup)\n");
        return 1;
    }
    a.evict_slice_us = 0, a.evict_slice_slots = 0;
    hv_evict_blocks(&a);
    bad |= a.evict_state != 0 || !a.evict_inc_list || a.stats.evict_inc_flat != 0;
    /* The list the scan read was the segment's own, and the segment starts a fresh one: the next
       eviction's appends are the next eviction's. */
    bad |= a.slot_inc[0].len != 0;
    b.evict_slice_us = 0, b.evict_slice_slots = 7;
    int visits = 0;
    do { hv_evict_blocks(&b); visits++; } while (b.evict_state && visits < 4096);
    bad |= b.evict_state != 0 || !b.evict_inc_list || visits < 2;
    bad |= evict_same(&a, &b);
    /* The flat path, for the same setup: every table the two shapes leave must agree. The knob is
       global (it was read at each machine's init), so the flat machine's eviction says so here. */
    hv_knob[HV_K_EVICTINC] = 0;
    c.evict_slice_us = 0, c.evict_slice_slots = 0;
    hv_evict_blocks(&c);
    bad |= c.evict_state != 0 || c.evict_inc_list || c.stats.evict_inc_flat != 1;
    /* A segment whose list could not grow takes the flat scan too, and its flag is spent by it. */
    hv_knob[HV_K_EVICTINC] = 1;
    static HvMachine e;
    bad |= evict_setup(&e);
    e.slot_inc_failed[0] = 1;
    e.evict_slice_us = 0, e.evict_slice_slots = 0;
    hv_evict_blocks(&e);
    bad |= e.evict_state != 0 || e.evict_inc_list || e.stats.evict_inc_flat != 1 || e.slot_inc_failed[0];
    bad |= evict_same(&a, &e);
    bad |= evict_same(&a, &c);
    if (bad) printf("  list %lld unchained, flat %lld\n",
                    (long long)a.stats.evict_unchained, (long long)c.stats.evict_unchained);
    printf("the eviction reads the segment's own incoming list: %s\n", bad ? "FAIL" : "ok");
    return bad;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    static HvMachine m;
    if (hv_machine_init(&m, 4 << 20) != 0) {
        printf("machine init failed\n");
        return 1;
    }
    /* The programs' own text is guest RAM at PA = host address, so ADR and
       pointer values agree with the native run. */
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                       (void *)jit_programs_begin, 1);
    uint8_t *stack = aligned_alloc(16384, 65536);
    hv_machine_add_ram(&m, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
    uint64_t sp = (uint64_t)(uintptr_t)stack + 32768;

    m.trace = getenv("HV_TRACE") != NULL;
    int failed = test_eviction_branch_range() + test_incoming_slots() + test_evict_slices() + test_evict_slack() +
                 test_evict_incoming_list() +
                 test_evict_uses() + test_evict_skips_spares() + test_evict_late_chain() + test_evict_untagged() +
                 test_evict_late_commit() +
                 test_evict_late_sweep_slices() + test_evict_sweep_gate() + test_evict_return() + test_replayed_chain() +
                 test_plain_pool() + test_cross_slide_replay() + test_cross_slide_returns();
    size_t count = sizeof programs / sizeof programs[0];
    for (size_t i = 0; i < count; i++) {
        const TestProgram *p = &programs[i];
        /* Two seeds per program: one with flags clear, one with NZCV set going in. */
        for (int variant = 0; variant < 2; variant++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + variant + 1, sp);
            if (variant) init.nzcv = 0xa0000000;
            run_native(p, &init, &native, NULL);
            int bad = run_jit(&m, p, &init, &jit, NULL);
            if (!bad) bad = compare_cpus(p->name, &native, &jit);
            printf("%-12s seed %d: %s\n", p->name, variant, bad ? "FAIL" : "ok");
            failed += bad != 0;
        }
    }
    failed += test_chain_stubs(&m, sp);
    failed += test_barrier_defer();
    /* The hoisted loop exit's asked side (HV_HOIST_CHECK): the guest sets
       exit_req itself, mid-block, before its backward branch, so the JIT runs
       the hoisted check's cold path (re-test, then out at the branch's target
       or fall-through) while the native run just writes the word. The two runs
       see different HvCpu addresses in x0, which the program zeroes at the end.
       The CPU under test is guest RAM for the store to reach. */
    {
        static const TestProgram hk = TEST_PROGRAM(hoistkick);
        static HvCpu init, native, *jit;
        static HvCpu *ncpu;
        jit = aligned_alloc(_Alignof(HvCpu), sizeof(HvCpu));
        ncpu = aligned_alloc(_Alignof(HvCpu), sizeof(HvCpu));
        if (!jit || !ncpu) return 1;
        hv_machine_add_ram(&m, (uint64_t)(uintptr_t)jit, sizeof(HvCpu), jit, 0);
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 77, sp);
        /* Native: x0 names the native run's CPU, so the store lands somewhere harmless. */
        memset(ncpu, 0, sizeof *ncpu);
        *ncpu = init;
        ncpu->x[0] = (uint64_t)(uintptr_t)ncpu;
        hv_native_run(ncpu, hk.native);
        int bad = run_jit(&m, &hk, &init, jit, hv_self_name);
        if (!bad) {
            jit->x[0] = ncpu->x[0]; /* the runs' only intended difference */
            bad = compare_cpus("hoistkick", ncpu, jit);
        }
        if (bad) printf("  hoistkick: the asked cold side went wrong\n");
        printf("%-12s       : %s\n", "hoistkick", bad ? "FAIL" : "ok");
        failed += bad != 0;
        free(jit);
        free(ncpu);
    }
    /* PAC: compare against the inputs, with canonical pointers in the registers. */
    {
        static HvCpu init, jit;
        static const TestProgram pac_prog = TEST_PROGRAM(pac);
        memset(&init, 0, sizeof init);
        seed_cpu(&init, 99, sp);
        for (int r = 0; r < 31; r++) init.x[r] = r & 1 ? 0xfffffe0007123450ull + r * 8 : 0x100004000ull + r * 8;
        int bad = run_jit(&m, &pac_prog, &init, &jit, NULL);
        static HvCpu want; /* ~12 MB: not on the stack */
        want = init;
        want.x[4] = 0;
        want.x[9] = init.x[30];  /* RETAB came back here, so x30 was restored */
        want.x[10] = init.x[30];
        if (!bad) bad = compare_cpus("pac", &want, &jit);
        printf("%-12s       : %s\n", "pac", bad ? "FAIL" : "ok");
        failed += bad != 0;
    }
    /* Again with a JIT region so small that it fills (and everything is flushed)
       in the middle of a program, chains pending and all. */
    {
        static HvMachine small;
        if (hv_machine_init(&small, 1024) != 0) return 1;
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1);
        hv_machine_add_ram(&small, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
        for (size_t i = 0; i < count; i++) {
            static HvCpu init, native, jit;
            memset(&init, 0, sizeof init);
            seed_cpu(&init, i * 2 + 1, sp);
            run_native(&programs[i], &init, &native, NULL);
            int bad = run_jit(&small, &programs[i], &init, &jit, NULL);
            if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
            if (bad) printf("%-12s with a full JIT region: FAIL\n", programs[i].name);
            failed += bad != 0;
        }
        printf("with a 1 KB JIT region: %llu flushes\n", (unsigned long long)small.stats.block_flushes);
    }
    /* Again with the code cache a ring of two 32 KB segments (whatever HV_JIT_SEGMENTS says), the programs' pages
       invalidated after every round so they are translated again and the ring comes round about once a round:
       segments taken back in the middle of programs, with exits chained into their blocks from blocks that stay. */
    {
        static HvMachine ring;
        if (hv_machine_init(&ring, 64 << 10) != 0) return 1;
        ring.evict_slice_us = 0; /* one visit: the timer must not split the test */
        hv_jit_ring(&ring.jit, 2);
        hv_machine_add_ram(&ring, (uint64_t)(uintptr_t)jit_programs_begin, jit_programs_finish - jit_programs_begin,
                           (void *)jit_programs_begin, 1);
        hv_machine_add_ram(&ring, (uint64_t)(uintptr_t)stack, 65536, stack, 0);
        int bad_rounds = 0;
        for (int round = 0; round < 64; round++) {
            for (size_t i = 0; i < count; i++) {
                static HvCpu init, native, jit;
                memset(&init, 0, sizeof init);
                seed_cpu(&init, i * 2 + 1 + (size_t)round, sp);
                run_native(&programs[i], &init, &native, NULL);
                int bad = run_jit(&ring, &programs[i], &init, &jit, NULL);
                if (!bad) bad = compare_cpus(programs[i].name, &native, &jit);
                if (bad) printf("%-12s with a ring, round %d: FAIL\n", programs[i].name, round);
                bad_rounds += bad != 0;
            }
            if (!block_chains_ok(&ring)) {
                printf("ring hash chains, round %d: FAIL\n", round);
                return 1;
            }
            uint64_t from = (uint64_t)(uintptr_t)jit_programs_begin & ~16383ull, to = (uint64_t)(uintptr_t)jit_programs_finish;
            for (uint64_t pa = from; pa < to; pa += 16384) hv_invalidate_code(&ring, pa < (uint64_t)(uintptr_t)jit_programs_begin ? (uint64_t)(uintptr_t)jit_programs_begin : pa);
        }
        printf("with a 64 KB ring of %u segments: %llu evictions (%llu moved, %llu blocks dropped, %llu exits unchained), %llu full flushes\n",
               ring.jit.nseg, (unsigned long long)ring.stats.evictions, (unsigned long long)ring.jit.evict_moved,
               (unsigned long long)ring.stats.evict_blocks, (unsigned long long)ring.stats.evict_unchained,
               (unsigned long long)ring.stats.block_flushes);
        if (!ring.stats.evictions || !ring.stats.evict_unchained || ring.stats.block_flushes) {
            printf("ring: expected evictions that undo chained exits, and no full flush: FAIL\n");
            bad_rounds++;
        }
        failed += bad_rounds;
    }
    failed += test_pinned_tier();
    failed += test_space_retire();
    failed += test_unit_page();
    failed += test_unit_stale_publish();
    failed += test_worker_place_lock();
    failed += test_unit_links_same_segment();
    failed += test_knob_cache_reset();
    printf("%zu programs x 2 seeds, %d failures, %d blocks translated\n", count, failed, m.nblocks);
    return failed != 0;
}

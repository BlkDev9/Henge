#include "jit_image.h"

#include "machine.h"
#include "translate.h"
#include "trans_cache.h"
#include "jit_region.h"
#include "anchor.h"
#include "mmu.h"

#include <fcntl.h>
#include <mach/mach_time.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* The placed-code image: capture at the cache's save, restore at the stop-the-world flush the
   boot's text anchor asks for (the header comment, core/jit_image.h). */

#define IMG_MAGIC    HV_JIT_IMAGE_MAGIC
#define IMG_VERSION  HV_JIT_IMAGE_VERSION
#define IMG_HEAD     704u
#define IMG_REC      88u

/* One placed block's record: where its words are (JIT word offsets), what they were made from
   (the key and the bytes' hash the restore checks the page against) and where its data blob is.
   `anchor` is the text anchor the plan was recorded under: the restore slides the block's guest
   addresses (its own VA key, the pool's PC values, the exits' targets) by this boot's anchor less
   it. `tramp_off` is the chunk trampoline's word offset, decoded from the block's own branches to
   its chunk's shared loaders (so a chunk whose first block is missing still gets its trampoline);
   ~0 for a block that names none. misc: maker | ninsns << 8 | flat << 16. `fp` is the 24-bit
   fingerprint of the block's first words the user-record lookup keys on (record bytes 84..87,
   inside the fixed 88-byte record); it is also what tells code pages sharing an in-page offset
   apart when an app block is looked up by content. */
typedef struct {
    uint64_t va, pa, hash, anchor, sum;
    uint32_t flags;
    uint32_t hot_off, cold_off, data_off;
    uint32_t hot_words, cold_words;
    uint32_t pool_words, nsite, nrel;
    uint32_t tramp_off;
    uint32_t misc;
    uint32_t fp;
} ImgRec;

/* A site in the record's data: the plan's own site record, then the site's and its conditional
   branch's words as the plan holds them (pre-patch). The chain pass writes the pre-patch words
   back and chains again, so a chain the recording boot made that this boot cannot make (its
   target block was skipped) is not left pointing at dead code. */
typedef struct {
    uint64_t target;
    uint32_t slot;
    uint16_t at, stub, cond_at;
    uint8_t flags, cold, stub_cold, has_cond, patched;
} ImgSite;
_Static_assert(sizeof(ImgSite) == 24 && offsetof(ImgSite, at) == 12, "site record layout");

static void put_u32(unsigned char *p, uint32_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); p[2] = (unsigned char)(v >> 16); p[3] = (unsigned char)(v >> 24); }
static void put_u64(unsigned char *p, uint64_t v) { for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i)); }
static uint32_t get_u32(const unsigned char *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t get_u16(const unsigned char *p) { return (uint16_t)((uint32_t)p[0] | (uint32_t)p[1] << 8); }
static uint64_t get_u64(const unsigned char *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = v << 8 | p[i]; return v; }
/* A record's 6-byte rel entries are not aligned in the file: read them byte by byte. */
static HvTransCacheRel img_rel_get(const unsigned char *rel, uint32_t k) {
    const unsigned char *p = rel + (size_t)k * 6;
    return (HvTransCacheRel){ .at = get_u16(p), .target = get_u16(p + 2), .from_cold = p[4] };
}

/* Where a placed block's words may be: the ring's whole span may hold live code (a wrapped ring
   keeps every segment), and the pinned tier sits past it. Blocks the hash dropped are never
   walked, so an offset here belongs to a live block. */
static int img_in_ring(const HvJitRegion *r, uint32_t off) { return (size_t)off < hv_jit_ring_words(r); }
static int img_in_pin(const HvJitRegion *r, uint32_t off) {
    return r->pin_words && (size_t)off >= hv_jit_ring_words(r) && (size_t)off < (size_t)r->capacity;
}

/* -- Capture -- */

/* The ring's own state, read under the translation lock before the walk. */
typedef struct {
    uint64_t used, end, pin_used, limit;
    uint32_t capacity, seg_words, nseg, pin_words, wrapped, too_big, use_clock, evict_seq, fill_seg;
    uint8_t seg_map[HV_JIT_MAX_SEGS];
    uint32_t seg_used[HV_JIT_MAX_SEGS], seg_epoch[HV_JIT_MAX_SEGS];
} ImgRing;

/* Whether a record's extent fits the snapshot's tiers: the ring tier before its writer cursor
   (when it has not wrapped) and the pinned tier before its own cursor. A record placed after
   the snapshot would make the next boot refuse the whole file or overwrite restored pinned
   code, so capture leaves it to its plan. The wrapped ring's cursor is not a bound on the ring
   tier, but the pinned tier's cursor still is. */
static int img_snap_part_ok(const ImgRing *ring, uint32_t off, size_t words) {
    size_t usable = ring->limit && ring->limit < ring->capacity ? (size_t)ring->limit : (size_t)ring->capacity;
    size_t ring_words = usable > ring->pin_words ? usable - ring->pin_words : 0;
    if ((size_t)off >= usable) return 0;
    if ((size_t)off < ring_words) {
        if (words > ring_words - (size_t)off) return 0;
        if (!ring->wrapped) {
            if ((size_t)off >= ring->used || words > ring->used - (size_t)off) return 0;
        }
        return 1;
    }
    size_t pin_end = ring_words + ring->pin_used;
    if ((size_t)off >= pin_end || words > pin_end - (size_t)off) return 0;
    return 1;
}

/* The block's words, copied from the JIT region: the hot part `hot_words` and the cold part
   `cold_words` (a flat block's cold part is empty; its pool follows the hot words and comes from
   the plan, not from here). */
static void cap_copy_words(HvMachine *m, uint32_t code_off, uint32_t cold_off,
                           uint32_t hot_words, uint32_t cold_words, unsigned char *dst, size_t *at) {
    const HvJitRegion *r = &m->jit;
    memcpy(dst + *at, (const unsigned char *)r->base + r->rw_diff + (size_t)code_off * 4, (size_t)hot_words * 4);
    *at += (size_t)hot_words * 4;
    if (cold_words) {
        memcpy(dst + *at, (const unsigned char *)r->base + r->rw_diff + (size_t)cold_off * 4, (size_t)cold_words * 4);
        *at += (size_t)cold_words * 4;
    }
}

/* The file is written in batches: the live blocks are walked out of the hash a batch at a time
   under the translation lock (the lock chain(), invalidations and evictions hold, so a copied
   word is a settled one), each block's plan is read under the cache's lock for what placed words
   cannot say (the pool's kinds, the sites, the branch records, the plan's own hash to check the
   page against), and each batch's blobs go straight to the file. The previous form collected
   every live block into a `CapRec` array and every blob into one buffer: on the 4.5M-block,
   1 GB boot that is ~500 MB of records and up to 512 MB of code held in the heap while the
   machine is stopping, when the device's free memory is lowest (the 2026-12-30 log had ~1 GB
   before jetsam). The records follow the blobs in the file, so they go to a small side file
   first and are appended once the counts are known. */
int hv_jit_image_save(HvMachine *m, const char *path, uint64_t fingerprint) {
    if (!m || !path || !*path || !hv_knob[HV_K_IMAGE]) return -1;
    HvJitRegion *r = &m->jit;
    if (!r->base || !r->capacity) return -1;
    HvTransCache *c = &m->trans_cache;
    if (!c->entries || !c->count) return -1;
    /* HV_JIT_IMAGE_MB: how much placed code the file keeps (512 MB). Past it the rest of the
       boot's blocks are left to their plans, as they always were. */
    size_t budget = 512u << 20;
    const char *mb = getenv("HV_JIT_IMAGE_MB");
    if (mb && *mb) {
        long n = atol(mb);
        budget = n <= 0 ? 0 : (size_t)n > 4095 ? (size_t)4095 << 20 : (size_t)n << 20;
    }
    if (!budget) return -1;

    size_t plen = strlen(path);
    char *tmp = malloc(plen + 5);
    char *rtmp = malloc(plen + 6);
    HvTransCachePlan *p = malloc(sizeof *p);
    if (!tmp || !rtmp || !p) { free(tmp); free(rtmp); free(p); return -1; }
    memcpy(tmp, path, plen);
    memcpy(tmp + plen, ".tmp", 5);
    memcpy(rtmp, path, plen);
    memcpy(rtmp + plen, ".tmpr", 6);
    FILE *f = fopen(tmp, "w+b");
    FILE *rf = f ? fopen(rtmp, "w+b") : NULL;
    if (!f || !rf) {
        if (f) fclose(f);
        if (rf) fclose(rf);
        unlink(tmp);
        unlink(rtmp);
        free(tmp); free(rtmp); free(p);
        return -1;
    }
    unsigned char head[IMG_HEAD];
    memset(head, 0, sizeof head);
    int ok = fwrite(head, 1, sizeof head, f) == sizeof head;

    uint64_t t0 = mach_absolute_time();
    /* How long the capture may take. The walk reads every live block's plan and words, and at the
       stop it runs before the Mac is released to the next boot: a full 4M-block table took long
       enough that the app's start watchdog gave up on the next boot. A capture that runs out of
       time still writes every record it had copied (the file is whole), so the next boot restores
       those blocks instead of none. HV_JIT_IMAGE_MS sets it; 0 is no limit. */
    uint64_t budget_ms = 6000;
    const char *ms = getenv("HV_JIT_IMAGE_MS");
    if (ms && *ms) budget_ms = (uint64_t)(atol(ms) > 0 ? atol(ms) : 0);
    uint64_t budget_ticks = budget_ms * 24000ull; /* mach_absolute_time ticks are 24 MHz here */
    ImgRing ring;
    memset(&ring, 0, sizeof ring);
    /* The ring's own state, read under the translation lock before the first batch. Each batch's
       walk takes the lock again to copy its settled words, and the snapshot's cursors bound what
       the next boot's restore accepts from this file. */
    hv_tr_lock(m, HV_TR_IMAGE);
    ring.used = r->used;
    ring.end = r->end;
    ring.pin_used = r->pin_used;
    ring.limit = r->limit;
    ring.capacity = (uint32_t)r->capacity;
    ring.seg_words = (uint32_t)r->seg_words;
    ring.nseg = r->nseg;
    ring.pin_words = (uint32_t)r->pin_words;
    ring.wrapped = (uint32_t)r->wrapped;
    ring.too_big = (uint32_t)r->too_big;
    ring.use_clock = r->use_clock;
    ring.evict_seq = r->evict_seq;
    ring.fill_seg = r->fill_seg;
    memcpy(ring.seg_map, r->seg_map, sizeof ring.seg_map);
    memcpy(ring.seg_used, r->seg_used, sizeof ring.seg_used);
    memcpy(ring.seg_epoch, r->seg_epoch, sizeof ring.seg_epoch);
    hv_tr_unlock(m);

    const size_t BATCH = 256;
    unsigned char *blobs = NULL;
    size_t blobs_cap = 0;
    ImgRec *brecs = NULL;
    size_t brecs_cap = 0;
    size_t nrec = 0, data_len = 0;
    size_t nskip_budget = 0, nskip_order = 0, nskip_plan = 0;
    int nstop_time = 0;
    uint32_t h = 0;
    while (ok && h < HV_BLOCK_HASH) {
        if (budget_ticks && mach_absolute_time() - t0 >= budget_ticks) {
            nstop_time = 1;
            break;
        }
        size_t blobs_len = 0, recn = 0;
        hv_tr_lock(m, HV_TR_IMAGE);
        pthread_mutex_lock(&c->lock);
        while (h < HV_BLOCK_HASH && recn < BATCH) {
            for (HvBlock *b = m->hash[h]; b; b = b->next) {
                if ((b->flags & HV_BLOCK_DEAD) || !b->ninsns || !b->code) continue;
                size_t off = (size_t)(b->code - r->base);
                if (off >= (size_t)r->capacity) continue;
                if (!img_in_ring(r, (uint32_t)off) && !img_in_pin(r, (uint32_t)off)) continue;
                /* The plan by exact key, with the bytes' hash checked against what the page holds now:
                   the association is to the bytes, not to a slot an entry could have been reused for. */
                uint32_t ninsns = b->ninsns;
                const uint32_t *guest = hv_phys_ptr(m, b->pa, (size_t)ninsns * 4);
                if (!guest) continue;
                uint64_t hash = hv_trans_cache_hash(guest, (size_t)ninsns * 4);
                uint32_t fp_words = ((1u << HV_TLB_PAGE_BITS) - (uint32_t)(b->va & ((1u << HV_TLB_PAGE_BITS) - 1))) / 4;
                if (fp_words > 4) fp_words = 4;
                const uint32_t *fp_code = fp_words ? hv_phys_ptr(m, b->pa, (size_t)fp_words * 4) : NULL;
                if (!fp_code) {
                    fp_code = guest;
                    fp_words = ninsns < fp_words ? ninsns : fp_words;
                }
                uint32_t block_fp = fp_words ? hv_trans_cache_code_fp(fp_code, fp_words) : 0;
                uint64_t anchor = hv_map_anchor_lookup(m, b->va, !(b->flags & HV_BLOCK_EL1));
                int idx = hv_trans_cache_find_key(c, b->va, b->pa, b->flags, anchor, NULL);
                if (idx < 0) {
                    /* An app block put back by the retained image has no plan recorded under this
                       boot's physical page: its plan from an earlier boot is still in the cache
                       under the same bytes and in-page offset (core/trans_cache.c content lookup),
                       and that plan is the one the image record's pool, sites and rels came from. */
                    uint32_t cn = 0;
                    uint32_t page_avail = ((1u << HV_TLB_PAGE_BITS) -
                                           (uint32_t)(b->va & ((1u << HV_TLB_PAGE_BITS) - 1))) / 4;
                    int ci = hv_trans_cache_find_content(c, b->va, b->flags, guest, page_avail, &cn, anchor, NULL);
                    if (ci >= 0 && cn == ninsns) idx = ci;
                }
                if (idx < 0) { nskip_plan++; continue; }
                const HvTransCacheEntry *e = &c->entries[idx];
                if (!e->plan_len || !e->ninsns || e->ninsns != ninsns || e->hash != hash) { nskip_plan++; continue; }
                if (hv_trans_cache_plan(c, (size_t)idx, p) != 0) { nskip_plan++; continue; }
                uint32_t hot_words = p->flat ? p->pool_at : p->nhot;
                uint32_t cold_words = p->flat ? 0 : p->pool_at;
                uint32_t cold_off = m->block_cold ? m->block_cold[b - m->blocks] : ~0u;
                int flat = p->flat;
                size_t pool_len = (size_t)p->npool * 2;
                size_t hot_len = (size_t)hot_words + (flat ? pool_len : 0);
                size_t cold_len = (size_t)cold_words + (flat ? 0 : pool_len);
                /* A block's cold part may be its pool alone (cold_words 0, the pool at cold_off):
                   an outlined return's block is one. cold_off still names the pool's place. */
                int hot_ok = hot_len <= r->capacity - (size_t)off;
                int cold_ok = flat || (cold_off != ~0u && cold_off < r->capacity &&
                                       (img_in_ring(r, cold_off) || img_in_pin(r, cold_off)) &&
                                       cold_len <= r->capacity - (size_t)cold_off);
                if (hot_words > HV_TRANS_CACHE_MAX_WORDS || cold_words > HV_TRANS_CACHE_MAX_WORDS ||
                    p->npool > HV_TRANS_CACHE_MAX_POOL || p->nsite > HV_TRANS_CACHE_MAX_SITES ||
                    p->nrel > HV_TRANS_CACHE_MAX_RELS || !hot_ok || !cold_ok ||
                    (flat && !hot_words)) continue;
                /* The chunk trampoline's word offset, from the block's own branches to its chunk's
                   shared loaders: the placed branch's immediate reaches `tramp + rel.target`, and the
                   trampoline starts at that less the loader's own offset in it. Every loader of the
                   block answers the same base; one that does not is a block this build did not place.
                   Read from the placed words in the region, before any blob is committed. */
                uint32_t tramp_off = ~0u;
                const unsigned char *jit_bytes = (const unsigned char *)r->base + r->rw_diff;
                for (uint32_t k = 0; k < p->nrel; k++) {
                    HvTransCacheRel rr = p->rel[k];
                    uint8_t kind = rr.from_cold;
                    if (kind != 3 && kind != 4) continue; /* REL_TRAMP_COLD, REL_TRAMP_HOT */
                    uint32_t part_off = kind == 3 ? cold_off : (uint32_t)off;
                    uint32_t part_words = kind == 3 ? cold_words : hot_words;
                    if (rr.at >= part_words || (size_t)part_off + rr.at >= r->capacity) { tramp_off = ~0u; break; }
                    uint32_t op = get_u32(jit_bytes + ((size_t)part_off + rr.at) * 4);
                    if ((op & 0x7c000000u) != 0x14000000u) { tramp_off = ~0u; break; }
                    uint32_t raw = op & 0x3ffffffu;
                    int64_t imm = (int64_t)(raw & 0x1ffffffu) - (int64_t)(raw & 0x2000000u);
                    int64_t base = (int64_t)part_off + (int64_t)rr.at + imm - (int64_t)rr.target;
                    if (base < 0 || base + (int64_t)hv_chunk_tramp_count() > (int64_t)part_off ||
                        base > 0xffffffffll) { tramp_off = ~0u; break; }
                    if (tramp_off != ~0u && tramp_off != (uint32_t)base) { tramp_off = ~0u; break; }
                    tramp_off = (uint32_t)base;
                }
                /* A block placed after this save's ring snapshot cannot go back at its offset: the
                   next boot would refuse the whole file for it, or a pinned record would overwrite
                   restored pinned code. Left to its plan. Every range of the record is checked --
                   hot, cold, the pool that follows them, the trampoline -- against the snapshot's
                   ring cursor (when unwrapped) and pinned cursor (always). */
                if (!img_snap_part_ok(&ring, (uint32_t)off, hot_len) ||
                    (!flat && !img_snap_part_ok(&ring, cold_off, cold_len)) ||
                    (tramp_off != ~0u && !img_snap_part_ok(&ring, tramp_off, hv_chunk_tramp_count()))) {
                    nskip_order++;
                    continue;
                }
                size_t blob = (size_t)hot_words * 4 + (size_t)cold_words * 4 + (size_t)p->npool * 9 +
                              (size_t)p->nsite * 32 + (size_t)p->nrel * 6;
                if (data_len + blobs_len + blob > budget || data_len + blobs_len + blob > 0xf0000000u) {
                    m->stats.image_skip++;
                    nskip_budget++;
                    continue;
                }
                if (blobs_len + blob > blobs_cap) {
                    size_t want = blobs_cap ? blobs_cap : 1u << 16;
                    while (want < blobs_len + blob) want *= 2;
                    unsigned char *grown = realloc(blobs, want);
                    if (!grown) { ok = 0; break; }
                    blobs = grown;
                    blobs_cap = want;
                }
                size_t at = blobs_len;
                cap_copy_words(m, (uint32_t)off, cold_off, hot_words, cold_words, blobs, &at);
                for (uint32_t k = 0; k < p->npool; k++) { put_u64(blobs + at, p->pool[k]); at += 8; }
                memcpy(blobs + at, p->kinds, p->npool);
                at += p->npool;
                for (uint32_t k = 0; k < p->nsite; k++) {
                    ImgSite s;
                    memcpy(&s, &p->site[k], sizeof s);
                    memcpy(blobs + at, &s, sizeof s);
                    at += sizeof s;
                    const uint32_t *part = s.cold ? p->cold : p->hot;
                    uint32_t word = s.at < (s.cold ? p->pool_at : p->nhot) ? part[s.at] : 0;
                    put_u32(blobs + at, word);
                    at += 4;
                    word = s.has_cond && s.cond_at < p->nhot ? p->hot[s.cond_at] : 0;
                    put_u32(blobs + at, word);
                    at += 4;
                }
                memcpy(blobs + at, p->rel, (size_t)p->nrel * sizeof *p->rel);
                at += (size_t)p->nrel * sizeof *p->rel;
                if (recn + 2 > brecs_cap) {
                    size_t want = brecs_cap ? brecs_cap * 2 : BATCH * 2;
                    ImgRec *grown = realloc(brecs, want * sizeof *brecs);
                    if (!grown) { ok = 0; break; }
                    brecs = grown;
                    brecs_cap = want;
                }
                brecs[recn++] = (ImgRec){ .va = b->va, .pa = b->pa, .hash = hash, .anchor = e->anchor,
                                          .sum = (uint64_t)b->sum_hi << 32 | b->sum_lo,
                                          .flags = b->flags,
                                          .hot_off = (uint32_t)off, .cold_off = cold_off,
                                          .data_off = (uint32_t)(data_len + blobs_len),
                                          .hot_words = hot_words, .cold_words = cold_words,
                                          .pool_words = p->npool, .nsite = p->nsite, .nrel = p->nrel,
                                          .tramp_off = tramp_off,
                                          .misc = (uint32_t)b->maker | (uint32_t)ninsns << 8 |
                                                  (uint32_t)(p->flat ? 0x10000u : 0u),
                                          .fp = block_fp };
                blobs_len = at;
            }
            if (!ok) break;
            h++;
        }
        pthread_mutex_unlock(&c->lock);
        hv_tr_unlock(m);
        if (ok && recn) {
            if (fwrite(blobs, 1, blobs_len, f) != blobs_len) ok = 0;
            for (size_t i = 0; ok && i < recn; i++) {
                const ImgRec *rc = &brecs[i];
                unsigned char rec[IMG_REC];
                put_u64(rec + 0, rc->va);
                put_u64(rec + 8, rc->pa);
                put_u64(rec + 16, rc->hash);
                put_u64(rec + 24, rc->anchor);
                put_u64(rec + 32, rc->sum);
                put_u32(rec + 40, rc->flags);
                put_u32(rec + 44, rc->hot_off);
                put_u32(rec + 48, rc->cold_off);
                put_u32(rec + 52, rc->data_off);
                put_u32(rec + 56, rc->hot_words);
                put_u32(rec + 60, rc->cold_words);
                put_u32(rec + 64, rc->pool_words);
                put_u32(rec + 68, rc->nsite);
                put_u32(rec + 72, rc->nrel);
                put_u32(rec + 76, rc->tramp_off);
                put_u32(rec + 80, rc->misc);
                put_u32(rec + 84, rc->fp);
                if (fwrite(rec, 1, sizeof rec, rf) != sizeof rec) ok = 0;
            }
            data_len += blobs_len;
            nrec += recn;
        }
    }
    free(blobs);
    free(brecs);

    if (!ok || !nrec) ok = 0;
    if (ok) {
        put_u32(head + 0, IMG_MAGIC);
        put_u32(head + 4, IMG_VERSION);
        put_u64(head + 8, fingerprint);
        put_u64(head + 16, (uint64_t)nrec);
        put_u64(head + 24, (uint64_t)data_len);
        put_u64(head + 32, ring.used);
        put_u64(head + 40, ring.end);
        put_u64(head + 48, ring.pin_used);
        put_u64(head + 56, ring.limit);
        put_u32(head + 64, ring.capacity);
        put_u32(head + 68, ring.seg_words);
        put_u32(head + 72, ring.nseg);
        put_u32(head + 76, ring.pin_words);
        put_u32(head + 80, ring.wrapped);
        put_u32(head + 84, ring.too_big);
        put_u32(head + 88, ring.use_clock);
        put_u32(head + 92, ring.evict_seq);
        put_u32(head + 96, ring.fill_seg);
        memcpy(head + 104, ring.seg_map, sizeof ring.seg_map);
        memcpy(head + 168, ring.seg_used, sizeof ring.seg_used);
        memcpy(head + 424, ring.seg_epoch, sizeof ring.seg_epoch);
        ok = fseek(f, 0, SEEK_SET) == 0 && fwrite(head, 1, sizeof head, f) == sizeof head;
        /* The records, from the side file, after the blobs and the header: the layout the restore reads. */
        if (ok && fflush(f) == 0 && fseek(f, 0, SEEK_END) == 0 && fseek(rf, 0, SEEK_SET) == 0) {
            unsigned char buf[65536];
            size_t n;
            while (ok && (n = fread(buf, 1, sizeof buf, rf)) > 0)
                if (fwrite(buf, 1, n, f) != n) ok = 0;
            if (ok && ferror(rf)) ok = 0;
        } else ok = 0;
    }
    if (fflush(f) != 0) ok = 0;
    if (fclose(f) != 0) ok = 0;
    fclose(rf);
    if (ok && rename(tmp, path) != 0) ok = 0;
    if (!ok) unlink(tmp);
    unlink(rtmp);
    free(tmp);
    free(rtmp);
    free(p);
    uint64_t dt = mach_absolute_time() - t0;
    if (ok) fprintf(stderr, "hengevm: jit image: wrote %zu blocks (%.1f MB of code) to %s in %.1f ms; "
            "left out: %zu past the budget, %zu placed after the snapshot, %zu without a plan%s\n",
            nrec, (double)data_len / (1024.0 * 1024.0), path, (double)dt / 24.0 / 1000.0,
            nskip_budget, nskip_order, nskip_plan, nstop_time ? " (stopped at the time limit)" : "");
    return ok ? 0 : -1;
}

/* -- Restore -- */

/* Post the ask: the stop-the-world hook picks it up at the next flush, with every CPU parked.
   The stop must be a full flush, because only that resets the region and runs the hook after its
   work; an eviction already pending is upgraded to one. */
static void image_post_ask(HvMachine *m) {
    int none = 0;
    if (!__atomic_compare_exchange_n(&m->image_asked, &none, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    int pending = __atomic_load_n(&m->flush_pending, __ATOMIC_SEQ_CST);
    for (;;) {
        if (pending == 1) break; /* a full flush is already pending */
        int want = 1;
        if (__atomic_compare_exchange_n(&m->flush_pending, &pending, want, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
    }
    hv_machine_kick_all(m);
}

/* The ask: once per boot, posted when the text anchor is found (host/legacy_vmm.c). */
void hv_jit_image_ask(HvMachine *m) {
    if (!m || !hv_knob[HV_K_IMAGE]) return;
    image_post_ask(m);
}

/* The user blocks' ask: once per boot, posted when the dyld shared cache's anchor is published
   (core/anchor.c) and the first restore has already run. At the text anchor's flush no user
   mapping is anchored yet, so every user record was refused there; this one runs the image
   again at the next flush, and the records whose mapping sits at the address it was recorded
   under go back too. Nothing else is asked for: other user mappings' anchors are not waited for
   (their records replay), and a shared cache that publishes twice (the same base) is one ask. */
void hv_jit_image_user_anchor(HvMachine *m) {
    if (!m || !hv_knob[HV_K_IMAGE]) return;
    if (!__atomic_load_n(&m->image_done, __ATOMIC_SEQ_CST)) return;
    int none = 0;
    if (!__atomic_compare_exchange_n(&m->image_pass2, &none, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    if (m->trans_cache_path) {
        size_t plen = strlen(m->trans_cache_path);
        char *ipath = malloc(plen + 5);
        if (!ipath) return;
        memcpy(ipath, m->trans_cache_path, plen);
        memcpy(ipath + plen, ".jit", 5);
        int have = access(ipath, R_OK) == 0;
        free(ipath);
        if (!have) return;
    }
    image_post_ask(m);
}

/* The stop-the-world hook: the ask, and an anchor to slide by. Runs the restore under the
   translation lock with every CPU parked, on a region hv_flush_blocks has just reset. */
int hv_jit_image_due_stw(HvMachine *m, HvCpu *cpu) {
    int asked = __atomic_load_n(&m->image_asked, __ATOMIC_SEQ_CST);
    if (!asked || !m->text_anchor) return 0;
    if (!__atomic_compare_exchange_n(&m->image_asked, &asked, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
    __atomic_store_n(&m->image_done, 1, __ATOMIC_SEQ_CST); /* one attempt a boot, whatever it answers */
    const char *path = m->trans_cache_path;
    if (!path) return 0;
    size_t plen = strlen(path);
    char *ipath = malloc(plen + 5);
    if (!ipath) return 0;
    memcpy(ipath, path, plen);
    memcpy(ipath + plen, ".jit", 5);
    /* A first boot has nothing to restore, and saying so is what tells a log with an image that is
       never written apart from one whose restore refused it. */
    if (access(ipath, R_OK) != 0) {
        fprintf(stderr, "hengevm: jit image: no file at %s (nothing to restore)\n", ipath);
        free(ipath);
        return 0;
    }
    int rc = hv_jit_image_restore(m, cpu, ipath, hv_machine_cache_fingerprint(m));
    free(ipath);
    return rc == 0;
}

/* Per-record scratch: the pool as it is to be written (this boot's pointers and addresses), the
   rel patches that finish some of its entries, and per record where its sites' slots went. The
   restore runs once at a time, under the stop-the-world lock. */
static struct {
    uint64_t pool[HV_TRANS_CACHE_MAX_POOL];
    uint32_t *site_slots; /* per site, in record order: the slot it took, ~0 for a unit link */
    size_t site_slots_cap, site_slots_len;
    size_t *site_base;    /* per record: where its sites start in site_slots */
    size_t site_base_cap;
    HvBlock **pub;        /* per record: the block it was published as, NULL when skipped */
    size_t pub_cap;
} R;

static int restore_scratch(size_t nrec, size_t nsites) {
    if (R.site_slots_cap < nsites) {
        free(R.site_slots);
        R.site_slots_cap = 0;
        R.site_slots = malloc((nsites + 64) * sizeof *R.site_slots);
        if (R.site_slots) R.site_slots_cap = nsites + 64;
    }
    R.site_slots_len = 0;
    if (R.site_base_cap < nrec) {
        free(R.site_base);
        R.site_base_cap = 0;
        R.site_base = malloc(nrec * sizeof *R.site_base);
        if (R.site_base) R.site_base_cap = nrec;
    }
    if (R.pub_cap < nrec) {
        free(R.pub);
        R.pub_cap = 0;
        R.pub = malloc(nrec * sizeof *R.pub);
        if (R.pub) R.pub_cap = nrec;
    }
    if (!R.site_slots || !R.site_base || !R.pub) return -1;
    memset(R.pub, 0, nrec * sizeof *R.pub);
    return 0;
}

static void restore_scratch_free(void) {
    free(R.site_slots); R.site_slots = NULL; R.site_slots_cap = 0;
    free(R.site_base); R.site_base = NULL; R.site_base_cap = 0;
    free(R.pub); R.pub = NULL; R.pub_cap = 0;
}

/* Give the slots a skipped block took back (every CPU is parked: the free list is ours to write,
   as slot_mark_free's callers have it, core/dispatch.c). */
static void restore_slots_release(HvMachine *m, size_t from) {
    for (size_t k = from; k < R.site_slots_len && k < R.site_slots_cap; k++) {
        uint32_t idx = R.site_slots[k];
        if (idx == ~0u || idx >= m->max_slots) continue;
        m->free_bits[idx >> 6] |= UINT64_C(1) << (idx & 63);
        m->nslot_free++;
    }
    R.site_slots_len = from;
}

/* The words that go back where they were: the writable view, with the executable mapping left
   for the reader. No CPU runs while the restore writes, so the plain memcpy is fine. */
static void img_write(const HvJitRegion *r, uint32_t word_off, const void *src, size_t bytes) {
    memcpy((unsigned char *)r->base + r->rw_diff + (size_t)word_off * 4, src, bytes);
}

/* What an unchained placement leaves in a word whose branch crosses the block's parts: the rel
   list's branch, patched from this chunk's geometry exactly as patch_branch patches it
   (core/translate.c -- the opcode preserved, the immediate replaced). `plan_word` is the word as
   the plan keeps it (pre-patch), which is also the fallback when no rel names it (a branch whose
   two ends sit in one part was put right when it was emitted) or the reach is gone. */
static uint32_t rel_placed(const ImgRec *rc, const unsigned char *rel, uint32_t nrel,
                           int in_cold, uint32_t at, uint32_t plan_word) {
    for (uint32_t q = 0; q < nrel; q++) {
        HvTransCacheRel r = img_rel_get(rel, q);
        if (r.from_cold > 1u || r.from_cold != (in_cold ? 1u : 0u) || r.at != at) continue;
        int64_t off = r.from_cold == 0
            ? (int64_t)(rc->cold_off + r.target) - (int64_t)(rc->hot_off + at)
            : (int64_t)(rc->hot_off + r.target) - (int64_t)(rc->cold_off + at);
        if (off < -(1 << 25) || off >= (1 << 25)) return plan_word;
        uint32_t op = plan_word;
        if ((op & 0x7c000000u) == 0x14000000u) return (op & 0xfc000000u) | (uint32_t)(off & 0x3ffffff);
        if ((op & 0x7e000000u) == 0x36000000u) return (op & ~(0x3fffu << 5)) | (uint32_t)(off & 0x3fff) << 5;
        return (op & ~(0x7ffffu << 5)) | (uint32_t)(off & 0x7ffff) << 5;
    }
    return plan_word;
}

/* The pool as this boot needs it, from the plan's values and kinds: use_plan's loop
   (core/translate.c) for a plan answered at its own physical page -- host pointers rebuilt, the
   PC-built guest addresses moved by the slide, constants and exec keys left. A block whose page
   sits at another physical address this boot (an app's page is newly allocated) moves the host
   pointers that name its page by the same page delta use_plan refuses or moves. */
static int restore_pool(HvMachine *m, const unsigned char *vals, const unsigned char *kinds,
                        uint32_t npool, uint64_t slide, uint64_t from_pa, uint64_t to_pa) {
    const uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
    const int moved = to_pa != from_pa;
    const uint64_t delta = to_pa - from_pa;
    for (uint32_t k = 0; k < npool; k++) {
        uint8_t kind = kinds[k];
        uint64_t v = get_u64(vals + (size_t)k * 8);
        if (kind == HV_TC_POOL_PLAIN || kind == HV_TC_POOL_EXEC_KEY) { R.pool[k] = v; continue; }
        if (kind == HV_TC_POOL_PC) { R.pool[k] = v + slide; continue; }
        if (kind == HV_TC_POOL_PC48) {
            R.pool[k] = (v & ~0xffffffffffffull) | ((v + slide) & 0xffffffffffffull);
            continue;
        }
        uint32_t region = (kind & 0x80u) ? (uint32_t)(kind & HV_TC_POOL_RAM_MASK) : (uint32_t)(kind - 1u);
        if (region >= (uint32_t)m->nram) return 1;
        const HvRam *r = &m->ram[region];
        if (!r->host) return 1;
        if (moved) {
            if (to_pa < r->pa || to_pa - r->pa >= r->size) return 1;
            if (v == 0) {
                R.pool[k] = (uint64_t)(uintptr_t)((kind & 0x80u) ? r->code_pages : r->host);
                continue;
            }
            if (!(kind & 0x80u)) {
                if (((r->pa + v) & ~page_mask) != (from_pa & ~page_mask)) return 1;
                v += delta;
            } else {
                if (r->pa + (v << HV_TLB_PAGE_BITS) != from_pa) return 1;
                v += delta >> HV_TLB_PAGE_BITS;
            }
        }
        R.pool[k] = (kind & 0x80u) ? (uint64_t)(uintptr_t)(r->code_pages + v) : (uint64_t)(uintptr_t)(r->host + v);
    }
    return 0;
}

/* Where a record's blob keeps each part: the pool section is eight bytes of value and one of kind
   a value. */
#define BLOB_SITES(rc, blob) ((blob) + (size_t)(rc)->hot_words * 4 + (size_t)(rc)->cold_words * 4 + \
                              (size_t)(rc)->pool_words * 9)
#define BLOB_VALS(rc, blob)  ((blob) + (size_t)(rc)->hot_words * 4 + (size_t)(rc)->cold_words * 4)
#define BLOB_KINDS(rc, blob) ((blob) + (size_t)(rc)->hot_words * 4 + (size_t)(rc)->cold_words * 4 + \
                              (size_t)(rc)->pool_words * 8)

static int img_why;
#define IMG_OUT(id) do { img_why = (id); return -1; } while (0)
/* Whether an extent lies inside the image's extent without crossing from the ring tier into the
   pinned tier. `img_ring` is the image's ring-tier length, `img_usable` its whole extent. */
static int img_part_range_bad(size_t off, size_t words, size_t img_ring, size_t img_usable) {
    if (off >= img_usable || words > img_usable - off) return 1;
    if (off < img_ring && words > img_ring - off) return 1;
    return 0;
}
/* The same, and the snapshot's cursors: the unpinned ring before its writer cursor while it has
   not wrapped, and the pinned tier before its own cursor always. */
static int img_snap_range_bad(size_t off, size_t words, size_t img_ring, size_t img_usable,
                              uint64_t used64, uint64_t pin_used64, int wrapped) {
    if (img_part_range_bad(off, words, img_ring, img_usable)) return 1;
    if (off < img_ring) {
        if (!wrapped && (off >= used64 || words > used64 - off)) return 1;
        return 0;
    }
    uint64_t pin_end = (uint64_t)img_ring + pin_used64;
    return off >= pin_end || words > pin_end - off;
}
static int64_t restore_check_real(HvMachine *m, HvCpu *cpu, const ImgRec *rc, const unsigned char *blob,
                                  uint64_t *pa_out, size_t img_usable, size_t img_ring) {
    img_why = 0;
    uint32_t ninsns = (rc->misc >> 8) & 0xffu;
    int flat = (rc->misc >> 16) & 1u;
    if (!ninsns || ninsns > HV_MAX_BLOCK_INSNS) IMG_OUT(1);
    if (rc->hot_words > HV_TRANS_CACHE_MAX_WORDS || rc->cold_words > HV_TRANS_CACHE_MAX_WORDS ||
        rc->pool_words > HV_TRANS_CACHE_MAX_POOL || rc->nsite > HV_TRANS_CACHE_MAX_SITES ||
        rc->nrel > HV_TRANS_CACHE_MAX_RELS)
        IMG_OUT(2);
    if (flat ? !rc->hot_words : rc->cold_off == ~0u) IMG_OUT(3);
    /* The record's words sat in the image's own extent (its ring tier or its pinned tier): the
       bound is the image's, since this boot may have taken the image from a smaller region.
       Every part's full extent is checked, including a cold part that is its pool alone. */
    size_t pool_len = (size_t)rc->pool_words * 2;
    if (img_part_range_bad((size_t)rc->hot_off, (size_t)rc->hot_words + (flat ? pool_len : 0),
                           img_ring, img_usable))
        IMG_OUT(4);
    if (!flat && (rc->cold_off == ~0u ||
                  img_part_range_bad((size_t)rc->cold_off, (size_t)rc->cold_words + pool_len,
                                     img_ring, img_usable)))
        IMG_OUT(5);
    /* A trampoline sits wholly before the block that named it, in the region. */
    size_t tramp_words = hv_chunk_tramp_count();
    if (rc->tramp_off != ~0u) {
        if (img_part_range_bad((size_t)rc->tramp_off, tramp_words, img_ring, img_usable)) IMG_OUT(6);
        size_t tend = (size_t)rc->tramp_off + tramp_words;
        if (tend > (size_t)rc->hot_off &&
            (rc->cold_off == ~0u || tend > (size_t)rc->cold_off))
            IMG_OUT(6);
    }
    /* The pool sits at an 8-byte boundary in the emitter's layout; anything else is not one of ours. */
    size_t pool_at = flat ? (size_t)rc->hot_off + rc->hot_words : (size_t)rc->cold_off + rc->cold_words;
    if (rc->pool_words && (pool_at & 1u)) IMG_OUT(7);
    /* The slide: this boot's anchor for the mapping less the one the plan was recorded under.
       A user mapping that moved has no record of where to: the block's key is its own VA, so
       only a mapping at the same VA restores. The slide comes first because everything after
       it is checked at the va the block runs at this boot, not at the va it ran at last boot. */
    uint64_t probe = (rc->flags & HV_BLOCK_EL1) ? m->text_anchor : hv_map_anchor_lookup(m, rc->va, 1);
    if (!(rc->flags & HV_BLOCK_EL1) && probe != rc->anchor) IMG_OUT(11);
    int64_t slide = probe && rc->anchor ? (int64_t)(probe - rc->anchor) : 0;
    /* The bytes the block was made from must still be the guest's bytes at the va it runs at,
       walked through this boot's tables: a previous boot's physical address is not this boot's
       (the RAM file is rebuilt and iBoot lays the kernel at a different physical offset every
       boot, moved by the device tree's length), and a mapping that slid does not hold the block
       at the recorded address either. The 2026-01-01 log: a boot that could have restored
       820238 blocks restored 1 -- every check ran at the previous boot's pa, before the slide
       was even known. A page xnu has aged (its access flag clear) or that only permits other
       rights is still the same mapping; only an unmapped one is stale. */
    uint64_t va_check = (uint64_t)((int64_t)rc->va + slide);
    HvWalk w;
    hv_mmu_walk(cpu, va_check, HV_ACC_READ, (rc->flags & HV_BLOCK_EL1) ? 1 : 0, &w);
    /* A fault of 8-15 is an access or permission fault: the page is mapped, only gated. */
    int mapped = w.fsc == 0 || (w.fsc >= 8 && w.fsc <= 15);
    uint64_t pa_now = mapped ? w.pa : 0;
    if (!mapped) {
        if (getenv("HV_JIT_IMAGE_DEBUG"))
            fprintf(stderr, "jit image: check va %llx ninsns %u: this boot has no mapping for it (fsc %u)\n",
                    (unsigned long long)va_check, ninsns, w.fsc);
        IMG_OUT(10);
    }
    /* The page must sit in a region this machine has, and hold the bytes. */
    HvRam *ram = hv_ram_lookup(m, pa_now);
    if (!ram) IMG_OUT(8);
    uint64_t pg = (pa_now - ram->pa) >> HV_TLB_PAGE_BITS;
    if (pg >= ((size_t)1 << ram->pages_log2)) IMG_OUT(9);
    const uint32_t *guest = hv_phys_ptr(m, pa_now, (size_t)ninsns * 4);
    if (!guest || hv_trans_cache_hash(guest, (size_t)ninsns * 4) != rc->hash) {
        if (getenv("HV_JIT_IMAGE_DEBUG"))
            fprintf(stderr, "jit image: check va %llx pa %llx ninsns %u: guest %p hash %llx want %llx\n",
                    (unsigned long long)va_check, (unsigned long long)pa_now, ninsns, (const void *)guest,
                    guest ? (unsigned long long)hv_trans_cache_hash(guest, (size_t)ninsns * 4) : 0ull,
                    (unsigned long long)rc->hash);
        IMG_OUT(10);
    }
    *pa_out = pa_now;
    /* The pool's kinds must all be ones this build moves. */
    if (restore_pool(m, BLOB_VALS(rc, blob), BLOB_KINDS(rc, blob), rc->pool_words, (uint64_t)slide,
                     rc->pa, pa_now) != 0) IMG_OUT(12);
    /* The sites: each a word of one part (a branch) and, when it has one, a conditional branch
       that retargets, and a stub inside the part's words. A record that does not fit is the plan
       replay's to place instead. */
    const unsigned char *sites = BLOB_SITES(rc, blob);
    for (uint32_t k = 0; k < rc->nsite; k++) {
        ImgSite s;
        memcpy(&s, sites + (size_t)k * 32, sizeof s);
        uint32_t word = get_u32(sites + (size_t)k * 32 + 24), cond = get_u32(sites + (size_t)k * 32 + 28);
        uint32_t code_words = (flat || !s.cold) ? rc->hot_words : rc->cold_words;
        uint32_t stub_words = (flat || !s.stub_cold) ? rc->hot_words : rc->cold_words;
        if (s.slot == HV_TC_SITE_UNIT) {
            if (s.at >= code_words || !hv_site_is_branch(&word)) IMG_OUT(13);
            continue;
        }
        int bad = s.at >= code_words || stub_words < 3u || s.stub > stub_words - 3u ||
                  (s.has_cond && s.cond_at >= rc->hot_words);
        if (!bad) bad = !hv_site_is_branch(&word);
        uint32_t cand = cond;
        if (!bad && s.has_cond) bad = !hv_branch_retarget(&cand, 0);
        if (bad) {
            if (getenv("HV_JIT_IMAGE_DEBUG"))
                fprintf(stderr, "jit image: site %u: slot %x at %u cold %u stub %u stubcold %u cond %u has %u "
                                "code_words %u stub_words %u word %08x condword %08x target %llx\n",
                        k, s.slot, s.at, s.cold, s.stub, s.stub_cold, s.cond_at, s.has_cond,
                        code_words, stub_words, word, cond, (unsigned long long)s.target);
            IMG_OUT(14);
        }
    }
    return slide;
}

static int img_tramp_cmp(const void *a, const void *b) {
    const ImgRec *const *x = a, *const *y = b;
    /* ~0 (no trampoline) sorts last, so the distinct bases come first. */
    if ((*x)->tramp_off == (*y)->tramp_off) return 0;
    if ((*y)->tramp_off == ~0u) return -1;
    if ((*x)->tramp_off == ~0u) return 1;
    return (*x)->tramp_off < (*y)->tramp_off ? -1 : 1;
}

/* The same check, saying which one refused a record when HV_JIT_IMAGE_DEBUG is set. */
static int64_t restore_check(HvMachine *m, HvCpu *cpu, const ImgRec *rc, const unsigned char *blob,
                             uint64_t *pa_out, size_t img_usable, size_t img_ring) {
    int64_t r = restore_check_real(m, cpu, rc, blob, pa_out, img_usable, img_ring);
    if (r < 0 && getenv("HV_JIT_IMAGE_DEBUG"))
        fprintf(stderr, "jit image: record va %llx pa %llx refused (why %d: hot %u at %u, cold %u at %u, %u sites, %u rels, tramp %x)\n",
                (unsigned long long)rc->va, (unsigned long long)rc->pa, img_why, rc->hot_words, rc->hot_off,
                rc->cold_words, rc->cold_off, rc->nsite, rc->nrel, rc->tramp_off);
    return r;
}

/* The image's own geometry, from its head: the usable extent it was written under (the limit or
   the whole region), its ring tier and pinned tier, and its segment tiling. */
typedef struct {
    size_t usable, ring, pin;
    uint32_t seg_words, nseg;
} ImgGeom;

static void img_geometry(const unsigned char *map, ImgGeom *g) {
    uint64_t cap = get_u32(map + 64), limit = get_u64(map + 56);
    g->usable = limit && limit < cap ? (size_t)limit : (size_t)cap;
    g->pin = get_u32(map + 76);
    g->ring = g->usable > g->pin ? g->usable - g->pin : 0;
    g->seg_words = get_u32(map + 68);
    g->nseg = get_u32(map + 72);
}

/* The region the image was written for must be one this boot can take. The image's segment
   tiling is adopted when it differs -- a record's words sit at addresses in it (physical segment
   slots), and the map, stamps and epochs beside them are its state -- so a bigger budget, whose
   segments size differently, takes an image from a smaller one (the 2026-01-01 log's 768 MB boot
   refusing the 1024 MB boot's next start). What cannot be taken is refused whole: a usable
   extent larger than this boot's (its offsets would not fit), a pinned tier of another size
   (its records move as a whole, and one of them may be none this boot), or a tiling that is not
   a tiling. */
static int geometry_mismatch(HvMachine *m, const unsigned char *map, ImgGeom *img) {
    const HvJitRegion *r = &m->jit;
    img_geometry(map, img);
    size_t ring = hv_jit_ring_words(r), pin = hv_jit_pin_words(r);
    if (img->nseg > HV_JIT_MAX_SEGS || (img->nseg && img->seg_words < 2048u) ||
        (!img->nseg && img->seg_words) ||
        (img->pin ? img->pin != pin || img->usable > ring + pin : img->usable > ring))
        return 1;
    uint64_t used = get_u64(map + 32), end = get_u64(map + 40), pin_used = get_u64(map + 48);
    return used > img->ring || end > img->ring || pin_used > img->pin;
}

/* -- User blocks kept for restore when their mapping appears -- */

/* The records of a boot image that are user code and were not mapped yet when the image was
   restored: an app starts later, so its pages hold none of last boot's bytes at the text anchor
   or the dyld shared cache's flush. The image stays mapped, its placed words stay at the offsets
   the image gave them, and each pending record is filed under (in-page offset, flags, first-words
   fingerprint): when the block is first looked up its bytes match the record and its native
   words are written back in place, rather than replaying the plan. */
typedef struct {
    unsigned char *map;
    size_t len, data_len, img_usable, img_ring;
    uint32_t shift_by, seg_words, nseg;
    size_t ring_words, pin_words;
    uint32_t jit_gen;
    uint32_t epoch[HV_JIT_MAX_SEGS];
    ImgRec *recs;
    size_t nrec;
    uint8_t *pending;
    uint32_t *head;
    size_t head_size;
    uint32_t *next;
    size_t pending_count;
} ImgUserCtx;

void hv_jit_image_free(HvMachine *m) {
    if (!m || !m->image_user) return;
    ImgUserCtx *ctx = m->image_user;
    m->image_user = NULL;
    if (ctx->map) munmap(ctx->map, ctx->len);
    free(ctx->recs);
    free(ctx->pending);
    free(ctx->head);
    free(ctx->next);
    free(ctx);
}

static uint64_t img_content_key(uint64_t va, uint32_t flags, uint32_t fp) {
    uint64_t off = va & ((1ull << HV_TLB_PAGE_BITS) - 1u);
    uint64_t k = (off >> 2) * UINT64_C(0x9e3779b97f4a7c15) ^ (uint64_t)flags * UINT64_C(0x165667b19e3779f9);
    k ^= k >> 29;
    if (fp) k ^= (uint64_t)fp * UINT64_C(0x9e3779b97f4a7c15);
    return k;
}

/* A user record with no mapping yet at this restore: why 11 is the anchor check (the old VA is
   not in today's anchored mappings), why 10 is the walk/hash check (the old VA is unmapped, or
   something else sits there now). Either can match once the app is running. */
static int img_user_pending_why(int why) {
    return why == 10 || why == 11;
}

/* Takes ownership of map and recs when it returns >0 (pending records exist). Returns 0 when no
   user record is pending (caller still owns map and recs), -1 on allocation failure. */
static int img_user_ctx_build(HvMachine *m, unsigned char *map, size_t len, ImgRec *recs, size_t nrec,
                              const int64_t *slides, const uint8_t *whys, const ImgGeom *img,
                              size_t shift_by, size_t data_len) {
    size_t np = 0;
    for (size_t i = 0; i < nrec; i++)
        if (!(recs[i].flags & HV_BLOCK_EL1) && slides[i] < 0 && img_user_pending_why(whys[i])) np++;
    if (!np) return 0;
    ImgUserCtx *ctx = calloc(1, sizeof *ctx);
    uint8_t *pending = calloc(nrec ? nrec : 1, 1);
    uint32_t *next = calloc(nrec ? nrec : 1, sizeof *next);
    size_t hs = 64;
    while (hs < np * 2) hs <<= 1;
    uint32_t *head = calloc(hs, sizeof *head);
    if (!ctx || !pending || !next || !head) {
        free(ctx); free(pending); free(next); free(head);
        return -1;
    }
    ctx->map = map; ctx->len = len; ctx->recs = recs; ctx->nrec = nrec;
    ctx->pending = pending; ctx->head = head; ctx->head_size = hs; ctx->next = next;
    ctx->data_len = data_len;
    ctx->img_usable = img->usable;
    ctx->img_ring = img->ring;
    ctx->shift_by = (uint32_t)shift_by;
    ctx->seg_words = (uint32_t)m->jit.seg_words;
    ctx->nseg = m->jit.nseg;
    ctx->ring_words = hv_jit_ring_words(&m->jit);
    ctx->pin_words = hv_jit_pin_words(&m->jit);
    ctx->jit_gen = (uint32_t)m->jit_gen;
    for (uint32_t k = 0; k < HV_JIT_MAX_SEGS; k++) ctx->epoch[k] = m->jit.seg_epoch[k];
    for (size_t i = 0; i < nrec; i++) {
        if (!(recs[i].flags & HV_BLOCK_EL1) && slides[i] < 0 && img_user_pending_why(whys[i])) {
            pending[i] = 1;
            size_t slot = (size_t)(img_content_key(recs[i].va, recs[i].flags, recs[i].fp) & (hs - 1));
            next[i] = head[slot];
            head[slot] = (uint32_t)i + 1u;
            ctx->pending_count++;
        }
    }
    m->image_user = ctx;
    return (int)ctx->pending_count;
}

int hv_jit_image_restore(HvMachine *m, HvCpu *cpu, const char *path, uint64_t fingerprint) {
    if (!m) return -1;
    hv_jit_image_free(m); /* a previous pass's pending records give way to this pass's */
    if (!cpu || !path || !*path) return -1;
    HvJitRegion *r = &m->jit;
    if (!r->base || !r->capacity) return -1;
    uint64_t t0 = mach_absolute_time();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)(IMG_HEAD + IMG_REC)) { close(fd); return -1; }
    size_t len = (size_t)st.st_size;
    unsigned char *map = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return -1;
    int failed = 1;
    int said_nothing = 0;
    const char *why = "refused";
    size_t nrec = 0, nslotless = 0;
    ImgRec *recs = NULL;
    int64_t *slides = NULL;
    ImgRec **order = NULL;
    uint64_t *pas = NULL;
    uint8_t *whys = NULL;
    size_t pending = 0;
    do {
        if (get_u32(map + 0) != IMG_MAGIC || get_u32(map + 4) != IMG_VERSION) { why = "not an image"; break; }
        if (get_u64(map + 8) != fingerprint) { why = "another build's, another settings set's or another guest's"; break; }
        uint64_t nrec64 = get_u64(map + 16), data_len = get_u64(map + 24);
        ImgGeom img;
        if (geometry_mismatch(m, map, &img)) { why = "a region this boot cannot take (bigger, or another pinned tier)"; break; }
        /* The image's ring tier and this boot's: a pinned tier's records move from the one to the
           other as a whole (every word of a record shifts by the same amount, so the PC-relative
           branches within it are as they were), and the ring tier's stay where they are. */
        size_t img_ring = img.ring;
        size_t shift_by = img_ring < hv_jit_ring_words(r) ? hv_jit_ring_words(r) - img_ring : 0;
        if (nrec64 > (1u << 23) || IMG_HEAD + data_len + nrec64 * IMG_REC != len) { why = "short or torn"; break; }
        nrec = (size_t)nrec64;
        recs = malloc(nrec * sizeof *recs);
        slides = malloc(nrec * sizeof *slides);
        order = malloc(nrec * sizeof *order);
        pas = malloc(nrec * sizeof *pas);
        whys = calloc(nrec ? nrec : 1, 1);
        if (!recs || !slides || !order || !pas || !whys) { why = "out of memory"; break; }
        const unsigned char *recbytes = map + IMG_HEAD + data_len;
        uint64_t used64 = get_u64(map + 32);
        uint64_t pin_used64 = get_u64(map + 48);
        int wrapped = (int)get_u32(map + 80);
        size_t nsites = 0;
        int recs_ok = 1;
        for (size_t i = 0; i < nrec; i++) {
            const unsigned char *rb = recbytes + i * IMG_REC;
            ImgRec *rc = &recs[i];
            rc->va = get_u64(rb + 0);
            rc->pa = get_u64(rb + 8);
            rc->hash = get_u64(rb + 16);
            rc->anchor = get_u64(rb + 24);
            rc->sum = get_u64(rb + 32);
            rc->flags = get_u32(rb + 40);
            rc->hot_off = get_u32(rb + 44);
            rc->cold_off = get_u32(rb + 48);
            rc->data_off = get_u32(rb + 52);
            rc->hot_words = get_u32(rb + 56);
            rc->cold_words = get_u32(rb + 60);
            rc->pool_words = get_u32(rb + 64);
            rc->nsite = get_u32(rb + 68);
            rc->nrel = get_u32(rb + 72);
            rc->tramp_off = get_u32(rb + 76);
            rc->misc = get_u32(rb + 80);
            rc->fp = get_u32(rb + 84);
            size_t blob = (size_t)rc->hot_words * 4 + (size_t)rc->cold_words * 4 + (size_t)rc->pool_words * 9 +
                          (size_t)rc->nsite * 32 + (size_t)rc->nrel * 6;
            if ((size_t)rc->data_off + blob > data_len) {
                if (getenv("HV_JIT_IMAGE_DEBUG"))
                    fprintf(stderr, "jit image: record %zu va %llx: data_off %u blob %zu data_len %llu "
                                    "(hot %u at %u, cold %u at %u, pool %u, sites %u, rels %u)\n",
                            i, (unsigned long long)rc->va, rc->data_off, blob, (unsigned long long)data_len,
                            rc->hot_words, rc->hot_off, rc->cold_words, rc->cold_off,
                            rc->pool_words, rc->nsite, rc->nrel);
                recs_ok = 0;
                break;
            }
            /* An unwrapped ring has no code past the writer's position in the ring tier, and the
               pinned tier none past its own cursor (the head's pin_used, +48): a record beyond
               its tier's bound is not one of ours, and the pinned bound holds even when wrapped.
               The tiers are the image's own: a boot with a bigger ring takes an image whose pinned
               tier sits lower. Every part's full extent is checked, including a cold part whose
               words are its pool alone. */
            int flat = (rc->misc >> 16) & 1u;
            size_t pool_len = (size_t)rc->pool_words * 2;
            int bad = img_snap_range_bad(rc->hot_off, (size_t)rc->hot_words + (flat ? pool_len : 0),
                                         img.ring, img.usable, used64, pin_used64, wrapped);
            if (!bad && !flat && (rc->cold_words || rc->pool_words))
                bad = rc->cold_off == ~0u ||
                      img_snap_range_bad(rc->cold_off, (size_t)rc->cold_words + pool_len,
                                         img.ring, img.usable, used64, pin_used64, wrapped);
            if (!bad && rc->tramp_off != ~0u)
                bad = img_snap_range_bad(rc->tramp_off, hv_chunk_tramp_count(),
                                         img.ring, img.usable, used64, pin_used64, wrapped);
            if (bad) { recs_ok = 0; break; }
            nsites += rc->nsite;
            order[i] = rc;
        }
        if (!recs_ok) { why = "a record names bytes outside the file"; break; }
        /* Which records can go back, before anything is written: a boot that can restore nothing
           keeps the region as the flush left it. */
        size_t nrestore = 0;
        for (size_t i = 0; i < nrec; i++) {
            slides[i] = restore_check(m, cpu, &recs[i], map + IMG_HEAD + recs[i].data_off, &pas[i], img.usable, img.ring);
            whys[i] = (uint8_t)img_why;
            if (slides[i] >= 0) nrestore++;
            else if (!(recs[i].flags & HV_BLOCK_EL1) && img_user_pending_why(img_why)) pending++;
        }
        if (!nrestore && !pending) { said_nothing = 1; failed = 0; why = "nothing restorable (pages moved on, or no anchor yet)"; break; }
        if (restore_scratch(nrec, nsites) != 0) { why = "out of memory"; break; }
        /* The ring as the recording boot left it: the writer's position, the oldest code kept, the
           segments' map, epochs and stamps. From here reservations continue after the extent.
           The image's segment tiling is this boot's now when it differs: the records' offsets are
           addresses in it, and a boot whose own tiling differs (a bigger region sizes its
           segments differently) runs the image's until the next flush re-rings it. */
        r->used = get_u64(map + 32);
        r->end = get_u64(map + 40);
        r->pin_used = get_u64(map + 48);
        r->wrapped = (int)get_u32(map + 80);
        r->too_big = (int)get_u32(map + 84);
        r->use_clock = get_u32(map + 88);
        r->evict_seq = get_u32(map + 92);
        r->fill_seg = get_u32(map + 96);
        memcpy(r->seg_map, map + 104, sizeof r->seg_map);
        memcpy(r->seg_used, map + 168, sizeof r->seg_used);
        memcpy(r->seg_epoch, map + 424, sizeof r->seg_epoch);
        if ((uint32_t)r->seg_words != img.seg_words || r->nseg != img.nseg) {
            r->seg_words = img.seg_words;
            r->nseg = img.nseg;
            for (uint32_t k = img.nseg; k < HV_JIT_MAX_SEGS; k++) { /* past the image's slots: fresh, never named */
                r->seg_map[k] = (uint8_t)k;
                r->seg_used[k] = 0;
            }
        }
        for (uint32_t k = 0; k < HV_JIT_MAX_SEGS; k++)
            if (r->seg_map[k] >= r->nseg) r->seg_map[k] = (uint8_t)k; /* a damaged map names nothing */
        hv_jit_write_open(r);
        /* The chunk trampolines: the word offset each block's own branches name, deduplicated.
           A chunk whose blocks all keep their loader branches (the common case) is covered by
           any one of them; a chunk none of whose blocks branches to a loader names none, and
           nothing in it reaches the trampoline. A pinned tier's trampoline is written at the
           tier's place in this boot (the shift below). */
        {
            size_t norder = 0;
            for (size_t i = 0; i < nrec; i++)
                if (slides[i] >= 0) order[norder++] = &recs[i];
            qsort(order, norder, sizeof *order, img_tramp_cmp);
            uint32_t last = ~0u;
            for (size_t i = 0; i < norder; i++) {
                const ImgRec *rc = order[i];
                if (rc->tramp_off == ~0u || rc->tramp_off == last) continue;
                uint32_t at = rc->tramp_off >= img_ring ? rc->tramp_off + (uint32_t)shift_by : rc->tramp_off;
                img_write(r, at, hv_chunk_tramp(), hv_chunk_tramp_count() * 4);
                last = rc->tramp_off;
            }
        }
        /* The blocks: bytes where they were, pool and stubs as this boot needs them, then published. */
        size_t npublished = 0;
        for (size_t i = 0; i < nrec; i++) {
            const ImgRec *rc = &recs[i];
            if (slides[i] < 0) continue;
            uint64_t slide = (uint64_t)slides[i];
            int flat = (rc->misc >> 16) & 1u;
            uint32_t maker = rc->misc & 0xffu, ninsns = (rc->misc >> 8) & 0xffu;
            const unsigned char *blob = map + IMG_HEAD + rc->data_off;
            const unsigned char *sites = BLOB_SITES(rc, blob);
            uint64_t va2 = rc->va + slide;
            /* This boot's physical address for the block: walked at validation, one walk per
               record, used by the key and the block's own pa below. */
            uint64_t pa = pas[i];
            /* Where the record's words go in this boot: a pinned tier's record moves as a whole
               to this boot's tier -- every part (hot, cold, its chunk trampoline) by the same
               amount, so the PC-relative branches within it keep their reach -- and a ring
               tier's record stays where it was. The shifted copy is what the writes, the rel
               patches and the block's own record use. */
            ImgRec g = *rc;
            if (rc->hot_off >= img_ring) g.hot_off = rc->hot_off + (uint32_t)shift_by;
            if (rc->cold_off != ~0u && rc->cold_off >= img_ring) g.cold_off = rc->cold_off + (uint32_t)shift_by;
            if (rc->tramp_off != ~0u && rc->tramp_off >= img_ring) g.tramp_off = rc->tramp_off + (uint32_t)shift_by;
            /* The exits' slots first: a stub without one to name is an exit that leaves to
               nowhere, so a block that cannot take its slots is left out entirely. */
            size_t site_base = R.site_slots_len;
            int noslot = 0;
            for (uint32_t k = 0; k < rc->nsite && !noslot; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                uint32_t slot = ~0u;
                if (s.slot != HV_TC_SITE_UNIT) {
                    slot = hv_translate_take_slot(m);
                    if (slot == ~0u) noslot = 1;
                }
                if (R.site_slots_len < R.site_slots_cap) R.site_slots[R.site_slots_len++] = slot;
                else noslot = 1;
            }
            if (noslot) { restore_slots_release(m, site_base); nslotless++; continue; }
            R.site_base[i] = site_base;
            /* The words: hot and cold as placed, the pool rebuilt (its patched entries last), the
               sites back to their pre-patch words, the stubs naming this boot's slots. */
            img_write(r, g.hot_off, blob, (size_t)rc->hot_words * 4);
            if (rc->cold_words) img_write(r, g.cold_off, blob + (size_t)rc->hot_words * 4, (size_t)rc->cold_words * 4);
            restore_pool(m, BLOB_VALS(rc, blob), BLOB_KINDS(rc, blob), rc->pool_words, slide, rc->pa, pa);
            const unsigned char *rel = sites + (size_t)rc->nsite * 32;
            for (uint32_t k = 0; k < rc->nrel; k++) {
                HvTransCacheRel r = img_rel_get(rel, k);
                if (r.from_cold != 2 || r.at >= rc->pool_words) continue; /* REL_POOL_PATCH */
                R.pool[r.at] = (R.pool[r.at] & ~0xffffffffull) | (uint64_t)(g.hot_off + r.target);
            }
            size_t pool_at = flat ? (size_t)g.hot_off + rc->hot_words : (size_t)g.cold_off + rc->cold_words;
            if (rc->pool_words) img_write(r, (uint32_t)pool_at, R.pool, (size_t)rc->pool_words * 8);
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                uint32_t word = get_u32(sites + (size_t)k * 32 + 24), cond = get_u32(sites + (size_t)k * 32 + 28);
                uint32_t dest = (!flat && s.cold ? g.cold_off : g.hot_off) + s.at;
                /* The site's word as an unchained placement leaves it: a B to its stub -- the
                   rel list's branch when it crosses the parts, the plan's own word when it does
                   not (the plan's is the pre-patch placeholder, and the image's is whatever chain
                   the recording boot had made). The chain pass below writes the chained form. */
                const unsigned char *rel = sites + (size_t)rc->nsite * 32;
                uint32_t placed = rel_placed(&g, rel, rc->nrel, !flat && s.cold, s.at, word);
                if (getenv("HV_JIT_IMAGE_DEBUG"))
                    fprintf(stderr, "jit image: site write: block hot %u cold %u: site %u slot %x at %u cold %u -> word %u = %08x (cond %08x at %u)\n",
                            g.hot_off, g.cold_off, k, s.slot, s.at, s.cold, dest, placed, cond, s.cond_at);
                img_write(r, dest, &placed, 4);
                if (s.has_cond) {
                    uint32_t cplaced = rel_placed(&g, rel, rc->nrel, 0, s.cond_at, cond);
                    img_write(r, g.hot_off + s.cond_at, &cplaced, 4);
                }
                if (s.slot == HV_TC_SITE_UNIT) continue;
                uint32_t slot = R.site_slots[R.site_base[i] + k];
                img_write(r, (!flat && s.stub_cold ? g.cold_off : g.hot_off) + s.stub + 2, &slot, 4);
            }
            /* The block, under the key this boot looks it up by: the slid VA, this boot's
               physical address for it, the page's generation now, and the sums HV_REVIVE
               compares. */
            HvRam *ram = hv_ram_lookup(m, pa);
            uint64_t pg = (pa - ram->pa) >> HV_TLB_PAGE_BITS;
            uint32_t gen = __atomic_load_n(&ram->page_gen[pg], __ATOMIC_SEQ_CST);
            uint32_t hh = hv_block_hash(va2, pa, rc->flags);
            if (hv_block_find(m, hh, va2, pa, rc->flags, gen)) { restore_slots_release(m, site_base); continue; }
            uint32_t seg = hv_jit_seg_of(m, r->base + g.hot_off);
            uint32_t tc = m->seg_chunk_tail[seg];
            if ((tc == ~0u || m->chunk_len[tc] >= m->block_chunk) && m->free_chunk_head == ~0u) {
                restore_slots_release(m, site_base); /* no room for the record: the code stays where it is */
                continue;
            }
            HvBlock *dst = hv_alloc_block_in_seg(m, seg);
            if (!dst) { restore_slots_release(m, site_base); continue; }
            uint64_t sum = 0;
            if (hv_knob[HV_K_REVIVE]) {
                const uint32_t *guest = hv_phys_ptr(m, pa, (size_t)ninsns * 4);
                if (guest)
                    for (uint32_t k = 0; k < ninsns; k++) sum = (sum ^ guest[k]) * UINT64_C(0x100000001b3);
                sum = sum ? sum : 1;
            }
            *dst = (HvBlock){ .va = va2, .pa = pa, .code = r->base + g.hot_off, .ram = ram,
                              .gen = gen, .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST),
                              .flags = (uint16_t)rc->flags, .ninsns = (uint8_t)ninsns, .maker = (uint8_t)maker,
                              .sum_lo = (uint32_t)sum, .sum_hi = (uint32_t)(sum >> 32) };
            m->block_cold[dst - m->blocks] = flat ? ~0u : g.cold_off;
            hv_seg_space_note(m, dst->code, ~0ull); /* a restored block's space is not recorded: its segment stays LRU's */
            m->nblocks++;
            m->stats.translations++;
            m->stats.image_blocks++;
            npublished++;
            m->stats.image_words += rc->hot_words + rc->cold_words + rc->pool_words * 2;
            dst->next = m->hash[hh];
            if (dst->next) dst->next->hash_prev = (uint32_t)(dst - m->blocks) + 1;
            __atomic_store_n(&m->hash[hh], dst, __ATOMIC_RELEASE);
            R.pub[i] = dst;
            /* The slots' side state as placement's commit: the exits' targets for the chain pass,
               the cross-page addends, and the segment's list of its own exits' slots. */
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                if (s.slot == HV_TC_SITE_UNIT) continue;
                uint32_t slot = R.site_slots[R.site_base[i] + k];
                uint64_t target = s.target + slide;
                m->slots[slot] = 0;
                hv_slot_target_set(m, slot, target);
                m->slot_xa[slot] = 0;
                m->slot_xpa[slot] = 0;
                m->slot_xnext[slot] = 0;
                m->slot_xprev[slot] = 0;
                m->slot_tseg[slot] = 0;
                m->slot_site[slot] = hv_slot_enc(m, (flat || !s.cold ? r->base + g.hot_off : r->base + g.cold_off) + s.at);
                m->slot_stub[slot] = hv_slot_enc(m, (flat || !s.stub_cold ? r->base + g.hot_off : r->base + g.cold_off) + s.stub);
                m->slot_cond[slot] = s.has_cond ? hv_slot_enc(m, r->base + g.hot_off + s.cond_at) : 0u;
                if ((target & ~((1ull << HV_TLB_PAGE_BITS) - 1)) != (va2 & ~((1ull << HV_TLB_PAGE_BITS) - 1))) {
                    uint64_t xa = hv_translate_cross_addend(m, rc->flags, target);
                    m->slot_xa[slot] = xa ? xa : 1u; /* 1: no addend known; chain() takes it as none */
                }
                uint32_t cap = m->seg_slots_cap[seg];
                if (m->seg_slots_len[seg] + 1 > cap) {
                    uint32_t want = cap ? cap * 2u : 4096u;
                    uint32_t *arr = realloc(m->seg_slots[seg], (size_t)want * sizeof *arr);
                    if (!arr) continue; /* the slot works, but the eviction will not hear of it: rare, and a flush resets */
                    m->seg_slots[seg] = arr;
                    m->seg_slots_cap[seg] = want;
                }
                m->seg_slots[seg][m->seg_slots_len[seg]++] = slot;
            }
            /* The page: marked as code before anything else reads it, its write protection carried
               into every CPU's TLB, its 256-byte parts noted for the SMC check. */
            int newp = !__atomic_load_n(&ram->code_pages[pg], __ATOMIC_RELAXED);
            if (newp) {
                __atomic_store_n(&ram->code_pages[pg], 1, __ATOMIC_SEQ_CST);
                if (ram->code_hash) hv_code_check_note(ram, pg);
                for (int i2 = 0; i2 < m->ncpus; i2++)
                    if (m->cpus[i2]) hv_tlb_protect_code_page(m->cpus[i2], ram, pg);
            }
            __atomic_or_fetch(&ram->smc[pg].mask,
                              hv_code_bits((pa - ram->pa) & ((1ull << HV_TLB_PAGE_BITS) - 1),
                                           4ull * (ninsns ? ninsns : 1)),
                              __ATOMIC_SEQ_CST);
        }
        size_t nopublish = nrestore - npublished - nslotless;
        /* The chains: same-page exits to blocks that are here now, and the page units' links, as
           placement chains them. A site whose target is not here keeps its pre-patch word (the
           stub, or the unit link's fallback), which is where an unchained exit already goes. */
        for (size_t i = 0; i < nrec; i++) {
            const ImgRec *rc = &recs[i];
            HvBlock *b = R.pub[i];
            if (!b) continue;
            uint64_t slide = (uint64_t)slides[i];
            const unsigned char *sites = BLOB_SITES(rc, map + IMG_HEAD + rc->data_off);
            int flat = (rc->misc >> 16) & 1u;
            /* The same shifted parts the words were written at (a pinned tier's record moved). */
            ImgRec g = *rc;
            if (rc->hot_off >= img_ring) g.hot_off = rc->hot_off + (uint32_t)shift_by;
            if (rc->cold_off != ~0u && rc->cold_off >= img_ring) g.cold_off = rc->cold_off + (uint32_t)shift_by;
            int src_pinned = hv_jit_seg_of(m, b->code) == HV_JIT_PIN_SEG;
            const uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                uint64_t t = s.target + slide;
                uint32_t at = (!flat && s.cold ? g.cold_off : g.hot_off) + s.at;
                uint32_t *word = r->base + at;
                if (s.slot == HV_TC_SITE_UNIT) {
                    /* A unit link: a plain B to a target of the link's own segment (a link across
                       segments outlives the target's code when the ring takes it back), in B's reach. */
                    uint64_t tpa = (b->pa & ~page_mask) | (t & page_mask);
                    HvBlock *tb = hv_block_find(m, hv_block_hash(t, tpa, b->flags), t, tpa, b->flags, b->gen);
                    if (!tb || !tb->code) continue;
                    if (hv_jit_seg_of(m, tb->code) != hv_jit_seg_of(m, word)) { m->stats.unit_links_skipped++; continue; }
                    int64_t off = tb->code - word;
                    if (off < -(1 << 25) || off >= (1 << 25)) continue;
                    uint32_t insn = 0x14000000u | (uint32_t)(off & 0x3ffffff);
                    img_write(r, at, &insn, 4);
                    m->stats.unit_links++;
                    continue;
                }
                uint32_t slot = R.site_slots[R.site_base[i] + k];
                if (m->slot_xa[slot] || s.flags != b->flags || t == m->stop_pc || t == m->stop_pc2) {
                    if (getenv("HV_JIT_IMAGE_DEBUG"))
                        fprintf(stderr, "jit image: chain skip: block hot %u site %u slot %u xa %llx flags %x/%x t %llx stop %llx\n",
                                g.hot_off, k, slot, (unsigned long long)m->slot_xa[slot], s.flags, b->flags,
                                (unsigned long long)t, (unsigned long long)m->stop_pc);
                    continue;
                }
                const uint32_t *code = NULL;
                if (t == b->va) code = b->code;
                else {
                    uint64_t tpa = (b->pa & ~page_mask) | (t & page_mask);
                    HvBlock *tb = hv_block_find(m, hv_block_hash(t, tpa, b->flags), t, tpa, b->flags, b->gen);
                    if (tb && (tb->maker & 0x7fu) == (b->maker & 0x7fu) && tb->ram &&
                        __atomic_load_n(&tb->ram->page_gen[hv_block_pg(tb)], __ATOMIC_SEQ_CST) == tb->gen)
                        code = tb->code;
                    if (!code && getenv("HV_JIT_IMAGE_DEBUG"))
                        fprintf(stderr, "jit image: chain miss: block hot %u site %u t %llx tpa %llx: %s\n",
                                g.hot_off, k, (unsigned long long)t, (unsigned long long)tpa,
                                tb ? "another maker or a stale page" : "no block");
                    /* A pinned block's exit must not chain into a ring block (the ring segment
                       taken back would leave its B pointing into overwritten code). */
                    if (code && src_pinned && hv_jit_seg_of(m, code) != HV_JIT_PIN_SEG) code = NULL;
                }
                if (!code) continue;
                m->slots[slot] = hv_slot_enc(m, code);
                uint32_t tseg = hv_jit_seg_of(m, code);
                /* As chain() and placement: a direct B only to a target that cannot outlive the site
                   (the pinned tier, or the site's own segment); another segment's chain stays in the slot. */
                int may_patch = tseg == HV_JIT_PIN_SEG || hv_jit_seg_of(m, word) == tseg;
                int patched = 0;
                int64_t off = code - word;
                if (may_patch && off >= -(1 << 25) && off < (1 << 25)) {
                    uint32_t insn = 0x14000000u | (uint32_t)(off & 0x3ffffff);
                    img_write(r, at, &insn, 4);
                    m->stats.chained_early++;
                    patched = 1;
                }
                if (may_patch && s.has_cond) {
                    /* The conditional branch goes through the writable alias: hv_branch_retarget
                       stores through the pointer, and on iOS r->base is the executable mapping
                       (read-only), so a direct store there is a write permission fault inside the
                       JIT region -- the 2027-01-01 log's previous run died at the text anchor's
                       restore, right after "replayed at this boot's addresses", with
                       "esr 9200004f (data abort, lower EL, write, DFSC f) far 0x13cba8d20" inside
                       its 1 GB region (the pinned tier). Build the word in a local, then img_write. */
                    uint32_t *cond = r->base + g.hot_off + s.cond_at;
                    uint32_t insn = *cond;
                    if (hv_branch_retarget(&insn, code - cond)) {
                        img_write(r, g.hot_off + s.cond_at, &insn, 4);
                        m->stats.chained_early++;
                    }
                }
                hv_slot_target_insert(m, tseg, hv_jit_seg_of(m, b->code), slot, patched);
            }
        }
        hv_jit_write_close(r);
        /* One instruction-cache pass over what was written, not one a block: this is the placement
           cost the image takes away. A wrapped ring's records reach past the writer's position, so
           its whole ring extent is finished, not the cursor alone. */
        size_t ring_ext = r->wrapped ? (size_t)r->seg_words * r->nseg : r->used;
        if (ring_ext) hv_jit_finish(r, r->base, ring_ext);
        if (r->pin_used) hv_jit_finish(r, r->base + hv_jit_ring_words(r), r->pin_used);
        int kept = 0;
        if (pending)
            kept = img_user_ctx_build(m, map, len, recs, nrec, slides, whys, &img, shift_by, (size_t)data_len);
        if (kept > 0) { map = NULL; recs = NULL; } /* the pending context owns them now */
        size_t nkept = kept > 0 ? (size_t)kept : 0;
        size_t nstale = nrec - nrestore - nkept;
        uint64_t dt = mach_absolute_time() - t0;
        fprintf(stderr,
                "hengevm: jit image: restored %llu blocks (%zu left to their plans: %zu stale, %zu without slots, "
                "%zu without a record; %zu app records kept for their mappings) in %.1f ms; the ring resumes at %llu words\n",
                (unsigned long long)npublished,
                nstale + nslotless + nopublish,
                nstale, nslotless, nopublish,
                nkept,
                (double)dt / 24.0 / 1000.0, (unsigned long long)r->used);
        failed = 0;
        break;
    } while (0);
    if (failed)
        fprintf(stderr, "hengevm: jit image: %s %s\n", path, why);
    else if (said_nothing)
        fprintf(stderr, "hengevm: jit image: %s %s\n", path, why);
    hv_jit_write_close(r); /* nothing when the writes never opened: the helper is idempotent */
    restore_scratch_free();
    free(recs);
    free(slides);
    free(order);
    free(pas);
    free(whys);
    if (map) munmap(map, len);
    return failed ? -1 : 0;
}

/* -- Restore one app block when its bytes are looked up -- */

static int img_user_off_lost(const ImgUserCtx *ctx, HvMachine *m, uint32_t g_off) {
    const HvJitRegion *r = &m->jit;
    if ((size_t)g_off >= ctx->ring_words)
        return (size_t)g_off >= ctx->ring_words + ctx->pin_words;
    if (!r->seg_words) return 0;
    uint32_t seg = g_off / (uint32_t)r->seg_words;
    if (seg >= r->nseg) return 1;
    return __atomic_load_n(&r->seg_epoch[seg], __ATOMIC_RELAXED) != ctx->epoch[seg];
}

/* The shape checks restore_check_real makes for a record's own words and sites, without the
   page walk and hash (the lookup already has the bytes). Also rebuilds R.pool for writing. */
static int img_shape_ok(HvMachine *m, const ImgRec *rc, const unsigned char *blob, size_t img_usable,
                        size_t img_ring, uint64_t slide, uint64_t from_pa, uint64_t to_pa) {
    uint32_t ninsns = (rc->misc >> 8) & 0xffu;
    int flat = (rc->misc >> 16) & 1u;
    if (!ninsns || ninsns > HV_MAX_BLOCK_INSNS) return 0;
    if (rc->hot_words > HV_TRANS_CACHE_MAX_WORDS || rc->cold_words > HV_TRANS_CACHE_MAX_WORDS ||
        rc->pool_words > HV_TRANS_CACHE_MAX_POOL || rc->nsite > HV_TRANS_CACHE_MAX_SITES ||
        rc->nrel > HV_TRANS_CACHE_MAX_RELS)
        return 0;
    if (flat ? !rc->hot_words : rc->cold_off == ~0u) return 0;
    size_t pool_len = (size_t)rc->pool_words * 2;
    if (img_part_range_bad((size_t)rc->hot_off, (size_t)rc->hot_words + (flat ? pool_len : 0),
                           img_ring, img_usable))
        return 0;
    if (!flat && (rc->cold_off == ~0u ||
                  img_part_range_bad((size_t)rc->cold_off, (size_t)rc->cold_words + pool_len,
                                     img_ring, img_usable)))
        return 0;
    size_t tramp_words = hv_chunk_tramp_count();
    if (rc->tramp_off != ~0u) {
        if (img_part_range_bad((size_t)rc->tramp_off, tramp_words, img_ring, img_usable)) return 0;
        size_t tend = (size_t)rc->tramp_off + tramp_words;
        if (tend > (size_t)rc->hot_off &&
            (rc->cold_off == ~0u || tend > (size_t)rc->cold_off))
            return 0;
    }
    size_t pool_at = flat ? (size_t)rc->hot_off + rc->hot_words : (size_t)rc->cold_off + rc->cold_words;
    if (rc->pool_words && (pool_at & 1u)) return 0;
    if (restore_pool(m, BLOB_VALS(rc, blob), BLOB_KINDS(rc, blob), rc->pool_words, slide, from_pa, to_pa) != 0)
        return 0;
    const unsigned char *sites = BLOB_SITES(rc, blob);
    for (uint32_t k = 0; k < rc->nsite; k++) {
        ImgSite s;
        memcpy(&s, sites + (size_t)k * 32, sizeof s);
        uint32_t word = get_u32(sites + (size_t)k * 32 + 24), cond = get_u32(sites + (size_t)k * 32 + 28);
        uint32_t code_words = (flat || !s.cold) ? rc->hot_words : rc->cold_words;
        uint32_t stub_words = (flat || !s.stub_cold) ? rc->hot_words : rc->cold_words;
        if (s.slot == HV_TC_SITE_UNIT) {
            if (s.at >= code_words || !hv_site_is_branch(&word)) return 0;
            continue;
        }
        int bad = s.at >= code_words || stub_words < 3u || s.stub > stub_words - 3u ||
                  (s.has_cond && s.cond_at >= rc->hot_words);
        if (!bad) bad = !hv_site_is_branch(&word);
        uint32_t cand = cond;
        if (!bad && s.has_cond) bad = !hv_branch_retarget(&cand, 0);
        if (bad) return 0;
    }
    return 1;
}

static void img_release_slots(HvMachine *m, const uint32_t *slots, uint32_t n) {
    for (uint32_t k = 0; k < n; k++) {
        uint32_t idx = slots[k];
        if (idx == ~0u || idx >= m->max_slots) continue;
        __atomic_fetch_or(&m->free_bits[idx >> 6], UINT64_C(1) << (idx & 63), __ATOMIC_RELEASE);
        __atomic_fetch_add(&m->nslot_free, 1, __ATOMIC_RELEASE);
    }
}

static void img_patch_live(HvJitRegion *r, uint32_t off, uint32_t word) {
    uint32_t *p = r->base + off;
    hv_jit_write(r, p, &word, 4);
    hv_jit_finish_branch(r, p);
}

int hv_jit_image_user_restore(HvMachine *m, HvCpu *cpu, uint64_t va, uint64_t pa, uint32_t flags,
                              uint32_t gen, HvRam *ram, const uint32_t *code, uint32_t avail,
                              uint8_t maker, HvBlock **out) {
    if (out) *out = NULL;
    if (!m || !cpu || !ram || !code || !avail || (flags & HV_BLOCK_EL1)) return 0;
    HvJitRegion *r = &m->jit;
    const uint64_t page_mask = (1ull << HV_TLB_PAGE_BITS) - 1;
    uint32_t fp = hv_trans_cache_code_fp(code, avail);
    uint64_t key = img_content_key(va, flags, fp);
    hv_tr_lock(m, HV_TR_IMAGE);
    ImgUserCtx *ctx = m->image_user;
    int ret = 0;
    if (!ctx || !ctx->pending_count) {
        hv_tr_unlock(m);
        return 0;
    }
    if (__atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST) == ctx->jit_gen &&
        r->seg_words == ctx->seg_words && r->nseg == ctx->nseg &&
        hv_jit_ring_words(r) == ctx->ring_words && hv_jit_pin_words(r) == ctx->pin_words) {
        uint32_t head = ctx->head[key & (ctx->head_size - 1)];
        for (uint32_t walk = 0; walk < 128 && head; walk++) {
            uint32_t i = head - 1;
            head = ctx->next[i];
            if (!ctx->pending[i]) continue;
            ImgRec *rc = &ctx->recs[i];
            if (rc->flags != flags) continue;
            if ((rc->va & page_mask) != (va & page_mask)) continue;
            uint32_t ninsns = (rc->misc >> 8) & 0xffu;
            if (!ninsns || ninsns > avail || ninsns > HV_MAX_BLOCK_INSNS) {
                ctx->pending[i] = 0;
                ctx->pending_count--;
                continue;
            }
            if (hv_trans_cache_hash(code, (size_t)ninsns * 4) != rc->hash) continue;
            const unsigned char *blob = ctx->map + IMG_HEAD + rc->data_off;
            size_t blob_len = (size_t)rc->hot_words * 4 + (size_t)rc->cold_words * 4 +
                              (size_t)rc->pool_words * 9 + (size_t)rc->nsite * 32 + (size_t)rc->nrel * 6;
            if ((size_t)rc->data_off > ctx->data_len || blob_len > ctx->data_len - rc->data_off) {
                ctx->pending[i] = 0;
                ctx->pending_count--;
                continue;
            }
            ImgRec g = *rc;
            if (rc->hot_off >= ctx->img_ring) g.hot_off = rc->hot_off + ctx->shift_by;
            if (rc->cold_off != ~0u && rc->cold_off >= ctx->img_ring) g.cold_off = rc->cold_off + ctx->shift_by;
            if (rc->tramp_off != ~0u && rc->tramp_off >= ctx->img_ring) g.tramp_off = rc->tramp_off + ctx->shift_by;
            int flat = (rc->misc >> 16) & 1u;
            size_t usable = ctx->ring_words + ctx->pin_words;
            int lost = img_user_off_lost(ctx, m, g.hot_off);
            if (!flat && (rc->cold_words || rc->pool_words) && !lost) lost = img_user_off_lost(ctx, m, g.cold_off);
            if (!lost && g.tramp_off != ~0u) lost = img_user_off_lost(ctx, m, g.tramp_off);
            size_t pool_at = flat ? (size_t)g.hot_off + rc->hot_words : (size_t)g.cold_off + rc->cold_words;
            if (!lost && ((size_t)g.hot_off > usable || rc->hot_words > usable - g.hot_off)) lost = 1;
            if (!lost && !flat && rc->cold_words &&
                ((size_t)g.cold_off > usable || rc->cold_words > usable - g.cold_off))
                lost = 1;
            if (!lost && rc->pool_words &&
                ((size_t)pool_at > usable || (size_t)rc->pool_words * 2 > usable - pool_at))
                lost = 1;
            if (!lost && g.tramp_off != ~0u &&
                ((size_t)g.tramp_off > usable || hv_chunk_tramp_count() > usable - g.tramp_off))
                lost = 1;
            if (lost) {
                ctx->pending[i] = 0;
                ctx->pending_count--;
                continue;
            }
            uint64_t slide = va - rc->va;
            if (!img_shape_ok(m, rc, blob, ctx->img_usable, ctx->img_ring, slide, rc->pa, pa)) {
                ctx->pending[i] = 0;
                ctx->pending_count--;
                continue;
            }
            uint32_t hh = hv_block_hash(va, pa, flags);
            HvBlock *existing = hv_block_find(m, hh, va, pa, flags, gen);
            if (existing) {
                ctx->pending[i] = 0;
                ctx->pending_count--;
                if (out) *out = existing;
                ret = 1;
                break;
            }
            uint32_t seg = hv_jit_seg_of(m, r->base + g.hot_off);
            uint32_t tc = m->seg_chunk_tail[seg];
            if ((tc == ~0u || m->chunk_len[tc] >= m->block_chunk) && m->free_chunk_head == ~0u)
                break; /* no block record room now: leave it pending, replay as before */
            const unsigned char *sites = BLOB_SITES(rc, blob);
            uint32_t slots[HV_TRANS_CACHE_MAX_SITES];
            int noslot = 0;
            uint32_t nslots = 0;
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                if (s.slot == HV_TC_SITE_UNIT) {
                    slots[k] = ~0u;
                    continue;
                }
                uint32_t slot = hv_translate_take_slot(m);
                if (slot == ~0u) {
                    noslot = 1;
                    nslots = k;
                    break;
                }
                slots[k] = slot;
                nslots = k + 1;
            }
            if (noslot) {
                img_release_slots(m, slots, nslots);
                break;
            }
            HvBlock *dst = hv_alloc_block_in_seg(m, seg);
            if (!dst) {
                img_release_slots(m, slots, rc->nsite);
                break;
            }
            hv_jit_write_open(r);
            img_write(r, g.hot_off, blob, (size_t)rc->hot_words * 4);
            if (rc->cold_words)
                img_write(r, g.cold_off, blob + (size_t)rc->hot_words * 4, (size_t)rc->cold_words * 4);
            const unsigned char *rel = sites + (size_t)rc->nsite * 32;
            for (uint32_t k = 0; k < rc->nrel; k++) {
                HvTransCacheRel rr = img_rel_get(rel, k);
                if (rr.from_cold != 2 || rr.at >= rc->pool_words) continue; /* REL_POOL_PATCH */
                R.pool[rr.at] = (R.pool[rr.at] & ~0xffffffffull) | (uint64_t)(g.hot_off + rr.target);
            }
            if (rc->pool_words) img_write(r, (uint32_t)pool_at, R.pool, (size_t)rc->pool_words * 8);
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                uint32_t word = get_u32(sites + (size_t)k * 32 + 24), cond = get_u32(sites + (size_t)k * 32 + 28);
                uint32_t dest = (!flat && s.cold ? g.cold_off : g.hot_off) + s.at;
                uint32_t placed = rel_placed(&g, rel, rc->nrel, !flat && s.cold, s.at, word);
                img_write(r, dest, &placed, 4);
                if (s.has_cond) {
                    uint32_t cplaced = rel_placed(&g, rel, rc->nrel, 0, s.cond_at, cond);
                    img_write(r, g.hot_off + s.cond_at, &cplaced, 4);
                }
                if (s.slot != HV_TC_SITE_UNIT) {
                    uint32_t slot = slots[k];
                    img_write(r, (!flat && s.stub_cold ? g.cold_off : g.hot_off) + s.stub + 2, &slot, 4);
                }
            }
            hv_jit_write_close(r);
            hv_jit_finish2(r, r->base + g.hot_off, rc->hot_words,
                           (!flat && rc->cold_words) ? r->base + g.cold_off : NULL, rc->cold_words);
            uint64_t sum = 0;
            if (hv_knob[HV_K_REVIVE]) {
                for (uint32_t k = 0; k < ninsns; k++) sum = (sum ^ code[k]) * UINT64_C(0x100000001b3);
                sum = sum ? sum : 1;
            }
            *dst = (HvBlock){ .va = va, .pa = pa, .code = r->base + g.hot_off, .ram = ram,
                              .gen = gen, .jit_gen = __atomic_load_n(&m->jit_gen, __ATOMIC_SEQ_CST),
                              .flags = (uint16_t)rc->flags, .ninsns = (uint8_t)ninsns, .maker = maker,
                              .sum_lo = (uint32_t)sum, .sum_hi = (uint32_t)(sum >> 32) };
            m->block_cold[dst - m->blocks] = flat ? ~0u : g.cold_off;
            hv_seg_space_note(m, dst->code, hv_space_key(cpu));
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                if (s.slot == HV_TC_SITE_UNIT) continue;
                uint32_t slot = slots[k];
                uint64_t target = s.target + slide;
                m->slots[slot] = 0;
                hv_slot_target_set(m, slot, target);
                m->slot_xa[slot] = 0;
                m->slot_xpa[slot] = 0;
                m->slot_xnext[slot] = 0;
                m->slot_xprev[slot] = 0;
                m->slot_tseg[slot] = 0;
                m->slot_site[slot] = hv_slot_enc(m, (!flat && s.cold ? r->base + g.cold_off : r->base + g.hot_off) + s.at);
                m->slot_stub[slot] = hv_slot_enc(m, (!flat && s.stub_cold ? r->base + g.cold_off : r->base + g.hot_off) + s.stub);
                m->slot_cond[slot] = s.has_cond ? hv_slot_enc(m, r->base + g.hot_off + s.cond_at) : 0u;
                if ((target & ~page_mask) != (va & ~page_mask)) {
                    uint64_t xa = hv_translate_cross_addend(m, rc->flags, target);
                    m->slot_xa[slot] = xa ? xa : 1u;
                }
                uint32_t cap = m->seg_slots_cap[seg];
                if (m->seg_slots_len[seg] + 1 > cap) {
                    uint32_t want = cap ? cap * 2u : 4096u;
                    uint32_t *arr = realloc(m->seg_slots[seg], (size_t)want * sizeof *arr);
                    if (!arr) continue;
                    m->seg_slots[seg] = arr;
                    m->seg_slots_cap[seg] = want;
                }
                m->seg_slots[seg][m->seg_slots_len[seg]++] = slot;
            }
            m->nblocks++;
            m->stats.translations++;
            m->stats.image_blocks++;
            m->stats.image_words += (uint64_t)rc->hot_words + rc->cold_words + (uint64_t)rc->pool_words * 2;
            dst->next = m->hash[hh];
            if (dst->next) dst->next->hash_prev = (uint32_t)(dst - m->blocks) + 1;
            __atomic_store_n(&m->hash[hh], dst, __ATOMIC_RELEASE);
            int src_pinned = hv_jit_seg_of(m, dst->code) == HV_JIT_PIN_SEG;
            for (uint32_t k = 0; k < rc->nsite; k++) {
                ImgSite s;
                memcpy(&s, sites + (size_t)k * 32, sizeof s);
                uint64_t t = s.target + slide;
                uint32_t at = (!flat && s.cold ? g.cold_off : g.hot_off) + s.at;
                uint32_t *word = r->base + at;
                if (s.slot == HV_TC_SITE_UNIT) {
                    uint64_t tpa = (pa & ~page_mask) | (t & page_mask);
                    HvBlock *tb = hv_block_find(m, hv_block_hash(t, tpa, rc->flags), t, tpa, rc->flags, dst->gen);
                    if (!tb || !tb->code) continue;
                    if (hv_jit_seg_of(m, tb->code) != hv_jit_seg_of(m, word)) {
                        m->stats.unit_links_skipped++;
                        continue;
                    }
                    int64_t off = tb->code - word;
                    if (off < -(1 << 25) || off >= (1 << 25)) continue;
                    img_patch_live(r, at, 0x14000000u | (uint32_t)(off & 0x3ffffff));
                    m->stats.unit_links++;
                    continue;
                }
                uint32_t slot = slots[k];
                if (m->slot_xa[slot] || s.flags != dst->flags || t == m->stop_pc || t == m->stop_pc2)
                    continue;
                const uint32_t *tcode = NULL;
                if (t == va) tcode = dst->code;
                else {
                    uint64_t tpa = (pa & ~page_mask) | (t & page_mask);
                    HvBlock *tb = hv_block_find(m, hv_block_hash(t, tpa, rc->flags), t, tpa, rc->flags, dst->gen);
                    if (tb && (tb->maker & 0x7fu) == (dst->maker & 0x7fu) && tb->ram &&
                        __atomic_load_n(&tb->ram->page_gen[hv_block_pg(tb)], __ATOMIC_SEQ_CST) == tb->gen)
                        tcode = tb->code;
                    if (tcode && src_pinned && hv_jit_seg_of(m, tcode) != HV_JIT_PIN_SEG) tcode = NULL;
                }
                if (!tcode) continue;
                if (hv_evict_chain_refused(m, hv_jit_seg_of(m, tcode))) continue;
                m->slots[slot] = hv_slot_enc(m, tcode);
                uint32_t tseg = hv_jit_seg_of(m, tcode);
                int may_patch = tseg == HV_JIT_PIN_SEG || hv_jit_seg_of(m, word) == tseg;
                int patched = 0;
                int64_t off = tcode - word;
                if (may_patch && off >= -(1 << 25) && off < (1 << 25)) {
                    img_patch_live(r, at, 0x14000000u | (uint32_t)(off & 0x3ffffff));
                    m->stats.chained_early++;
                    patched = 1;
                }
                if (may_patch && s.has_cond) {
                    uint32_t *condp = r->base + g.hot_off + s.cond_at;
                    uint32_t insn = *condp;
                    if (hv_branch_retarget(&insn, tcode - condp)) {
                        img_patch_live(r, g.hot_off + s.cond_at, insn);
                        m->stats.chained_early++;
                    }
                }
                hv_slot_target_insert(m, tseg, hv_jit_seg_of(m, dst->code), slot, patched);
            }
            ctx->pending[i] = 0;
            ctx->pending_count--;
            if (out) *out = dst;
            ret = 1;
            break;
        }
    }
    if (ctx->pending_count == 0) hv_jit_image_free(m); /* all records placed: release the mapping and table */
    hv_tr_unlock(m);
    return ret;
}


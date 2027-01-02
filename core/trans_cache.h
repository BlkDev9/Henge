#ifndef HENGEVM_TRANS_CACHE_H
#define HENGEVM_TRANS_CACHE_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* A translation cache that keeps the translation, not just where it was.

   Phase 1 kept block metadata and phase 2 re-translated it on the next boot, which is the same
   work as a cold miss. This one keeps what hv_translate_emit produced -- both parts' words before
   placement patched anything, the literal pool, the exits and the branches between the parts --
   and hv_translate_place is run on that when the block is first wanted, so no guest instruction
   is decoded again. Nothing written to the file is a host address: the two pool values that are
   (the RAM page's host pointer and its code map) are stored as offsets from the block's own RAM
   region, placement computes every other address from where it puts the code, and the address of
   the slot an exit chains through -- the one pointer in the emitted words -- is not emitted at all
   but written by placement, from the slot it gave that exit.

   A plan is used only for the exact guest bytes it was made from: an entry carries the FNV-1a of
   those bytes, and lookup() compares it against the page it is about to translate, at the same
   VA and flags. The physical page may differ: the plan holds no physical address, so a page the
   guest mapped again keeps its plan (hv_trans_cache_find_content). A plan from another boot is
   placed at this boot's addresses: the guest slides its kernel image a new offset every boot, so
   an entry carries the text anchor of the boot that recorded it (the verified vmm-present
   handler), the lookup keys are published in the invariant, the VA less that anchor (the same
   value every boot computes for the same block), and placement moves the plan by the slide the
   block itself moved. What moves is decided by what each pool value is, marked by the emitter at
   the instruction that made it: an address built from the block's own PC slides with the block
   (that is what the same instruction computes at the new PC, whatever the guest did to the
   image), a constant does not, a TLB exec key is fixed to the recording run's mapping and misses
   into its slow path, and a host pointer is rebuilt from this boot's mappings. The bytes' hash
   still decides: a plan is answered only where those same bytes are, so a plan that slid by some
   other amount than its PC is simply not found. A cache from another macOS build or another
   machine is skipped block by block, and a block whose code changed never runs a stale
   translation. The file as a whole is refused when the emitter's fingerprint differs, which is
   what the per-block hash cannot see: the same bytes translated by a different emitter. The app
   also tags every boot with the Mac's own id (HV_GUEST_CACHE_ID, part of the fingerprint in
   core/machine.c): two macOS kernels are linked at the same fixed addresses, the content lookup
   names no physical page, and the slide between two kernels' anchors means nothing, so another
   guest's plan can pass the byte test for a block it was never made for. */

#define HV_TRANS_CACHE_MAGIC   0x48565443u   /* "HVTC" */
#define HV_TRANS_CACHE_VERSION 29u
/* A site whose slot field is this is not a chainable exit: it is a page unit's direct branch (HV_UNIT),
   linking one block of a page unit to another by a plain B; placement's unit linker patches its word,
   and its cold fallback (which the emitted words carry) exits to the target if the link is never made.
   Written into the plan's 24-byte site record in place of the zero every chainable exit's slot gets. */
#define HV_TC_SITE_UNIT        0xffffffffu
/* Bump with any change to what hv_translate_emit writes or to this file's layout: a file from
   another emitter must not be replayed. Version 4 is the bump that follows replay no longer
   placing what it fills: a file written before it can hold blocks whose second placement recorded
   the first one's patched words -- a branch to a host address of that run -- and replaying one
   runs the guest into code it never translated. Version 5 is the bump that follows the exit stub
   leaving its slot's address to placement: a version 4 plan holds that address in its words, and a
   stub that branches through a slot of the run that wrote it jumps wherever that word now points
   (hv_chain_thunk: ldr x6, [x7]; ldr x15, [x6]; br x15). Version 6 is the bump that follows the
   entry's `used` bit (rec[37]) being written and read, and hv_trans_cache_hash hashing eight bytes
   a round instead of one: a version 5 file's hashes are values this build would never compute, and
   replaying one would refuse every plan (a cache that is silently empty is worse than one that is
   made again). Version 7 is the bump that follows the TLB moving in HvCpu (the timer registers
   take the space before it, core/cpu.h): a version 6 plan's TLB offsets (put_tlb_slot) name the
   old layout. Version 8 is the bump that follows the hoisted loop exit's asked path (put_hoisted_check)
   leaving through the exits' own slow code, one conditional and two branches (3 words) where two
   exits to the dispatcher were written out (11 words and 2 literals): a version 7 plan still holds
   the old words, and replaying them would keep the larger shape in the code cache. Version 9 is
   the bump that follows the pool's host pointers being marked where the emitter puts them (put_lit_ptr)
   instead of being taken for host pointers by their number: a version 8 plan can hold a guest
   address that fell inside a RAM mapping's range, kept as a pointer into it, which a replay on the
   next boot would move to another mapping's address. Version 10 is the bump that follows a content
   hit leaving the region's base and its code map where they are (use_plan): a version 9 plan's
   IC IVAU that moved to another page had its base moved with it, which read the code map of the
   page the plan was made in. Version 11 is the bump that follows the entry carrying the text
   anchor of the boot that recorded it (the field at record byte 40) and placement moving a
   plan's guest addresses by the slide: a version 10 file's entries carry no anchor, and replaying
   one in a boot whose kernel image sits elsewhere would place branch targets and pool addresses
   of the boot that wrote it. Version 12 is the bump that follows every pool value carrying what
   kind of value it is (HV_TC_POOL_*: a constant, a guest address built from the block's PC, a
   TLB exec key, a host pointer): a version 11 plan's PLAIN values were moved by their distance
   from the anchor, which cannot say whether a value is an address at all. Version 13 is the bump that
   follows the exit stubs carrying a slot number instead of inline data, and the pool records that
   pack a guest address into 48 bits with flags, op or refill parameters above it (HV_TC_POOL_PC48):
   a version 12 plan's stubs and helper records have the old shape and would not run. Version 14 is
   the bump that follows inlined CLREX, elided NOP/BTI hints and fused ADR/ADRP+ADD pairs; version
   15 follows groups refilling their TLB range through HV_OP_GROUP instead of carrying a cold copy
   of their instructions, and the shared cold indirect-branch/return tails: a version 13 plan still
   holds the older words (and the helper call where CLREX now writes two words), and a version 14
   plan's groups still carry the fallback copy. Version 16 follows EL0 DAIF accesses being inlined
   with a runtime SCTLR_EL1.UMA check and the spurious ICC_IAR1/ICC_EOIR1 fast paths: a version 15
   plan still calls the helper for those. Version 17 follows unchanged TTBR0_EL1/TTBR1_EL1 writes
   staying inline (with the chainable slow exit for TTBR0) and the inline CNTV_TVAL_EL0 write fast
   path: a version 16 plan still calls the helper for them. Version 18 follows the inline AT
   S1E1/S1E0 translation fast path reading PAR_EL1 from the TLB and its attribute map: a version
   17 plan still calls the helper for every AT. Version 19 follows ICC_IAR1_EL1/ICC_EOIR1_EL1
   and ICC_SGI1R_EL1 calling hv_gic_fast_entry for private and shared group-1 interrupts and
   latch-only SGI delivery instead of the C helper: a version 18 plan still calls the helper for
   every non-spurious acknowledge, EOI and SGI send. Version 20 follows the
   TLB widening to 16 bits (65536 entries per table, HV_CPU_RET_TAB moved past
   it) and the ICC_IAR0_EL1/ICC_EOIR0_EL1 fast path: a version 19 plan's TLB
   slot shifts and return-table offsets name the old layout. Version 21 follows
   the shared TLB-miss slow path: its descriptor's second pool word carries a
   retry offset patched by placement (a pool-entry relocation, rel kind 2), a
   version 20 plan still carries the per-site helper tail. Version 22 follows
   the inline memory path's LDP tag/addend load in a reordered HvTlbEntry
   (read_tag, addend, write_tag, exec_tag), the 4 KB-aligned HV_CPU_TLB base
   and the HV_TLB_ADJ change to 7 for 8-byte accesses: a version 21 plan's TLB
   offsets and page-check adjustments name the old layout. Version 23 follows the return table
   moving before the TLB in HvCpu and growing to 15-bit entry indices (HV_CPU_RET_TAB 0x1000,
   HV_CPU_TLB 0x801000), and the shared chunk trampolines the cold stubs and helper calls now
   branch to (rel kind 3/4: a branch to a loader in the block's 1 MB chunk): a version 22
   plan's TLB and return-table immediates and out-of-line branches name the old layout and
   targets. Version 24 follows the indirect-branch cache going from two ways in 131072 sets to
   eight ways in 32768 (the inline lookup's set-index width and shift change in every
   indirect branch and xjump), and the compact plan records: a 16-byte header with 16-bit
   counts, 6-byte links and 24-byte exits (a version 23 plan's 28-byte header, 12-byte links
   and 32-byte exits would be read at the wrong offsets). Version 25 follows a site's slot
   field carrying HV_TC_SITE_UNIT for a page unit's direct branch (its word is a B to a cold
   fallback, not a chainable exit's stub), so a unit plan replays its links instead of taking
   the marker for slot 0. Version 26 follows put_call taking its return-table slot from the
   guest return address in a register instead of baking the recording boot's VA into the
   words: a version 25 plan replayed at a slid user VA keeps writing its return entry to the
   old slot while put_return looks in the new one, and every return misses. Version 27 follows
   the entries carrying a 24-bit fingerprint of their first instructions (record bytes 37..39;
   the used bit moves to the top bit of plan_len) and the content and spill keys including it:
   a version 26 file's entries carry no fingerprint and its content-address chains mix every
   one-page anchored mapping at the same in-page offset.
   hv_translate_emitter_stamp
   (core/translate.c) is part of the fingerprint as well, so a change to the emitter refuses
   the file even when nobody remembered this line. Version 29 follows the outlined shared thunks
   (HV_OUTLINE: a return, a call's return-table store, an indirect branch's lookup and the
   dispatcher exit now branch to per-chunk loaders of new chunk trampoline entries, whose rel
   targets name the longer trampoline), the one-word MOVZ/MOVN for constants that fit one
   (put_lit_kind), the HvCpu code-page pointer in place of an IC IVAU pool value, the group scan
   going on past conditional branches and to the block limit, and the longer superblocks: a
   version 28 plan's words and rel targets would not run or would name the old trampoline words. */
#define HV_TRANS_CACHE_FORMAT  "henge-trans-29"

/* The spill file's own magic and version: it holds the same plan blobs, in a different container.
   Version 3 is the bump that follows the record's own sum: a record written in pages the kernel wrote back in
   part (a process that died between them) is refused before its words are placed. Version 4 is the bump that
   follows the record carrying the text anchor of the boot that appended it (the field at record offset 40, the
   sum moving to 48): a version 3 record carries no anchor, and the ring's oldest records are from boots whose
   kernel image sat elsewhere. Version 5 keys the directory by the block's in-page address and anchor space
   rather than va - anchor: a mapping's anchor base can change from boot to boot as pages fault in, and a
   version 4 directory would not name those records at the new offset. */
#define HV_TRANS_SPILL_MAGIC   0x50535648u   /* "HVSP" */
#define HV_TRANS_SPILL_VERSION 5u

/* The emitter's own limits (core/translate.c: MAX_WORDS, MAX_LITS, MAX_RELS, MAX_OOL). A plan
   outside them is refused, so a damaged file cannot make placement walk off its buffers. */
#define HV_TRANS_CACHE_MAX_WORDS 16384u
#define HV_TRANS_CACHE_MAX_POOL  2048u
#define HV_TRANS_CACHE_MAX_RELS  8192u
#define HV_TRANS_CACHE_MAX_SITES 1024u
#define HV_TRANS_CACHE_MAX_PLAN  (1u << 20)

/* What a pool value is, marked by the emitter where it puts the value (core/translate.c) rather
   than guessed from its number: a guest address can fall inside a host mapping's range, and a
   constant can sit next to a symbol.
   HV_TC_POOL_PLAIN is a constant that never moves (a sysreg value, the commpage offset, the op
   word of a helper info).
   HV_TC_POOL_PC is a guest address the emitter built from the block's own PC -- a branch target,
   an exit's PC, what an ADR/ADRP or a literal load builds. It slides with the block:
   placement adds the slide the block itself moved (the anchor difference), because it is what the
   same instruction computes at the PC the block is placed at now.
   HV_TC_POOL_EXEC_KEY is hv_exec_key of a target page and its host addend, a tag built for the
   recording run's mapping and TLB slot. It is not an address that slides and is placed as written;
   after a slide its comparison misses (both the tag and the baked slot index are the old ones) and
   the exit takes its slow path, which is right at any slide.
   HV_TC_POOL_PC48 is a guest address in the low 48 canonical bits with flags, an op word or refill
   parameters in the top 16 bits (an exit site's data, an xjump site's target, a helper record). Its
   low 48 bits slide with the block and the top 16 stay as they are.
   The rest are host pointers: the offset is from the RAM region they point into (a block can touch
   another region than the one it was translated from), and placement turns them back into a
   pointer on this run. 1..8 index m->ram[]; 0x80 | index is that region's per-page code map.
   HV_MAX_RAM is 8 and core/machine.h cannot be included here, so translate.c checks the index
   against m->nram when it reads one back. */
#define HV_TC_POOL_PLAIN        0u
#define HV_TC_POOL_PC           0x10u
#define HV_TC_POOL_EXEC_KEY     0x11u
#define HV_TC_POOL_PC48         0x12u
#define HV_TC_POOL_RAM_MASK     0x07u
#define HV_TC_POOL_RAM_HOST(i)  ((uint8_t)(1u + (i)))
#define HV_TC_POOL_CODEPAGES(i) ((uint8_t)(0x80u | (i)))
#define HV_TC_POOL_IS_MAP(k)    (((k) & 0x80u) != 0)

/* How far from the boot's text anchor a guest address may sit and still be one the guest's own
   KASLR moves. The linked kernel image (text, data, kexts) is contiguous and slides as one piece,
   so every address in it moves by the same slide between boots, and the only addresses a translated
   block's words can name as immediates are that image's symbols: a runtime address (a zone
   allocation, the device tree's mapping) exists only in memory, and the code loads it rather than
   building it. The kernel's zones and the boot's own mappings have been observed well over a
   hundred gigabytes from the image, user space further still, so a window of 4 GiB around the
   anchor takes the whole image in and nothing else observed. */
#define HV_TRANS_SLIDE_WINDOW   (1ull << 32)

/* A chainable exit: the machine keeps the slot and what it patched; the file keeps the rest. The
   slot is handed out again on replay (a slot number means nothing across a boot), so it is
   written as zero in a file. The record is 24 bytes: the guest target, the slot, three word
   offsets (all fit the emitter's 16384-word limit), block flags and the four state bytes.
   Fields are ordered for alignment and direct reading from a plan blob (parse_plan views it
   as an array of these), so the offsets are asserted. */
typedef struct HvTransCacheSite {
    uint64_t target;
    uint32_t slot;
    uint16_t at, stub, cond_at;
    uint8_t flags;
    uint8_t cold, stub_cold, has_cond, patched;
} HvTransCacheSite;
_Static_assert(sizeof(HvTransCacheSite) == 24, "a site is one 24-byte record");
_Static_assert(offsetof(HvTransCacheSite, at) == 12 && offsetof(HvTransCacheSite, stub) == 14 &&
               offsetof(HvTransCacheSite, cond_at) == 16 && offsetof(HvTransCacheSite, flags) == 18 &&
               offsetof(HvTransCacheSite, cold) == 19, "site record layout");
/* A branch between the block's parts, a pool-entry relocation, or a branch to a shared
   loader of the block's 1 MB chunk (from_cold: 0 hot->cold, 1 cold->hot, 2 pool patch whose
   target is the retry word offset, 3 cold->chunk loader, 4 hot->chunk loader whose target is
   the loader's word offset in chunk_tramp). Offsets and targets both fit a word's 16 bits;
   the struct is read directly from a plan blob. */
typedef struct HvTransCacheRel {
    uint16_t at, target;
    uint8_t from_cold;
} HvTransCacheRel;
_Static_assert(sizeof(HvTransCacheRel) == 6, "a link is one 6-byte record");
_Static_assert(offsetof(HvTransCacheRel, from_cold) == 4, "link record layout");

typedef struct HvTransCacheEntry {
    uint64_t va, pa;
    uint64_t hash;       /* FNV-1a of the guest bytes the block was translated from */
    uint32_t flags;
    uint32_t plan_off;   /* into the arena; plan_len 0: metadata only, nothing to replay */
    uint32_t plan_len;
    uint8_t  ninsns;
    /* A 24-bit fingerprint of the block's first instructions (hv_trans_cache_code_fp), 0 for a
       plan added without code bytes. A user mapping anchored to a single 16 KB page -- the common
       case when the guest pages file-backed code in and out, so a descent meets a hole just below
       almost every page -- makes the invariant va - anchor just the offset inside the page, so
       plans of every code page at that offset share one content key. The fingerprint splits that
       chain (and the spill directory's) so a lookup probes the plan's own place instead of
       walking up to 128 plans of other pages for a miss. */
    uint8_t  fp[3];
    /* The text anchor of the boot that recorded it -- where the guest's kernel image sat when the
       plan was made (the verified vmm-present handler, found every boot), 0 when none was known yet
       or the block sits outside the slid image. The guest slides its image by a new offset every
       boot, and this is what turns a plan's guest addresses into the current boot's: the lookup
       keys and the placement both work in the invariant va - anchor, which is the same value every
       boot computes for the same block. */
    uint64_t anchor;
} HvTransCacheEntry;
_Static_assert(sizeof(HvTransCacheEntry) == 48 && offsetof(HvTransCacheEntry, anchor) == 40, "entry layout");

static inline uint32_t hv_trans_cache_entry_fp(const HvTransCacheEntry *e) {
    return (uint32_t)e->fp[0] | (uint32_t)e->fp[1] << 8 | (uint32_t)e->fp[2] << 16;
}

static inline void hv_trans_cache_entry_set_fp(HvTransCacheEntry *e, uint32_t fp) {
    fp &= 0xffffffu;
    e->fp[0] = (uint8_t)fp;
    e->fp[1] = (uint8_t)(fp >> 8);
    e->fp[2] = (uint8_t)(fp >> 16);
}

/* A quick, never-zero fingerprint of the first up to four guest instructions readable at code
   (avail words are readable from it, up to the end of the page the lookup or translation holds).
   Both sides of the content and spill lookups compute it from the same words of the same page,
   so the key a plan is filed under is the key its bytes are looked up with; a caller with no
   bytes to read passes 0, which keeps the old fingerprint-less key. */
uint32_t hv_trans_cache_code_fp(const uint32_t *code, uint32_t avail);

/* One block's translation, as a view into the arena: nothing is copied to read it. */
typedef struct HvTransCachePlan {
    uint32_t nhot, ncold, pool_at, npool, nrel, nsite;
    uint8_t flat;                            /* HV_K2: one part, sized nhot */
    const uint32_t *hot;                     /* nhot words */
    const uint32_t *cold;                    /* pool_at words (the pool itself follows) */
    const uint64_t *pool;                    /* npool values as stored: an offset when kinds says so */
    const uint8_t *kinds;                    /* which pool values were host pointers (HV_TC_POOL_*) */
    const HvTransCacheRel *rel;
    const HvTransCacheSite *site;
} HvTransCachePlan;

typedef struct HvTransCache {
    HvTransCacheEntry *entries;
    size_t capacity;   /* allocated entries */
    size_t count;      /* entries in use */
    /* Something asked for entry i's bytes again: in the boot that wrote the file (the top bit of the
       record's plan_len field),
       or in this one since the last turn-over (make_room_locked spends the marks it honoured). It is
       what makes room keeps and what it drops first, and it crosses a boot so a warm boot's first
       eviction does not throw away its first boot's first plans. Kept out of the entry itself: a
       turn-over clears all of it with one small memset instead of writing a byte in every surviving
       48-byte entry (the log of 2026-12-26 had a 447 ms `free` phase over 3.4M entries of a loaded
       cache, most of it touching every line to clear that byte). */
    uint64_t *used_bits;
    size_t used_words; /* 64-bit words of used_bits */
    unsigned char *arena;      /* plan blobs, appended; read in place */
    size_t arena_capacity;
    size_t arena_len;          /* the high-water mark: what the tail starts after, which only grows */
    /* The bytes the plans still hold, which is what the warm gate measures against the arena's
       capacity (HV_TRANS_WARM_PCT): the gate (core/translate.c's record_plan) and the log's megabytes read this, and
       arena_len is only where the tail begins. */
    size_t arena_live;
    /* Where the bytes of the plans that went are: one bit per HV_TC_UNIT of arena, set when no plan
       holds those bytes. The bytes a plan takes and gives back are the same units. Exact-size free
       lists over the map (c->free_alloc, core/trans_cache.c) answer a plan's size in O(1) and merge
       runs beside one another as they are given back; the bit map stays as the fallback for marks
       that did not go through the lists (a test) and as the counted record of every free unit.
       Making room used to compact the surviving plans down the arena instead -- in place, under the
       cache's lock, every plan above the hole moving -- and that move was the largest stall in the
       engine: 192.0 MB, `move 8743 ms` of a `making room took 8746 ms` in the log of 2026-12-23,
       with blocks/s 0 for the whole perf window and nine guest CPUs waiting on this lock. Dropping a
       plan now sets its bits and nothing moves; only a replay and a dump ever read a plan's bytes.
       (A sorted array of runs was the first shape of this: it cost a sort and a merge of one run for
       every dropped plan, and a turn-over of a cache loaded from a page-grouped file drops a hundred
       thousand plans scattered through it.) */
    uint64_t *free_map;
    size_t map_units;          /* the units the map covers (0 until the arena is known) */
    size_t free_units;         /* of those, the ones no plan holds */
    size_t map_cursor;         /* the unit the search for a run starts at: the arena recycles from it */
    /* Exact-size lists of the free runs the bit map holds, built as plans are dropped
       (core/trans_cache.c): a plan asks for its own size in O(1) rather than scanning the map
       under the lock on every translation after a turn-over. NULL until the first run is given
       back; a bit-map scan still answers whatever the lists do not hold. */
    void *free_alloc;
    size_t free_tracked;       /* free units the lists hold (<= free_units; equal unless evicted) */
    /* A load maps the file's plans instead of reading 24 MB of them into the heap: the arena is
       then a view inside map_base and is unmapped, not freed. Recording appends into the tail or a
       free run inside the mapping, which is MAP_PRIVATE: a page that changes is copied, one that
       does not is still the file's own, so a boot that replays a few thousand plans faults in only
       those pages. A mapping is never grown -- it is exactly the file's plans. */
    void *map_base;
    size_t map_len;
    int mapped;
    uint32_t *index;   /* (va, pa, flags) -> entry + 1, open addressing; built by hv_trans_cache_index */
    size_t index_size; /* a power of two, 0 when not built */
    size_t index_next_size; /* capacity of content_next (its length follows capacity/count) */
    /* The content-addressed view: one table slot per exact block key (the invariant VA, which
       space it is in, flags and the first words' 24-bit fingerprint), holding the head of that key's chain of plans (entry number +
       1), and content_next: the rest of the chain for each entry (0 at the end). It is keyed by
       the block's own VA rather than its 16 KB page: a lookup for a block that is not cached
       used to walk every other plan of the page (up to 128 entries of the entries array under
       the cache lock), which dominated translation time on a warm boot. A page's blocks are
       still written together by a dump. A lookup walks at most HV_TC_PAGE_PROBES entries, from
       the newest. The plan itself stays address-specific: it is only placed at the VA it was
       translated for. */
    uint32_t *content;
    size_t content_size;
    uint32_t *content_next;   /* per entry: next plan of the same page, entry number + 1 or 0 */
    int content_legacy;       /* some entry has fp 0 (added without code bytes): lookups also probe that space */
    /* The arena already holds plans worth keeping: a file that covered at least half the arena gave
       them, or it has turned over this boot (making room has run). A cache that is not warm has
       nothing to defend, so record_plan records every block. A warm cache admits first-seen plans
       while its live plans and its entry count are both below warm_pct of their capacities
       (HV_TRANS_WARM_PCT, default 90), past which only blocks that came back once go in
       (hv_trans_cache_hot). */
    int warm;
    int warm_pct;              /* percent full at which the warm gate starts (HV_TRANS_WARM_PCT) */
    int loaded_warm;           /* the file loaded at start put the cache in warm mode (diagnostics) */
    uint64_t loaded_plans;     /* plans the file at start supplied (diagnostics) */
    uint64_t loaded_bytes;     /* bytes those plans held in the arena (diagnostics) */
    uint64_t gate_spilled;     /* first-seen plans the gate sent to the spill (diagnostics) */
    uint64_t gate_dropped;     /* first-seen plans the gate dropped after the cold budget (diagnostics) */
    uint64_t turn_overs;       /* turn-overs (making room) this boot (diagnostics) */
    uint64_t turn_over_ns;     /* time making room held the cache's lock (diagnostics) */
    /* HV_TRANS_PROMOTE (on unless asked): a plan the spill hands back is put into the arena as
       well, marked as one that came back, so the next lookup for those bytes is one index probe.
       Off leaves the arena what this boot translated and the spill where the rest is asked. */
    int promote;
    uint64_t promoted;         /* plans the spill handed back and the arena now keeps (diagnostics) */
    uint64_t fingerprint;      /* this run's; a file written with another is refused */
    int recording;             /* append a plan as each block is placed */
    /* A dump is reading the arena straight into the file: while it is set, recording and promoting
       leave the arena and its entries alone (a block translated meanwhile simply skips the arena),
       so a save needs no second copy of the live plans -- on a device that copy was the moment jetsam
       took the process. Cleared when the blobs have been read out. */
    int saving;
    size_t evicted;            /* plans dropped to make room for newer ones (diagnostics) */
    /* Entries a turn-over left plan-less because the entry table had room (the arena was what
       filled): they keep their key -- the lookup answers them and the replay translates instead --
       and they are purged by the turn-over that moves the table. The file carries them (the dump
       writes every entry), and a load counts them back. */
    size_t tombstones;
    /* Which blocks came back: a bitmap over the keys record_plan offers, cleared whenever the arena turns
       over (make_room_locked). hv_trans_cache_hot tells the first sighting of a block from the second. */
    uint64_t *hot_seen;
    size_t hot_bits;           /* bits in it, 0 until the first call */
    /* What making room dropped, in a file rather than lost (hv_trans_cache_spill). The arena is
       the size a guest can afford in RAM; this file is the size its code cache is, so the plans of
       the blocks the ring takes back are still there to be placed again, without decoding them. */
    struct HvTransSpill *spill;
    uint64_t spill_written;    /* plans appended to it (diagnostics) */
    uint64_t spill_hits;       /* plans replayed from it (diagnostics) */
    /* What the last dump wrote to the file's header: read after a successful dump by the save
       caller that writes the placed-code image beside it, so the two files of one save carry the
       same fingerprint whatever a knob change lands between the dump and the image's own
       fingerprint computation (the 2026-12-31 log: cache accepted, image refused, every boot). */
    uint64_t dump_fingerprint;
    /* What changed since the last dump: a counter bumped whenever a plan, tombstone or replay mark
       changes, and the value the last successful dump wrote. A save whose cache has not changed
       since its last dump -- an idle Mac's five-minute timer, a stop right after a timer save --
       skips the dump (1.5 GB of writes) instead of rewriting the same file (core/machine.c). */
    uint64_t change_epoch, dumped_epoch;
    /* Bytes of cold plans (a block the recording gate did not keep) the ring has taken this boot.
       Reading it in the gate is racy by a plan or two, which is what it is for: an exact count here
       would be another lock on the translation path. */
    uint64_t spill_cold;
    uint64_t spill_cold_cap;   /* bytes of cold plans this boot may append: half the ring, 64..512 MB, or HV_SPILL_COLD_MB */
    /* This boot's text anchor, 0 until it is known (hv_trans_cache_set_anchor): the difference
       between it and an entry's own anchor is what moves that plan's guest addresses to this
       boot's space, and the lookup's invariant keys come from it. */
    uint64_t anchor;
    /* CPUs place blocks in parallel, outside the translation lock: the plan and its entry have to
       go in one at a time, or two of them land in the same bytes of the arena. */
    pthread_mutex_t lock;
} HvTransCache;

/* Allocate an empty cache. arena_capacity bounds what is kept in memory and on disk; recording
   simply stops when it is full. Returns 0 on success, -1 on allocation failure. */
int hv_trans_cache_init(HvTransCache *c, size_t capacity, size_t arena_capacity);

/* Release the entries, the plans and the index. Safe on a zeroed cache. */
void hv_trans_cache_free(HvTransCache *c);

/* Drop every entry and plan without freeing the allocation. */
void hv_trans_cache_reset(HvTransCache *c);

/* Append one metadata-only entry. Returns 0 on success, -1 when full. */
int hv_trans_cache_add(HvTransCache *c, const HvTransCacheEntry *e);

/* The replay path's mark: entry i was asked for since the last turn-over (the top bit of the
   record's plan_len field in the file). The caller holds c->lock (replay_fill runs under hv_translate_replay's hold); the tests
   call it single-threaded. Out-of-range indices are ignored. */
void hv_trans_cache_set_used(HvTransCache *c, size_t i, int used);
int hv_trans_cache_used(const HvTransCache *c, size_t i);

/* Append one entry with its translation, copied into the arena. When the entries or the arena are
   full the oldest plans that this boot has not replayed are dropped to make room (and, only if
   that is not enough, the oldest ones outright), so a cache that filled on an earlier boot keeps
   taking what this one translates instead of freezing at the first boot's first 24 MB. Nothing is
   moved to do it: a dropped plan sets the bits of its bytes in the arena's free map, and the next
   plan that fits takes them (see free_map). Returns 0 on success, -1 when even an emptied arena
   cannot hold the plan (nothing is added then). */
int hv_trans_cache_add_plan(HvTransCache *c, const HvTransCacheEntry *e, const HvTransCachePlan *p);

/* A plan the spill handed back, put into the arena as well and marked as one that came back, so the
   next lookup for those bytes is one index probe instead of a walk of the ring. `x` is the record's
   own entry (the key, the length and the bytes' hash the plan was made from), which the spill lookup
   hands back. Returns 0 when it went in, -1 when it was already there or there is no room for it --
   both of which leave the replay that found it in the spill working as it did. */
int hv_trans_cache_promote(HvTransCache *c, const HvTransCacheEntry *x, const HvTransCachePlan *p);
/* The same for a caller that already holds c->lock (the replay path: it holds the lock across the
   whole replay so the entries, the arena and the spill cannot move under the plan it is reading). */
int hv_trans_cache_promote_locked(HvTransCache *c, const HvTransCacheEntry *x, const HvTransCachePlan *p);

/* Read entry i's plan. Returns 0 on success, -1 when it has none or it does not parse (a damaged
   file is refused in full by hv_trans_cache_load, so this is for the callers that skip). */
int hv_trans_cache_plan(const HvTransCache *c, size_t i, HvTransCachePlan *out);

/* Find an entry matching all of va, pa, flags and the guest bytes' hash. Returns its index, or -1.
   Uses the index when hv_trans_cache_index built one. `anchor` is the probe anchor for va (0:
   the raw space only); `matched`, when given, receives the anchor that matched (0: raw). */
int hv_trans_cache_find(const HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                        uint64_t anchor);

/* Find the plan for these guest bytes at this VA and flags, whatever physical page they are in: a page
   that was mapped again with the same code keeps its plan. The bytes are hashed with the entry's own
   length, so a different version of the page -- or one whose first word is the same -- is refused.
   `anchor` is the probe anchor for va (0: the raw space only); `matched`, when given, receives the
   anchor that matched (0: raw) -- the slide a replay moves the plan by is anchor less the entry's own.
   `*ninsns` receives the matching entry's length. Returns the entry index, or -1: the caller reads the
   entry's `pa` to move the plan's RAM pointers to the page it is placing them in. */
int hv_trans_cache_find_content(const HvTransCache *c, uint64_t va, uint32_t flags,
                                const uint32_t *code, uint32_t avail, uint32_t *ninsns,
                                uint64_t anchor, uint64_t *matched);

/* The entry for (va, pa, flags), whatever bytes it was made from, or -1: the caller has to read
   the entry's length before it can hash the bytes, so the hash is checked in a second step.
   `anchor` is the probe anchor for va (0: the raw space only); `matched`, when given, receives
   the anchor that matched (0: raw). */
int hv_trans_cache_find_key(const HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags,
                            uint64_t anchor, uint64_t *matched);

/* Has this (va, pa, flags) already been offered since the arena last turned over? It is recorded either
   way. A boot asks this before it records once its arena is at the warm threshold, so that what the arena holds is what
   came back rather than the newest few thousand translations (see record_plan); two keys in one bit cost a
   plan kept that was not wanted, and nothing else -- the plan still has to match the guest bytes to run. */
int hv_trans_cache_hot(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags);

/* record_plan's admission decision for a first-seen block: 0 record it in the arena, 1 put it only in
   the spill (the arena or its entry table is at or past the warm threshold and the block is not hot), 2
   drop it (the same, with the spill's cold budget spent). The gate reads warm, arena_live, count and
   warm_pct; it records hot keys through hv_trans_cache_hot and counts what it drops (gate_dropped). */
int hv_trans_cache_admit(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags);

/* Build the (va, pa, flags) index the lookup path uses; a no-op on a cache with no entries.
   Returns 0 on success, -1 on allocation failure. */
int hv_trans_cache_index(HvTransCache *c);

/* FNV-1a of a block's guest bytes. Eight bytes a round, and memoized while armed: a lookup asks the
   arena and the spill, each by exact key and by content, and all of them hash the same bytes, so the
   memo is what makes it one hash instead of four. */
uint64_t hv_trans_cache_hash(const void *bytes, size_t len);
/* Arm the memo for one block, and drop it afterwards: hv_translate_replay brackets every block with
   these two, so only the block being looked up is served from it -- a caller that hashes, changes its
   buffer and hashes again (hv_trans_cache_fingerprint reuses one word) gets its own value. */
void hv_trans_cache_hash_memo_arm(void);
void hv_trans_cache_hash_memo_reset(void);

/* What this build's emitter writes: the format string, the emitter knobs and whatever the caller adds
   (a block's flags, the block's size). A file with another value is refused. */
uint64_t hv_trans_cache_fingerprint(const int *knobs, size_t nknobs, const void *extra, size_t extralen);

/* Write the cache to `path` (magic, version, fingerprint, counts, entries, plans). Plans are
   written grouped by guest page, so the ones a page shares are one read away on the next load.
   The file is written beside `path` and renamed over it, so a write that is cut short (a kill,
   jetsam) leaves the previous file whole. Returns 0 on success, -1 on any I/O or validation
   failure. */
int hv_trans_cache_dump(HvTransCache *c, const char *path);

/* Read `path` into `c`, replacing its contents, and build the lookup index. The plans themselves
   are mapped, not copied, when the file is at least as large as this cache's arena; a smaller file
   has its plans mapped over the front of the room this boot asked for. Either way nothing is
   read at the start: a page of the file faults in when one of its plans is asked for. Validates
   magic, version, fingerprint, counts and the file's exact length -- a plan that does not parse
   is not refused here (that used to fault the whole file in to find out); the replay skips it
   and translates the block. Returns 0 on success, -1 on any failure (the cache is left empty). */
int hv_trans_cache_load(HvTransCache *c, const char *path);

/* The same, and which check refused the file: `*refused` is one of the values below (LOADED when
   it loaded), so a boot that refuses a file says which check it was -- another format, another
   build's or another set of engine settings, cut short, an entry, a plan that does not read as
   this build's -- beside the path it prints. */
enum {
    HV_TRANS_CACHE_LOADED = 0,
    HV_TRANS_CACHE_LOAD_MISSING,     /* there is no file at the path yet (the first boot's ordinary case) */
    HV_TRANS_CACHE_LOAD_OPEN,        /* it cannot be read (an I/O error) */
    HV_TRANS_CACHE_LOAD_FORMAT,      /* it does not read as a cache (another format, or a write that never finished) */
    HV_TRANS_CACHE_LOAD_HEADER,      /* it is short of its header (a write that stopped partway) */
    HV_TRANS_CACHE_LOAD_FINGERPRINT, /* it is from another build or another set of engine settings */
    HV_TRANS_CACHE_LOAD_COUNT,       /* it names more plans or a longer arena than this build writes */
    HV_TRANS_CACHE_LOAD_LENGTH,      /* it is short or torn (its header, entries and plans do not add up) */
    HV_TRANS_CACHE_LOAD_ENTRY,       /* it has an entry that names a plan outside its arena */
    HV_TRANS_CACHE_LOAD_MEMORY,      /* it could not be given the memory it needs */
    HV_TRANS_CACHE_LOAD_PLAN,        /* kept for the numbering: a plan that does not parse is skipped at replay, not refused at load */
    HV_TRANS_CACHE_LOAD_INDEX,       /* it could not be indexed */
};
int hv_trans_cache_load_why(HvTransCache *c, const char *path, int *refused);

/* Keep the plans that making room drops, in `path` + ".spill":
   a ring of `mb` megabytes that a replay which misses the arena asks. Nothing is read at start-up
   -- the file is mapped -- and it is never rewritten, so a plan costs one write in the boot that
   drops it rather than a rewrite of the whole file. Every dropped plan is written, replayed or
   not: the arena turns over in seconds and the code cache keeps a block for minutes, so a plan
   is dropped long before its block comes back, and gating the write on an arena replay left a
   whole boot's log at 0 written. `mb` below 8 turns it off; the file is refused (and
   reformatted) when the emitter's fingerprint differs, like the cache itself. Returns 0 when it is
   on, -1 when it cannot be opened (the cache then works as it did). */
int hv_trans_cache_spill(HvTransCache *c, const char *path, size_t mb);

/* Keep one plan in the spill directly, for a block the arena's recording gate did not keep (core/translate.c's
   record_plan: room in a warm arena goes to blocks that came back): the block is still one the code cache will
   take back, and the spill is where its plan can be replayed from until it is asked for twice. Builds the plan
   blob in a per-thread scratch buffer and appends it to the ring under c->lock. One boot appends only the cold
   budget (`hv_trans_cache_spill_cold_budget`, half the ring clamped to 64..512 MB): a caller past that gets -1
   and records nothing, see hv_trans_cache_spill_full. Returns 0 when it went in, -1 when there is no spill, its cold budget is spent,
   or the plan does not fit the format. */
int hv_trans_cache_spill_put(HvTransCache *c, const HvTransCacheEntry *e, const HvTransCachePlan *p);

/* Bytes of cold plans this boot may append to the spill: half the ring (64..512 MB) raised to a
   quarter of the arena when that is larger (never past a ring of at least 64 MB), or HV_SPILL_COLD_MB
   when set. 0 when there is no spill. */
uint64_t hv_trans_cache_spill_cold_budget(const HvTransCache *c);
/* Bytes of the spill mapping (its ring), 0 when there is none. */
size_t hv_trans_cache_spill_bytes(const HvTransCache *c);

/* 1 when a cold plan would not be taken: no spill at all, or this boot has appended its HV_SPILL_COLD_MB of
   them. The recording gate asks before it builds a plan, so a block past the budget costs nothing. */
int hv_trans_cache_spill_full(const HvTransCache *c);

/* Find a spilled plan. 0: `*out` views the mapping and is valid until the next spill; -1: it is
   not there, or it was made from other guest bytes. `code` and `avail` are checked against the
   record's own length and hash when they are given (the replay path); NULL skips that check.
   `anchor` is the probe anchor for va (0: the raw space only). */
int hv_trans_cache_spill_plan(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                              const uint32_t *code, uint32_t avail, HvTransCachePlan *out, uint64_t anchor);

/* The same for a caller that already holds the cache's lock (the replay path, which reads the
   arena under it as well): 0 and the record's length in guest instructions, or -1. `found`, when
   given, receives the record's own entry, for promoting it into the arena. `anchor` is the probe
   anchor for va (0: the raw space only). */
int hv_trans_cache_spill_replay(HvTransCache *c, uint64_t va, uint64_t pa, uint32_t flags, uint64_t hash,
                                const uint32_t *code, uint32_t avail, HvTransCachePlan *out, uint32_t *ninsns,
                                HvTransCacheEntry *found, uint64_t anchor);

/* The content-addressed spill lookup: the same VA, flags and guest bytes, in whatever physical page the
   record was made from. The record's own hash is checked against `code` with the record's length, and
   `pa` receives the record's physical page (the replay moves the plan's RAM pointers by its delta).
   `found`, when given, receives the record's own entry, which is what promoting it into the arena
   needs. `anchor` is the probe anchor for va (0: the raw space only). */
/* The same lookup for a caller that already holds c->lock (core/translate.c's replay_fill runs
   under hv_translate_replay's hold); the public form locks for everyone else. */
int hv_trans_cache_spill_replay_content_locked(HvTransCache *c, uint64_t va, uint32_t flags,
                                               const uint32_t *code, uint32_t avail,
                                               HvTransCachePlan *out, uint32_t *ninsns, uint64_t *pa,
                                               HvTransCacheEntry *found, uint64_t anchor);
int hv_trans_cache_spill_replay_content(HvTransCache *c, uint64_t va, uint32_t flags,
                                        const uint32_t *code, uint32_t avail,
                                        HvTransCachePlan *out, uint32_t *ninsns, uint64_t *pa,
                                        uint64_t anchor);

/* Flush the spill's mapping and release it (hv_trans_cache_free calls it). */
void hv_trans_cache_spill_close(HvTransCache *c);

/* Env hook: a path the cache should use, from HV_TRANS_CACHE (or, failing
   that, HV_TRANS_CACHE_PATH / HV_CACHE_FILE). Returns NULL when none is set
   or the value is empty. */
const char *hv_trans_cache_env_path(void);

/* Env hook: a path to dump to (HV_TRANS_CACHE_DUMP, else HV_TRANS_CACHE). */
const char *hv_trans_cache_dump_env(void);

/* Env hook: a path to load from (HV_TRANS_CACHE_LOAD, else HV_TRANS_CACHE). */
const char *hv_trans_cache_load_env(void);

/* This boot's text anchor -- where the guest's kernel image sits (the verified vmm-present
   handler, found once every boot by host/legacy_vmm.c). Plans recorded under an earlier one
   replay with their guest addresses moved by the difference, and their keys are found by the
   invariant both boots compute for the same block. Until one is known the cache answers only
   what this boot recorded under no anchor and what no slide ever moved. Safe to call again
   with the same value. */
void hv_trans_cache_set_anchor(HvTransCache *c, uint64_t anchor);

/* The anchor a block's plan is recorded under: the boot's text anchor when the block sits inside
   the slid image (its addresses move with the slide, and the plan can be rebased on the next
   boot), 0 when no anchor is known yet or the block is outside it. The recording path asks this
   with the machine's anchor and the block's VA. */
uint64_t hv_trans_cache_entry_anchor(uint64_t anchor, uint64_t va);

#endif /* HENGEVM_TRANS_CACHE_H */

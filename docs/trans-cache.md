# Persistent translation cache

Henge can keep the code it translated for a guest and place it again on the next boot, so the
instructions a boot runs first are not decoded and emitted a second time. It is a cache: a block it
cannot vouch for is translated as usual. Henge itself turns it on, at `Documents/tmp.cache`; off a
Mac it waits for a path, because there is no one directory a bench's cache belongs in.

## Turning it on

In the app nothing needs doing, and the cache is each Mac's own: `EngineTuning.setTransCache`
(SessionView.run and the installer, after `apply()`) sets `HV_TRANS_CACHE` to
`Documents/caches/<machine id>.cache` before that Mac starts, and what making room drops is kept
beside it at the same name plus `.spill`. Two guests then keep their warm caches however often the
other runs in between — the one shared `tmp.cache` the releases before per-machine ones used made
the last guest's plans evict the earlier one's. A machine's cache files go with it when the machine
is deleted. A line in `henge-env.txt` still comes last (it is read after every choice in `apply()`,
and `setTransCache` leaves the variable alone when it is already set), and an empty value turns it
off:

```
HV_TRANS_CACHE=
```

Off the app, or to put the file somewhere else:

```sh
HV_TRANS_CACHE=/path/to/trans.cache
```

`HV_TRANS_CACHE_LOAD` and `HV_TRANS_CACHE_DUMP` override the path for reading and writing. Inside
Henge, a line in `Documents/henge-env.txt` is passed to the engine, so the Mac's name can carry it:

```
HV_TRANS_CACHE=/var/mobile/Documents/tmp.cache
```

The log says what happened at both ends:

```
hengevm: trans cache: 23118 plans (18.4 MB) from /var/mobile/Documents/tmp.cache
hengevm: trans cache: wrote 23118 plans (18.4 MB) to /var/mobile/Documents/tmp.cache
```

## What it stores

A plan is what `hv_translate_emit` produced for one block, before `hv_translate_place` patched
anything: the hot part's words, the cold part's (with the literal pool), the branches between the
two parts, and the chainable exits with where each goes. Replaying one fills the emitter's buffers
and returns, so the caller's placement -- patching, chaining, the slot a chain goes through -- runs
exactly once, as it does for a fresh translation. It used to place here as well, which cost two
copies of every replayed block in the JIT region and wrote the first placement's patched words back
into the cache (see the note on `hv_translate_replay` in `core/translate.c`).

Nothing in the file is a host address. Each pool value carries what kind of value it is, marked
where the emitter puts it (`put_lit`, `put_lit_ptr`, core/translate.c), never guessed from its
number: a guest address can fall inside a host mapping's range and a constant can sit next to a
symbol. A constant (`HV_TC_POOL_PLAIN`) is stored as written and never moves. A guest address the
emitter built from the block's own PC (`HV_TC_POOL_PC` -- branch targets, exit PCs, what ADR/ADRP
or a literal load builds) is stored as written and moved by the block's slide on replay. A packed
record (`HV_TC_POOL_PC48`) keeps a canonical guest address in its low 48 bits with flags, an op
word or refill parameters above it: exit site data, xjump data, and a helper record are one entry
each, and only the low 48 bits slide. A TLB exec key (`HV_TC_POOL_EXEC_KEY`, `hv_exec_key` of a
target page and the recording run's host addend) is not an address that slides: after a slide its
check misses (both the key and the baked TLB slot index are the old ones) and the exit takes its
slow path, which is correct at any slide. The two values that are host pointers (the RAM region's
host pointer and its per-page code map) are written as an offset and the region's index, and
placement turns them back into this run's pointers. Each exit stub carries a 32-bit slot number,
left zero by the emitter: `hv_translate_place` patches the stub's `bl` to the chunk's shared
chain trampoline, writes the slot number it gave that exit (and the slot's target guest VA in the
machine's side array) into the copy about to go to the JIT, so a replayed block's stub names the
slot replay took for it and not the one the plan was recorded with. Placement gives the slot the rest of its state too: the cross-page addend is not in the
file either (the emitted check's key names the one it was made with), so it is looked up again
for the block's pages -- a slot handed out again holds nothing of whatever exit used it before, a
flush or an eviction (its chain, its page list entry, its addend), and the target's page being
the block's own is what says it chains within the page. A block whose pool holds a host address
the format cannot state (a pointer into no RAM region, or a stray value inside the JIT region) is
not cached at all.
A flat plan (`HV_K2`: the cold code and pool inside the hot part, in the order written) keeps its
pool inside its hot words, so `pool_at` counts into `nhot` there rather than `ncold`.

## What makes an entry usable

The exact guest bytes. An entry keeps the FNV-1a of the instructions it was translated from, and
`lookup()` compares it against the page it is about to translate, at the same VA and flags.
So a cache from another macOS build or another machine is skipped block by block,
and a page whose code changed never runs a stale translation.

A plan from another boot is replayed at this boot's addresses. An entry carries the text anchor of
the boot that recorded it -- the verified vmm-present handler, found once every boot
(`host/legacy_vmm.c`, `HV_TRANS_CACHE_SET` through `hv_trans_cache_set_anchor`) -- and the lookup
keys are published in the invariant, the VA less that anchor, which is the same value every boot
computes for the same block. Placement (`use_plan`, `core/translate.c`) moves the plan by the slide
the block itself moved: the anchor difference, which the invariant lookup makes exactly the
distance between the address the block was recorded at and the address it is placed at. What moves
is decided by each pool value's kind (`HV_TC_POOL_*`): a guest address built from the block's PC
slides with the block, because it is what the same instruction computes at the new PC -- whatever
the guest did to its image, since the bytes' hash says the same instruction is here; a constant
does not; a TLB exec key misses into its slow path; host pointers are rebuilt from this run's
mappings; and placement rewrites the exit stubs' slot numbers and side-array targets (the site
records, and the stub's slot number the chain thunk uses on a chain miss). The bytes' hash still
decides: a plan
is answered only where those same bytes sit at the invariant address, so a plan whose block slid
by some other amount is simply not found. A plan recorded under no anchor (nothing was known yet,
or the block is outside the image: user code, iBoot) is keyed by its raw VA and physical page and
is answered only there. The physical page may differ only when the plan holds no host pointer into
a RAM region: the cache also indexes entries by (VA, flags) and hashes the page with the entry's
own length. A plan with such a pointer -- a fast memory access's literal, an offset into the region
or its code map -- names the page it was made in, so it is replayed only for that physical page.

The whole file is refused when the emitter's fingerprint differs -- the format's version, every
knob, `HV_MAX_BLOCK_INSNS`, `sizeof(HvBlock)` and whether the machine chains and takes slow memory.
The per-block hash cannot see that case: the same bytes translated by a different emitter.
`hv_translate_emitter_stamp` (`__TIMESTAMP__` of `core/translate.c`) is part of the fingerprint too,
so an emitter change refuses the file even when nobody bumped the format string -- which is how a
file written before replay stopped placing its own plan went on being replayed after that fix.
The fingerprint also takes `HV_GUEST_CACHE_ID`, which the app sets to the Mac's own id at every
boot (EngineTuning.setTransCache): the same bytes in another guest's kernel -- two macOS kernels
are linked at the same fixed addresses -- pass the per-block hash, the content lookup names no
physical page, and the slide between two different kernels' anchors means nothing, so a Sonoma
boot handed a Mac17,13 boot's file answered its plans and fetched abort at the other kernel's
text. With the tag, the file is refused whole.
The format is at version 29: the outlined shared thunks (`HV_OUTLINE`: a return, a call's
return-table store, an indirect branch's lookup and the dispatcher exit branch to new chunk
trampoline entries), one-word MOVZ/MOVN constants, the HvCpu code-page pointer for IC IVAU,
groups past in-block conditional branches and superblocks to the block limit changed the emitted
words and the rel targets, so a version 28 file is refused whole. The earlier version 28 had a
DSB's plan carry the `HV_OP_BARRIER` helper record (op 14) where
versions through 27 held the bare barrier word, since a DSB must wait for any deferred broadcast
TLBI acknowledgement the CPU still owes (`docs/architecture.md`, `HV_TLBI_DEFER`). Version 27's
entries carry a 24-bit fingerprint of the block's first words
(record bytes 37..39; the `used` mark moves to the top bit of `plan_len`), and whose content and
spill keys include it: a one-page user anchor makes a block's invariant just its in-page offset, so
plans of every code page at that offset share one key, and without the fingerprint the content
chains and spill probe windows filled with them. Version 26 followed `put_call` taking its
return-table slot from the runtime return address; version 25 let a site's slot field carry
`HV_TC_SITE_UNIT` for a page unit's direct branch, whose word is a B to its cold fallback rather
than a chainable exit's stub.
Version 24 followed the indirect-branch cache going from two ways in 131072 sets to eight ways in
32768 (the inline set-index width and shift change in every indirect branch and xjump) and the
compact plan records -- a 16-byte header with 16-bit counts, 6-byte links and 24-byte exits, so a
version 23 file's plan blobs are read at the old offsets; earlier bumps covered the inlined CLREX,
elided hints and fused ADR/ADRP+ADD pairs (version 14), groups refilling their TLB range through
`HV_OP_GROUP` and the shared cold indirect-branch/return tails (version 15), EL0 DAIF and spurious
ICC fast paths (version 16), unchanged TTBR writes and the inline CNTV_TVAL_EL0 write (version 17),
inline AT S1E1/S1E0 reading `PAR_EL1` from a hit (version 18), the direct `hv_gic_fast_entry` ICC
paths (version 19), the 16-bit TLB and ICC_IAR0/EOIR0 (version 20), the shared TLB-miss descriptor
with its placement-patched retry offset (version 21), the reordered `HvTlbEntry` LDP tag+addend
load and 4 KB-aligned base (version 22), and the return tables before the TLB with the shared chunk
loaders (version 23); an older file holds the larger or helper-calling words and is made again.


## The anchors a plan is recorded under

A plan's entry carries the anchor its addresses were read under. The kernel image's blocks carry the
boot's text anchor (the verified vmm-present handler): the image slides as one piece every boot, and
`VA less the anchor` is the invariant both boots compute for the same block, so another boot's plan is
placed at this boot's addresses, moved by the difference. Everything else used to be recorded raw, by
its VA -- which is why a warm file answered a boot's desktop hardly at all: the dyld shared cache
slides per boot, an app's binary per process, and 35-65% of a desktop boot's translations were fresh
decodes of code the last boot had already translated.

User mappings are anchored now too (`core/anchor.c`). A block's anchor is the base of the contiguous
mapped, readable run its page sits in, found by walking the guest's page tables down from the block's
page until the run ends (a hole -- an image's PAGEZERO -- or an unreadable page) or the dyld shared
cache header's magic shows. A page whose access flag was cleared (xnu ages pages that way) is still
part of the run: the descent accepts an access-flag fault as a mapped readable page, so an aged
mapping does not split into one-page anchors and the shared cache's `dyld_v1` page is reached (and
pinned) even with its access flag clear. Inside the macOS shared region (`0x180000000` to
`0x280000000`, where the dyld shared cache is mapped) the cache's pages fault in lazily: a page
whose entry is not present yet is skipped as a hole, not taken as the mapping's end, so the
descent reaches the `dyld_v1` header page from any block in the cache and publishes one pinned
extent for it. The same build lays the same mappings out the same way every boot, so the
invariant holds for them as it does for the kernel's, and it holds across processes too: two processes
map the same binary at different slides, and both compute the same `VA less the base`. Discovery runs
once per run per boot, on the translating CPU's thread (one `user mapping anchored at` line per
mapping); a descent that runs out of steps publishes the range it walked as one without an anchor, so
a mapping whose base is far above the block costs one bounded walk and nothing after. Each thread
keeps the answer for the pages it has asked about (the extent, or that the page has no anchor) in a
256-slot cache in front of the registry, so every lookup of a page is a slot check rather than a scan
of the 2048 extents; a descent that meets an extent it already reached grows that extent directly,
without the registry's mutex or a scan, and once the registry is full no further descent is paid (a
page outside every extent records raw and is remembered as unanchored). `HV_ANCHORS=0` records user
blocks by their raw VA again. A user mapping whose file-backed code pages fault in lazily can be
anchored to its lowest present page on one boot and to a lower run on another, so the anchor base is
not stable for app mappings; the content lookup therefore keys on the block's in-page offset (below)
and a replay's slide is the block's current VA less its plan's VA, which does not depend on the anchor.
The exact `(VA, PA, flags)` key and the placed-code image still use the anchor.

## When it is used

On a miss in `lookup()`, before translating: a matching plan is placed instead. Nothing is placed
at start-up, which is the mistake phase 2 made -- replaying there ran before the firmware was in
guest RAM, so the bytes were not there to check, and every entry whose page generation matched
(which a fresh boot's all do) placed whatever memory held at the time.

A full flush keeps the plans: a plan is the translation of a page's bytes, and those do not change
because the JIT region was emptied. Replayed blocks are re-chained to the same targets as fresh
ones, and their exit slots are handed out again -- a slot number means nothing across a boot.

## What a lookup costs

A miss asks up to four places: the arena by exact `(VA, PA, flags)` key, the arena again by content
(the same VA and bytes in whatever page they are in now), and the spill by each of those. Every one
of them hashes the block's guest bytes, so the hash is paid once and memoized for the length of the
lookup (`hv_trans_cache_hash_memo_arm`), and it is computed eight bytes a round rather than one --
a byte at a time was a serial chain of 512 multiply-and-xor rounds for an ordinary block, four times
over, before the decoder had started.

The content index is per **exact block key** -- the block's in-page address (its offset inside the
16 KB page, independent of the mapping anchor), which of the two spaces it is in, its flags and a
24-bit fingerprint of the block's first up to four words (`hv_trans_cache_code_fp`) -- not per
guest page: one probe names that key's slot in the table, and the slot heads a chain of the key's plans
(`content_next`, usually one), walked newest first. The fingerprint keeps plans of different code
pages from sharing a chain when their page offset and first words match; entries filed without one (0)
keep the old key and lookups fall back to it. The spill directory is keyed the same way (spill
version 5). Looking up a block
that is not cached used to
walk every other plan of its 16 KB page (up to 128 entries of the entries array, under the cache
lock), which on the 2026-12-27 warm macOS 27 boot made translation and lock waits 5-10x slower than
the emitting itself; a block that is absent now costs one probe and one compare. The walk is bounded
(`HV_TC_PAGE_PROBES`), so a key that somehow holds thousands of plans costs a bounded walk and then
translates as usual. The chain is O(entries) to build. The table used to put every plan of a page
into the open-addressed probe run itself, which made each rebuild cost entries x blocks on one page
probes -- the work a turn-over does with the cache's lock held.

A plan the spill hands back is put into the arena on the way (`hv_trans_cache_promote`), marked as
one that came back. The arena is a window of a few hundred thousand plans and the spill is a ring of
millions; without this, a block replayed a thousand times from the file was a ring walk, a hash, a
parse and a copy every one of those thousand times, and a session's hot set never collected anywhere
the replay path reads first.

## Reading it

A load maps the file's plans (`MAP_PRIVATE`) instead of copying them into a heap arena. When the file
is at least as long as the arena `HV_TRANS_CACHE_MB` asks for, the whole arena is the file's mapping
and the configured capacity is the file's length. When it is shorter, the file's arena pages are
mapped over the front of one anonymous reservation of the configured size: the plans are a view of
the file's own pages and recording grows into the anonymous tail (or a hole a turn-over frees) up to
the configured capacity. A start costs no arena-sized read and no arena-sized heap; a plan is faulted
in when it is first replayed, and a page written (recording, or a turn-over reusing a dropped plan's
bytes) is copied once and stays private to this boot. An empty file has no arena pages to map and
takes the lazy zero-filled heap arena instead. A loaded cache gets entry headroom (an eighth more,
plus 256, and never less than the entry capacity the boot configured for its arena) so that
recording does not start by evicting or stop at the file's size while the configured arena still has
room.

## Writing it out

The file is written beside itself and renamed over itself, so a write that is cut short (a kill,
jetsam, a device shutting down mid-write) leaves the previous cache whole instead of truncated. It is
written:

- when the machine ends (`hv_machine_free`), unless no dump path was given;
- every `HV_TRANS_CACHE_SAVE_SEC` seconds while the Mac runs (300 by default, `0` for only at the end);
- when the app goes to the background (`henge_vm_trans_cache_save`), because iOS can kill a
  backgrounded app without the engine's own stop path ever running.

The dump takes a snapshot of the entry table under the cache's lock, then reads the plan blobs straight
out of the arena into the file while a `saving` flag keeps recording and promotion off the arena, so
no second copy of the live plans is made: on a device near the app's memory limit that copy was the
save's whole cost, and a 1.5 GB arena made the cache cost twice its plans at exactly the moment
jetsam looks hardest. Blocks translated while a dump runs are simply not recorded in the arena (the
JIT still runs them); recording resumes as soon as the last blob has been copied, before the file is
flushed and renamed. The order and offset arrays are the only extra memory a save needs, a few bytes
per entry rather than the plans themselves. A boot that dies at a save -- the background save is the
likeliest moment, since that is when iOS is looking -- still comes back with whatever earlier file
was whole, and `HV_TRANS_CACHE_MB` lower if its cache was too big. The blobs are written grouped by
guest page and VA rather than in translation order, so the plans one page owns are one file page
apart when the next load maps them; the entry table keeps its own order and each entry's offset
follows its blob.

## Bounds, and what happens when they are reached

The cache holds 1.5 GB of plans per boot by default, whatever the code cache is, and the code
cache's own size when that is above 1.5 GB (the 1.8 GB choice gets 1.8 GB; `HV_TRANS_CACHE_MB`
names the arena exactly, up to 4 GB -- the most a 32-bit plan offset can address) and between 65536
and 8M entries, sized from the arena at about one plan in 352 bytes (the compact plan format's
measured mean was 353.3 B in the 2026-12-27 macOS 27 log, build 4af7f0d; it was 384 before and
448 before the header, link and exit records shrank, which left the entry table at 95% when a loaded
file held 87% of the arena's bytes). The entries used to stop at
65536 whatever the arena was, which capped a boot at about 30 MB of plans however much room it had
been given. The spill below is where a bigger cache really lives:
it is the size of the code cache, and it is written as plans are dropped rather than copied whole at
a save.

What making room drops is not lost: it goes to the spill file (see below). A boot that first fills it cannot keep anything more once full, so making room
matters: a full cache drops the oldest plans **nothing replayed since the last turn-over**, then
frees **a quarter of the arena**, and only if that was not enough does it drop the oldest of the ones it did
replay. It used to free a quarter and then compact the survivors down the arena, which is where a
turn-over's seconds went; the drop is a run of set bits now (see below), and a half-arena drop was
tried for fewer turn-overs, but the 2026-12-27 log spent 391-396 ms in the `free` phase of one
1,048,577-plan quarter-drop under memory pressure, so a quarter keeps the guest-visible stall bounded
and the retention window three quarters wide (`core/trans_cache.c`, `make_room_locked`). The mark is
spent by the turn-over that honoured it: a plan kept by one turn-over is kept by the next only if it
is replayed again in between.

### A turn-over moves no plan

The arena's free space is a bitmap, one bit per eight bytes (`free_map`, `HV_TC_UNIT`), set when the
plans that went left those bytes behind and cleared when a plan takes them. A dropped plan is a run
of bits and nothing else: the surviving plans keep the offsets they were written at, and the loop
that used to `memmove` them down is gone. What a turn-over costs now is the drop choice over the
entry table, the surviving runs of the entry table moved down, and the two indexes built again --
milliseconds. The used marks are a bitmap over entries (`used_bits`) rather than a byte in every
entry, so clearing them is one small `memset` and the surviving entries are moved with `memmove`:
the 2026-12-26 log (build `dc64c73b77bf`, 3.07M plans loaded) had one turn-over spend 447 ms in
that `free` phase over the 3.4M-entry table, mostly touching every line to clear a byte and copy
entries one at a time. The used mark rides the top bit of the record's `plan_len` field (the three
bytes after `ninsns` hold the fingerprint), read into the bitmap at load and written back from it on a dump.

It has to be this way on a device. Compacting the arena was the largest stall in the engine: the log
of 2026-12-23 (iPad Pro M4, `henge.log`) has eight turn-overs of `1175` to `8746 ms`, every one of
them `move` (`making room took 8746 ms (... moved 192.0 MB ... move 8743 ms)`), with `blocks/s 0`,
`GPU frames/10s 0` and `display swaps/10s 0` through the perf window that contained one of them and
1.12 s of process CPU in those 10.16 s: the thread was not copying, it was faulting, and nine guest
CPUs were parked on the cache's lock behind it. The arena is old, cold memory that iOS has
compressed (`phys` 5.2 GiB against `resident` 3.8 GiB in that log), the compaction's destination was
its coldest end, and the same 192 MB took under 100 ms earlier in the same session -- the bytes did
not change, the memory state did.

`compact_locked` still exists and is still the only thing that moves a plan, but it is a knob now
(`HV_TRANS_CACHE_PACK`, off by default). Runs are taken from exact-size free lists over the bitmap
(`core/trans_cache.c`): a plan asks for its own size in O(1), else splits the smallest larger run, and
adjacent runs are merged as they are given back through a boundary table kept beside the records (no
arena page is written to drop a plan). Before these lists, every allocation after the arena's first
turn-over searched the 24 MB free map bit by bit under the cache's lock -- 128 KB around the cursor,
then a 2 MB window, then the whole map -- while every other CPU waited on it; the 2026-12-28 log
(build `2bcb1036a582`, 1.5 GB arena) shows one turn-over at 57 s and then 10-40K blocks/s translated
with translate time at 113-195% of wall time and the host process using half a core. A mark only the
bit map has is still found by the scan (when `free_units != free_tracked`, which the lists keep equal
whenever every free unit is theirs). A scattered arena whose holes no run can hold turns over with a
batch drop of the oldest entries (a thirty-second of the table) rather than one plan, and the gate
also reads the entry count against the same warm percentage as the arena's bytes (plans average under
the 352 bytes an entry is sized for, so the table can fill before the byte gate trips). A plan no free
run can hold is simply not recorded now, which the block pays for as a re-translation the next time it
runs; `HV_TRANS_CACHE_PACK=1` (or `on`) restores the pass for a boot that would rather have the plan.

What gets recorded is filtered for the same reason. A boot translates about 4M blocks, and the 24 MB arena that came before this held about 46K plans -- a second or two of work -- so recording every block kept the newest sliver
of the boot and dropped the rest (9.48M plans recorded and 9.48M dropped in five minutes). A block that
has not been translated before in the current window is recorded in the arena while the arena is below
its warm threshold (90% of the capacity by default, `HV_TRANS_WARM_PCT`), and past that the room goes to
blocks that came back. If the arena is warm and past the threshold the plan goes to the spill instead
while its cold budget lasts. "Live" is the bytes the plans hold (`arena_live`), not the arena's high-water mark: with a free list the arena
keeps its holes, so the high-water mark says nothing about how much of it is worth defending. The
window is a 1 MB bitmap of (VA, PA, flags) keys, cleared whenever making room turns the arena over, so it
means "translated twice since the last turn-over", not "ever".

A field log (2026-12-15, macOS 27 setup) is why: 819K plans evicted in 11 minutes with 390K of them
(48%) replayed from the spill afterwards. The mark was set by a replay and never cleared, so after
the first turn-over nearly every plan that had ever come back stayed marked, and the first pass had
only what had never come back to drop from -- record order, the same order the code cache's ring
evicts by.

With a spill file the block is not lost when the gate skips the arena: its plan goes straight to the spill
(`hv_trans_cache_spill_put`), so a block the code cache takes back can still be replayed from the ring
rather than decoded again. A block sits in the code cache for minutes and the arena turns over in seconds
when cold plans fill it (the 2026-12-09 log recorded 8.8M plans into the spill and turned the 256 MB ring
over in about twenty seconds), which is why the gate still decides what the arena keeps; the spill is the
ring the rest waits in.

That path is what the arena's gate does not bound, so a budget does: one boot appends at most
`HV_SPILL_COLD_MB` of these plans, and past it a skipped block is recorded nowhere. The budget is
not a nicety. The gate does not slow recording down, it moves it, so without one every block the guest
translates was appended to the ring: a macOS boot is about 4M blocks, 2.4 GB of writes, the 2 GB ring
wrapped inside the boot, and the guest's own disk waiting behind the host's writes on the same flash. The
boot of build 0929f69 was slower with a cache file in front of it than a boot without one, and froze for
seconds when the ring wrapped and the release synced it. What skipping past the budget costs is the replay
of a block the code cache lets go before it is translated a second time; that second translation marks it
hot, and the arena keeps it then. What making room drops is not counted against the budget: the arena
turning over is the rate the ring is sized for.

The default is half the ring now, 64 MB at least and 512 MB at most (`HV_SPILL_COLD_MB` names it
exactly): the old eighth pinned both the app's 256 MB and 512 MB spill choices at 64 MB, which the
2026-12-26 macOS 27 log spent in the first half of the boot while the arena still had 430 MB free. A
cold plan written this boot is what the next boot finds first — plans are rebased to any boot's slide,
so they replay wherever the guest chose to put the same bytes — and a boot's cold appends are a small
part of what a warm ring holds. The writes are bounded by the ring either way: 2.4 GB of them would
wrap even this. The gate's admissions, spill-only plans, drops and turn-overs are printed in the
trans-cache stats and save lines.

A boot started from a file is warm only when the file covered at least half the arena: a tiny
leftover file (the logs' iBoot-only cache from failed boots) is a cold boot with somewhere to start.
A warm cache records first-seen blocks into the arena while both they and its entry count fit below
the warm threshold, and past either sends them to the spill while its cold budget lasts; every first
sighting is marked in the hot filter, even while the gate is open, so a block admitted once and asked
for again after the gate closes is admitted to the arena as one that came back instead of waiting
for a third sighting. Once the
arena is full making room prefers plans not replayed this boot.

What making room keeps across a boot, it knows from one bit. Each entry's record has a bit for "something
replayed this plan in the boot that wrote it" (the top bit of `plan_len`), and a load reads it back into the
`used_bits` bitmap. Before
that the loaded cache was dropped by insertion order: the eviction's first pass is "the oldest plan nothing
replayed since the last turn-over", and at a warm boot's first eviction nothing has been replayed yet, so
it threw away the previous boot's first plans -- which are the ones a boot runs first, so exactly the
ones worth keeping. The loaded bit is honoured by that first eviction and spent by it.

Fix a file that a new emitter cannot read by deleting it: a cache from another fingerprint is refused
whole, and one whose plans do not parse is refused whole too, so a bad file costs a cold boot, never a
wrong translation.

## What making room drops is kept

A plan that the arena cannot hold is appended to
`<cache path>.spill` (`HV_TRANS_CACHE_SPILL_MB` megabytes; the app's Spill size choice starts at 512 MB,
the engine's own default is 256 MB, and `0` turns it off) instead
of being lost, and a replay that misses the arena asks that file before it decodes anything. The file
is a mapped ring: a page of header, a directory of 16-byte slots and a region of records. A record is
the entry's key and hash, its length and the plan blob exactly as the arena holds it; the directory
holds the (VA, flags, fingerprint) key's low 32 bits, the record's offset, the stamp it was written
with and the fingerprint (its fourth word; 0 for records filed before fingerprints). The
physical page is checked only by the exact lookup; the content lookup keeps the same VA and bytes
and lets the page move, but only a plan with no RAM pointer is accepted from it. Each plan is
written once, when the arena drops it or skips it, and nothing is read at start-up.

Every plan that making room drops *can* be written, and it is written only when `HV_SPILL_DROPS=1`
asks for it. That is what the boot of build `7f4c466faa98` says the write is worth: 1538211 plans
appended, of which the gate's cold ones were 64 MB (about 100k) and the rest were the arena's drops —
~900 MB of flash in one boot, written where making room runs, with the cache's lock held. The
`making room took` lines of that boot are 2600, 3827, 2312, 1914, 1596 and 1479 ms; the ones that took
108 ms are the same turn-over with less written behind it. What those writes bought was 963730
replays, each of a plan used once, against some 30M blocks the boot translated: about 3% of the
translation, for the stall and the flash. Left on, the ring still holds what an earlier boot put in it
(nothing is written over until the ring wraps), and the recording gate's own plans still go in.

The ring wraps when it is full and overwrites its oldest records. A slot that still names an
overwritten record cannot hand back another block's plan: the lookup compares the slot's stamp with
the record's, and then the record's VA, PA (for the exact lookup), flags, guest length and FNV-1a,
and the record's own sum over its header and its blob (written after the blob: a record whose
header's page reached the disk and whose blob's pages did not, from a process that died between the
kernel's writebacks, fails it). Everything is refused but a record that matches on all of them, so
a wrapped ring, a write that was cut short or a file from another emitter costs a translation and
never a wrong one.

This does not make the code cache permanent -- a block must be in the JIT region to run, and that
region is the 1.5 GB the ring already uses -- and it does not make an eviction cheaper: the chains
undone when a segment goes away are still undone. It makes the blocks the ring took back placeable
again without decoding them a second time.

## What the log should say

```
hengevm: trans cache: 23118 plans (18.4 MB) from /var/mobile/.../Documents/tmp.cache
hengevm: trans cache: keeping what it drops in /var/mobile/.../Documents/tmp.cache.spill (256 MB)
...
  trans cache: 24011 plans (256.0 MB of 256.0, 0 evicted), 340 from the file/s, of them 40 from the spill/s (40 promoted/s), 61%, 219 translated/s; spill: 18140 written, 12190 replayed
...
hengevm: trans cache: wrote 24011 plans (24.0 MB) to /var/mobile/.../Documents/tmp.cache; since this boot: spill wrote 18140 (cold 12.0 MB), replayed 12190, promoted 40, evicted 0
```

The spill's numbers are what says whether it pays: plans appended since the boot, how much of that
was written (`HV_SPILL_DROPS`, off unless asked), how much of it was the recording gate's cold plans
(and so how much of the budget the boot spent: half the ring, and there it stopped appending them),
and replays that came from the file rather than the arena. They are on the save line too (`spill
wrote`, `cold`, `replayed`, `promoted`, `evicted`, since this boot), so a log whose `HV_STATS` is off
still has them at every save. With the drop writes off, `written` should be about the cold plans the
gate appended and nothing else; with `HV_SPILL_DROPS=1` it should be close to the plans the arena
dropped (the `evicted` count) plus those. A `written` stuck at 0 was the bug this section used to
have (only replayed plans were written, and the arena drops a plan long before its block comes back).
A zero `from the spill` share in a short boot is normal -- the ring has not given a block back yet.
`promoted/s` is how many of those replays went back into the arena: it should track the spill hits
closely, and it falling behind them means the arena is churning faster than the promotions can settle
into it. The line that says what a turn-over costs is `hengevm: trans cache: making room took N ms
(dropped N plans, N to the ring, freed N MB, holding N MB of N free units, N entries; pick N ms, ring
N ms, free N ms, index N ms)`, printed for any turn-over over 100 ms. `pick` is the drop choice, `ring`
the spill writes, `free` the entry table rewritten and the bytes handed back to the free map, and
`index` the two lookup tables. A turn-over that reads in seconds says the arena is being read or
written, which it should not be: the only line that moves a plan is `packed a scattered arena in N ms
(N entries, N MB held)`, printed when `HV_TRANS_CACHE_PACK` asked for the pass and the whole map
still held no run of the plan's size -- with the knob unset that plan is not recorded and no line
moves a plan at all. The
boot of build `7f4c466faa98` read 2600 and 3827 ms with the drop writes on; the log of 2026-12-22
(`henge2.log`, the iOS build with `HV_SPILL_DROPS` off, every line `0 to the ring`) still read 1512 to
4599 ms; the log of 2026-12-23 read 1175 to 8746 ms with every one of them in `move`, which is the
phase that no longer exists.

The middle line is the interval stats line (`HV_STATS`): what the cache holds, how many blocks came
from it each second, and what share of that interval's translations that was. A second boot whose
share is near zero while the file is not empty is the measurement that says the file is not paying
for itself on that guest.

## What is not tested here

The format, the hash, the index, a file from another emitter, a damaged file, making room when the
arena is full, a turn-over after a load keeping every plan and the index naming its entry again, the
file being replaced whole, a mapped load whose plans still read back, plans
written grouped by page, recording into a mapped cache, a file smaller than the configured arena
(all of it and none of it, including growing past its mapped pages into the anonymous tail), the
content-addressed lookup in the arena and the spill (including many one-page anchored plans at one
in-page offset staying separately findable), a spill hit being promoted into the arena (and the same key twice not being a second
copy), the `used` mark crossing a boot and being what making room keeps first, the hash memo, the
release giving back what is owed from its low end (with `HV_SPILL_RELEASE_MB=0`), the arena's
turn-over gate (arena bytes and the entry-table count), the cold budget (`spill_full`, and a put past
it refused), a hole beyond the short scan window found with no turn-over, the fragmentation branch's
batch drop, and a turn-over leaving every surviving plan at the offset it was written at while the
plan after it takes the bytes of one that went, and the packing pass behind `HV_TRANS_CACHE_PACK`
with the plan it does not record are covered by
`tests/test_trans_cache.c`. Placement
from a plan runs on the same path as placement of a fresh translation and is not exercised without an
arm64 host: the sandbox this was written in can syntax-check `core/translate.c` and compile the cache,
not run a guest. A boot with the cache on, then a second boot, and the two log lines above with the
second boot translating less, is the measurement that says whether it is worth its file.

# Changelog

Henge collects the fixes from the community forks of [Leviidev/Henge](https://github.com/Leviidev/Henge)
into one build, with a few additions, aimed above all at iPad (tested hardware: iPad Pro M4).
Every change keeps its original author in the git history.

## Unreleased

### App records in the placed-code image restore when their mapping appears
- **The 2027-01-02 `JIT_IMAGE=1` log restored 45,930 blocks and left 111,025 "stale" (`henge-prev.log`)**:
  those were user records whose app mappings are not up yet at the text anchor's or the dyld shared
  cache's stop-the-world restore, so every app still replayed its plan (and had no native code back).
  A pending user record now stays in the image file, which stays mapped, with its placed words still
  at the offsets the image gave them; the image version is 3 (`HV_JIT_IMAGE_VERSION`), adding a
  24-bit first-words fingerprint at record bytes 84..87.
- `core/jit_image.c`: records refused at restore with why 10/11 (no mapping/hash at the old VA) that
  are user code are indexed by (in-page offset, flags, fingerprint). `hv_jit_image_user_restore`
  runs from `lookup()` before translation/replay: it hashes the block's bytes, matches a pending
  record, slides the pool and exit targets by the block's new VA less the recording VA, restores
  its hot/cold words, pool, site words and slots at the recorded offsets, publishes and chains it,
  and drops the record from pending. A record whose ring segment was evicted before its app starts
  (epoch changed) or whose build generation was flushed (`jit_gen`) is left to its plan. The
  retained context is freed by `hv_machine_free` (`hv_jit_image_free`).
- Restored pool host pointers now move by the block page's physical delta (`restore_pool`, matching
  `use_plan`), so an app page at a new physical address does not keep pointers into last boot's page;
  records whose pool names another page are still refused. Restored slots also fill
  `slot_site`/`slot_stub`/`slot_cond` for the eviction scan, which the full restore had left unset.
  Capture's plan lookup falls back to the content lookup when the exact `(VA, PA, flags)` key misses
  (a lazily restored app block has no plan under this boot's PA), so a later save keeps its native
  words instead of skipping them as "without a plan".
- Verified on the build Mac: `test_jit_image` (including a new test that restores a program at a new
  VA and new physical page from the retained image with no plan replay and saves it again, 13/13
  blocks), `test_trans_cache`, `test_jit`, `test_aot`, and `test_boot27` all pass. Not booted in a
  guest: a `JIT_IMAGE=1` log should show `N app records kept for their mappings` at boot and
  `image_blocks` rising as apps run, with `trans cache replay` dropping.

### Warm replays key on the block's page offset, not on a mapping anchor that changes with faulting
- **The warm boot with the new knobs off (`henge 2.log`, build `004d8c2557e7`, Mac14,2, 3 CPUs,
  2048 MB, 768 MB JIT, all new knobs off) loaded 4,141,807 plans (1,309.7 MB) and still retranslated
  much of the boot and every app.** At 6 s it ran `translated 146K/s` with `content hits
  54,189/s` against `content misses 83,401/s`, and `from the file/s 62,621` (43%); at 79 s with
  Finder active, content hits were 17,783/s and misses 21,366/s (51% from the file); over the
  session 3 turn-overs evicted 3,431,706 plans and 1,510,724 went to the spill. Each miss was
  recorded as a new plan, filled the arena past its 90% gate, turned it over and evicted the
  warm plans for apps not yet launched, which then missed again.
- **Why a plan whose bytes were in the file missed:** the content table and the spill directory
  keyed a block by `va - anchor`, and a user mapping's anchor is the base of the contiguous
  mapped, readable run found by walking the page tables down until a hole. macOS faults
  file-backed code pages in lazily, so that base is whichever lowest page happened to be present
  when the mapping was first touched: one boot it can be the 16 KB page itself, another a page
  or run far below it. The same block then has a different `va - anchor`, and both the content
  lookup and the spill probe miss even though the bytes and their offset in the page are the same.
  A kernel image and the dyld shared cache are present as a whole and their anchors are stable;
  app mappings are not.
- `core/trans_cache.c`: the content key is now the block's offset inside its 16 KB page (with the
  anchor space, flags and the 24-bit first-words fingerprint, which already split one-page
  anchors). The chain is still verified by the bytes' own hash and length. `core/trans_cache.h`:
  `HV_TRANS_SPILL_VERSION` is 5 and the spill directory uses the same page-offset key; an old
  spill is reformatted on open as any fingerprint change is. `core/translate.c`: `use_plan`'s
  slide is now the block's current VA less the VA the plan was recorded at, exact for any anchor
  or mapping move (the candidate pool, site targets and host-pointer relocation are otherwise
  unchanged). The exact `(va, pa, flags)` key and the JIT image's own geometry are untouched.
- Verified on the build Mac: `build/test_trans_cache` (0 failures), `build/test_jit` (13 programs
  x 2 seeds), `build/test_aot` (62 checks), `build/test_jit_image`, and `build/test_boot27` (45
  checks) all pass; the warm slide replay still places 4099 blocks through content hits. Not
  booted in a guest: the next warm boot's `trans cache replay` line should show content hits far
  above misses and fewer turn-overs (`content misses` was the majority of translations before).

### A page unit's unpatched link looks its target up in the branch cache instead of the dispatcher
- **The 2027-01-02 default-knobs log was slow while the same build with the new knobs off was
  smooth** (`henge.log` vs `henge 2.log`, build `004d8c2557e7`, Mac14,2, 3 CPUs, 2048 MB, 768 MB
  JIT, `HV_PIN_MB=128`): boot ran `blocks 2.4-4.2M/s`, `entries` 95-98% `cached target` with
  `chain fill` 0-3%, and `ijc fills 2.4-4.2M/s` into empty ways; the disabled-knobs run booted
  at `blocks 0.20M/s` with `chain fill` 20-30%. The difference was `HV_UNIT`: a unit link is a
  plain `B` patched only when its target block is in the link's own JIT segment, and any other
  link keeps its cold fallback, which was written as `put_exit_to` — a direct dispatcher exit.
  With multi-CPU/async placement each thread's 1 MB chunk sits in a different segment, so most
  unit links were skipped and every execution of those branches went through the dispatcher,
  where the target was already in the branch cache: the dispatcher then refilled the cache with
  it and entered it again, millions of times a second (chains never formed, and the guest's
  animations stuttered and app launches took about twice as long).
- The cold fallback of a unit link is now the same indirect-branch-cache lookup a slot-less
  branch uses (`put_xjump(e, target, 1)` in `core/translate.c`): an IJC hit branches straight
  to the target block, a miss resolves or exits to the dispatcher once, and the cache fill makes
  the next execution a hit. A cross-segment link stays correct (the segment can still be taken
  back) and no longer pays a dispatcher round trip per execution.
- The fallback is a cold `put_xjump`, so blocks with a unit site gain one pool entry and one
  trampoline branch record; a plan from an older emitter must not replay, and the emitted words'
  fingerprint in `hv_translate_emitter_stamp` changes with it (no format bump needed: the
  emitter stamp is part of the cache fingerprint). Not built or booted in this session: a build
  and the next default-knobs log are the check (`entries` should fall from millions/s with
  `cached target` 98% and `chain fill` 0% to the older mix, and app launches should follow the
  disabled-knobs run).

### The board's machine and CPUs are anonymous memory now, so the app's image stays under the dyld shared cache
- **Builds #474 (`cc5ceaf`) and #475 (`f7b355d`) died at launch on iPadOS 18.1** (iPad Pro 11-inch
  M2, 8 GB, report from a tester): `EXC_CRASH (SIGABRT)`, `Termination Reason: DYLD 1 Library
  missing`, `Library not loaded: /usr/lib/libz.1.dylib`, `Reason: no such file, no dyld cache`,
  with the note `dyld_process_snapshot_get_shared_cache failed`, twice over including after a
  reboot, while #462 (`2c1e4b5`) had launched. The libz line is the consequence, not the cause:
  dyld could not map the shared cache at all, so every cached library was missing at once.
- **The tester's Mach-O comparison says why**: `__DATA` grew from 1938.92 MiB in #462 to
  2069.36 MiB in #474, so the executable's preferred end moved from `0x179fc4000` to
  `0x1822c8000` -- past `0x180000000`, where the arm64 dyld shared region starts, before any
  ASLR. The BSS symbols put the growth where the code has it: `g_jit_reserve` (the 1843 MB
  low-address hold the debugger's JIT allocation lands in, `ios/Henge/Native/henge-ios-jit.c`)
  is unchanged, while the static `cpus` array grew from about 58 MiB to about 170 MiB
  (`HvCpu`'s TLB tables, ASID logs and return-table generations -- 0ba1e51's efficiency-core
  and address-space work grew each CPU) and the static `HvMachine` grew with it.
- **The board's machine and CPUs are anonymous memory now** (`host/vm.c`): `m` and `cpus` are
  pointers into one `mmap` `MAP_ANON` block each, reserved on first use (`board_reserve`) and
  never freed -- a boot frees the machine's own tables, the next one starts over in the same
  boards, and callers that read the zeroed machine before a Mac is made still see zeros.
  Anonymous pages are lazily zero-filled exactly as the BSS was, so the memory cost and the
  boot's touch pattern are unchanged; what changes is that about 230 MiB no longer sit in the
  executable's `__DATA`, and the image's preferred end is back under the shared region with
  about 150 MiB of headroom. The 1843 MB hold stays, so the 1.8 GB code cache choice keeps
  working; if a future build ever needs more headroom, shrinking it to 1536 MB (and taking the
  1.8 GB choice out of Settings) is the next lever.
- Verified by building the engine for iOS and the `test_vm_lifecycle` test on the build Mac;
  a launch on an iPadOS 18.1 device is the check.

### The image's conditional-branch patch writes through the writable alias, so the iOS restore stops crashing
- **The 2027-01-01 log on build `5245194ec500` (iPad16,3, 3 CPUs, 1024 MB JIT region, `HV_PIN_MB=128`,
  `HV_JIT_IMAGE=1`)** died right after `trans cache: this boot's text anchor is ...; plans in the arena,
  replayed at this boot's addresses`: `exception: esr 9200004f (EC 24: data abort, lower EL, DFSC f,
  write), far 13cba8d20, si_code 1`. `0x13cba8d20` sits inside the 1 GB JIT region (rx base
  `0x103298000`), in its pinned tier, and DFSC `f` is a permission fault on a write: on iOS `r->base`
  is the read-only executable alias, and the restore's chain pass called `hv_branch_retarget()` on a
  conditional-branch site's word directly (`core/jit_image.c`), which stores through the pointer --
  every other restore write goes through `img_write()` to `base + rw_diff`. The `has_cond` site of
  a restored block whose target is in reach patched that way, so a boot with a placed-code image
  crashed at the text anchor's stop-the-world before the guest ran.
- The word is built in a local (`hv_branch_retarget(&insn, ...)`) and written with `img_write` now.
  `test_jit_image` (all cases, lookups through the writable alias) and `test_trans_cache` pass; the
  restore path on a split mapping is not runnable here, so the device boot is the check.

### A stop's save no longer holds the next start past its watchdog, and an unchanged cache is not rewritten
- **The field log's second boot (`henge-native.log`, build `2cdc6d69edec`, `HV_TRANS_CACHE=1.5 GB`,
  `HV_TRANS_CACHE_SPILL_MB=512`, `HV_PIN_MB=512`, 768 MB JIT, `HV_JIT_IMAGE=1`)** had "forcing the
  Mac off" and then a new session reporting `only 0 of 3 CPUs on for 15 s with no frame drawn
  (state 3): the guest isn't starting`. The engine was still releasing the old Mac: `on_exit`
  holds `api_lock` across `hv_vm_destroy`, whose stop save dumps the whole arena and then walks
  every live block for the placed-code image, and a new `SessionView` started its stopwatch
  before `run` had begun the next boot (`run` waits `henge_vm_state() == 3` out first).
  (`ios/Henge/SessionView.swift`, `bootStarted`; `ios/Henge/Native/henge-vm.c`,
  `henge_vm_can_start` answers from the atomic state instead of blocking on the write lock.)
- **The placed-code image's capture has a time limit now** (`core/jit_image.c`): it walks every
  live block's plan and words, and at the stop that walk ran before the Mac was released. A
  capture past `HV_JIT_IMAGE_MS` (6000 ms by default, `0` unlimited) stops and still writes a
  whole file with the records it had, which the next boot restores. The log line says
  "(stopped at the time limit)".
- **The cache dump writes its 48-byte records in 512-entry batches into a 1 MB stdio buffer**
  (`core/trans_cache.c`): a full 3.4M-entry table had been one `fwrite` per entry through a 4 KB
  buffer, on the stop path the next boot waits behind.
- **A save whose cache has not changed since the last dump skips the dump** (`core/trans_cache.h`,
  `core/trans_cache.c`, `core/machine.c`): `HvTransCache.change_epoch` is bumped by a recorded plan,
  a turn-over, a replay mark or a load, and `dumped_epoch` records what the last successful dump
  wrote. An idle Mac's five-minute timer no longer rewrites 1.5 GB, and a stop right after a timer
  save reuses that file (the image is still written, with the same `dump_fingerprint`). A cache
  loaded from a file starts with the file as its current save.

### A TLBI wait backs off for a target the host has descheduled, and nudges it sooner
- **The 2027-01-01 field logs' `waits: tlbi acks 3,704/s 61.6%` (up to 95%, >1 ms waits 45-89%) with the
  waited-on CPU "off a core" 180-350/s**: four guest CPUs run on 3 performance cores plus one
  efficiency-core thread, so a vCPU thread the host has descheduled is the common case; the waiter,
  on a performance core, slept only 100 us at a time and spun 64 times before each sleep, waking
  ten times a millisecond onto the very core the target was queued for.
- `hv_cpu_sync` (`core/machine.c`) now probes the target's run state at 100 us and 1 ms whether or
  not stats are on (it used to probe only with `HV_STATS`), and once it has seen the thread off a
  core it skips the 64-spin burst (8 spins) and sleeps 1 ms per turn instead of 100 us.
  `hv_cpu_ack_wake` wakes the ulock the moment the acknowledgement lands, so the longer timeout
  delays nothing; it only stops the waiter from preempting its target. The `HV_SYNC_BOOST` nudge
  now goes out at 200 us instead of 1 ms.
- What this does not change: the stop-the-world eviction's own 7.1 ms longest visit and the
  3.5M dropped blocks are the 768 MB JIT region's 256 MB ring (512 MB of it pinned): pinning
  less (the app's default 256 MB leaves a 512 MB ring) halves how often the ring turns over.

### A turn-over that finds room in the entry table moves nothing: the dropped plans' entries stay, plan-less
- **What a turn-over cost was fixed, whatever it was dropping for.** The bench at device scale
  (`build/bench_turnover`, 4M entries, 1.5 GB arena) read one at 70 ms -- pick 0, move 14, index
  55: the compaction of the entry table and the index built again over it, with the cache's lock
  held and every placing CPU waiting. A device multiplies that by its slower cores, its bandwidth
  and the contention: the 150-520 ms stops, at every turn-over, whatever it was that filled.
- But a turn-over asked for by the arena alone (the entry table had room) does not need a single
  entry to leave the table. The victims' entries stay where they are, plan-less (`plan_len` 0,
  `plan_off` marked dead), keeping their key: the lookup steps past them, a replay that draws one
  translates the block as it already does for a plan it cannot parse, and a plan recorded again
  for the same bytes appends after them, which is the entry the newest-match rule takes. Nothing
  moves and the index stands: the drop costs the plan's bytes and the entry line the pick already
  read. Measured: 2.4 ms a turn-over where the table had room, against 70 -- and over a session
  of 26 of them at device scale, 3.7 ms the average.
- The moving turn-over remains what runs when the entry table itself is full -- and it now also
  purges every tombstone the light ones left as it moves, so they never pile up past the table's
  own turn, and its memmove carries only live entries.
- Two things read the lookup's answer differently now: `hv_trans_cache_find_key` steps past a
  plan-less entry (a dropped key is gone, a metadata-only one still answers, and the newest entry
  that actually holds a plan is the one a replay wants -- a dead newest no longer shadows an
  older live plan under the same key), and the warm gate measures live entries, not the table's
  count, which tombstones would have inflated.
- The pick's scratch is shared and per thread now: the drop marks are bits (a byte an entry had
  the pick, the spill walk and the move each reading eight times more memory than they needed,
  and a calloc of a few MB faulted in at every turn-over), and each victim's run of bytes is
  collected while the pick reads the entry anyway -- the move does not read the dropped entries
  again. The fused shape this bench first measured (index built inside the move) went the other
  way -- 80 ms against 70: the interleaved index writes break the memmove's streaming -- so the
  two passes stay apart. `tests/bench_turnover.c` (and its `build/bench_turnover` rule) is the
  bench that measured all of it; the log's phases are `pick`, `ring` (spill writes, off unless
  HV_SPILL_DROPS) and `move+index`.

### A warm boot faults in only the plans it asks for: the load does not read the file's plans
- **The load's own validation faulted the whole file in.** A load maps the file's plans (a whole
  file that covers the arena, or its arena mapped over the front of the room this boot asked for)
  and reads none of it -- but it then parsed every plan to refuse a file that held one that does
  not read as ours, and that walk touched every plan's page: a 90% full arena of a few million
  plans is its 1.75 GB faulted in and read at the moment the guest's first picture is wanted --
  the wallpaper's load, on the boot that already has a warm cache.
- The parse is where the plan is asked for now (`core/trans_cache.c`,
  `core/trans_cache.h`): `hv_trans_cache_plan` answers -1 for a plan that does not parse and the
  replay translates that block, which is the answer it already gave a plan a turn-over dropped
  while it was being read. The load still validates magic, version, fingerprint, counts, the
  entries' offsets and the file's exact length; `arena_live` (the warm gate's measure) comes from
  the records' own lengths, which the entries loop read anyway. The spill's lookups already read
  their records this way.
- `tests/test_trans_cache.c`'s corrupt-plan case now expects the new answer: the file loads, the
  count holds, and the damaged plan reads back -1 (the replay skips it) instead of the file being
  refused whole.

### The user blocks' second pass: the image runs again once the dyld shared cache is anchored
- **Every user block's record was refused at the one restore a boot does, and they all replayed**
  (`core/jit_image.c`, `core/anchor.c`). The restore rides the text anchor's stop-the-world -- the
  one moment the kernel slide is known, before any user code runs -- so `hv_map_anchor_lookup`
  had no extent in the registry for a single user record: the check needs the mapping's anchor,
  and none is published yet. The shared cache's blocks are the bulk of a warm boot's image, and
  they all fell to their plans.
- `hv_anchor_for_block` discovers a mapping's anchor the first time a block in it translates, and
  the dyld shared cache's extent is the one that publishes **pinned** (`dyld_v1` found at its
  base). That publish now asks for the image once more (`hv_jit_image_user_anchor`): the next
  stop-the-world flush drops what has run since, and the restore runs again -- the records whose
  mapping sits at the address it was recorded under go back too, the already-restored ones
  included (the flush had dropped them). Once a boot: `HvMachine.image_pass2` gates it, and a
  shared cache publishing twice (the same base) is one publish. Other user mappings' anchors are
  not waited for -- their blocks replay, as they did.
- `tests/test_jit_image.c` gained the case: an EL0 program recorded under a mapping anchor in the
  registry, refused at the first restore with the registry empty (as it is at the text anchor's
  flush), restored at the second once the anchor is back -- run again from the restored code with
  nothing replayed, and a second publish asking for nothing.

### An image from a smaller region comes back in a bigger one: the image's geometry is taken over
- **A boot whose code-cache budget grew refused its own image whole.** The restore required the
  region's geometry to be the one the image was written for -- capacity, segment size, count,
  pinned tier, limit -- and a budget change sizes all of it differently: the 2026-01-01 log's
  768 MB boot had written the image, the 1024 MB boot refused it ("another region's geometry")
  and every block replayed for that boot and every one after it at the new size.
- The restore now takes the image's geometry over (`core/jit_image.c`): the records' offsets are
  addresses in the image's segment tiling (physical segment slots, the map and stamps beside
  them), so that tiling, map and epochs are this boot's now, and reservations continue in it
  until the next flush re-rings the region. The pinned tier's records move as a whole to this
  boot's tier -- every word of a record (its parts, its chunk trampoline) by the same amount, so
  the PC-relative branches within it keep their reach -- and new pin reservations continue past
  them. Refused whole still: an image whose usable extent does not fit in this boot's, one whose
  pinned tier is not this boot's size, and a tiling that is not one. The icache pass covers a
  wrapped ring's whole extent now, where it covered the writer's position only.
- The fingerprint was never the blocker: it covers the emitter's knobs and shape, not the region
  size. `tests/test_jit_image.c` gained the case: an 8 MB region with a 1 MB pinned tier saves an
  image of pinned blocks, a 16 MB boot takes it -- its own segment tiling differs -- restores the
  blocks into its own pin tier at the shifted offsets, runs the image's tiling, and answers what
  the recording boot answered with nothing replayed.

### The image's restore check runs at the va it restores to, not at the last boot's pa
- **Every record was refused because its bytes were hashed at the previous boot's physical
  address** (`core/jit_image.c`). The check read the record's `pa` -- the address the recording
  boot walked the block's page to -- and compared the bytes there. But guest RAM is rebuilt every
  boot and iBoot lays the kernel at a different physical offset each time (the device tree's
  length moves it: the 2026-01-01 log's boot_args differ by 40 bytes between boots), so the page
  at that old address holds other bytes now: a boot whose image held 820239 records restored 1,
  every one else "stale", clean shutdown included. The check now computes the slide first, walks
  the record's va (`+slide`) through **this boot's** page tables with `hv_mmu_walk`, and hashes
  the bytes at the pa this boot's walk returns. A fault of 8-15 (access or permission -- xnu ages
  pages by clearing their access flag) still counts as mapped; only a translation fault (0-7) is
  stale. The restore takes the flushing CPU (`hv_jit_image_due_stw(m, cpu)`,
  `hv_jit_image_restore(m, cpu, path, fingerprint)`), whose tables the walk reads; the tests pass
  it and hold under MMU-off identity as before.

### The placed-code image works again: the pinned tier's blocks are captured and restored, and one save writes one fingerprint
- **The capture's order check refused every pinned block whenever the ring had not wrapped**
  (`core/jit_image.c`). A pinned block's words sit past the ring's words (`hv_jit_ring_words`),
  which the ring's cursor is always below while it has not wrapped, so `off >= ring.used` read
  true for all of them and the save counted them "placed after the snapshot": the 2026-12-31
  field log's save wrote 258 blocks and left out all 142110 pinned ones, and with them the
  kernel and the dyld shared cache -- the code a boot most wants back -- never reached the file.
  The restore's own window check refused such a record the same way, so a file that did hold one
  was refused whole. Both checks are tier-aware now: a ring-tier offset is bounded by the ring's
  cursor, a pinned-tier offset by its own cursor (`pin_used`), whose space nothing takes back
  during a save. `tests/test_jit_image.c` gained the case: a machine with `HV_PIN_MB=1` whose
  program runs as EL1 at a high VA (what pins), saved with the ring unwrapped, restored whole,
  and run again from the restored code with nothing replayed.
- **The image and the cache file of one save carry the same fingerprint** (`core/machine.c`,
  `core/trans_cache.c`). The dump writes the cache's own fingerprint (`c->fingerprint`); the
  image saved beside it computed a fresh one -- and a knob change landing between the two left
  the pair split, so the next boot took the cache and refused the image: the 2026-12-31 log's
  every boot logged "another build's, another settings set's or another guest's" for an image
  whose cache beside it loaded warm. The dump now leaves what it wrote in
  `HvTransCache.dump_fingerprint`, and the image embeds that.
- **A save called while the guest runs writes no image** (`core/machine.c`, `host/vm.c`).
  `hv_machine_trans_cache_save` takes a `save_image` flag: the app going to the background and
  the cache saver's timer pass 0 (their dump still runs), and a save while the machine stops
  passes 1. The image's walk reads every live block's plan and words under the translation lock,
  which on a 4M-block cache froze the guest for 14.4 s in that log -- long enough for the
  session watchdog to call it "the guest isn't starting".

### Guest P/E CPU topology was tried and reverted: the VMAPPLE kernel has no AMP support
- The extra vCPU was marked as an efficiency cluster in the guest's device tree (cluster-type
  'P'/'E', Aff1 1 on E CPUs, cluster-id). The first boot reached XNU and then panicked:
  `cpu 3 failed to boot for the first time, waited 1 seconds`; CPUs 3 and 4 hung in XNU's secondary
  reset vector (`start.s`), which masks MPIDR to 8 bits because `HAS_CLUSTER` is undefined for
  ARM64_BOARD_CONFIG_VMAPPLE, while their DT `reg` and MPIDR had Aff1 = 1 (0x103).
- Even with flat affinity, the VMAPPLE kernel is built with `MAX_CPU_CLUSTERS 1` and without
  `__ARM_AMP__` (`pexpert/pexpert/arm64/board_config.h` / `VMAPPLE.h` includes no H*.h), so a P/E
  `cluster-type` pair cannot form two clusters (P maps to `phys_cluster_id` 1, past
  `MAX_CPU_CLUSTER_PHY_ID` 0, and two psets overrun `MAX_PSETS` 1). True guest-side P/E scheduling
  needs an XNU change, not a device-tree change, so the feature is reverted and the guest stays one
  flat cluster. The host QoS split below is independent and stays.

### A vCPU beyond the host's performance cores runs on an efficiency core instead of sharing one
- The 2026-12-31 4-CPU log (iPad16,3, 9-core M4 = 3 performance + 6 efficiency cores) showed the
  default `HV_QOS=ui` putting every vCPU thread at `QOS_CLASS_USER_INTERACTIVE`: iOS keeps four such
  threads on the three performance cores, time-slicing one, while the six efficiency cores stay idle
  apart from the utility worker. The guest sees four identical CPUs, so macOS load-balances onto the
  time-sliced one and foreground work lands there.
- `host/vm.c`'s `hv_vm_cpu_qos` now takes the CPU index: with `HV_QOS=ui` (the default), vCPUs
  `0..perfcores-1` stay at user interactive and vCPUs `perfcores..` ask for user initiated, so iOS parks
  them on efficiency cores. `perfcores` is read from `hw.perflevel0.physicalcpu` (3 if unreadable).
  `HV_QOS=init` / `default` still puts every CPU at that one class (for A/B runs). The one log line
  names the split when it applies. `HvPerCpu.qos_base` keeps each CPU's fast class so the optional
  efficiency-core policy (`HvQos`, off by default) restores the right class per CPU; `hv_vm_cpu_qos`
  callers in `host/vm.c` and `host/main.c` pass their CPU index. The settings choice's description
  says what the default now does.
- Verified on the build Mac: `build/vm.o` compiles cleanly, `test_devices` (742 checks) and
  `test_shutdown` pass, `make ios-sim-lib IOS_STUBS=1` builds. Not yet booted in a guest; the log's
  `CPU threads: 3 performance core(s); CPUs 0-2 user interactive, 3-3 user initiated` line and the
  4-CPU run's throughput are the check.

### Remote TLBIs wait for a page walk to end instead of posting to the other CPU
- The 2026-12-31 field log (build `2578296814e3`, 4 CPUs, 256 MB spill) had `TLBIs left to other CPUs/s:
  raced 4,700–8,818`, `remote drop races/s: walking 15,000–35,000`, and `waits: tlbi acks 7,293/s
  74.2%` / `4,707/s 94.3%` of one CPU. A drop that met another CPU mid page-walk or mid branch-cache
  fill was retried only 4 times with 64 `yield`s (a few hundred nanoseconds), so it almost always gave
  up and posted the TLBI: the target then had to leave guest code to apply it and the issuer waited in
  `hv_cpu_sync` (a sleep of up to 100 us per turn).
- `core/sysreg.c` now retries the remote drop (`hv_tlbi_drop_remote_va` / `_range`) until the walk or
  fill ends or 20 us pass (`mach_absolute_time` budget of 480 ticks), then posts as before. A walk is
  over in microseconds; the wait is bounded so a target stuck in a long switch walk still gets the
  posted request. No new state, no change to what a successful drop does.

### The async worker's instruction-cache pass no longer runs under the translation lock
- `publish` was held 5.1–6.6% of one CPU in the same log (up from 1.4% in the 3-CPU log) while `translate
  lock` waited 10–15%: the page-pass worker (`hv_self == NULL`) takes `HV_TR_PUBLISH` across all of
  `hv_translate_place`, including `hv_jit_finish2` (`dsb ish` + `ic ivau` per line + `isb`), and the
  block is not in the hash until `preplace_publish` runs after placement anyway.
- `core/translate.c` unlocks before `hv_jit_finish2` on the locked (worker) path and writes the slot
  site/stub/cond words after it, as a CPU's placement already does (a CPU never holds the translation
  lock through `hv_translate_place`). `preplace_publish` still re-checks the page generation, flush and
  placement epoch before publishing, so a placement that goes stale during the icache pass is dropped.

### The spill directory is sized for the plans it really stores
- The spill table took 640 bytes a plan; the outlined emitter's plans average ~300 bytes plus the
  56-byte record header, so a 256 MB spill filled 793K of its 1.05M slots (76%). Every cache miss then
  ran both the exact and content spill lookups through two spaces and two fingerprint passes, probing
  up to the 64-slot cap in a three-quarters-full table — while `from the spill` was 0–570/s. In the
  2026-12-31 log a cache miss under the warm 90%-full arena cost tens to hundreds of microseconds of
  `translate_ticks` per block (`translated 16.5–20K/s` at `295–333%` of wall).
- `core/trans_cache.c` sizes the table at 384 bytes a record instead: a 256 MB spill gets 2.1M slots
  (~32% load, 16 MB more directory) and a 1 GB spill 8.4M. The spill header records `slots`, so an
  existing file with the old count is reformatted on open, as with any fingerprint change.

### The translation lock spin was tried and reverted: the new log's waits were still there, held longer
- The 174 s interval of the 2026-12-31 field log (build `fb7d95de8197`, iPad16,3 iPadOS 27.3, macOS 15
  guest Mac14,2, 3 CPUs, 2048 MB RAM) had `translation lock 1317/s 46.0% of one CPU` while the lock's
  own holds were `publish 1.4%`, `chain 1.3%` of one CPU. `hv_tr_lock` (`core/dispatch.c`) was changed
  from its 128-`yield` spin + 8 `sched_yield()` retries to spinning with `pthread_mutex_trylock` every
  8 yields for 4096 iterations before `pthread_mutex_lock`.
- The next field log (build `2578296814e3`, 4 CPUs, `HV_PIN_MB=512`, spill 256 MB, first boot cold
  because the translation cache was refused as "from another build, another set of engine settings or
  another guest") showed the lock `10–15%` of one CPU waited in nearly every interval, with `publish`
  held `5.1–6.6%` (up from `1.4%`): the 512 trylocks a waiter now makes hammer the mutex's cache line
  and slow the holder rather than catching a sub-microsecond section. The spin is reverted to the
  previous loop (128 yields, then 8 `sched_yield` with trylock). The log also showed the lock is not
  the main cost of that run: `translate_ticks` was `103–312%` of wall with 17–92K translations/s,
  `wfi 0/s (0% idle)`, warm replay missing on `content misses 16,659/s` against `content hits 607/s`,
  and in one interval range TLBIs raced so often that `tlbi acks` waited `94.3%` of one CPU
  (`TLBIs left to other CPUs: raced 4,700/s`). Those are the next leads, not the lock.
- Verified on the build Mac: `build/test_jit` builds after the revert (the lock users and semantics
  are back to the version `test_jit`'s `test_worker_place_lock` already covered).

### The kva histogram now answers the window question in the periodic stats
- Issue #2's window instruments both collected on the device, but only one of them was readable
  there: the simulated window's maps/unmaps stream in the stats (`core/dispatch.c`), while the kva
  histogram (`HV_KVA_HIST`, which says where the kernel's TLB fills actually are) had no device
  output path at all — `hv_kva_hist_dump` is called only by the Mac tool (`host/main.c`). A device
  run could not answer where a direct-mapped window would go.
- `core/mmu.c` gains `hv_kva_stats`: when `HV_KVA_HIST` is on and the histogram has traffic, the
  periodic stats print one line — kernel fills/s (and what fell outside the histogram's range),
  distinct pages/s, and, for window sizes 1/2/4/8/16/32/64/128 GB, the contiguous run of buckets
  that catches the most fills, with the 128 GB one's starting address. That is the window's own
  placement answer, no post-run processing. `core/dispatch.c` calls it from the stats block; a
  `HV_KVA_HIST=1` line in Documents/henge-env.txt turns the measurement on for the next run.
- Nothing else changes: `tlb_fill`'s `kva_note` and the simulated window were already in place.

### All-ASID TLBIs drop the named pages' cached targets, not the whole user branch cache
- xnu invalidates nearly every single-page unmap with VAALE1IS/VAAE1IS (every address space), and big
  unmaps with the range forms. `core/mmu.c`'s `ijc_drop_va` and `hv_ijc_drop_range` answered an ASID of
  -1 by starting the whole user half of the indirect-branch cache over (`hv_ijc_reset(cpu, 0)`): every
  address space got a new id, every other page's cached targets and hints went, and each process
  translated again the next time it ran. A single-page drop needed only a hit in the 16-bit hashed page
  filter (most of them collisions with pages that hold no target), so busy desktop work could do it
  hundreds of times a second (`reset_why[5]`).
- Now the named page, or the range's code pages, are cleared in each live address space instead:
  `ijc_clear_user_page` and the range loop walk the ASIDs given ids (`live_cids`, each once, from
  `asid_log`, the same way `hv_ijc_drop_code_page` does) and clear the page under each id's salt only
  where the `(id, page)` set (`ucode_has`) says that space cached a target there. The address spaces
  keep their ids and their targets elsewhere. The range path's per-chunk scan is bounded by the hashed
  page filter: past 4096 candidate probes, or when the ASID log ran over (`nasid_log > HV_ASID_LOG`,
  or a range of 8 GB+ with any cached chunk), it still falls back to the old whole-space/whole-half
  drop. `hv_ijc_drop_range` now bumps the return generation for an all-ASID range too (it returned
  before `ret_user_drop_local`; single-page all-ASID drops already bumped the global generation).
- `tests/test_mmu.c`: two address spaces with targets in the same page and in another page, then an
  all-ASID page TLBI and an all-ASID 128 MB range TLBI: the named pages lose their targets in both
  spaces, the other page keeps its target, the ids and the user half stay (511 checks, 0 failures).
  Also passed on the build Mac: `test_jit`, `test_jit_image`, `test_trans_cache`, `test_boot27`,
  `test_exc`, `test_workload`, `test_mem`, and `make ios-sim-lib IOS_STUBS=1`. Not booted in a guest.

### Emitted code is smaller: shared thunks for the hot sequences, word-sized constants, wider groups, and a density harness that sees the real cross-page exits
- **`HV_OUTLINE` (mask, default 15, in the Translation section): the four hot sequences every
  block of a kind carried now branch to shared thunks at the start of its 1 MB chunk.**
  `put_return` (14 -> 4 words a return: `adr x7,=site` + `b TRAMP_RET`), `put_call`'s
  return-table store (10 -> 4 hot words a call: `adr`/`ldr` + `adr x15,continuation` + `bl
  TRAMP_CALL`; H stays the following exit's B, so the RAS pairs as before), `put_ijc_jump_reg`'s
  BR/BLR lookup, way 0 included (23-26 -> 4-5 words), and `put_exit`/`put_exit_to`'s dispatcher PC
  (6 -> 5 words; the PC is a `POD_PC48` site word). New thunks `hv_ret_thunk`, `hv_call_thunk`,
  `hv_ijc0_thunk` and `hv_exit_pc_thunk` in `host/enter.S`; new HvCpu fields in the free 0x618-0x1000
  gap (`main_codepages` 0x618, `ret_thunk` 0x620, `call_thunk` 0x628, `ijc0_thunk` 0x630,
  `exit_pc_thunk` 0x638; no existing offset or `sizeof(HvCpu)` moves); `chunk_tramp` grows 20 -> 28
  words (`CHUNK_TRAMP_WORDS`, `TRAMP_RET`/`TRAMP_CALL`/`TRAMP_IJC0`/`TRAMP_EXIT_PC` appended after
  the existing loaders so their offsets stay). HV_OUTLINE is in `knob_affects_cache`; 0 restores
  every inline form, and the app's Translation settings gained the switch.
- **Density harness (`tests/density.c`) now measures a boot's emission.** It gives the emitter a
  CPU thread (`hv_self`) with the section's pages in its TLB, so `cross_addend` answers and a
  cross-page exit is the chained form (exec-tag check, slot, stub) a boot emits, not the slot-less
  4-word xjump the old harness saw with `hv_self` NULL; `HV_DENSITY_EL1=1` runs the code as EL1
  (the kernel/shared-cache pinned tier), `HV_DENSITY_UNIT=1` sets a unit start map (the page-unit
  pass's unit links), `HV_DENSITY_NOXCHAIN=1` keeps the old shape for comparison. Old shape was
  7.80 words/guest instruction where the real shape is 8.49.
- **Other emitted-word savings.** `put_lit_kind` builds a `POD_FIXED` constant that fits one
  MOVZ/MOVN in the register (1 word) instead of a pool entry (LDR + 2 pool words) - safe to record
  since POD_FIXED never slides; `translate_ic_ivau` reads `ram->host`/`ram->code_pages` from
  `HV_CPU_MAIN_HOST`/`HV_CPU_MAIN_CODEPAGES` instead of pool values; `u_live` (a group's addend
  kept in x15) is carried across plain copies, NOP/BTI hints and prefetches that leave host x15
  alone; `plan_groups` goes on past in-block conditional branches (a branch leaves every GPR as it
  was; superblocks continue past it) and `GROUP_INSNS`/`MAX_GROUPS` were 48/8 -> 128/16 (the block
  limit); `go_on`'s superblock cap 48 -> 128. `tests/density.c` with `HV_SUPERBLOCKS=1 HV_GROUPS=1`
  on dyld/ls/zsh: **8.49 -> 7.08 words per guest instruction** (hot 4.36 -> 3.51, cold 2.71 ->
  2.38, pool 1.42 -> 1.19; 7.69 with `HV_OUTLINE=0`); EL1 8.47 -> 7.06, with the unit map 8.82 ->
  7.38, old xjump shape 7.80 -> 6.39. The literal-pool entry is untouched.
- **Cost of the outline, priced by `build/test_bench`:** bench_mem and bench_loop unchanged;
  bench_calls' JIT time 0.50-0.55 -> 0.62-0.75 ms and bench_dispatch's 0.52-0.56 -> 0.68-0.72 ms
  with the mask at 15 (each part alone costs its own share: 2 call 0.62, 4 indirect 0.70, 1 return
  0.62). Set `HV_OUTLINE=0` (or the app switch) for the old timings; the density win is the trade.
- **The placed-code image accepts a block whose cold part is the pool alone** (`core/jit_image.c`:
  a non-flat block with `pool_at` 0, e.g. an outlined return's block, was skipped at capture and
  refused at restore; both checks now allow it, and the pool's ring check covers it). New JIT image
  version 2 and translation-cache format 29 (`henge-trans-29`, `core/trans_cache.h`).
  `tests/test_jit.c`'s plain-pool check accepts the outlined call's packed `HV_TC_POOL_PC48`
  return address as well as the inline `HV_TC_POOL_PC`.
- Verified on the build Mac: `test_classify`, `test_jit_region`, `test_operands`, `test_jit`,
  `test_mem`, `test_mmu`, `test_exc`, `test_workload`, `test_boot27`, `test_dt_fixup`,
  `test_shutdown`, `test_pvg_surface`, `test_serial`, `test_platform`, `test_trans_cache`,
  `test_legacy_vmm`, `test_aux_nvram`, `test_vtdec`, `test_proc_scan`, `test_aot`, `test_jit_image`,
  `test_code_hash`, `test_net_wait`, `test_share` all pass with the default knobs, and `test_jit`,
  `test_mem`, `test_exc`, `test_aot`, `test_jit_image` under `HV_K2=1`, `HV_NO_RAS=1`,
  `HV_GROUPS=1`, `HV_HOIST_CHECK=0`, `HV_SMC_ISLAND=0`, `HV_K_TEST3=1` and `HV_OUTLINE=0`.
  (`test_jit`'s page-unit case under `HV_SUPERBLOCKS=1` or `HV_UNIT=1` and its replay cases under
  `HV_MOVIMM=1` fail identically on unmodified HEAD; not from this change.) Not booted in a guest.

### The checked skip of the guest's post-switch flush recognises more of xnu's switch flushes
- `HV_SWITCH_FLUSH=3`'s late-match window ran from the first 4 PCs the table had ever filled
  (four early-boot PCs that never recur), so every later post-switch `TLBI VMALLE1` still emptied
  the CPU's whole TLB and branch caches; and only flushes within 200 us of the `TTBR0` change were
  left out, while under load the emulated switch path reaches further than that. The table is now
  16 PCs, records only the kernel-half PCs (bit 55: the same bit every other kernel-half check
  uses), and the late window runs to 500 us (`switch_flush_pc[16]` in `core/machine.h`, the match
  and record in `core/sysreg.c`). From upstream's #274 (oliverames), whose iPhone run measured
  `left out (late)` rising from 0 to 89-165/s in Speedometer 3.0 and whole branch-cache drops/s
  falling to user 15 / kernel 2.
- Mode 3 is the default now (`core/machine.c`, the app's Engine settings), not 2. The knob is
  runtime-only (`knob_affects_cache` does not list it, and `tests/test_jit.c` keeps the saved
  cache across a toggle), so the default's change refuses nothing; a boot that wants the old
  behaviour checks one flush in 128 again with `HV_SWITCH_FLUSH=2`, and skips unchecked with 1.

### The async page pass places under the translation lock, so a segment taken back cannot be refilled under it
- The 2026-12-30 field log on `0711cef` (build `0.3.5 (101) 0711cefcaa5d`, iPad16,3 iPadOS 27.3,
  macOS 15 guest Mac14,2, 4 CPUs, 2048 MB RAM, 1024 MB JIT region, `HV_PIN_MB=512`,
  `HV_TRANS_CACHE_SPILL_MB=1024`, `HV_UNIT=1`, `HV_AOT=1`, `HV_ASYNC=1`, `HV_EVICT_INC=1`,
  `HV_JIT_IMAGE=1`, `HV_STATS=0`, cold cache) ran about 190 s and then crashed `signal 11 in
  translated code`: `exception: esr 92000046 (data abort, lower EL, DFSC 6, write), far 34677b`;
  `full flushes 1, evictions 101`, ring 64 x 2097152 words (512 MB), `used 73662464 end 77594624
  wrapped 1 fill seg 39, seq 101 moved 99, blocks 4678504`. pc is rx+0x6f50848 (segment 13, chunk 7
  +0x50848), the owning block va 1d221ef78 flags 0x30 (EL0 DZE+UCI), 4 insns, gen 1, code at
  rx+0x6f50848 with pc rx+0 into it; `x6=0x372531dec, x7=0x34677b, x15=pc, x28=0x17d85b000`; and
  `ijc table 0 set 14312 way 0 holds rx+0x6f50848` (tag `b8be0001d221ef78`, current salt
  `b8be000000000000`, so the entry is live). The word at pc is `stp x6,x15,[x7]`, right after the
  `ldr x6,[salt]; eor x6,x6,x30` tail of a `put_call`'s fast-path return-table store: the entry
  was a block start whose code had been overwritten by another block's put_call store, so the
  first instruction stored the stale guest scratch (`x7`) and faulted.
- How it happens: the previous fix made the async worker's *publish* check its placement's
  generation and epoch under the translation lock, but `hv_translate_place` itself still ran
  outside that lock. The worker is not one of the CPUs `stop_the_world` parks, so a placement
  could reserve a chunk and then be preempted across `evict_next`'s epoch bump, the eviction's
  slices and `evict_done`'s handover: the writer refilled that segment, a new live block was placed
  at the old code address, and the worker's delayed `hv_jit_write` then overwrote it with the old
  block's words (the publish was rejected as stale afterwards, but the damage to the ring was
  already done). A placement also could not straddle a full flush's `hv_jit_reset` and image
  restore, which write the region the same way.
- `core/translate.c`: `hv_translate_place` takes the translation lock (`HV_TR_PUBLISH`, with
  `record_plan` kept before the lock) when `hv_self` is NULL, which is the async worker and the
  test thread; a CPU's placement is already covered because `stop_the_world` waits for the CPU to
  park, after its publish. The lock covers `place_gen`/`chunk_take`, the early-chain slot updates,
  and the block and chunk-trampoline writes. `discard_placed_slots` replaces the stale publish
  path's `hv_translate_discard_slots`: when the full-flush generation changed, a flush restarted
  slot numbering and the image or a new block may own those indices, so it leaves them alone;
  with the generation unchanged an eviction frees only committed slots, so the placement's own are
  still its to clear. `core/dispatch.c`: `evict_drain` takes the translation lock around the
  `evict_state` flip and `hv_jit_evict_done`, so the worker's placement cannot straddle the
  handover; `evict_begin` already held it from `evict_next` to the state flip, and the full flush
  calls `hv_flush_blocks` and the image hook under it. `tests/test_jit.c`: new
  `test_worker_place_lock` holds the translation lock on the main thread, emits a block on a
  pthread (`hv_self` NULL), checks the placement waits on the lock, and joins after the unlock.
- Verified on the build Mac: `test_jit` (13 programs x 2 seeds, 361 blocks, 0 failures, including
  the new test), `test_aot`, `test_jit_image`, `test_mmu`, `test_boot27`, `test_trans_cache`,
  `test_mem`, `test_exc`, `test_workload`, `test_operands`, `test_classify`, `test_code_hash` and
  `make ios-sim-lib IOS_STUBS=1` all pass/build. Not booted in a guest: the next long log after
  many evictions should show no mid-block or overwritten block entry. `docs/architecture.md` says
  how the worker's placement and the eviction's handover share the translation lock.

### The async page pass does not publish a block or link whose segment was taken back while it placed
- The 2026-12-30 field log on `f414d62` (build `0.3.5 (101) f414d6277509`, iPad16,3 iPadOS 27.3,
  macOS 15 guest Mac14,2, 4 CPUs, 2048 MB RAM, 1024 MB JIT region, `HV_PIN_MB=512`,
  `HV_TRANS_CACHE_SPILL_MB=1024`, `HV_UNIT=1`, `HV_AOT=1`, `HV_ASYNC=1`, `HV_EVICT_INC=1`,
  `HV_JIT_IMAGE=1`, `HV_STATS=0`, cold cache) crashed `signal 11 in translated code` about 52 s
  after boot, after login: `full flushes 1, evictions 9`, ring 64 x 2097152 words (512 MB), 4.5 M
  blocks translated, `fill seg 42, seq 9 moved 8`. The first fault is at pc rx+0x1744f60 (segment 2,
  chunk 7 +0x44f60), far x6 0xdd1161e200, x7 0x1b3ce43c4, x28 the HvCpu (cpu 3); the reported
  owning block is va 1b3ce43c4 flags 0x30 (EL0 DZE+UCI), 2 insns, code at rx+0x1744f58, pc +8 into
  it. The faulting word `ldp x7, x6, [x6]` is the indirect-branch cache's way-0 load, and the IBC
  dump shows `ijc table 0 set 22523 way 0 holds rx+1744f58`. The words before it (`ldr w6,
  [x28,#exit_req]; cbnz; ldr x6,[salt]; eor x15,x16,x6; eor x7,x15,x15,lsr #16; ...; ubfx x7;
  ldr x6,[ijc_tab]; add x6,x6,x7,lsl #7`) show rx+0x1744f58 was the middle of another block's IBC
  lookup: with x7 stale as the block VA, `ldr x6,[x28,#ijc_tab] + (x7 << 7)` becomes the unmapped
  0xdd1161e200. A second fault at pc rx+0x1766c94 (far 0xa4ace8, x7) is the inline TLB-entry `ldp
  x7, x15, [x7]` at +36 into its reported block, whose three slot-building words at +24..+32 were
  skipped: also an entry into a block's middle.
- How it happens: with `HV_ASYNC`, the page worker (unit pass or `HV_AOT`'s cached starts) places
  blocks and publishes them under the translation lock, but the worker is not one of the CPUs
  `stop_the_world` parks for an eviction or full flush. A block placed in a segment just before
  `evict_begin`, or during its phase 0, can be published after the segment's blocks were unlinked
  from the hash and its chunks freed: `preplace_publish` and the unit pass inserted it into the
  hash (and allocated its record on the evicted segment) without checking the segment's state, and
  after `evict_done` the writer refilled that segment under the published block's `code` pointer,
  which then lay in the middle of another block (or its address came from a block record in the
  freed chunk). `fast_resume`/`hv_ijc_resolve` found the stale block in the hash and cached/followed
  its old code address. Two narrower windows had the same shape: an early-chained exit whose target
  segment finished evicting while the worker waited on the lock (`evict_state` back to 0, so the
  existing in-flight guard missed it), and `evict_begin` taking the translation lock only after
  phase 0 had already unlinked the segment's blocks from the hash while the worker could still
  insert into it.
- `core/translate.c`: `Emit` now records the placement's full-flush generation and ring segment
  epoch (`place_gen`, `place_epoch`, generation read before `chunk_take`), and each early-chained
  site's target segment and epoch. New `placed_stale` / `hv_translate_placed_stale` rejects a
  placement when the generation moved, the segment's epoch changed (an eviction began or finished,
  or a reset ran), or the segment is currently being evicted. `preplace_publish` and the unit pass
  publish check it under the translation lock and discard slots (the unit pass also drops that
  block's recorded unit links and stops the pass); the unit linker skips links whose source
  placement is stale. `hv_translate_commit_slots` undoes an early chain whose target segment's
  epoch moved even after the eviction completed (`slot_chain_undo`), as well as while it is in
  flight. `core/translate.h` declares the check. `core/dispatch.c`: `evict_begin` takes the
  translation lock before `hv_jit_evict_next` and phase 0's hash unlink, not after it, so the
  worker's hash insert and incoming-list append cannot race the eviction's start.
- `tests/test_jit.c`: new `test_unit_stale_publish` runs a page-unit pass with the first segment
  marked as evicting (no block may be published), then with it clear (blocks publish), and checks
  `hv_translate_placed_stale` for a fresh placement, an eviction in flight and an epoch moved after
  placement. Verified on the build Mac: `test_jit` (13 programs x 2 seeds, 361 blocks), `test_aot`,
  `test_jit_image`, `test_mmu`, `test_boot27`, `test_trans_cache`, `test_mem`, `test_exc`,
  `test_workload`, `test_operands`, `test_classify`, `test_code_hash` and
  `make ios-sim-lib IOS_STUBS=1` all pass/build. Not booted in a guest: the next log should show
  the same boot without the mid-block signal, and a stale publish no longer appears after an
  eviction or the image's full flush. `docs/architecture.md` says how the worker's publishes check
  the generation and epoch.

### The branch-cache resolver checks the front cache's eviction epoch
- The 2026-12-29 field log (build 0.3.5 (101) c6140e02cb7c, iPad16,3, iPadOS 27.3, 3072 MB guest RAM,
  768 MB JIT region as a 32-segment ring with a 512 MB pin tier, 4 CPUs) crashed `signal 11 in translated code`
  53.7 s into the session, just after the login screen came up: pc rx+0xf087a00 -- segment 30's window,
  slot 0 of the ring, its 4th fill under way with 0x25a00000 used -- far 0x1033fa830, x7 0x1033fa830,
  x15 = pc, x28 the HvCpu (cpu 3), lr 0x102c3ac5c, `helper ret` = pc, `miss site 0 last stub 0`, guest pc
  0x102c446c0 (EL0), `full flushes 1, evictions 5`. The faulting word is `ldp x7, x15, [x7]`, the
  read-TLB-entry load of an inline memory translation whose three preceding words build
  `x28 + ((x0 >> 14) & 0xffff) * 32 + 0x801000`; with x0 0x763b048180 and x28 = &cpus[3] they cannot make
  x7 0x1033fa830, so the pc was entered at the `ldp` itself. x15 = pc with `helper ret` = pc and C-helper
  scratch in x6/x7 is the return path of `fast_resume`: it handed back that address as the code of the
  block for guest pc 0x102c446c0.   rx+0xf087a00 is no block start (the nearest block the dump names begins 110504 bytes before it), and
  the return-table entry for that pc has another process's cid (0x5e0,
  current 0x6b8), so the address did not come from the return table.
- How it happens: `ijc_resolve` (`core/mmu.c`) looks in the CPU's direct-mapped front cache
  `pc_state->jc` before the block hash, as `lookup()` does, but tested only va, pa, flags and gen -- not
  the slot's `epoch` -- and did not stamp `epoch` when it filled the slot. An eviction unlinks the
  segment's blocks from the hash, returns their chunks to the free list and bumps `jc_epoch` for every
  CPU, so the slots are dropped without a sweep; the HvBlock structs keep their contents until a chunk
  is handed out again. After the eviction's drain bumped the epoch again and handed the segment to the
  writer, a CPU resolving the guest's return found its `jc` slot from before the eviction still matching
  va/pa/flags/gen: the stale block's `code` is now inside the refilled segment (another block's middle),
  and `hv_ijc_fill_checked` takes it (the guest mapping and page generation are unchanged), so the fill
  caches that address in the indirect-branch cache under the current salt and `fast_resume` jumps there.
- `core/mmu.c`: check `jc[j].epoch == jc_epoch` in `ijc_resolve`, as `lookup()` and `front_hit()` do, and
  stamp the epoch when filling the slot from the hash. `tests/test_mmu.c`: resolving a block, then
  dropping it from the hash and bumping the epoch (as an eviction does), a second resolve must return
  nothing rather than the dropped block's code.

### Ported the applicable ideas from upstream PRs #266, #267 and #268: branch-cache and call/return code layout, AES cryptor caching, targeted GIC updates, batched virtio-blk notify, and ISA feature advertisements
- `core/translate.c`: way 0 of the indirect-branch cache loads its tag and target with one `LDP`; a
  way-0 miss recomputes the set pointer from the tag in the cold code before the shared thunk
  (which checks ways 1..7 as before). `put_ijc_jump_reg` takes the register holding the target VA,
  so BR/BLR with a non-stolen register skip the `mov x15, rn`, and `put_call` writes the return
  entry `{tag, H}` with one 16-byte `STP` when x15 is free (a BLR x30 saves x30 in x15 first; the
  two-`STR` form stays for that case). `put_return` computes the table base and the index in
  parallel. `core/dispatch.c`: a block is put in the CPU's front cache when it is published, not
  only for a one-shot plain translation. Emitted words changed, so `__TIMESTAMP__` refuses
  translation caches of older builds as usual.
- `core/classify.c`, `core/sysreg.c`, `core/sysreg.h`: CFINV is copied to the host (FEAT_FlagM is
  advertised and runs natively); ID_AA64PFR1 (BT), ID_AA64ISAR0 (TLBIRANGE), ID_AA64MMFR0 (ECV)
  and ID_AA64MMFR2 (LSE2, TTL) are advertised; CTR_EL0.DIC is set when IC IVAU drops nothing
  (`hv_ctr_el0`) and the inline CTR_EL0 read uses it too. `read_reg` no longer reads the counter
  for registers that do not use it.
- `devices/aes.c`, `devices/aes.h`, `devices/vmapple.c`: a DATA command reuses a cached
  `CCCryptorRef` per [key context][encrypt][cbc] instead of a one-shot `CCCrypt` per command;
  the cryptors are released when that context's key changes (`drop_cryptors`) and at teardown
  (`hv_aes_free`), a CBC one is reset to the context's IV before each job, unaligned lengths are
  refused rather than buffered into the next command, and `update_irq` skips the GIC call when the
  line is unchanged. The cached pointers sit after the snapshot's AES section, like the scratch
  buffer before them (so `sizeof(HvAes)` moves the snapshot fingerprint as it did then).
- `devices/gicv3.c`: an SPI level change or MSI pend refreshes only the target CPU's line and
  best-SPI keys instead of rescanning every CPU. `devices/virtio_blk.c`: `notify` pops the whole
  available batch and publishes `submitted` once under the lock.
- All 25 host tests pass (`make test`).

### A chain committed into the segment being taken back after its scan is undone at the translation lock
- The 2026-12-29 field log (build 0.3.5 (101) 4da021a568d8, macOS Sequoia on Mac14,2, 1 GB JIT region
  with a 512 MB pin tier, 4 CPUs) crashed `signal 11 in translated code`: pc rx+0x1f200474 -- segment
  62's window, 2 MB into it, the ring's 4th fill of that segment under way at 5.2 MB -- far 0x1008,
  x7 0x1000, x28 the HvCpu (cpu 1), after login while System Settings ran; `full flushes 1,
  evictions 4`, the fourth (segment 34) complete. The faulting word is `str x30, [x7, #8]`: the
  call-site's return-table entry store, whose three preceding words build the entry address (a pool
  literal's bits 2..16 as the entry index, `x28 + idx*128`, `+0x1000` = `HV_CPU_RET_TAB`) and write
  the host return address. x7 0x1000 is `0 + 0x1000`: `x28` plus any index cannot make it, so the
  three words did not run -- the pc entered at (or one word before) the store. Two branches lead
  there (`B.cond` at rx+1f11f0a8, `B` at rx+1f1e8890, that one sitting between two stubs' words):
  a direct branch whose target used to be a block's first word and is now another block's middle.
- How a branch like that survives: the engine's net for "an exit chained into a segment whose scan
  has passed" is the drain's late sweep (`HV_EVICT_SWEEP`), off unless a log proves it, and the
  field log shows it off. The scan -- flat or, since the incoming-list change, the list walk --
  reads the tags once, in the first visit, with every CPU parked. But `HV_ASYNC`'s worker is not
  one of the parked CPUs: its page pass (HV_UNIT/HV_AOT, on in the app's Engine settings) places
  blocks and commits their exits, and a publish that waits on the translation lock while
  `evict_begin` runs lands after the scan -- tagged into the segment, unseen by this eviction,
  unchained only by the segment's *next* eviction, one whole lap (8 MB of refill) later. In that
  lap the site's B points at whatever code the refill put at the old block's address, which is the
  branch into the middle the log shows. A CPU's publish had the same hole in the old shape only if
  the stop caught it mid-placement; the worker has it every time.
- The fix, three parts (`core/dispatch.c`, `core/translate.c`, `core/machine.h`): `evict_begin`
  holds the translation lock (`HV_TR_EVICT_BLOCKS`) from phase 0 to the state flip, so the worker's
  publish either completes before the scan reads the tags or sees the eviction in flight -- the
  lock also keeps its hash insert out of phase 0's unlinking, which ran unguarded against the
  worker before. `stop_the_world`'s evict kind no longer holds the lock around the call (it was
  the same guarantee, and holding it twice is a self-deadlock -- the first test run hung there);
  the fallback full flush inside `hv_evict_blocks` takes the lock itself now. The placement's
  early chain (`hv_translate_place`) refuses a target in the segment being taken back
  (`hv_evict_chain_refused`): the exit keeps its stub, where an unchained exit already goes. The
  commit (`hv_translate_commit_slots`) re-checks under the lock (`hv_slot_chain_undo_evict`) and
  undoes a patch that was made before the eviction began -- the site's B back to its stub, the hot
  part's conditional back to the site, the slot unnamed -- instead of tagging it in.
- Also fixed while there: `evict_own` was counted twice since the stat moved to the drain (the
  scans kept counting under `HV_EVICT_OWN`); the scans' counts are gone.
- `test_evict_late_commit` (`tests/test_jit.c`): the eviction starts and its scan runs with nothing
  tagged, the commit then arrives, the guard undoes the patch (the site's B and the conditional
  back, the slot unnamed), and the eviction hands the segment over with nothing leading into it;
  with no eviction the guard is a no-op and the patch stands. `build/test_jit` (13 programs x 2
  seeds, the 64 KB ring round included), `build/test_aot` (the worker's stages), `build/test_mmu`,
  `build/test_exc`, `build/test_boot27`, `build/test_trans_cache`, `build/test_jit_image` and
  `build/test_code_hash` all pass.
- Not done, said plainly: the log came through the conversation as a transcription, and two
  details stay unverified against the file -- which of the two leading branches was the live stale
  one, and what the two data words at rx+1f1e8894 (`0063226e`, `0063226f`) are (stub words? pool
  halves?) -- the field log's file should be checked against the dump lines. And the fix's reach:
  a placement's commit follows its early chain within microseconds, so it cannot span an
  eviction's visits; the window the log's crash needs is the one the lock closes. The real check
  is the next field log: no crash, and the `chain_stale_site` line silent.

### The eviction's scan reads the segment's own incoming list: 5.6 ms of every eviction's stop down to the list walk
- The item the Sequoia-log change left as the next lever. The 2026-12-29 log (macOS 15, 1 GB JIT)
  says what the flat scan's 5.6 ms per eviction (202 ms over the boot's 36) is made of, and it is
  not the walk over the tag bytes: the walk matched ~17.4K slots per eviction, and ~17K of them
  were the segment's *own* exits (their placement site is in the segment going away), each
  classified by a random read of its site pointer that then does nothing -- the drain frees those
  slots from `seg_slots[seg]` anyway, in memory order. The real incoming chains were ~400 per
  eviction. So the scan's cost is per-*match* random reads, and the fix is not a faster walk over
  all slots but not walking at all.
- `HvMachine.slot_inc[seg]` (`core/machine.h`): a per-JIT-segment array of the exits other segments
  chained into it, appended by `hv_slot_target_insert` -- the one place a slot's target tag is set
  (`core/translate.c`'s commit, `chain()` in `core/dispatch.c`, the placed-code image's restore),
  which now names the site's segment beside the target's. An own slot (site and target in one
  segment) is not listed: the drain owns it. The append costs one sequential write; it is not on
  the hot chain path -- `chain()` refuses a slot that is already tagged, so a slot is appended
  once per chaining cycle, exactly when its tag is born. Appends never stop, whatever
  `HV_EVICT_INC` says, so the scan's mode can turn mid-boot. There are no per-slot link arrays at
  all (the shape this was deferred over -- doubly-linked lists, ~8 bytes a slot, and a rewrite per
  chain): the eviction is the list's only reader and it consumes the array whole -- `evict_begin`
  steals it in a swap (the segment restarts a fresh list in the freed buffer), the scan re-checks
  each entry's tag (an invalidation that cleared one since leaves a stale entry that costs one
  read), and the unchain's own re-checks make a duplicate entry for a re-chained slot a no-op.
  The arrays hold what accumulated since the segment's last turn-over -- about 400 entries a
  segment in this log, a few MB where a run chains heavily across segments.
- `evict_scan` (`core/dispatch.c`) walks the stolen list instead of every slot: the same
  per-candidate work the flat walk did per match (tag read, site's segment, `HV_EVICT_OWN` skip,
  into `evict_cross` for the bucket), sliced the same way, and none of the walk. The flat walk
  stays as `evict_scan_flat` for `HV_EVICT_INC=0` and for a segment whose list could not grow
  (the push marks it instead of losing the slot; the flat scan recovers everything from the tags,
  the counter is `HvStats.evict_inc_flat` and the stats line says when it moved). The background
  path (`evict_unchain_now`) takes the same branch. `evict_own` moves to the drain, which walks
  `seg_slots[seg]` anyway: own exits whose tag named the segment, the same set the flat scan
  counted at scan time. A flush resets the lists with the tags.
- The knob `HV_EVICT_INC` (Code cache, off in the core build -- the tests drive both shapes -- on
  in the app's Engine settings). Measured here only as equivalence: `test_evict_incoming_list`
  (new, in `tests/test_jit.c`) runs `evict_setup`'s crafted evictions through the list path in one
  visit and in slices and through the flat path, and `evict_same` holds -- the same unchained
  count (128), the same tables, the same patched-back words. Not yet measured on a device: the
  next field log answers it, the eviction line's scan phase should drop from ~5.6 ms toward the
  list's walk (hundreds of entries), and the `flat` line should stay silent.
- All 27 host tests pass; the iOS library builds. Not done, said plainly: the unchain itself (the
  larger half of the exits phase, ~28 ms an eviction) still walks its list per slot with the same
  random reads -- the scan's win does not touch it; and the scan's list does nothing for a run
  whose chains land in the segment being filled (the own-dominated shape this log shows) beyond
  deleting the walk, which is what it was asked to do.

### The code-check page hash on the CRC32 unit: four crc32cx chains instead of a serial multiply chain
- `page_hash` (`core/machine.c`, now `hv_code_hash_page`) hashed each 16 KB code page with one
  serial multiply chain -- 2048 dependent rounds, each `h = (h ^ w) * 0x100000001b3 + (h >> 29)`
  waiting on the last -- which is latency-bound work the compiler cannot vectorize: measured
  ~2.53 us a page on the build Mac (build/bench_code_hash, Apple Silicon, the engine's own
  `-mcpu=apple-a14`). It runs at every code-page note (`hv_code_check_note`: the first translation
  of a page, so `HV_PRECACHE`/`HV_AOT`'s per-launch pre-placement pays it dozens of times) and in
  `hv_code_check_all` over every code page at every flush where `HV_CODE_CHECK` is on.
- The host's CRC32 unit takes the same bytes at 8 an instruction. Four interleaved `crc32cx`
  chains hide its latency: **~0.50 us a page, 5.1x, ~33 GB/s -- still compute-bound, not memory
  bound**. The four-accumulator FNV form the change considered first measured ~0.65 us (3.9x);
  the CRC32 form won and is a pure drop-in. crc32cx needs Armv8.1; the floor the CFLAGS name is
  A14/M1, which has it, so no runtime probe and no fallback path. `build/bench_code_hash` keeps
  the four candidates on the same bytes to re-measure on another host (nothing asserted, like
  `build/density`).
- Safe by construction: the value is runtime-only -- `code_hash` is allocated only under
  `HV_CODE_CHECK`, never written to a file, and the note and the check both call this one function
  -- so the value's meaning is within one boot and the shape was free to change. Each word feeds
  exactly one chain, so a word's change moves the fold; the fold's collisions are the detector's
  false negatives, which the 64-bit chain had too (a hash detector, not a checksum of record).
- `hv_code_check_all` now answers how many noted pages moved (the call sites ignore it), and
  `hv_code_hash_page` is public for the tests. `build/test_code_hash` (new, in TESTS) holds the
  property the detector needs: the same bytes hash the same and never 0, a word's change moves it
  wherever the word sits, and the note/check pair answers once per change and nothing for a page
  that was never noted. All 27 host tests pass; the iOS library builds.

### The placed code persists across boots: HV_JIT_IMAGE, a placed-code image beside the translation cache
- Item 5 of the runtime list (persistent, relocatable native code). The plans already carry what
  the emitter wrote, and a warm block's first touch still costs ~420-550 ns replaying and placing
  them (`build/test_aot` stage 1', dyld's 36,065 blocks; stage 0 is ~586 ns) -- the lookup, the
  pool move, the rel patches, the slot bookkeeping, a memcpy and an instruction-cache barrier
  each. This change keeps what placement *produced* instead: at a save (every caller of the cache's
  dump: the 300 s timer, the app going to the background, the machine ending), the live blocks are
  walked out of the hash in batches under the translation lock (the lock chain(), the invalidations
  and the evictions hold, so a copied word is a settled one), each block's plan is read under the
  cache's lock for the things placed words cannot say (the pool's kinds, the sites, the branch
  records, the plan's own hash to check the page against), and the placed words go into
  `<cache path>.jit` at the JIT word offsets they sit at, beside the ring's own state (used, end,
  the segments' map, epochs and use stamps). File: `core/jit_image.c` (new), `hv_machine_trans_cache_save`
  (`core/machine.c`) calls it; knob `HV_JIT_IMAGE` (Translation section, off in the core build, on
  in the app's Engine settings, like `HV_AOT`); `HvMachine.block_cold` (one u32 a block: the cold
  part's word offset, which nothing recorded before -- placement now writes it and the three
  publish paths copy it in); byte budget `HV_JIT_IMAGE_MB` (512).
- The restore rides stop_the_world. `hv_jit_image_ask` is posted the moment this boot's text anchor
  is found (`host/legacy_vmm.c`), the one point where the slide from the recording boot is known;
  it asks for a full flush, and the stop's handler runs the restore after `hv_flush_blocks` with
  every CPU parked (`core/dispatch.c`) and the translation lock held. Each block goes back at its
  recorded offset: the hot and cold words as placed (only a site's own word is rewritten -- an
  unchained exit's B to its stub, recomputed from this chunk's geometry out of the rel list, since
  the image's word may be a chain the recording boot made), the pool rebuilt for this boot (host
  pointers from this boot's mappings, PC-built guest addresses moved by the anchor slide, a user
  mapping that has moved leaving its blocks to their plans), fresh slot numbers written into the
  stubs and the slots' side state filled exactly as placement's commit fills it (targets, cross-page
  addends, the segment's slot list), exits re-chained as placement chains them (same-page exits to
  blocks that are here now, page units' links within their own segment, the rest on their stubs),
  the chunk trampolines written where the blocks' own loader branches name them, the pages marked
  as code with their write protection carried into every CPU's TLB, one instruction-cache pass over
  the extent, and the ring continues after it. `HvMachine.image_asked`/`image_done` gate it once a
  boot; `HvStats.image_blocks`/`image_words`/`image_skip` count it; the log line says how many came
  back, how many went to their plans and why.
- Every block is checked before anything is written: the page must still hold the bytes the block
  was made from (the plan's hash, as a replay checks), the mapping must have an anchor to slide by,
  the pool's kinds must all be ones this build moves, the sites' words must read as this build's,
  and the exits must find slots. The file is refused whole when the emitter's fingerprint (the
  cache's own) differs or the region's geometry (size, segments, pinned tier, `HV_JIT_CAP` limit,
  and a ring state inside them) is not what it was written for; a boot that can restore nothing
  keeps the region as the flush left it. A block that cannot be restored is left to its plan, which
  replays as before -- nothing falls back on luck.
- Measured: `build/test_jit_image` (new, in TESTS) saves a machine's placed blocks, flushes,
  restores and checks that the words come back byte for byte but for the stubs' slot numbers, the
  dispatcher finds the restored block and re-translates nothing and replays nothing, the exits are
  chained again, a block whose page changed is refused, and a boot whose kernel image slid re-keys
  the restored blocks at the slid VA (the harness cannot also slide the physical page, so the
  restored-and-re-keyed block's presence is checked and the copy of the program at the slid address
  still runs the same answer through its plan). All 26 host tests pass; the iOS library builds.
- Not done, said plainly: nothing of this has run on a device yet -- the knob is in the app's
  Engine settings (on), so the next field log with a second boot on it answers whether the restored
  blocks hold (the `jit image: restored` line) and what the boot's replay counts show; the capture
  costs the save a few lock-held batches (a block a ~256-block batch, verified live under the lock
  before its bytes are copied), which the save's own flash writes already dwarf; and the eager
  restore's boot-time cost (one copy of the extent and one cache pass over it) is not yet measured
  against the replay work it replaces -- the log line prints both sides of that (the restore's own
  ms and the ring's resume point).

### The eviction's fixed costs measured off the Sequoia log: the last-visit slot sweep is a net, not work, and the return tables and front cache re-key instead of being memset
- The Sequoia log in this session's scratchpad (`henge.log`, macOS 15 guest, 1 GB JIT, `HV_STATS=1`)
  says where an eviction's time goes, and it is not where the last fixes looked: over the boot's 36
  evictions, the phases sum to scan 202 ms, blocks 67 ms, **exits 1007 ms** of 1299 ms stopped, with
  the longest single visit 48.9 ms (the first eviction's first-touch of the per-CPU tables), and the
  exits phase is mostly two things the log proves are not work. The drain's last visit sweeps every
  slot the cache ever handed out (up to `HV_MAX_SLOTS`, 6 M) for a slot whose *value* still names the
  segment after its *tag* went; it printed nothing in the whole log -- `still named/held/chained`
  never appears -- so ~216 M slot-checks caught nothing across 36 evictions, at roughly 12-30 ms of
  stopped CPU an eviction. And the first and last visits memset, per CPU, the 8 MB of return tables
  (`hv_ret_clear`) and the 2 MB of front-cache entries (`jc`), twice an eviction: ~80 MB of memset
  in stops, on tables the engine already knows how to re-key in O(1).
- `core/dispatch.c`, `core/mmu.c`, `core/machine.h`: the sweep is behind `HV_EVICT_SWEEP` (off by
  default; `HV_JIT_POISON`'s runs keep it) and counted when skipped (`HvStats.evict_sweep_skipped`,
  a line under the stats line when it moves). The writer analysis that makes it a net rather than
  work, now in the code beside the knob: chain and placement set a slot's value and its tag
  together, unchain, invalidation and the drain clear both, all under the translation lock or
  before the stop that begins the eviction releases the CPUs (a translate-and-publish is not
  interruptible by a stop), so at handover a slot whose value names the segment without its tag is
  a bug. The net's own tests (`test_evict_late_chain`, `test_evict_untagged`,
  `test_evict_late_sweep_slices`) set the env and keep passing; a new `test_evict_sweep_gate`
  checks the skip count and that the env runs it.
- `hv_ret_evict_clear` (`core/mmu.c`) empties both halves of the return tables the way a
  whole-regime TLBI already does: the kernel half's salt moves (`ret_new`) and the user half's
  global generation moves (`ret_user_drop_all_local`), which re-keys every tag -- a tag is
  `VA ^ ret_salt` -- without touching the 8 MB. Where a generation is near running out, or no
  process is current (the user salt then names no generation a bump would re-key -- found by
  `test_evict_return`'s first run), the ordinary clear runs. The front cache dies by a per-CPU
  `jc_epoch` stamped into each entry (`front_put`, checked by `front_hit` and `lookup`) instead of
  a 2 MB memset. Both run at the eviction's begin and its last visit; a full flush keeps the
  ordinary clears (everything is going there anyway). `test_evict_return` now asserts the re-keyed
  semantics -- the old tag no longer answers under the salt in force, the kernel half's salt moved
  at begin and at the last visit -- and the tables refill as returns happen, which is what the
  stage-1' numbers already priced: a return's refill is the raw-return path's miss, not a memset.
- Not done from the same list, said plainly: the scan phase (202 ms over the boot, 5.4 ms an
  eviction reading every slot's tag byte) still needs a per-segment list of incoming slots to
  become O(incoming); the promoted-plan turn-over fix from the previous change is in but unmeasured
  on a guest; and items 1-4 of the runtime list (multi-block compilation, memory-access fast paths,
  direct branch linking, register residency) are already in the tree -- superblocks run blocks past
  conditional branches (`HV_SUPERBLOCKS`, on), page units link a page's branches directly
  (`HV_UNIT`), exits chain and calls return through the RAS tables, and the inline memory path is
  one `LDP` tag+addend with `HV_GROUPS` batching -- so the remaining measured lever this log leaves
  is the scan's per-slot walk, and after it the per-block translate cost itself.
- All 25 host tests pass, including the three sweep tests under the env and the reworked
  `test_evict_return`; the app's engine sources compile (no Swift change in this one).

### Deferred TLBI acknowledgement, async page pass, fast device loads, and the AES scratch buffer
- `HV_TLBI_DEFER` (Memory and TLB, on): a broadcast TLBI's remote acknowledgement wait moves from the
  TLBI instruction to the guest DSB after it, where the architecture puts that completion
  (`hv_tlbi_defer_sync`/`hv_tlbi_sync_pending`, `core/machine.c`; `HvCpu.tlbi_pend` at 0x610;
  `core/sysreg.c`). The translated DSB tests the count inline and takes the new helper op
  `HV_OP_BARRIER` only when something is pending. Up to 16 waits batch before the list drains, WFI
  drains before sleeping, and `HV_TLBI_DEFER=0` restores the old wait. Also, an `ASIDE1` naming a
  non-running ASID no longer flushes the live user TLB (the running space's entries stay; the named
  space's stash, walks and branch-cache targets still go).
- `HV_ASYNC` (Translation, on): the page pass (unit pass, or `HV_AOT`'s cached starts) runs on a
  utility-class worker thread instead of the translating CPU's thread, queued FIFO up to 512 pages;
  inline when no worker runs, dropped when the worker is behind (blocks still translate on demand).
  `hv_translate_precache_page`/`hv_translate_unit_try` are split into machine-level bodies the worker
  calls; the unit stamp is a compare-exchange so a racing CPU and worker run once.
  `hv_page_async_drain` is used by tests.
- Fast device loads (`HvMmio.fast_read`, `hv_mem_fast_device` in `core/mmu.c`, called from the TLB-miss
  thunk in `host/enter.S` after a refill miss): a simple single GPR load from a device that provides a
  general-registers-only, call-free callback is completed without the full helper's save/restore of
  all 32 Q registers. `devices/aes_fast.c` (compiled `-mgeneral-regs-only`) provides it for the AES
  engine's first-page status registers; FIFO writes and everything else stay on the helper.
- AES DATA (`devices/aes.c`): one scratch buffer kept on the device replaces the malloc/free per
  command, and a command whose source and destination buffers do not overlap writes straight into the
  guest's destination (no intermediate copy).
- Translation-cache format version 28 (`henge-trans-28`): plans of a DSB carry the `HV_OP_BARRIER`
  helper record, so a version 27 file is refused whole and made again. Tests: `test_mmu` 500 checks
  (ASIDE1 scope, deferred TLBI batching/drain and knob-off), `test_jit` barrier program plus pending
  DSB (`deferred TLBI sync at DSB`), `test_mem` fast_read device path, `test_aot` `HV_ASYNC` stage.
- `make ios-sim-lib IOS_STUBS=1` passes; all 25 host tests pass. (The committed `Henge.xcodeproj` is
  behind `project.yml`; the app build needs `xcodegen generate` first, as before.)

### HV_AOT: a page's other block starts are placed from the translation cache before the Mac asks for them, and build/test_aot measures the pipeline stage by stage
- The pipeline's stages had no single measurement: a cold block is decoded, emitted and placed
  (`hv_translate_emit` + `hv_translate_place`); a warm block's plan fills the emitter's buffers
  (`hv_translate_replay`) and placement still runs; a pre-placed block costs the dispatcher's
  lookup alone. What a warm boot pays per block and what placement (rather than decoding) is left
  in it decides whether the next stage after plans — persisting placed code — is worth building,
  and the field log's `translated 105K/s` with `blocks 0.22M/s` had nothing to be read against.
  `tests/test_aot.c` runs one block of code through the whole pipeline and prints each stage:
  stage 0 (cold decode+emit+place), stage 1 (plan replay+place, this boot, after `hv_flush_blocks`,
  which keeps the plans), stage 1' (the same from the file a previous boot wrote: what a warm boot
  pays), stage 2 (pre-placed: the hot run), and the AOT pass. It takes real binaries on the command
  line (as `build/density` does) and drives stage 0 and 1' by hand through the dispatcher's own
  emit+place and replay+place calls. The build Mac's numbers (macOS 15.6.1 host, this build):
  dyld's 36,065 `__text` blocks cost 586 ns each cold and 420 ns replayed (1.39x); zsh's 30,684
  blocks 691 and 553 ns (1.25x); every block replayed, none emitted again. The bench programs
  (which run) show stage 2 at 0.4-0.8 ms a run against stage 0's translation of 3-9 blocks, and
  the hot run of the AOT machine at the stage-2 cost. `Makefile` adds the rule and the test to
  `TESTS`; all 25 tests pass.
- `HV_AOT` (`core/translate.c`, `core/machine.h`, `core/machine.c`, `ios/Henge/EngineTuning.swift`)
  is the stage between 1' and 2: when a page's first block is placed, the page's other plausible
  starts are placed from the cache at once — replayed where a plan answers, emitted and placed
  where it does not — and published as plain blocks (`preplace_publish`, the dispatcher's publish
  tail with the room and duplicate checks `hv_translate_unit_try` runs its own pass under),
  counted in a new `HvStats.aot_placed`. `hv_translate_precache_page` ran this pass only as
  record-only (`HV_PRECACHE`); with `HV_AOT` it places, and it no longer stops at an unanchored
  mapping, a trace or a verbose run, or a region without a unit array — the cases
  `hv_translate_unit_try` does not cover. It is runtime policy (the emitted words are the same, so
  the emitter fingerprint does not move) and needs a recording translation cache; off unless asked
  in the core build, on by default in the app's Engine settings, as `HV_UNIT` is. The test checks
  it end to end: with the knob on, every bench program's run places more blocks than stage 0's
  executed set (the page's other starts, +25 ahead for each bench page), `aot_placed` is counted,
  the hot run places nothing, and every stage's results match stage 0's registers.
- Two measurement traps the test documents for the next one: the stage counters
  (`cache_replays`, `translated_insns`, `translated_words`) are only kept when `stats_interval`
  is on, and the recorder hashes the block's bytes through `hv_phys_ptr`, so a corpus whose guest
  VA does not map onto its host pointer at the same offset (a `__text` not page-aligned) records
  hashes of the wrong page and every replay is refused as a byte mismatch — 36,026 of 36,066 in
  the first run of the corpus, before the test's VA was made to match its mapping.

### Content and spill keys carry a fingerprint of the block's first words, so one-page anchors no longer collapse every code page into one chain
- The 2026-12-28 log after `418061e` (build `0.3.5 (101) 418061e`, iPad16,3 iPadOS 27.3, macOS 15
  guest Mac14,2, 4 CPUs, 2048 MB RAM, 768 MB JIT, `HV_PIN_MB=512`, `HV_TRANS_CACHE_SPILL_MB=512`,
  `HV_STATS=1`, with `HV_UNIT=1`, `HV_REVIVE=1`, `HV_ANCHORS=1`, `HV_PRECACHE=1`, `HV_QOS=ui`,
  `HV_EFFICIENCY=off`) has three guest sessions. The cold session A reaches the login screen in
  15.1 s; warm session B loads 4,466,875 plans / 1509.5 MB (stopped by the host at 22 s); warm
  session C loads 4,507,097 plans / 1524.7 MB and takes 33.4 s -- twice as slow as the cold boot.
  The previous TLBI/sync fix holds (`every address space's cached targets` near 0-74/s vs
  1000-4170/s, `tlbi acks` mostly 1-13%), but translation and its lock are still saturated:
  idle desktop translation runs at 20-100K blocks/s with `translate_ticks` 100-250% of wall time
  and `cpu thread ran` 8-50%; `translation lock` shows `invalidate` held 21-36% and waited 49-84%
  (waits up to 105.3% at t=35); at t=102 session C has `key hits 1427/s (bad 13/s), content hits
  7700/s (misses 12575/s), from the spill 866/s`; at t=3 s `from the spill 34,523/s, content hits
  4667/s, content misses 34,968/s`. During session C boot the gate spilled 1,091,798 plans; by
  108 s host `phys` is 7152.1 MiB with 1039.9 MiB available before jetsam, the JIT is full
  (`768.0 used/768.0 region`, the 512 MB pinned tier leaving a 256 MB ring) and the ring evicted
  128 times in 60 s, dropping 3275K blocks.
- The log has 5837 `user mapping anchored at` lines, and 5779 of them are exactly one 16 KB page
  (the guest pages file-backed code in and out, so the descent meets a hole below almost every
  page). A one-page anchor makes `va - anchor` the in-page offset (0..0x3fff) for every code page,
  so `hv_trans_cache`'s content table keys `(iv, space, flags)` and the spill directory's 32-bit
  key mix all code pages' blocks at the same offset across the whole system. Chains grow to the
  `HV_TC_PAGE_PROBES` (128) cap, each probe walking random 48-byte entries under the cache's lock
  on every replay miss, and the spill directory's 64-slot probe clusters for the shared keys fill
  with overwritten/lost records whose scans still read and sum many records from the 512 MB
  mapping. This arrived with anchors (`3619a38`, Dec 27); the Dec 24 builds (`9448da7`/`75545c1`)
  had no anchors and keyed content lookups by exact raw VA, which is why they were much faster.
- `core/trans_cache.h`/`.c`: `HvTransCacheEntry` gains a 24-bit fingerprint `fp[3]` in its existing
  padding bytes (the struct stays 48 bytes, asserted), computed by `hv_trans_cache_code_fp` from
  the first up to four guest instruction words and never zero. `record_plan` (`core/translate.c`)
  fills it from the block's physical page words the replay lookup will see. The content table key
  and chain probe include it, and the spill directory mixes it into `key32` and keeps it in the
  slot's fourth word (previously unused). Entries or records without a fingerprint (0, e.g.
  metadata and tests) keep the old key and lookups fall back to it (`content_legacy` and a second
  spill probe pass with fp 0), so a promoted spill record carries its fingerprint into the arena.
  The trans-cache file format becomes version 27 (`henge-trans-27`): record bytes 37..39 hold the
  fingerprint and the `used` mark moves to the top bit of `plan_len` (record word at offset 32);
  the spill container keeps version 4 with q[3] holding the fingerprint. A version 26 file is
  refused, so the first boot on this build is cold.
- `tests/test_trans_cache.c`: a 160-plan one-page-anchor case (all at one in-page offset, distinct
  fingerprints) checks each plan is found and an uncached page misses (the old key lost the oldest
  past 128); a 100-record one-page-anchor spill case checks every record is still found in its own
  probe window; the existing fingerprint-0 spill/content tests cover the legacy fallback. Verified
  on the build Mac: `test_trans_cache` (0 failures), `test_mmu` (489 checks), `test_jit` (12
  programs x 2 seeds, 360 blocks), `test_boot27` (45 checks), `test_mem` (12 programs x 4 modes +
  mmio), `test_exc` (110 checks), `test_workload` (16 checks), `test_operands` (36 cases),
  `test_classify` (43 cases) and `make ios-sim-lib IOS_STUBS=1` all pass/build. Not booted in a
  guest: the next log should show content misses and `from the spill` scans far lower,
  `translate_ticks` and `translation lock` waits down, and a warm boot nearer the 15 s cold one.

### An all-address-space TLBI bumps one global return generation, so it is no longer posted to every other CPU
- The 2026-12-28 log after `2b283c3` (build `0.3.5 (101) 2b283c33ae64`, iPad16,3 iPadOS 27.3, macOS 27
  guest Mac17,13, 4 CPUs, 3072 MB RAM, 768 MB JIT, `HV_PIN_MB=512`, `HV_TRANS_CACHE_MB=2048`,
  `HV_TRANS_CACHE_SPILL_MB=1024`, `HV_STATS=1`) still finds the guest slow: the host process spends up to
  65% of one CPU waiting for TLBI acks (51 s 49.1%, 81 s 57.7%, 94 s 65.3%, 106 s 64.2%, 109 s 62.9%, 110 s
  50.4%) while the guest's vCPUs sit blocked, and `TLBIs left to other CPUs/s` shows `every address space's
  cached targets` at 1000-4170/s late in the run (3 s 1056, 79 s 2643, 84 s 4170, 87 s 3235, 109 s 1458).
  The anchor fix in this log works (the shared cache's pinned anchors appear), but the run is cold (the trans
  cache file is from another build: 0 plans loaded), the pinned tier is full by ~39 s (`jit 768.0 used/768.0
  region`), the ring evicts (255 evictions, 6628 ms, 5809K blocks dropped by 110 s) and host memory sits near
  jetsam (`phys=8046.7 MiB`, 145.3 MiB available before the 8188 MB limit at 125 s).
- `ret_user_drop_remote(cpu, -1)` (`core/mmu.c`) walked every user id the target CPU had given and gave up
  past `next_cid > 8192`, returning 0 so `core/sysreg.c` posted the TLBI to every other CPU and
  `hv_cpu_sync` waited for its acknowledgement: past the cliff every all-ASID TLBI (xnu's VAALE1IS/VAAE1IS)
  became a synchronous cross-CPU exit. `core/mmu.c` now carries a 32-bit global user generation
  (`HvCpu.ret_gen_all`, `core/cpu.h`) in bits 31..0 of the user return salt, which no process's salt
  carries past: a local all-ASID drop bumps that one counter, and a remote one bumps it atomically from
  the other CPU's thread, so the drop is done there with no posted TLBI and no walk over the process ids.
  Near 0xfffffff0 the target clears the user half and starts again as before. `core/machine.c`'s
  `hv_ret_clear` and `core/mmu.c`'s `ret_user_clear`/`ret_user_switch`/`ret_user_sync` use the same salt.
- `hv_cpu_sync` (`core/machine.c`) checked its 100 us probe, 1 ms phase probe and 1 ms `HV_SYNC_BOOST`
  nudge only when `!(spins & 63)`; with `HV_SYNC_WAIT=1` each turn past 64 spins sleeps up to 100 us in
  `__ulock_wait`, so those checks came up to 6.4 ms apart and a 1-5 ms wait usually had no probe and no
  nudge (the log's `sync nudges` mostly 0-11/s). The checks now run every turn once the loop sleeps.
- `tests/test_mmu.c`: the return-salt block checks that an all-address-space page flush bumps only the
  global generation and that switching back to another process after it carries the new global generation;
  a new block sets `next_cid = 0xffff` and checks that `hv_tlbi_drop_remote_va(..., -1)` is done from here
  (returns 1) and changes only the global generation. Verified on the build Mac: `test_mmu` (489 checks),
  `test_jit` (12 programs x 2 seeds, 360 blocks), `test_boot27` (45 checks), `test_trans_cache`, `test_mem`,
  `test_exc` (110 checks), `test_workload` (16 checks), `test_operands` (36 cases), `test_classify` (43
  cases) and `make ios-sim-lib IOS_STUBS=1` all pass. Not booted in a guest: the next log should show
  `every address space's cached targets` near zero and far less `tlbi acks` waiting.
- `docs/architecture.md` says how the user return salt carries both generations.

### Anchor descents step over lazily unpresent pages inside the shared region, so the dyld shared cache is pinned
- The 2026-12-28 Sequoia log after `92a4330` (build `0.3.5 (101) 92a4330cbbd0`, iPad16,3, macOS 15 guest
  Mac14,2, 2 GB RAM, 768 MB JIT, `HV_PIN_MB=512`) still has `anchors=2048` and `pinned=0`: 793 of the
  2048 extents are shared-region pages and 1994 are one page long (46 two pages, 4 three, 2 four, 1 five,
  1 seven). The pinned tier therefore holds only the kernel's 74 MB of its 512 MB while the 256 MB ring
  is full and churns (`jit 330.0 used/768.0 region`, 965 evictions, 9.6 s total, 21.9 M blocks dropped in
  191 s; shared-region light fills are 95% of user fills). Sequoia maps the shared cache's pages lazily,
  so the pages between a block and the cache's `dyld_v1` header are usually unpresent and the descent
  ended at the first hole, one page below each block; the shared cache's header page was only reached
  when the pages happened to be present.
- `core/anchor.c`: inside the macOS shared-region window (`0x180000000` to `0x280000000`, the range
  `mmu.c` already counts as the shared region), `anchor_discover` now steps down one page at a time over
  unpresent pages (and over present superpages, so the header page inside one is not skipped) instead of
  ending the run at the first hole. A present leaf is recognised from any walk result (including a
  permission fault, whose `w.pa` is known), its first bytes are read for `dyld_v1`, and the resulting
  extent from the header page is pinned as before. A descent that reaches the bottom of the window
  without finding the header records the whole window as unanchored, as it does for any run it cannot
  anchor. The old contiguous descent is unchanged for every VA outside the shared region. `core/anchor.h`,
  `docs/trans-cache.md` and `docs/architecture.md` say so.
- `tests/test_mmu.c`: a shared-region run with the header page carrying `dyld_v1` and its access flag
  clear, an unpresent page and a present page unreadable at EL0 between it and the block, checks that
  the descent crosses them to the header, pins the extent, and grows it for a block above. Verified on
  the build Mac: `test_mmu` (484 checks), `test_jit` (12 programs x 2 seeds, 360 blocks), `test_boot27`
  (45 checks), `test_trans_cache`, `test_mem`, `test_exc` (110 checks), `test_workload` (16 checks),
  `test_operands` (36 cases), `test_classify` (43 cases) and `make ios-sim-lib IOS_STUBS=1` all pass.
  Not booted in a guest: the next Sequoia log should show a `dyld shared cache: pinned` line with the
  shared cache in the pinned tier and far fewer ring evictions.

### Anchor descents cross pages whose access flag was cleared, so the shared cache is pinned and the registry holds real mappings
- The 2026-12-28 Sequoia log (build `0.3.5 (101) 646b4a08c8e7`, iPad16,3, macOS 15 guest Mac14,2,
  2 GB RAM, 3 vCPUs, 768 MB JIT, `HV_PIN_MB=512`) has all 2048 `user mapping anchored at` lines
  filled by early boot and every one a single 16 KB page (`0 MB below it`), with no
  `dyld shared cache: pinned` line at all. The pinned tier therefore held only the kernel's ~75 MB
  of its 512 MB: `jit 331.0 used/768.0 region` means a 256 MB ring and 75 MB pinned, with 437 MB
  of the region unused. The 256 MB ring evicted 2264 times in 418 s (`21.5 s` total, longest
  35.4 ms), dropped 50.2M blocks and re-translated them, and `translated` sat at 50-174% of wall
  time with `GPU frames/10s` down to 38-86 late in the session. The trans-cache free-list fix is
  in this log and holds: 11 turn-overs in 1121 ms, no lock collapse.
- `core/anchor.c`'s descent ended a run at any walk fault, including `HV_FSC_ACCESS(level)`: xnu
  clears the access flag to age a page, so the valid page below each block looked unmapped. On
  Sequoia the shared cache's header page itself had its access flag clear, so the descent stopped
  one page above it, never saw the `dyld_v1` magic, and the registry filled with one-page runs.
  The descent now steps over an access-flag fault (the page is mapped and `w.r` says whether it is
  readable); `core/mmu.c` fills the permission fields before returning that fault, keeping the
  fault code and all other walk results unchanged. The doc comments in `core/anchor.h` and
  `docs/trans-cache.md` say so.
- `tests/test_mmu.c` anchors a three-page run whose lower and middle pages have the access flag
  clear and whose base page carries `dyld_v1`: it checks the anchor is the run's base and
  `hv_anchor_pinned` is set. Verified on the build Mac: `test_mmu` (480 checks),
  `test_jit` (12 programs x 2 seeds, 360 blocks), `test_boot27` (45 checks),
  `test_trans_cache`, `test_mem`, `test_exc` (110 checks), `test_workload` (16 checks),
  `test_operands` (36 cases), `test_classify` (43 cases) and `make ios-sim-lib IOS_STUBS=1`
  all pass. Not booted in a guest: the next Sequoia log should show far fewer anchor lines, the
  `dyld shared cache: pinned` lines, a JIT extent near the region size with far fewer evictions,
  and warm-boot plans anchored for the shared cache and apps.

### Grouped accesses keep their group across SP adjustments and flag-only instructions (upstream #262)
- Ported the `plan_groups` part of Leviidev/Henge#262 (`core/translate.c`): `CMP`/`CMN`/`TST`/`CCMP`/`CCMN` with Rd=31 (XZR) no longer end the group they sit in (they modify flags only, not SP), and 64-bit `ADD/SUB Xd, Xd, #imm` update `delta[rd]` when the offset stays within `GROUP_SPAN` instead of killing the group, so stack prologue/epilogue adjustments and their accesses stay one group. Priority is `HV_GROUPS=1`, which the app already defaults to (`ios/Henge/EngineTuning.swift`).
- The PR's other half -- moving `emit_group_copies` into the cold section and its `Ool.cold` plumbing -- is not ported: this fork removed `emit_group_copies` in favour of `HV_OP_GROUP` and `nogroup_once` plain retranslation (`core/translate.c`, `core/dispatch.c`).
- `tests/mem_programs.S`'s `PROGRAM groups` gains the PR's `cmp`, `tst`, `sub sp`, `str`/`add sp` sequence (run by `test_mem`, which sets `HV_GROUPS=1`). Verified on the build Mac: `build/test_mem` (12 programs x 4 modes + mmio, 0 failures, groups `fast path` 0 slow-path accesses), `build/test_jit` (12 programs x 2 seeds, 0 failures) and `build/test_mmu` (478 checks, 0 failures). Not booted in a guest.

### Translation-cache placement uses exact-size free lists instead of scanning the free map under the cache lock

- The 2026-12-28 logs (`0.3.5 (101) 2bcb1036a582`, iPad16,3, 1.5 GB arena, 4.5M entries) turn over
  once at 57 s (`turn-overs 1 (88 ms)`), then fill the arena with 10-40K translated blocks/s while
  `translated` reports 113-195% of wall time and the process uses only 0.55 core: after the turn-over
  the tail is spent and every `add_plan_locked` called `map_take` over the 24 MB `free_map` (a
  bit-by-bit loop over every word): a 128 KB window, then a 2 MB window, then the whole 3M-word map -- all under
  `c->lock`, which `hv_translate_replay` holds for every vCPU. Frame output stops (`GPU frames/10s`
  244-280 at 43-53 s, 38 at 63 s, 0 from 73 s) while every guest thread waits on that lock.
- `core/trans_cache.c`: the free map is still maintained, but runs are now kept on exact-size doubly
  linked lists (one head per size in 8-byte units, sizes up to the 1 MB maximum plan, with a summary
  bitmap for the next non-empty size) and merged with their neighbours as they are given back through
  an open-addressing boundary table (start and end unit -> record). Placement is O(1) for a run of the
  plan's own size, else splits the smallest larger run; no arena page is written to drop a plan. The
  bit-map scan remains for units the lists do not hold (a test's direct marks, or a failed record
  allocation: `free_units != free_tracked` clears the lists and falls back to the scan). `compact_locked`,
  reset and load clear the lists. A randomized stress case in `tests/test_trans_cache.c` (4000 adds of
  mixed plan sizes through turn-overs, splits and merges) checks every plan still parses, the index
  still finds every entry, live bytes + free holes + unused tail equal the arena, and `free_units ==
  free_tracked`.
- Measured on the build Mac with `core/trans_cache.c` alone (temporary benchmark, 1.5 GB arena, 4.57M
  entries, 3.5M mixed 12-680 B plans): the first turn-over runs at 0.92 s of fill, then 300K further
  adds cost 0.5 microseconds each with `free_tracked == free_units` throughout (old code scanned the map
  per add). `test_trans_cache`, `test_jit` (12 programs x 2 seeds), `test_mmu` (478 checks),
  `test_boot27`, `test_mem`, `test_exc`, `test_workload`, `test_operands`, `test_classify` and
  `make ios-sim-lib IOS_STUBS=1` all pass/build on the build Mac.
- `docs/trans-cache.md` and the comments in `core/trans_cache.c`/`.h` describe the lists instead of the
  window scan. The missing wallpaper has no separate change here: the log's VTDec sessions still open
  and close without a `dsta`/`dfrm`, and the guest was heavily starved by this lock; the next boot log
  says whether wallpaper decode completes once the lock no longer stalls the vCPUs.

### Replayed plans compute their return-table slot from the runtime return address

- The 2026-12-28 log (`0.3.5 (101) 79bf5c5225ef`, session 2 with the warm translation cache)
  showed `light branch-cache fills` of 2.1M/s at 211 s (raw-return 2.0M/s) and 12.45M/s at 6 s
  (raw-return 12.29M/s), `light fills into: dead salt 2061K/s` and `user light fills: shared
  region 1995K/s, elsewhere 16K/s`, with translation at 98-99% of time; the last good build
  `4af7f0d`'s log had 499-822K/s fills and 177-461K/s raw-return.
- `put_call` (`core/translate.c`) took the return-table slot from the emitter's `ret` (the
  recording boot's VA) and baked `add x7, x28, #off, lsl #12` and the `str` offsets into the
  words, while `put_return` computes the slot from guest x30 at run time. A plan replayed at a
  slid user VA (user anchors now replay user plans across boots, and the dyld shared cache moves
  every boot) wrote its entry to the recording VA's slot while every return looked in the
  runtime VA's slot, so every call in replayed shared-cache code missed into `hv_ijc_resolve`.
- `put_call` now loads the return address into x6 with `put_lit` (POD_PC, so it slides on
  replay) and computes the slot with the same `ubfx`/`add` sequence as `put_return`, then stores
  H and the tag; x15 is left free for BLR's target. `HV_TRANS_CACHE_VERSION` is 26
  (`henge-trans-26`), so version 25 plans with the old baked offsets are not replayed.
- `tests/test_jit.c` adds a cross-slide return case (`callloop` in `tests/jit_programs.S`): the
  program is copied to a slid VA and run from plans recorded at the original VA, and must make
  0 raw-return fills; with the old `put_call` it made 49 for 50 calls. `test_mmu` (478 checks),
  `test_jit` (12 programs x 2 seeds), `test_mem`, `test_exc` (110 checks), `test_boot27` (45
  checks), `test_trans_cache`, `test_jit_region`, `test_operands` (36 cases), `test_classify`
  (43 cases) and `test_workload` (16 checks) all pass on the build Mac, and
  `make ios-sim-lib IOS_STUBS=1` builds.
- The missing wallpaper is not addressed here: session 2 had no VTDec traffic after init and
  the decoder path is unchanged since `4af7f0d`; the next boot log will say whether it follows
  the translation load.

### Machine settings' Biometrics heading wears this device's Touch ID or Face ID symbol

- The Biometrics heading in machine settings always used `lock.open`; it now uses the
  device's biometry symbol (`touchid` or `faceid`), matching the session overlay's unlock
  button. The biometry lookup moved to `Device` (`ios/Henge/Hardware.swift`) and is shared
  by `ios/Henge/SessionView.swift` and `ios/Henge/MacSettingsView.swift`.

### Phone-width pages settle from their own width up, so descriptions keep their lines

- `PageArrive` enlarged the page's frame by the scale as it settled from 0.9 to 1, which
  kept wide (iPad) pages filling the slot, but in a phone-width slot it laid the content out
  10% wider than the phone and changed that width on every animated frame: descriptions
  re-wrapped line by line through the bring-up. The frame inflation now applies only when the
  slot is wider than the 680-point page column (`ios/Henge/HengeApp.swift`); a narrower slot
  keeps its layout width, starting at 0.9 of the phone's width and growing to it without
  moving a line.

### Biometrics' password note waits for Confirm, which acknowledges with a checkmark

- The Biometrics card's "Saved" note followed the password field's text, so it switched as
  soon as a character was typed, before anything was stored. The card now keeps the stored
  password apart from the draft in the field (`savedPassword` in
  `ios/Henge/MacSettingsView.swift`), and only Confirm — renamed from Save Password, and
  still answered by the keyboard's Done — writes the Keychain and updates the note. A
  checkmark shows beside Confirm for a moment after it saves or clears the password.

### A full anchor registry no longer makes every user translation scan it, and pays no further descent
- The 2026-12-28 log (`0.3.5 (101) f7b355d96e0f`, macOS 15) has exactly 2048 `user mapping
  anchored at` lines, all by 86 s into the session and every one a span under 1 MB (none says
  `dyld shared cache: pinned`): `HV_MAP_ANCHORS` filled up in early boot and nothing after that
  was anchored. Every user block translation then took the miss path of `anchor_find`: a scan of
  all 2048 registry slots with no negative cache, in `lookup()` (`hv_anchor_for_block`), again in
  `record_plan` and `hv_anchor_pinned` per placement, and again in `replay_fill` under the
  translation cache's lock -- and `hv_translate_unit_try`'s up-to-64 candidates repeated that per
  candidate. A page of an unanchored mapping also descended the page tables to its run's base and
  called `publish_anchor`, which scanned all 2048 slots under `anchor_mu` only to find the registry
  full, then `publish_noanchor` round-robined over 32 slots. The result: an idle desktop at
  20-100K blocks/s with translation taking 100-202% of wall time (previous stats) and
  `available-before-jetsam` at 500-763 MiB.
- `core/anchor.c`: the thread-local cache is 256 slots direct-mapped by page (a page unit, a
  pre-decode pass and a replay all ask for one page), holding either the extent or a known
  unanchored page, and `hv_map_anchor_lookup`, `hv_anchor_pinned` and `hv_anchor_for_block` all
  consult it, so the per-block lookups are a slot check instead of a scan. A descent that merges
  into an extent it reached grows it with a CAS on `span` (`grow_anchor`), with no mutex and no
  scan. A full registry is checked before any descent: the page is remembered as unanchored and
  records raw, with no page-table walk and no publish (which previously walked and then scanned
  the registry under the mutex). `HV_NO_ANCHORS` is 256 (`core/machine.h`); `core/anchor.h` and
  `docs/trans-cache.md` say the same.
- Not compiled or run: the build Mac was unreachable all session (`xcode_run_command`: `Limrun
  build failed: Build start failed: HTTP 404`), so `make test_mmu`, `test_jit` and the rest of
  `make test` still need a run there. The existing anchor cases in `tests/test_mmu.c` (descent,
  growth, capped run, kernel rule, 26 mappings) should pass unchanged; no new test was added.
- The log's six VideoToolbox `+dec`/`-dec` cycles with no decode and the missing wallpaper have no
  change in `devices/vtdec*` since before the last good build `4af7f0d`; whether the guest was
  starved under this translation load is for the next boot log to say.

### A restore's USB callbacks stay on their own thread, so a long install no longer loses its restored connection mid-write

- A macOS 27 install that failed at "Writing macOS" (`henge: install step 2 20%`, `30%`, `40%`,
  then `[1] Device 1: ERROR: socketIsClosed sock_receive returned errno 54`, `Could not read data
  (-256). Aborting.`, `install: restore finished: -11`, guest restart afterwards) failed before
  `HV_UNIT` existed, so the page-unit linker was not the cause. The installer runs usbmuxd and
  idevicerestore in one process, and both drive `host/libusb_shim.c`: usbmuxd through the default
  context (`libusb_init(NULL)`, `libusb_handle_events_timeout(NULL, ...)`) and idevicerestore's
  libirecovery through its own context's event thread, which calls `libusb_handle_events_timeout`
  every 100 ms (`third_party/libirecovery/src/libirecovery.c`). The shim had one completion queue
  and one hotplug list for both: libirecovery's thread drained usbmuxd's transfer completions and
  ran `tx_callback`/`rx_callback` (and usbmuxd's hotplug callback) on its own thread while
  usbmuxd's main loop was in `client_process`/`device_client_process` or tearing a connection
  down. usbmuxd is single-threaded, so the race could reset a connection with no error line at
  the installer's log level: the guest's `restored` socket gets the reset (`socketIsClosed ...
  errno 54`) and idevicerestore's receive then fails (`Could not read data (-256)`).
- `host/libusb_shim.c` now keeps a context per transfer and per hotplug registration. A device
  handle records the libusb context it was opened under (`libusb_open` takes the context of the
  `libusb_get_device_list` or hotplug callback that led to it); a transfer's completion is queued
  with that context and is drained and called back only by `libusb_handle_events*` for that same
  context (the thread's context is carried in `tls_ctx`); and a hotplug callback registered on
  another context is queued as an `HpEvent` (holding a device reference) and delivered by that
  context's own event loop, woken through the shim's pipe. The wake pipe is cleared only by the
  context that drained something, under its queue's lock, so a completion queued meanwhile keeps
  its own wake. usbmuxd's completions and hotplug callbacks now run only on usbmuxd's thread and
  libirecovery's only on libirecovery's.
- `third_party/usbmuxd/src/device.c`: `device_client_process` treated `client_write`'s 0 (EAGAIN,
  which `client_write` maps EAGAIN to) as a fatal write error and tore the connection down; EAGAIN
  now leaves the buffer for the next poll, and `client_read`'s EAGAIN is retried instead of
  ending the connection. The two client error lines and "Connection reset by device" are logged
  at WARNING/NOTICE (they were DEBUG/INFO, below the installer's log level) so the next log says
  why a link ended.
- Verified on the build Mac: `make build/libusb_shim.o`, `tools/build_ios_restore.sh mac`
  (`build/mac-restore/libhengerestore.a`) and `tools/build_ios_restore.sh` for iphoneos
  (`build/ios/libhengerestore.a`) compile clean, and the changed `device.c` and `libusb_shim.c`
  objects are rebuilt in both. Not run against a guest here: the next macOS 27 install is the
  test.

### A page unit's direct links stay in their own JIT segment

- A latent hazard in `HV_UNIT` (from `7fca74f`, not the install failure above, which predates it):
  a unit link is a plain `B` with no slot and no stub, so the segment eviction that unchains every
  other cross-segment exit never saw it. The unit's linker (`hv_translate_unit_try` in
  `core/translate.c`) patched a link to any target block within B's reach, whichever JIT segment
  it was in; when the ring took the older segment back and reused its space, a surviving block
  could branch into whatever code replaced its target. The linker now patches a unit link only
  when the target block is in the link's own JIT segment; any other link keeps the cold fallback
  exit the emitted words already carry, which leaves through the dispatcher at the target. A
  cross-segment link left on the fallback is counted in `HvStats.unit_links_skipped`
  (`core/machine.h`); `core/translate.h` and `docs/architecture.md` say the same.
- Verification on the build Mac: `make test_jit` builds clean and `./build/test_jit` passes
  (12 programs x 2 seeds, 0 failures), including the new `test_unit_links_same_segment`
  (`tests/test_jit.c`): 400 unit passes with 12,000 links and 4,242 segment evictions in a 2-segment
  ring, every program matching native before and after the ring turns over. The other host suites
  built and pass on the same tree (`test_mmu` 478 checks, `test_exc` 110, `test_devices` 742,
  `test_boot27` 45, `test_trans_cache`, `test_mem`, `test_workload` 16, `test_jit_region` and the
  rest of `make test`; `hengevm` itself did not link there for want of libslirp).

### User mapping anchors: the 24-slot registry stopped the warm cache answering the desktop
- The 2026-12-28 log (`0.3.5 (101) 1313a886312a`) had `trans cache: no file at ...cache yet` on
  this boot, so it translated everything once, and the `user mapping anchored at` lines stop after
  exactly 24: `HV_MAP_ANCHORS` was 24, and the first second and a half of user land (tiny segments
  around `0x1030...` plus a few at `0x181a...`) filled every slot. Nothing after them -- the dyld
  shared cache (also the pinned tier's user half), every app, every framework -- was ever anchored,
  so a warm file's user plans stayed keyed by the last boot's raw VAs and answered almost none of
  the desktop, while every newly translated block in such a mapping re-walked the page tables
  down to its run's base because the full registry never remembered the result.
- `HV_MAP_ANCHORS` is now 2048 and `HV_NO_ANCHORS` 32 (`core/machine.h`); the descent's cap is
  1M steps (16 GiB of 16 KB pages) and its span limit 16 GiB, so a multi-GB shared-cache mapping
  can be anchored. `core/anchor.c`: a thread-local 8-entry extent cache answers the hot path
  (blocks are translated a page's worth at a time); a registry scan fills it; the descent looks up
  the nearest registered extent once and checks steps against it, instead of scanning the registry
  at every page; and a full registry publishes the run as unanchored, so blocks there record raw
  and never re-walk it. The registry is still append-only (base written once before the count is
  published; only span grows), so readers stay lock-free.
- `tests/test_mmu.c` now anchors 26 one-page mappings past the old limit (478 checks, 0 failures);
  `test_jit` (12 programs x 2 seeds, page units), `test_trans_cache` and `test_boot27` (45 checks)
  pass with it. Not booted in a guest: the next warm boot's `user mapping anchored at` lines and
  replay share are the measurement.

### Return tables: a page or range TLBI drops only the address space it names, once
- The `cc5ceaf69212` log of a macOS 27 desktop was slow to draw frames with
  `light branch-cache fills` at 10-20M/s, almost all `raw-return`: the return table missed on
  nearly every return. The per-ASID return salt added with `56f5e96` bumped the one user
  generation on every user page/range TLBI, and a range was walked page by page, so a small
  unmap of a few hundred pages bumped the generation on this CPU and again on each other CPU
  hundreds of times; every bump invalidated every process's returns, not just the flushed
  space's. Each miss runs the full `hv_ijc_resolve` C path, so the returns alone ate the CPUs
  and starved WindowServer and translation.
- User return generations are now per process id (`HvCpu.ret_gen[65536]`): `put_call`/`put_return`
  still read one `ret_salt[0]`, composed as `(cid << 48) | (ret_gen[cid] << 32)` on a switch,
  but a TLBI bumps only the generation of the ASID it names (`ret_user_drop_local`/
  `ret_user_drop_remote`); other processes' entries stay valid, and a dead ASID with no live
  id costs nothing. Page and range paths (`hv_tlb_flush_va_range`, `hv_tlb_flush_kernel_range`,
  `hv_tlbi_drop_remote_va`/`_range`, `hv_ijc_drop_range`) do one user bump and at most one
  kernel bump per TLBI instruction instead of one per page, and remote drops bump the target
  once per range. `hv_ijc_reset(cpu, 0)` relies on the fresh ids it hands out rather than
  bumping the salt; `fresh_cid`'s wrap clears the user return half; `hv_ret_clear` clears
  `ret_gen` too. All-ASID drops bump every live id (posted to the target if it has run more
  than 8192 cids). `tests/test_mmu.c` covers non-current page/range flushes leaving the current
  salt alone, a 64-page range bumping exactly once, all-ASID flushes and ASID drops (451
  checks, 0 failures); `test_boot27` (45), `test_jit`, `test_trans_cache`, `test_mem`,
  `test_exc` (110), `test_devices` (742), `test_workload` (16) and `make ios-sim-lib
  IOS_STUBS=1` are clean. Not booted in a guest.

### The tab pill's highlight stays a tinted fill when Liquid Glass is on

- With Settings › Appearance's Liquid Glass enabled, the tab bar's background and the chosen
  pill's highlight both drew `glassEffect`, so the highlight looked like a second glass slab
  instead of a highlight. The highlight is always the accent's soft capsule now, and only the
  bar behind it takes Liquid Glass (`ios/Henge/HengeApp.swift`).

### A Mac screen shaped like this device turns with the host, on this device only

- A Mac whose Screen Shape is This device (`VirtualMac.followsDeviceShape` in
  `ios/Henge/Machines.swift`) now swaps its guest display's width and height with the host's
  rotation, so a portrait host gets a portrait macOS desktop instead of a letterboxed
  landscape one; a fixed 16:9 shape and a Mac shown on an external display keep their own
  orientation (`ios/Henge/SessionView.swift`: `hostLandscape`, `displaySwapped`,
  `displayAspect`, `displayPixels`; the host's rotations are not sent while `display.isExternal`).
- The engine side is a live display swap (`henge_vm_set_display_swap` in
  `ios/Henge/Native/henge-vm.c`/`.h`, `hv_vm_set_display_swap` in `host/vm.c`, and
  `hv_pvg_lite_apply_swap` in `devices/pvg_lite.c`/`.h`). A single mode-change event
  only rebuilt the guest's display attributes and never made WindowServer switch the
  mode; the swap now follows the host framework's unplug path: the page's mode count is
  cleared and the unplug event (+0x100 bit 8) raised (the guest's
  `destroyDisplayAttributes`), then about 100 ms later (`swap_advance`, run from the
  refresh thread and CPU 0's tick) the turned physical size and mode ladder are written,
  the sequence number (+0x200) advanced for the guest's ack, the configuration epoch
  (+0x58) bumped, the ack marked pending (+0xfa9, +0xfc0) and the mode-change event
  (+0x100 bit 4) raised with the GPU interrupt pended. The refresh event (+0x100 bit 8
  that Henge's vblank raises at the mode rate) is held off for a second afterwards
  (`vblank_hold_until`) so the guest's rebuilt attributes stay up long enough for
  WindowServer to read them; the guest's ack is logged (`hengevm: display: guest ack N`).
  The first page write uses the orientation in force at start, and a restored snapshot's
  page is re-synced on resume.
- The session's layout, pointer normalisation, typing loupe, preview captures and external
  presentation follow `displayAspect` / `displayPixels` rather than the boot-time
  `mac.aspect`; a portrait-shaped display fills the upright window like the landscape one
  (the floating controls at the top, the typing loupe active), the Touch Bar shelf shows in
  landscape only (`ios/Henge/SessionView.swift`), and `MacPreview.save`/`saveNow` take the
  live aspect.
  `tests/test_pvg_mapper.c` checks the unplug (cleared mode count, event 8), the delayed
  turned mode list, physical size, configuration epoch, sequence number, mode-change
  event, asking again for the same orientation and turning back. Not verified in a
  guest yet: a rotation should log the unplug, then `hengevm: display: mode WxH (W x H mm)`
  and `hengevm: display: guest ack N`, and macOS's AppleParavirtDisplay should switch its
  mode to the new first entry.

### The code-page store island checks the TLB entry is for the accessed page
- The 2026-12-28 macOS 15 log crashed in translated code (`signal 10`, `str w11, [x9, x15]`, host
  `far 0x11c8cbedb0`) because the new code-page store island accepted any TLB entry whose
  `write_tag` was `HV_TLB_WRITE_CODE` without checking that the entry mapped the accessed page.
  A conflict slot holding another page's code-page entry (in the log, slot 25472 held page
  `fffffdf098e00000` while the store addressed `fffffe0018e00000`) passed the sentinel test, loaded
  the other page's addend (`0x211afebc000`) and stored through it. The island now compares the
  entry's `read_tag` with the access's page and exact end before the store, falling through to the
  ordinary refill stub on a mismatch (`core/translate.c`). `tests/boot27_programs.S` /
  `tests/test_boot27.c` add `boot27_island_alias`: a translated leaf page and a store to a second
  VA in the same TLB slot; the result lands in the right page and the leaf page is untouched.
  Verified: `test_boot27` 45 checks, `test_mmu` 445, `test_jit` 12 programs x 2 seeds plus page
  units, `test_trans_cache`, `test_mem`, `test_exc` 110, `test_devices` 742, `test_workload` 16, and
  `make ios-sim-lib IOS_STUBS=1 -j4` pass. Not booted in a guest yet.

### A pinned code tier for the kernel and the shared cache, and page-unit translation with direct in-page links
- **Pinned tier** (`HV_PIN_MB`, `host/jit_region.c`, `core/translate.c`, `core/dispatch.c`): the JIT region is split
  into the ring (the front, `hv_jit_ring_words`) and a never-evicted tail (`hv_jit_pin_words`, reserved by
  `hv_jit_reserve_pin`). The kernel's high-VA EL1 text and the dyld shared cache's read-only mapping (an anchored
  run whose first page carries `dyld_v1`, `core/anchor.c` `hv_anchor_pinned`) are placed there by
  `hv_translate_block_pins` and get their own per-thread chunk and trampoline; a pinned block is never taken back by
  the ring's segment eviction (its segment is `HV_JIT_PIN_SEG` = 64, the arrays are sized `HV_JIT_SEG_SLOTS`), and a
  pinned block's exit refuses a direct chain into ring code (`chain()` keeps the slot but does not patch the B;
  `hv_translate_place` skips early chaining) because the ring segment taken back would leave that B over rewritten
  code. `hv_jit_reset` (a full flush) clears both tiers; `hv_jit_extent` reports whichever is longer. The app's
  Engine settings gain a Pinned code tier choice (Off / 128 / 256 / 512 MB, default 256 MB); the core default is
  no tier unless `HV_PIN_MB` asks, so tests see the whole ring.
- **Page units** (`HV_UNIT`, `core/translate.c` `hv_translate_unit_try`, `core/dispatch.c` lookup): when a page
  first becomes code, the page's other plausible block starts (page start, every in-page branch target, the word
  after every call and indirect branch, plus the block that brought the CPU there) are translated in one pass --
  replayed from the plan cache when one is there, emitted otherwise -- placed and published one by one
  (`HV_MAKER_UNIT`). A same-page exit whose target is one of the unit's starts is emitted as a direct unit link:
  `put_branch_exit` writes the slot marker `HV_TC_SITE_UNIT` in the site record and a plain `B` at the site word
  with a cold `put_exit_to(target)` fallback (so the emitted words are correct before the link is made, and a plan
  replayed outside a unit runs through the fallback). After the pass the unit's linker patches every link to its
  target block in the same tier with one instruction-cache pass; a link whose target was not placed or is out of
  B's range keeps the fallback. The pass runs once per page generation, flags and JIT generation (`HvRam.unit`, 8
  bytes a guest page while the knob is on); it is skipped for `m->trace` and `log >= 2`. A unit plan's site
  carries `HV_TC_SITE_UNIT` in the file (translation-cache format version 25, `henge-trans-25`, spill version
  unchanged), and `hv_translate_replay` skips those sites' slot allocation; `use_plan` validates their word is a B
  without the stub/cond checks. `HV_UNIT` defaults on in the app's Engine settings (a Translation switch) and off
  in the core build unless set.
- Verification: `make build/test_jit` on the build Mac, and `./build/test_jit` passes (new `test_pinned_tier`: a
  kernel EL1 high-VA block placed in the pinned tier, the ring/pin split and reset; new `test_unit_page`: copied
  page-aligned programs run with `HV_UNIT` on, page units built with links patched, cache recording and a replay
  round after a flush, results matching native). The other engine suites (`test_mmu` 445 checks, `test_exc` 110,
  `test_workload` 16, `test_boot27` 39, `test_trans_cache`, `test_jit_region`, `test_classify`, `test_operands`)
  pass. Not booted in a guest yet; the next log's `unit passes`/`pinned` counters and the warm boot's translation
  counts are the measurement.
- Not yet done: the ring's segment eviction still leaves the pinned tier's `seg_slots[64]` entries until a full
  flush (they are never drained, which is fine while the tier is finite), and a pinned block's exits into ring
  code go through the stub while their slot stays tagged until the ring segment is taken back.

### Code-page store writes answer in the block (the code-page store island)
- The 2026-12-27 log's warm boots (`/scratchpad/henge.log`, the 512 MB ring build) put the biggest
  slow-memory cause at **code-page writes**: `slow mem causes: code-page write 122K/s` against
  `tlb miss 37K/s`, `page end 15K/s`, `mmio 2K/s` — each a plain store into a page carrying
  translated code whose write HV_SMC_FINE keeps (`writes to code pages/s: kept 15-148K/s`, the drop
  at 0.1-1%). The `kept_code_store` fast path (`5b4f413`) stopped the walk and the generic write,
  but every such store still left the block: a tag miss to the OOL stub, the refill fast-fail, the
  full helper entry (12 registers saved and restored twice) and `hv_mem_emulate`'s decode — around
  a hundred and fifty instructions per store on a page a JIT writes constantly.
- **The island** (`HV_SMC_ISLAND`, `emit_smc_island` in `core/translate.c`): the SMC check
  `hv_code_written` makes before and after a kept write now runs inline. hv_tlb_refill's sentinel
  fast-fail already contains the whole protocol in C; the island lifts it into the cold part of the
  block as the OOL target of a plain store's failed write-tag check: the entry's tag is compared
  with `HV_TLB_WRITE_CODE`, the page's word pair is read with `LDAR` (acquire, as hv_code_written's
  SEQ_CST loads), the write's 256-byte part is tested folded — `(mask >> g0) & (1 | 2*(the write
  ends in the next part))` — no translation may be under way (`xlat`), then the store runs in the
  block and the pair is read again: bits appeared, or a translation started under the store, and
  the block falls through to the refill stub, which drops the page as the helper did. The host
  NZCV register is the guest's, so the island saves it to the HvCpu's nzcv slot on entry and
  restores it on every way out (kept, or the stub's fallback). It needs no new TLB field: the SMC
  word pair `{mask, xlating}` is one `HvPageSmc` per page (`HvRam.smc`, replacing `code_mask` and
  `xlating`), and each TLB slot names its page's pair in `pc_state->tlb_smc` (set beside the
  sentinel by `tlb_fill`, `protect_write_tag` and the stash restore, the tag stored with release
  after the pair, so a block that accepts the tag cannot read a stale pair). The island covers
  direct single and pair stores whose base the hot check still holds (offset and stolen-base
  stores keep the helper path; tentative coverage, the log will say what share it is).
- The island's kept stores count in the stats line's "kept" through `HvCpu.smc_kept_block`
  (summed into `smc_kept` by `hv_stats_total`, kept across `hv_cpu_reset` so a reset never bends a
  delta).
- Verification: `tests/test_boot27.c` gains `boot27_island_writes` (a loop of direct stores into a
  code page through the changed keeper): 50,000 stores went from 50,000 MEM helpers and
  1.55 ms to **0 helpers, 0.3 ms**, with the page kept; a write whose part is noted as code still
  falls back to the helper and drops the page. The full engine suite passes (including
  `test_exc`'s `smc_far`, kept writes counted through `hv_stats_total` with the island's share),
  and `make ios-sim-lib IOS_STUBS=1` is clean. Not booted in a guest.

### The Face ID password types more deliberately, after the login screen settles, and cannot leave a key held

- `Keys.typePrecisely` (`ios/Henge/Input.swift`) holds each key a little longer (45 ms, with
  25 ms around Shift) and leaves a longer gap before the next (80 ms), so a loaded guest
  sees every press and release as its own report, and a key or Shift still down when the
  typing stops early (cancelled or the engine never took it) is released rather than left
  down in the Mac's keyboard state.
- At the login screen, `typePasswordAfterSheet` waits for the Mac's picture to stop filling
  in (`settleLoginPicture` in `ios/Henge/SessionView.swift`, three alike 100 ms lit-share
  samples, bounded at 2.5 s) before the settle and the typing, so keys are not sent into a
  login window still appearing after an Instant Resume pause; the settle for other prompts
  and immediately after the Face ID sheet is 650 ms. Not reproduced in a guest: the next
  login says whether the rare dropped character is gone.

### The machine settings' Unlock card is Biometrics, with a Save button for the password
- The card's heading was "Unlock"; it is "Biometrics" now (the toggle and its behaviour are
  unchanged). The password field keeps its Done-to-save, but a "Save Password" button now
  stands under the dots, storing what is typed in the device's Keychain (`GuestPassword.save`)
  without resting on the keyboard's Done alone, and the empty-field note tells the reader to
  tap it (MacSettingsView.swift).

### The iPhone tab pill: equal item widths, and its edge behind it at the window's bottom
- Each iPhone pill label took `.frame(maxWidth: .infinity)`, so the three stretched into equal
  thirds and the bar ran nearly the window's width. Content-hugging was tried and was wrong the
  other way: a short label's pill read as a circle beside its wider neighbours. Equalising to
  the widest label's measured width was too subtle to read as a change (the widest label is
  only about 45 points inside), so the pills now take a fixed 64-point width — the native
  item's — and the bar hugs its three equal items (HengeApp.swift).
- The `bottomEdge` dissolve went through three placements that all failed on the device: a root
  overlay that drew the wash over the pill, a lift onto the pill's measured top that put it
  above the pill, and a background inside the pill's own inset, whose region clipped the wash
  to the pill's band so it never read behind the pill's material at all. It is root chrome
  beside the pill now, as the iPad's edge is at the top: drawn over the pages, under the pill
  (the pill is a stack sibling at a higher `zIndex`, not an inset), bottom-anchored at the
  window's bottom edge — the stack is full-bleed, as the pages' own colour is — so the wash
  covers the pill's whole band and runs 18 points above it (HengeApp.swift).
- The pill sat a home indicator's height above the screen's bottom edge, higher than the native
  bar's glass. It is bottom-anchored in the stack now, its bottom fourteen points up — above
  the home indicator, whose line draws over its glass as it does over the native bar's. The
  pages keep the pill's old 68-point clearance as a safe-area inset of their own, so the
  scroll's end stays above the pill without a cut line (HengeApp.swift).

### The page settle draws out of its rectangle on a phone, centred, and wraps once
- The settle (`PageArrive`) enlarged a page's frame by its scale only on a slot wider than the
  680-point column — iPad — and kept a phone's frame at its own width, which left the incoming
  page hugging the slot's top-left at 0.9, off centre, with bare edges at the right and bottom
  instead of drawing out of the rectangle as the iPad's does. The enlargement is back for every
  slot: the scaled page fills its slot edge to edge at every moment of the settle, on a phone
  as on an iPad.
- What made a phone's descriptions re-wrap under that enlargement was the column, not the
  frame: with no cap narrower than the inflated frame, a phone's text laid out at the frame's
  width (a tenth wider than the screen) and changed its wrap on every frame of the settle.
  `deskColumn` now caps at the narrower of its 680 points and the page's own slot, carried in
  a new `deskPageWidth` environment that the page containers set (`page` in HengeApp, the
  session's Details): a phone's descriptions lay out once, at the phone's width, and the
  column renders centred through the whole settle, as an iPad's has always done (Theme.swift,
  HengeApp.swift, SessionView.swift).

### User mappings' translation anchors, and a page pre-decode pass (the desktop's translation churn)
- The 2026-12-27 log's desktop numbers (`/scratchpad/henge.log`: 25-95K blocks/s translated, translate
  ticks at 70-290% of wall time, the 512 MB ring turning over 5.5-7.4M blocks a session, the arena at
  3.99M of 4.19M entries) are user-space work, and the persistent cache answered almost none of it
  across boots: the desktop hit rate with a warm 1.34 GB file was the same as a cold boot's
  (44-62% late versus 61-65% intra-boot), because a user plan is keyed by its raw VA, and a user VA
  is good for one boot -- the dyld shared cache slides per boot, an app binary per process. Two
  changes attack that, both off-switchable (`HV_ANCHORS=0`, `HV_PRECACHE=0`; both on by default, and
  neither changes what the emitter writes, so neither is in the cache file's fingerprint):
  - **Mapping anchors** (`core/anchor.c`, new): a user block's plan is recorded under the base of
    the contiguous mapped, readable run its page sits in, found by walking the guest's page tables
    down from the block's page until the run ends (a hole -- an image's PAGEZERO -- or an unreadable
    page) or the dyld shared cache header's magic (`dyld_v1`) shows. The same build lays the same
    mappings out the same way every boot, so `va - base` is the same value for the same block every
    boot and in every process that maps the same binary, whatever each slid: the shared cache's
    plans and an app's binary plans replay at the next boot's (and next process's) addresses, moved
    by the difference of the two bases, exactly as the kernel image's plans already replay under its
    text anchor. Discovery runs on the translating CPU's own thread, once per run per boot (the
    registry answers after; one line per mapping says where it put the base); a descent that hits
    its step cap (65536, `HV_ANCHOR_WALK_STEPS` for the tests) publishes the range it walked as one
    that has no anchor, so nothing is walked twice and the hitch is paid once. The replay path
    probes the anchored space with the mapping's own base and slides the plan by the difference;
    the bytes' hash at replay is what keeps one mapping's plan off another mapping's code, as for
    the kernel's (`tests/test_mmu.c` adds the descent, registry, capped-run and kernel-rule cases).
  - **Page pre-decode** (`hv_translate_precache_page`, called from the dispatcher after a user
    page's first block is placed): the page's other plausible block starts -- its own start, every
    in-page branch target, and the word after every call and indirect branch -- are decoded and
    recorded as plans *without placing them*, so a return, an indirect branch or another process's
    call into the same code is answered from the cache instead of decoded again. Each key is marked
    seen once first (`hv_trans_cache_hot`), so the recording gate still rules: a warm arena takes
    the plan past its threshold only when the block really executes, and the arena is not filled
    with predictions for code nobody runs. The plans' exits' slots go straight back -- nothing was
    placed, so no JIT region, no chains; a write landing while a plan is being recorded drops the
    page's blocks and the plan's own hash refuses it, the same guards a real translation runs under.
- Verification: `make test` and `make ios-sim-lib IOS_STUBS=1` pass (run below); the pre-decode and
  anchor behaviour in a running guest is for the next boot log to say (`user mapping anchored at`
  lines, and the cache's replay percentages on a warm boot's desktop).

### The `4af7f0d` log: entry sizing aligned with compact plans, bounded turn-overs, and return salts that survive process switches
- The 2026-12-27 log (build `0.3.5 (101) 4af7f0d72914`: two macOS 27 runs, one macOS 15 run) showed the
  warm macOS 27 cache loading 3,984,714 plans (1342.3 MB, mean **353.3 B**) into a 4,194,304-entry table:
  entries were at 95% while bytes were at 87.4%, so the 90% warm gate was closed from the first second
  and spilled/dropped 2.06M plans (`gate spilled 1,445,611, dropped 2,056,917`). `core/machine.c` now
  sizes the entry table at **352 B a plan** (1.5 GB arena -> 4,575,604 entries, ~219 MB), putting both
  gates at ~87% for the same file so the gate stays open through the first boot second (where the
  kernel entry and first user milestones are). If a boot's plans average larger than 352 B the arena
  fills first instead; `make_room_locked` now frees a **quarter of the arena** rather than half, matching
  the entry-table quarter-drop, so a byte-full turn-over cannot double the 391-396 ms `free` phase the
  log measured for a 1,048,577-plan quarter-drop (`core/trans_cache.c`, `docs/trans-cache.md`).
- The log's `light branch-cache fills` (499-822K/s, raw-return 177-461K/s) were mostly **return-table
  misses caused by salt resets**: `hv_ijc_switch` called `ret_new(cpu, 0)` on every process switch
  (95-170K/s in the macOS 15 run), wiping every process's return predictions, and user page/range TLBIs
  wiped them again (`core/mmu.c`). The user return salt is now
  `(process id << 48) | (generation << 32)`: the id is the current ASID's `ijc_salt[0]` cid, so switching
  back to a process restores its salt (and its cached returns), and only a user page/range flush or
  `hv_ijc_reset` bumps the generation (invalidating all user returns on that CPU, including the
  non-current process's); the kernel salt keeps its previous counter. `ret_new_remote` bumps the
  generation word atomically and `ret_user_switch` uses a CAS to preserve a concurrent remote bump;
  `hv_ret_clear` now seeds the user salt with the current process id. `tests/test_mmu.c` adds a
  switch/salt/generation/ASID-drop case (436 checks, 0 failures); `tests/test_jit.c`'s eviction-clear
  check follows the new cleared user salt. The log's other findings (TTBR1 base+ASID burst still clears
  the kernel half 17.7K times/s in the first second though user caches survive; warm early replay is low
  because the first cold file was saved after it had already dropped its earliest plans; the 509 ms late
  turn-over `free` phase; a one-off XNU debugger trap in run 1; `translated` still 40-60% of time) are
  recorded in `/scratchpad/macos-27-performance-plan.md` §14.
- Verification: `build/test_mmu` (436 checks), `test_boot27` (34), `test_exc` (110), `test_devices`
  (742), `test_workload` (16), `test_trans_cache`, `test_jit`, `test_mem` all pass and `make
  ios-sim-lib IOS_STUBS=1 -j4` is clean. Not booted in a guest.

### The cross-page branch thunk looks its target up in the indirect-branch cache's right set again
- The log of build `f552490` has the guest slow in spots; the branch cache is one reason.
  `f552490` made the indirect-branch cache eight ways in 32768 sets (128-byte sets, 15-bit set
  index, `hv_ijc_set`/`HV_IJC_SET_SHIFT`), and translated blocks' own lookup was updated, but
  `_hv_xjump_thunk` (`host/enter.S`) still computed the old two-way set: a 17-bit index
  (`#(IJC_BITS - 1)`) shifted by 5 (32-byte sets). Every lookup it made read the wrong slot of the
  table, missed (a tag only ever sits in its own set), and fell into `hv_ijc_resolve`'s C path — the
  full save/restore, hash and fill — or the dispatcher, for every direct branch to another page
  that was not chained and every chained exit whose page check missed. It now uses `IJC_SET_BITS`
  (15) and `IJC_SET_SHIFT` (7), the same set `hv_ijc_set` picks.
- Not a correctness bug: a miss resolves to the same block, so the guest behaved the same, only
  slower. Built clean and `build/test_mmu` (426 checks), `build/test_boot27` (34 checks) and
  `build/test_jit` (12 programs x 2 seeds, 0 failures) pass on the build Mac. Not booted in a guest:
  the next log's `light branch-cache fills ... (lookup ...)` should be far lower and the blocks/s
  steadier.

### Indirect-branch cache: eight ways a set (`core/cpu.h`, `core/mmu.h`, `core/mmu.c`, `core/translate.c`, `core/dispatch.c`, `host/enter.S`)
- The per-flags indirect-branch cache was two ways in 131072 sets (256K entries, 4 MB a
  table): a third target hashing to a set evicted a live one, and the boot27 benchmark's
  eight targets hashing to one set missed every branch (50001 `hv_ijc_resolve` fills in
  50000 branches). It is now eight ways in 32768 sets, the same 256K entries and 4 MB per
  table. Translated code still checks way 0 with one tag load; a miss enters the shared
  thunk, which now scans ways 1..7 before resolving; a fill moves a cached tag back to way 0
  or shifts the older ways down and drops way 7. `ijc_clear_page` clears all eight ways, the
  dispatcher lookup and the stats victim read use the same set helpers (`hv_ijc_set`,
  `hv_ijc_set_ptr`, `hv_ijc_lookup`), and `host/vm.c`'s panic dump walks sets and ways. (The
  old dead-salt demotion test only recognized low, non-kernel VAs, so kernel high-VA tables
  effectively had one way; the eight-way replacement makes that moot.) `tests/test_mmu.c` adds
  a unit case for eight colliding targets, refresh, ninth-target eviction and a kernel
  high-VA fill; `tests/test_boot27.c` checks the benchmark's fill count drops from 50001 to
  under 64. `build/test_boot27`: IBC 8 targets x 50000 branches 2.13 ms / 50001 fills ->
  0.31-0.38 ms / 9 fills.

### Compact plan records and the warm gate's second sighting (`core/trans_cache.h`, `core/trans_cache.c`, `core/machine.c`)
- Plan blobs are smaller: the header is 16 bytes (16-bit counts and flags) instead of 28,
  `HvTransCacheRel` is 6 bytes (16-bit word offsets and targets, which fit the emitter's
  16384-word limit) instead of 12, and `HvTransCacheSite` is 24 bytes (fields reordered and
  narrowed, slot still written as zero so replay hands out its own) instead of 32. The
  on-disk struct layouts are asserted; `plan_bytes`/`plan_write`/`parse_plan` use them.
  `HV_TRANS_CACHE_VERSION` is 24 and the format `henge-trans-24` (also required by the IBC
  lookup's emitted set shift and width); `docs/trans-cache.md` updated. The entry table is
  sized at 384 B a plan instead of 448 (`core/machine.c`), keeping its count aligned with
  the smaller byte gate: a 1536 MB arena gets 4,194,304 entries instead of 3,595,117.
- The warm recording gate now remembers every first sighting: `hv_trans_cache_admit` calls
  `hv_trans_cache_hot` before checking the threshold (it used to mark only past the
  threshold), so a plan admitted while the arena was below the gate and asked for again
  after it closes is admitted on its second sighting instead of waiting for a third. The hot
  filter is lock-free once allocated (atomic OR in `hv_trans_cache_hot`, atomic clear in
  `hot_clear` on reset/turn-over), so marking adds no cache-lock traffic to the translation
  path. `tests/test_trans_cache.c` covers a first-seen block admitted below the gate then
  admitted past it as a return, and a first-seen block dropped with no spill.
- `build/test_boot27` additions: warm slide replay of 4099 recorded blocks at a 1 MB slide
  with moved PAs (4099/4099 replays through content hits, 0 key, 0 anchor0, result correct);
  cache pressure 20000 plans into a 4096-entry/1 MB cache (2.4-2.8 ms, 16 turn-overs, 16400
  evicted, 3600 held); warm gate from 70% live admits 937 first-seen plans before the 90%
  gate closes. A warm replay's 4099 tiny blocks now total 295120 B (mean 72 B a plan).

### MMU-on/process-switch benchmark and walk-cache/TLB path tuning (`tests/test_boot27.c`, `core/mmu.c`)
- `tests/test_boot27.c` now builds two 16 KB-granule page tables with distinct ASIDs mapping
  the program and stack identity and one data VA to two buffers, and times four more
  macOS-27-shaped paths: `mmu mix` (EL1, MMU on, cold TLB: 4 x 1 MB in 0.40-0.45 ms, 64 TLB
  refills, 65 walk misses), `mmu loop` (same-space live-TLB execution baseline: 49.5-50.5 us
  per 1 MB pass), `mmu switch` (process switch between the two spaces with the stash keeping
  TLB entries: 51 us/pass, 0 refills, 64 stash saves/hits), and `mmu switch+TLBI` (switch
  plus dropping the user TLB and stashes while keeping the walk cache: 52-56 us/pass, 4096
  refills, 4160 walk hits) -- about 33 ns of refill work per 16 KB page above the execution
  baseline, and 0.5-1.5 us/pass for the switch itself.
- `core/mmu.c`: a walk-cache lookup computes its effective VA, address space, generation,
  register state, tag and set once (`WcKey`, `wc_key`, `wc_find_key`) instead of recomputing
  them in four places; `walk_fill` checks the walk cache before the device TLB and performs
  the walk, insert and TLB fill in one window; `ram_of` and `ram_of_host` keep the last RAM
  region on the thread (page-table descriptor reads and slow-memory lookups); and
  `hv_tlb_refill` reuses its TLB entry pointer across the fill. The walk cache's answers,
  descriptor re-read, device TLB, and TLBI/walk_seq protocol are unchanged (test_mmu 426
  checks, test_mem, test_jit pass). No emitted instruction words changed in this part;
  `build/density` is unchanged at 6.93 words per guest instruction (hot 3.95, cold 1.70,
  pool 1.28).
- Verification this pass (build Mac): `test_boot27` 34 checks, `test_mmu` 426, `test_exc`
  110, `test_devices` 742, `test_workload` 16, `test_trans_cache`, `test_jit`, `test_mem`,
  `test_classify` (43 cases), `test_operands` (36 cases), `test_jit_region`, `test_dt_fixup`,
  `test_shutdown`, `test_pvg_surface` (32), `test_usb_touchscreen`, `test_net_wait`,
  `test_share` (63), `test_serial`, `test_platform`, `test_legacy_vmm` (183),
  `test_aux_nvram`, `test_vtdec`, `test_proc_scan` all pass, and `make ios-sim-lib
  IOS_STUBS=1 -j4` is clean. Not booted in a guest yet.

### A macOS 27 boot-profile benchmark: `build/test_boot27`
- There were already `build/density` (emitted words per guest instruction on dyld/ls/zsh), `build/test_bench`
  (native vs JIT time for calls, memory, dispatch and loop code) and `build/test_workload` (the install-profile
  hot sites: DC ZVA on code pages, TTBR0/TVAL/TLBI/AT helpers, with timings), but nothing that timed the
  translation-cache lookup/replay, return-table and indirect-branch misses, kept code-page stores and grouped
  memory path together as the macOS 27 boot log presented them. `tests/test_boot27.c` +
  `tests/boot27_programs.S` add that benchmark (also in `make test`): it fills a trans cache with 128 plans
  per 16 KB page and times key hit/miss and content hit/miss (the content miss was the page-chain walk behind
  the 20–67% translate time); records 4099 plans, flushes the code cache and times the warm replay; runs a
  call pair 32 KB apart (one return slot with an 8192-entry table) and asserts the layout collides while the
  32768-entry table misses zero times; runs 8 targets whose VAs hash to one IBC set (one lookup fill per
  branch); stores 50K times into a translated code page (50K MEM helpers, 50K `smc_kept`); and copies 4 x 1 MB
  through grouped pair/single accesses checking the buffer. It prints ns/op, ms and the relevant counters, so
  each future fix can be compared against the same workload in one command: `./build/test_boot27`.
- Baseline when the benchmark was added on the build Mac: content hit 7.1 ns/op, content miss 5.2 ns/op, key hit 8.5 ns/op;
  warm replay 4.4 ms cold / 2.4 ms warm (4099 replays); return pair 0.71 ms with 0 raw-return fills; IBC
  thrash 2.1 ms / 50001 fills; kept writes 1.6 ms; memory mix 0.38 ms / 64 TLB refills. 17 checks, 0 failures.
  (The next sections record the benchmarks added since and the current 34-check baseline.)

### The translation cache's content lookup is keyed by the block, not its page; return tables are 4x larger; chunk loaders shrink emitted code
- **Why warm macOS 27 boots translated slowly (the `a314926d` log's 20-67% `of time` after ~47 s):**
  `hv_trans_cache_find_content` was keyed by the guest 16 KB page: one probe found the page's slot
  and then walked its chain of plans (up to 128 entries of the 165 MB entries array, each a random
  line, under the cache's lock). A block that was not cached (or missed on its PA, as slid kernel
  text does every boot) paid that walk, and the other CPU's replay waited on the same lock, so the
  two CPUs' `translate_ticks` summed to tens of a second per second while the emitting itself is
  <1 us a block. The content table in `core/trans_cache.c` is now keyed by the exact block key --
  the invariant VA (`va - anchor` or the raw VA), which space it is in and its flags -- with a
  chain per key (normally one plan), so a miss is one probe and one compare. A new test in
  `tests/test_trans_cache.c` has two blocks on one 16 KB page and a third VA that must miss.
- **Return table 4x larger and moved ahead of the TLB (`core/cpu.h`, `core/translate.c`).** The log
  showed ~979K/s light branch-cache fills, and `misses at RET` cannot show them: every return table
  miss goes through the raw-VA path to `hv_ijc_resolve`. Each flags value's table had 8192 entries
  (a call site's return address indexed by its instruction index mod 8192, so kernel call sites
  32 KB apart collided constantly). `HV_RET_BITS` is now 15 (32768 entries a table, 8 MB for all
  sixteen) and the table sits at `HV_CPU_RET_TAB` 0x1000 with the TLB after it at `HV_CPU_TLB`
  0x801000, keeping both inside translated code's 16 MB `ADD #imm, LSL #12` reach (slot-major TLB
  addressing uses two adds for its last pages). The stats line splits light fills into
  `raw-return` and `lookup` so the next log says which path misses. `hv_ijc_fill` no longer pushes a
  dead-salt way-0 entry over a live same-salt way 1 (it only demotes way 0 when way 0 is still under
  the current salt). Translation cache format is `henge-trans-23`; the `HvCpu` layout change also
  moves the snapshot fingerprint.
- **Walk cache doubled and given a tree pseudo-LRU (`core/cpu.h`, `core/mmu.c`).** `HV_WC_BITS` is
  now 14 (16384 sets x 4 ways = 65536 entries, 4 MB per CPU) and an 8 KB per-CPU `wc_lru` byte per
  set chooses the replacement way (preferring empty/spent ways first) instead of the global clock's
  arbitrary way. `tests/test_mmu.c` still passes all 421 checks.
- **Shared chunk loaders cut emitted words by ~5% (`core/translate.c`, `core/trans_cache.h`).** Every
  1 MB JIT chunk now starts with its chain-stub trampoline plus shared `LDR [x28, thunk]; BR`
  loaders for the TLB-miss stub, helper calls, indirect-branch miss/exit, xjump, raw return and
  dispatcher exit, reached with one `B` (or `BL` where x30 must be the return address) patched at
  placement through two new relocation kinds (`from_cold` 3/4 in `HvTransCacheRel`). On
  `build/density /usr/lib/dyld /bin/ls /bin/zsh` with `HV_SUPERBLOCKS=1 HV_GROUPS=1`, host words per
  guest instruction fell 7.27 -> 6.93 (hot 4.03 -> 3.95, cold 1.95 -> 1.70, TLB-miss slow paths
  0.60 -> 0.42); without groups 8.34 -> 7.94.
- **Kept code-page writes take a direct helper path (`core/memop.c`).** A plain single/pair store to
  a code page whose blocks the write keeps (`HV_SMC_FINE`; the inline check took the sentinel slow
  path) now resolves the page from the sentinel's read tag and performs the store in place with the
  same before/after `hv_code_written` checks, instead of the generic TLB lookup, chunk loop and
  `hv_phys_write`. `tests/test_mmu.c` checks a kept 32-bit store leaves the page and its code,
  writes the word and bumps `slow_why[1]`, and that a store on the block's instruction bits drops
  the page and still writes.
- Verified on the build Mac: `test_trans_cache`, `test_mem`, `test_mmu` (421 checks), `test_jit`,
  `test_exc` (110), `test_devices` (742), `test_workload`, `test_bench`,
  `test_classify`, `test_jit_region`, `test_operands`, `test_dt_fixup`, `test_shutdown`,
  `test_pvg_surface`, `test_usb_touchscreen`, `test_net_wait`, `test_share`, `test_serial`,
  `test_platform`, `test_legacy_vmm`, `test_aux_nvram`, `test_vtdec`, `test_proc_scan`,
  `test_usb_touchbar` pass, and `make ios-sim-lib IOS_STUBS=1` is clean. Not booted in a guest; the
  next log should show `translated ... % of time` back to single digits on a warm boot,
  `light branch-cache fills ... (raw-return X, lookup Y)` with a much lower total, fewer
  `walk cache ... into a full set` inserts, and lower `translated_words` per block.

### A port the driver leaves in polling trains on its own, and a reset already reported is not reported again
- The `a314926d` run log's remaining xHCI storm was the boot's connect phase, not the desktop: a
  port sat in PLS=polling from `port_connect` (or a connect) for ever — real hardware's link
  training finishes on its own and the port asserts PLC in U0, and nothing here did that. The
  guest polled PORTSC ~130K/s and retried port resets against the stuck port for seconds every
  boot (58–65K port events/s against 5–10 commands/s; at desktop it was already quiet). Two fixes
  (`devices/xhci.c`): `hv_xhci_poll` moves a connected port the controller is running out of
  polling to U0 with PLC and one port-status event (re-checked against the port's state at apply
  time, and only while `USBCMD.RS` — a halted controller's port is not being polled); and the
  port-reset path follows QEMU's `xhci_port_notify`, reporting a change only when its bit is not
  already pending, so a driver retrying the reset against a PRC it has not handled no longer
  raises an event per write.
- `tests/test_usb_touchscreen.c` runs the sequence: ports left polling by an HCRST train to U0
  with one event each once the controller runs and nothing further after; a port reset reports
  once, a retry with PRC pending reports nothing, and one handled and repeated reports again.

### The boot veil's "guest isn't starting" judge waits fifteen seconds
- A warm boot's iBoot ran past five seconds on the boot CPU alone and the app's judge logged
  "only 1 of 2 CPUs on for 5 s with no frame drawn … the guest isn't starting" before starting
  fine (build a314926d, boot 2). The window is now fifteen seconds, with the comment naming why
  (`ios/Henge/SessionView.swift`).

### Warm-cache replay diagnostics, the entry table stops creeping, and comparable milestone lines
- The `first user code` milestone fired before iBootStage1 (9.7 ms into every boot) because the
  CPU's `el` field holds the reset value (0) for a boot's first blocks; it now waits for the
  `kernel entry` milestone (`core/dispatch.c`). The `a314926d` run log caught it: `kernel entry at
  946.5 ms` was right, `first user code at 9.7 ms` was not.
- The plan's open items that needed no new diagnostics are in. The persistent cache's load no longer
  lets a warm file grow its own entry table: `hv_trans_cache_load` keeps the capacity the boot
  configured for its arena (`HV_TRANS_CACHE_MB / 512`) and takes the file's count plus an eighth only
  when nothing was configured, so the gate's percentage thresholds hold from boot to boot instead of
  creeping up one-eighth of the file a boot (`core/trans_cache.c`; `tests/test_trans_cache.c` covers
  the configured-smaller case, whose table used to grow 3,595,117 → 3,706,029).
- The warm-replay anomaly of the `0ccac10` log (a 3.3M-plan warm file answering only 1–3% of
  translations in its first intervals) is now answerable from one stats line: `replay_fill`
  (`core/translate.c`) counts the direct `(va, pa, flags)` key's hits and unusable hits, the
  same-bytes content lookup's hits and misses, and how many placed plans were recorded before their
  boot's text anchor was known (`replay_key_hits`, `replay_key_bad`, `replay_content_hits`,
  `replay_content_miss`, `replay_anchor0` in `HvStats`), printed under the trans-cache stats block
  when a file was loaded (`core/dispatch.c`). `tests/test_mem.c`'s replay runs assert the counters
  agree with what happened.
- The dispatcher prints one-line milestone timestamps — `kernel entry` (the first high-VA EL1 block,
  iBoot's exit) and `first user code` (the first EL0 translation) at ms since the machine's RAM was
  added (`hv_machine_milestone`, `HvMachine.born_at`/`milestones`, `core/machine.c`/`.h`) — so a
  boot's log carries comparable phase labels whatever the OS, CPU count or cache state.
  `HV_MILESTONES=0` turns them off. The print follows `print_stats`' rule on the dispatcher path:
  the host FPCR/FPSR hold the guest's between blocks, so they are parked with `hv_fp_leave`/zero
  FPCR and restored after — an fprintf's FP use under the guest's FP state otherwise shows up as
  wrong results in it (`tests/test_mem.c`'s EL0 run caught exactly that).
- `hv_ram_lookup` (`core/machine.c`) checks the last region hit on this thread before scanning, as
  `hv_mmio_lookup` already did: the slow-memory helper asks for each access's region, and an MMIO
  address walked every region.
- Verified on the build Mac: `test_trans_cache`, `test_mem`, `test_mmu` (419), `test_jit`, `test_exc`
  (110), `test_devices`, `test_workload`, `test_operands`, `test_classify`, `test_jit_region`,
  `test_dt_fixup`, `test_shutdown`, `test_usb_touchscreen`, `test_usb_touchbar`, `test_net_wait`,
  `test_share`, `test_serial`, `test_platform`, `test_legacy_vmm`, `test_aux_nvram`, `test_vtdec`,
  `test_proc_scan`, `test_pvg_surface` pass, and `make ios-sim-lib IOS_STUBS=1` is clean.
  (`test_pvg_mapper` keeps its pre-existing `hv_pvg_metal_set_cursor_touch` link failure.)
  Not booted in a guest; the next run's log should carry the milestone lines and the
  `trans cache replay:` line.

### The xHCI poll storm: a PORTSC write that did not move the link no longer raises an event
- The `0ccac10` log's xHCI storm (1–2M MMIO accesses/s for ~20 s at boot and at login, `port events
  80K–130K/s` against 8–31 real commands/s, guest kernel ~50%) came from `port_write`
  (`devices/xhci.c`) raising a port-status event on every PORTSC write with `LWS` and `PLS=U0`,
  whether or not the link state changed. macOS's driver rewrites PORTSC with `LWS|U0` while the
  port is already in U0; the event's interrupt brought it straight back to write again. The write
  now reports a link change only when the state actually moves (QEMU's `xhci_port_write` rule), U3
  is set without an event, and a port reset on a port with no device (CCS clear) does nothing.
  `tests/test_usb_touchscreen.c` checks that a repeated `LWS|U0` write raises one event and PLC
  once, then nothing.
- `tests/test_usb_touchscreen.c` passes.

### TTBR1 rewritten with only a new ASID under TCR.A1 flushes nothing
- The first boot second's `TTBR1 ~16K/s`, `cache drops/s: full ~16K/s` burst (the log's
  `TTBR1 changes/s: kernel-only 5, full (ASID changed) 16260; TCR.A1 now 0`) is macOS 27 writing
  TTBR1 with the same kernel table base and a new ASID field while TCR.A1=1; the end-of-interval
  print showed A1=0 only because the last TCR write clears it. Our TLB entries are keyed by VA and
  user entries are dropped on the TTBR0 switch, so a TTBR1 write whose base is unchanged changes no
  translation we hold: `core/sysreg.c` now drops only the kernel half when the base changes
  (whatever the ASID says, `hv_tlb_flush_kernel`, never a full flush) and just counts
  `ttbr1_asid_only` when only the ASID moved (`core/machine.h`, `core/dispatch.c` stats line).
  `tests/test_mmu.c` covers base-only, base+ASID, ASID-only under A1=1 and A1=0.
- Also fixed: the `promoted/s` column printed a huge number on the first interval of a new machine
  (`core/dispatch.c`'s function-local static outlived the machine the count belongs to).

### The esc cap slides down instead of shrinking
- A press shortened the esc cap's face (`faceHeight - depth`) and dropped it by twice the
  depth, so the rectangle's height changed as it went down. It now slides down at full
  height, by one depth, its bottom landing on the base's bottom edge with the lip covered
  (TouchBar.swift).
- The esc cap's and the glass popup's outlines were translucent white (`white.opacity(0.10)`
  and `0.16`); both are now fully opaque, each a shade that follows its own face: the esc
  cap's rim `escOutlineColor` (white 0.28, lighter than its 0.16 face) and the glass popup's
  `glassOutlineColor` (white 0.18, dimmer over the black strip so it reads rather than glows).

### The Touch Bar's depth lip is darker than the esc key's
- The shelf drew both faces' depth lip in one colour (white 0.24): under the black glass the
  lip read as a lit band rather than a dark base, while the esc cap wanted exactly that lighter
  base. The glass now has its own darker lip, `glassDepthColor` (white 0.10), so the black
  strip reads as the raised face with its base all but gone under it, and the esc key's lip
  lightened a step to `depthColor` (white 0.20) to set the two apart (TouchBar.swift, both
  the strip and the waiting popup).

### A still wallpaper's tiles land at their own places in its surface: the output point's key is `,opb`
- The log of build `49b138e` (the user's iPad, Sequoia 15.6.1 guest, `HV_VTDEC_TRACE=1`) has the
  video decoder sound and the wallpaper's HEIC grid going into **one** 6016x6016 `420f` surface:
  36 `dtil` tiles, each `decoded a 1024x1024 tile ('420f') ... the picture is written into the
  guest's surface`, all lending surface 42 — and the trace of each tile's message reads its region
  `,tco =32p`, `,tcd =32s`, **`,opb =32p`**. The device looked for `,obp` (`devices/vtdec_wire.h`'s
  `VT_K_OBP` was spelled `o b p`), so the output point read as absent — and an absent point is
  (0, 0), as the protocol allows — and every one of the 36 tiles was written to the surface's
  top-left 1024x1024: the last tile's picture there, the rest of the plane zero. A zero `420f`
  plane is green (Y, Cb, Cr 0 is (0, 135, 0)), so the wallpaper showed as green with one tile's
  picture in its corner. The earlier per-tile surfaces (one small surface per tile, the 78bc7ef
  log) hid it: each tile was its own surface, at (0, 0) by definition.
- `VT_K_OBP` is now `VT_FOURCC(',', 'o', 'p', 'b')` (`devices/vtdec_wire.h`), so the region's
  destination is the guest's own point and each tile lands where the grid puts it; the comments and
  `docs/architecture.md` that spelled it `,obp` say `,opb` too. The trace now prints the value of a
  `=32p`/`=32s` pair (`devices/vtdec.c`'s `param_line`: `,opb =32p 2048, 1024`), so a log says where
  each tile was put instead of only that a pair was 8 bytes long.
- `tests/test_vtdec.c` checks the constant's spelling (`VT_K_OBP == VT_FOURCC(',', 'o', 'p', 'b')`)
  beside the tile session checks; the tile's region write itself was already covered
  (`check_lent`: 4x2 samples from (2, 0) at (4, 0) land at (4, 0) of the surface).
- Verified on the build Mac: the objects and tests below. Not booted in a guest: the next Sequoia
  log's tile lines read `,opb =32p <x>, <y>` with the grid's points, and the still wallpapers draw
  whole. The time the Wallpapers pane takes per picture was not this: the log's 36 tiles ran at the
  guest's own pace, no tile failed (`vtdec: end` has no `fails`), and the device answered each one
  within its queue's round trips.

### The Details page's top edge fades into its tinted blurred Mac, not a black band

- The Details page's top edge used the black wash as its gradient, drawn over a backdrop that
  already had the wash and the blurred frame in it, so the top read as pitch black instead of
  matching the tinted blur below. `DeskPageEdge` (`ios/Henge/Theme.swift`) now takes an
  optional `backdrop` view and masks it with the edge's own ramp, and the session's Details
  passes the same captured frame, two thin materials and wash it draws behind the page
  (`detailsBackground` in `ios/Henge/SessionView.swift`), so the fade matches the backdrop.

### The memory fast path drops a load and an adjustment, the walk cache doubles, and a TTBR1 rewrite keeps the user half

- The 2026-12-26 log of build `dc64c73b77bf` (macOS 27.3, 3 GB guest, 2 CPUs) still put memory at 28–31% of
  guest instructions and 7.7–8.1 hot words each, with 42–49% of out-of-line words in TLB-miss slow paths;
  its walk cache ran at 22–44% hit rate late with up to 181K/s inserts into a full set, and its first
  second rewrote TTBR1 about 14,195 times a second. Three Rank 5 changes attack those numbers:
  - `HvTlbEntry` (`core/cpu.h`) now orders each tag beside the addend (`read_tag`, `addend`, `write_tag`,
    `exec_tag`), and `put_tlb_slot` (`core/translate.c`) builds the entry pointer with a 4 KB-aligned
    `HV_CPU_TLB` so the table-major table offset folds into one rotated `ADD`. The inline memory path
    and grouped range check load the tag and addend with one `LDP` instead of two `LDR`s (the tag check
    moves to T, leaving the addend in U for the access and group cache). `HV_TLB_ADJ` is now 7 rather
    than 15, so 8-byte accesses need no correction between the subtract and the page check. On
    `build/density` with `HV_SUPERBLOCKS=1 HV_GROUPS=1`, `/bin/ls /bin/zsh /usr/lib/dyld` drop from
    8.18 to 7.97 memory words per memory instruction (hot words 4.09 to 4.03), and EL1 code gets the
    extra table-major table-add saving as well. The old slot-major layout (`HV_TLBT=0`) keeps its word
    count; `core/translate.c`'s AT/IC IVAU/DC ZVA offsets and the cross-page chain tag offset follow
    the new entry layout.
  - The walk cache (`HV_WC_BITS` 12 -> 13, `core/cpu.h`) is now 8192 sets of four ways per CPU
    (32768 entries, 2 MB, +1 MB per CPU): the same working set spreads over twice the sets and
    capacity, cutting the full-set replacements and walks the 27 boot logged. `sizeof(HvCpu)` grows
    with it, so the instant-resume snapshot fingerprint refuses a file saved by an earlier build.
  - A TTBR1 table change with `TCR.A1` clear now calls `hv_tlb_flush_kernel` (`core/mmu.c`,
    `core/mmu.h`, from `core/sysreg.c`) instead of flushing everything: it drops only the kernel
    half's TLB entries (from the kernel fill log, or a scan), its walk-cache generation and its branch
    cache/return salt, leaving every process's TTBR0 entries, walks and cached branch targets intact.
    `tests/test_mmu.c` adds a check that a user TLB entry and walk survive while the kernel's are
    dropped and the branches' salts change (398 checks).
  - The persistent translation cache format is version 22 (`henge-trans-22`, `core/trans_cache.h`):
    a version 21 plan holds the old TLB offsets and page-check words, so the file is refused whole
    and made again on the first boot of this build.
- Verified on the build Mac: `build/test_mmu` (398 checks), `build/test_mem` (12 programs x 4 modes +
  mmio, 0 failures), `build/test_jit` (12 programs x 2 seeds, 0 failures), `build/test_exc` (110 checks),
  `build/test_workload` (16 checks) all pass, and `make ios-sim-lib IOS_STUBS=1 -j4` compiles clean.
  Not booted in a guest here: the next 27 log should show fewer walk-cache misses/replacements, a
  smaller memory word count per guest instruction, and a much smaller TTBR1 flush cost in the first
  second (user half preserved).

### The translation lock's critical sections shrink, the eviction late sweep is sliced, and a turn-over stops writing every entry

- The 2026-12-26 log of build `dc64c73b77bf` (macOS 27.3, 3 GB guest, 2 CPUs, 512 MB code cache) attributes
  the translation lock's long holds to stop-the-world eviction (`evict-blocks` 15.6%/8.3% of one CPU at
  35–36 s) rather than contention on published blocks (`publish` and `chain` held 1.2–1.8% with under 0.6%
  waited). Three changes shorten those paths:
  - `chain()` (`core/dispatch.c`) now performs the instruction-cache maintenance for the exit's page
    (`hv_jit_finish_branch` and `hv_jit_finish`) after releasing the translation lock: the slot and its tag
    are stored under the lock, and a CPU still running the old branch reaches the target through the slot
    meanwhile. `lookup()`'s publish path updates the diagnostic `seen_va`/`seen_vapa`/cold-cache bitmaps
    (2 MB each, touched by hash) after unlocking, atomically, instead of while holding `tr_mu`.
  - The final late sweep of an evicted code-cache segment (`evict_drain`, `core/dispatch.c`), which reads
    every slot's tag and value, is now sliced across visits with its cursor in `evict_late_at` like the
    slot reclaim before it (`core/machine.h`); the segment is only handed back after the last slice, so a
    visit no longer holds every CPU stopped for the whole `min(nslots, max_slots)` walk. `evict_slice_slots`
    (the tests' visit limiter) also bounds this sweep, and `tests/test_jit.c` adds a case with an untagged
    slot near the end of a 302-slot table swept over many visits. The slot-free marks made while every
    CPU is stopped are plain stores too (`slot_mark_free`), not two atomic read-modify-writes a slot;
    the stop's mutex/condvar release publishes them to the CPUs that resume and claim slots.
  - The trans-cache turn-over's `free` phase (447 ms in the same log over a 3.45M-entry table) no longer
    copies entries one at a time or clears a `used` byte inside every surviving 48-byte entry:
    `HvTransCache` keeps the replay marks in a `used_bits` bitmap (`core/trans_cache.h`), so the turn-over
    moves the surviving runs of the table with `memmove` and clears all marks with one small `memset`
    (`core/trans_cache.c`, `core/translate.c`). The file format is unchanged: record byte 37 is still the
    mark, read into the bitmap at load and written from it on a dump; the four existing mark/turn-over
    tests now call `hv_trans_cache_set_used`/`hv_trans_cache_used`.
- Verified on the build Mac: `build/test_trans_cache` (0 failures), `build/test_jit` (0 failures, including
  the new sliced late-sweep case), `build/test_mmu` (384 checks), `build/test_mem` (0 failures),
  `build/test_exc` (110 checks), `build/test_workload` (16 checks), `build/test_devices` (742 checks),
  `build/test_bench`, `build/test_classify` (43 cases), `build/test_operands` (36 cases) and
  `build/test_jit_region` all pass; `make ios-sim-lib IOS_STUBS=1 -j4` compiled clean. Not booted in a
  guest here: the next 27 log should show shorter `evict-blocks` stops (no one-stop late sweep) and the
  next large turn-over's `free` phase well under the 447 ms it read, while `used` marks still protect
  replayed plans across a save/load.

### A scattered translation arena stops turning over on every allocation, and a TLB refill that cannot help goes to the helper

- The translation cache no longer turns over once per allocation when its free bytes are scattered:
  a limited map scan that finds no run moves its cursor past the window it looked at instead of
  resetting to the front, and while the entry table still has room `add_plan_locked`
  (`core/trans_cache.c`) tries a wider 2 MB window and then the whole map before making room. When
  room really has to be made for a scattered arena the fragmentation branch of `make_room_locked`
  drops a batch of the oldest entries (a thirty-second of the table) rather than one plan, so the
  index rebuild is amortized instead of paid over and over. The warm gate (`hv_trans_cache_admit`)
  now also reads the entry count against `HV_TRANS_WARM_PCT`: plans average under the 512 bytes an
  entry is sized for, so the table filled at about 80% of the arena's bytes before the byte gate
  ever tripped. In the field log this was 1023 turn-overs in 45 s on Sequoia at 2 GB, each dropping
  one or two plans with the whole entry index rebuilt under the cache's lock (about 44 ms), the
  guest's translated rate collapsing to ~1K/s until it froze; the 27 boot's long iBoot fills the same
  table. The interval stats line's replay share is now `from the file / translated` (the translated
  count already includes replayed blocks, so the old formula halved it). `tests/test_trans_cache.c`
  adds a hole beyond the short window that must be found with no eviction, the entry-count gate, and
  the fragmentation batch drop; `build/test_trans_cache` and the other host tests pass on the build
  Mac.
- `hv_tlb_refill` and `hv_tlb_group_refill` (`core/mmu.c`) return 1 (the helper's job) when the TLB
  entry already maps the page for the access: the inline check then did not fail for a missing
  mapping, so it failed for something a walk cannot change, such as an atomic or CASP whose
  alignment the inline check refused (`align=1` for LSE atomics, CAS and CASP). Returning 0 sent the
  block back to the same failing check for ever inside the JIT. `tests/test_mmu.c` checks the
  second refill of an already-mapped page returns 1; `build/test_mmu` passes (384 checks).
- The device tree's published `deviceTreeLength` is never shrunk: `patch_final` (`host/dt_fixup.c`)
  writes a new length only into copies that publish less than the tree's walked span, and into
  every `boot_args` copy that names the held tree, not just the first one found. iBoot 27 published
  573440 (page-rounded) for a 565060-byte tree; writing 565060 before XNU read it was new with the
  kernel-entry hook, while Sequoia's published length already equaled its tree's span. The hook
  (`hv_dt_fixup_kernel_entry`) now freezes before `find_boot_args_tree`, so other tree copies the
  scan finds are patched in place while only the final tree's own patch still inserts and grows;
  `tests/test_dt_fixup.c` adds the never-shrink check, two `boot_args` copies updated on a grow, and
  another copy the hook leaves un-grown; `build/test_dt_fixup` passes.
- Not booted in a guest: the next Sequoia run should no longer slow down and freeze (no run of
  `making room took` lines, no turn-over storm, the stats replay share near its real value), and the
  next macOS 27 boot should reach `kprintf initialized`; the 27 stall itself was not reproduced here,
  so these are the candidate fixes (the trans-cache storm, the refill retry loop, and the device-tree
  length/hook changes above) rather than a confirmed one.

### The JIT cache keeps its cold code in bounds, TLB misses go through one shared slow path, and engine diagnostics move into their own section

- The translation cache's on-disk warm image is only admitted once the arena is mostly full
  (`hv_trans_cache_admit`, `core/trans_cache.c`): a plan is replaced only after the loaded
  image has been used past a gate threshold, 90% of the arena by default
  (`HV_TRANS_WARM_PCT`, clamped 5..100), so loading a warm image no longer throws away its
  hot plans almost immediately. Cold spills get their own smaller budget, half the spill
  ring clamped to 64..512 MB (`HV_SPILL_COLD_MB` overrides), instead of crowding out warm
  code. The stats log prints the load's warm/cold fill and arena MB, plus the cold budget,
  gate spilled and dropped counts, and arena turn-overs with their total time.
- The TLB-miss slow path is one shared routine instead of a per-site block: a site's cold
  out-of-line stub is now a two-pool-entry descriptor (pc48, operation, flags, join distance,
  and a placement-patched retry offset) that jumps through `hv_memslow_thunk`
  (`host/enter.S`, `HV_CPU_MEMSLOW_THUNK`) and either refills and returns straight to the
  retry word or saves state and calls `hv_helper`, preserving guest x30 across the jump.
  Placement patches the retry offset's low 32 bits into the pool entry (new relocation
  kind 2, new pool kinds `POD_DESC` and `POD_DESC_PATCH`, `core/translate.c`), and the
  cache format is bumped to version 21 (`henge-trans-21`). Sites that need the old tail
  (`o->reload`, `HV_K_TEST3`, a join distance of 64 or more, or pool overflow) keep it.
  On the density microbenchmark (`HV_SUPERBLOCKS=1 HV_GROUPS=1 ./build/density /usr/lib/dyld
  /bin/ls /bin/zsh`) the TLB-miss slow path drops from 1.45 to 0.60 JIT words per
  instruction and the total from 7.83 to 7.33 (about 6%).
- The translation metadata no longer keeps a 1-bit-per-2KB page bitmap and a 32-bit
  slot-free array: `incoming_bits` (about 107 MB at a 1 GB cache) and `slot_free` (about
  51 MB) are gone, replaced by one per-slot `slot_tseg` byte that is scanned directly in
  slices and a `free_bits` atomic bitmap with a free count and hint (about 1.7 MB at 1 GB)
  (`core/machine.h`, `core/dispatch.c`, `core/translate.c`, `core/machine.c`,
  `host/vm.c`). Invalidation and eviction claim and release slots through `free_bits`.
  `tests/test_jit.c` is updated for the removed arrays and still passes.
- Engine tuning's diagnostics now sit in a `Diagnostics` section (`ios/Henge/EngineTuning.swift`)
  holding `HV_WC_CHECK`, `HV_TLB_FLUSH_ALL`, `HV_JIT_CAP`, `HV_PREDSTAT`, `HV_VTDEC_LOG`,
  `HV_VTDEC_TRACE`, `HV_STATS_HASH`, `HV_SCROLL_TRACE` and the `HV_STATS` cadence
  (Off/1s/5s/10s). New diagnostics report translation-lock waiters and hold time by holder
  (`HV_TR_PUBLISH`, `HV_TR_RETIRE`, `HV_TR_REVIVE`, `HV_TR_CHAIN`, `HV_TR_UNCHAIN`,
  `HV_TR_FLUSH`, `HV_TR_EVICT_BLOCKS`, `HV_TR_INVALIDATE`), failed TLB refills, per-holder
  lock waits, the trans-cache gate and load coverage, and a memory MB breakdown (JIT extent
  and region, blocks live/reserved, slots touched/reserved, trans arena and entries, spill,
  guest RAM). The iOS app's default JIT code cache budget now scales with the guest memory
  limit and physical RAM: 512 MB below a 3.5 GB limit, 1024 MB otherwise, 1331 MB with a
  5 GB limit on a 15 GB device and 1536 MB with an 8 GB limit on one
  (`ios/Henge/JIT/JITBootstrap.swift`).
- Tests added to `tests/test_trans_cache.c` (warm gate threshold, cold spill budget and its
  override, loaded warm/cold coverage), `tests/test_jit.c` (metadata layout) and
  `tests/test_mem.c` (shared slow-path replay after a flush and a plan dumped and loaded
  from a file into another machine). They pass on the build Mac along with
  `test_classify test_jit_region test_operands test_mmu test_exc test_devices test_workload
  test_dt_fixup test_shutdown`. Not booted in a guest; the iOS app was not rebuilt after
  the tuning view changes.

### The Touch Bar's esc key and glass sit on a 3D base, its touches match its picture, and its frames go straight to a layer

- The Touch Bar and the esc key now wear a three-dimensional key cap: each face sits on a
  darker base that leaves a lip below it, and the esc key's face moves down onto that base
  as its press begins (with the label dimming under the finger), then rises again on
  release, while it still sends Escape down and up to the Mac. The pressed face compresses
  as it goes down (its bottom meets the base's bottom, the lip is covered and the face
  shortens instead of sliding at full height), a quick tap keeps it down for 0.15 s so the
  click-down is seen, and the esc base is only the lip below the cap, so no lighter band is
  left at the top (`ios/Henge/TouchBar.swift`).
- The emulated panel's HID touch report was shifted one byte out of step with its own report
  descriptor: the tip/in-range bits sat at byte 2, the contact id at byte 3, X and Y across
  bytes 4-7, and the contact count at byte 31 (the descriptor also declared X's logical
  maximum as 2217 instead of 2169). The report now starts after the report ID as the
  descriptor says (tip byte 1, contact id byte 2, X bytes 3-4, Y bytes 5-6, contact count
  byte 13 after the two finger collections), and the descriptor's X range is 0..2169, so a
  touch lands where it is made along the whole strip (`devices/xhci.c`,
  `tests/test_usb_touchbar.c`). The strip's SwiftUI touch is read through a `GeometryReader`
  over the picture's exact frame, whatever the esc key, gap or padding surround it with.
- The Touch Bar's picture no longer goes through `UIImage`/`preparingForDisplay()` and a
  SwiftUI `Image` update for every frame: it is a plain layer (`TouchBarPictureView`) whose
  `contents` the relay sets directly from a decoded `CGImage` on a background decode queue,
  with the newest frame winning. `strip` is published only when its shape appears or
  changes, so a normal frame does no SwiftUI body evaluation at all. The frame store keeps
  one buffer, skips frames whose pixels did not change, and coalesces its sink wake to at
  most one queued call, so a burst of guest frames cannot flood the main queue or stall
  older pictures (`ios/Henge/TouchBar.swift`, `host/share.c`, `tests/test_share.c`).
- The panel's GINF and UDCL replies now carry the response header (`0x01140000`) the real
  device's protocol defines, alongside the echoed update id (`devices/xhci.c`).

### Session overlay tools give on single taps, and have a little more room in portrait

- The session's overlay tool buttons (`DeskToolButtonStyle` in `ios/Henge/Theme.swift`) hold
  their pressed give for a minimum 0.15 s after the finger lifts, so a single quick tap plays
  the same scale and fade the press does instead of passing too fast to see.
- The portrait tool row and the floating pill's portrait spacing are slightly wider: the
  upright row's gap goes from 10 to 12 points (4 from 2 when a saved password adds the
  biometric tool), and the pill's narrow portrait spacing from 0 to 2
  (`ios/Henge/SessionView.swift`).

### macOS 27's iBoot patches cover Stage2's 2 GB allocator panic, stay off earlier releases' iBoot, and a stalled boot says what CPU 0 is waiting on

- macOS 27's iBootStage1 and the iBootStage2 it loads over itself (mBoot-20457) assert that
  usable RAM is at least 2 GB (`ram_size - 0xA00000 >= 2 GB`) and panic before their banners
  with 2 GB or less (`iBoot Panic: : b52410ccdddf740:497`). iBootStage1's check was patched
  at a fixed address; iBootStage2 loads over it at the same 0x7006c000 base and repeats the
  check elsewhere. `hv_iboot_patch_low_ram_page` (`core/machine.c`, called from
  `core/dispatch.c` for every low-VA EL1 iBoot page about to be translated when guest RAM is
  under 2 GB + 10 MB) scans the 16 KB page for the `lsr x8, x0, #31 ; cbz x8/w8, ...` pair
  and NOPs the branch. The patch now applies only to mBoot-20457 iBoot images: the build tag
  is looked for in the image's first 4 KB (`iboot_is_macos27`), so Sequoia's iBoot-11881
  (which already booted at 2 GB) and earlier releases' iBoot are not rewritten. Stage1's
  fixed-address patch (`hv_iboot_stage1_patch`) looks for the stage banner in the image too,
  since 27.3's reads "Microkernel iBootStage1 for vma2".
- The 2 GB boot then panicked in iBootStage2's region allocator at
  `iBoot Panic: : 12fee2c9d9c358a:703` (pvpanic event 2, guest restart). That line is the
  allocator's out-of-space check: mBoot-20457's Stage2 starts its free span at 0xE8A90000
  (just past the last fixed region, 0xE8A8C000) and its kernelcache reservation (region
  0x1FA) asks for 480 MB, while 2 GB has only 117 MB above the base; 3 GB and 4 GB fit.
  The same page patch now also rewrites two unique Stage2 instruction sequences when guest
  RAM is under 2 GB + 10 MB: the free-span base becomes the unused 246 MB hole
  [0xD1400000, 0xE0A00000) (the allocator's own fixed-region scan stops the top at that
  region, leaving 245.5 MB after its 448 KB top-placed regions), and the kernelcache
  reservation drops from 480 MB to 128 MB (0x08000000), enough for the 78.3 MB kernelcache
  and the 48 MB region 0xBF with about 69 MB to spare. Only mBoot-20457 images are matched,
  so 3 GB, 4 GB and Sequoia's iBoot-11881 are unchanged. `tests/test_mmu.c` checks the
  Stage1 and Stage2 patches, the new encodings, their idempotence, that a 3 GB guest is
  untouched, and that a Sequoia-tagged iBoot image is left alone; `build/test_mmu`
  (381 checks) and `build/test_dt_fixup` pass on the build Mac. Not booted in a guest: the
  next 2 GB boot should log `hengevm: iBoot: patched ... 2 GB boot fixup ...` and pass
  Stage2 without the `12fee2c9d9c358a:703` panic.
- The ≤3 GB Sequoia (iBoot-11881) stall and the 2 GB Sequoia XNU panic had the same cause, the
  `/product` display identity insert growing the final device tree after XNU had started
  (`b2f758b` reads `boot_args` every poll and inserted at once): XNU's `SecureDTInit`
  (`pexpert/gen/device_tree.c`) fixes `DTEnd = DTRootNode + boot_args->deviceTreeLength` when
  the kernel starts, before the host poll finds `boot_args` and inserts the keys. The insert
  then moves the tree's tail (`filesystems-props`, `port-virtual-1`) past `DTEnd`: the 2 GB
  boot panicked in XNU with `Device tree pointer outside of device tree region` and the 3 GB
  boot looped in the kernel with no frame (the stall diagnostic printed CPU 0's PC in
  `fffffe...` and the same recent PC repeatedly, not a WFE wait). Turning off display
  identity let it boot. The engine's dispatcher now calls a one-shot `HvMachine.on_kernel_entry`
  callback (`core/machine.h`, `core/dispatch.c`) on the first high-VA EL1 block, before that
  block is translated or executed; `host/vm.c` points it at `hv_dt_fixup_kernel_entry`
  (`host/dt_fixup.c`), which finds `boot_args`, runs the final patch (the display insert, a
  grown slot, the root's rom) and republishes `deviceTreeLength` before XNU reads it, then
  freezes growth (in-place writes only). The scan thread and the hook share a mutex, so a poll
  cannot grow the tree while the hook freezes it. `tests/test_dt_fixup.c` checks the hook
  finalizes without a poll, republishes the length, and that later polls or a tree held after
  kernel entry never grow it; `build/test_dt_fixup` and `build/test_mmu` (370 checks) pass on
  the build Mac. Not booted in a guest: the next Sequoia 2 GB and 3 GB boots with display
  identity should log `device tree: kernel entry: tree frozen ...` before XNU's lines and boot.
- The "the guest isn't starting" judge still calls `henge_vm_note_stall`
  (`ios/Henge/Native/henge-vm.c`, `hv_vm_note_stall` in `host/vm.c`): once per boot it prints
  each CPU's state, guest PC, DAIF and monitored exclusive address, the word there read
  through the guest's page tables, and the CPU's last dispatcher-entered blocks.
- The earlier dt_fixup change stays: once `boot_args` names the final tree the whole-RAM
  product-name anchor is skipped (`host/dt_fixup.c`), so iBoot's template is not rewritten
  during handoff; `test_string_anchor_skipped_once_final_held` covers it.

### The network device checksums only the IP datagram, and says whether DHCP got through
- A frame the guest leaves the checksum to the device (`F_CSUM`, on by default) can come with
  Ethernet padding past the IP datagram: `finish_checksum` summed the rest of the frame and put
  that length in the pseudo-header, so a padded packet carried the wrong TCP or UDP checksum and
  was dropped (a DHCP request padded by two bytes, a 54-byte ACK in Ethernet's 60-byte frame).
  The length is now the IPv4 total length or the IPv6 payload length, then the UDP header's own
  length for UDP, and the padding is handed on as it came (`devices/virtio_net.c`; from
  proeaz9-collab's Henge commit `8ea68d5`, "Fix padded DHCP checksums...").
- The device counts the guest's DHCPv4 exchange — requests out (UDP 68 -> 67) and replies in
  (67 -> 68) — and the session's Details page shows them beside the dropped receive buffers
  (`HvVirtioNet.dhcp_tx`/`dhcp_rx` in `devices/virtio_net.h`, `henge_vm_dhcp` in
  `ios/Henge/Native/henge-vm.c`/`.h`, `ios/Henge/SessionView.swift`): a Mac with no network says
  there whether its request left and whether an answer came back.
- Verified on the build Mac: `build/test_devices` passes (742 checks, 0 failures), with padded
  UDP and ACK frames in `test_tcp_send_offload` checking the checksum over the datagram and the
  padding handed on, and the DHCP counters counting a 68 -> 67 request and a 67 -> 68 reply and
  not other UDP traffic; `henge-vm.c` compiles for iphoneos. Not booted in a guest.

### The About This Mac card drops the model-identifier switch and its summary line
- *Also report a model identifier* and the line *A model reports that Mac instead of this iPad. Set
  before the first start.* are gone from the About This Mac card: the device's model identifier is
  reported with the rest of its identity, as any other model's is, so there is nothing to switch
  (`ios/Henge/MacSettingsView.swift`, `ios/Henge/Machines.swift`, `ios/Henge/InstantResume.swift`,
  `docs/architecture.md`).

### A macOS 27 install keeps the 4 GB its restore system needs

- A macOS 27 install failed at "Writing macOS" 40% (`henge: install step 2 40%`, then
  `[1] Device 1: ERROR: socketIsClosed sock_receive returned errno 54`, `Could not read data
  (-256). Aborting.`, `install: restore finished: -11`, and the guest requesting a restart some
  seconds later). The report followed the change that lowered macOS 27's boot memory floor
  from 4 GB to 3 GB and then 2 GB (`Device.minimumRAMGB`): `Installer.install` took
  `max(mac.ramMB, 2048)` for the restore VM, so a Mac configured for 2–3 GB gave the restore
  system only that much. The restore OS caches the ~15 GB it writes and fills all the memory
  it is given; in 2 GB macOS 27's larger restore runs out mid-restore and the restore
  daemon's connection resets, as the log shows. `Device.minimumInstallRAMGB(forOS:)`
  (`ios/Henge/Hardware.swift`) is 4 GB for macOS 27 and 2 GB for earlier releases, and
  `Installer.install` gives the restore system at least that much (still capped at 4 GB)
  while the installed Mac keeps the memory the user chose; the log says what the restore
  system was given and what the Mac keeps.
- A failed install now stops the restore machine and waits for it to stop before removing the
  unfinished Mac's folder (`ios/Henge/Installer.swift`): a restore that failed while the guest
  was still running left the machine running until the guest restarted by itself, and its disk
  folder behind. Not compiled or booted here (no Xcode or arm64 device in the sandbox): the
  check is a macOS 27 install configured for 2 GB, whose log must show the restore system given
  4096 MB and reach "Restore Finished".

### The starting and couldn't-start screens stand alone, each with its own description

- The session's boot screen ("Mac is starting" / "This Mac couldn't start") is now the only
  status on screen while it is up (`ios/Henge/SessionView.swift`). The retryable failed boot's
  small "This Mac could not start" card is gone: its engine message — e.g. the restart-Henge
  message after a Mac app ran — is now the failed-boot screen's own description
  (`BootFailure.veilSubtext`), alongside the memory failure's note and the kept-boot restart
  line, so no card sits over the veil. The stopped Mac's card stands down until the first
  frame has drawn, letting "This Mac couldn't start" carry a stop before the guest ever drew.
  The "Mac on external display" note and the floating hints only show once the boot screen has
  left, and a resume that had to start from cold says why as the starting screen's subtext
  instead of a banner over it; a start on the external display says its screen will appear
  there. The pausing card takes the screen exclusively while it is up. The first starts'
  four-finger reveal hint now waits for the Mac's frames and then shows for its four seconds,
  instead of expiring hidden behind the starting screen.

### The final device tree is held and patched as soon as boot_args names it, so macOS 27's tall menu bar survives the second boot

- macOS 27 still drew the regular-height menu bar on a MacBook Air (Mac14,2) second boot
  (`0.3.5 (101) 3f0f81604c85`, host iPad16,3): the log showed `/product gains
  partially-occluded-display` and `device tree (final) at RAM +34e0000: rewrote 1 string`
  only after `pvg-metal` and `aes2` lines, so the kernel had already copied the tree into
  its registry with `artwork-device-subtype = 0` and no occlusion key. `find_boot_args_tree`
  ran only at the end of a whole-RAM scan pass, and that pass (page scan of every 4 KB of a
  multi-gigabyte guest, then whole-RAM string searches) held the scan thread for hundreds of
  milliseconds to seconds; iBoot writes boot_args while it still finalizes the tree and the
  kernel takes the tree within milliseconds, so the hold landed too late (`host/dt_fixup.c`).
  The poll now reads `boot_args` at every tick and patches the held tree immediately, and
  the scan pass is a resumable state machine that yields after at most 4 ms per poll (the
  page scan, 16-byte scan and the two anchors each keep their cursor); a small buffer, as in
  the tests, still completes a whole pass in one poll. `boot_args` diagnostic lines now
  print once per copy and length instead of repeating on every poll.
- The grow slack `patch_final` allows is now the zero run from the tree's real end
  (`walked`), not from the larger of it and the length `boot_args` publishes: iBoot's
  published length can sit past the tree's own end (page padding or its finalize writes),
  and counting from the published length either missed the zero gap or treated non-zero
  bytes as room and overwrote them. The cap stays 368 bytes (the seven display keys and the
  root's 44-byte rom).
- `tests/test_dt_fixup.c`: a boot_args-named ADT gains all three of Mac14,2's keys in the
  same poll that holds it and has its length republished; a non-zero byte inside the
  published padding stops the growth and is left untouched. `test_dt_fixup` (gcc, Linux
  sandbox) and `test_platform` pass. Not built on the build Mac or booted in a guest: the
  next macOS 27 boot log should show `boot_args at RAM ...` and `/product gains
  partially-occluded-display` before the kernel's lines, and the tall menu bar for
  Mac14,2.

### The branch cache and fast resume know EL1 runs at low addresses in iBoot

- macOS 27's mBoot-20457 iBootStage2 showed `blocks 4.23M/s` in its first second with only 18,643 blocks
  held and 12,951 translations/s, while 59,482 synchronous exceptions/s were taken: nearly every branch
  and exception was going back through the dispatcher. `fast_resume`, `hv_ijc_resolve`, the dispatcher's
  branch-cache fill and its fill condition all took `(va >> 55) & 1` for the EL and required it to equal
  the block's EL1 flag. That holds for xnu (EL1 high VAs, EL0 low VAs), but iBootStage1/2 run EL1 at
  `0x7006c000`, whose bit 55 is clear like a user VA's: `hv_ijc_resolve` refused every low-VA EL1 target
  with an EL mismatch, no low-VA EL1 block was ever put in the indirect-branch cache, and every
  SVC/ERET, indirect branch and return-table miss went through the dispatcher (4.23M entries/s against
  18K blocks).
- The EL now comes only from the block flags: `fast_resume`, `hv_ijc_resolve` and the dispatcher's fill
  no longer compare bit 55. So low-VA EL1 targets are filled, resolved and fast-resumed like any other.
  To keep drops correct for the kernel half on low VAs, `hv_ijc_fill` records low-VA EL1 pages in
  `ijc_pages[1]` and arms `HvPerCpu.low_el1` (`core/machine.h`, reset in `hv_cpu_reset_index`);
  `hv_ijc_drop_va`, `hv_ijc_drop_code_page` and `hv_ijc_drop_range` clear that half too for a low-VA
  page or range (the range helper starts the kernel half over past 4096 pages), and `hv_ijc_switch`
  gives the kernel half a new salt once when a TTBR0 switch happens while low-VA EL1 targets are cached.
- `tests/test_mmu.c` adds low-VA EL1 branch-cache fill, TLBI-by-VA, range, code-change and resolve checks
  (`hv_ijc_resolve` returns the block and fills the EL1 table under `ijc_salt[1]`). Verified with the
  sandbox's gcc: `core/mmu.c` compiles and a standalone harness of the same calls passes 0 failures;
  `tests/test_mmu.c` compiles there too, but was not built or run on a Mac and not booted in a guest: the
  next macOS 27 boot's `stats` line should show the dispatcher entries collapse and `ijc fills` rise.

### Settings' numbers roll only once their page has landed

- The Settings tab's rows (JIT status, code region, memory limit and free memory) rolled
  their number swap while the page was still arriving: the tab page is kept mounted, so
  its figures refresh as `pageOn` switches and the arrival spring starts, and the roll
  played under the scale and fade. The root now tracks whether the shown page's arrival
  spring (`DeskMotion.arrive`, 0.42 s) has landed — set just past it at 0.45 s, the same
  wait the Details page uses — and passes that to `SettingsView`, whose rows take it as
  `rolls` (`ios/Henge/HengeApp.swift`, `ios/Henge/SettingsView.swift`).
- The Mac settings page's memory and CPU figures do the same: they stay on an identity
  content transition until 0.45 s after the page appears, past the navigation push
  (`ios/Henge/MacSettingsView.swift`).

### The Touch Bar rises with its picture, and the controls no longer fade as they slide

- The Touch Bar's strip picture carried a no-animation transaction that silenced its part
  of the popup's bring-up transition: the black popup slid up from below the screen while
  the picture stayed at its rest place above it. The transaction is now scoped to the image
  value (`animation(nil, value:)`), so a new frame still swaps in place without motion and
  the picture slides with the popup it sits in (`ios/Henge/TouchBar.swift`). Both curves
  also lose the opacity they were combined with, so the popup only slides — Reduce Motion
  still fades (`ios/Henge/SessionView.swift`).
- The overlay controls drop their fade on the same bring-up slide: the floating pill in
  landscape no longer fades out, and hides by travelling wholly above the window's top
  edge instead; the phone portrait pill's move transition no longer combines with opacity
  (`ios/Henge/SessionView.swift`).

### Precise password typing waits for the Mac to take each key, so no character is dropped

- The login password's `Keys.typePrecisely` (`ios/Henge/Input.swift`) sent each key on fixed
  sleeps and skipped a character whenever the engine was not in state 1 for more than 5 s; a
  busy login screen could also let a press and its release sit in the keyboard's queue and
  reach the guest as one burst. It now queues each key through `henge_vm_key_precise` (which
  returns 0 while the Mac is paused, so the key is waited on and retried instead of dropped),
  waits for the guest's HID driver to fetch the report (`henge_vm_key_pending`), and times the
  hold (30 ms) and gap (55 ms, with 20 ms around Shift) from the guest taking it. A character
  the engine never takes ends the typing instead of being skipped, and cancellation returns at
  once.
- The engine reports keyboard reports the guest has not fetched (`hv_xhci_key_pending` in
  `devices/xhci.c`, `hv_vm_key_pending` in `host/vm.c`, bridged as `henge_vm_key_precise` and
  `henge_vm_key_pending` in `ios/Henge/Native/henge-vm.c` and `henge-vm.h`).

### macOS 27's minimum guest memory drops to 2 GB, with the iBootStage1 RAM assert patched

- macOS 27.2's iBootStage1 (mBoot-20457, `Firmware/all_flash/LLB.vma2.RELEASE.im4p` in the
  restore IPSW) is linked at 0x7006c000. Its check reads `VMAppleCfg.ram_size` (0x400020), computes
  `ram_size - 0xA00000` (a 10 MB reserve) and asserts the result is at least 2 GB before the
  banner: a 2048 MB guest has 2038 MB "usable", takes the `cbz` at 0x7007adc0 (image offset
  0xedc0) and panics at `iBoot Panic: : b52410ccdddf740:497`. A 4 GB guest passes, a 3 GB guest
  passes, and a 2 GB guest now passes when the engine replaces that `cbz` with a `nop`
  (`hv_iboot_stage1_patch` in `core/machine.c`, called from `core/dispatch.c` just before the
  block at 0x7007adbc is translated so placement sees the patched bytes). The patch verifies the
  iBootStage1 banner, the mBoot-20457 build prefix (the exact `lsr x8, x0, #31` / `cbz x8` bytes
  remain the signature, so any build of that series whose check is unchanged is patched) and that
  pair, applies only when guest RAM is under 2 GB + 10 MB, logs once
  (`hengevm: iBootStage1: patched the 2 GB usable-RAM check`), and is off with
  `HV_IBOOT_PATCH=0`. A 2 GB guest may still be slow in macOS; tests cover the 2 GB patch, the
  second call leaving it alone, 3 GB untouched, another mBoot-20457 build and another build
  untouched (`tests/test_mmu.c`).
- `Device.minimumRAMGB(forOS:)` returns 2 GB for macOS 27 (`ios/Henge/Hardware.swift`), so a 2 GB
  Mac is no longer raised at boot and the Memory stepper and installer allow 2 GB; messages and
  `GuestMemory.prepare`/`Installer.start` comments follow. Not compiled here (no Xcode or arm64
  test run in the sandbox) and not booted in a guest: the next 2 GB macOS 27 boot's log should
  show the patch line followed by iBootStage1's banner, and a panic there would be a later check
  to look at.

### The app's spill file now defaults to 512 MB instead of 2 GB

- The Translation cache › Spill size choice in `ios/Henge/EngineTuning.swift` now starts at 512 MB
  (`defaultValue` "512"), with Off, 256 MB, 1 GB and 2 GB still available; `apply()` writes every
  choice on every launch, so installs that never picked a different size move to 512 MB while an
  explicit choice is kept. A smaller ring was reported to cost no throughput, and it saves the
  mapped directory's footprint (8.4M slots × 16 bytes = 128 MB at 2 GB against 32 MB at 512 MB) and
  quarters the cold-write budget (256 MB → 64 MB) and flash traffic. The engine's own default
  (`core/machine.c`) stays 256 MB; `core/trans_cache.c`'s comment and `docs/trans-cache.md` follow
  the app default. Not compiled here (no Xcode in the sandbox).

### Smaller cache files are mapped, and a snapshot save halves its buffers under pressure

- A translation-cache file smaller than the arena the boot configured is no longer read into a heap
  arena (`core/trans_cache.c`): its arena pages are mapped `MAP_PRIVATE` over the front of one
  anonymous reservation of the configured size, and recording appends into the anonymous tail (or a
  hole a turn-over frees). A start costs no arena-sized read and no dirty footprint for pages never
  replayed, while the configured arena still has all of its room to record. Empty files still take
  the lazy zero-filled heap arena. `tests/test_trans_cache.c` loads a one-plan file into a 64 KB
  arena, checks the mapping and capacity, then records 40 more plans past the file's last mapped page
  into the anonymous tail and reads both the original and new plans back.
- Instant Resume's snapshot buffers are now sized from available memory (`host/snapshot.c`): the
  save path allocates two sets of 8 chunks of output plus stage (about 128 MB) and the restore path
  two sets of 8 compressed chunks (64 MB). When the app reports less than 1 GB available before
  jetsam, both paths use a batch of 4 instead, halving the buffers (64 MB save, 32 MB restore) at the
  cost of compressing and decompressing fewer chunks at once. Snapshot file format and chunking are
  unchanged.
- Verified here: `tests/test_trans_cache.c` 0 failures (gcc sandbox clock shim); `host/snapshot.c`
  was not compiled here (no Apple SDK in the sandbox) and neither change was booted in a guest.

### A translation-cache save no longer copies the live plans

- `hv_trans_cache_dump` streams each plan blob straight from the arena into the `.tmp` file instead
  of copying every live plan into a second allocation first (`core/trans_cache.c`): earlier a save
  doubled what the plans cost in `phys_footprint` right when the app was near its memory limit, and
  the background dump -- when iOS is most likely to kill -- was the moment jetsam took the process.
  A `saving` flag on `HvTransCache` (`core/trans_cache.h`) keeps recording and promotion off the
  arena while the blobs are copied; blocks translated during the save simply skip the arena (the
  JIT still runs them) and recording resumes as soon as the last blob is read, before the flush and
  rename. The dump keeps only the entry-order and per-entry file-offset arrays (a few bytes per
  entry) and the entry table keeps its order while blobs stay grouped by guest page and VA.
- Tests: `tests/test_trans_cache.c` checks that a plan added while `saving` is refused without
  touching the arena, that a successful dump and a failed dump (missing directory) both clear the
  flag, and that the streamed file loads back with both entries and plan words intact; 0 failures.
  Not booted in a guest.

### Every MacBook's own display identity, with no macOS-version gate
- The tall menu bar and Dynamic Island still went missing on some MacBook identities, or the
  wrong identity was written for them: `HV_GUEST_OS_MAJOR` gated `/product`'s display keys so
  macOS 27 wrote them for Mac17,13 alone, and every other model that did get them was given
  Mac17,13's seven keys (PROLED panel flags and all). Re-decoding the macOS 27.2 restore
  image's trees (`DeviceTree.j413ap` &c.) shows every notched model on 27 carries
  `partially-occluded-display = 1` beside the two artwork keys and none of the PROLED flags or
  the front-camera blob, so the OS gate is gone (`HV_GUEST_OS_MAJOR` unset from SessionView)
  and each model now writes only the keys its own real tree carries
  (`hv_platform_model_display_keys` in `devices/platform.c`, used by `host/dt_fixup.c`):
  every MacBook the artwork keys (`artwork-device-subtype`, `artwork-scale-factor = 2`, the
  13-inch Pro's 0 and the Neo's 1506 among them — `hv_platform_model_artwork` returns 0 for
  Mac14,7 now, as its tree does), every notched model `partially-occluded-display` as well,
  and Mac17,13 alone `has-round-cornered-mac-display`, `oled-display`,
  `supports-burnin-mitigation` and `front-cam-offset-from-center`. `tests/test_dt_fixup.c`
  checks each model's keys in place and inserted, and `tests/test_platform.c` the key masks
  and Mac14,7's artwork value.

### The overlay's unlock button wears Touch ID's fingerprint on a Touch ID device
- The button's symbol and label were fixed to `faceid` / "Face ID". The device's biometry
  kind is read once through `LAContext` (the same policy the prompt asks), and the button
  now shows `touchid` / "Touch ID" on a Touch ID device and keeps `faceid` / "Face ID"
  otherwise (`ios/Henge/SessionView.swift`).

### The session overlay has a Face ID button that types the Mac's saved password at any prompt
- A new tool button (`faceid`), shown in both the upright tool row and the floating pill
  whenever the Mac has a password saved in the Unlock card, asks for Face ID or Touch ID and,
  once it passes, types that password and Return at whatever prompt the Mac is showing — a
  lock screen, a password sheet in an app, or the login screen — through the same
  `Keys.typePrecisely` path as the automatic unlock, after waiting on the engine's own state
  for the Mac to run again from the system sheet's pause. A second tap while the prompt is up
  is ignored while the first runs (`ios/Henge/SessionView.swift`).
- The automatic unlock's post-authentication wait-and-type block moved to
  `typePasswordAfterSheet`, shared with the button, so both wait the same way on
  `henge_vm_state()`, settle for 400 ms, and type precisely
  (`ios/Henge/SessionView.swift`). The upright row tightens its spacing and side padding while
  the extra button is present so all of its tools still fit on a phone.

### The Touch Bar and the loupe wait for macOS to finish logging in, and the Face ID password types reliably
- The Touch Bar shelf (its waiting strip and its strip) was mounted as soon as `pastLoginScreen`
  turned true, and the biometric unlock set that two seconds after typing the password and
  Return — so it appeared, and the typing loupe stopped watching the login password box, while
  macOS was still logging in (or after a password the Mac rejected). The two-second timer is
  gone: the session's `atLoginScreen`/`loginCleared`/`pastLoginScreen` now follow only the
  engine's own process-list walks (three walks in a row without `SecurityAgent`, the login
  window closed), and the shelf is mounted only once `pastLoginScreen` is set
  (`ios/Henge/SessionView.swift`, `ios/Henge/TouchBar.swift`).
- Typing the password sometimes lost every key: after the Face ID sheet Henge goes inactive and
  the session pauses the Mac (`InstantResume.pause`), and runs it on as the sheet closes
  (`cameBack` on the same serial queue), but the unlock waited on the session's polled `state`
  and the app's active flag — which can both read ready before the pause has run or the continue
  has landed — and `henge_vm_key` silently drops every key while the engine is not in state 1.
  It now waits on `henge_vm_state()` directly, lets the resumed Mac settle for 400 ms, and types
  through a new `Keys.typePrecisely` (`ios/Henge/Input.swift`): each key waits for the engine to
  be running, is held briefly so its press and release reach the guest as two reports, and
  leaves a full gap before the next. `typeSlowly` keeps its timing for commands and autopilot.

### Larger TLB and walk cache, and group-0 ICC fast paths

- The software TLB is now 16 bits per table (65536 slots: 1 GB of 16 KB pages, up from 512 MB)
  with `HV_CPU_RET_TAB` moved past it (`core/cpu.h`), and the walk cache has 2048 sets of four
  ways per CPU (8192 entries, 512 KB, up from 1024 sets/256 KB) (`core/cpu.h`). The warm iPad
  profile in `henge.log` reported 61-193K/s EL1 TLB conflict misses and 91-177K/s walk-cache
  misses inserted into a full set at 512 MB/1024 sets; the extra capacity halves the slot and set
  aliasing at a cost of about 4.4 MB per CPU.
- `ICC_IAR0_EL1` and `ICC_EOIR0_EL1` now take the direct `hv_gic_fast_entry` path too
  (`core/translate.c`, `host/enter.S`, `core/gic_layout.h`): IAR0 checks the group-0 FIQ line
  before the routine, acknowledges only a group-0 best interrupt, records the group-0 stack
  entry and updates both lines; EOIR0 shares the end-of-interrupt logic. Non-spurious group-0
  acknowledges/EOIs no longer call the C helper.
- Tests: `test_devices` adds `p_icc_private0`, a 4096-iteration private group-0 ack/EOI loop
  through `ICC_IAR0_EL1`/`ICC_EOIR0_EL1` with 0 MRS helpers, 2 setup MSR helpers, exact INTID
  sum and clean FIQ/stack state, plus IAR0/EOIR0 private and shared-SPI scenarios, spurious
  line-down reads and stack group checks (`test_devices` 732 checks). The translation-cache
  format is now version 20 (`henge-trans-20`, `core/trans_cache.h`, `docs/trans-cache.md`).

### Code-page writes skip the walk, larger walk cache, and loaded cache keeps its configured entry table

- Writable pages that carry translated code now keep an `HV_TLB_WRITE_CODE` sentinel in their TLB
  `write_tag` instead of `HV_TLB_INVALID` (`core/cpu.h`, `core/mmu.c`, `core/memop.c`): the inline
  write check still misses (the sentinel is page `0x8080808080808000` minus `HV_TLB_ADJ`), while
  `hv_tlb_refill`, `hv_tlb_group_refill` and `hv_mmu_access` recognize it through `read_tag` and
  need no `walk_fill`/`tlb_fill`/`write_guard` while `code_pages` is still set. The next access
  after the code is dropped refreshes an ordinary tag; stash restore keeps the sentinel if the
  page is still code and converts and guards it otherwise; the slow-memory stats no longer count
  code-page writes as EL1 TLB conflicts (the latest log's 133K/s code-page writes matched its 136K/s
  EL1 conflict count).
- `hv_trans_cache_load_why` keeps the entry capacity the boot configured for its arena
  (`HV_TRANS_CACHE_MB / 512`, capped at `1 << 23`) when that is larger than the loaded file's
  count + count/8 + 256 (`core/trans_cache.c`, `docs/trans-cache.md`). The latest log's 1115470
  plans in 514.1 MB of a 1024 MB arena evicted 150778 plans at a time with half the arena unused
  because the loaded table stopped at 1.2M entries.
- The walk cache is raised from 2048 to 4096 sets of four ways (16384 entries, 1 MB per CPU;
  `HV_WC_BITS 12` in `core/cpu.h`), for the ~90K/s inserts that replaced a live way in a full set
  at `HV_WC_BITS 11`; the range TLBI page-by-page cutoff doubles from 32 MB to 64 MB (`core/mmu.c`,
  `docs/architecture.md`).
- Tests: `test_mmu` (353 checks) checks the sentinel on protect, that `hv_tlb_refill`,
  `hv_tlb_group_refill` and `hv_mmu_access` answer without fills, that a code-page store through
  the helper counts as a code-page write and not a TLB conflict, that clearing code restores the
  normal write tag, and that a process switch keeps the sentinel across a restore while the page is
  code, turns a restored writable entry into the sentinel when code arrived while stashed, and
  converts a sentinel back to an ordinary tag when code went while stashed. `test_trans_cache`
  checks loaded headroom and retention of a larger configured capacity. No translation-cache
  format change (`henge-trans-20`); the snapshot fingerprint follows `sizeof(HvCpu)`.

### The Touch Bar sits above the display upright, rises with the controls, and the upright display keeps the device's corner proportion
- In the upright window the Touch Bar's popup stood under the display, over the tool row and
  the trackpad, so the two overlapped. It now stands over the Mac's display's top edge — 10
  points clear of it, the same distance the tool row keeps below it — while the keyboard is
  closed (magnified, where the display fills the window, it stands above the floating pill
  instead); over the keyboard it stays where it was (`ios/Henge/SessionView.swift`,
  `ios/Henge/TouchBar.swift`).
- The shelf's view fills the window (its popup is placed inside with `.position`), so the old
  `.transition(.move(edge: .bottom))` moved that whole container by the window's height and
  the popup near the bottom only arrived as the travel ended. A `TouchBarRise` transition
  slides the popup itself up from below the window's bottom edge by its own distance from it,
  on the controls' own bring-up curve (`DeskMotion.toolsRise`), so the Touch Bar takes part
  in the slide instead of only the container below it
  (`ios/Henge/TouchBar.swift`, `ios/Henge/SessionView.swift`).
- Upright, the Mac's display floats inside the window, smaller than the device's screen, and
  the device's full corner radius read over-rounded there against the landscape display's
  corners. The upright display now scales that radius by its own height against the device's
  short side — the same proportion the landscape display wears — so the corners match at the
  smaller picture (`ios/Henge/SessionView.swift`).

### The app goes full screen while a Mac runs, and the home bar no longer leaves it on the first swipe
- The session view now hides the status bar on a phone as well as on an iPad (it used to be
  hidden only when zoomed or on iPad), keeps the home indicator hidden
  (`.persistentSystemOverlays(.hidden)`), and defers the bottom screen edge's system gestures
  (`.defersSystemGestures(on: .bottom)`). Swiping up from the bottom of the Mac's screen — its
  Dock, a window's lower edge — now only brings the home bar back instead of immediately
  sending Henge to the Home Screen and pausing the Mac; the second swipe leaves
  (`ios/Henge/SessionView.swift`).

### Details › Pointer can hide the Mac's cursor while finger touches are in use
- A new switch under Details › Pointer, "Hide cursor while touching" (`henge.cursor.hideTouch`,
  off by default), hides the guest pointer while finger touches drive it. An external mouse
  brings it back as soon as it moves, scrolls or clicks, and the next finger touch hides it
  again; toggling the switch redraws the pointer at once.
- The engine records the last pointer source in `HvReplay` (`devices/pvg_metal.m`, `cursor_touch`,
  `hv_pvg_metal_set_cursor_touch`): `devices/pvg_lite.c` forwards it and `host/vm.c` marks finger
  touches on the touch screen (`hv_vm_touch`) as touch input and external mouse moves, scrolls and
  scroll pairs as mouse input (`hv_vm_cursor_source`, `hv_vm_cursor_refresh`). The same gate now
  covers the direct cursor draw, the queued pointer redraw, the presenter's draw and both snapshot
  paths (so the Details backdrop and the home preview match the screen).
- The iOS side exposes `henge_vm_cursor_source`/`henge_vm_cursor_refresh` (`ios/Henge/Native/henge-vm.c`),
  marks mouse button presses in `ios/Henge/Hardware.swift` and native finger touches in
  `ios/Henge/NativeTouchSurface.swift`, and adds the setting itself (`ios/Henge/SessionView.swift`).

### The Turn On JIT button lands on the hero on the first frame, never sliding into it
- The button's palette curve was keyed on its `accent` and `accentLight` `Color`s themselves,
  and `Desk.accentLight` hands out a fresh dynamic `Color` on every evaluation: the value read
  as changed on every re-render of the page, so `.animation(_:value:)` fired the swap's curve
  and carried the button's own layout with it. At launch that caught the first, narrow layout
  pass — the button wrapped to two lines at the page's left edge — and the button grew and
  slid into its place on the hero as the JIT screen came up. The style now keys the curve on
  the palette resolved to its colours in the page's appearance (`DeskButtonPalette`), so the
  same light compares equal and only a real change (a Mac swap's blend, a newly recorded
  screen light) runs (`ios/Henge/Theme.swift`).

### The loupe stays at the login password box until macOS is past the login screen
- The loupe could slip back to the cursor rule (and vanish with the pointer above the screen's
  lower half) while the Mac was still at its login screen: it keyed only on `atLoginScreen`, which
  stays false until the login-screen latch or a lock event is seen, so during boot the latch had
  not landed yet. Its login mode is now `!pastLoginScreen || atLoginScreen` (`loginLoupe`): until
  the Mac is past the login screen — or while a re-lock has armed it — the loupe always shows and
  only reads the bottom-centre password box; the drag guards follow the same state
  (`ios/Henge/SessionView.swift`).

### The Touch Bar's waiting message only appears once macOS is past its login screen
- The waiting strip ("Waiting for Guest Tools…" / "Waiting for the Mac to draw its Touch Bar") showed
  from the moment the session view stood up, over the boot and login screens. The session now tracks
  `pastLoginScreen` — set when the engine's walks report the login screen gone, when the biometric
  unlock types the password, on a resumed Mac once the engine's latch stays clear past its walk, or
  at the desktop-time fallback for a Mac that logs in by itself — and the shelf only draws the
  waiting strip from then on (`ios/Henge/SessionView.swift`, `ios/Henge/TouchBar.swift`).

### GIC CPU interface fast paths: private, shared and SGI delivery without the C helper
- Non-spurious `ICC_IAR1_EL1` reads and `ICC_EOIR1_EL1` writes for private interrupts (SGIs and
  PPIs, INTIDs 0–31) and shared SPIs (INTID 32 and up) now call a direct arm64 routine
  (`hv_gic_fast_entry`, `host/enter.S`) from translated code instead of saving the block and
  entering the C helper (`core/translate.c`). The routine takes the GIC's spin lock with a bounded
  spin, acknowledges and end-of-interrupts against the fixed-offset GIC state, refreshes the
  per-CPU cached best shared SPI by scanning the shared state in assembly when a shared interrupt
  changes, recomputes both the IRQ and FIQ lines from private masks, cached shared SPIs and the
  enabled groups, handles a full priority stack and sets `exit_req` when an EOI raises an unmasked
  line or a multi-CPU line raises. A retargeted shared SPI deactivation, a missing HvCpu or a busy
  lock still returns the sentinel `~0` and takes the existing helper cold path
  (`OOL_MRS`/`OOL_MSR_JOIN`).
- `ICC_SGI1R_EL1` writes (`core/translate.c`) also call the routine: when every target CPU's group
  line is already asserted it latches the SGI without the helper and applies the same `irq_check`
  as the MSR path; a down line or missing target CPU falls back to the C helper.
- `HvGicCpu`'s private interrupt state is bitmask-per-field with fixed offsets in
  `core/gic_layout.h`, checked by static asserts in `devices/gicv3.c`; `HvGic` stores its runtime
  pointers after the lock before the snapshot region, and the shared SPI arrays have fixed offsets
  for the assembly refresh. The per-CPU best shared SPI cache (`spi_best`/`spi_best0`) is packed
  as `(priority << 16) | INTID` and refreshed under the GIC lock by both C and the direct routine.
  The GIC lock is now a small atomic spinlock shared with the assembly routine.
- Tests: `test_devices` adds `p_icc_private` (4096 private ack/EOI iterations: 0 MRS, 2 setup MSR
  helpers), `p_icc_sgi` (SGI delivery to an asserted line, then both private acks: 0 MRS, 2 setup
  MSRs), and `test_gic_fast_paths` covering priority ties, nested running priority, shared SPI
  ack/EOI and cache refresh (priority queue, level repend, IRM route, Aff0 clamp), group-0/FIQ
  line updates, PMR masking, EOImode=1, full priority stack, the EOI-raises-line `exit_req` path
  through a minimal guest IRQ vector, the SGI fallback, group-0 SGI latch delivery and the
  retargeted shared-SPI EOI fallback (`test_devices` 698 checks). The translation-cache format is
  now version 19 (`henge-trans-19`, `core/trans_cache.h`, `docs/trans-cache.md`).

### Hits on the workload after the warm-profile pass
- The workload test suite (`tests/test_workload.c`, `tests/workload_programs.S`) exercises the
  hot paths from the warm guest profile and checks both helper counts and exact results: `DC ZVA`
  over 16 code pages takes 16 SYS helpers (4096 before), unchanged `TTBR0_EL1`/`CNTV_TVAL_EL0`
  writes take no helpers, TLB-loaded `AT S1E1R`/`AT S1E1W` pairs take 0 SYS helpers, and the
  combined install mix reports 2 MSR and 8448 SYS helpers (16386/16512 before). These counts
  measure the inline fast paths directly, so they prove the helper-eliminating changes; timing
  numbers in the workload output vary per host.

### AT translations build PAR_EL1 inline from a TLB hit
- `AT S1E1R/S1E1W` and `AT S1E0R/S1E0W` at EL1 now take an inline fast path when the CPU's
  TLB already holds the page for the access and EL asked about: `PAR_EL1` is built from the TLB
  addend, the main RAM base/PA and the page's MAIR attribute, with no SYS helper call
  (`core/translate.c`, `translate_at`). Misses, pages outside the main RAM region and entries
  without the wanted access tag go through the helper via `OOL_SYS`.
- TLB fills and stash save/restore keep a per-slot MAIR attribute byte map
  (`core/mmu.c`, `core/machine.h`), and `HvCpu` carries its pointer plus the main RAM's host base,
  guest PA and size in the unused `0x5c8..0x5e8` padding (`core/cpu.h`, `core/machine.c`).
- Tests: `test_workload` adds `workload_at_hot` (32768 `AT S1E1R`/`AT S1E1W` pairs on a
  TLB-loaded page: 0 SYS helpers, with `PAR_EL1` checked) and its combined install mix now checks
  2 MSR / 8448 SYS helpers (16386 MSR / 16512 SYS before these fixes). The translation-cache format
  is now version 18 (`henge-trans-18`, `core/trans_cache.h`, `docs/trans-cache.md`).

### Warm-profile pass: same-value TTBR0 writes, inline timer writes and cheaper TLBI/GIC helpers
- `TTBR0_EL1` writes now compare inline first and stay in the block when the value is unchanged, as
  `TTBR1_EL1` writes already did (`core/translate.c`, `translate_msr_if_changed`). A changed
  `TTBR0_EL1` still calls the helper, now through a new cold `OOL_MSR_BRANCH` path that keeps the
  chainable exit the generic MSR path had, so process switches keep their chained resume.
- `CNTV_TVAL_EL0` writes at EL1 take an inline fast path (`translate_timer_tval_write`): when the
  timer is disabled or masked, or is enabled and neither the old nor the new deadline has been
  reached and the new deadline is not earlier, the write updates `cntv_cval` without the helper;
  the PPI line cannot change and `cpu->timer_due` stays a valid earlier bound for the dispatcher.
  Expired re-arms, earlier deadlines and a missing commpage counter still go through the helper,
  which updates the GIC line and `timer_due`.
- TLBI cost reductions for the hot single-page `VALE1IS` path: each stash's page filter moved out
  of `HvTlbStash` into a separate per-CPU array (`core/machine.h`, `core/mmu.c`), so the TLBI loop
  reads compact stash headers without pulling in filter lines; remote single-page and range drops
  now write only the TLB tags that are set instead of storing every tag unconditionally, avoiding
  dirtying a target CPU's TLB line when the page was not there.
- GIC helpers for the non-spurious `ICC_IAR1_EL1`/`ICC_EOIR1_EL1` paths now dispatch ICC registers
  before the switch (and before `mach_absolute_time` in `read_reg`), and SGI delivery skips
  recomputing a target's line when its line is already up (`core/sysreg.c`, `devices/gicv3.c`).
- Tests: `test_exc`'s inline sysreg program now also writes `TTBR0_EL1` unchanged and still sees
  only the two slow MSR traps; `test_devices` adds `p_timer_tval`, which checks the disabled and
  deadline-extending TVAL writes take no helper while the expired re-arm does, and verifies the
  resulting `CNTV_CVAL` values. Added `test_workload` (`tests/workload_programs.S`), which
  simulates the real install-profile kernel work and reports time and helper counts; the AT pass
  above extends it with TLB-hit AT checks and the final mix counts. The translation-cache format
  became version 17 (`henge-trans-17`) for this pass, and version 18 with the AT pass.

### DC ZVA clears a code page's translations once, and stashed pages are filtered
- The warm-boot profile put `DC ZVA` among the busiest helper sites, mostly on pages marked as
  carrying translated code: after the first block the page's write tag stayed invalid, so every
  64-byte block of a page-wide zeroing took the slow path. The new `hv_vmem_zero64`
  (`core/memop.c`, `core/memop.h`, `core/sysreg.c`) drops a code page's translations before the
  first block, clearing its code flag and mask; the rewalk then refills a valid write tag, and the
  remaining blocks run on the inline DC ZVA path. Normal writes still use `hv_vmem_xfer`, and stats
  keep counting the access as a code-page write.
- Single-page TLBIs now test a two-bit page Bloom filter in each `HvTlbStash`
  (`core/machine.h`, `core/mmu.c`) before scanning up to 1024 saved entries. The filter is rebuilt
  with the saved entries; a false positive only costs a scan, and a cleared entry leaves its bits
  behind harmlessly. Range drops still make one pass over the stash.
- Tests: `test_mmu` checks DC ZVA on a code page (zeroed block, cleared code flag and mask, refilled
  write tag) and the stash filter (an absent page leaves the stash alone, stashed read/write and
  exec entries are each dropped by their page's TLBI). These two changes left the emitter untouched.

### The Touch Bar decodes its frames off the main thread, and swaps them without motion
- The lagging Touch Bar was not animating between frames — its picture always swapped plain —
  but every frame was taken on the main actor: the bytes copied, a helper JPEG decoded and the
  panel's pixels prepared for display synchronously before publishing, while a 100 ms poll ran
  beside the frame sink. Frames are now decoded off the main actor (newest pending wins, one
  decode at a time), the byte buffer is taken without a second copy, and the strip's image
  carries a no-animation transaction so a frame landing during the session's chrome animations
  never fades or moves (`ios/Henge/TouchBar.swift`).

### The Touch Bar's esc key is as tall as the strip beside it, with the glass's corner radius
- The esc key was drawn at the glass picture's height without the popup's padding, so it
  sat shorter than the Touch Bar next to it. It is now as tall as the glass popup itself and
  takes the same corner radius (scaled down for short strips), matching the MacBook Pro's
  cap (`ios/Henge/TouchBar.swift`).
- The "esc" label sits at the cap's left edge with a padding, as the MacBook Pro's key prints
  it, instead of centred in the cap (`ios/Henge/TouchBar.swift`).

### /product's display identity is inserted again, and only the guest's macOS decides which models get it
- The tall menu bar and Dynamic Island keys stopped reaching the guest: c4303c8 took the
  finished-tree `/product` insert out whole, blaming the `b52410ccdddf740:497` iBootStage1
  panic — but 6cb12d4 later proved that panic is the guest's RAM size (2 GB or less), and the
  same panic had already been mislaid on the walk cache once. With the insert gone, the keys
  were written only where the tree already carries the slots, and the VM firmware's tree
  carries none, so macOS 27 drew the generic menu bar (Sequoia's own reads kept working where
  they did). The insert is back in `host/dt_fixup.c`: on the finished tree `boot_args` names
  (`grow_final_only`, the timing the tall bar worked at), occlusion key first, the grow slack
  cap back to 368 bytes, and `tests/test_dt_fixup.c` expects the keys again — a boot log
  should say `hengevm: device tree: /product gains partially-occluded-display`.
- macOS 27 shows the tall menu bar and island for Mac17,13's panel alone; every other notched
  model's keys it ignores, while Sequoia honours them all. The app now tells the engine the
  guest's macOS major (`HV_GUEST_OS_MAJOR`, set from the Mac's osName in SessionView beside
  `HV_DISPLAY_LEGACY`), and `hv_dt_fixup_start` writes Mac17,13's keys whatever the guest runs
  and every other notched model's only on Sequoia (15). No env var — the tests and the
  command-line tool — keeps the old every-model behaviour (`host/dt_fixup.c`,
  `ios/Henge/SessionView.swift`).

### Profile-driven inlining: EL0 DAIF and spurious GIC CPU-interface accesses
- The first real guest boot's `HV_STATS` `reg_sites` profile put `MRS DAIF`, `MSR DAIF`,
  `DAIFSet`/`DAIFClr` at EL0 and `ICC_IAR1_EL1`/`ICC_EOIR1_EL1` among the busiest helper calls.
  EL0 DAIF accesses are now translated inline like the EL1 ones (`core/translate.c`,
  `translate_sysreg_inline` and `translate_msr_inline`): the emitted code checks `SCTLR_EL1.UMA`
  at run time and branches to the helper only when it is clear, which leaves the undefined-instruction
  trap exactly as before. `ICC_IAR1_EL1` reads take the same lock-free spurious path as
  `icc_read` when this CPU's IRQ line is clear, and `ICC_EOIR1_EL1` writes skip the helper when the
  value is the spurious 1023, which touches no GIC state. Non-spurious accesses still call the
  helper.
- Tests: `test_exc` covers `MRS DAIF`, `MSR DAIF`, `DAIFSet` and `DAIFClr` at EL0 with UMA set
  (and checks that no helper is called), plus the UMA-clear UNDEF trap; `test_devices` covers both
  spurious ICC fast paths with zero helper calls, and the existing timer IRQ handler still takes
  the non-spurious helper path.
- The translation-cache format is now version 16 (`henge-trans-16`) for these emitter changes;
  `core/trans_cache.h`, `docs/trans-cache.md`.

### Groups refill their TLB range; a permanent miss runs a plain block
- A grouped access's whole-range TLB miss no longer branches to a duplicated cold copy of the
  group's instructions whose memory accesses each called `hv_mem_emulate`. The cold path calls the
  new `HV_OP_GROUP` helper with the group's first guest PC, base+lo and packed length/table/store
  parameters (`core/translate.c`, `emit_ool`; `core/translate.h`; `core/dispatch.c`). The helper
  (`hv_tlb_group_refill`, `core/mmu.c`) walks and fills the page for the range and returns success
  only when the hot whole-range check now passes, so the block retries the check and runs its
  normal fast path; a permanent miss (page-crossing range, fault, device, or tags the fast check
  cannot use) leaves to the dispatcher at the group's first guest PC with a one-shot
  `HvCpu.nogroup_once` flag. The dispatcher skips the front cache, replay and revive for that
  entry, translates one plain block, marks its `HvBlock.maker` with `HV_MAKER_NOGROUP` and puts it
  at the head of the hash and front cache, so an older grouped block at that PC cannot loop.
  `emit_group_copies` and `Emit.fallback` are gone, as is the overlapping-group `end` scan.
- Density (`build/density`, `HV_SUPERBLOCKS=1 HV_GROUPS=1`) now with all the translation changes
  in this series: `/usr/lib/dyld` 8.43 → 7.54 words per guest instruction (cold 3.25 → 2.62, pool
  1.09 → 0.87, groups 0.83 → 0.25), `/bin/ls` 8.30 → 7.90, `/bin/zsh` 8.75 → 8.22.
- The cold indirect-branch exit and return-miss tails branch through shared `_hv_ijc_exit_thunk` and
  `_hv_ijc_raw_thunk` entries (`host/enter.S`, reached through new `HvCpu` fields at 0x5b8/0x5c0),
  dropping two host words from each site (`put_ijc_jump`'s exit path and `put_return`'s miss path).
- The translation-cache format is now version 15 (`henge-trans-15`) for the group helper and shared
  cold tails; `core/trans_cache.h`, `docs/trans-cache.md`.

### Per-block and per-slot metadata compaction for the 1.3 GB cache
- `HvBlock` is 64 bytes instead of 72: its `uint64_t pg` field is gone and `hv_block_pg` derives
  the page index from `ram`/`pa` (`core/machine.h`, `core/dispatch.c`, `core/translate.c`).
- `slot_target` stores each target's canonical 48-bit guest VA in 6 bytes instead of 8
  (`core/machine.h`; `hv_chain_thunk` in `host/enter.S` loads the low word and high half and
  sign-extends it).
- `slots` stores 32-bit JIT word offsets (`hv_slot_enc`/`hv_slot_dec`) instead of 64-bit host
  pointers, with `m->jit.base` mirrored into the fixed-layout `HvCpu.jit_base` at 0x5b0 for the
  chain thunk (`core/cpu.h`, `core/machine.h`, `core/machine.c`, `core/dispatch.c`,
  `core/translate.c`, `host/enter.S`, tests and `host/vm.c` diagnostics).
- `slot_xpa` is a 32-bit page-list entry (RAM region index and page number) instead of a 64-bit
  physical address (`hv_xpa_enc`, `core/machine.h`; `core/dispatch.c`, `core/translate.c`).
- `HvCpu` uses the old padding for `nogroup_once` (0x5a8) and `jit_base` (0x5b0); `hv_chain_thunk`
  entries are 64 bytes (`HV_CHAIN_ENTRY_SHIFT` 6) to fit the slot decode, and the chunk trampoline
  shifts by that constant. The incoming-slot bitmaps are unchanged; sizing that reduction waits
  for touched-RSS numbers from a real 1.3/1.5 GB run.
- Verified on the build Mac: `test_jit`, `test_mem`, `test_mmu`, `test_trans_cache`,
  `test_devices`, `test_exc`, `test_bench`, `test_jit_region`, `test_operands`, `test_classify`
  pass, including `test_jit`/`test_mem` under `HV_K2=1`, `HV_NO_RAS=1`, `HV_SUPERBLOCKS=1`,
  `HV_GROUPS=1` and `HV_MOVIMM=1`; `host/vm.c` compiles and `make ios-sim-lib IOS_STUBS=1 -j4`
  builds. Not booted in a macOS guest yet.

### Inline CLREX, dropped NOP/BTI hints and fused ADR/ADRP+ADD addresses
- `CLREX` no longer calls the helper: it emits `movn x6, #0` and
  `str x6, [x28, #excl_addr]`, the two host words `translate_excl` already used (`core/translate.c`,
  `translate_one`). Host x6 is scratch and no flags change.
- `NOP` and `BTI` hints emit no host word: they have no guest state effect, while the block still
  advances past them and keeps their bytes in its hash and size (`translate_one`, COPY case). The
  three measured binaries have few of them (`/usr/lib/dyld` 28 NOPs and 6 BTIs, `/bin/ls` and
  `/bin/zsh` none), so the win there is small.
- An `ADR`/`ADRP Xd` followed by `ADD Xd, Xd, #imm{, lsl #12}` (64-bit, S=0, same Rd, Rd != 31) is
  emitted once as the final address with `put_const_kind`/`POD_PC` (`translate_emit`). No exception
  or exit can observe the intermediate value; pairs that cross a block boundary or a stop PC stay
  unfolded, and `--stats` counts both guest instructions. The build Mac's `/usr/lib/dyld` has 5263
  such pairs, `/bin/ls` 210 and `/bin/zsh` 6934, accounting for nearly all of the density change.
- Density of that change before the group rework: `build/density` with
  `HV_SUPERBLOCKS=1 HV_GROUPS=1` gave `/usr/lib/dyld` 8.43 → 8.40, `/bin/ls` 8.30 → 8.26 and
  `/bin/zsh` 8.75 → 8.72 words per guest instruction. Together with the group change above the
  total now stands at 7.54 / 7.90 / 8.22.
- Tests: `test_jit` (the pcrel program exercises both folded forms, a stolen Rd, NOP and BTI),
  `test_mem`, `test_mmu`, `test_trans_cache`, `test_devices`, `test_exc`, `test_bench`,
  `test_jit_region`, `test_operands` and `test_classify` pass on the build Mac, including
  `test_jit`/`test_mem` under `HV_K2=1`, `HV_NO_RAS=1`, `HV_SUPERBLOCKS=1`, `HV_GROUPS=1` and
  `HV_MOVIMM=1`; `make ios-sim-lib IOS_STUBS=1 -j4` builds. Not booted in a macOS guest yet.

### The Details page's readings roll only once the page has landed
- The rows' numbers took the number swap while the page was still arriving — the details
  refresh the frame it opens and tick every second — so the figures danced under the
  arrival spring before the page settled. `SettingsValueRow` now takes a `rolls` flag
  (off: an identity content transition, no glide), and the Details page passes
  `detailsSettled`, set 0.45 s after it opens — just past `DeskMotion.arrive`'s 0.42 s
  spring — and cleared as it closes (`ios/Henge/Theme.swift`, `ios/Henge/SessionView.swift`).

### The Details page blurs the booted Mac again, starting black and never showing the home preview
- The Details backdrop had gone back to two materials over the live session, which sample nothing
  of the engine's Metal layer and so left the page black. It now blurs a captured frame of the
  guest framebuffer (blur 40, the status screens' radius) under the two thin materials and the
  wash, re-captured once a second while the page is open; the page starts pitch black until the
  first capture, and the saved home preview is never used (`ios/Henge/SessionView.swift`).

### A 1.3 GB code cache choice
- The code cache picker gains 1.3 GB (`1331 MB`, between 1 GB and 1.5 GB) in
  `ios/Henge/SettingsView.swift` and `JITBootstrap.swift`. The 1.5 GB option was still being
  killed by iOS jetsam; with the density below, 1.3 GB now holds about as much translated code as
  1.5 GB did before (`1.3 × 9.78 / 8.43 ≈ 1.51`), so it fits the same working set in 200 MB less
  JIT memory.

### Exit stubs are three words, through a shared trampoline at each 1 MB chunk
- A chainable exit's cold stub was seven or eight words: `adr x7, data`, the chain thunk load, an
  optional predictor offset, `br x15`, and four inline data words holding the host address of the
  slot and the target guest VA. It is now three words — `str x30`, `bl` to a six-word trampoline
  written once at the start of every 1 MB chunk, and a 32-bit slot number (`core/translate.c`,
  `chunk_take`/`put_branch_exit`). Placement patches the `bl` to the chunk's trampoline and writes
  the slot number plus the target guest VA into a new per-slot `m->slot_target` side array
  (`HvMachine`, `core/machine.h`, `core/machine.c`; calloc'd like the other slot arrays, so pages
  cost only for slots used). The trampoline loads the slot number into x7, picks one of the chain
  thunk's 16 entries from its low four bits (so exits still spread across indirect branches) and
  jumps to `hv_chain_thunk` (`host/enter.S`); the thunk restores guest x30 from the stub's save
  before jumping to a chained block or leaving for the dispatcher. The stub carries no host or
  guest addresses, so a replayed plan needs only its slot number and `bl` offset filled in;
  `slot_target` is cleared with the slot when a translation is discarded or a slot is handed out
  again.
- `HvCpu` gains two fixed-layout pointers (`slots_base`, `targets_base` at 0x598 and 0x5a0, carved
  from `cnt_pad`) set by `hv_cpu_reset_index`, so the thunk needs one load for each array.

### Exit and helper pool records pack a 48-bit guest address into one pool entry
- Exit site data (`put_site_data`: the indirect-branch and return miss sites) was two pool entries,
  `{flags, pc}`, and an xjump site was two entries, `{flags|check, target}`. Both are now one
  64-bit entry: the canonical guest address (HengeVM guests are 48-bit canonical) in the low 48
  bits and flags/check in the top 16 (`POD_PC48`, `HV_TC_POOL_PC48`); `hv_ijc_thunk`,
  `hv_xjump_thunk`, `hv_ijc_resolve` callers and the translator shift/sign-extend them. On a
  trans-cache replay only the low 48 bits slide (`use_plan`), leaving the flags as written.
  `put_xjump`'s inline fallback stores the same packed word.
- `HvHelperInfo` is no longer 16 bytes in the pool. `put_helper` writes one compact 64-bit record
  (low 48 bits: instruction guest PC; bits 48..51: the helper op) and places the guest
  instruction word inline right after the `blr`; `hv_helper_entry` reads that word through x30,
  passes it to `hv_helper(cpu, record, insn)` (new signature in `core/dispatch.c`), and returns
  past it. A TLB-refill slow path sets bit 63 of the record with compressed flags in bits 52..57
  (`hv_tlb_refill`'s flags are bit 0 write, bits 2..1 table, bits 5..3 log2(bytes)) and the retry
  distance in bits 58..62; `hv_helper_thunk` tests bit 63 without touching NZCV, extracts the
  fields and resumes at the inline word minus that distance. `put_helper_refill` leaves the record
  plain when the distance or flags do not fit.
- `put_lit_kind` deduplicates literal pool entries within a block (a 256-entry direct-mapped cache
  stamped per block), so identical constants, guest addresses, exec keys and host pointers share
  one entry and one `ldr` literal (and one plan entry in the translation cache).
- The translation-cache format is now version 13 (`henge-trans-13`) for the new stub/record shapes;
  `record_plan` avoids caching plans with the compatibility helper by its new `POD_HELPER` kind.
- Measured with `build/density` (`HV_SUPERBLOCKS=1 HV_GROUPS=1`): `/usr/lib/dyld` 9.78 → 8.43
  words per guest instruction (pool 1.93 → 1.09, exit stubs 0.74 → 0.36), `/bin/ls` 9.82 → 8.30,
  `/bin/zsh` 10.32 → 8.75; the same build is 31% below the pre-compaction 12.24 on dyld.
  Verified on the build Mac: `test_jit`, `test_mem`, `test_mmu`, `test_trans_cache`,
  `test_devices`, `test_exc`, `test_bench`, `test_jit_region`, `test_operands`, `test_classify` all
  pass, including `test_jit`/`test_mem` under `HV_K2=1`, `HV_NO_RAS=1`, `HV_SUPERBLOCKS=1` and
  `HV_GROUPS=1`; the simulator engine library builds (`make ios-sim-lib IOS_STUBS=1`). Not booted
  in a macOS guest yet.

### The Details page's backdrop is two materials again, with no saved picture in it, and its edge is the wash
- The saved preview is out of the backdrop for good: the home hero's picture is not the
  running Mac's look, and where the materials have nothing to sample the page starts out
  black. The backdrop is two materials over the live session under the wash
  (`ios/Henge/SessionView.swift`) — the second material back, for the depth of blur the
  page reads through.
- The page's top edge is the wash gradient again, in the wash's own depths
  (`ios/Henge/Theme.swift`): the material edge tried for it read as white over the dark
  backdrop, where the tint gradient follows the page's tone.

### The home page's first frames sit where they belong, through the JIT screen and all
- The home page's top spacing hung on a measured inset that started at zero and only
  filled once the root's layout reader had run: the first frames of a launch — the JIT
  attach screen's — laid the content, the Start button with it, the status inset too
  high, and it settled into place during the screen. The page now reads the key
  window's own inset while the measurement is still unset, so the first frame is laid
  out where it belongs and nothing settles into anything
  (`ios/Henge/HomeView.swift`).

### The JIT walkthrough stops breathing the home page under it, and the settings figures roll
- The root's page blur keyed on the coordinator's busy — which runs the setup
  walkthrough's steps too — so the page under the sheet blurred and unblurred with
  every step, the Start button breathing in and out of focus. The root's screen stands
  down while the walkthrough is up now; the sheet's own overlay covers that
  (`ios/Henge/HengeApp.swift`).
- Machine settings' Memory and Processors figures roll to their next values on the
  number swap the rest of the UI's figures take (`ios/Henge/MacSettingsView.swift`).

### A changed surface's pages get a new buffer, and pause skips a cached mapping whose pages moved
- Sequoia on bca97ba panicked in `arm_clear_fast_fault` (`pmap.c`): the two passes counted 81 and
  82 updated mappings. The preceding EL0 PC `ffc78434ffc68434` looks like two adjacent BGRA pixels.
  The last pause reported 19 GPU-only objects copied. The pool was on, but the log never reached the
  2000-exec counters. Neither a pool hit nor the source of the corruption is established.
- A surface's buffer was re-used or re-mapped while the Metal buffer still stood over its old pages.
  Metal can pin the pages a buffer was made over, so `vm_remap` changes the CPU alias, not what the GPU
  reads or writes. Two paths did it anyway: a pool take matched only by shape and `vm_remap`ed the
  taken buffer's pages when the page list differed, and `refresh_surface_list` `vm_remap`ed a live
  surface when its descriptor named different pages.
- A pool take now requires the page list to match as well; a different list leaves the entry in the
  pool and the surface gets a fresh mapping and buffer. A surface whose descriptor's shape, plane
  layout or pages changed is retired instead: views and textures over it get a fresh buffer on next
  lookup, and `currentSurface:` and the exec resource loop check before drawing. One bad page remap
  now fails the fresh surface build instead of zero-filling a page under a live buffer. The old
  private zero page for a re-mapped buffer is gone with those remaps.
- Pause (`hv_pvg_metal_quiesce`) used to write every GPU-only object back to whatever task pages its
  cache had. It now skips any object whose cached task entry, page list, surface, or buffer generation
  no longer matches, and the quiesce line says `N skipped` beside `N copied`. Write-backs in exec
  check the surface and mapped buffer first too.
- Verified on the build Mac: `build/test_pvg_surface` 32 checks, `build/test_pvg_mapper` 51,
  `build/test_devices` 546, all 0 failures; `make ios-sim-lib IOS_STUBS=1` and simulator
  `xcodebuild` of Henge both succeed (`devices/pvg_metal.m` has the same four pre-existing
  shadow-ivar warnings). Metal replay was unavailable for the lifecycle test. Not booted in Sequoia.

### The window's top inset is read from the layout, so Home's top spacing is where it was
- Home's top padding is the window's top safe inset plus the page height, against a
  scroll view that ignores the container's top — and the inset it padded by was read once
  from a scene's first window. That read could land before the safe area had settled, or
  on the wrong window (the external display's own), and a zero there is the status bar's
  height the page's top spacing loses. It is read from the root's own layout now, and
  stays current (`ios/Henge/HengeApp.swift`).

### The Screen card's resolution size sits under its picker, and the Display identity note says what it writes
- The Mac's resolution (2420 × 1668 and its like) is its own line under the resolution
  picker, where the choice it describes is made; the costs of Retina and Performance and
  the applies-when stay under the toggles (`ios/Henge/MacSettingsView.swift`).
- The Display identity note says what it writes — the notched panel's /product flags —
  and what it is for, the taller menu bar and Dynamic Island. The off-state clause, the
  "unchanged either way" aside and the second applies-when are gone.

### A pooled take's host surface is no longer this guest memory's by shape alone
- With `HV_PVG_SURFACE_POOL=1` surfaces came up corrupted now and then — a wallpaper tile, a
  button, above all the system Touch Bar's strip — and stayed wrong. The pool matches a take by
  shape only (length, page count, first byte, row, width, height, fourcc, planar), by design: the
  next snapshot of a window at its size takes the mapping whatever memory it stands for. But the
  take then registered the parked surface's host IOSurface under the new surface's key, and its
  plane hashes, unconditionally (`devices/pvg_metal.m`'s take path). Two things make that surface
  not this guest memory's:
  - While an entry sat parked, the table could gain another mapping's host surface for the same
    guest memory (`newIOSurface` makes one when the views cannot sit on the pages): the mappings
    that share the table's read it, and registering the pool's over it left them reading a
    surface nothing writes any more — the stale tile, the strip that stops changing — and the
    entry's uses count was clobbered with it.
  - The parked surface's descriptor may lay its planes differently at the same shape; a copy
    against the wrong layout puts a plane's rows in another plane's place.
- A take now refuses the parked surface's host IOSurface when the parked plane layout differs
  from the new descriptor's (the entry carries it: `HvSurfacePoolEntry.plane_count`,
  `plane_from`, `plane_row`, `plane_h`, taken in `parkSurface`), and when the table already holds
  a live surface under the new key it takes the table's instead — its hashes and uses count with
  it, as `newIOSurface`'s share does — and lets the pool's go. Both say so in the log, a few
  times: `the pooled host surface is not this guest memory's`. The take-path comment that said a
  page the new list cannot take leaves the old one's said the opposite of the code, which gives
  such a page the zero page; the comment now says what the code does.
- Verified on the build Mac: `build/test_devices` reports 546 checks, 0 failures, and the iOS
  objects of `devices/pvg_metal.m` compile with the four pre-existing shadow-ivar warnings and
  no new ones. Not booted in a guest: the next log with a corruption in it says whether a take
  refused a surface, and the surface lines name the fourcc and plane count of what corrupted.

### The balloon test reads back what MADV_FREE_REUSABLE does not promise
- `build/test_devices` had begun failing three checks of the balloon's give-back — a page's end
  and a third page still reading the fill pattern — after runs of the same tree had passed them.
  The give-back of anonymous RAM marks pages `MADV_FREE_REUSABLE` (`devices/virtio_balloon.c`),
  whose pages keep their bytes until the kernel reclaims them: that is the point of the call,
  and a read back says nothing about whether it happened. Only the file-backed path
  (`F_PUNCHHOLE`, then `MS_INVALIDATE`) promises zeros to a read. The three zero-read checks are
  conditional on `ram_fd >= 0` now, as the first one already was, so the test asserts what each
  path promises (`tests/test_devices.c`).
- Verified on the build Mac: `build/test_devices` reports 546 checks, 0 failures, stably across
  three runs.

### More of the UI's numbers take the roll the install percent has
- The settings rows' values — the Details page's ticking readings above all (running
  time, translated code, network, CPUs on) and Machine settings' memory lines — cut to
  their next value; they now roll the way the install percent and the fact tiles do,
  and so do the Details' slider readings (brightness, scroll speed) while they are
  dragged. Reduce Motion swaps them as before (`SettingsValueRow` in
  `ios/Henge/Theme.swift`, `ios/Henge/SessionView.swift`).

### The loupe's second drag slides from where the piece is, and its black frames stand down
- A drag inside the loupe set the slide from the gesture's absolute translation,
  discarding the pan the piece already had — a second drag jumped the piece back toward
  its place instead of continuing. Each drag now slides from the pan it began with,
  held by the gesture state and dropped with the finger; the double tap's return stays
  the way home (`ios/Henge/SessionView.swift`).
- The loupe's capture occasionally succeeded on the GPU's surface mid-change and came
  back black through and through — only failed captures were guarded. A black capture
  after a lit one is held as the surface changing and the last picture stands; the
  loupe never goes black (`ios/Henge/SessionView.swift`, `MacPreview.isBlack` in
  `ios/Henge/Theme.swift`).

### Opening or leaving a pushed page no longer shifts the home page under the transition
- The navigation bar a pushed page carries lives in the same stack, and its safe-area
  inset reached the home page's scroll: the bar appearing and leaving with Machine
  settings shifted the home page's content — the Start button with it — on the bar's
  timing, after everything else had settled. The home page now pins its top against the
  window's constant safe inset, measured by the root outside the stacks, and ignores the
  container's shifting one: every rest place is where it was, and a push moves nothing
  here (`ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).

### The Details page's backdrop keeps one material, and its top edge is the page's own look
- The backdrop's second thin material is gone (`ios/Henge/SessionView.swift`): two over
  the live session washed everything grey.
- The page's top edge is the page's own background fading now, not a black band
  (`ios/Henge/Theme.swift`): a page whose background is a material over what is behind it
  passes `DeskPageEdge`'s new `material` and the edge is the same material on the same
  ramp — at its top it blurs what is behind, the wash included, so it reads as the page
  there, and it fades into it below. The pushed pages keep their tint gradient: their
  background is a flat colour, and the gradient was seamless there.

### The code-cache ring keeps hot segments again, with the moved segment's epoch bumped
- `hv_jit_evict_next` had been returned to FIFO after the LRU swap's guest panics: it took the oldest segment
  even when the guest was running in it, so a 1 GB cache churned the hot kernel working set every lap while
  1.8 GB could hold it. The shortest fix for 1 GB is to keep what is actually used, not just what is newest.
- The LRU selection is back (`host/jit_region.c`), and the bug in 9991908's swap is fixed at its source:
  when the oldest slot's segment is hot and trades places with a colder segment, **both** segments' epochs
  are bumped. The moved live segment's cached chunk in a CPU is now let go before the ring can come round to
  it and hand its bytes to the writer (previously only the evicted segment was bumped, leaving a CPU writing
  into the moved segment after it was separated from its ring slot). Its use mark is kept, so it is still
  treated as hot on the next turn. Ties and never-used segments still fall back to FIFO (the oldest).
- `tests/test_jit.c`'s `test_evict_uses` checks the coldest segment is selected, both swapped epochs move, the
  hot segment keeps its use mark, the writer receives the cold segment's memory, and reset restores identity.
  `test_evict_skips_spares` covers a ring with spare slots ahead of the writer and the segment being filled:
  the LRU scan considers only kept slots, never the spares or the current slot (the bug that still crashed
  macOS 27 and Sequoia: a live segment could be moved into a spare slot and then refilled without eviction).
- Verified on the build Mac: `build/test_jit_region`, `build/test_jit` (12 programs x 2 seeds, 0 failures,
  ring evictions with moved segments), `build/test_mem`, `build/test_mmu`, `build/test_trans_cache`,
  `build/test_devices` all pass. Not booted in a guest: the next 1 GB macOS 27 run's `moved` count and
  eviction/drop rates are the measurement.

### Indirect-branch and return miss tails are one shared thunk
- Every unresolved BR/BLR/RET block carried its own full indirect-branch cache lookup and dispatcher-exit
  tail in the JIT region, and every RET miss inlined that lookup a second time inside its return-table miss
  stub. These tails (about 1.7 words per guest instruction in the old density figures) now call the shared
  `hv_ijc_thunk` in `host/enter.S`, which checks way 1, calls `hv_ijc_resolve` and either jumps to the target
  block or exits to the dispatcher with the target VA and miss site. Each site keeps only a compact
  data-and-jump stub (4 words for an indirect miss; 6 for the exit_req path and raw-VA returns), with
  `{flags, pc}` in the existing literal pool (POD_PC slides on replay).
- `put_return`'s miss path enters the same thunk in raw-VA mode instead of emitting `put_ijc_jump` inline;
  the old thunk's "return after flags" contract is gone. The thunk uses no flag-setting instruction before
  saving guest NZCV, so the guest flags carried across a branch stay intact.
- Measured with `build/density` (`HV_SUPERBLOCKS=1 HV_GROUPS=1`): `/usr/lib/dyld` 10.34 → 9.78 words per
  guest instruction (and 12.24 before the group-copy compaction, 20.1% below the original), `/bin/ls`
  10.11 → 9.82, `/bin/zsh` 10.60 → 10.32. `test_jit` passes also under `HV_K2=1` and `HV_NO_RAS=1`.

### Grouped accesses' fallback copies use the memory helper instead of duplicating every slow path
- Each grouped access range emitted a plain fallback copy with another full inline TLB check and its own
  out-of-line refill/fault path for every load and store in the range. The copy only runs when the group's
  whole-range TLB check missed (page boundary, fault, cross-page access), so its memory instructions now
  call `hv_mem_emulate` directly through `put_helper`. On `/usr/lib/dyld` with superblocks and groups on,
  group copies shrink from 1.62 to 0.69 words per guest instruction and total emitted code from 12.24 to
  10.34 words per instruction (15.5% smaller); `/bin/ls` goes from 10.99 to 10.11, `/bin/zsh` to 10.60.

### The JIT ring uses 8 MiB segments (up to 64), so a 512 MB cache can keep its hot set
- The ring's default was 64 MiB segments (8 segments for a 512 MB region, 16 for 1 GB, capped at 64). The LRU can
  only evict a whole segment, so with a small cache hot kernel blocks and cold blocks shared the same 64 MiB
  eviction buckets: a 512 MB run dropped 3M blocks in 160 s and spent most of its time re-translating.
- `hv_jit_default_segs` now targets 8 MiB segments, floored at 8 and capped at the ring's 64 slots: 512 MB gets
  64 segments, 1 GB gets 64 × 16 MiB, 1.8 GB gets 64 × ~28 MiB. Each turn-over is smaller and the LRU decides
  at 8 MiB granularity instead of 64 MiB.
- Moving a live hot segment to another slot no longer bumps its epoch. The segment stays live at the same
  addresses, so CPUs' cached 1 MB chunks remain valid; its epoch is bumped when the ring actually reaches it
  for eviction. This stops a moved segment from abandoning partially used chunks and losing capacity.
- The ring's use marks are real recency stamps now (`HvJitRegion.use_clock`), not one-per-eviction generation
  bits. With 64 segments a single eviction interval could touch every kept segment and make them all tie, so
  the LRU fell back to FIFO; now the least recently used segment is chosen by actual order. A segment that
  finishes filling is stamped recent as well, so newly translated code isn't evicted on its first turn.
- Verified on the build Mac: `test_jit_region`, `test_jit` (12 programs × 2 seeds), `test_mem`, `test_mmu`,
  `test_trans_cache`, `test_devices` all pass.

### The translation arena keeps 1.5 GB while the JIT code cache starts at 1 GB
- The default code cache (`JITBootstrap.defaultCodeCacheMB`) is 1 GB now, where the memory limit
  allowed 1.5 GB before; 512 MB under 3.5 GB of limit stays. A code cache costs about 1.75 times
  its size in MB (the Settings note), so the default region goes from about 2.6 GB to about
  1.75 GB at launch. The 512 MB, 1.5 GB and 1.8 GB choices stay.
- The translation cache arena (`core/machine.c`, `hv_trans_cache_init`) is 1.5 GB by default
  whatever the code cache is: it was 256 MB under a 1.5 GB code cache and the code cache's own
  size above. It still follows the code cache when that is above 1.5 GB, so the 1.8 GB choice
  keeps its 1.8 GB arena. The arena is `calloc`'d and only costs pages the guest fills, and
  `HV_TRANS_CACHE_MB` still names it exactly (4 MB to 4 GB). The fingerprint does not cover the
  arena size, so the existing cache file still loads.
- `docs/trans-cache.md` and the comments in `JITBootstrap.swift` and `core/machine.c` say the same.
- Not built or booted here (the Linux VM has no Xcode): the launch line's "a N MB JIT region", the
  warm boot's `trans cache: ... plans (N MB)`, and the arena pinning at 1536.0 MB of 1536.0 in the
  stats are the checks.

### macOS 27 needs more than 2 GB: the iBootStage1 panic was the Mac's RAM size, not its shape
- Every macOS 27 boot that panicked at `iBoot Panic: : b52410ccdddf740:497` (Mac17,13 at 1024 and
  2048 MB, Mac14,2 at 2048 MB, all anonymous in-footprint) was at 2 GB of guest RAM or less.
  macOS 27's iBootStage1 (mBoot-20457) does not boot below that: MacStadium's 2026 compatibility
  matrix says "macOS 27 VMs need more than 2 GB of RAM to boot. With 2 GB or less, the VM fails to
  start." The same build boots Sequoia 15.6.1 at 2048 and 3072 MB anonymous, and the macOS 27 runs
  that reached the desktop were 4 GB or more (PR #8's 4 GB guest, the 6144 MB logs). The
  in-footprint shape was never the difference; the failing runs were simply the small ones.
- `Device.minimumRAMGB(forOS:)` is 4 GB for macOS 27 (1 GB for earlier releases):
  `GuestMemory.prepare` raises a smaller Mac to it and says so in the log
  (`macOS 27 needs more than 2 GB to boot: guest RAM raised from 2048 MB to 4096 MB`), and the
  boot keeps the raised size in `machine.json`. A new macOS 27 Mac is made with at least 4 GB
  (`Installer.start`), and the Memory stepper in Mac settings and the Install tab count from that
  floor. Earlier macOS releases keep their 1–16 GB choices.
- `madvise(MADV_PROTECT, 1024)` is removed from the anonymous path (`devices/vmapple.c`): XNU has
  no such advice (10 is MADV_PAGEOUT, 11 MADV_ZERO) and it returned EINVAL on every boot, so the
  log wrongly reported "MADV_PROTECT refused". The log is the plain `guest RAM (N MB) is anonymous,
  in the footprint` again, and the prefault thread stays.
- Not built or booted here (the Linux VM has no Xcode): the next macOS 27 boot at 4 GB in-footprint
  is the test, and the log must show `guest RAM 4096 MB (asked 2048...)` (or asked 4096) followed
  by `Supervisor iBootStage1`.

### The plan arena is the size of the code cache, not a quarter of it
- The arena held 512 MB of plans against a 1.8 GB code cache (a quarter of it, and the cap-on-env at
  1 GB), and every log had it pinned at 512.0 MB of 512.0: the boot that fills the code cache makes
  about 1.4 GB of plans, so two thirds were decoded again that the cache could have held. With the
  cap off the code cache the arena was the one remaining bound on what a warm boot replays.
- A code cache of 1.5 GB or more now asks for an arena its own size (256 MB below that, where the
  memory is not there to match the two), and `HV_TRANS_CACHE_MB` names it exactly up to 4 GB -- the
  most a 32-bit plan offset can point into. The load's sanity bound ("a count or an arena larger than
  this build could ever write") and the loaded cache's entry headroom rise with it, so a boot does not
  refuse the bigger file its own last save wrote.
- The memory this is not: the arena's pages are touched as plans land in them, and a load that finds
  a file at least this big maps it rather than reading it. What is real is a save's copy of the live
  plans, made while the Mac runs (docs/trans-cache.md now says where that lands when the boot is near
  the app's limit). The fingerprint does not cover the arena size, so the existing cache file still
  loads; the first boot after this reads it into the heap and keeps recording, and the boots after
  that map the file.
- Verified on the build Mac: `build/test_trans_cache` (the load's bounds, the mapped and the read-in
  path) 0 failures; `build/test_jit` 12 programs x 2 seeds, 0 failures; `build/test_devices` 550
  checks, 0 failures; `build/test_exc` 103 checks, 0 failures. Not booted in a guest.

### A panic's dump reaches the varargs that spilled to the stack
- The 2026-12-24 log's macOS 27 panic is `zone_require failed: address not in a zone (addr: %p)
  @%s:%d` — a kernel zone assert, the freed-memory family the "Invalid/destroyed mutex" panic of the
  Sonoma run is in — and its dump named the addr (a guest stack address, `fffffe4bd52995f8`) but never
  the `@%s:%d` that says which call site. The dump stopped at 24 words of the stack and tried strings
  at x1, x2, x3 and x19 only, and a panic's varargs sit deeper or in x4-x7.
- The dump now takes 64 words of the stack (512 bytes, enough for the panic frame's own arguments and
   a caller's), and both the x4-x7 registers and every kernel-shaped word on that stack are read for
   text — the first six that hold four printable bytes or more are printed with where they sat
   (`text at sp+N …`). The format string is one of those stack words, which says where the call's
   frame put its arguments; the file name is the one the next panic is for.
- What the same log says about the panic's surroundings, for the next one to be judged against: the
  standing debugger trap (`pc fffffe001c9aede0`, the same backtrace shape as the oldest standing
  issue at its slide) fired twice and was ridden out, the zone_require panic came minutes later, and
  between them the guest was downloading hard (rx 2-6.6 MB a 10 s) and had just built two 4K
  surfaces (`3840x2160`, 24-64 MB). `HV_STATS` was off for this boot, so the turn-overs the JIT cap
  makes are invisible in it — the next run should keep it on.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures; `build/test_jit`
  12 programs x 2 seeds, 0 failures; `build/test_exc` 103 checks, 0 failures. Not booted in a guest.

### The unchain holds the translation lock per batch of slots, not per slot
- The unchain's per-slot cost was the lock. The same arrays the scan walks at 0.6 us a slot (its
  prefetch, the 2026-12-24 log) and the contiguous drain at 0.12, the unchain walked at ~4-8 us —
  and what the scan and the drain do not do is take and drop `tr_mu` at every entry. Under the churn
  of a full region every CPU is publishing, and the stats put the publishers' own waits at 2-14% of a
  CPU: the walk paid that contention at all ~5.9M of its entries (23.5 s of the session's 26.8 s of
  stop), on top of the misses the prefetch already overlaps.
- One acquisition per `EVICT_UNCHAIN_BATCH` (32) slots now, instead of one per slot. Holding the lock
  for a batch moves the same total wait onto the publishers in bigger pieces (a hold is bounded by the
  slice below it, ~tens of us) and takes the lock's round-trip and its contention exposure off every
  slot. The per-slot tag read and re-check are unchanged — they are what says a slot is still this
  eviction's to undo — and nothing the walk does under the lock waits on another lock (the xlist
  unlink and its RAM lookup are lock-free), so no publisher can be holding something the walk needs.
  A slice still ends between two slots, with the lock put back first.
- What this does not change: the misses the prefetch already overlaps, and the count of entries. The
  next log's `evictions: N ms (… exits N ms)` per turn-over against 1.5-3.9 s is the measurement.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures; `build/test_jit`
  12 programs x 2 seeds, 0 failures (its one-visit and many-visit eviction checks cover the walk's
  tables); `build/test_mmu` 305 checks and `build/test_trans_cache` 0 failures. Not booted in a guest.

### The code cache's segments are about 64 MiB, whatever the region holds
- The lag run of the 2026-12-24 log (build bbb0704, Mac17,13, macOS 27) shows the shape plainly: at
  stats 114 s the code cache filled its whole 1843 MB for the first time in any log, and from then on
  the session was the ring's turn-over churn — 15 turn-overs in the remaining ~460 s, each dropping
  ~600K blocks (~270 MB) and unchaining ~165K exits at ~8 µs a slot, **26.8 s of the session stopped**
  (one turn-over's work reached 3.9 s), 8.9M blocks dropped and re-translated, and the guest's display
  swaps collapsed from 230-300 a 10 s (every earlier desktop run) to **0-14** through the churn. The
  writer out of room is what makes a turn-over hurried — the gaps between its slice stops are dropped —
  so a full region turns the ring's usual stop-run-stop cadence into near-continuous stops.
- Why the segments were so big: `hv_jit_ring`'s default was a fixed 8, and the 24-segment case — the
  one the 2026-12-05 logs measured at ~400 ms of work a turn-over, against ~750 ms at 8 of 1.5 GiB —
  fired only at exactly 1536 MB. The 1843 MB region fell back to 8 segments of 230 MB, and every
  turn-over's scan, unchain and slice stops scaled with it.
- The default is the region's size now (`hv_jit_default_segs`): segments of about 64 MiB — the size
  the 1.5 GB phone path has always run — at least 8, capped at the ring's 64 slots. A 1843 MB region
  gets 28 segments of ~66 MB, so a turn-over's work is about a third of what it was, the writer has
  room again after each one, and the hurried stretches are that much shorter. `HV_JIT_SEGMENTS` still
  has the last word, and 1 is still no ring. A region capped by `HV_JIT_CAP` sizes to the cap.
- What this does not fix: the total turn-over work over a session is the same — smaller segments
  spread it thinner, they do not make the cache hold more. If the churn itself is the cost (8.9M
  blocks re-translated), the next lever is what the eviction pays for, and the unchain's ~8 µs a slot
  is most of it. `cpu thread ran` should also climb off the 9-47% it sat at through the churn.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures; `build/test_jit`
  12 programs x 2 seeds, 0 failures (its ring tests set their own counts, as before); `build/test_mmu`
  305 checks, 0 failures. Not booted in a guest.

### A surface page the guest has freed is no longer written: its alias is replaced with a zero page
- The Sonoma run of the 2026-12-24 log (build b0d1ca8, Mac14,2, the pool on and working — `pooled`
  and `parked` both nonzero, 169 parks in one window) panicked the guest kernel twice, the second
  pair of the same family as the pmap panics the pool caused before the taken-surface fix. Boot 1's
  own trap text is `Invalid/destroyed mutex %p: <0x%06x …` — a kernel mutex assert, kernel metadata
  corrupted (boot 2's `Kernel instruction fetch abort at pc 0xfffffe0022da985c` text is the guest's
  persisted older panic, not that boot's own).
- Re-reading `map_surface_run`'s clear found the flaw. A page of a taken surface's buffer that does
  not take its remap — absent in the new list, past the host's guest RAM, or a failed `vm_remap` —
  still aliases the guest's OLD page for it, one the guest freed when it let the surface go and may
  have given to someone else since. The fix wrote zeros **through that alias** (`memset` of the
  16 KB page): a write into whatever owns the guest's page now — and it left the alias in place, so
  a later draw into this buffer, whose texture still spans that page, wrote it again. The fresh
  path's skip is safe because its page is the buffer's own zero page; the taken path's was not.
- The alias is replaced now instead of written: `clear_surface_page` re-maps the buffer page over a
  private zero page (`vm_remap` shares one frame across every page that asks, made once). It shows
  zeros — what the fix was after — and every write to it, the GPU's included, lands in this host's
  own memory, never in the guest's. The failed-remap log line says its place in the buffer now
  shows a zero page.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures, and
  `make ios-sim-lib` compiles `devices/pvg_metal.m` clean (its four warnings are the pre-existing
  shadow-ivar ones). Not booted in a guest: the next pool-on run on Sonoma is the measurement —
  whether the panic family stays away with takes and parks flowing.

### The 2000-exec line counts what the surface pool parks, next to what it takes
- The pool has never taken in any log since it was turned back on (build cf55859, macOS 27): every
  window reads `pooled 0`, where the log it was built from had `pooled 11` of 14. Nothing in the take
  path changed, so the question is one step earlier: do unmaps arrive and get parked at all, and the
  log cannot say — only takes were counted.
- `parkSurface` counts each entry it keeps now (`surface_pool_parks`), and the 2000-exec line prints
  it between pooled and deferred (`pooled 3, parked 11`): parks with no takes is a shape or a fence
  the take refuses; no parks at all is no unmaps — the macOS 27 driver may never tell the host a
  surface was released, and then the pool is idle by the guest's choice, not broken.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures, and
  `make ios-sim-lib` compiles `devices/pvg_metal.m` clean (its four warnings are the pre-existing
  shadow-ivar ones).

### The stats' per-CPU line names the process each CPU was last seen running
- The login hang of the 2026-12-24 stats run (iPad Pro M4, build cf55859, HV_STATS=1) sat at the
  login screen for two minutes with the same three kernel PCs (`fffffe002b3ac080`, `…2b3ac400`,
  `…2b581520`) and one user PC (`1815c0a94`) in `cpus: [0] on el1 pc …` interval after interval,
  47-70K process switches a second, 32K GIC interrupts a second and 330K SVC/ERETs a second, while
  the translated rate collapsed to ~30 blocks/s — one thread spin-polling through the kernel, the
  login stack blocked behind it, and the process line mostly `?` because the sampler's read chain
  failed for it. The PCs alone did not say which program the spinner was in.
- Each CPU's last sample now keeps the name it read (`proc_name` in `HvPerCpu`, written by the
  CPU's own sampling thread as `proc_sample` already computes it), and the stats' per-CPU line
  prints it: `cpus: [0] on el1 pc fffffe002b3ac080 (SetStoreUpdateService)`. A `?` there says the
  sampler could not attribute that CPU — its own signal, instead of only the aggregate's.
- What this does not settle: why the spinner spins. The next hang's log names it; whether the
  sampler's read chain can be made to follow it is the question that log answers.
- Verified on the build Mac: `build/test_devices` 550 checks, 0 failures; `build/test_mmu` 305
  checks, 0 failures; `build/test_jit` 12 programs x 2 seeds, 0 failures.

### The stash loses only what a TLBI names, and holds each slot once

- The refill storm's biggest source was one line. Every multi-page unmap of a
  switched-out process went through `hv_tlb_flush_va_asid` once per page, and that
  function dropped **the whole stash of the address space** (`hv_tlb_stash_drop`,
  the gen bump) — so a two-page unmap cost a process its entire stashed TLB, and
  the next time it ran it refilled everything: the log's "dropped by a TLBI, 125-155
  entries each", 4-37K switches a second, user light fills 200-633K/s. The page-precise
  drops already existed (`stash_drop_va`, and `stash_drop_range` for ranges, the one-pass
  form the remote drop uses) — the local paths just never called them.
- `hv_tlb_flush_va_asid` takes none of the stash now: its callers scope it. A range
  TLBI's pages go in one pass (`hv_tlb_stash_drop_range`, new API — one pass over each
  stash whatever the range's length), a single page goes through `hv_tlb_flush_va_page`
  as before, and the big-range path calls the range form too. The kernel-range flusher
  that loops the function for kernel pages has no stash to touch (the stashes hold the
  user half), so nothing changes there.
- The save held duplicates. `user_fills` is a fill history, not a set: a page refilled
  fifty times between switches put fifty copies of one slot into the stash, and ran the
  count past `HV_STASH_CAP`, which threw the whole stash away — and the log-past-cap
  path (`nuser_fills > HV_USER_FILLS`, the scan) saved nothing at all. The save keeps a
  per-slot index now (`stash_ix`, cleared by the pass that set it): a repeat names the
  entry it already has and replaces it with the slot's current content — the last fill
  is what is live — and a pass that runs past the cap saves the first
  `HV_STASH_CAP` distinct slots instead of none, so a partial stash refills only what it
  could not keep. The scan path saves what it finds too, and visits each slot once, so
  it needs no dedup.
- `tests/test_mmu.c` checks all of it: a refilled slot takes one stash entry (the last
  fill's mapping), restores as that fill, a log-past-cap switch saves the three pages
  the tables hold, a range drop takes its page and leaves the other two, a single
  page's `flush_va_asid` takes none of the stash, and the dropped page does not come
  back while the others do (305 checks).
- What this does not change: an `ASIDE1` still drops a whole space's stash (it names no
  page, and a real TLB drops the entries too), and the whole-TLB flush drops all of
  them. The `dropped by a TLBI` line should now show what is left of those.

### A taken surface's unmapped pages are cleared, which the static menu bar of the 469cb68 log was made of
- The 2026-12-24 log (iPad Pro M4, build 469cb68, the pool and the frame-path fixes in it) has
  the guest kernel panicking twice with page-table corruption — `pmap_enter(): over-unwire of
  ptdp %p for pte %p` and `compressed PTE %p 0x%llx has extra bits 0x%llx: corrupted?` — after
  the display swaps collapsed, and the user's screenshot of the same run has the menu bar turned
  into static for the rest of it while every window kept drawing. The pool counters say the take
  was busy in exactly that stretch (`pooled 11` of the run's 14, `surface setup 0.81 s in 112`).
- The take's re-remap of a used buffer is what did it. `map_surface_pages` skips a page the new
  list marks absent, one it cannot resolve in guest RAM, and one whose `vm_remap` failed — right
  for a fresh buffer, whose page is zero-filled anyway, and wrong for a taken one, whose page
  still carries the mapping of the surface it was parked from. That surface's pages the guest
  freed long since and gave to someone else, so the buffer's page showed the new owner's bytes:
  the host sampled them (the static menu bar — and it never healed, because the page check
  compares the guest's page table with the surface's own list, and those agree), and the guest's
  GPU drew through the same stale alias, writing pages the guest had reassigned — kernel
  metadata among them, which is what the two panics were made of. Both are new with the pool.
- A page that does not take its remap is cleared now when the buffer is a taken one (`memset`
  of the 16 KB page, the fresh path's own behaviour), and a failed remap is said in the log
  (`a surface page's remap failed (…): its place in the buffer is cleared`, the first eight).
  The fresh path keeps its skips: its buffer is zero-filled regardless.
- What this does not settle: whether every such alias came through a take. A surface whose
  backing the guest re-materialises at different physical pages (an IOSurface gone volatile
  under memory pressure — this run sat at 2.4-2.9 GB of jetsam headroom) aliases the same way
  through the mapper's one-time page list, and the page check cannot see it if the descriptor is
  never rewritten; the mapper is the guest's own driver, so that would be a host-side fix (the
  descriptor re-read per check) if a log with `HV_PVG_SURFACE_POOL=0` still shows it. The next
  run is the measurement: the remap-failure lines, and the noise with the pool off.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures, and
  `make ios-sim-lib` compiles `devices/pvg_metal.m` clean. Not booted in a guest.

### A surface's descriptor is read again at the page check, and its pages re-map when it names different ones
- The taken-surface fix above settled the alias a pool take leaves; this is the one it reserved. A
  surface's pages are the mapper descriptor's list, read once at build, and the page check the plain
  buffers get (`refresh_pages`, the guest's page table against the object's own list) compares the
  same stale words for a surface — the guest's table is the mapper's list, so it never fires. A
  surface whose backing the guest re-materialises at different physical pages (an IOSurface gone
  volatile under memory pressure — the 469cb68 run sat at 2.4-2.9 GB of jetsam headroom) therefore
  kept its alias for good: the host sampled the old pages (that log's static menu bar), and the
  guest's GPU drew through its own new mapping while ours stayed on the old pages, writing pages the
  guest had reassigned — the pmap panic family of that log, and the reason the surface pool was run
  with `HV_PVG_SURFACE_POOL=0` after it.
- Every exec now reads the descriptor again (`refresh_surface_list`, `devices/pvg_metal.m`), at the
  page check's own interval (`HV_PVG_PAGE_CHECK_MS`, a new `surface_list_checked` stamp on the
  surface object): the descriptor and the list it names are read from guest RAM the way the build
  read them, both drivers' layouts, and a list that differs re-maps the buffer's pages to it — the
  runs of consecutive pages one remap each, a page that does not take (absent, unresolved, a failed
  remap) cleared, as a take's is — and the new list takes the old one's place as what a pool take
  matches on. The first eight changes are said in the log (`the descriptor's pages changed; N
  re-mapped`), and a shape that is not the surface's any more is said and left (that is
  `currentSurface`'s rebuild, not this check's).
- What the remap changes under: the buffer the surfaces and their views sit on is the same host
  memory, so a texture or a view over it follows the new pages with nothing remade — which is the
  healing: the stale alias is gone. A frame still in flight over the buffer reads the pages as they
  change (a tear at worst); the take path re-maps the same way, only after its buffer's fence. The
  host IOSurface copy (`sync_iosurface`) reads the guest's bytes through the same alias, so its next
  sample differs from the hash it kept and it copies once — a self-copy at worst when the IOSurface
  sits on the buffer itself, and its hashes need no clearing.
- The next run is the measurement, with `HV_PVG_SURFACE_POOL=1` again: the `the descriptor's pages
  changed` lines against the remap-failure lines, and whether the pmap panic family stays away with
  the pool on.
- Verified on the build Mac: `build/test_devices` reports 550 checks, 0 failures, and
  `make ios-sim-lib` compiles `devices/pvg_metal.m` clean (its four warnings are the pre-existing
  shadow-ivar ones). Not booted in a guest.

### The Touch Bar's popup keeps its keyboard gap, and matches its sides only in the session view's overlay
- Over the keyboard the Touch Bar's popup keeps the 8-point gap it has had; in the session
  view's overlay — beside the session's controls, keyboard closed — its bottom margin is now
  the same as its 16-point sides, so the popup sits centred in its own clear space there. The
  typing loupe's clearance above the popup follows the keyboard gap as before
  (`ios/Henge/TouchBar.swift`, `ios/Henge/SessionView.swift`).

### The typing loupe's slid piece glides home on a double tap, eased out
- A double tap inside the typing loupe eases the slid piece back to its place on a cubic
  ease-out over 0.4 s — quick to start, settling gently on its place — re-capturing as it
  travels so the picture glides home instead of jumping. A drag while it is returning
  cancels it and keeps the piece where the finger scrolled it, as before
  (`ios/Henge/SessionView.swift`).

### The typing loupe is pinned to the password box at the login screen, and a drag slides the piece it shows
- While the login screen is up — until the user is in — the loupe above the keyboard now
  records only the screen's bottom centre, where the password box is: any slide is dropped
  and a drag inside it does nothing, so it can no longer be left looking somewhere else
  (`ios/Henge/SessionView.swift`).
- A drag inside the loupe slides the piece it shows, the picture moving with the finger like
  a map: one full width of the loupe moves the piece one piece-width across the Mac's screen,
  held inside the screen's edges, and it stays where it was dragged until the keyboard closes.
  The capture re-runs while the slide moves, so the piece keeps travelling even when the
  guest's screen stands still (`ios/Henge/SessionView.swift`).

### Cross-slide replay is back, and the warm-boot failures are fixed: the exit stub's target was stale

- Warm boots failed seconds in after the anchor replay landed, and the hang was blamed on the
  literal pool's data addresses sliding apart from the exec addresses. XNU's own source does not
  bear that out: a kernel collection (the kernel and every prelinked kext, `MH_FILESET`) is slid
  as one piece by `kernel_collection_adjust_mh_addrs`, and the panic log's `Kernel slide` and
  `Kernel text exec slide` are both that same slide plus a fixed per-build offset (the printed
  formulas differ only by the linked distance from `__TEXT` to `__TEXT_EXEC`). What actually broke
  was a guest address sitting in the **words** of a replayed block rather than in its pool or its
  site records: the chainable exit's stub keeps the target's VA in its data for `hv_chain_thunk`
  (`ldr x0, [x7, #8]` before leaving for the dispatcher), `hv_translate_place` rewrote only the
  slot address words, and `use_plan` slid `site.target` without touching those words. So on a
  warm boot every unchained exit of a replayed block left the dispatcher at the *previous* boot's
  address -- a deterministic guest panic or hang seconds in, and one clean run per cache delete
  (`core/translate.c`).
- Placement now writes the stub data's target words from `site.target` (which `use_plan` has
  slid): it is what the emitter put there for a fresh block, and the slid address for a replayed
  one. A `put_xjump` block that puts its target inline in the words (pool exhausted) is no longer
  recorded rather than replayed with a stale address (`Emit.nocache`).
- The literal pool now says what each value is, marked by the emitter where it puts it, and
  placement moves exactly those values: `HV_TC_POOL_PC` (a guest address built from the block's
  own PC -- branch targets, exit PCs, ADR/ADRP and literal-load results, a helper's PC) moves by
  the slide, which is what the same instruction computes at the new PC; `HV_TC_POOL_PLAIN` is now
  a constant that never moves (sysreg values, the commpage offset, helper op words);
  `HV_TC_POOL_EXEC_KEY` is `hv_exec_key` of a target page and the recording run's host addend, not
  an address that slides -- its check misses after a slide and the exit takes its slow path; host
  pointers keep their kinds and are rebuilt from this boot's mappings. The old rule moved any
  value within 4 GiB of the anchor, which cannot say whether a value is an address at all. The
  emitter's `pptr` bitmap is now a per-entry `pkind` array (`core/translate.c`,
  `core/trans_cache.h`).
- Cross-boot replay is turned back on everywhere: `use_plan` no longer refuses a plan with a
  literal, the spill answers and promotes records from another boot's anchor at the invariant
  address, and the anchor line says the arena's plans are replayed at this boot's addresses. The
  lookup is unchanged: space 1 (entries with an anchor) is probed by `va - anchor`, the bytes'
  hash still decides, and a plan whose block slid by some other amount is simply not found
  (`core/translate.c`, `core/trans_cache.c`, `core/trans_cache.h`). `HV_TRANS_CACHE_VERSION` 12 and
  `henge-trans-12`.
- Tests: `tests/test_trans_cache.c` checks the new kinds and that a ring record appended under one
  anchor is answered under another and keeps its own anchor for placement (and is refused at the
  recording boot's raw VA in the invariant space); `tests/test_jit.c` gains
  `test_cross_slide_replay` -- the `condbr` program is copied to another page-aligned address with
  the original's bytes cleared, the machine's anchor is moved by that slide after a flush, and the
  copy must still give the native run's answer from replayed plans (`cache_replays` > 0). That test
  fails on the old stub data: the dispatcher would be sent to the cleared original.

### The typing loupe shows the screen as it is instead of blending frames
- Every new frame in the loupe above the keyboard was applied under an animation, so the
  `Image` crossfaded the previous picture into the new one — at the loupe's 30 fps tick that
  smeared consecutive guest frames into a blend instead of showing what is on the screen.
  Only the loupe's first picture still rides its own transition in; later frames swap plain
  (`ios/Henge/SessionView.swift`).

### The surface pool keeps a video surface whole, so a decode target's frame costs no allocation, no remap storm and no new IOSurface
- The log of 2026-12-23 (iPad Pro M4, Sequoia guest) has the wallpaper's video composited with
  the video decoder off, and its numbers say where the time went: `surface setup 0.52 s in 23
  (remaps 14367, pooled 0, deferred 0)` — 625 `vm_remap` calls and a fresh 27 MB allocation,
  host IOSurface and Metal textures for every frame, because the guest's VideoToolbox makes a
  new decode surface each frame and the pool refused to keep one: `parkSurface` turned a planar
  surface away (`s->iosurface || s->planar_desc`), and the take was gated `planes < 2`, so every
  frame paid the whole setup again, on the worker that also encodes the guest's draws — with
  `GPU frames/10s 5` in the same window.
- The pool keeps a planar surface now: its buffer, its page list and — with them — its host
  IOSurface and the per-plane hashes that say what that IOSurface holds (`HvSurfacePoolEntry`
  carries the IOSurface and the hashes; `parkSurface` takes a planar one whose IOSurface is this
  mapping's alone, which `hv_pvg_metal_unmap` has just taken the table entry away from; a shared
  one is still let go whole). The take is by shape, and the caller compares the taken page list
  with its own: the same list needs no remap at all, a different one is remapped to these pages,
  and either way the allocation, the IOSurface and its textures are the take's to skip. An
  adopted IOSurface is registered under the new surface's key with its hashes, as `newIOSurface`
  registers one it made, so the first sync copies the planes that changed — a frame the guest
  wrote that hashes the same as what the IOSurface holds is that same picture, and skipping it
  is right. `HV_PVG_SURFACE_POOL` keeps its switch; its byte bound is 192 MB, and its six
  entries hold six 4K x420 decode targets beside the plain ones.
- What this does not fix is the device-off software decode itself (two of the guest's three
  vCPUs) or the compositor's own 4K render surfaces; and when the guest hands each frame a
  different page list, the remaps of a taken buffer remain — the take still skips the allocation,
  the IOSurface and the textures. The next log is the measurement: `pooled` above 0 in a video
  stretch, `surface setup` near its plain-surface cost, and the remap count per frame 0 where
  the page list repeats.
- Verified on the build Mac: `build/test_devices` compiles and reports 550 checks, 0 failures,
  and `make ios-sim-lib` compiles `devices/pvg_metal.m` clean. Not booted in a guest.

### The install steps' wheel turns again, through its fast, slow and back cycle
- The wheel in each step's row never moved: its angle was computed from the timeline
  frame's own date against now — always zero — so it stood at one angle forever. It is
  measured from a clock that advances now, and the cycle's speeds were rebuilt to turn
  exactly what its comment promised: a turn and a half fast, half a turn slow, two turns
  to the four-second period, so the seam where one loop hands to the next is invisible —
  the old speeds turned 617° to the period and jumped 103° backwards at every seam
  (`ios/Henge/InstallView.swift`).

### The Start button recolours with the swap's flight instead of snapping
- Swapping Macs gave the Start button its new accent in one frame while the tab pill eased
  through the change. `DeskButtonStyle` now runs changes to its `accent` and `accentLight` on
  `DeskMotion.switchFly`, the same curve the tab pill uses, so the button's fill and label travel
  with the flight (`ios/Henge/Theme.swift`).

### The Details page's backdrop is a live material, and Guest Tools can be reinstalled from it
- The Details page blurred a saved snapshot of the Mac taken when the page opened, so the blur
  behind the page rarely changed. It is now the live session through the system's thin material,
  layered twice for a wider blur and under a darker wash (`ios/Henge/SessionView.swift`).
- The Helper card gains a Reinstall Guest Tools button while Guest Tools is running and current:
  it runs the same set up command, keeping the shared folder, clipboard and native touch
  (`ios/Henge/SessionView.swift`).

### Engine tuning descriptions say only what the knob does, without the off-state explanations
- Removed the clauses describing what happens when a switch is off (sleep-wait's spin-and-yield
  aside, the video decoder's software fallback, its log's silence, and tiles' software fallback),
  so each description states the feature and its effect alone (`ios/Henge/EngineTuning.swift`).

### Cross-slide replay is suspended: the exec fileset and the kernelcache slide independently

- Warm boots hung or panicked seconds in, every time, and deleting the cache bought exactly one
  good run. The shared file (the entry above) was one cause; the logs of 2026-12-23 showed warm
  boots of a single guest failing too, with real replay counts, and their early traps sit at a
  fixed offset from each boot's own anchor -- a deterministic guest panic, not a stale jump to a
  random address. The rebase's premise was the flaw.
- The anchor is the verified vmm-present handler, which lives in the kernel's executable fileset.
  That fileset and the rest of the kernelcache do not slide as one piece: over the four macOS 27
  boots of that log the anchor's offset from the kernel's own base wanders ~17 MB (all four are
  the same handler, each ending `0b4`), and the Sonoma paniclog of the same day names
  `Kernel slide 0x21c38000` beside `Kernel text exec slide 0x229a8000`. A plan's branch targets
  are exec addresses, which the anchor's delta moves rightly -- but its literal-pool values are
  mostly data addresses in the kernelcache, which slid by another amount, and replaying them
  wrote stale pointers.
- Telling the two kinds of address apart needs to know what each literal names, which the plan
  does not carry, and the value cannot say it: the two regions sit numerically next to each
  other and their jitter overlaps. So a plan recorded under another boot's anchor is decoded
  again instead of replayed (`use_plan`, `core/translate.c`), a spill record from another boot's
  anchor is not answered and not promoted (`core/trans_cache.c`), and the anchor line now says
  the arena's plans are answered only under this boot's own. The invariant keys and the anchor
  field stay: a future design that knows what each literal names can turn the replay back on
  without a format change. Warm boots lose the replays -- they translate again, as before the
  rebase landed -- and are correct. Same-boot replay is untouched: this boot's plans, and the
  spill keeping what making room drops, replay as they were recorded, under the boot's own two
  slides.
- `tests/test_trans_cache.c` now checks the new rule: a record appended under one boot's anchor
  is not answered in another's ring, and the same boot's own anchor answers it.
- One piece of the replay survives, the part that cannot be wrong: a plan whose pool holds only
  host pointers -- the emitter marked where it put them -- still replays across boots. Its
  pointers are rebuilt from this boot's own mappings (that path never moved them by the slide),
  and its branch targets are exec addresses, which the anchor's delta moves rightly. A plan that
  materializes a guest literal is decoded again, because the literal cannot say whether it names
  exec or data. A warm boot keeps the replays of blocks that carry no materialized address; the
  rest cost one translation, as before the rebase landed.

### The cache belongs to one guest, and stays that way

- Two Macs ran one translation-cache file. `EngineTuning.apply` sets the app's environment for
  every Mac start, but the environment outlives a boot in this one long-lived process, and it
  never unset `HV_TRANS_CACHE`: the first Mac started kept it, and every Mac started after it --
  `setTransCache` sees the variable set and stops -- booted on the first one's file. A Mac17,13
  (macOS 27) and a Mac14,2 (Sonoma) then both ran `Documents/caches/60ED7E8A-….cache`
  (`ios/Henge/EngineTuning.swift`).
- The guest's plans are guarded per block by the bytes' hash, so sharing looked safe -- it is
  not. Two macOS kernels are linked at the same fixed virtual addresses, and the content lookup
  matches only the bytes, not the physical page: a byte-identical block in the Sonoma kernel was
  answered with a plan the macOS 27 kernel was translated from, and placed with the slide the
  two kernels' anchors happen to differ by -- a value that means nothing between two different
  kernels. The guest fetched abort at the other kernel's text on password entry
  (`pc 0xfffffe0022da985c`, just under the macOS 27 boot's anchor `fffffe0022db30b4`).
- The rebase itself (the anchor protocol) checked out under this: a plan recorded under no
  anchor is keyed by its raw VA and answered only by a boot whose addresses are the same, so
  within one guest no boot can replay another slide's words. The whole failure was the shared
  file.
- So the file is refused whole when it is not this guest's: the app now tags every boot with
  the Mac's own id (`HV_GUEST_CACHE_ID`, EngineTuning.setTransCache), and the cache's
  whole-file fingerprint takes the tag (`core/machine.c` trans_cache_fingerprint). A file
  another guest wrote -- at this Mac's path by the bug above, or a shared path by choice --
  reads back as "is from another build, another set of engine settings or another guest", and
  this boot translates everything once instead of answering any of its plans. `apply` also
  unsets the cache path and the tag when no typed line claims them, so the last Mac started no
  longer owns the next one's boot.
- The one-time adoption of the old shared `tmp.cache` keeps working, and stays as it was: the
  Mac whose boot runs first takes the file, and every other Mac's boots refuse it (warmer for
  one guest, never wrong for another).

### A plan from another boot is answered at this boot's addresses: the file works across the guest's slide

- The cache's replay side had one flaw that no amount of correct recording could fix, and the
  last three boots' logs named it: the guest slides its kernel image a new offset every boot (five
  boots read virtual bases `fffffe0010a04000` through `fffffe002aa04000` over the one physical
  base `70a04000`), while every entry is keyed on the bare VA and its plan's words name the
  recording boot's addresses. A loaded file could only ever be answered by a boot whose image sat
  where its own had -- 355,593 loaded plans became 811 and 61,404 ring replays. The arena, the
  spill, the ring and the recording were checked against it first and are not the flaw: the gate,
  the half-full rule, the turn-overs and the cold budget all behave as written (the boot that read
  `spill wrote 0` is the gate's half-full rule turning recording back into the arena after its
  turn-overs dropped the arena under half).
- An entry now carries the text anchor of the boot that recorded it (the verified vmm-present
  handler, which `host/legacy_vmm.c` finds once every boot and the machine keeps as
  `text_anchor`); the lookup index and the spill's directory publish keys in the invariant -- the
  VA less that anchor, the same value every boot computes for the same block -- and a lookup
  probes both spaces, this boot's own and the invariant's. Placement (`use_plan`) moves a plan's
  guest addresses by the difference between the two boots' anchors: the chainable exits' targets
  (a branch destination is in the slid image by construction), and the literal-pool values inside
  the slid image -- within `HV_TRANS_SLIDE_WINDOW`, 4 GiB of the recorded anchor. The image is one
  linked piece and slides as one, so every symbol address in it moves the same way, and a
  translated block's words can only name those as immediates: a runtime address (a zone
  allocation, the boot's mappings, observed a hundred gigabytes away) and a small constant are
  outside the window and are placed as written. The bytes' hash still decides, as it did: a plan
  whose page is not what it was made from is refused block by block.
- The spill record carries its own anchor too (`HV_TRANS_SPILL_VERSION` 4, the sum moving with
  it), so a ring that keeps records of several boots answers each in the space of the boot that
  appended it. The file's entry record carries the anchor (`HV_TRANS_CACHE_VERSION` 11, record
  byte 40), and a version 10 file is refused and made again -- its entries cannot be rebased.
  `hv_trans_cache_set_anchor` logs the boot's anchor once, when the arena holds plans.
- Verified on the build Mac (arm64, Apple clang 21): `tests/test_trans_cache.c` gains the
  cross-slide case -- a plan recorded under anchor A dumps, loads into a cache whose anchor is B,
  is answered by `find_key` and `find_content` at B's addresses and refused at A's; the ring
  reopens across the slide and its record's own anchor comes back for promoting; the
  slide-window helper is checked in and out of the image -- and reports `trans_cache: 0
  failures`; `test_jit`, `test_mmu`, `test_exc`, `test_shutdown` and `test_mem` pass. Not booted
  in a guest here: the next cache-on log should read the `this boot's text anchor is` line, and
  the loaded file's replay counts should stop reading in the hundreds.

### The interface's descriptions say what a feature does and how it applies, nothing else
- The descriptions across Settings, Engine settings and the Mac's own settings dropped
  what a description does not need: the defaults a choice starts on ("Off by default",
  the code cache's picked size, the engine's own default for the CPU threads' class),
  the research a change came out of (the boot that panics without the process-switch
  skip, the timings and rates around it, the walk-check's register names, the
  "3 is quickest" advice under the CPU stepper), and the personal voice ("when you
  leave Henge", "allowing you", "your device's", "for you") — each now says only what
  the feature does, what it costs, and when a change applies
  (`ios/Henge/SettingsView.swift`, `ios/Henge/EngineTuning.swift`,
  `ios/Henge/MacSettingsView.swift`).
- Engine settings' own page loses the note under its Reset card — the apply-on-start
  and env-file rules were its only work — and its knobs' details are of the same shape
  now: the loop-exit hoist's exit-test aside, the eviction's "the drain frees them",
  the video decoder's device ID and its retry lore, its log's itemisation, the tile
  session's protocol names, and the "and measuring" in the Host section's title
  (`ios/Henge/EngineTuning.swift`, `ios/Henge/EngineSettingsView.swift`).

### The Details page's backdrop is the booted Mac, and its cards read a little of it
- The backdrop was the saved preview picture, and early in a session that still held what
  the Home hero carries — the picture the start's zoom flew in and that should have
  disappeared at the zoom's end: the preview file is saved a minute at a time. Opening the
  page captures the guest framebuffer as it is now (`MacPreview.saveNow`, off the main
  thread as the shutdown's own capture is) and reads that, so the blur is the booted Mac's
  content (`ios/Henge/SessionView.swift`).
- The page's cards take a little transparency over it (`Desk.card` at 85%, through the new
  `deskCardFill` environment in `ios/Henge/Theme.swift`): opaque grey cards left the blur
  to the margins alone. Every other page's cards keep the opaque fill — only this page
  sets the environment.

### The frame path releases the surfaces it borrows, answers a synchronous frame after its emit, and bounds its Dbuf wait
- The log of 2026-12-23 (iPad Pro M4, Sequoia 15.6.1 guest) has the wallpaper's 4K HEVC video
  session decoding 198 frames over 158 s, every one `the picture is written into the guest's
  surface` with the stale notification behind it -- and the compositor never sampling one of
  them: pvg-metal made no 3840x2160 surface in that session (all 15 in the log are the device-
  off session that follows). The guest lent a brand-new IOSurface for every frame (mapping ids
  356 to past 623), `phys` crept to 5.0 GiB, and from 340 s the display collapsed to `GPU
  frames/10s 1` while the decode kept its pace: the user forced the Mac off twice that day.
- What the reference host (reims-vgpu's `paravirt` decoder) does that this device did not:
  it lets the lent surface go with `rels` once the frame's `Demt` is out -- the guest's kext
  holds each surface it lends until the host lets go of it, so a surface never released is one
  the guest's buffer pool never sees again. This device never sent `rels`: its own comment said
  the identifier was not on the wire, but the `subs` atom of the guest's answer names it, and
  the `rels` builder existed unused. It is sent now, after the emit (and after the `Dfub` on a
  failure), for frames and for tiles alike.
- It answers a synchronous frame (no `kVTDecodeFrame_EnableAsynchronousDecompression` in its
  `,dfl`) only once the frame is emitted, so the guest's VideoToolbox sees the decoded frame
  before its decode call returns; this device answered at once, which a tile's path shows is
  the wrong order (a tile's emit goes before its reply, and tiles display). The answer is
  built at the `dfrm` and sent after the frame's `Demt` or its failure; an asynchronous frame
  is answered at once as before. The status slot is unchanged.
- It bounds the `Dbuf` wait at 1100 ms (its `BUFFER_REPLY_WAIT`): a frame whose buffer never
  comes fails (`Demt` with `kVTParameterErr`, no buffer) instead of waiting, checked at each
  queue notification (there is no timer thread), and an answer that arrives then is a buffer no
  frame takes -- named unused (`Dfub`), its surface let go of. An unknown message is answered
  `kVTUnimplementedErr` rather than with silence, which left the guest's wait for a reply
  timing out.
- `HV_VTDEC_DBUF_WAIT_MS` (1100) is the wait; the session carries the held-back answer (128
  bytes), the lent surface's id and the `Dbuf`'s timestamp. `tests/test_vtdec.c`'s
  `check_release_timeout` covers the release, the timeout, the late answer and the unknown
  message, and `check_frame`'s synchronous frames now expect the held-back answer after the
  emit. Verified on the build Mac: `build/test_vtdec` and `build/test_devices` report 0
  failures, `make ios-sim-lib` compiles the device for the app. Not booted in a guest: the
  next Sequoia log is the measurement -- `rels` after every `Demt`, the wallpaper's video
  either composited or the log saying where the loop still breaks.

### The Details page carries the JIT status screen's look itself, and loses its Apple Account card
- The page's backdrop was the live session blurred by 40 — the blur the root gives its
  page under `JITStatusOverlay` — and read as pitch black: a Metal layer drops out of the
  blur's rasterization, so the blurred subtree was the session's black base and nothing
  else. The page carries its own backdrop now (`ios/Henge/SessionView.swift`): the Mac's
  last saved picture, read when the page opens, blurred by the same 40, under the same
  wash — read through it the way the blurred page is behind the status overlay — and the
  session behind keeps its sharpness (nothing blurs for the page any more).
- The Apple Account compatibility card is gone from the Helper section: the identity's
  state is a build detail the page's own sections say better.

### The Debugger trap is named and searched for panic text on the translated path too

- The trap word XNU's `Debugger()` executes (`0xe7ffdeff`) was only recognized on the interpreter's
  exception path (`core/exception.c`'s `hv_exception_insn`). The translated path reaches the same
  word as an undef op — the translator made `HV_OP_UNDEF` of it and the word travelled in the op —
  so the boot's `undefined: pc ... insn e7ffdeff` dumps printed from `hv_raise_undef` alone: no
  `guest ran XNU's debugger trap` line, no panic-text scan of the first GiB, no walk-cache or AES
  dump, and the give-up counter that stops a panic which cannot finish after 64 repeats never
  counted. The boot of 2026-12-23 (build `386931024bdb`) shows the shape: one trap at `pc
  fffffe0015e5ade0` about 3 s after the touch companion was killed by signal 15 and restarted, the
  full `undefined:` dump, and none of the trap's own reporting. Dispatch now hands every undef
  op's word to `hv_guest_debugger_trap` (the file-static `guest_debugger_trap`, exported through
  `core/exception.h`), so the interpreter's path and the translated path both name the trap, both
  scan for the panic text, and both count toward the give-up (`core/dispatch.c`,
  `core/exception.c`).
- A test runs `.word 0xe7ffdeff` through the JIT (`tests/exc_programs.S`, `tests/test_exc.c`) and
  checks the guest's vector answers it as it answers any undefined instruction: ESR EC 0 unknown,
  ELR at the trap word, one exception taken, and the program carries on.

### The packing pass is a knob: a plan no run fits is not recorded instead of three seconds under the lock

- The one stall the free-map arena left behind is the packing pass. The boot of 2026-12-22 (build
  `0929f69c968d`, cache on, spill 2048) reads `trans cache: packed a scattered arena in 3067 ms
  (192352 entries, 111.1 MB held)` once, with 25 and 27 ms twice after: the pass moves the whole
  live arena under the cache's lock, and on a device it moves it by faulting, the way the old
  turn-over's `move 8743 ms` did. What asked for it was the first take's 128 KB search window
  happening to sit between runs: 111 MB of the 256 was free in plan-sized holes, and the window
  missed one. The retry that follows a turn-over now looks over the whole free map before anything
  is asked to move, so a run the window skipped is placed for a few hundred microseconds instead of
  a pass over 111 MB (`core/trans_cache.c`, `map_take`'s second window).
- What is still left for the pass is the plan no run anywhere can hold, and that plan is not
  recorded now: `HV_TRANS_CACHE_PACK` (off unless asked, `1` or `on` restores the pass) gates
  `compact_locked`, and without it the failing plan costs only the re-translation its block pays
  the next time it runs. The pass kept its log line and its shape (lowest source up, entries in
  place) for the boot that turns it on.
- Verified on the build Mac: `tests/test_trans_cache.c` gains the case — every other plan marked as
  come-back so the turn-over leaves single-plan holes, a 4 KB plan that no run anywhere fits, add
  refuses it with the knob unset and packs it into place with the knob set, its words read back —
  and reports 0 failures. Not booted in a guest here: the next cache-on log should read no
  `packed a scattered arena` line at all, and the turn-over lines should be the only cache cost
  left.

### A turn-over no longer moves the arena, which was the engine's longest stall
- The log of 2026-12-23 (iPad Pro M4) has eight turn-overs of `1175` to `8746 ms`, every one of them
  `move` (`making room took 8746 ms (dropped 96835 plans, 0 to the ring, moved 192.0 MB, 291496
  entries; pick 0 ms, ring 0 ms, move 8743 ms, index 2 ms)`), 29.6 s of a 617 s session spent with
  the guest stopped. The perf window that held one of them reads `blocks/s 0`, `GPU frames/10s 0`,
  `display swaps/10s 0` and `process CPU ms` up by 1120 in 10.16 s: nine vCPUs parked on the cache's
  lock while the thread that held it faulted through pages the memory compressor had taken (that
  log's `phys` 5220 MiB against `resident` 3816 MiB), not a copy at 22 MB/s. The same 192 MB took
  under 100 ms earlier in that session, when the process was small: the bytes never changed.
- Making room now frees the bytes of the plans it drops and moves nothing. The arena carries a free
  map, one bit per eight bytes (`free_map`, `HV_TC_UNIT` in `core/trans_cache.c`, `core/trans_cache.h`),
  set for the bytes a dropped plan leaves and cleared when a plan takes them, so a hole's neighbours
  joining it is what a set bit already says -- no sorted run list, no merge, no `qsort` per turn-over.
  The in-place compaction, the run detection that fed it and its out-of-order `qsort` path are gone;
  what is left of that code is `compact_locked`, the packing pass that runs only when the free bytes
  are there but no run of them is the size of the plan that wants one, and it says so in the log
  (`packed a scattered arena in N ms`) because it is the one thing left that moves a plan.
- It frees half the arena per turn-over instead of a quarter (`make_room_locked`). The quarter was
  the price of the compaction -- three quarters then had to be moved down -- and a drop is a run of
  bits now, so the fraction only decides how often a turn-over happens: half of the retention window
  for half the turn-overs. It is one number if a log says the window matters more.
- `arena_live` is what the plans hold, and it is what "half full" means now: the recording gate
  (`core/translate.c`, `record_plan`) and the megabytes in the stats and save lines read it, because
  with holes in the arena the high-water mark `arena_len` says nothing about how much is worth
  defending. A dump copies the plans it holds rather than the whole arena (`hv_trans_cache_dump`),
  so a save no longer copies the holes; the copied blob's own offset is what a plan's `plan_off`
  carries until the file's order is laid over it.
- Verified on the build Mac (arm64, Apple clang 21): `tests/test_trans_cache.c` reports
  `trans_cache: 0 failures` with no `packed a scattered arena` line anywhere in it, the other test
  binaries that link the engine (`test_mmu`, `test_exc`, `test_shutdown`, `test_jit`, `test_mem`)
  pass, and `make ios-sim-lib` compiles `core/trans_cache.c` and `core/translate.c` for the app.
  Three bugs were found that way and fixed before this landed: the search for a run did not wrap
  round the end of the map, it restarted a run at every word of the second pass instead of only at
  the wrap, and the unit had to be eight bytes rather than sixteen -- a dump packs blobs at `align8`
  offsets, so a sixteen-byte unit would have freed the last bytes of the plan before a loaded one.
  Not booted in a guest here: what says this worked is the next log, where `making room took` should
  be under 100 ms or absent and `freed` should be about half the arena.
- Also fixed with it: two tests in `tests/test_trans_cache.c` filled the arena with a loop that
  expected the fill to stop, which it no longer does now that the arena always takes another plan.
  They stop at the plan that leaves less than one plan's room, which is the state they were written
  against.

### The Touch Bar is a padded popup, and its touches land where they are made
- The Touch Bar strip was drawn edge to edge over the keyboard with its height worked out from
  `full.width - 16`, while its picture was fitted into the full window width and a touch's x was
  divided by that wider frame: on a window wide enough for the 26-point minimum not to clamp the
  height (landscape), every touch reached the Mac left of where it landed, by more the further
  right it was — up to 8 points at the right edge, about 15 pixels along the 2170-pixel strip. It
  is a floating popup now: a black rounded rectangle (12-point corners) with 6 points of padding
  round the picture, 16 points in from the window's sides and 8 points above the keyboard. A
  touch's x is read over the picture's own frame, which spans the popup's inner width, so 0..1
  across it is 0..1 across the Mac's strip (`ios/Henge/TouchBar.swift`).
- The popup wears the display's faint rim (`Color.white.opacity(0.16)`, 0.5 pt) only in landscape,
  where it floats over the Mac's picture; upright the window behind it is already black, so the
  black fill meets it without a line (`ios/Henge/TouchBar.swift`). The waiting strip is the same
  popup and closes downward whole, rim included. The typing loupe leaves the popup and its gap
  their room (`loupeRoom` in `ios/Henge/SessionView.swift`).
- Not viewed on a device here: this sandbox has no Swift compiler, so the layout and touch mapping
  were checked by reading the code only.

### HV_RAM_NO_LEDGER=1 now uses anonymous in-footprint RAM
- `HV_RAM_NO_LEDGER=1` used to skip only the no-footprint allocation, so the app's always-present `HV_RAM_FILE` (`ram.tmp`) made guest RAM file-backed -- the shape that runs at a few thousand blocks/s and never draws a frame. It now skips the file-backed path too, so a no-ledger run lands on anonymous in-footprint RAM (`devices/vmapple.c`). `test_devices.c` and `test_vm_lifecycle.c` updated for ram_fd == -1.
- `HV_RAM_NO_LEDGER` now defaults to 1: guest RAM is anonymous in-footprint unless `HV_RAM_NO_LEDGER=0` is set, so the reclaim-prone out-of-footprint region and the file-backed path are opt-in (`devices/vmapple.c`).

### A turn-over names its cost, keeps every plan after a load, and rebuilds its index in O(entries)
- The `0.3.5 (101)` log of 2026-12-22 (`henge2.log`, iPad Pro M4, 10 turn-overs) shows the
  `making room took` lines still at 1512 to 4599 ms with `HV_SPILL_DROPS` off and every one of them
  `0 to the ring`: the ring writes were not the whole stall. So the line now carries the phases it
  spent the time in: `... moved 192.0 MB, 295219 entries; pick N ms, ring N ms, move N ms, index N ms`
  (`core/trans_cache.c`).
- The index rebuild was the part that grew with the guest's code: the content table put every plan of
  a guest page into the open-addressed probe run itself, one cluster per page, so building it cost
  entries x blocks on one page probes -- and a turn-over builds it again with the cache's lock held,
  which every CPU placing a block waits on. It is now one slot per (page, flags) heading a chain of
  that page's plans (`content_next`), newest first, still bounded at `HV_TC_PAGE_PROBES` entries a
  lookup, and O(entries) to build (`core/trans_cache.c`, `core/trans_cache.h`). Both tables are sized
  for the whole entry table, so the mid-boot rebuilds at every power of two are gone too. On this
  sandbox (x86-64, gcc -O3, 296k plans in a 256 MB arena): the index took 55-125 ms at 512 blocks   a page and 318-364 ms at 4096 with the old layout, and 7-20 ms at either with the new one; the move
  is about 25-50 ms before and after. Adjacent survivors now move as one run instead of one `memmove`
  each (up to ~295k calls a turn-over saved; `move` stayed about 25-50 ms here).
- A turn-over on a cache loaded from a file could damage the plans it kept: the dump groups the
  blobs by guest page and VA while the entry table keeps translation order, and compaction in entry
  order moved a blob over the source of one not moved yet (the `0.3.5 (101)` log's single
  `trans cache: plan at va 102652c9c: ... decoded again` after the first turn-over of a loaded
  cache is that path). The turn-over now checks the order and moves an out-of-order cache from its
  lowest source up, then writes the entries in their own order again. `tests/test_trans_cache.c`
  covers it: after a load, plans with distinct contents and lengths across interleaved pages go
  through repeated turn-overs, and every survivor must parse with its own words and be found by
  `hv_trans_cache_find_key`; that check fails twice on the previous `core/trans_cache.c` and passes
  now.
- Verified here: `core/trans_cache.c` compiles clean with `gcc -std=c11 -Wall -Wextra -O2`,
  `tests/test_trans_cache.c` reports `trans_cache: 0 failures` (with a small `clock_gettime_nsec_np`
  shim, as this sandbox has no clang or arm64 SDK), and `build/test_trans_cache` is not the build
  Mac's binary. Not booted in a guest: the next log's `making room took` lines are the measurement,
  and their `pick`, `ring`, `move` and `index` milliseconds will say whether the device's seconds
  are the move (page faults or memory pressure), the index, or something outside this function.

### auxdump: what a Mac's auxiliary storage holds, the NVRAM banks Clear Errors refuses included
- A user's Mac booted once through Setup (it died after language and region were chosen) and
  every boot since panics inside iBoot Stage 2 with `stack corrupted` — the same stacktrace on
  both identities it was given, before the kernel, with the AES ring holding a queued command.
  What changed between the good boot and the rest is something Setup wrote that persists, and
  the one thing iBoot Stage 2 reads that early is NVRAM: the guest's macOS keeps it in
  `auxiliary.bin`, and iBoot reads it through the bdif before anything else. The app's own
  *Clear Errors* agrees something is there and wrong: its scanner found no store it accepts
  (`neither 3VVN nor 2nvram`) — and it refuses a malformed bank and changes nothing, so the
  store the guest wrote could not be read anywhere.
- `tools/auxdump.c` (read-only, debug tool) dumps what is actually there: every place after the
  16 KB header that starts a bank, valid or not — a CHRP bank's signature, checksum, stored
  adler32 against the one its bytes now give, its partitions and every `name=value` entry in
  them; a v3 store's records with their state bytes and CRCs; and the later banks of a store,
  as Clear Errors walks them. The parsers are `host/diskgrow.c`'s own, included whole, so what
  it calls a bank is what the app calls one. A bank whose bytes changed under its checksum is
  named so, with the entries that still read shown beside the verdict — the report to ask for
  is `auxdump auxiliary.bin` of the reporter's file.
- Verified on the build Mac: `make build/auxdump` compiles clean, `--make-chrp` and `--make-v3`
  write known-good stores (two banks each, after the 16 KB header) that dump in full, a zeroed
  file reports `the guest has never written NVRAM`, and a bank with one entry byte zeroed under
  its checksum is refused by the scanner and shown anyway — the entries that still read, and
  `the bytes and the checksum disagree`.

### The display's larger modes are kept apart from the selected size, so scaling fits
- Picking any scaling denser than the default in macOS 27's Displays settings drew the
  desktop past the device screen: only its top-left part showed and the rest ran off the
  edges. The mode list had the selected size first and More Space's 6/5 and 3/2 modes
  (2304x1296 and 2880x1620 for a 1920x1080 screen) after it, and the guest takes the
  first mode as its screen's own: a mode larger than it is unexpected, and the guest
  scaled the bigger frame off the smaller preset. Reordering the ladder to descend from
  3/2 made the first mode the largest, but that put the guest's boot mode (and its
  pointer's grid) on 3/2: the pointer broke and the larger-text modes did not scale.
- The selected size is first again — the guest boots in it, its pointer grid and
  default scaling match the app — and the larger modes are kept apart from it: the
  ladder runs the selected size, then the smaller modes (2/3, 1/2), then the larger
  modes (6/5) with the largest (3/2) offered last as its own max
  (`devices/pvg_lite.c`). The old driver still reads the selected size alone, and the
  panel's physical size (mm) is still the selected size's, so the density macOS works
  out and its HiDPI options stay the ones the app chose. `tests/test_pvg_mapper.c`
  checks the five modes: the selected size first, 2/3 and 1/2 next, 6/5 and the
  largest 3/2 last. The next boot's Displays settings should list the three scaled
  options again, each fitting the device.

### Native touch: a lag no longer ends the session, and a re-agreement does not replug the touchscreen
- The ready session lived on three seconds of the companion's reports: Henge's own busy
  moments — a menu, a laggy frame — stalled the transport past it, the session was torn
  down, and the re-setup that followed was the pointer hang of fifteen seconds and more.
  The window is fifteen seconds now (`HV_TOUCH_READY_SECONDS`, `host/native_touch.c`), the
  companion's own watchdog releases fingers after two seconds of silence instead of 0.7
  (`tools/henge-touch-agent.swift`), and the touchscreen's held-contact watchdog lifts a
  contact after ten instead of three (`devices/xhci.c`) — a busy moment is not a dead
  companion on any of the three.
- An expired session is disarmed, not torn down: the touchscreen stays attached and the
  epoch stands (`host/native_touch.c`), and re-enarming re-arms the same session (`status`
  waiting, the epoch kept) — the companion's report-rate and association waits answer on
  their first look and the setup is one round trip, where a replug's USB enumeration was
  the fifteen seconds. The detach and the new epoch are left to the calls that mean them:
  a stop, a failed setup, a transport swap. The companion skips the replug when the
  device is already attached (`tools/native-touch/USBTouchTransport.swift`).
- A timed-out session re-arms itself now (`ios/Henge/NativeTouchSession.swift`): the old
  path spun on the timeout forever without ever asking again, so a kill was final until
  the user toggled; a device failure retries bounded as before, two seconds between tries.

### The USB touchscreen is the HengeVM MultiTouch
- The Mac's port-4 touchscreen named itself "Henge touchscreen", made by "Henge", beside
  the keyboard and the pointer, whose maker is "HengeVM" (`devices/xhci.c`): the family's
  own devices read as one maker and the touchscreen did not. It is `HengeVM MultiTouch`
  now, made by `HengeVM`, like the keyboard and the USB pointer; its serial stays
  `HengeTouch1`, which is the name the touch companion's log names the device by.

### A pass that loads a texture nothing has written loads zeros instead of undefined memory
- The `0.3.5 (101)` log of 2026-12-22 (a macOS 15 guest) shows the artifact source plainly: `pass loads ref 29
  (960x24 format 80): a texture with no memory behind it, and nothing has written it`, and the same for the
  88x48, 1832x48, 44x24, 1876x24 and 1920x24 strips — exactly the menu bar and the notch shelf macOS 15's
  WindowServer samples in its composite pass. Until a pass stores into a texture with no guest memory behind it
  (a heap's, or one made private outright), or into a private copy that was never filled, a `Load` there reads
  private Metal memory, which is undefined: whatever stale bytes were there are composited onto the screen. The
  two checks only named the pass in the log (`devices/pvg_metal.m`).
- Both now load defined zeros instead: the attachment's `loadAction` becomes `Clear` with a zero clear color
  (transparent black; depth 0, stencil 0), so the read is what fresh memory would have returned. The clear
  writes the tile for that pass only — the store action still decides what reaches the texture, so with
  `DontCare` nothing does and the next load clears again rather than marking the texture written. The unfilled
  copy's check also no longer skips a texture whose rows were found missing earlier: those load undefined memory
  all the same. The messages keep their names, with `; loading zeros` on the end, so a log still traces what was
  read as nothing.
- Verified on the build Mac: `make -B build/pvg_metal.o build/ios/devices/pvg_metal.o` compiles clean (the three
  `-Wshadow-ivar` warnings on `base` are pre-existing), `build/test_pvg_surface` reports 27 checks, 0 failures
  and `build/test_pvg_mapper` 47 checks, 0 failures. `build/test_pvg_lifecycle` cannot run here ("Metal replay
  unavailable; lifecycle test cannot run", the build Mac refuses the guest RAM footprint, as before this
  change). Not booted in a guest: the next macOS 15 log is the measurement — those `pass loads ref` lines should
  now read `; loading zeros`, and the menu-bar/notch garbage should be gone.

### A decoded picture tells the host copy of its surface that it is stale, so a still wallpaper's tile is not green
- The log of the user's own iPad (`0.3.5 (101) 78bc7ef`, Sequoia guest) has the video decoder sound — `vtdec: end`
  reads 220 frames decoded, 0 failed to decode — and every still wallpaper's tile going in: `decoded a 1024x1024
  tile ('420f')` with 8931 of 10382 sampled luma samples lit, `the picture is written into the guest's surface`.
  What those tiles land in is a two-plane surface, which Metal makes over an IOSurface only, so the host keeps a
  copy of the guest's planes (`surface N: format 540 on plane 0 cannot sit on its pages; host copy`). That copy was
  left to `sync_iosurface` at the next draw that lists the surface, and the draw is throttled
  (`HV_PVG_PAGE_CHECK_MS`, 16 in this log): a tile decoded into its surface and drawn once inside that interval was
  sampled with its planes still zero, and a zero YCbCr plane is green (Y, Cb, Cr all 0 is (0, 135, 0)).
- The decoder writes the picture into the surface's guest pages itself (`devices/vtdec.c`'s `lent_write`), so it is
  the one that knows the copy is stale. `HvVtdecLent` gains `wrote`, called once the picture is entirely in
  (`devices/vtdec_wire.c`'s `hv_vtdec_write_lent`, after `close`), and `devices/vtdec.c` answers it with
  `hv_pvg_lite_surface_written`: `hv_pvg_metal_surface_written` makes the copy on the worker then and there, in the
  order the guest learns the picture is there, so it is over before the draw that follows. The per-plane hashes
  stay the gate, so only the planes the decoder wrote go over and a plane the GPU drew into is left alone.
- Where there is nothing to tell, nothing happens: no Metal side, or a surface the host has not made a copy for yet
  (that one is built from its pages as it always was, so it already holds the picture).
- Verified on the build Mac: `build/vtdec.o`, `build/vtdec_wire.o`, `build/pvg_lite.o` and `build/pvg_metal.o` compile
  clean (the three `-Wshadow-ivar` warnings on `base` pre-existing), `build/ios-sim/devices/` likewise,
  `build/test_vtdec` passes (`all pass`, its new check reading `f.told == 1 && f.wrote_id == 12`) and
  `build/test_devices` reports 550 checks, 0 failures. Not booted in a guest: the next Sequoia log is the
  measurement — the still wallpapers should show their colours, and `HV_PVG_PAGE_CHECK_MS` no longer decides it.

### A multi-plane surface's plane goes into its host IOSurface by the GPU, not by the CPU
- The formats the wallpaper and video use are the two-plane Metal ones (542 `RGB8_444_2P` on the
  444f tiles, 540 `RGB8_420_2P` on the 420f ones, 503 `YCBCR8_444_2P` on the 4K surface): Metal
  makes them over an IOSurface only, so a surface of one keeps a host copy of the guest's pixels
  and cannot sit on its pages (`devices/pvg_metal.m`'s `makeMappedTexture`). The copy stays, but it
  was a `memcpy` of every changed plane on the worker thread that also encodes the draws — up to
  16.6 MB for the 4K surface, twenty times a second while the GPU reads it.
- Each changed plane now goes over in the exec's own command buffer, as a blit from a linear R8 or
  RG8 view of the guest's pages into the host surface's same plane (`blit_plane`), so the frame's
  pixels never pass through the CPU. A plane either side cannot make a view of — rows off this
  host's `minimumLinearTextureAlignmentForPixelFormat`, a plane wider than the guest's rows — is
  still copied on the CPU, so a shape this host will not take behaves as before. `HV_PVG_GPU_SYNC=0`
  turns it off.

### The spill stops writing every block the guest translates, and a turn-over stops writing at all
- The boot of build `7f4c466faa98` said which of the two writes was the freeze. The cold budget held
  exactly (`spill wrote 1538211 (cold 64.0 MB)`), so the rest were the arena's drops: 1.4M plans,
  ~900 MB of flash in one boot, written inside making room with the cache's lock held, which is what
  every CPU placing a block waits on. Its new line reads `making room took 2600 ms (dropped 90966
  plans, moved 192.0 MB, 318630 entries)`, `3827 ms`, `2312`, `1914`, `1596`, `1479` — and `108 ms`
  for the same turn-over with less written behind it. What those writes bought was `replayed
  963730`, each of a plan used once, against some 30M blocks the boot translated: about 3% of the
  work, for the stall and the flash. So a drop is not written any more unless `HV_SPILL_DROPS=1`
  asks for it (`core/trans_cache.c`); the gate's cold plans still go in, and what an earlier boot
  left in the ring is still replayed. What making room drops is not counted against the cold
  budget: the arena turning over is the rate the ring is sized for.
- The turn-over's own line now says how much of it was the ring: `making room took 2600 ms (dropped
  90966 plans, 0 to the ring, moved 192.0 MB, 318630 entries)` (`core/trans_cache.c`).
- The release no longer waits for the flash. It was `MS_SYNC` over everything written since the last
  release, and once the ring has wrapped that range is the ring itself (2 GB): seconds of writing
  held on the translation path, with every CPU placing blocks waiting behind it. Pages are handed to
  the kernel with `MS_ASYNC` as they are written and given back (`MADV_DONTNEED`) from the low end of
  what is owed, at most `HV_SPILL_RELEASE_MB` (64 MB) a call — so what a call gives back was written
  at least that far back and has reached the file by then. A page still dirty when it is given back
  is kept by the kernel, not lost, and a record torn by a kill is refused by its own sum
  (`core/trans_cache.c`).
- The save line names the cold part as well: `spill wrote 18140 (cold 12.0 MB), replayed 12190,
  promoted 40, evicted 0`, so a log with `HV_STATS=0` says how much of the budget the boot spent
  (`core/machine.c`, `docs/trans-cache.md`).
- Verified on the build Mac: `make -B build/trans_cache.o build/ios/core/trans_cache.o
  build/translate.o build/ios/core/translate.o build/machine.o build/ios/core/machine.o
  build/dispatch.o build/ios/core/dispatch.o build/test_trans_cache build/test_jit` compiles clean,
  `build/test_trans_cache` reports 0 failures (a drop with `HV_SPILL_DROPS` unset leaves
  `spill_written` at 0 and the plan unreadable, and the same drop with it set writes the plan and reads
  it back; the cold budget is covered by setting `spill_cold` past its cap), and `build/test_jit`
  reports 0 failures. Not booted in a guest: the next log's `making room took` lines are the
  measurement, and `spill wrote` should fall to about the cold plans alone.

### The start's press gives along the finger, and the flight never leaves two previews behind
- The hero slot's emptiness read the root's zoom flag, passed down as a property: on a
  lift the hero re-rendered from its own observation of `BootFlight` in the same pass
  the root's flag propagated, and with the stale flag it kept the picture drawn under
  the flying copy — two previews at different scales until the root's update landed.
  The flight's own Mac is the truth about whether a copy holds the picture now, and the
  flag's plumbing is gone (`ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).
- The press's give inward rode only the surrounding transaction, which the settled
  page's cancelled one stripped — the picture snapped to its giving size instead of
  scaling along the finger. The bounce's curve is carried on the change itself now,
  the same ease-out the lift's rise and a close's bounce take
  (`ios/Henge/HomeView.swift`).

### The video decoder's waiting frames grow with the guest's, and a decoder that fails a frame is remade
- The `0.3.5 (101)` log of 2026-12-22 (`HV_VTDEC_TRACE=1`, 63030 lines) had one 4K HEVC session
  send 856 frames, ask for 81 buffers, decode 14 and fail 67 with `decoder returned -12909`
  (`kVTVideoDecoderMalfunctionErr`) — and not one success after the first failure at line 14366.
  The frames were not failing the decoder: they were never reaching it. A session holds one frame
  in flight and kept at most 8 behind it, and the guest sends them about ten times faster than it
  lends output buffers, so 775 of the 856 were answered `kVTVideoDecoderBadDataErr` and dropped
  before a decode. Frames 181 and 182 are dropped at lines 14224 and 14333, and the first decode
  after them — the buffer for request 164, line 14355 — is the first `-12909`: a frame missing from
  the hardware decoder's reference frames leaves every frame that references it failing, and the
  stream's decoder was never remade, so the other 66 failed the same way on it (`devices/vtdec.h`'s
  `HV_VTDEC_LATER` was 8; `devices/vtdec_wire.c`'s `answer_dfrm`).
- The waiting frames are now a queue that grows with the frames that arrive, up to
  `HV_VTDEC_LATER_BYTES` (32 MB of sample buffers; a sample buffer is kilobytes, a picture is not),
  so nothing is dropped while the guest takes its time to lend a buffer, and the reference frames
  stay whole (`devices/vtdec.h`, `devices/vtdec_wire.c`'s `later_room`).
- A frame the decoder fails is tried once more on a decoder made fresh from the stream's own
  parameter sets, as a tile was; one that fails it too drops the decoder and leaves the stream
  waiting for a keyframe, which makes it anew, instead of failing every frame the guest sends on a
  decoder that cannot go on (`devices/vtdec_decode.c`: `VtStream.broken`, and the retry no longer
  needs the frame to be a pooled tile's).
- The same log's 14 frames that did decode are 462 to 438194 bytes of access unit and read
  82110 of 82123 sampled luma samples lit, so the decode itself was sound and the wallpaper's
  tiles (84 × 512x512 `444f`) never failed — the frame path is what dropped them.
- Verified on the build Mac: `make -B build/vtdec.o build/vtdec_wire.o build/vtdec_decode.o
  build/ios/devices/vtdec.o build/ios/devices/vtdec_wire.o build/ios/devices/vtdec_decode.o
  build/test_vtdec build/test_devices` compiles clean, `build/test_vtdec` passes (all pass; its
  hardware round trip is skipped, this Mac's VideoToolbox encoder cannot open, -12903) and
  `build/test_devices` reports 550 checks, 0 failures. Not booted in a guest: the next log's
  `vtdec:` lines say whether the 4K frames reach the decoder (no `kVTVideoDecoderBadDataErr` drop
  of frames sent ahead) and whether any frame fails at all.

### The Image4 panic was the root's rom insert after iBoot's finalize: the tall menu bar stays, the rom is off unless asked for
- This boot (`c6342ef395bc`, 22:01) loaded nothing: `trans cache: no file at ... yet; translating
  everything once`. The previous run died at 15 s (its last lines are the JIT attach), before the
  cache's first save (300 s, on backgrounding, or at the machine's end), so nothing was replayed
  and the guest panicked anyway: `opendirectoryd`, the same pc/lr as every failing boot (kernel
  text exec + `0x8b3b48` / `0x8b3b28`), a kernel data abort reading at `far` = a guard page's
  first byte + 1, element `kalloc.type.var2.128` (an older panic text still in RAM, Boot
  `0x6b21f1e7`, has the same pc/lr with `early.kalloc.288`, access 14338 bytes past). So the
  replay is not the (only) cause; the replay fixes of the last build are still unexercised, and
  this boot wrote 315124 plans (213.1 MB) at its end, so the next boot with the same build is
  their first test. Guest RAM was still outside the footprint (`guest RAM (6144 MB) is outside
  the footprint`), so `HV_RAM_NO_LEDGER=1` skips that for a boot.
- What the guest prints about that other panic is exact: the `Probabilistic GZAlloc Report` names
  the allocation the read landed past: `kalloc.type.var2.128`, element `[0xfffffe2305d93f80,
  0xfffffe2305d94000)`, out-of-bounds (high confidence), access 2 bytes past (`far
  0xfffffe2305d94001`); the older panic text in RAM (Boot `0x6b21f1e7`) has the same pc/lr with
  `early.kalloc.288`, access 14338 bytes past. Both backtraces go through `AppleVPKeyStore` and
  `IOCryptoAcceleratorFamily` (the first through `AppleS8000AES`), and both the panic's `x21` and
  `x16` (`0x2bad` in the top half of `x21`) point at the element's guard page. The guest kernel
  (or kext) reads out of bounds of a kalloc element at that one instruction every time; the
  signature fits a zeroed guest object as much as a guest bug. The log has 7455 MiB physical,
  the app's footprint 2828 MB at 96 s (1590 MB JIT, 213 MB trans cache) and the guest RAM
  6144 MB more, outside it.
- The rest of that log named the Image4 panic's cause: the account-compatibility hook's first
  lines read `apsd reads VMM=0 (the kernel's own answer was 1)` and `WindowServer reads VMM=1
  (the kernel's own answer was 1)`, so the guest answered a virtual machine -- until
  `hengevm: device tree: root gains rom` and `hengevm: device tree (final) at RAM +3260000:
  rewrote 6 strings` were logged, and the next hook line says the kernel's own answer at the
  block `fffffe0028a71b88` was 0. The insert had moved the finished tree's tail (the root's
  44-byte rom moved every child node, /chosen among them), and the kernel's device-tree
  pointers point into the bytes that moved: the hook took 0 for `not the vmm-present handler`
  and stood down, the guest answered bare metal, and Image4's manifest check died with
  `non-sensical crypto hash method` (`syspolicyd`, `AppleImage4`/`AppleVPBootPolicy`/
  `AppleVPCredentialManager`, Boot `0x6b29a300` and `0x6b29a63a`). The hook's stand-down flag
  was a function static the next boot never cleared; it is reset per boot now
  (`host/legacy_vmm.c`), so boots 2 and 4 ran with the hook gone.
- The regression is the rounded-corners commit, `41c18ae` (12-16, "Wait for iBoot to finalize
  the device tree, spend trans-cache marks, fit device corners"): its `settled_at`/`ready` wait
  deferred every insert (and a grown slot) to 20 ms after iBoot has finalized the tree, when
  the kernel is already starting and reading it. The `/product` display identity insert was not
  the culprit: the tall menu bar worked at its old timing (the first poll after `boot_args`
  names the tree, while iBoot still runs), and that is the code the commit changed around --
  it was the only insert before `366ddf9` (12-14). What moved `/chosen` after the kernel had
  the tree is the root's rom insert: it has to wait for iBoot's finalize because it moves
  every byte after the root's properties, and that wait puts it after the kernel starts.
  `9991908` (12-18, "the display's corners are the device's") is in place and stays: its
  `display-corner-radius` writes (and `artwork-device-subtype`'s 1665 for the Airs, the
  `model-number` prefix) move nothing (`want_island_pt` comes from the cut-out dimensions in
  `hv_platform_model_display`, not from the DisplayID table that commit extended).
- Boot 2 (4 CPUs, cache version 10, 315124 plans replayed) died ~9 s in with that Image4
  panic; boot 4 (`HV_RAM_NO_LEDGER=1`, file-backed RAM -- `the region outside the footprint
  was refused` -- 21601 plans replayed) ran ~2.5 min, to the login screen, then the same
  panic: file-backed RAM does not stop it. Boot 3 (270616 ms) sat in iBootStage1 (no kernel;
  stopped by the host, halt reason 3), and its cache file (321948 plans, 211.2 MB, boot 2's)
  was refused as `from another build or another set of engine settings` -- the probe's bug: it
  read the plan count at +16 as the fingerprint (the fingerprint is at +8, the count at +16).
  `hv_trans_cache_load_why` now names the check that refused a file, and the log's line prints
  it (`core/trans_cache.c`, `core/trans_cache.h`, `core/machine.c`).
- The two inserts are split now (`host/dt_fixup.c`): the `/product` display identity is back
  at its old timing -- inserted on the final tree `boot_args` names, at the first poll after it
  is named (no wait for iBoot's finalize, no knob), so the tall menu bar and the island are on
  as before `41c18ae`. The root's rom insert is the one that waits for iBoot's finalize
  (`grow_ok`, the `ready` gate), so it is off unless `HV_DT_INSERTS=1` (or `on`) asks for it;
  nothing needs it, since the guest's ROM already comes from `/chosen`'s
  `mac-address-ethernet0`, which iBoot resolves from the config region `vm.c` fills with the
  same NIC address. A grown slot still waits for iBoot's finalize, and in-place writes are
  made either way: the identity strings (serial, board serial, model, chip, board, model
  number, UUID, ROM where the tree carries a slot), the display keys a tree already carries,
  the compatible list and the display corner. `host/dt_fixup.h` and `docs/architecture.md` say
  the same.
- Verified on the build Mac: `make -B build/trans_cache.o build/ios/core/trans_cache.o
  build/machine.o build/ios/core/machine.o build/dt_fixup.o build/ios/host/dt_fixup.o
  build/test_trans_cache build/test_dt_fixup` compiles clean, `build/test_trans_cache` reports
  0 failures and `build/test_dt_fixup` passes (the display identity insert runs with no knob;
  the rom tests set `HV_DT_INSERTS`, and the rom test checks the default off). Not booted in a
  guest: the next boot should keep the tall menu bar and the kernel's own vmm-present answer
  1 (so the account hook stays on), and `HV_DT_INSERTS=1` is the A/B for the root's rom.

### The Details page's Done is the real bar button, and the bar's row stops counting
- The Details sheet's Done stays the system's own toolbar button (`ios/Henge/SessionView.swift`)
  — no stand-in — but the bar it lives in no longer counts its row in the page's spacing:
  the page's content runs under the clear bar (`ignoresSafeArea` on the scroll view), so
  the title rests at `Desk.pageTop` as on every page, and the pinned title climbs to the
  row the system's floating Done occupies (`Desk.detailsPinTop`, `DeskSubtitle`'s `pinTo`,
  `DeskPageEdge`'s `pinnedTop`) instead of hanging a row under it. The bar's empty strip
  still answers touches first, as it always did.

### Replay: a content hit keeps the RAM base and its code map as they are, and a promoted plan's blob is built before making room
- A pool value that was a host pointer is stored as its region, its kind and an offset, and a content hit (the
  same VA and bytes in another physical page) moved each of them by the page delta. The RAM region's base and
  its per-page code map are offset 0 there, and they are the same pointer at every page of the region: the
  emitted IC IVAU works the page index out as the access's host address less the base, so a base moved with
  the page made the code read the code map of the page the plan was made in, and a content hit was refused
  for every block whose page was not the region's first (`use_plan`'s moved case treated the base as a value
  that names a page). Placement now leaves offset 0 where it is, checking only that the new page is in that
  region (`core/translate.c`); a value that names a page keeps its checks and moves by the delta as before.
  `HV_TRANS_CACHE_VERSION` is 10 (`henge-trans-10`), so a version 9 file is made again
  (`core/trans_cache.h`).
- Making room for a new plan moved the arena's blobs and appended the plans it dropped to the spill, and
  the plan being added was written afterwards from a view it still held: a plan the spill handed back and
  the replay was promoting views its record in the spill, and the ring appending what is dropped can wrap
  over its oldest records, so the plan written could be another record's bytes; a plan of the arena itself
  would have moved under the copy. `add_plan_locked` now builds the blob in the thread's own buffer before
  making room, and copies it into the arena once there is room (`core/trans_cache.c`).
- Verified on the build Mac: `make -B build/translate.o build/ios/core/translate.o build/trans_cache.o
  build/ios/core/trans_cache.o` compiles clean (only the pre-existing `s->base` comparison warning),
  `build/test_trans_cache` reports 0 failures, and `build/test_jit` passes (12 programs x 2 seeds, 0
  failures, 360 blocks). Not booted in a guest: the next loaded-cache boot is what says whether a replayed
  plan runs right, and whether the log names a refused plan (`HvStats.plan_bad`) at all.

### The multi-plane surface's change check samples each plane at most 2048 times
- The log of build `0.3.5 (101)` shows the video decoder fixed: `vtdec: end` reads 236 requests
  answered, 0 refused; 80 frames decoded, 0 failed to decode, and both wallpaper sessions written
  into the guest's surfaces (44 512x512 `444f` tiles and 36 1024x1024 `420f` tiles). What is left
  in it is the multi-plane surfaces' host IOSurface copy: the guest's two-plane Metal formats (542
  `RGB8_444_2P`, 540 `RGB8_420_2P` and 503 `YCBCR8_444_2P`) cannot sit on the guest's pages, so
  every wallpaper tile surface is a host copy (`pvg-metal: surface N: format 542 on plane 0 cannot
  sit on its pages; host copy`), and `sync_iosurface` compared its planes' bytes every 50 ms
  (`HV_PVG_PAGE_CHECK_MS`, `hash_bytes` every 64th byte: 276,000 samples for the 4K surface 15's
  17.7 MB chroma plane, 24,000 for a 1.5 MB `420f` tile and about 1.8M samples of all of them
  every 50 ms). The check now samples a range at most 2048 times (`hash_range`, still at least
  every 64th byte), so the 4K surface's planes cost a 67th to a 135th of that, a `420f` tile a
  sixth and a `444f` tile a third (330,000 samples of all of them), and a redrawn picture, which
  changes whole rows and pages, is caught as before.
- `devices/pvg_metal.m` (`hash_range`, `guest_hash`, `sync_iosurface`). Not run on a device: the
  next log's `pvg-metal` lines and image times say how much it helps; the two-plane formats still
  take the host copy (`newIOSurface`).

### A wallpaper tile that fails on a pooled decoder is tried again on a fresh one
- The log from build 40fd8b2 shows the hardware decoder decoding the tiles it shows directly
  (`decoded a 512x512 tile ('444f')` and `('420f')`, written into the guest's surface), but the
  first boot's `vtdec: end` reads 166 frames decoded, 208 failed to decode: the failures came
  after the log's 1000-line cap, the desktop wallpaper's first 48 tiles having used it up. With a
  failed tile the guest's CMPhoto fell back to software HEVC decoding (blocks/s 80-90 k with
  `GPU frames/10s 0` for minutes with the display still), the long wait in the Settings
  Wallpapers pane.
- The wallpaper HEICs decode many tiles in one guest session; the pool had kept the first
  session's decoder and reused it for the next stream whose parameter sets matched, and a tile
  the reused decoder failed was not retried. `devices/vtdec_decode.c` now pools only a tile
  session that decoded one tile (a desktop wallpaper's one session per tile), drops a multi-tile
  session's decoder with its references, and retries a tile a pooled decoder fails once on a fresh
  decoder of the stream's own, logging the failure and the fresh decoder past the cap (8 lines).
  `devices/vtdec_decode.h`, `docs/architecture.md`. `tests/test_vtdec.c` (all pass) and
  `tests/test_devices.c` (550 checks, 0 failures) pass on the build Mac, the iOS simulator objects
  compile. Not yet booted with this build: the next log's `vtdec: end` line (0 failed to decode)
  and the `blocks/s` while the Settings Wallpapers pane loads say whether it is fixed.

### Apple Account sign-in daemons answer as a Mac
- The account compatibility policy routed the account, activation and App Store daemons, but
  not `AppSSOAgent`, `AppSSODaemon` or `itunescloudd`: the macOS 27 boot log shows all
  three reading `kern.hv_vmm_present` = 1 while the Mac signs in (with `akd`, `adid`, `apsd`,
  `System Settings` and `AppleIDSettings` reading the policy's 0), so the SSO and iCloud
  paths still saw a virtual machine when the Mac is validated during login. The three are
  in the policy's list now (`host/legacy_vmm_policy.c`), and `tests/test_legacy_vmm.c`
  checks them with the other account and cloud services.

### The hero picture gives for the Start press, and the slot follows the flight itself
- Pressing Start drew the flying copy at 95% over the hero picture that stayed at 100% —
  two bezels, one inside the other. The press now holds the hero's own picture
  (`BootFlight.pressed`, no copy drawn) and gives it inward on the bounce, so the copy that
  takes over at the lift is the same picture at the same size, one bezel.
- The hero slot's emptiness was read from the root's `zoomingID`, which the root only
  recomputed when its own state changed: a close's end cleared the flight without the root
  redrawing, so the slot stayed empty until a scroll redrew it. `HeroPreview` now watches
  `BootFlight.shared` itself (no button inside it, so a press rebuilds nothing the Start
  button needs), and the slot stands empty only while a copy is actually flying
  (`zoomingOut`), showing the giving picture otherwise. The reported slot frame is measured
  outside the bounce so the copy still leaves from the full rectangle.
  (`ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).
- The root still fed that slot `BootFlight.shared.mac?.id ?? running?.id`, a value read
  only when the root's state changed — after a close it stayed at the Mac's id, so the slot
  stood empty (missing) until a scroll. It now carries `running?.id` alone (a session's
  slot), and the flight is the `HeroPreview`'s own to read.
- Pressing Start teleported the picture to 95% instead of giving along the button: the
  hero's card sits under the page's `.transaction { $0.animation = nil }`, which stripped
  the bounce's ease. The transaction now puts `DeskMotion.give` back while a press or a
  flight holds the picture (`BootFlight.pressed` or `mac`), so it scales with the press
  and the close's bounce as before.

### A blank `HV_TRANS_CACHE` alone is enough now: the ring is clean, and only a replayed plan is left
- With the translation cache off (`HV_TRANS_CACHE=` blank) and the ring on -- 24 segments, the default for
  the 1.5 GB region -- this build runs: the ring is exonerated since its fixes (`hv_jit_evict_next` FIFO
  again, the hoisted exit's own `exit_req` test, the flag-free timer read, the bounded TLB fill log), as
  the last log's recording-only boot agreed with -- its file was refused, nothing was replayed, and it ran
  ten minutes with the ring on. The one path left is loading the cache file and replaying its plans: the
  boot that loaded 315302 plans panicked in a minute, the boot that only wrote them did not.
- The next log with a loaded cache says whether a plan's records are malformed (`use_plan`'s new check,
  `HvStats.plan_bad`) or whether it is what well-formed words do.
- The refusal names the record as it was written -- a site's at, cold, stub, stub_cold, cond_at, has_cond and
  target with the site and cond words, and a link's at, from_cold and target -- beside the block's hot and
  cold sizes, so a malformed record can be read against its fields in one log and the place that wrote it
  found.
- A refused plan is not placed at all: the block is decoded fresh instead, and that fresh translation
  records a plan again (`record_plan`), so if recording is what writes the malformation, the same bad
  record is written each boot and refused each time -- the block still runs right, but never from the
  cache. If the log stays silent, the records fit their words and the fault is in what a well-formed
  plan carries (pool values, links, flags or targets), which this check does not judge.

### A boot that replays its cache still panics; a plan whose site is not a B is decoded again
- The last log's failing boot is the one that loaded its translation cache: 315302 plans (212.3 MB) read from
  the file and replayed. It panicked 55 s after the session began (34 s after the login screen) at the same
  kernel pc/lr as every failing build (text + 0x37a7b48 / 0x37a7b28), far one past a 16 KB page, esr
  0x96000006, the opendirectoryd data abort now backtraced through IOCryptoAcceleratorFamily and
  AppleVPKeyStore, and GZAlloc could name no zone (wild deref, missing or invalid metadata). No
  `hengevm: chain: slot ...` line was logged: the slot-site check never met a stale slot, so that path is not
  what this boot hit.
- The same boot shows why the decode is slow: `vtdec: end` reads 0 requests answered, 0 refused, 0 frames
  decoded. The guest never called the video decoder at all -- not even `decs` -- so the wallpaper was decoded
  in software rather than hardware being tried and falling back; the boot that recorded the cache without
  loading it did reach the device (1694 requests answered, 166 frames decoded, 208 failed). That boot, which
  wrote the file and replayed nothing, ran ten minutes; the next, loading what it wrote, died in a minute.
  The replay is what the fault follows.
- `use_plan` (`core/translate.c`) now refuses a plan whose records do not fit the words it holds: a site or
  stub outside its part (cold uses `pool_at`, hot `nhot`), a site word that is not a B, a conditional
  branch's word (`cond_at`) that is not one of the kinds `hv_branch_retarget` retargets, or a cross-part link
  (`rel`) whose `at` is outside its part, sends that block back to be decoded again, and the first four are
  named (`HvStats.plan_bad`, `core/machine.h`). A record keeps `B_OP | 1` at every site -- it is written
  before placement patches anything -- so a plan that says otherwise cannot be this block's. Verified on the
  build Mac: `build/translate.o` and `build/ios/core/translate.o` compile clean (the one pre-existing warning
  only); the tests were not run.

### The clean pair's log has the wallpaper hardware-decoded, and chain() names a site that is no longer a B
- The clean pair's log (`HV_JIT_SEGMENTS=1`, `HV_TRANS_CACHE=` blank) shows the video decoder at work at the
  login window: `vtdec: end` closes the first boot with 237 requests answered, 0 refused, 80 frames decoded,
  0 failed to decode, every `dsts` tile session taking its `TDrs` and each `dtil` decoding a 512x512 `444f` tile
  and writing the picture into the guest's surface. The guest reached its login screen (Golden Gate) 19 s after
  the session began and ran, shut down, booted again and came back to its login screen, clean.
- The boots that later panic or loop play the same wallpaper at software-decoding speed at that same login
  window, so the damage is already there within the first seconds of guest userspace, before the wallpaper --
  where the trans cache replays its loaded plans and the ring makes its first evictions, neither of which the
  clean pair does. That is the window the slot-state fix below is for.
- `chain()` now counts and names the first four exits whose slot's site no longer holds a B
  (`HvStats.chain_stale_site`, `core/machine.h`), and the stats line prints the count, so a run's log says
  whether a stale slot was met at all. Verified on the build Mac: `build/dispatch.o` and
  `build/ios/core/dispatch.o` compile clean (the two pre-existing warnings only); the tests were not run.

### A branch is only rewritten where a B still is, and a replayed plan's slots are clean the moment they are taken
- The corruption the last logs show -- a block entered at its start whose second word is not an instruction
  (`signal 4 in translated code`, `esr 02000000`, the block's own `va`/`insn` count in the dump) -- can only come
  from a word written into code that is not the writer's. Four writers take the address they write out of a slot:
  `chain()`'s B at the exit's site, `evict_unchain` and `evict_drain`'s late sweep, and `hv_invalidate_code`'s page
  list. All of them trusted it. An exit's site always holds a B (`put_branch_exit` emits `B_OP` there, and chaining
  only ever rewrites that word as `0x14000000 | offset`), so a slot whose `slot_site` names anything else no longer
  describes an exit of the block it points at, and the word at that address belongs to whatever the ring placed
  since. Each of them now checks (`hv_site_is_branch`, `core/translate.h`) and skips the write, leaving that exit to
  its stub -- where an exit that could not reach already goes -- so a stale slot can no longer reach a running
  block's code (`core/dispatch.c`, `core/machine.c`).
- What it was reading, `hv_translate_replay` was leaving behind: it took each site's slot and cleared `slots`,
  `slot_tseg` and `slot_xpa`, but not `slot_site`, `slot_stub`, `slot_cond`, `slot_xa` or the two page-list links.
  Placement does not give those back until the block is about to be written, and what it leaves in between -- an
  empty slot with no tag -- is exactly what `chain()` takes as "this exit has not chained yet": a stub that reached
  it would rewrite the word the slot's *last* owner named. A replayed block is the case the loop at the end of
  `hv_translate_replay` creates, millions of times a boot, and `put_branch_exit` has always zeroed every one of those
  fields for an exit of its own (the comment there is why). The replay now zeroes them too, in the same order
  (`core/translate.c`).
- `evict_drain` unlinks a slot's page-list entry even when its tag was already cleared (`core/dispatch.c`). A slot
  whose tag a chain or an invalidation removed is still a node of that list, and it was freed with `slot_xpa` still
  naming it: handed out again, the translator clears its links, and the next unlink then splices a stranger out of
  the list -- the exits behind it are never unchained when their page is written, and run code for bytes the guest
  no longer has there.
- `hv_branch_retarget` refuses a word that is not a branch (`core/translate.c`). It rewrote bits 23:5 of whatever it
  was handed, so a stale `slot_cond` could turn another block's instruction into a different one, or a pool literal
  into neither. It now accepts a B (imm26), a B.cond and a CBZ/CBNZ (imm19) and returns 0 for anything else, which
  every caller already treats as "leave it alone"; TBZ/TBNZ are refused rather than patched through the wrong field
  (their bit number sits at 23:19, and no site's conditional branch is one: `link_site` routes a TBZ hop through an
  alignment word that is a plain B).
- `tests/test_jit`'s eviction harnesses already write a B at every site they set a slot for, so the new check is a
  no-op there, and `test_replayed_chain` still passes: placement gives the slots `slot_xa` back before the block is
  written, so a replay's exits chain like a fresh block's. Verified on the build Mac: `make build/translate.o
  build/dispatch.o build/machine.o`, the iOS arm64 objects of the same three, `build/test_jit` (12 programs x 2 seeds,
  0 failures), `test_mmu` 292 checks, `test_devices` 550 checks, `test_trans_cache` and `test_exc` 100, all with 0
  failures. Not booted in a guest: the next run with the ring and the cache both on is what says whether the panic
  was a stale site at all -- if it was, the four guards turn it into a missed chain rather than a broken block.

### Found: `HV_JIT_SEGMENTS=1` with a blank `HV_TRANS_CACHE` boots twice in a row, and the Mac is faster
- Both alone still panicked: a blank `HV_TRANS_CACHE` with the ring on, and `HV_JIT_SEGMENTS=1`
  with the trans cache on (323564 plans replayed). The pair -- no ring, no recording, no spill, no
  replay -- booted clean twice in a row, so each of the two paths 9991908 changed is broken on
  its own, not one of them: the replayed block (`hv_translate_place`'s addend loop,
  `hv_translate_replay`'s slot clears, `slot_xa`) and the ring's eviction (`evict_unchain`'s
  per-slot lock and tag re-check, `evict_drain`'s sweep, `evict_bucket`'s atomic clears,
  `hv_jit_use`).
- What the two share is the slot state -- `slot_xa` above all: the eviction clears it with the
  slot, the replay writes it per site, and `chain()` trusts it (a wrong one sends the exit to its
  stub for ever, or chains it to a page it is not in). That is the one thing to look at first.
- And the speed: what the ring's eviction costs a boot (the scan of the incoming bitmap, the
  unchains, the stop-the-world visits) is paid on every block placed while the region fills.

### The eviction is exonerated too: `HV_JIT_SEGMENTS=1` panics with 0 evictions, and a block's second word is not an instruction
- `HV_JIT_SEGMENTS=1` took as intended -- `jit: evict seg 0 state 0, ring 0 x 0 words (0
  bytes), used 68157440 end 0 wrapped 0 fill seg 0, seq 0 moved 0` and the crash dump's
  `full flushes 0, evictions 0` (272 MB used of 1.5 GiB, so nothing was ever taken back) --
  and the guest still panicked at the same place: `pc 0xfffffe001281bb48`, `far
  0xfffffe2305d94001`, the same in the second boot at `slide 0x1b8e8000`
  (`0xfffffe0026093b48` / `0xfffffe2315ed0001`), where the GZAlloc report now names a
  `kalloc.type.var2.16` element, use-after-free (medium). The guest restarts itself after
  each panic (`guest requested restart on cpu 0`), so this is the loop. With no eviction and
  no flush in the run, 9991908's eviction rework is out as well.
- The run also caught the app itself in translated code: `signal 4 in translated code` at
  `rx+1032618c` (`pc 1118ea18c`), `x15 1118ea188` its block's start, the owning block `va
  1007c0074 flags 30, 9 insns, gen 0, code at rx+10326188, pc is rx+4 into it` -- the CPU
  entered at the block's start and its second word is not an instruction. `esr 02000000` (EC
  0), `far 0`, `si_code 2`.
- That run is not a clean A/B: the trans cache was on again -- `[tuning] HV_TRANS_CACHE=` on
  the per-Mac file, and the restart loaded 323564 plans (217.6 MB) and kept the ring, which
  replayed blocks. The next run pairs the two: `HV_JIT_SEGMENTS=1` (no ring) with `HV_TRANS_CACHE=`
  blank (no recording, no replay, no spill). Still panics -- and the SIGILL with it -- and the
  emitter is the only thing left; clean, and the replayed block's words are the suspect.

### Both caches are exonerated: `HV_WC=0` and a blank `HV_TRANS_CACHE` still panic
- With the walk cache off and the translation cache off -- a blank `HV_TRANS_CACHE`
  makes `recording` false, so `record_plan` returns at its first line: no arena, no
  spill, no replay -- the guest still dies 60-120 s in, so the whole cache layer
  since `9950ef5` is out: the walk cache's window moved into `walk_lookup`, the
  flat-plan fix, the spill's direct put, and the replayed block's addend loop
  (`hv_translate_place` runs it only when `e->replaying`).
- What is left after `9950ef5` and still runs with every knob tried: the eviction
  rework in `core/dispatch.c` (`evict_unchain`'s per-slot lock and tag re-check,
  `evict_drain`'s sweep by value, the atomic bitmap and tag stores, `HV_EVICT_OWN`,
  the `evict_hurry` early return in `lookup` and `request_evict`'s state-1 skip),
  the ring bookkeeping left in `host/jit_region.c` (`hv_jit_use`, `seg_map`,
  `fill_seg`), the emitter's timer ISTATUS rewrite (SUB/UBFM instead of SUBS/CSET on
  every CNTV_CTL/TVAL read at EL1), the AES2 register file and the CBC chaining-IV
  write-back (`devices/aes.c`), and the display identity values
  (`devices/platform.c`, `host/dt_fixup.c`).
- Next is a bisect rather than another knob: `9950ef5` is good and `310d156` is bad,
  and only four commits lie between them (9991908, b713d36, 5d47d40, fb39df6).
  9991908's Swift does not build (the duplicate definition fixed in b713d36), so
  b713d36 is the first that does: a boot there that runs clean puts the fault in
  `310d156`'s diff, one that panics in `9991908`'s. `HV_JIT_SEGMENTS=1` (no ring: a
  full region flushes whole, so no eviction unchain runs) and `HV_VTDEC=0` cover the
  other two without a build.

### The under-finger fill is instant again, and a quick tap still starts the Mac
- The arm (nothing under the finger for the first 0.15 s of a press) made the fill start
  late. It is not needed: the fill does not have to avoid the root's state — it has to
  avoid changing it. The flying preview's Mac, picture and bounce live in one observed
  model now (`BootFlight.shared` in `ios/Henge/HengeApp.swift`) that only the overlay
  draws from, and the root reads without observing in the paths that react to it; the
  press-down fills the model at once, which re-renders the overlay alone, and nothing
  under the pressed button — whose subtree a change in the root's state rebuilt, taking
  the quick tap's action with it — moves until the finger is up. The press-down state
  (`zoomOut`, `pageHidden`, `running`) still lives in the root: it changes on the lift.
- The recovery's race against the action's own delayed zoom is unchanged
  (`startPending`), the give stays 5% inward, and the hold's fill and the close's give
  read exactly as before.

### 9950ef5 boots three times clean and the builds after it do not; the TLBI-by-ASID skip is reverted, and it is not the regression
- `9950ef5` (2026-12-18) booted three times in a row with no crypto panic, and everything after
  it dies the same way 60-120 s in, so the regression is in `310d156` and later, not in the
  guest and not in the memory shape. The engine changes in that window are: the code-cache
  ring's LRU (`hv_jit_use`), replayed-block chaining (`hv_translate_place`'s addend loop,
  `evict_drain` clearing `slot_xa`, `hv_translate_replay` clearing its slots), the flat-plan
  fix in the trans-cache, the smaller hoisted asked path (`put_branch_exit`/`Ool.ask`), the
  walk-cache window moved inside `walk_lookup`, the `DZE`/`UCI` block flags with `sysreg.c`'s
  `SCTLR` dependency bits, the `PAR_EL1` result of `AT`, and the TLBI changes below.
- The first suspect was the TLBI-by-ASID skip, the only change in that window that can corrupt
  a running guest on its own: `ASIDE1` flushed the live TLB only when its ASID matched
  `ttbr0_el1 >> 48`, on the reasoning that the live TLB holds only the current space's user
  entries. A switch stashes one space and brings another back, so that reasoning does not hold
  in general, and the `HV_SWITCH_FLUSH=2` check found the result out loud: `switch-flush check:
  live entry (table 2, va …, ttbr0 …) is out of date: no mapping (fsc 7)` -- a live translation
  for a page the guest's own tables no longer map. `ASIDE1` flushes the user half again, as
  before, and the =2 check stays the one place a flush is left out (`core/sysreg.c`).
- It is not the regression, and the logs say so: with the skip reverted the guest panics in the
  same 60-120 s, at the same `pc`, with the ring on and with the trans cache on. The skip is a
  real defect of that window (a live translation kept for a page the guest no longer maps) and
  stays fixed, but it was not what killed the boot, so the engine changes listed above are back
  on the list. `592f622` (2026-12-20) already took two of them apart -- the ring's LRU traded
  `seg_map` slots between the segment being taken back and a live one, so a CPU's cached chunk
  went on writing into a segment the ring had handed over, and the hoisted exit was emitted with
  no `exit_req` test -- and the runs since still fail, so what is left is the slot state the two
  paths share (see the newest sections above).
- Reverted with it, since they were experiments and not fixes: the `mlock` attempt and the
  `MADV_PROTECT` call in `devices/vmapple.c`, and the device-tree canary in `host/dt_fixup.c`
  (its first field test fired on this file's own `rom` insert into the root node, 0x14 -> 0x15,
  so it could not tell a legitimate write from a page taken back). Kept: the SMBIOS and
  identity work (the UUID nibble-parity parse, the generated-identity path, `Mod#`), the
  prefault read instead of an RMW, the refusal log, the trap dumps, the no-RAM unwinder and its
  decline lines, and the account-compatibility stand-down guard.
- `test_mmu` 292 checks, `test_exc` 100, `test_jit` 12x2 programs and `test_devices` 550, all
  with 0 failures; `sysreg.o` compiles on both targets.

### The hook stands down when the kernel's own answer is 0
- 310d156's dt_fixup half is the display identity keys (`artwork-device-subtype`, the corner
  radius, the `/product` inserts). It writes only inside the device tree's own span -- the
  tree, its slack, and the identity strings in it -- and account compatibility reads the
  kernel's `vmm-present` handler and the `vmm-present` key string out of kernel text with
  the walk cache. There is no path from one to the other, so the tree is not what made every
  process read `VMM=0`.
- The hook itself could. Its own answer is the test it never made: `vmm-present` on a
  virtual platform is 1, so a site whose CSET yields 0 is not that handler -- and the
  relaxed matcher (the answer instruction plus a `vmm-present` ADRP/ADD pair within 56
  bytes) can land on a neighbouring one when a release reshapes the handler. Answering 0 at
  such a site is exactly how every process came to read `VMM=0`, and a guest told it is not
  a VM sends Image4 down the hardware manifest path, which is where
  `non-sensical crypto hash method` comes from. Now the first execution whose own answer is
  0 makes the hook stand down for the rest of the boot, pass every site through untouched,
  and say so: `the kernel's own answer at ... is 0, so this is not the vmm-present handler`
  (`host/legacy_vmm.c`).
- `test_legacy_vmm` still passes (180 checks). The next boot says it in one line: if that
  line appears, the matcher is the bug; if it does not, the hook is in the right place and
  the answers it logs (`1 -> 0` for the account daemons, `1 -> 1` for everyone else) are the
  ones to compare against the boot that ran nine minutes.

### The VMM answer is the line between a boot that runs and a boot that dies
- Put the field logs side by side and the crypto panic stops being about memory. The boot
  that reached the dock and ran nine minutes logged `apsd reads VMM=0` and then the truth
  for everyone else -- `AXVisualSupportAgent`, `loginwindow`, `SecurityAgent`,
  `WindowServer`, `softwareupdated` all `reads VMM=1`. Both boots that died in the first
  minute logged `VMM=0` for **every** process, including ones the policy does not route and
  never should answer for. Image4's boot-policy stack (`AppleImage4`,
  `AppleVPBootPolicy`, `AppleVPCredentialManager`) is exactly the code that asks whether it
  is on a virtual platform, so a guest told "not a VM" takes the hardware path and its
  manifest check ends in `non-sensical crypto hash method` -- which is why that panic
  followed the memory shape around, file-backed included, and why no canary ever saw a page
  go missing.
- The hook now says which answer it gave and which answer the kernel itself had
  (`host/legacy_vmm.c`): `%s reads VMM=%u (the kernel's own answer was %u)`, and the
  handler line names the shape it matched, `the exact` or `a reshaped` one. The second
  number is the one to read: `1 -> 0` for `apsd` is the policy doing its job, while a
  caller the policy does not route showing `1 -> 0` is this hook answering a site it should
  not have matched, and `0 -> 0` everywhere would mean the guest's own answer is no at that
  instruction. `HV_LEGACY_VMM=0` remains the one-knob test that says whether the hook is
  the cause of a boot that dies: the same build, the account answer left alone.

### Two failures, not one: the crypto panic happens with proof against loss too
- Wiring was refused -- `guest RAM could not be wired (Resource temporarily unavailable)` --
  so that lever is closed: the wired-page limit will not take 6144 MB, whatever the app is
  entitled to. Ownership is closed too, and it is worth saying how: this build is the
  second that had `owned by this task`, and both of them died in the first minute of the
  login screen (`softwareupdated`, 68 s and 62 s), where the unowned shape had run to the
  dock, Finder and nine minutes of video. Handing the ledger an owner did not keep the
  pages and did put 6 GB somewhere it could be counted against us, so the entries are
  `TASK_NULL` again (`devices/vmapple.c`).
- The canary from the last build did not fire, and this time the AES ring had no zeroed
  key: the device tree page stayed as it was, and nothing at the trap showed lost memory.
  Which, with the earlier runs, says something the last few builds were too close to see:
  `non-sensical crypto hash method` has now happened in **every** shape guest RAM has had
  -- file-backed (twice), outside the footprint owned by nobody, and outside the footprint
  owned by the task -- at 60-120 s, always in whichever process does the boot's first
  Image4 verification (`softwareupdated`, `syspolicyd`, both through
  `AppleImage4`/`AppleVPBootPolicy`/`AppleVPCredentialManager`). A page cannot be lost
  from a file that is paged back with its contents, so that panic is not the reclaim face.
  It is a second, separate failure in the emulated boot-policy verification, and chasing
  memory shapes will not move it.
- The reclaim face is the other one, and it is unchanged: `opendirectoryd`, a
  `kalloc.type.var2.*` element read 2 bytes past its end, sometimes with the guest's
  translations pointing at a page the guest's own tables no longer map (the
  `switch-flush check ... out of date: no mapping (fsc 7)` line 15 s before a freeze). It
  took 7.5 minutes on a fresh boot and 30 seconds on the next boot in the same process,
  when `available memory` had fallen from 6.6 GB to 4.8 GB.

### The pages come back even when the task owns them: a canary and a wire
- This build's boots ran with `guest RAM (6144 MB) is outside the footprint, owned by this
  task` -- the ownership call was accepted -- and the system took the pages back anyway.
  The AES ring caught it this time instead of leaving it to inference: a healthy
  `20000000 d300f79a 154f4297 8717fc9b edf937ae` early in the ring, and 29 seconds later
  `20000000 00000000 00000000 00000000 00000000` -- the guest writing an all-zero key it
  had read from its own RAM -- with `softwareupdated` panicking on `non-sensical crypto
  hash method` at 68 seconds, and the second boot stopped by hand. So an owner is not what
  the pressure handler asks; the ledger tag is, and `LEDGER_NO_FOOTPRINT` means the pages
  are not the app's to keep.
- Two things from that. The last standard lever is tried in `devices/vmapple.c`: guest RAM
  is `mlock`ed where the region is built, since wired memory is the one shape the system
  cannot take, and the boot log says whether it took (it is expected to be refused by the
  wired-page limit, which the log will name).
- And the taking is watched now rather than inferred. The first bytes of the held device
  tree are the root node's header: this file never writes them and the guest only reads
  the tree, so a change there means the page changed under both. That canary is compared
  every poll (`host/dt_fixup.c`), keeps being compared after the 120-second scan window
  because the boots that die from this die minutes in, and prints both what it read and
  what it should have read when it fires.

### Guest RAM outside the footprint is owned by the task now
- The region outside the footprint booted a whole Mac and kept it: this build's first boot
  ran iBoot, the kernel, the login screen, hardware video decoding (512x512 tiles into the
  guest's surfaces), login, the dock and Finder -- nine minutes of `blocks/s` between 4 k
  and 240 k and `GPU frames/10s` up to 277, all of it on the anonymous region, with the
  file-backed shape nowhere in the log. So the order the engine picks is right and the
  region is fast enough for a desktop.
- What it does not survive is the system taking pages back. That boot then went quiet at
  about seven and a half minutes -- `blocks/s` from 17 k to 648 and never back, 277 pointer
  events queued and none delivered, the display still refreshing at 1000/10 s, no panic --
  and the next boot in the same process died in thirty seconds: `opendirectoryd`,
  `kalloc.type.var2.6144`, out of bounds 2 bytes past, the fingerprint of every reclaim
  face. The two boots differ in one number, and it is the one that matters: `available
  memory 6589 MB` before the good boot, `4761 MB` before the short one.
- The pages were owned by nobody (`TASK_NULL`), and orphan pages are what the pressure
  handler frees without asking anyone. The same entry handed to this task, still tagged out
  of the footprint, gives them an owner the system has to go through: the tag keeps them
  out of the app's limit, the owner stops them being freed behind its back
  (`devices/vmapple.c`). `TASK_NULL` stays as the fallback, the boot log names which one
  took, and the refusal line is unchanged.
- The trap dump from that second boot read `"%s at pc 0x%016l"` at `x2` and stack addresses
  at `x3` again: the same shape as the crypto panic, an argument that is not in the frame.

### Henge Input is a UI element app, and selects itself from the installed sources
- Henge Input was installed as `LSBackgroundOnly`, so it had no window server connection:
  macOS listed it in the input menu and enabled it, but no text field ever activated it and
  no focus came. It is `LSUIElement` now, as Squirrel, vChewing and WindInput are, and
  never `LSBackgroundOnly` (`tools/package_native_touch.py`).
- Selecting it looked only among the enabled sources (`TISCreateInputSourceList` without
  the installed ones): a mode macOS knew but had not yet listed as enabled was never found,
  and the selection failed without a word. It is looked for among every installed source
  now, and a failed selection says so in `helper.log` (`input method: could not select
  Henge Input`, with the status), as does a focus report that does not reach Henge
  (`input method: the focus report 1 did not reach Henge`, with the status), so a keyboard
  that does not open has a place to look (`tools/henge-agent.m`).
- Verified on the build Mac: `make build/henge-agent` compiles clean and the packaged
  `Henge Input.app` carries `LSUIElement` and no `LSBackgroundOnly`
  (`make build/henge-touch-agent.tar.gz`). Not yet run in a guest: the set up command
  installs the new bundle, so run it once and choose Henge Input in the input menu if the
  keyboard does not open by itself.

### A quick tap on Start starts the Mac: the under-finger fill waits out the tap, and the give is deeper
- The quick tap still did not start the Mac even with the flying-preview overlay standing
  in the stack: the press-down's state change itself — in the same frames as the tap's
  touch-up — was what swallowed the button's action, so the fill is armed now instead of
  immediate (`ios/Henge/HengeApp.swift`). Nothing changes under the finger until it has
  been down 0.15 s; a tap shorter than that never changes the tree before its action lands
  and starts through `startMac`'s own give (bounce after the lift, zoom 0.2 s later), a
  hold fills the overlay while it is still down and starts from the bounce's bottom. The
  press's recovery — the bounce back and the overlay's clear when the finger slid off —
  also reads `startPending`, the flag the action's own start sets for its delayed zoom, so
  the recovery's clear can no longer race that zoom and take the start with it.
- The preview's give inward is deeper: 5% (0.95) instead of 3% (0.97), in the press's
  under-finger fill, the tap's own bounce and the close's give — one breath, all of it.

### The Touch Bar streams through the second generation of the DFR simulator, as macOS 11 and later make it
- With Guest Tools current and macOS showing the DFR display on (its Touch Bar settings and
  Customize Control Strip are there), the strip still did not come: macOS 27 answered the
  first generation's calls — `DFRSetStatus(2)` turned that display on — yet SkyLight's
  `SLSDFRDisplayStreamCreate` delivered no frame on it. The helper now uses the second
  generation (`DFRTouchBarSimulatorCreate(3, nil, 3)`, its touch bar and
  `DFRTouchBarCreateDisplayStream`, the API the system's own Touch Bar window and Xcode's
  are made of), falling back to the first generation only when that interface is not there
  (`tools/henge-agent.m`). Its calls are made on the main thread, as the apps that show the
  DFR display make them, and the touches go back through the same generation's event call.
- The helper logs which generation it streams with in `helper.log` (`Touch Bar: streaming
  (second generation)` or `(first generation)`), and whether the Mac drew a strip within a
  few seconds.
- Verified on the build Mac: `make build/henge-agent` compiles clean with `-Wall -Wextra`;
  all five second-generation symbols (and the first generation's) are present in
  DFRFoundation and SkyLight on macOS 27.2.1. Not yet run in a guest: the next boot with the
  updated Guest Tools is what shows the Touch Bar.

### The zeroed key was the tell: the host OS reclaims pages of the no-footprint RAM, and the region is protected now
- With the walk cache off (`HV_WC=0` panicked) and the switch skip off
  (`HV_SWITCH_FLUSH=0` panicked), the login panics kept their shape -- and one boot
  finally caught the AES engine red-handed: the guest submitted a key command whose
  sixteen bytes were **all zeros** (`aes cmd 20000000 00000000 …`, where every healthy
  boot shows the real key `d300f79a …`) and decrypted its credential in place with it.
  The guest's key material had been zeroed in memory. That is the face every panic has
  sampled: a zeroed key decrypting a blob into garbage (the hash method, the corrupted
  length), zeroed kernel metadata (the use-after-free and the over-read), and a zeroed
  stack (the branch into user text). The one thing left that zeroes guest memory is the
  host OS: guest RAM is held outside the app's footprint as an anonymous region owned by
  nobody, and the system reclaims such pages first under its own pressure -- an anonymous
  page that comes back refaults ZEROED, and sometimes it is inaccessible outright, which
  is the "the system took guest RAM back" fault the crash handler already reports. The
  panics landing at login, when the host's memory pressure peaks (footprint 5.4 GB of
  7.5 GB, battery and Low Power Mode), fit the same mechanism.
- `alloc_no_footprint` now asks the kernel to leave the region unpaged
  (`madvise(MADV_PROTECT)`, value 1024: the iPhoneOS SDK's header omits it, the kernel
  knows it) and logs which way that went.
- And the system does refuse: this run, with the Mac on the desktop for thirteen clean
  minutes, `madvise(MADV_PROTECT)` came back `Invalid argument` (the kernel does not
  protect a mapping that backs a named memory entry), the region stayed reclaimable --
  and the host died with `FATAL SIGNAL 11` in `hv_translate_place`, a data abort reading
  guest RAM that the recovery handler passed to the app's crash handler, the shape
  predicted for a page taken back mid-run. The answer tried first was file-backed RAM: the
  region given back and the machine built on a file, created, unlinked at once and mapped --
  the shape the balloon test already exercises, an evicted page of a file coming back with
  its contents, not zeroes. It did not survive the device: the boots that followed it are
  the first entry below. What it taught is the order, and the region is kept now rather
  than given back. The boot log says which of the three shapes guest RAM took:
  `guest RAM is protected from paging out`, `guest RAM (6144 MB) is outside the footprint`,
  or `guest RAM (6144 MB) is backed by a file`, with the reason when it is the file.
- The recovery's passing of that fault was silent, which is how it reached the app's
  handler with no engine line in the log at all. It now says why it declined: the fault
  address fell in no guest RAM region (with the regions listed, `host/vm.c`), or the
  region matched but the unwinder was not armed (the CPU thread was not inside
  `hv_run`).
- More from the same build's last run: the first boot ran sixteen and a half clean
  minutes on the desktop and was shut down by hand -- the longest a reclaimable RAM has
  gone -- and the next boot, on a device with less free memory than the one before
  (4.7 GB available, the Macs' boots leave the device fuller each time), panicked
  twenty-one seconds in, long before any login pressure, with the crypto panic again
  (`syspolicyd` / AppleImage4, "non-sensical crypto hash method") -- and the AES ring
  healthy the whole seventeen seconds it covers: the key command carries the real key
  `d300f79a …` right to the trap. Reclaim takes pages one at a time, and a single page
  is enough; the key page simply was not the victim. The panic itself points the same
  way: its message ends with a colon and prints nothing -- the name it wanted to say
  came out empty -- and an argument that should be text reading as empty is what a
  zeroed buffer gives. The trap dump now answers that directly: when the name is empty
  or short it prints the raw bytes instead of nothing (`core/exception.c`), so the next
  such panic says zeroed buffer against a short name against a pointer nothing can
  read.
- And the next build's boots with the fallback live went wrong in their own way, which
  is what the fallback has to answer for now: two boots at 4 CPUs / 4096 MB started,
  ran the kernel far enough to enumerate the USB and rewrite the trees, and then went
  nearly idle for half a minute -- `blocks/s` 86 k falling to 936 -- with `boot_args`
  only after a 33-second stall in one and never in the other, and the secondary cores
  never seen on, so the app's own watch called it `the guest isn't starting` and the
  boots were stopped and retried -- the loop. The third boot, at the ordinary 3 CPUs /
  6144 MB, never even left iBoot: stage 1 panicked inside Apple's own allocator
  (`__firebloom_panic: ptr_oob`). The one thing every one of these boots shares that
  every healthy boot before it lacked is guest RAM backed by the unlinked file. Two
  things in the fallback were wrong and are fixed (`devices/vmapple.c`): the prefault
  thread touched every page with an atomic add of zero, and an RMW marks a
  `MAP_SHARED` page **dirty** -- so the whole 4-6 GB of guest RAM sat in the kernel's
  write-back queue from the boot's first seconds, gigabytes of flash writes racing
  the boot's own disk reads. It reads the pages now: they are paged in, clean, and
  the kernel has nothing to write back.
- The build with that fix answered the question, and the answer was no: what the boot did
  next was worse than the panic. No frame was drawn for two and a half minutes
  (`GPU frames/10s 0` throughout), `blocks/s` sat at 2-6 k against a healthy 50-250 k, and
  the Mac died in `syspolicyd`'s crypto (AppleImage4) at about two minutes -- with the AES
  ring healthy to the trap, and the same instruction and caller offset as the run before.
  Every guest write to a file-backed page dirties a page of the file, so the whole of guest
  RAM goes through the filesystem during the boot and never stops afterwards; that I/O is
  what the guest is starved on.
- And the file was never only the fallback. The app names one on every boot
  (`ios/Henge/Machines.swift`, unchanged since `6acb7ab`), and the engine's order is what
  decides whether it is used: the region outside the footprint first, the file when the
  kernel refuses that outright -- exactly as the app's own comment describes it. The two
  builds that crawled reached the file (one because the refused region was given back, the
  next because the file was tried first). The build that reached the desktop never reached
  it at all: `6acb7ab` kept the region it had. So the order is the fix: `alloc_no_footprint`
  keeps the region when `madvise(MADV_PROTECT)` is refused, logs the risk, and the file is
  reached only when the region cannot be had (`devices/vmapple.c`); the boot log now names
  which of the three shapes guest RAM took, and says why when it is the file.
- The trap dump earned its keep on both runs: the crypto panic's format string reads
  `"%s"`, so the message ends with a colon because the name really is an empty string,
  and `x3` -- the stack slot at `sp + 0x198` the earlier dumps put the argument at --
  holds stack addresses, a saved frame, not a string buffer. Nothing at the trap points at
  memory that was zeroed; the empty name is the guest's own lookup. The second run's stack
  head read as twenty zeroed words and four `ffffffff`, which is a stack page never written
  below this frame, not a page taken back. The stale panic the guest persists (`2B3AFDC0`,
  an old `opendirectoryd` kalloc over-read) is still printed beside the live one until the
  guest's panic dialog is collected.

### A quick tap on Start starts the Mac again, with the bounce kept
- The Start button's under-finger press came back (the preview takes the hero's place and
  gives inward while it is held), and with it the quick tap stopped starting the Mac: the
  press-down sets `bootZoom`, which inserted the flying-preview overlay into the pages'
  stack while the finger was still down, and on a quick tap that structural change landed
  in the same frames as the touch-up — the button's action never dispatched, and the press
  only unwound. The overlay now stands in the stack always, empty and clear while nothing
  flies (`ios/Henge/HengeApp.swift`), so a press-down fills it instead of building it, and
  the touch-up still finds the button it pressed. On screen it is the same: the preview
  takes the hero's place in one frame, no fade either way.

### The walk cache is out, and the panic is not it
- The `HV_WC=0` boot panicked with the same `syspolicyd` crypto panic
  (`non-sensical crypto hash method`, its own Boot session UUID, about twenty-one seconds
  in, CPU 0): the walk cache is exonerated as the read path. With it off, the remaining
  reader of guest memory in the engine is the TLB the translated code fills itself -- and
  the one knob that keeps entries alive across the address-space churn a login is,
  `HV_SWITCH_FLUSH=2` (the checked skip of the guest's post-switch flush), is at its most
  active exactly when every one of these panics lands. One boot with
  `HV_SWITCH_FLUSH=0` is the next discriminator: if the panic goes, the skip's kept
  entries are what the login-crypto path read as garbage; if it stays, the skip is out
  too and the candidates are the TLB's own fill and invalidate paths.
- The trap dump gained one more register in its text scan: `x3` sits at `sp + 0x198` in
  both fresh dumps of this panic -- a stack slot by the panic's argument area, where the
  formatted method name would live. The dump so far found only the fixed strings (x1
  "panic", and x2 the same slide-relative kernel address in every fresh dump, a rodata
  pointer, not the dynamic value) (`core/exception.c`).

### The pushed pages and the Details draw their own top edge and pinned title above the content
- The scroll edge the tab pages dissolve their content under is root chrome and stands
  down over a pushed page, so Machine settings, Engine settings, Keyboard and the
  session's Details scrolled raw under their pinned titles. Each of those pages now
  draws its own edge (the page's colour on the pushed pages, the Details its wash) with
  the pinned title above it, layered like the root's. An overlay is beside the scroll
  view, not above it, so no preference reaches one: the page reads the title's folded
  report itself and passes the pin in, and the title inside the scroll hands over to
  the page's copy in one frame at the pin — both at the title's pinned place, the very
  top of the page's scroll, since a page under a bar now pins when its title has
  travelled all the way there instead of easing the last stretch on the spring
  (`ios/Henge/Theme.swift`, `ios/Henge/MacSettingsView.swift`,
  `ios/Henge/EngineSettingsView.swift`, `ios/Henge/SettingsView.swift`,
  `ios/Henge/SessionView.swift`).

### The Details page's pinned title pins tight under its own bar
- The shared line carried past the bar by the window's safe top never fit the Details:
  its window has no status bar above the bar for the subtraction to take, so the title
  pinned 14 points low while every other view was finally right. A page whose scroll
  view starts at the safe top itself (the tab pages) pins at the 56-point line; a page
  whose scroll view starts under a bar pins tight under that bar, whatever sits above
  it (`ios/Henge/Theme.swift`).

### The corruption's shape is a use-after-free, and the device writers are all bounded
- The boot after the branch-encoding dump panicked with a fresh GZAlloc verdict:
  **use-after-free**. `opendirectoryd` through `AppleVPKeyStore` read at one past the end
  of a 96-byte `kalloc.type.var3.96` element the kernel had already freed (the report
  carries the free-list stamp, medium confidence), on the login-screen phase, walk cache
  closed, no eviction, no resume, AES idle. With the earlier shapes -- a corrupted kernel
  stack branching into `launchd`'s user text, and a 14338-byte over-read past a 96-byte
  blob -- every panic is now the guest reading its own memory as something else, and all
  hit the same login-crypto path (`opendirectoryd`, `AppleVPKeyStore`,
  `AppleVPCredentialManager`, `syspolicyd`).
- The device side is cleared by audit: every host-to-guest writer -- the AES engine (src
  and dst through `hv_phys_ptr`, the stored IV bounded), virtio-blk/net/input/balloon,
  bdif, xhci, and the display's shared pages -- bounds-checks its guest memory, and the
  AES engine's builtin keys are self-consistent inside the VM (the credentials were
  encrypted with these same keys at install). This panic also ran with the walk cache
  closed, so the cached-walk read path is not the common factor either. What is left for
  the next runs: one boot with `HV_WC=0` (the whole walk cache out, however the reads are
  served), and collecting the guest's panic dialog, which empties the persisted store.

### Three corruption shapes now on record, and the el1-at-user-pc dump names its branch
- The resumed session (a snapshot 37 minutes old) put a fourth guest corruption on record:
  the engine's own warning fired -- EL1 code's next pc was a user address -- and the kernel
  then panicked executing `launchd`'s user text at EL1 (`Kernel instruction fetch abort at
  pc 0x1000843f4`, pid 1, EC 0x21 same-EL). The dump's `elr`/`spsr` show exception-return
  state that does not match where the branch went, and the kernel stack's frame above the
  trap holds `launchd`'s user return address where a kernel one belonged: a corrupted
  kernel stack, not a legitimate ERET. The cold boot after it added a fifth: `opendirectoryd`
  through `AppleVPKeyStore` reading **14338 bytes past a 96-byte `kalloc.type4.96`
  element** -- a corrupted buffer length, an order of magnitude past the 2-byte edge of the
  first panic -- with the AES device's driver having started a command 94 ms before that
  the ring never saw complete. The syspolicyd crypto panic stays the third shape. What the
  audit says so far: the AES device's own DMA is bounds-checked on both sides
  (`hv_phys_ptr` on src and dst, the store-IV write bounded), and its keys are
  self-consistent inside the VM (the credentials were encrypted with these same builtin
  keys at install), so the corruption is not an out-of-bounds engine write; all three
  shapes are the guest reading its own memory as something else.
- The `el1 at user pc` dump now prints the branch that put the guest there: the previous
  block's last words, and the encoding's meaning -- a direct `B`/`B.cond` names the va it
  goes to (a placement of ours would show as a target that is not the guest's), a
  `BR`/`BLR`/`RET` names the register whose value the guest itself chose. That one line
  decides translator-versus-guest for this shape
  (`core/dispatch.c`).

### The fresh panic is named, and the trap dumps the text its argument points at
- Printing every distinct panic text did its job: the boot after it showed the persisted
  `opendirectoryd` copy and its own -- `panic: non-sensical crypto hash method: ` in
  `syspolicyd`, through `AppleVPCredentialManager` → `AppleVPBootPolicy` → `AppleImage4` →
  the kernel's corecrypto, on its own Boot session UUID with its own slide and timestamps,
  at about thirty-five seconds in on the login-screen phase. The walk cache was closed, no
  eviction had run and the AES device was idle for the last eleven seconds, so none of
  those is the carrier. The message ends with an empty formatted argument: the method name
  the panic was handing corecrypto never reached the text.
- The undefined-instruction dump now also reads the text at x1, x2 and x19 when they hold
  kernel pointers -- the panic's formatted argument lives in one of them, and both fresh
  dumps so far show x2 a kernel-data pointer at the same offset from x1. Each stops at its
  NUL or at the first byte that is not text, through the walk, while the guest's memory is
  still whole (`core/exception.c`). The next boot with this panic names the method, and
  with it where it came from.

### The JIT screen's first lines are the helper starting up, not a placeholder or internals
- The setup screen's first step read "Checking LocalDevVPN and the Developer Disk
  Image…" and a bare "Enabling JIT…" stood in before any status arrived. The screen now
  opens on "Starting Henge's JIT helper" with "Mounting DDI, this will take a few
  seconds" under it — the first step's own lines, which also stand in while no status
  has arrived yet, on the session's overlay and the walkthrough's alike. The helper's
  enable runs that check as its first step now (a launch or a Turn On JIT never ran it,
  so the helper answered at once and the mount's lines were swapped out while the screen
  was still arriving — step 2's description read first, and the arrival played half a
  swap); the hold-still line moves to the attach wait, where the hold actually happens
  (`ios/Henge/JIT/JITSetup.swift`, `ios/Henge/JIT/JITSetupView.swift`,
  `ios/Henge/HengeApp.swift`).

### A guest RAM page the system took back stopped the whole app; now it stops the Mac
- The session that panicked the app ran fine for over nine minutes on the desktop first:
  login, account compatibility reading VMM=1 everywhere, native touch, Guest Tools, GPU
  frames. Then the host process died with two CPU threads at once in `hv_translate_place`,
  both reading the same host address inside the guest RAM mapping -- `si_code 2`, a page
  that is mapped but inaccessible. The reading path is placement's hash of the guest bytes
  for the translation cache (`record_plan`, inlined); the two threads were translating the
  same guest page, so both read the same host page. The page's mapping was made
  inaccessible from outside: guest RAM is held outside the app's footprint (a ledger-tagged
  named entry), and the system can take those pages back under its own pressure -- battery
  was at 40% and the footprint at its highest of the session when it happened. The walk
  cache's own check fired three times in the same minutes and found only the safe direction
  of staleness (a cached entry said read-only where a fresh walk says writable: the write
  takes the slow path, it cannot land anywhere wrong), so the walk cache is not implicated.
- The engine's `on_ill` already owns SIGSEGV and chained every fault it did not recognize
  to the app's crash handler. It now recognizes this one: a fault whose address is inside
  one of the machine's RAM host ranges, on an engine CPU thread. The guest cannot carry on
  -- its memory is gone -- but the process can: the thread's dispatcher run is armed with a
  recovery jump, the unwind returns `HV_EXIT_NO_RAM` from `hv_run` (releasing the big lock
  and the FP context on the way out), CPU 0's exit path halts the machine, and the app
  shows the Mac stopped with the reason "the system took guest RAM back", where the old
  behaviour was the whole app dying and the log with it. Faults on other threads or outside
  the RAM ranges chain to the crash handler unchanged
  (`host/vm.c`, `core/dispatch.c`, `core/cpu.h`).
- The panic dialog macOS itself showed during the session is the guest's persisted
  `opendirectoryd` report from days ago (Boot session UUID 2B3AFDC0), not a new one: no
  guest panic ran in this whole session. Collecting it in the guest (report it, or remove
  it from the guest's panic reports) empties the store.

### Face ID asks again, and the typing loupe stays at the login screen until the Mac is logged in
- The Face ID ask stopped firing: the engine's process sampler (`hv_proc_sample_all`, which
  both samples `SecurityAgent` and walks the guest's process list to latch
  `login_screen_seen`) was only called by the kicker when the stats or efficiency knobs were
  on — `HV_STATS`'s default went from 10 to 0 this build and `HV_EFFICIENCY` is off on iOS,
  so nothing sampled, the latch was never set, and no ask ever came (`host/vm.c`). The
  sampler now runs while the login screen is unresolved — not seen, or seen and the Mac not
  logged in yet — whatever the knobs sit at; once the screen is resolved, a boot with both
  off pays for it no longer.
- The login screen is now resolved by the engine itself, not the session: after the latch,
  the process-list walk keeps going until three walks in a row entered the list and found no
  `SecurityAgent` — the Mac is logged in (`login_gone` in `core/machine.c`,
  `henge_vm_login_screen_gone` in `ios/Henge/Native/henge-vm.c`). A walk that could not read
  the list decides nothing, so one unreadable pass cannot call a login screen gone that is
  still there, and a console lock event clears the latch (`henge_vm_login_reset`) so a
  re-locked screen is searched for again.
- The loupe's bottom-centre watch at the login screen clears on that signal instead of the
  pointer's move: the loupe now shows at the login screen wherever the cursor is — upper
  half included — and keeps watching the password box until the Mac is actually logged in,
  or the biometric unlock has typed the password in (`ios/Henge/SessionView.swift`).

### The panic the log kept showing was the guest's persisted copy of an older panic
- The panic dumps read the same across boots and builds -- the same Boot session UUID, the
  same mach_absolute_time, the same kernel slide, the same kalloc element address -- which
  was first read as RAM outliving a restart and then as determinism. Neither: the guest
  keeps its last panic in a store that survives a restart and copies it back into RAM at
  every boot, at whatever address the copy lands. The scan for `panic(cpu ` printed the
  first hit, so every panic after the first `opendirectoryd` abort was reported with that
  first one's dump and its own message never showed -- including boots whose trap context
  (a kernel pointer one past a 128-byte allocation's end on the stack) says the same fault
  class is still happening. The zeroing of remembered addresses added for this could not
  work and is gone: the guest re-copies the text after the machine's RAM is set up.
- The scan now prints up to three distinct texts, skipping a hit whose first bytes match
  one already printed. A boot after a panic shows the persisted copy and its own, each with
  its physical address; the one whose Boot session UUID is new is the boot's own. To stop
  the persisted copy shadowing every future panic, collect it in the guest: reach the
  desktop and let macOS report the "restarted because of a problem" panic, which empties
  the store (`devices/vmapple.c`).
- What the logs around it establish: the session before this one reached the desktop and
  ran there (Finder, SystemUIServer, ControlCenter, account compatibility reading VMM=1
  across the system agents) -- the identity-fixed build does boot fully. The boot that
  panicked in this log did so with the walk cache live and `HV_WC_CHECK=1` finding no bad
  entry (`0 bad checked`, thousands live and hitting), and with the AES device quiet for
  the last twenty seconds -- neither the walk cache nor an AES operation in flight explains
  that panic, and its message is what the fix above is for.
- A cache file that fails to load is reported with its reason now: a header that does not
  read as a cache, a fingerprint from another build or another set of engine settings, or
  a file that is short or torn (its last write did not finish) -- the boot after this
  log's first panic refused its predecessor's file on the same build, a torn dump
  (`core/machine.c`).

### The pinned title's handover plays as one travelling title
- The root's copy appeared the frame the pin flipped — an inserted view has no previous
  place, so it popped in already pinned while the page's own copy was still large at its
  rest place, and both faded — two titles, the illusion broken. The copy is always
  present now: at rest it sits unseen on the page title's own place, the fold reports the
  threshold the frame the pin flips so it starts the spring from the very place the page
  title left, and the two copies' opacity flips in one frame on both sides (their own
  `transaction`s) — one title travels through the pin and the let-go both
  (`ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/Theme.swift`).

### Every page's pinned title pins just under its own chrome, however tall it is drawn
- A `DeskSubtitle` title pinned a fixed travel above its own rest place, which sits under
  its page's bar — and the pushed pages' and the session Details' bars are the system's,
  taller than the 44 the 30-point travel was built around, so their pinned titles landed
  lower than the tab pages' ones. Worse, the first fix pinned them 56 points under the
  scroll view's top — and a pushed page's scroll view starts *below* its bar, so they
  landed lower still. Each page's scroll space now reports its own origin in the window
  beside the rest place, and the one line every title pins on
  (`Desk.titlePinnedTop`, `pageTop` less the collapse travel, above the safe top) is
  carried past whatever chrome sits above the scroll view: the tab pages travel the same
  30 they always did, and the pushed pages and the Details pin tight under their bar
  whatever its height (`ios/Henge/Theme.swift`).

### The Start button's press bounce is wired again
- `HomeView` was constructed with a no-op press callback, so the root never heard the
  finger: the preview stopped giving inward while the Start button was held, and the
  whole opening waited for the lift. The callback runs `startPressed` again — the bounce
  gives under the finger, and the lift scales up from its bottom at once
  (`ios/Henge/HengeApp.swift`).

### The scroll-edge gradient no longer draws over a pinned page title
- The scroll edge sits above the pages (root chrome, so no page scale can move it), but
  the pages draw their own titles in the scroll — so once a title pinned under the pill,
  the gradient's 96%-page-colour top washed it out. The pinned state is now handed to the
  root's own copy, the one a start's preview already uses: it draws above the gradient in
  the same place, size and centring, while the page's pinned copy fades out on the same
  pin spring and back in on the way down. Home's header and the tab pages' shared title
  modifier fade their drawn titles when pinned; pushed pages and the session's Details
  keep their own, nothing is drawn over them (`ios/Henge/HengeApp.swift`,
  `ios/Henge/HomeView.swift`, `ios/Henge/Theme.swift`).

### The Macs page's pinned title scrolls above the hero instead of under it
- The header draws its title in the page itself, so it pins on its own scroll reading —
  but it sat as the first child of the scroll's column with the hero after it, so once
  pinned the hero passed over the title. The header carries the same `.zIndex(1)` lift
  the shared title modifier does, and the hero, the tiles and the rows now scroll under
  the title (`ios/Henge/HomeView.swift`).

### The wallpaper's tiles ask for their own format, and a tile's decoder session is kept and reused
- The `HV_VTDEC_LOG=1` boot showed the hardware decoder working and the wallpapers still slow:
  `vtdec: 106b:1a03 at PCI slot 8 (2 queues, features 0x0; answers vtpv, opens sessions and
  decodes frames), hardware decoders: H.264 yes, HEVC yes`, every `dtil` decoded with no `a tile
  fails` and every `TDem` no error — but the guest opened and closed a decoder session for each
  tile (`+dec` with a new UUID, one `dtil`, then `-dec`/`-uui`), so the host made a
  `VTDecompressionSession` per tile; and the engine always asked the hardware for `x420`
  (10-bit) first, so every 8-bit `420f`/`444f` tile went through a conversion it did not need.
- `HvVtdecPicture` now names the picture's format (`fourcc`), the caller passes the guest
  surface's format (`surface_fourcc`, from the PVG mapper's descriptor through
  `hv_vtdec_lent_format`) and the decoder asks the hardware for that format first — `420f`/`420v`
  for a 4:2:0 surface, `444f`/`444v` for a 4:4:4 one, then the other planar formats, and `x420`
  before BGRA — so a tile decoded into the surface's own format is copied row for row
  (`devices/vtdec_decode.c`, `devices/vtdec_decode.h`, `devices/vtdec.h`,
  `devices/vtdec_wire.c`). Any planar source format (`420f`, `420v`, `444f`, `444v`, `x420`,
  `xf20`) is converted to any destination format it does not match; the log's `decoded a ...`
  lines now name the picture's format, and the lit count reads the picture in its own format.
- A tile session's hardware decoder is kept in a pool (`HV_VTDEC_DECODE_POOL`, 4) when the guest
  closes the session and taken again by the next tile session whose codec and parameter sets match
  (the one in the surface's format preferred), so the wallpaper's tiles reuse one
  `VTDecompressionSession`. Another guest session's decoder is still its own.
- `tests/test_vtdec.c` and `tests/test_devices.c` set the picture's format on their synthetic
  pictures and check a `420f` picture copied row for row into a `420f` surface beside the existing
  `444f` and `x420` checks (`test_vtdec` all pass on the build Mac, its hardware round trip
  skipped; `test_devices` 550 checks, 0 failures; the iOS arm64 objects compile). Not yet booted
  in a guest: the next boot's log with `HV_VTDEC_LOG=1` says whether the tiles read their own
  format and the wallpaper is faster.

### Generate New Serials wrote a corrupted identity, and the boot's UUID overflowed the ROM
- The About This Mac card's identity path had one bug with three faces. The UUID text parser
  treated a dash as the only place a byte starts, but in an 8-4-4-4-12 UUID a byte starts
  after every two hex characters: of thirty-two nibbles only five landed in the
  first-nibble branch, so the parse counted 27 bytes into `out[16]` and wrote eleven past
  it (`host/vm.c` `parse_uuid`, `ios/Henge/Native/henge-vm.c` `henge_vm_machine_identity`).
  The settings copy wrote its overflow over the stack beside it -- the identity being built,
  its serial first -- so pressing Generate New Serials with a UUID set wrote a corrupted
  serial home (`FK1YYZHMSR` came back `GO?__ZHMWR`): the letters-with-`?`-and-`_` strings
  the fields showed, and the model number with `^=` in it, that no generator here can make.
  `generateSerials` saved that output, so every boot after it reported the corrupted
  identity; and `parse_uuid`'s overflow ran on the boot path too, where `out` is the
  identity's UUID field itself -- the eleven bytes landed in the ROM beside it, which is
  the firmware address the guest boots with. The panicking boots' log shows a ROM that is
  not one of Apple's OUIs (`d8:63:75:2f:ff:7f`) beside a `Z^=` model number: the corrupted
  SMBIOS this build booted with. The `j == 16` guard also meant a valid UUID never parsed
  at all, so the guest kept the machine identifier's UUID however the field was set.
- The parse now counts each byte from its own nibble parity in both copies; a valid UUID
  parses to its exact bytes, `j` is 16, and nothing is written past the array. The same run
  reproduced all three states of the settings path: with the last boot's applied identity
  present, the corrupted serial; after the fix, the applied values whole, with the UUID
  override now reaching the guest.
- Generate New Serials also drew the Mac's last applied identity back instead of a new one:
  `MachineIdentity.fresh` called the settings' `henge_vm_machine_identity`, which reads the
  values `MachineIdentity.apply` left for the boot, and mixes them into the result -- the
  button left the board serial and the rest unchanged and could write a blend of old and
  new. It calls `henge_vm_generated_identity` now, the call the changelog already named and
  the one function that reads neither the applied identity nor the Mac's stored fields
  (`ios/Henge/Machines.swift`).
- Verified on the build Mac: the harness over the real functions shows the corrupted serial
  before the fix and the clean paths after, `parse_uuid` returns the exact bytes of the
  UUID it reads and refuses short, bad-character and bad-dash strings; `vm.o` builds for
  macOS and iPhoneOS 27.2, `henge-vm.o` for the app, `test_jit`, `test_mmu` (292),
  `test_platform`, `test_devices` (550) and `test_dt_fixup` all pass. A Mac whose fields
  were filled by the old button should press Revert to Generated or Generate again before
  its next boot: the corrupted values are stored in the machine and the fix does not
  rewrite them. The `syspolicyd` panic sits on the identity-verification path these
  corrupted values feed, so the next boot with a whole identity is also that panic's
  first test.

### Guest Tools from an older Henge build is told so, and the Touch Bar asks for its update
- The Mac's Touch Bar never showed on a Mac whose Guest Tools was installed before the
  Touch Bar existed: the helper from before never asks for the bar, and the app read it as a
  helper that had simply not sent one yet. The helper now reports its interface version
  (`X-Henge-Agent: 1` on every request, `tools/henge-agent.m`), the share server keeps the
  version of the helper that is answering (`host/share.c`, `host/share.h`), and the app reads
  it (`ios/Henge/Native/henge-vm.h`, `ios/Henge/Native/henge-vm.c`, `ios/Henge/Sharing.swift`).
  With Guest Tools running an older helper, Details › Sharing says "Needs update" and offers
  **Update Guest Tools** (the set up command, typed into the Mac; press Return there),
  and the waiting Touch Bar strip says "Update Guest Tools to show the Touch Bar"
  instead of waiting for Guest Tools that is already there. A current helper that has not
  drawn the bar yet reads "Waiting for the Mac to draw its Touch Bar"
  (`ios/Henge/SessionView.swift`, `ios/Henge/TouchBar.swift`).
- The helper also writes a line to `helper.log` when its Touch Bar stream is running and the
  Mac has drawn no strip after a few seconds (`tools/henge-agent.m`).
- Verified on the build Mac: `make build/henge-agent` compiles clean, `make build/test_share`
  passes (57 checks, 0 failures, covering the helper's version header and an older helper
  reading as version 0), and the iOS Swift typecheck passes. Not yet run in a guest: the next
  boot with the updated Guest Tools is what shows the Touch Bar.

### What a guest kernel panic trap was holding is in the log now
- The `syspolicyd` panic this build reached on every boot after a session that ran fine
  (`panic: non-sensical crypto hash method`, through `AppleVPCredentialManager` →
  `AppleVPBootPolicy` → `AppleImage4` → the kernel's corecrypto) names no value: the kernel
  traps on `e7ffdeff` and prints only the backtrace, so the bad hash method corecrypto was
  handed is gone by the time the panic text is read. The trap site is the same kernel function
  each time (text exec + 0x5ede0 on both boots), and the trap is taken before the guest's
  exception is delivered, so its registers and stack are still untouched there. The undefined
  instruction report now prints the guest's x0-x30, sp and the first 24 stack words at sp in
  the same window that already prints a kernel backtrace (the first four undefined
  instructions of the app, `core/exception.c`). The panic's next run says which value was
  out of range and what produced it.
- Everything else in that log reads as guest state, not translated code: the trap sits inside
  the panic backtrace (it is xnu's own panic trap), the walk cache never opened (the gate is
  the first GPU frame and both boots panicked before presenting, `GPU frames/10s 0`), no
  eviction ran (`0 full flushes, 0 evictions`), and the panic came at a fixed guest uptime
  (~31 s and ~20 s) on boots that replayed wildly different amounts of the translation cache
  (2092 spill hits against 38876), which rules the replay volume out as the carrier. What the
  two panicking boots share and the 12-minute session before them did not is the state that
  persists across a stop and a start: the guest's own disk and the translation cache files.
  The next run with `HV_TRANS_CACHE` unset answers the cache half of that from one boot.

### The guest's Model Number is the Mac's own model number, once and whole
- System Information showed the Model Number with odd symbols before a part-number tail: the
  firmware resolves the tree's `model-number` reference (`syscfg/Mod#/0x20,zeroes/0x20`) by
  appending the vmapple config region's `Mod#` slot (`unk8` in `devices/cfg.c`) to the property,
  and that slot still held QEMU's literal `"D/A"` placeholder — the tail of a part number with
  nothing before it. The device tree's model-number replacement also takes a slot too short for
  the whole value as a NUL-terminated prefix now, like the serials, instead of leaving the
  firmware's bytes there (`host/dt_fixup.c`). That alone put the whole generated model number in
  the tree, and the config region's model number in its `Mod#` slot as well then showed it twice
  (`ZJXYYBAZXA6ZJXYYBAZXA6`). The slot stays empty now, so the firmware appends nothing and
  the tree's value (the identity's model number — generated, or edited in the Mac's settings)
  is the whole Model Number (`devices/cfg.c`, `host/dt_fixup.c`).
- `test_dt_fixup` all pass, `test_devices` 550 checks and `test_platform` all pass on the
  build Mac. Not yet booted in a guest: the next boot's System Information Model Number is
  what confirms it.

### The typing loupe stops looking at the login password box once the Mac is logged in
- The loupe kept looking at the display's bottom centre after a successful login: the Face ID
  login latch (`henge_vm_login_screen_seen`) stays set for the whole boot, so the loupe keyed
  off it forever. The session now tracks the login screen itself (`atLoginScreen`): it is armed
  by the latch or a console lock event and clears once the unlock has typed the password in and
  Return, or once the pointer has moved away from the bottom-centre box with the keyboard down
  (`ios/Henge/SessionView.swift`).

### The typing loupe shows its picture again when the keyboard opens
- The loupe's picture only refreshed once the pointer had decided the loupe was wanted, and
  that decision was taken only when the guest reported a pointer (`havePointer`): a Mac that
  hid its cursor (or reported it in the upper half, or a keyboard opened before the field was
  tapped) left `loupeWanted` false for the whole keyboard — the loupe hidden and the capture
  loop in its "hidden, so no frame is cropped" branch, so no frame ever showed. The pointer
  is read every tick until the loupe opens (the lower half, the login screen, or no pointer
  reported at all, looking at the middle as before), and once opened for the keyboard it
  stays: a parked corner cannot hide it again. The window's size no longer gates the crop
  before it has been laid out (zero reads as landscape), and zooming out with the keyboard
  up no longer cancels the loupe task that `loupeActive` has just started
  (`ios/Henge/SessionView.swift`).

### Every page draws its own title again, and a quick tap on Start always starts the Mac
- The tab pages' titles (Home, Install, Settings) were drawn by the root as one overlay above
  the pages and moved by hand — so Home's title stayed put while the page moved or scaled (a
  start's flight, the pop back from Machine settings) and its scroll reading went back to the
  root on every frame. The title is now a view of the page itself: Home's header draws and
  pins its title from its own scroll reading, with the version and JIT badge blurring as it
  pins and the whole header scaling on overscroll; Install and Settings draw theirs with
  `DeskSubtitle` (the same local title the pushed pages use). The root's title overlay is
  gone, so the title fades, scales and slides with its page (`ios/Henge/HomeView.swift`,
  `ios/Henge/InstallView.swift`, `ios/Henge/SettingsView.swift`, `ios/Henge/HengeApp.swift`).
- Pushed and sheet titles are placed from their bar: iPad's pushed pages start 42 points below
  the 44-point bar (was 40, 2 points off the tab height) and Details pins 8 points below its
  bar (`ios/Henge/Theme.swift`).
- A quick tap on Start gave the preview's bounce under the finger and then never started the
  Mac: the press-down state change could swallow the button's short tap. The Start button no
  longer drives the under-finger bounce, so its action always lands and the start runs its own
  give and flight (`ios/Henge/HengeApp.swift`).
- During a start's zoom the preview was drawn above the scroll-edge gradient and a pinned mini
  title again once the titles moved into their pages. The gradient now sits above the preview
  (`scrollEdge`/`topEdge` at `zIndex(2)`, the preview at 1), and the tab pages report their
  pinned state to the root (`DeskSubtitle`'s `reportKey`, Home's header), which draws the pinned
  mini title above the preview and the gradient (`zIndex(3)`) and leaves it upward with the tab
  pill; the idle title stays under the preview with its page (`ios/Henge/Theme.swift`,
  `ios/Henge/HomeView.swift`, `ios/Henge/InstallView.swift`, `ios/Henge/SettingsView.swift`,
  `ios/Henge/HengeApp.swift`).

### The ring stops trading slots, the hoisted exit checks exit_req again, and the inline timer read leaves NZCV alone
- `hv_jit_evict_next` (`host/jit_region.c`) is FIFO again. `9991908` took back the least recently used segment and,
  when that was not the oldest, **traded `seg_map` slots** between the segment being taken back and the cold one.
  That moved a *live* segment to another ring slot while nothing bumped its `seg_epoch`: a CPU holding a cached
  1 MB `chunk` in it passed `chunk_take`'s epoch test, kept writing into it, and the ring handed the slot over to
  the writer, which refilled the same bytes — code placed on top of code that was still running. It is the shape
  of every field log since: the guest gets through the boot and panics later in whatever the overwritten block
  belonged to (`opendirectoryd` through `IOCrypteAcceleratorFamily`/`AppleS8000AES` in the 0.3.5 (101) logs, with
  the AES engine idle 30.8 s before the dump and no failed command). A ring slot, the physical segment it names,
  `seg_chunk_head`/`chunk_len`/`seg_slots` and a CPU's cached chunk are the same index only while `seg_map` is the
  identity; the LRU order can return once the epoch and the slot lists move with a segment. `hv_jit_use`,
  `seg_used` and `fill_seg` stay (the panic dump and `--stats` read them), and `evict_moved` is now always 0.
  `tests/test_jit.c`'s `test_evict_uses` asserts the oldest is taken, that no slot moves, and that only the taken
  segment's epoch moved.
- `put_branch_exit` (`core/translate.c`) tests `exit_req` again for a branch whose hot part hoisted the test
  (`plain == 2`). `9991908`'s hoisted asked path jumps to that exit's own slow code when a request is pending, and
  the exit was emitted with `check = 0`, so the requested exit *chained into the target block and went on running*
  — the one thing a request exists to prevent (an interrupt undelivered, a stop-the-world flush running while a
  CPU keeps executing code it is about to rewrite). Only `plain == 1` skips the test now. This is the failure the
  project recorded when it turned the hoop off (`8f9e492`: "macOS 27 panics in the guest with it on"), and the
  asked path has been rewritten since (`9991908`) without ever being booted.
- `HV_HOIST_CHECK` stays **on** by default (`core/machine.c`, `ios/Henge/EngineTuning.swift`): the panic that
  had it turned off in `8f9e492` is the skipped exit test above, and a macOS 27 boot with it on now reaches the
  desktop. Its row's detail says the exit still tests the request itself.
- The diagnostic and measuring knobs are off by default now, each still one switch away
  (`ios/Henge/EngineTuning.swift`): `HV_WC_CHECK`, `HV_PREDSTAT`, `HV_TLB_FLUSH_ALL`, `HV_JIT_CAP`,
  `HV_VTDEC_LOG`/`HV_VTDEC_TRACE` were already off and `HV_STATS`/`HV_STATS_HASH` now default to 0 — a start no
  longer writes a stats block every ten seconds to its log. `HV_WALK_LOG` stays on: it is not a log but the race
  rule a remote flush uses to skip another page's walk, and off it costs a CPU's time in a login's switch storm.
- `HV_SWITCH_FLUSH` is **2**, the checked skip, by default (`core/machine.c`, `ios/Henge/EngineTuning.swift`).
  It is not a diagnostic: it declines a guest `TLBI VMALLE1`. But a macOS 27 boot **panics in the guest with the
  skip off and reaches the desktop with it on** — with the skip off, xnu's post-switch flush executes about 800
  times a second — so doing that flush is what the boot cannot survive, and the skip (one in 128 verified against
  the page tables with `hv_tlb_check_all`, the flush done when anything kept is out of date) is the configuration
  that runs. The switch used to write `1`, the unchecked skip; it writes `2` now, and its row says why it is on.
- A whole-TLB flush can no longer miss an entry (`core/mmu.c`). `hv_tlb_flush` clears only the entries named in the
  fill logs, which holds only if every valid entry is logged. A process switch's restore appended its entries to
  `user_fills` with **no bound check** (up to `HV_STASH_CAP` entries on top of the fills since the switch), so the
  log could be written past its end and the flush then both trusted a garbage slot and left restored entries
  live: a whole-TLB flush that does not flush. The restore now takes the fill's two steps (write while there is
  room, then the count one past the cap as the "clear everything" marker), and `hv_tlb_flush` clears all four
  tables when either log is over its cap or holds a code that is not a TLB slot, instead of trusting it.
  `tests/test_mmu.c` checks the log's marker, that a full log's flush leaves nothing live, and that a log holding
  a code past the array makes the flush clear the tables rather than clear that "entry" (292 checks).
- Verified on the build Mac: `make build/mmu.o build/vm.o build/dispatch.o build/translate.o build/jit_region.o`
  and the iOS arm64 objects (`build/ios/host/vm.o`, `build/ios/core/{dispatch,mmu,translate}.o`,
  `build/ios/host/jit_region.o`) compile with the iPhoneOS 27.2 SDK and no new warnings (the pre-existing ones in
  `translate.c`, `dispatch.c`, `mmu.c`, `trans_cache.c` and `test_jit.c` stay); `test_jit` passes both with the
  hoist on and off (12 programs x 2 seeds, ring: 122112 evictions, 0 moved, 0 full flushes), `test_mmu` 292 checks,
  `test_mem` 12 programs x 4 modes, `test_exc` 100 checks, `test_trans_cache` and `test_devices` (550 checks) 0
  failures. Booted on the iPad with the hoist and revive on: the guest reaches the desktop, no `Kernel
  data abort`/`pvpanic`, and the ring logs `0 moved`; and with `HV_SWITCH_FLUSH` off it panics, which is what
  pointed at the flush above.
- The inline `MRS` of `CNTV_CTL_EL0`/`CNTP_CTL_EL0` (9655bca, `translate_timer_read`) built ISTATUS with
  `subs xzr, now, cval` + `cset`, which **wrote the host NZCV** — the guest's NZCV, which a block keeps in the
  register for its whole run. A guest `cmp`/`b.cond` across that read could branch on the timer compare. It is now
  the flag-free form (`sub`, `sub #1`, `lsr #63`, `and`, `orr`), same answer: bit 2 set iff enabled and
  now >= cval.
- Verified on the build Mac: `make build/vm.o build/dispatch.o build/translate.o build/jit_region.o` and the iOS
  arm64 objects (`build/ios/host/vm.o`, `build/ios/core/{dispatch,mmu,translate}.o`,
  `build/ios/host/jit_region.o`) compile with the iPhoneOS 27.2 SDK and no new warnings; `test_jit` passes both
  with the hoist on and off (12 programs x 2 seeds, ring: 122112 evictions, 0 moved, 0 full flushes),
  `test_mmu` 288 checks, `test_mem` 12 programs x 4 modes, `test_exc` 100 checks, `test_trans_cache` and
  `test_devices` (550 checks) 0 failures. Booted on the iPad with the hoist and revive on: the guest reaches the
  desktop, no `Kernel data abort`/`pvpanic`, and the ring logs `0 moved`.

### The idle title stays under the flying preview while a pinned mini title rides above it with the pill
- During a start's zoom the title was always drawn above the preview. Now its layer follows its
  state: the idle title sits under the preview and fades and scales down with the page like the rest
  of Home, while a pinned mini title stays above the preview and leaves upward with the tab pill —
  on iPad and iPhone alike (`zIndex` in `ios/Henge/HengeApp.swift`).

### A tab page's title comes back as a pushed page starts to close, not only after it has settled
- Closing Machine settings, Engine settings or Keyboard left the tab page's title invisible for the
  whole pop: the tab's `pushed` flag only cleared when the navigation path changed after the
  transition settled, so the root kept the title hidden until then. The pushed pages now report
  their pop the moment it starts (`PageLeaving`, the hosted view controller's `viewWillDisappear`),
  and the tab clears `pushed` there, so its title returns with the page under the closing one
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/SettingsView.swift`).

### A pinned mini title leaves with the tab pill on a start, while the large title still scales down with its page
- The large Home title fades and scales down with its page behind a start's preview, but a pinned
  mini title now leaves upward with the tab pill it sits under (`Desk.zoomHide`), opaque on the way
  up, and comes back down with the pill on a close — instead of scaling down with the page
  (`ios/Henge/HengeApp.swift`).

### The preview's bounce is lighter, shorter and eased, so it comes off smooth rather than stiff
- The bounce dipped 7% inward (to 93%) over a straight 0.3 s run and rose back on the zoom's
  sharp curve over 0.3 s — it stopped dead at the bottom and the rise held still before
  hopping back, which read as a stiff flinch. It now dips 3% (to 97%) and both halves are an
  ease-out over 0.2 s (`DeskMotion.give`/`recover`): it moves from the first frame and
  glides to rest, a soft breath in 0.4 s instead of 0.62 s. The start's and close's waits
  follow the shorter give and rise (0.2 s each), the close's bounce still after the zoom's
  0.32 s (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).
- The start's bounce now happens under the finger: holding the Start button gives the
  preview inward at once (`DeskButtonStyle`'s press callback, `RootView.startPressed`), and
  the lift starts the zoom from the bottom of the bounce the moment it comes off — it scales
  up without waiting out the give after the tap. A press let go without a start (the finger
  slid off) brings the bounce back and leaves the preview on the hero. A start with no press
  before it (the Start Up Fresh dialog) still gives and then flies as before; the close is
  unchanged (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).

### The typing loupe opens at the login screen wherever the pointer is, and leaves before the keyboard does
- The loupe only opened when the pointer was in the lower half of the Mac's screen — the
  half the keyboard usually covers — so at the login screen, with the pointer in the upper
  half, it never came up. At the login screen (`henge_vm_login_screen_seen`) it now opens
  wherever the pointer is, as it only looks at the bottom centre there anyway
  (`loupeWanted` in `ios/Henge/SessionView.swift`).
- Minimizing the keyboard left the loupe fading out on the panel spring (0.4 s with bounce)
  while the keyboard was already down: it slid to the screen's bottom and sat there for the
  last of the spring. It now leaves on a shorter ease-out (`DeskMotion.loupeOut`, 0.15 s),
  quicker than the keyboard's own minimize, so it is gone as the keyboard goes down; it
  still arrives on the panel spring (`ios/Henge/Theme.swift`, `ios/Henge/SessionView.swift`).

### The crash handler reconstructs the inline TLB check that faulted, and the switch-flush check says what it found
- The `HV_SWITCH_FLUSH=2` run of 0.3.5 (101) `36842d18d64a` (same knobs: `HV_WC=1`, `HV_WC_CHECK=1`,
  `HV_WALK_LOG=1`, `HV_SWITCH_FLUSH=2`, `HV_STATS=10`, 4 CPUs, 7168 MB, 1843 MB code cache) made one
  host `signal 10` and then the guest's `opendirectoryd` panic; 0 full flushes, 10 evictions, none in
  flight at the crash. The fault was a data abort write (`ESR 0x92000047`, EC 0x24, DFSC 7) at host
  `0x29b12e870`, on `stp x29, x30, [x6]` at `pc 0x120ea2d54` (segment 2, chunk 47 +0x3ad54), right
  after the inline check's `add x6, x6, x15`, so `x6 - x15 = 0x120ea2d50` is the guest address the
  check compared and `x6` is the fault address. Two things there cannot both be true of a check that
  ran: `x7` (0x104685be4) is below `x28` (0x1770e3b00, CPU 1) and so is not the slot base
  `add x7, x28, x7, lsl #5` computes (it equals `x8`, a guest value: the host's x7 is scratch), and
  no TLB fill can have the addend `0x17a28bb20`, because a fill's addend is a RAM host address less
  the page's VA and that one lands at `0x29b12e870`, below every RAM region. So either the block was
  entered past the start of its check (a chain, a return or a cached target landing in the middle), or
  the tag and the addend the check read were never one entry's. `on_ill` (`host/vm.c`) now answers
  both: when the instruction before `pc` is `add Rd, Rd, x15` and `Rd` is the fault address, it prints
  the guest address that addend was added to, the slot's entry in all three tables as they stand,
  where each addend would put it, and what a walk of the page gives now; the CPU's `el`, `ttbr0`,
  `ttbr1`, `tcr`, `sctlr`, `pstate_extra` and ASID; every live or stashed entry anywhere that holds
  the same addend (a stale entry put back from a stash is how one survives a mapping change); and the
  chain slots and return-table entries that name an address within 0x40 before `pc`, which is what a
  chain into the middle of a block leaves.
- The `switch-flush checks/s` line now reports what `hv_tlb_check_all` found as a running total, not
  only as a rate: one entry in a 10 s interval rounded to `found out of date 0` even though the run
  logged 8 `switch-flush check: stashed entry ... is out of date` lines, which reads as if the skip had
  never kept a stale entry (`core/dispatch.c`).
- `hv_tlb_check_all` (`core/mmu.c`) now walks every pass, the live TLB's included, inside one `walk_begin` /
  `walk_end` window. Only the stash passes were bracketed before, so a TLBI of a page arriving from another CPU
  during the live pass could clear an entry between the check's walk and its answer, and the check then counted
  what it read either side of the clear; with the window the remote drop is raced and left to this CPU, exactly as
  the walk cache's miss path does it.
- `tests/test_mmu.c` adds a check of `hv_tlb_check_all` itself: a current entry counts nothing and an entry whose
  leaf now maps another page counts one, with the walk window shut again after each (the change above is a window
  held across every pass, so an unbalanced one would show as an odd `walk_seq` or a live `walk_depth`), and a remote
  drop arriving inside that window is raced and left to the CPU.
- Verified on the build Mac: `make build/vm.o build/dispatch.o build/mmu.o`, `make build/ios/host/vm.o
  build/ios/core/dispatch.o build/ios/core/mmu.o` (iPhoneOS 27.2 SDK) build with no new warnings (the pre-existing
  ones in `translate.c`, `dispatch.c`, `mmu.c`, `trans_cache.c` and `test_jit.c` stay), `./build/test_jit` passes
  every test (12 programs x 2 seeds, 0 failures, ring: 122112 evictions, 0 full flushes) and `./build/test_mmu`
  reports 288 checks, 0 failures. Not yet booted in a guest: the next `signal 10` dump says which of the two the
  crash was (a slot/return entry naming an address a little before `pc`, or an entry whose tag and addend are not
  one entry's), and the switch-flush stat now shows whether the skipped TLBI kept anything bad between checks.

### The Home page stops re-running the root on every scroll frame
- The Home lag was not the title's scroll logic (the pushed pages' titles use the same) but where
  its offset goes: a tab page reports its title's scroll to the root, and the root re-evaluated its
  whole body — Home included — on every report, while a pushed page's `DeskSubtitle` keeps its
  scroll in its own state and re-runs only its title. The reported offset is now folded
  (`Desk.reportedTitleOffset`): negative offsets (overscroll) pass through, and positive ones fold
  to the pin threshold or zero, so the root only hears of a change when the title pins, unpins, or
  is pulled below its top (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).

### The Home title fades and scales down with its page as a start's preview flies, instead of leaving with the pill
- The title was hidden with the tab pill during a start's preview zoom, moving up out of the view with
  it. It now stays with the page: it takes the page's fade and its 0.96 bottom-anchored scale on the
  zoom's ease, so the title shrinks down behind the flying preview like the rest of Home, while the
  pill still leaves upward (`ios/Henge/HengeApp.swift`).

### The Home title stays on its header and the pushed titles pin under their bar
- Pulled down past its top, the Home title drifted away from its version and JIT badge: the
  header's scroll reading sat inside the header's own scale, so the measured offset followed the
  scale and fed it back — the title moved off its block and the whole Home page lagged with the
  extra updates each frame. The reading is now outside the scaled header, unscaled, so the title
  stays on its block and the Home page scrolls smoothly again (`ios/Henge/HomeView.swift`,
  `ios/Henge/Theme.swift`).
- On iPad the pushed pages (Machine settings, Engine settings, Keyboard, the Details sheet) put
  their content below their bar by `pageTop` (86), which already includes the tab pill's
  clearance the 44-point navigation bar takes there — so their titles rested and pinned about 44
  points too low. A pushed page now starts `pageTop - tabPillClearance` (40) below its bar, the
  same height as a tab page's title, and pins 10 points below the bar; the Details sheet (which
  starts `sheetTop` below its bar) pins 8 points below it instead of up into it
  (`contentTop(pushed:)` and `DeskSubtitle`'s `travel` in `ios/Henge/Theme.swift`,
  `ios/Henge/SessionView.swift`).

### The eviction takes out any slot whose value names the segment, and the crash handler names the fault
- The `HV_SWITCH_FLUSH=2` run (0.3.5 (101) `4eee52baba41`, `HV_WC=1`, `HV_WC_CHECK=1`,
  `HV_WALK_LOG=1`, 7168 MB, 4 CPUs, 1843 MB JIT region) crashed in translated code twice (`signal
  10`, `SIGBUS`) on CPU 2 and CPU 3, both in segment 3 after `evictions 4`, at `rx+0x2ca317c4` and
  `rx+0x2ca246e0` (the same 1 MB chunk, chunk 23, and no block in that chunk was in the segment's
  list), so both looked like a couple of CPUs running old code the writer had just refilled there.
  The first fault was a data abort at `x7 + 0x600` (`x7 = 0x24ac707700` was not a TLB slot base
  on that CPU) and the second had `si_addr == pc`; in the second the inline TLB check's
  `add x7, x28, x7, lsl #5` should have put x7 within 1 MB of `x28`, yet `x7` was a guest-like
  value, which says the CPU entered in the middle of a block. The eviction's late scan only looked
  at slots whose `slot_tseg` still named the segment; a slot whose value pointed into the segment
  while its tag was cleared or named another segment was missed, and its site's B stayed patched
  into code the ring fills again.
- `evict_drain` (`core/dispatch.c`) now reads each slot's value as well as its tag, over
  `min(nslots, max_slots)` (the old loop went to `nslots`, which can run past `max_slots` when
  several CPUs take a slot at once), and unchains any slot whose value is inside the segment being
  taken back: the slot is cleared, its tag removed (and its bitmap bit and page list entry with it)
  and its site's B rewritten to its stub and the conditional branch back to the site, whether or not
  the tag said the segment. A count of those (`by value only`) and the first four are logged. The
  drain also resets both halves of every CPU's branch cache and clears its front cache again before
  the segment is handed back, next to the return-table clear, so an entry a CPU filled while the
  eviction ran cannot name the segment either. `tests/test_jit.c` adds `test_evict_untagged`: two
  exits in segment 1 pointing into segment 0 with no tag and with another segment's tag have their
  slots cleared and their sites' Bs restored by the eviction.
- `on_ill` (`host/vm.c`) now prints the faulting instruction's ESR (exception class, fault status
  and read/write), FAR and `si_code`, where the fault address, PC and scratch registers land in
  `m.ram`, every RAM region, the JIT ring's eviction state (`evict_seg`, state, scan/list/slot
  cursors, `seg_map`/`seg_epoch`/`seg_used`, `fill_seg`, `wrapped`), the PC's segment, offset and
  1 MB chunk, the TLB entry at `x7` only when `x7` is a real slot base (`x7 - x28` in the TLB's
  4 MB, read with the layout's table/slot), any TLB entry whose host address covers the fault
  address, any slot, return-table entry or branch-cache entry still naming code in the PC's page, and
  each CPU's `last_stub`, `helper_ret` and `refill_ret`. The old `x7 <= sizeof(HvCpu) - ...` check
  accepted offsets into the return tables as TLB slots, and `if x6 is the access address` now says
  so instead of assuming `x6` is a guest VA (guest x6, x7 and x15 live in the HvCpu; host x6, x7 and
  x15 are scratch).
- Verified on the build Mac: `make build/test_jit build/test_mmu build/vm.o` builds with no new
  warnings (the existing ones in `translate.c`, `dispatch.c`, `mmu.c`, `trans_cache.c` and
  `test_jit.c` stay), the iOS arm64 objects `build/ios/host/vm.o` and `build/ios/core/dispatch.o`
  compile with the iPhoneOS SDK, `./build/test_jit` passes every test including
  `test_evict_untagged` (12 programs x 2 seeds, 0 failures, ring: 122112 evictions, 0 full flushes),
  and `./build/test_mmu` reports 283 checks, 0 failures. Not yet booted in a guest: the next log's
  `signal 10` dump (if any) now says whether the fault was an instruction or data abort and whether
  a slot, return-table entry or branch-cache entry still named that chunk.

### The Face ID prompt comes as the login window's picture begins to appear
- The biometric unlock waited for the screen's lit share to pass 0.12 (`MacPreview.litShare`),
  which the login window's wallpaper passed only once it had filled enough of the screen — a few
  seconds behind the window. The wait keeps the boot screen's own share now, read on its first
  sample (capped at 0.04, so a window already up when the wait starts cannot raise it out of
  reach), and asks once the share rises 0.02 above it — 0.03 at least — so Face ID comes as the
  picture begins to show, the few bright pixels of the Apple logo and the progress bar staying
  under it (`ios/Henge/SessionView.swift`).

### The typing loupe leaves animated, stays to the lower half, and looks at the login screen's password box
- Minimizing the keyboard closed the typing loupe in one frame: the view left the hierarchy with
  the typing flag and its transition never played. It is mounted now and driven by its own opacity
  and small scale (the panel spring), so it shrinks and fades out while the keyboard slides away —
  and in the same way when the keyboard's own hide key or the pill's button closes it
  (`ios/Henge/SessionView.swift`).
- The loupe now appears only when the pointer is in the lower half of the Mac's screen when the
  keyboard comes up — the half the keyboard usually covers — read once and held while typing, so a
  parked cursor at a corner does not hide it again (`loupeWanted` in `ios/Henge/SessionView.swift`).
- At the login screen, told by the Face ID check (`henge_vm_login_screen_seen`), the loupe only
  looks at the bottom centre of the display instead of the pointer, where the password box sits
  (`ios/Henge/SessionView.swift`).
- The loupe's picture no longer refreshes while the loupe is hidden — the pointer was above the
  lower half, or the layout puts it away (portrait, or the zoom map in its corner) — so no frame is
  cropped or waited on for nothing; it takes a fresh picture when it next shows
  (`ios/Henge/SessionView.swift`).

### The shut-down question bounces out of its button, and the shutting-down card arrives out of focus
- The shut-down question (`stopPrompt`) eased in from 94% on the panel spring: it now pops out
  of the pressed button on a bounce spring (`DeskMotion.bounce`, 0.5 s with bounce 0.4), from
  60% and transparent past its own size and back.
- The dim and the card were children of a stack that appeared with them, and a transition
  only plays for a view arriving in a container that stays: the question arrived unanimated.
  They are siblings of the session's own stack now (the dim under the card, `zIndex` 2 and
  3), so the bounce plays.
- The bounce still grew the card out of the screen's middle-left, never from above the
  Shut down button: a transition's `.scale(anchor:)` is read across the stack — a share of
  the screen, not of the card — so the card's top-centre anchor landed at the screen's
  top-centre, beside the button it hangs from. The question is mounted with the session and
  moves by its own state now: a scale effect on the card itself, anchored at its own top
  edge (its bottom edge above the button), so the bounce grows the card straight out of the
  pressed button and shrinks it back into it.
- Every way out of the question — tapping elsewhere, answering it, the keyboard or the rows
  hiding, the stop — now closes it on the same bounce reversed (it shrinks back to 60% and
  fades), never the panel spring.
- The shutting-down card only faded in. It now arrives like a search opening (`deskFocus`): larger
  (1.25×) and blurred (16 points) before it is seen, shrinking to its own size as it sharpens and
  landing at normal size. It leaves the same way back — larger and blurred again as it fades, the
  reverse of its arrival — and the dim is its own full-screen layer that only fades, inside the
  card's scale it would have shrunk from the screen's edges (`DeskFocus` in
  `ios/Henge/Theme.swift`, `ios/Henge/SessionView.swift`).

### The tab pill and title leave upward over the start zoom, which now lands in 0.32 s
- When a start's preview zoomed to the screen it flew over the tab pill and the page title, cutting
  them off for the whole flight. The preview now draws above the page but under the pill and the
  title, and those two leave by moving up past the top of the view as the zoom runs
  (`Desk.zoomHide`, 180 points), opaque on the way, so the zoom never covers them; on a close they
  slide back down with the shrink (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).
- The zoom and the bounce's rise back to full are a lot shorter: `DeskMotion.zoom` and
  `DeskMotion.recover` run 0.32 s and 0.3 s (both were 0.7 s), and the start's and close's waits
  follow them — the bounce is 0.62 s instead of a second, and a close's bounce in after the shrink
  is 0.3 s instead of 0.7 s (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).

### The page's title swaps in one piece, never crossfading the old and new titles for a frame
- At a tab switch the old title faded out (0.2 s) before the new page arrived, but the new title's
  string changed inside the arrival's `withAnimation`, so SwiftUI crossfaded the two strings inside
  the root's `Text` and one frame drew both titles over each other. The root now keeps the words it
  draws (`shownTitle`) and swaps them while the title is at opacity 0 and outside the animation, so
  only the new title fades in (`ios/Henge/HengeApp.swift`).

### The JIT screen describes each step, and "JIT is on." drops the description for a checkmark
- The JIT status overlay always showed the same description ("The screen may hold still while
  the debugger attaches.") through every step, and its wheel kept turning while "JIT is on."
  was read. The coordinator now carries the description beside the status (`detail`): the
  check's step says "Mounting DDI, this will take a few seconds", the wait on the debugger
  keeps the attaching line, and "JIT is on."
  clears it — the overlay swaps its wheel for a green checkmark in the wheel's place for the
  last second before it leaves (`JITCoordinator` in `ios/Henge/JIT/JITSetup.swift`,
  `StatusOverlay`/`JITStatusOverlay` in `ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`,
  `ios/Henge/JIT/JITSetupView.swift`).
- The overlay is mounted while hidden, so the step it arrived with swapped in from the
  placeholder it sat with ("Enabling JIT…", no description) — a ghost step before the
  first, its description only appearing at that swap, and the last run's description under
  the new step's title while it held. `JITStatusOverlay` now counts its arrivals
  (`arrival`) and `StatusOverlay` lets its held lines go the moment it comes in
  (`reset`), so each arrival draws its lines directly; changes while it stands still
  swap by the blur.
- The checkmark popped in at once, ahead of the words. The symbol is now part of the
  swapped value (`StatusLines.done`): the wheel blurs out with the old lines and the
  checkmark blurs in with "JIT is on." on the same progress.

### Pushed pages pin their titles too, the pin lands 0.22 s, and the overscroll's growth takes the whole pull
- The tab pages' title pinned and grew, while Machine settings, Engine settings, Keyboard and the
  session's Details kept a plain title that scrolled away. `DeskSubtitle` now pins and shrinks under
  its bar (`Desk.subtitleCollapse`: 30 points on iPad, 8 on a phone), centres itself, and grows
  upward when the page overscrolls past its top — drawn by the page, since these views live in their
  own navigation stacks and over the session, where the root's title never reaches. Each scroll view
  names its scroll space ("page scroll") for it (`ios/Henge/Theme.swift`, `ios/Henge/MacSettingsView.swift`,
  `ios/Henge/EngineSettingsView.swift`, `ios/Henge/SettingsView.swift`, `ios/Henge/SessionView.swift`).
- The pin's transition is a 0.22 s spring with no bounce (`DeskMotion.pin`), instead of the 0.3 s
  ease it took before, so it reads as one quicker, smoother motion of the title, its header and its
  edges (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).
- The overscroll's growth is 1.25× again (it had gone to 1.5×), but it now spans 160 points of
  pull — smoothstep, slow at first and settling at the full quarter only at the end — instead of
  reaching its old maximum after 15 points of drag, on the tab and pushed pages alike
  (`Desk.titleOverscrollPull`/`Desk.titleScale` in `ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).

### The crash handler names the TLB entry a translated crash read, and where its addend lands
- The second host crash of the `HV_WC=0` run (`ldr x0, [x6, x15]` at `rx+0x498f5dc4`: its inline
  TLB check passed, the tag matched the page of `x6`, and `x6 + x15` from the entry's addend was
  not mapped) is still open. Its crash report could not name the entry: `on_ill` read
  `x7 + 0x500`, an offset from the layout before the TLB moved to `HV_CPU_TLB` (0x600), and so
  printed words 0x100 before the entry the tag check had used. Nothing in the engine changes
  here: the next run should report the pair that disagreed before anything is fixed on a guess.
- `on_ill` (`host/vm.c`) now checks `x28` is one of the machine's CPUs before treating it as
  `HvCpu`, then prints the entry at `x7 + HV_CPU_TLB`: in the table-major layout `x7` already
  names the table (`put_tlb_slot` adds it), so one entry is printed with its read, write and
  exec tags and addend; in the slot-major layout the slot's three tables are printed. It also
  prints the slot the guest VA in `x6` indexes in all three tables, computes `x6 + addend` for
  each, and says whether that host address is in one of `m->ram`'s regions (with the region's
  index, offset and guest pa) or in none, so the next log says whether the entry held another
  page's addend or an addend outside RAM.
- Verified on the build Mac: `make build/vm.o` builds with no warnings, and after `xcodegen
  generate` the simulator build `xcodebuild -project ios/Henge.xcodeproj -scheme Henge
  -configuration Debug -sdk iphonesimulator -destination 'generic/platform=iOS Simulator'
  -derivedDataPath build/DD CODE_SIGNING_ALLOWED=NO build` reports BUILD SUCCEEDED, the engine
  build script included, so the new dump compiles into the app. The next guest run (0.3.5 (101)
  4eee52baba41) had no host crash — the guest panicked on its own and asked for a restart — so
  this dump is still not exercised: the next `HV_WC=0` crash's `tlb entry at ...` and `tlb slot ...`
  lines are what name the tag/addend pair.

### The walk cache reads the leaf descriptor again, so a page remapped or invalidated behind it is walked
- The last checking run (`HV_WC=1`, `HV_WC_CHECK=1`, `HV_WALK_LOG=1`, 7168 MB, 4 CPUs, 0.3.5 (101)
  9a621e5e6c10, macOS 27, iPad16,3) found the stale answers the walk cache had still been giving:
  about 40 `walk cache check:` lines, all in the user half (bit 55 clear) and none for a kernel VA.
  All but one had the cache answering valid (the same pa, `rwx 110` or `100`, attr `ff`) where the
  walk now found `fsc b` (access fault at level 3, `rwx 000`, the same pa): xnu had cleared the
  user PTE's access flag and the cache still answered it valid. The other, cpu 0 `pc 0x19f813d10`
  write to `va 0x2028fd530`, had the cache answering `pa 0xb7281530` `rwx 100` where the walk found
  `fsc 7` (translation fault at level 3): the PTE was invalid and the cache still answered it. Both
  are leaf descriptors changed in place without a TLBI the cache saw; the cache was keyed only on the
  address space, page, and TCR/MAIR/SCTLR, so nothing told it the tables had changed under it.
- A walk now keeps the leaf descriptor it found and where it read it: `HvWalk` gains `desc_pa` and
  `desc` (`core/mmu.h`), `walk_page_tables` records `base + idx * 8` and the descriptor where it
  reaches the leaf (`core/mmu.c`), and `HvWalkCacheEntry` keeps both (`core/cpu.h`). On a hit,
  `wc_find` reads that descriptor again with `read_desc` and answers only if it is still the one it
  cached; otherwise the lookup is a miss, walks the tables, and caches what the walk finds now. So an
  access flag xnu cleared faults as hardware would (access flag at the leaf's level), an invalidated
  PTE faults translation, and a remapped leaf answers the new pa -- none of them is ever answered from
  the old entry. A change above the leaf (a table pointer replaced without a TLBI) still reads the
  old leaf and is what `HV_WC_CHECK` goes on counting; `HV_WC_CHECK`'s comment says so, and the
  next checked run only shows those. The entry is 64 bytes (`desc_pa`, `desc` and `pad[3]`), a set
  256 bytes (two cache lines, two ways each), the cache 256 KB per CPU (was 160 KB); `sizeof(HvCpu)`
  is in the Instant Resume fingerprint (`host/snapshot.c`), so a snapshot saved before this build is
  refused once, as after any layout change. `docs/architecture.md` describes the leaf read and the
  new size.
- `tests/test_mmu.c`: `desc_at` finds a descriptor at a level, as `map` builds the tables.
  `walk cache flush_user: kernel walk survives` and `walk cache switch: kept across it` no longer
  remap the leaf before expecting the old answer (a remapped leaf is a miss now); they keep the leaf
  unchanged and the counters prove the walk stayed in the cache. The `HV_WC_CHECK` block now checks
  the leaf fix: an access flag cleared in the leaf faults `HV_FSC_ACCESS(3)` and putting it back lets
  the old entry answer; an invalidated PTE faults `HV_FSC_TRANSLATION(3)`; a remapped leaf returns
  the new pa with 0 hits, 1 miss and 0 bad; a table above the leaf pointed at another leaf table is
  still a stale hit, answers the old pa and counts 1 (`wc_check_bad`); with the check off that stale
  hit still answers and counts nothing.
- Verified on the build Mac: `make build/test_mmu build/test_jit build/test_exc build/test_mem
  build/test_trans_cache` builds (the warnings are the ones already there), `./build/test_mmu` 283
  checks and 0 failures (the test's check line prints the table-above stale hit: cpu 1, `va
  0x600000010`, cache `0xc0000010`, walk `0xd0000010`, 1 bad), `./build/test_jit` 0 failures
  (return-table test's eviction in 92 visits), `./build/test_exc` 100 checks and 0 failures,
  `./build/test_mem` and `./build/test_trans_cache` 0 failures. The app builds too: after
  `xcodegen generate` (the committed `ios/Henge.xcodeproj/project.pbxproj` is behind),
  `xcodebuild -project ios/Henge.xcodeproj -scheme Henge -configuration Debug -sdk iphonesimulator
  -destination 'generic/platform=iOS Simulator' -derivedDataPath build/DD CODE_SIGNING_ALLOWED=NO
  build` reports BUILD SUCCEEDED, the engine build script included, so the changed layout compiles
  into the app. Booted in a guest: build 0.3.5 (101) 4eee52baba41 (`HV_WC=1`, `HV_WC_CHECK=1`,
  `HV_WALK_LOG=1`, 7168 MB, 4 CPUs, macOS 27.3) ran to 293 s with no `walk cache check:` line and
  `0 bad/s checked` on every stats line (hits 248K/s against 379K/s misses at 57 s, 53K/s against
  163K/s at 190 s): every hit walked again gave the same answer, so the stale leaf answers the
  check had found are gone. The guest still panicked at 293 s with the same deterministic data
  abort (`pc 0xfffffe001281bb48`, `far 0xfffffe2305d94001`, pid 69 `opendirectoryd`, 2 bytes past
  the `kalloc.type.var2.128` element `[0xfffffe2305d93f80, 0xfffffe2305d94000)` whose next page
  `0xfffffe2305d94000` is unmapped); no host crash happened, so the crash-handler dump was not
  exercised. The AES ring at the panic put its last event 84.7 s before the dump, its last work two
  completed 32-byte CBC jobs (no failed command, engine idle), so this panic is neither a stale
  walk-cache answer nor an AES command still in flight.

### "JIT is on." stays up to be read, and the status overlay swaps the description with the title
- The overlay's two lines were separate: the title swapped by the blur, and the description
  was simply replaced — a change to it landed as a cut, and a phase that changed both showed
  the old description under the new title. Now the title and the description are one pair:
  a change to either blurs the old pair out completely first (0.3 s) and brings the new pair
  in (0.35 s) over the same progress and blur, so they only ever change together
  (`StatusOverlay` in `ios/Henge/Theme.swift`).
- "JIT is on." was set in the same update that cleared `busy`, so the JIT screen began to
  leave at once: the old line blurs out first and the new one arrives after it, and by
  then the screen had already faded out — the words were never seen. The success paths
  (TrollStore's attach, StikDebug's attach, the built-in helper's attach) now leave `busy`
  true while the line swaps in, hold it a beat past the swap, and only then let the screen
  leave, so "JIT is on." is read before it fades (`JITCoordinator.jitIsOn` in
  `ios/Henge/JIT/JITSetup.swift`).

### The bounce gives straight in 0.3 s and the scale up takes the zoom's sharp ease over 0.7 s
- The bounce moved on an ease-in-out and the zoom ran a whole second after it: a start's give
  held the preview still through its ease-in and the zoom's slow first 0.4 s, then flew, then
  eased to a stop — far longer than the 1.5 s the bounce and the zoom should take — and the
  close ran the whole second of the zoom home before the bounce. Now the give is a straight
  0.3 s with no ease (the preview gives inward from the first frame), and the ease belongs to
  the scale up alone: the bounce's rise back to full and the zoom both run 0.7 s on the sharp
  ease (`timingCurve(0.7, 0, 0.3, 1)`: slow for its first 0.28 s, quick through the middle,
  slow to its end). A start is the give (0.3 s) and then the zoom with the rise (0.7 s) — one
  second in all — the page's fade 0.08 s behind the flight and the session 0.08 s after it;
  a close's bounce is the same give (0.3 s) and rise (0.7 s) after the zoom has shrunk home
  (`DeskMotion.give`/`recover`/`zoom` in `ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).

### The walk cache checks each hit against the tables when asked (HV_WC_CHECK), and the panic dump counts the stale ones
- The last run with the cache on (`HV_WC=1`, `HV_WALK_LOG=1`, 7168 MB, 0.3.5 (101) e3345ab, macOS 27,
  iPad16,3) panicked in the guest with the same data abort as before (`pc 0xfffffe001281bb48`, `far
  0xfffffe2305d94001`, translation fault at level 3 on a read, pid 69 `opendirectoryd`, 2 bytes past
  the `kalloc.type.var2.128` element `[0xfffffe2305d93f80, 0xfffffe2305d94000)`): the element ends
  exactly at the next page's base `0xfffffe2305d94000`, which was unmapped then. The cache was
  answering (`gate 1`, 14K hits/s against 35K misses/s, 29% hit, at the 43 s stats line; 0 at 29 s:
  the gate opens at the guest's first frame, the login screen), but the panicking CPU's 8-hit ring
  held no answer for the faulting page or the element's page, and the faulting walk was a miss
  (faults are not cached), so the log did not name a stale walk. No host `signal 11` and 0 evictions
  in that run (the code cache held 542 MB of 1843 MB), so the return-table clear was not exercised.
- `HV_WC_CHECK` (`hv_wc_check_set`, `core/mmu.c`, a switch in Engine settings' Memory and TLB
  section, `ios/Henge/EngineTuning.swift`) walks every hit for real as well and compares the two
  answers (fault, pa, block size, attribute, r/w/x and level): a hit whose cached answer the tables
  no longer give is logged with the CPU, the guest's pc and va, the pa/size/rwx/attr the cache
  answered, the fsc/pa/size/rwx/attr the walk finds now, TTBR0 and TTBR1, and the running count
  (the first 16, then every 4096th); the walk is bracketed with `walk_begin`/`walk_end` so a remote
  TLBI that meets it leaves the page's drop to this CPU rather than racing it. `HvStats.wc_check_bad`
  counts them, the stats line prints them (`bad/s checked`) and `hv_wc_dump` prints each CPU's count.
  Off unless asked: every hit walks the tables again, so the cache is as slow as it is without it.
- `tests/test_mmu.c` checks it: a right hit counts nothing, a leaf remapped behind a cached walk
  (no TLBI) counts one and is still answered from the cache, and with the check off nothing is
  counted (the log line prints the stale hit's va, the cached pa and the walk's pa). Verified on the
  build Mac: `make build/test_mmu build/test_jit build/test_exc build/test_mem
  build/test_trans_cache` builds, `./build/test_mmu` 279 checks and 0 failures, `./build/test_jit`
  0 failures, `./build/test_exc` 100 checks and 0 failures, `./build/test_mem` and
  `./build/test_trans_cache` 0 failures. The app builds too: after `xcodegen generate` (the committed
  `ios/Henge.xcodeproj/project.pbxproj` is behind and has no `SoftwareIdentity.swift`, so plain
  `xcodebuild` fails there), `xcodebuild -project ios/Henge.xcodeproj -scheme Henge -configuration
  Debug -sdk iphonesimulator -destination 'generic/platform=iOS Simulator' build` reports BUILD
  SUCCEEDED, the engine build script included, so the new switch compiles into the app. Not yet
  booted in a guest: the next `HV_WC=1 HV_WC_CHECK=1` log's `walk cache check:` lines are what
  name the stale walk and its space, or none before the panic says the cache answered right and the
  abort is the guest's own out-of-bounds read landing on the zone's unmapped top page.

### The Details page arrives over the session blurred and dimmed, the way the JIT attach screen does
- The Details page sat on its own opaque grey, a sheet's surface over the session. Now the session
  behind it takes the JIT attach screen's look: its picture blurs by 40 points while the page is
  up — the same blur the root puts on its page under `JITStatusOverlay`, on the screen's own
  ease-out — and the page's background is that screen's wash, plain black at 45% in dark mode
  (80% light) past the safe area, so the Mac shows blurred through the page and its bar. The
  Details page's own grey (`Desk.detailsPage`) is gone (`ios/Henge/SessionView.swift`,
  `ios/Henge/Theme.swift`).

### The app's page lightens only while the zoom flies, so the outside contrasts more with the bezel
- The earlier change darkened the preview's fade toward the app's page (16) in dark mode — the
  lighter grey that was meant is the app's background, not the preview. The preview fades to plain
  black again (like a device turned off), and the app's page is a lighter grey (24) in dark mode
  for the zoom's run only — a start's flight or a close's, back to its own 16 after — so the
  outside reads more against the black bezel round a Mac's picture. The root sets `deskZooming` to
  its `zoomOut`, the root's background, the pages' base and edges and every tab page's own
  background (`deskPage()`) lighten with it (`ios/Henge/Theme.swift`,
  `ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/InstallView.swift`,
  `ios/Henge/SettingsView.swift`, `ios/Henge/MacSettingsView.swift`,
  `ios/Henge/EngineSettingsView.swift`).

### The preview's flight is a sharp ease-in-out: the bounce half a second, the zoom a whole one, and the fade leaves black
- The bounce and zoom were plain ease-outs, so the flight read slow rather than eased; and the fade's
  black lightened to the app's page (16) in dark mode, leaving grey rather than a screen turned off.
  The bounce is now half a second in ease-in-out — 0.25 s give, 0.25 s back to full, inside the hero's
  frame — and the zoom a whole second on a sharp ease-in-out (`timingCurve(0.7, 0, 0.3, 1)`: slow for
  the first 0.4 s, quick through the middle, slow for the last 0.4 s), with the page's fade 0.08 s
  later. The wash is plain black, faded in with the zoom's own curve from 0.02 s and opaque as the
  flight ends, so the preview fades out to a black screen like a device turned off
  (`DeskMotion.give`/`recover`/`zoom` in `ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).

### An eviction clears the return tables again before it hands the segment back, and the guest panic follows the walk cache
- The run with the walk cache off (`HV_WC=0`, every other knob as before; 0.3.5 (101) 08f33d0, macOS 27,
  iPad16,3, pid 5253) did not panic the guest: the login screen was up at 153 s, the desktop and apps ran,
  and the shutdown was asked at 380 s. Every run with the cache on (5d47d40 and the ones before it)
  panicked at the login screen with the same deterministic data abort (`pc 0xfffffe001281bb48`, `far
  0xfffffe2305d94001`, `opendirectoryd` through `IOCryptoAcceleratorFamily` and `AppleS8000AES`: a read
  at +0x81 of a 128-byte `kalloc.type.var2.128` element). So the abort is an answer the walk cache gave
  for the page the AES driver was reading, not the walk itself or the TLB fill: nothing in `core/mmu.c`
  is changed here, and the next run with the cache on and the panic dump's hits is what names the walk
  it answered wrong.
- What that run did instead was die twice in its own translated code, with `signal 11 in translated
  code`, both after the code cache had filled (`used 73300000` of `size 73300000`) and been taken back
  7 times (`evictions 7`, `moved 2`, `full flushes 0`, the evictions begun at 141-179 s). The first
  crash is decoded: `str x6, [x7, #0x390]` (`rx+0x494eed9c`), the tag store of a `put_call` in a block
  of the segment being taken back (`rx+0x494eed28`), with `x15` 0 — the state a `put_return` that hit
  the stale entry leaves before its `ret x6`. The return entry was pushed by a call the guest ran in the
  segment while the eviction was in flight: the guest keeps running between the eviction's visits (the
  ring keeps the writer out, and the segment's code is still there), and the first visit's
  `hv_ret_clear` was already past. The entry holds the host code after the call, in the segment the
  writer filled again next: a later return that still found its tag jumped there, into another block's
  middle. `evict_drain` now clears every CPU's return tables again at its end, with every CPU parked and
  before `hv_jit_evict_done` hands the segment over (`core/dispatch.c`).
- The second crash (`ldr x0, [x6, x15]` at `rx+0x498f5dc4`, after `ldr x9, [x19, #0x48]` and
  `add x6, x9, #0x1d8`) is not the return tables: its inline TLB check passed (the entry's tag matched
  the page of `x6`), and the host address `x6 + x15` from that entry's addend was not mapped. A fill's
  addend is inside a RAM region, so that entry's tag and addend disagreed; what wrote the pair is not
  known yet. The signal handler's `tlb entry at +...` line reads from `x7 + 0x500` rather than the
  entry `x7` names, so the next log's crash handler words around it are what say which entry was read,
  and what its tag and addend were (`host/vm.c`).
- `tests/test_jit.c`: `test_evict_return` (a machine with one CPU; the first visit clears the tables and
  the eviction goes on past it; an entry is pushed into each half of the return table as a call in the
  evicted segment leaves one, the kernel half under a salt a mapping change moved on; the eviction runs
  to its end, and both entries and both salts are the cleared ones; the test fails with the new loop
  taken out). Verified on the build Mac: `make build/test_jit build/test_mmu build/test_exc build/test_mem
  build/test_trans_cache` builds, and `./build/test_jit` (0 failures; the return-table test's eviction in
  92 visits), `./build/test_mmu` (271 checks, 0 failures), `./build/test_exc` (100 checks, 0 failures),
  `./build/test_mem` (0 failures) and `./build/test_trans_cache` (0 failures) all pass. Not yet booted in
  a guest: the next `henge.log`'s `signal 11 in translated code` lines and eviction counts are what say
  whether the first crash is gone.

### In dark mode the zoom's backdrop lightens toward the end, so the black bezel reads against it
- The backdrop under the start's and close's zoom was pure black, the same as the scaling bezel it
  framed, so the bezel vanished into it as the flight ended. In dark mode it now blends from black
  toward the app's own page (16) as `zoomOut` reaches its end (`Desk.blendGlow`, mixed as light),
  giving the black bezel a surface to read against; light mode keeps the black, already set off by the
  pale page around it (`ios/Henge/HengeApp.swift`).

### The page title shrinks and pins under the tabs, the top edge grows behind it, and every curve answers Reduce Motion
- A tab page's title scrolled away with its content, and the top scroll edge was a flat 96-point fade: the
  title vanished as the page moved and nothing kept it readable at the top. Each tab page now reports its
  title and scroll offset (`DeskPageTitleKey`, its own title is only a layout placeholder), and the root
  draws it: from its rest place at `Desk.pageTop` the title travels up 32 points and scales to 55% as the
  page scrolls — pinned 8 points below the tabs on iPad or 8 below the safe area on iPhone — while the
  top edge's height grows from 96 to 160 points so the pinned title stays readable over scrolling
  content (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/InstallView.swift`,
  `ios/Henge/SettingsView.swift`, `ios/Henge/HengeApp.swift`).
- On iPhone there was no top edge at all; a secondary gradient now fades in at the top as the title
  collapses, growing behind it as on iPad. The tab bar stays at the bottom with its original 96-point
  `bottomEdge` behind it, unchanged (`ios/Henge/HengeApp.swift`).
- Every animation now answers Reduce Motion and shares `DeskMotion`: the start/close zoom and scroll edges
  use `DeskMotion.zoom` (one sharp ease-in-out, no bounce, now a whole second — the start waits 1080 ms
  including the page's 80 ms fade, and the close waits 1000 ms before its bounce), the inward give and
  recovery use `give`/`recover` (a quarter-second ease-in-out each, the bounce's half second in all),
  the page leave and veil use `dismiss`/`give`, the JIT veil uses `enter`/`leave`, the commit copy and the
  JIT badge/FactTile/stopped card use the shared tokens, and the press springs now go through
  `DeskMotion.press` rather than a separate snappy spring (`Theme.swift`, `HengeApp.swift`, `HomeView.swift`,
  `JITSetupView.swift`, `StoppedMacView.swift`).
- The pinned title is centred now, as it settles: the root measures the large title's width
  (`DeskTitleSizeKey`) and moves it from the page column's leading edge to the screen's centre as it
  collapses. The top edge's gradient starts fading at a quarter of its height instead of halfway, so it
  dissolves smoothly. When the page overscrolls down past its top, the title now follows the page back
  down and scales up — up to 1.25×, quite a bit more than its rest size — instead of standing frozen
  at the top (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).
- The pinned title is two points smaller and sits two points further from the top: its pinned scale is
  49% (was 55%) and it travels 30 points (was 32), settling 10 points below the tabs on iPad or 10
  below the safe area on iPhone (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).
- A status line that changes (`StatusOverlay` — "Enabling JIT…" to "Waiting for the helper…") no longer
  crossfades both at once: its opacity is driven to 0 first, the words swap once it is fully gone, and
  only then does the new line fade in. A tab switch's title does the same: the old title fades out
  completely before the new page's title appears (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).
- The Home page's version and JIT badge no longer stayed independent of "Henge" as the title pinned:
  the root publishes the title's collapse and scale (`\.deskTitleCollapsed`, `\.deskTitleScale`), and
  both blur out with the title (10-point blur, fading to nothing) and stop answering taps once mostly
  gone. When the page overscrolls and the title scales up, the version and JIT badge now scale up with
  it (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`).
- The top edge's gradient now starts fading at 0% — 96% of the page at the very top, fading from the
  first pixel to nothing, with no flat hold at a quarter of its height (`ios/Henge/HengeApp.swift`).
- The title's pin is no longer scroll-based: it holds its large rest state until the page has scrolled
  half its collapse travel (`Desk.titlePinFraction`, 15 points), then eases — `DeskMotion.glide` — to
  its pinned state, and eases back when the scroll returns below the threshold. The top edge's height,
  the centring, the pinned size and the version/JIT badge's blur all ease with that state change; only
  the overscroll still carries the title down with the page and grows it (`ios/Henge/Theme.swift`,
  `ios/Henge/HengeApp.swift`).
- Pulled down past its top, the header scales upward as one piece now: the title (drawn by the root)
  scaled from its top edge while the version and JIT badge each had a scale of their own from their
  leading edge, so the title grew down over the version beside it. Now the whole header on Home —
  title, version and JIT badge — scales around its bottom-left (`DeskTitleBlockKey` reports its
  height), and the root lifts the title it draws to that same bottom anchor, so they grow together
  upward (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`).
- Switching back to a tab page that had been scrolled down bounced its title from pinned to idle: the
  page arrived at its top (the settle's frame change), but the title still held the pin from before,
  so it eased back to rest while coming into view. The pin is now dropped as the new page arrives,
  while the title is still at opacity 0, so it appears already at rest (`ios/Henge/HengeApp.swift`).

### Settings › Appearance can put Liquid Glass behind the session pill and the tab bar
- The thin material was the only surface behind the session's floating pill and the tab bar, Liquid
  Glass kept out on purpose. Settings › Appearance has a switch now, off by default, that puts the
  system's Liquid Glass (`glassEffect`, iOS 26) behind both in its place — the session's floating
  pill (`deskGlass(in:liquid:)` now takes the setting) and the tab pill's capsule (the light-mode
  grey shade goes with the material). Left off, both keep the thin material as before, and a system
  earlier than iOS 26 keeps it whichever way the switch stands (`ios/Henge/SettingsView.swift`,
  `ios/Henge/SessionView.swift`, `ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).
- With Liquid Glass on, the chosen tab pill no longer draws its custom accent fill behind it: the
  selected pill takes the system's own glass (`glassEffect`) and leaves its colour to iOS, as the bar
  around it does (`ios/Henge/HengeApp.swift`).

### On iPhone the tab bar follows the system's own: taller, icon over words, equal thirds across the bar
- The tab pills on an iPhone were the iPad's floating pills — a short row with the symbol beside the
  words, sized to the label. On iPhone each pill now follows the system's tab bar: the icon over the
  words (21-point symbol, 10-point semibold label), a taller 40-point group, and equal thirds across
  the bar. Every pill and its accent copy keep the same layout, so the slab and the accent stay
  concentric with the bar's capsule and the words still lift with the symbol on hover. The iPad's
  floating pills are unchanged, down to the same metrics (`ios/Henge/HengeApp.swift`).

### The AES pages keep their last events, and the guest's panic prints them
- The deterministic `opendirectoryd` data abort through `IOCryptoAcceleratorFamily`/`AppleS8000AES`
  (`pc 0xfffffe001281bb48`, `far 0xfffffe2305d94001`, a read 2 bytes past a 128-byte
  `kalloc.type.var2.128` allocation) has stayed unexplained because nothing in a plain log says
  what the AES pages were doing when it happened: the command lines needed `HENGEVM_AES_LOG`, and
  the register accesses were logged only at log level 2. The AES1 model is QEMU's exactly (same
  registers, reset values `status 3f80` and `q_status 2`, built-in keys 1-3, inline `src`/`dst`
  DATA commands), and the full-trace run showed every command succeeding, so the next question is
  what the driver was doing when it went off its own buffer, not whether a command failed.
- `devices/aes.c` now keeps a 64-event ring of what both pages did: a command with every word as
  it arrives, each register read and write with its value (a polling loop is one event with a
  count), the interrupt line's changes and the host time of each. `hv_aes_dump_panic` prints the
  engine's state and that ring once per machine when the guest panics (`devices/vmapple.c`: the
  pvpanic write and XNU's debugger trap), with how long before the panic the last event was and
  the first: an engine idle for seconds is ruled out, and one mid-command names the command the
  driver was finishing. The ring sits after the snapshot's AES section, so saved Macs keep loading
  (`devices/aes.h`).
- The first log with the dump says the engine was idle when the guest went off its own buffer:
  the last event was 16937.3 ms before the dump (16.9 s), so no command was in flight; the crash
  thread was in `opendirectoryd` through `IOCryptoAcceleratorFamily` into `AppleS8000AES`, and
  the engine's state at the panic was `status 3f80 q_status 2 irq_status 0 irq_enable 0
  watermark 0 flag_info 96, encrypt 0 cbc 1, fifo 0`, with no command failed (no `unknown
  command`, `cipher failed` or `DMA outside RAM` in the ring). The last work was two 32-byte
  in-place CBC jobs, each a `KEY` (built-in key 1), `IV`, `DATA`, `STORE_IV` and `FLAG`:
  `KEY 11910000` (CBC, encrypt) / `IV 20000000 000186a0 0 0 0` / `DATA 50000020 0 9a5e6a70
  9a5e6a70` / `FLAG 80000100` / `STORE_IV 60000000 7cd9c950` / `FLAG 88000095`, then
  `KEY 11810000` (CBC, decrypt) / `IV 20000000 0 0 0 0` / `DATA 50000020 0 9a5e6a50 9a5e6a50` /
  `STORE_IV 60000000 7cd9c960` / `FLAG 88000096`. The AES1 driver writes `+8` (2 then 1) and
  `+20` (0x40) and reads `+24` (Q_STATUS = 2) before every FIFO word; all are accepted and
  ignored here, as QEMU does.
- A CBC job left the context's IV as the IV it started with: `cmd_data` never updated the
  chaining value, so the `STORE_IV` after every CBC job wrote back the IV the guest itself had
  put in, not the last ciphertext block the engine's chaining register holds on the real
  hardware. A driver that reads the IV after one chunk into its context and writes it back
  before the next (`STORE_IV`, then an `IV` command with what it read) then chained the next
  chunk of a message on the wrong IV, and the plaintext it got was not the one that was
  encrypted. `cmd_data` (`devices/aes.c`) now leaves the last ciphertext block in
  `a->iv[iv_ctx]` after a successful CBC job of at least one block: the job's own last block
  (`tmp`) for an encrypt, the input's last block (`in`) for a decrypt, taken before the output
  copy because an in-place job (the driver's: `src == dst`) has overwritten the input by then.
- `tests/test_devices.c` checks the NIST SP 800-38A F.2.1 AES-128-CBC two-block vector: the
  encrypt's output, the `STORE_IV` after it (the last ciphertext block), then the in-place
  decrypt of the same blocks and its `STORE_IV` (the input's last block); it also checks the
  ring holds a DATA command's four words, the AES2 write and the interrupt line raised, and
  that the dump runs once (`test_devices` 550 checks, 0 failures on the build Mac; `aes.c` and
  `vmapple.c` compile for iOS arm64; `test_vtdec` all pass). Not booted in a guest: whether the
  `opendirectoryd` panic is gone, and what the next `henge.log`'s `hengevm: aes: at the panic`
  block shows the driver's last jobs to be, is what says whether the chaining value was what the
  thread walked on.

### A plan's guest addresses stay plain, a torn spill record is refused, and a plan replayed to another page keeps the page
- The cache took any pool value whose number fell inside a RAM region's host range for a host pointer: nothing
  marked one, so a guest address there (a call's return address, a branch's target, an ADR's value) was kept
  as an offset into the region, and the next boot's replay moved it by the difference between the two runs'
  mappings. The programs' own text in `tests/test_jit.c` is guest RAM at PA = host address, so every one of
  their PCs was inside the region's range. `put_lit_ptr` (`core/translate.c`) now marks the two values that
  are host pointers (a RAM region's base and its per-page code map) where the emitter puts them, and
  `record_plan` keeps only those as offsets; one outside every region is not cached rather than cached
  wrong. `HV_TRANS_CACHE_VERSION` is 9 (`henge-trans-9`), so a version 8 file is made again
  (`core/trans_cache.h`, `docs/trans-cache.md`).
- A spill record could pass every check with its blob's pages belonging to an older record: the file is a
  mapping the kernel writes back a page at a time, in no order, so a process that died in the middle of a
  record (a panic, jetsam) could leave the stamp, key and hash in the header's page and another plan's
  words behind them — and the lookup parsed and placed them. A record now carries its own sum over its
  header and its blob, written after the blob and checked before the plan is parsed; `SPILL_REC` is 48
  and `HV_TRANS_SPILL_VERSION` 3 (`core/trans_cache.c`, `core/trans_cache.h`). `tests/test_trans_cache.c`
  flips a blob byte of the last record: the lookup misses, and finds it again with the byte put back.
- A replayed exit to another page whose target has no mapping yet when the block is placed kept a 0
  addend, which is what a target in the block's own page has: the early chain could then find a block for
  the target's VA in the block's page and jump to it. It is 1 (no addend is: every one is 16 KB aligned)
  and neither the early chain nor `chain()` takes it, so the exit goes through its check and the
  dispatcher (`core/translate.c`).
- A knob set while a Mac runs (`hv_knob_set`, the autopilot's `knob`) kept the fingerprint the cache
  started with: the file then held plans of two settings under one fingerprint, and the next boot
  replayed the other setting's plans. It takes the fingerprint again and empties the cache's arena
  (`core/machine.c`).
- Verified on the build Mac: `build/test_trans_cache` (0 failures), `build/test_jit` (0 failures, also
  under `HV_K2`, `HV_SUPERBLOCKS`, `HV_HOIST_CHECK=0`, `HV_REVIVE` and `HV_GROUPS`; its new `test_plain_pool`
  checks the return address inside a RAM region's host range kept as plain and as itself), `build/test_mem`
  (0 failures), `build/test_mmu` (271 checks), `build/test_exc` (100 checks), `build/test_jit_region`,
  `build/test_classify` (43 cases), `build/test_operands` (36 cases) and `build/test_legacy_vmm` (180
  checks). Not run on a device: this was found by reading the replay path, not by reproducing the iBoot
  panic — the next `henge.log`'s panic text is what says whether that panic is this.

### The lent surface is found through the PVG mapper, and its `444f` tiles are written
- The last log showed why the wallpaper stayed green: a `dtil` (and a `Dbuf` answer) does not
  carry the surface's memory in the element's writable segments — those hold only the 4-byte
  status slot — but names it in the 48-byte `subs` atom before the `vtpv` header: five
  big-endian u64 IOSurface IDs, the first nonzero one the picture's (12, 13, … 58 for the
  wallpaper's tiles, and 294 in an earlier frame). That ID is the PVG mapper's mapping id: the
  guest's Metal driver maps its IOSurfaces under their IOSurface IDs. `devices/vtdec.c` now
  resolves it through the mapper's descriptor (`devices/pvg_lite.c` and `devices/pvg_surface.c`:
  the page list at +0, the fourcc at +4, allocation +0x18, width and height +0x20/+0x28,
  rows +0x30, planes +0x3e, first byte +0x60, each plane at +0x80), writing the picture into
  the guest's 16 KB pages before the status goes back (`devices/vtdec_wire.c`,
  `devices/vtdec.h`, `devices/vtdec_wire.h`). On the Mac, where Apple's framework owns the
  iosurface mapper, `devices/pvg_mac.m` mirrors its MMIO table into `devices/pvg_lite.c`.
- The guest's tile surfaces are `444f` (8-bit two-plane 4:4:4 full range, 512x512, 768 KB, two
  planes), not the `x420` the decoder returns: the device converts the hardware decoder's `x420`
  (10-bit 4:2:0 video range, the 10 bits in the high end of each 16-bit word) into `444f`, its
  chroma duplicated from 4:2:0, and copies an `x420` surface row for row; `420v`, `420f`,
  `422v`, `422f`, `444v`, `x422`, `x444`, `xf20`, `xf22` and `xf44` are converted too. Its tile
  region (`,tco`, `,tcd`, `,obp`) lands at its place, and a format it does not write, a surface
  the mapper has no descriptor for, or a page not in guest RAM leaves the picture on the host,
  which the log names. The CPU fallback for a host without `x420` output now also stores its
  10-bit samples in the high end, as CoreVideo does; the log's lit count reads that 10-bit value.
- `tests/test_vtdec.c` checks the leading `subs` atom (the first nonzero word), the synthetic
  512x512 `444f` mapper descriptor (768 KB, 48 pages), and the picture written into synthetic
  `444f` (whole and a tile's region) and `x420` surfaces; `tests/test_devices.c` sets up a
  mapper table and descriptor in guest RAM and checks the converted picture lands in the
  surface's page (`test_vtdec` all pass on the build Mac, its hardware round trip skipped, and
  `test_devices` 542 checks, 0 failures; the iOS arm64 objects compile). Not yet booted in a
  guest: the next desktop boot with the still wallpaper selected is what says whether the tiles
  show and the wallpaper is no longer green. The `opendirectoryd`/`AppleS8000AES` panic is the
  same deterministic one as before, not changed here.

### The decoded picture is written into the guest's surface, so the wallpaper shows its colours
- The hardware decoder's picture stayed on the host: every `Dbuf` answer and `dtil` lent the
  guest's surface in its element's writable segments past the 4-byte status slot, and the device
  never wrote there — so the guest's `x420` surface (the wallpaper's HEIC grid's tiles, and a
  frame's buffer) held zeros, which the display read as plain green. The decoder engine now asks
  the host's hardware decoder for `x420` output (10-bit two-plane 4:2:0; 8-bit BGRA is its
  fallback, converted by the CPU), and the device writes the picture's planes into the lent
  surface before the status returns: rows of 512 bytes (a frame's on 4 KB where its height is not
  a multiple of 8), the luma plane at the surface's second 4 KB page, the chroma plane right after
  the luma's rows, as the guest's VideoToolbox lays a buffer out from `Dpba`/`TDrs` (reims-vgpu's
  measured layout). A tile writes its region (`,tco`, `,tcd`, `,obp`) at its place in the
  surface. A surface lent too small leaves the picture on the host, and the log says which
  (`devices/vtdec_decode.c`, `devices/vtdec_decode.h`, `devices/vtdec_wire.c`,
  `devices/vtdec_wire.h`, `devices/vtdec.c`, `devices/vtdec.h`).
- `tests/test_vtdec.c` checks the `x420` picture's halves and the surface layout (`check_layout`),
  and `tests/test_devices.c` writes a synthetic picture and a tile's region into a lent surface's
  segments and checks the bytes. Not yet booted in a guest: the next boot to the desktop with the
  still wallpaper selected is what says whether the tiles show and the wallpaper is no longer
  green.

### Tile sessions are answered (`HV_VTDEC_TILES`), so the still wallpaper's HEIC has a hardware path
- The still wallpaper never went through the frame path: macOS 27's CMPhoto decodes a HEIC grid as
  a tile session (`dsts`, `dtil`, `TDem`), and the device answered `dsts` with
  `kVTUnimplementedErr` — so the guest decoded the image in software on the CPU and macOS fell back
  to the golden-gate default wallpaper while it ground (the same fallback bug as on real Macs,
  stretched out by the slow software decode). `dsts` is taken now where the host's hardware decoder
  decodes the stream's codec: it answers Apple's hardware decoder's measured tile requirements
  (`TDrs`: `,cba` the output buffer attributes — the `x420` format, 512-byte rows, 4 KB planes,
  IOSurface backing — and `,trd` the tile limits — 8-pixel and 64-byte alignment, pictures 16x16 to
  16384x16384, all measured in reims-vgpu), and each `dtil`'s sample buffer is decoded with the
  host's hardware decoder and emitted (`TDem` with the tile's UUID, or the failure's status and no
  buffer). `dtfi` answers noErr. The picture stays on the host for now, as a frame's does; the log
  says the same of a tile (pixels sampled lit, failures named), and `dinv` drops the tile session
  (`devices/vtdec_wire.c`, `devices/vtdec_wire.h`, `devices/vtdec.h`, `devices/vtdec.c`,
  `docs/architecture.md`).
- `HV_VTDEC_TILES` (Engine settings › Video, on) is the knob: `HV_VTDEC_TILES=0` refuses `dsts`
  again, for the run that says whether the fallback is gone (`ios/Henge/EngineTuning.swift`).
- `tests/test_vtdec.c` checks the `TDrs` message (its `,cba` and `,trd` property lists and its
  header), a `dtil` answered noErr with its `TDem` emitted (tile, status, no buffer where the
  decode failed), and the knob off refusing `dsts`. Verified on the build Mac: `test_vtdec` all
  pass (the encoder round trip skipped there, as its VideoToolbox encoder cannot open),
  `test_devices` 522 checks 0 failures. Not run on the device: the next boot to the desktop with
  the still wallpaper selected is what says whether the golden-gate fallback is gone and the tiles
  decode.

### The Touch Bar's black runs to the keyboard's edges
- The strip floated 4 points over the keyboard with an 8-point inset at each side and
  rounded corners, a picture pinned over the keys. Its black runs edge to edge now and
  meets the keyboard flush — no gap, no insets, square where they touch — so the strip and
  the keyboard read as one block; the Mac's own picture is aspect-fit in the middle of it,
  whatever its frame leaves is black as well, and the waiting strip closes downward over
  its own black (`ios/Henge/TouchBar.swift`).

### The desktop comes up, the SIGBUS does not come back, and the guest's own panic is the one left
- The run of 9c3e06699190 (macOS 27.3, iPad16,3, `HV_EVICT_OWN=1`, `HV_REVIVE=1`, `HV_GROUPS=1`)
  did not crash Henge: across 4 evictions (`0 full flushes`, 3058 ms of eviction, 1031 visits,
  longest 23.2 ms, 2 moved, 1.6M own slots) the drain's sweep found no slot still chained into
  the segment, so the SIGBUS of 5f0fbb15af27 was not hit again — the crash handler's new
  `chain slot %u holds x15` line stays armed for the next one. The guest got further than
  before: the login screen, biometric unlock, the password typed in, the desktop with Finder,
  the Dock, ControlCenter, Siri AI and System Settings, `pvg-metal: 0 failed` draws, the 4K
  surface (10: 3840x2160, fourcc 444f) on its own pages (format 13 plane 0 rows of 4096,
  format 23 plane 1 at 10485760 rows of 8192). The account hook's answer is confirmed in the
  field: routed names read 0 (`apsd`, `System Settings`, `AppleIDSettings`) and everything
  else 1 (dozens, `Finder` and `ControlCenter` among them).
- The video decoder is reached further and still not fed: the guest opens sessions and sends
  the format description and surfaces (`decs`, `+dec`, `dset`, `dsts`, `dinv`: 10 requests
  answered, 6 replies, `dsts` carrying the `hvc1` record with the 512x512 and 3840x2160
  surfaces), but sends no `dfrm`: `vtdec: end` reads 0 frames decoded and 0 failed, so the
  TemporalId clamp is still untested.
- What stopped the run is the guest's own panic, the one 5d47d40 had: `Kernel data abort. at pc
  0xfffffe001281bb48, lr 0xfffffe001281bb28`, `far 0xfffffe2305d94001`, panicked task pid 69
  `opendirectoryd`, the backtrace through `IOCryptoAcceleratorFamily` and `AppleS8000AES`, and
  the GZAlloc report naming a `kalloc.type.var2.128` element `[0xfffffe2305d93f80,
  0xfffffe2305d94000)`: the read is at the element's +0x81, two bytes past it. It is the same
  pc and the same `far` in both runs, so it is deterministic and not a translation race. The
  guest then asks for a restart (`guest requested restart on cpu 0`), Henge stops the machine
  and the next boot comes up with the saved cache (310,576 plans).
- The display corner write follows the Mac's display identity switch now: `identity_prop`'s
  `display-corner-radius` branch is gated on `display_on` (as `/product`'s keys already were),
  so one run with Display identity off leaves the whole tree the firmware's and says whether
  any of 9991908's display identity is what the guest trips over (`host/dt_fixup.c`). The
  other part of that commit's tree changes does not touch a property's length: for Mac17,13
  `/chosen/display-corner-radius` is now written (30 pt from the device) and `/product`'s
  value goes 55 -> 30, `artwork-device-subtype` stays 1964 (`hv_platform_model_artwork` only
  differs for the 13.6-inch Airs); nothing rewrote the AES node. `test_dt_fixup` passes
  (built clean on the build Mac), not booted in a guest.

### The AES second page keeps what the guest writes, and says what is read from it
- `devices/aes.c` answered 0 from every offset of the second AES page and only logged its writes, as
  upstream QEMU's does. The macOS 27.3 runs write 2 then 4 to +0 there (`aes2: write +0 = 2`,
  `= 4`) during bring-up; those writes were dropped and any read back gave 0 whatever the hardware
  returns. The page is a 16-word register file now: a write is kept, a read returns the word last
  written (0 for a word never written), and the first read of each word is logged (`aes2: read +%llx
  = %llx`). Whether this page is what the deterministic `opendirectoryd` panic through
  `AppleS8000AES` comes from is not known — QEMU stubs the same page and the guest does not wait on
  it — so the next log's `aes2: read` lines say whether the guest reads it back, and whether the
  panic is still there with the words kept. The registers are in the snapshot's AES section now
  (`host/snapshot.c`).
- `tests/test_devices.c`: `test_aes` checks a written word reads back and an unwritten one reads 0;
  `test_devices` passes on the build Mac (522 checks, 0 failures). Not booted in a guest.

### An exit chained into a segment as it was taken back is unchained before the segment is handed out again
- The app died with SIGBUS inside its own code cache (`signal 10 in translated code`, build 0.3.5 (101)
  5f0fbb15af27, macOS 27, iPad16,3), at `ldr x15, [x7, #0x608]` — the write tag of an access's inline TLB
  check — with `full flushes 0, evictions 4`, `x28` its `HvCpu`, and `x7` a guest value: the code it ran came
  to that check without its own `add x7, x28, x7, lsl #5` first, so the CPU had entered the block's middle,
  and `x15` (the address it entered at, `pc - 8`) is what `hv_chain_thunk`'s `br x15` holds: a chained exit
  whose slot still named a block of a segment that was taken back and filled again, nothing leading there by
  a direct branch. A slot chained into the segment after the eviction's scan had read its incoming bitmap (the
  bit landed in a word `evict_bucket` had just cleared, or one the scan had passed) kept its tag naming the
  segment: `evict_unchain` had only the slots the bitmap named, so its site's `B` stayed pointing into code
  the writer was about to fill again, and the old block address then lay in the middle of another block.
  `evict_drain` now sweeps the slots once its drain is done (with every CPU stopped, before
  `hv_jit_evict_done` lets the writer in): a slot whose tag still names the segment is unchained as
  `evict_unchain` does it — tag, slot and page list cleared, its site's `B` and conditional branch back to
  its stub — and the log says how many it found (`core/dispatch.c`). Not the whole fix: that sweep catches
  the slots that were chained after the scan, not whatever let such a chain into the segment happen while
  the eviction ran; the next log's `slot %u was still chained into segment %u` lines say whether this was
  what the SIGBUS came from and how many.
- The signal handler now says which slot names what `x15` holds (its tag, its site and stub, its cross-page
  addend), so a log where the CPU entered a block's middle names the exit that led it there
  (`host/vm.c`).
- `tests/test_jit.c`: `test_evict_late_chain` (a slot chained into segment 0 with its tag set and no bit in
  the segment's bitmap is unchained by the drain's sweep: its site's `B` is back on the stub, its slot and
  tag cleared, and `evict_unchained` stays 0). Verified on the build Mac: `make build/test_jit
  build/vm.o build/dispatch.o` compiles clean and `./build/test_jit` passes (0 failures, the ring run
  0 full flushes); not yet booted in a guest.

### The account hook reads one process's name, and the guest gets its true VMM answer again
- The account-compatibility hook (`hv_legacy_vmm`) read 0x1000 bytes from the calling process's
  `proc_t` to find the name fields. That reached the next allocation in the proc zone, and the
  scan accepted any routed name pair in it: a caller whose `command_t` and full name did not
  agree at the cached offset found the next process's name (a routed one, such as `akd` or
  `securityd`), cached that offset, and got 0 — so processes that are not iCloud-related read
  `kern.hv_vmm_present` = 0 too, which is what broke macOS (they used to read 1). The live
  read is now one `proc_t` (0x600 bytes: the highest measured `command_t` offset, 0x5cc, plus
  its 17 + 33 bytes of name fields), so only the caller's own pair can match. The 27.3 layout
  (`command_t` at 0x5ab, full name at 0x5bc) is covered and tested. The `sysctl` tool is no
  longer routed by the policy either (it is the checker, not an Apple account service), so
  `sysctl kern.hv_vmm_present` shows the guest's true answer again (`host/legacy_vmm.c`,
  `host/legacy_vmm.h`, `host/legacy_vmm_policy.c`, `tests/test_legacy_vmm.c`).
- `tests/test_legacy_vmm.c` checks the 27.3 layout and that a routed name in the next
  allocation is not taken for the caller's; `test_legacy_vmm` passes (all checks), and
  `host/legacy_vmm.c` compiles for the host and as the iOS arm64 object. Not booted in a
  guest here: the next `henge.log`'s `account compatibility: ... reads VMM=` lines say whether
  a non-routed caller reads 1 and an account one 0.

### The code-cache ring keeps the segments the guest is running, and a replayed block chains again
- The ring took back the oldest segment outright (`hv_jit_evict_next`), so the scheduler's hot blocks,
  translated at boot, came round and out every lap while they still ran: a macOS 27 boot fills the
  1.5 GB region in about three minutes, and what was translated first was evicted first, hot or not.
  The ring now takes back the least recently used segment kept. `hv_jit_use` marks the segment of a
  block the guest entered (`HvJitRegion.seg_used` is the `evict_seq` it was last run at): the
  dispatcher samples its own entries one in 32 (`HvPerCpu.use_mark`), and `fast_resume` and
  `ijc_resolve` mark every block they enter without it. What runs in a segment while the writer is
  still filling it does not keep it (`seg_map` maps each ring slot to its physical segment,
  `fill_seg` is the one being filled), so a cold segment that was filled and nothing ran in since
  stays the coldest. When the oldest slot's segment is in use, the coldest kept segment trades
  slots with it (`seg_map`): the writer fills the cold one now and the hot one comes round again
  later. All used alike (or never used), the oldest is taken back as before, so FIFO is the
  fallback (`host/jit_region.c`, `host/jit_region.h`, `core/dispatch.c`, `core/mmu.c`). The stats
  line gains `%llu moved` beside `rushed` (`HvJitRegion.evict_moved`), the count of evictions that
  took a colder segment than the oldest.
- A block placed from the cache had no exit chained again: `henge.log` (2026-12-18, macOS 27) showed
  `entries 17.92M/s: chain fill 100%` and `ijc fills 17916K/s`, every entry of the scheduler's blocks
  a dispatcher round trip. A replayed plan's sites carry no cross-page addend (nothing in the file is
  a host address), and the slot they are handed was another exit's before: after a flush the slot
  arrays are not cleared (`hv_flush_blocks` restarts `nslots` at 0), and `evict_drain` kept
  `slot_xa`. `chain()`'s addend check (`host - page != xa`) almost never matched, so every exit of a
  replayed block went to its stub and the dispatcher for ever. `hv_translate_place` now gives each
  site its slot's addend again (0 when the target is in the block's own page, else `cross_addend`
  looked up now), `evict_drain` clears `slot_xa` when it frees a slot, and `hv_translate_replay`
  clears the slots it takes (`m->slots`, `slot_tseg`, `slot_xpa`), which a flush can leave stale
  (`core/translate.c`, `core/dispatch.c`). `cross_addend` takes `(m, flags, target)`, so the emitter
  and placement share it.
- Flat plans (`HV_K2`) were never recorded at all: `plan_counts_ok` required `pool_at <= ncold`, and
  a flat plan keeps its pool inside its hot words (`ncold` 0), so `hv_trans_cache_add_plan` refused
  every one and the cache stayed empty with the knob on. It now allows `pool_at <= flat ? nhot :
  ncold` (`core/trans_cache.c`).
- The hoisted loop exit's asked path (`put_hoisted_check`: `exit_req` was set) wrote two full exits
  to the dispatcher out of line, 11 words and 2 pool literals, per backward conditional branch. It
  now re-tests the condition with one branch and jumps to the two exits the block already has (the
  fall-through exit at `pc + 4` and the out-of-line taken one, whose slow code checks `exit_req`
  itself and leaves with the target it holds), 3 words: 8 words and 2 pool literals fewer per
  backward conditional branch. `put_branch_exit` records where its slow code starts (`Emit.exit_at`,
  `exit_at_cold`), `put_ool` carries the asked path's B to patch (`Ool.ask`), and `ask_jump` links
  it (`core/translate.c`). With superblocks on the block goes on past the branch and nothing leaves
  at `pc + 4`, so that case still writes the exit to the dispatcher there.
  `HV_TRANS_CACHE_VERSION` is 8 (`henge-trans-8`), so a version 7 file is made again with the
  smaller shape (`core/trans_cache.h`).
- `build/density` now prints the out-of-line words by kind (`exit stubs`, `sysreg`, `TLB-miss slow
  paths`, `groups`): on the build Mac `/bin/ls` is 11.38 -> 11.22 words per guest instruction and
  `/usr/lib/dyld` 11.76 -> 11.66 with the smaller asked path. That is 1.4% and 0.9% less emitted
  code, not a change that holds the scheduler's hot set by itself: the inline TLB check and the
  per-memory-access slow paths (with their `HvHelperInfo`) are most of what is left, after the exit
  stubs.
- `tests/test_jit.c`: `test_evict_uses` (the coldest segment is taken back, the ring slots swap, the
  writer is handed the cold segment's memory, the fill segment is not marked) and
  `test_replayed_chain` (the loop program's plans are recorded, the JIT region flushed, a stale
  addend left in the slots, the block replayed, and its exits chain again -- it fails with the
  placement's addend loop removed). Verified on the build Mac: `make build/test_jit build/test_mem
  build/test_mmu build/test_exc build/test_trans_cache build/test_classify build/test_operands
  build/test_jit_region build/test_devices build/test_shutdown build/test_proc_scan
  build/test_platform build/test_dt_fixup build/test_legacy_vmm build/density build/pvg_metal.o`
  and every one passed (`test_jit` 0 failures, also under `HV_K2`, `HV_SUPERBLOCKS`,
  `HV_HOIST_CHECK=0`, `HV_REVIVE`, `HV_JIT_SPLIT` and `HV_GROUPS`; `test_devices` 520 checks,
  `test_mmu` 271, `test_exc` 100). Not run on a device: the next `henge.log`'s `moved` count,
  `chained/s` and `chain fill %` are what say whether the swaps happen and whether a replayed
  block's exits chain.

### The tall menu bar follows every notched model, and the display's corners are the device's
- The taller menu bar and Dynamic Island worked on a Mac17,13 identity only: macOS finds the
  cut-out in the panel description its own DisplayID names, and `hv_platform_model_display_id`
  published an ID for Mac17,13 (`0xa06e`), Mac17,3 and Mac14,2 (`0xa052`) only -- every
  other model (the 14- and 16-inch Pros, the 15-inch Airs) had none, so its panel description
  was never matched. Every notched model now publishes its panel's ID, the 14-inch panels the
  higher of a pair: `0xa04e`/`0xa04d` for the 14- and 16-inch PROLED XDR panels
  (Mac14,5/14,9 and Mac14,6/14,10), `0xa052`/`0xa051` for the 13.6- and 15-inch Liquid
  Retina ones (Mac14,2/Mac17,3 and Mac14,15/Mac17,4), `0xa06e` for Mac17,13; the Neo, the
  13-inch Pro and the desktops keep none (`devices/platform.c`, `tests/test_platform.c`).
- `/product`'s `artwork-device-subtype` is the value the model's real tree names: the
  panel's native height, except the 13.6-inch Airs' `1665` (Mac14,2 and Mac17,3 -- a pixel
  past their panels' 1664), not the panel's `1664`
  (`hv_platform_model_artwork` in `devices/platform.c`, `host/dt_fixup.c`,
  `tests/test_dt_fixup.c`). The other display identity values were checked against the real
  trees in the macOS 27.2 restore image (DeviceTree.j413ap/j714sap/j714cap/j716sap/
  j716cap/j813ap/j815ap): `partially-occluded-display = 1`, `artwork-scale-factor = 2`,
  and `front-cam-offset-from-center` is the same 20-byte blob on every tree that carries
  it.
- The display's corner radius is now the device's own screen corner: the set up command
  writes the host's `Device.screenCornerRadius` (points) into every Mac tree's
  `/chosen/display-corner-radius` (a u32, 0 on Apple's own trees: square corners) and the
  iPhone-shaped `/product/display-corner-radius` (`{radius, 1}`), so the guest's display
  corners match the device the Mac is shown in
  (`hv_dt_fixup_set_display_corner` in `host/dt_fixup.c`/`host/dt_fixup.h`,
  `henge_vm_set_display_corner` in `ios/Henge/Native/henge-vm.c`/`.h`,
  `SessionView.swift`; `HvVmConfig.display_corner` in `host/vm.h`/`host/vm.c`). The
  corner radius is independent of the per-Mac display identity switch.
- `tests/test_dt_fixup.c` covers the per-model display identity values (the 14-inch
  Pro's 1964 and the 13.6-inch Air's 1665 among them), the corner rewrite and its
  one-shot reset; `tests/test_platform.c` covers each panel's DisplayID and artwork
  value. Verified on the build Mac: `make build/test_dt_fixup build/test_platform
  build/test_pvg_mapper` and all three pass, and the iOS Swift typechecks with the
  iphonesimulator SDK. Not booted in a guest: the next macOS boot is what shows the
  tall bar for a 14-inch Pro (or Air) identity and the rounded screen corners.

### The video decoder's frames the guest sends ahead wait in order, and a failed frame says its slice
- The guest's VideoToolbox answers each `dfrm` before the frame is done, so it may send the next
  frame while the one before still waits for its buffer (`Dbuf`): the device kept one sample
  buffer and one frame per session, and the newer `dfrm` overwrote the one in flight (so the
  frame whose buffer was lent was decoded in the newer frame's name: a P frame as the first
  picture of its session fails with `kVTVideoDecoderBadDataErr`, and every frame after it does
  too). Each session now keeps the frames behind the one whose buffer is out, in order, 8 of them,
  asks for the next buffer once the frame before it is answered, and fails a frame past them at
  once (`Demt` with `kVTVideoDecoderBadDataErr`, no buffer). `tests/test_vtdec.c` checks two
  frames sent ahead: one `Dbuf`, then the second frame's own request after the first frame's
  answer, in its own frame's name (`devices/vtdec.h`, `devices/vtdec_wire.c`).
- The 1 MB log of the video decoder device (`HV_VTDEC_LOG`) with the guest's 4K HEVC wallpaper
  (macOS 27 guest) showed the host's
  hardware decoder decode its first frame — the IDR, 307,489 bytes of access unit, 82,116 of
  82,123 sampled pixels lit — and fail every frame after it with -12909
  (`kVTVideoDecoderBadDataErr`, 1 NAL unit, the first type 3: a TSA picture), and the two
  smaller HEVC streams (400x258, 512x512) fail from their first frame. What the slice names was
  not in the log: a failed decode now says the first picture NAL's first bytes (8 of them, hex),
  so the next log says whether the picture names a PPS or a size the format description's
  parameter sets do not have (`devices/vtdec_decode.c`, `docs/architecture.md`).
- The re-pasted log's HEVC wallpaper stream names 5 temporal sub-layers in its SPS
  (`sps_max_sub_layers_minus1` 4, `temporal_id_nesting_flag` 0) and 5 in its `hvcC`, yet its
  TSA pictures carry TemporalId 5 (`06 06`, `nuh_temporal_id_plus1` 6; its other TSA pictures
  carry TemporalId 3, `06 04`) — a sub-layer the SPS does not name — and every frame the log
  shows failing is a TSA picture (1 NAL unit, the first type 3). The device now puts a HEVC NAL
  unit whose TemporalId is past the record SPS's sub-layers at the highest it names (TID 4), and
  a failed decode says the NAL header's TemporalId and the SPS's sub-layer count. Not yet seen
  on the iPad: the next log says whether the clamp is what the hardware decoder refused
  (`devices/vtdec_wire.c`, `devices/vtdec_decode.c`, `tests/test_vtdec.c`, `docs/architecture.md`).
  `test_vtdec` checks the clamp (all pass on the build Mac), `test_devices` passes (520
  checks), and the iOS arm64 objects of the three files compile.
- The run of 5d47d40 (macOS 27.3, iPad16,3) did not reach the video decoder: the guest panicked
  first (`opendirectoryd`, AppleS8000AES, `pc` 0xfffffe001281bb48, `far` 0xfffffe2305d94001) and
  its `vtdec: end` line has 0 requests answered and 0 frames decoded. The panic's new
  Probabilistic GZAlloc report names the access as a read 2 bytes past a 128-byte
  `kalloc.type.var2.128` element, so the clamp is still untested.
- `test_vtdec` (all pass on the build Mac, whose VideoToolbox encoder cannot open, so the
  hardware round trip is skipped there) and `test_devices` (520 checks) pass; the iOS arm64
  objects of the three files compile. Not run on the iPad: the next log's failed frames are what
  say whether frames sent ahead were the failure.

### The zoom runs on eases, the wash fades in as black, and the blur sits inside the picture
- The start and close are on eases: the zoom a whole second on a sharp ease-in-out (slow for its first
  0.4 s, quick through the middle, slow for its last 0.4 s), the page's fade 0.08 s later, the bounce
  half a second in all (0.25 + 0.25 s, ease-in-out), and the wash — plain black, like a device turned
  off — fades in 0.02 s into the zoom and is opaque as the flight ends. The session's swap transition
  is a plain fade (`MacSwapBlur` → `MacSwapFade`, no blur), and the zoom's picture blurs again in dark
  mode — clipped to the picture's own edge, so the bezel stays a sharp frame round a dissolving picture
  (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).

### The loupe sits right over the keyboard until the Touch Bar arrives, and its picture is one whole frame
- The typing loupe reserved the Touch Bar's strip height whenever the Touch Bar switch was on, so on a Mac that never draws the bar (or before it arrives) the loupe floated a strip too high above the keyboard. It now reserves that place only once the guest's Touch Bar is actually present — the Mac's helper has answered the ask (`hv_share_touchbar_ready` in `host/share.c`) or the first strip frame is back — and moves up with the strip's height when the bar comes in (`ios/Henge/SessionView.swift`, `ios/Henge/TouchBar.swift`, observes `TouchBarRelay.ready`; `host/share.h`, `ios/Henge/Native/henge-vm.c` bridge it).
- The loupe's crop could blend two frames: it drew from the guest's live scanout texture, which the guest triple-buffers and rewrites while its GPU draws the next frame (and a swap whose surface is still building leaves the previous surface on `screen_tex`). The presenter now copies the frame it just drew into `presented_tex` on its own command buffer (after the draw, before `presentAsync`), and `hv_pvg_metal_snapshot_region` crops from that copy — one whole presented frame — falling back to `screen_tex` until the first present (`devices/pvg_metal.m`).
- `tests/test_share.c` checks the touch bar's readiness flag (off until the helper's poll answers, cleared when the switch goes off).

### The SMBIOS identity is shown in the About This Mac card as labelled text fields that take an edit
- The identity the guest is given — its serial, board serial (MLB), model number, UUID and MAC,
  generated from the machine identifier (or the software identity, when one is stored) — was only
  ever printed to the log: the Mac's settings could not show the generated values and had no way to
  set one by hand except the serial. The About This Mac card, beside the model picker, now carries a
  labelled text field for each: its label and the value the Mac will report (the change, or the
  generated identity) — an edit cut to the engine's own slot (serial 12, board serial 17, model
  number 11, UUID 36, MAC 17) — and Revert clears every change
  (`ios/Henge/MacSettingsView.swift`, `ios/Henge/Machines.swift`).
- `devices/platform.c` (`hv_platform_generated`), `host/vm.c` (`parse_uuid`, the identity
  overrides in `hv_vm_create`), `ios/Henge/Native/henge-vm.c` (`henge_vm_machine_identity` reads
  the generated identity, `henge_vm_set_machine_identity` takes the changes).
- The fields are laid out as rows of the card: the label above, the value in a full-width box a
  little lighter than the card (rounded, no outline), a hairline between rows; the Display
  identity switch is titled just that (no "(tall menu bar)" parenthetical) and the card's summary
  says only that a model reports that Mac instead of this iPad. The model picker now feeds
  `henge_vm_machine_identity` (it takes the chosen model, so the model number and the rest
  follow the picker), and Generate New Serials draws a fresh ECID seed and fills all five fields
  from it (`henge_vm_generated_identity`, `MachineIdentity.fresh`), not only the serial
  (`ios/Henge/MacSettingsView.swift`, `ios/Henge/Machines.swift`, `ios/Henge/Native/henge-vm.c`,
  `ios/Henge/Native/henge-vm.h`).
- `test_platform`, `test_devices` (520 checks) and `test_dt_fixup` pass, the Swift files parse,
  and `henge-vm.c` compiles for iOS. No guest was booted here.

### An eviction no longer holds the translation lock, and stops are bounded
- The code cache's ring run on the phone (`henge.log`, 2026-12-18, macOS 27) showed the translation
  lock waited on for 27.9% of a CPU while an eviction walked, and one visit of an eviction took
  183.8 ms. The eviction's unchain held `tr_mu` across every 2 ms slice, so every publishing CPU
  waited for the walk's cache misses; and a hurried eviction (the writer out of room) dropped the
  deadline and finished the rest of the segment's chains in one stop. Now the visit's own lock is
  `HvMachine.evict_mu` (the scan, the bucket and the prefetch run without the translation lock),
  `evict_unchain` takes `tr_mu` only per slot for its stores and branch rewrites, re-checking the
  slot's tag under it so a concurrent chain or invalidation leaves the newer chain alone, the alien
  bitmap and tag updates are atomic, and a hurry drops only the gaps (the visits still slice, 2 ms
  each). An eviction in flight (`evict_state` 1) no longer asks for stop_the_world, and a
  translation that finds no room while it runs returns without decoding the block again
  (`core/dispatch.c`, `core/machine.h`, `core/machine.c`). `tests/test_jit.c`'s sliced and
  one-visit evictions must still leave the same tables.
- Not run on a device: `make build/test_jit build/test_mmu build/test_exc build/test_mem
  build/test_trans_cache` on the build Mac is the check here; the next `henge.log`'s `evictions`
  and `translation lock` lines are what say whether the waits are gone.

### The spill keeps the plans the arena's gate skips, and the XR formats sit on their pages
- A plan `record_plan` did not put in the warm arena (the gate keeps half-full room for blocks that
  came back) was written nowhere, so a block the code cache took back was decoded again. It is
  appended to the spill directly now (`hv_trans_cache_spill_put`, under the cache's lock, built in
  a thread-local buffer, synced every 256 records), so the spill's `written` count follows the
  gate's skips as well as the arena's evictions (`core/trans_cache.c`, `core/trans_cache.h`,
  `core/translate.c`). `tests/test_trans_cache.c` checks a plan put there that the arena never
  held, the replay that finds it and the no-spill miss.
- `pixel_bytes` did not know Metal's extended-range formats `BGRA10_XR`/`BGRA10_XR_sRGB` (552/553,
  64 bits) and `BGR10_XR`/`BGR10_XR_sRGB` (554/555, 32 bits), the formats macOS 27's EDR surfaces
  use: their row alignment was never checked, Metal returned nil for the linear view, and every
  multi-plane surface plane fell to the host IOSurface copy ("surface N: format 5xx on plane 0 cannot
  sit on its pages; host copy"). The planar path now also tries a private texture over the rows
  (`rows_private_copy`: `tex_layout`, `rows_from` and `page:toGuest:`), as a one-plane surface on
  guest-aligned rows already did, so the rows travel in and out around the GPU's work instead of
  the host copy being rewritten on every change (`devices/pvg_metal.m`). Not run on a device:
  `make build/pvg_metal.o` on the build Mac compiles it; the next log's `pvg-metal` lines are
  what say whether the host copies are gone.

### Guest Tools is an app login item, not a background item, and its LaunchAgent is gone
- General › Login Items listed Guest Tools as a background item (in App Background Activity,
  as an item from an unidentified developer), not as an app that opens at login: it ran from
  the LaunchAgent `com.henge.agent`, whose program was the helper in `~/Library/Application
  Support/Henge`. The app bundle is installed in `~/Applications/Henge Sharing Agent.app` now,
  and its own binary registers it with ServiceManagement (`SMAppService.mainApp`, run as
  `--login-item-enable`), so macOS lists it under Open at Login as Henge Sharing Agent and
  opens it, hidden (`LSUIElement`), at every later login. Only the main app can register
  itself, so the set up command runs the bundled binary to do it. The helper links
  `ServiceManagement` weakly (the build targets macOS 12), and `--login-item-status` reads
  the state without registering (`tools/henge-agent.m`, `Makefile`).
- The set up command boots the old LaunchAgent out and deletes its plist instead of writing
  it. Registering does not open a main app (only the next login does), so the command still
  starts the helper in this session; macOS opens it again at the next login from the login
  item. The helper's files stay in `~/Library/Application Support/Henge` (the lock,
  `helper.log` and the touch companion) whatever path the app runs from, and a second copy
  exits cleanly and leaves the lock holder to do the work.
- `helper.log` now has a `login item:` line at startup: the service's state, and whether the
  open application event says `opened at login` or `started by hand`.
- `tools/check_install_script.py` checks the new script (no LaunchAgent plist is written).
  Verified on the build Mac: `make build/henge-agent` compiles clean, the bare binary prints
  `unsupported`, and a temporary signed bundle carrying the sharing app's Info.plist prints
  `not-found` for `--login-item-status` on macOS 27. Not yet booted in a guest: the next
  macOS boot is what shows Open at Login listing Henge Sharing Agent and launching it at login.

### The video decoder's device builds each frame's access unit and hands it to the host's hardware decoder
- The sample buffer a `dfrm` brings is kept on the session whole (the device already joined its
  fragments into the message) and read for its decode: on the guest's answer to `Dbuf` the device
  builds the frame's Annex B access unit — the format description's record (`hvcC`'s VPS, SPS, PPS,
  or `avcC`'s SPS, PPS) ahead of the sample buffer's `sdat` NAL units, each after a start code —
  and decodes it with the host's hardware decoder (`devices/vtdec_decode.c`). A frame the decoder
  returns is emitted (`Demt` with no error and the buffer's UUID; no `Dfub`), and a frame it fails
  fails (`Demt` with `kVTVideoDecoderBadDataErr`, no buffer, and `Dfub` naming the buffer unused,
  so the guest shows nothing rather than a stale frame). The picture stays on the host: the guest's
  buffer has no address on the wire yet (the `Dbuf` answer's `subs` atom names the surface by a
  per-session word, 294 in the run that first lent one), so no guest memory is written
  (`devices/vtdec_wire.c`, `devices/vtdec_wire.h`, `devices/vtdec.h`).
- The log says which way a frame went: why the decoder did not come back (the engine's own reason,
  or no access unit and the bytes of the sample buffer, its NAL data and the format description it
  had), and for a picture that came out its sampled pixels (every 101st counted lit, and their
  sum), so a blank picture reads 0 lit. The end line counts the frames decoded and failed
  (`devices/vtdec.c`, `devices/vtdec.h`).
- A new format description drops the session's stored sample buffer, and destroying a session
  (`dinv`) frees it too. `tests/test_vtdec.c` checks the access unit built from a synthetic
  `hvcC` and `avcC` record and sample buffer, and the frame's way to the decoder where no decoder
  engine runs (`check_annexb`, `check_frame`; `docs/architecture.md`).
- The device presents and decodes: with `HV_VTDEC` on (its default) it opens sessions, takes the
  format description and decodes, and `HV_VTDEC_SESSIONS` is gone — it was only there while the
  decode path was incomplete. The switches `HV_VTDEC_LOG`, `HV_VTDEC_TRACE`, `HV_VTDEC_PROBE` and
  `HV_VTDEC_LE` are now off when set to `0`: the engine settings write every switch to the
  environment, the off ones too, as `0`, so trace stayed on after it was turned off. No log unless
  `HV_VTDEC_LOG` or `HV_VTDEC_TRACE` is on (`devices/vtdec.c`, `devices/vtdec.h`,
  `devices/vtdec_wire.c`, `ios/Henge/EngineTuning.swift`).
- Each guest session has its own decoder: the engine kept one `VTDecompressionSession` for each
  codec and shared it between every guest session of that codec, so a second session's parameter
  sets rebuilt the session under the first and every frame after it failed with
  `kVTVideoDecoderReferenceMissingErr` (-17694) — the run that said so: 319 frames decoded, 507
  failed, every failing one `decoder returned -17694`. Now the engine keeps a slot for each of the
  device's sessions, makes a slot's session again only where its own parameter sets (or codec)
  changed, and lets it go when the guest closes the session, a new format description replaces
  its stream, or the device goes (`hv_vtdec_decode_forget`). A refused decode now says the
  sample's NAL count and its first NAL's type (19/20/21 an IDR, 1 a P frame), which tells a lost
  reference from a stream that never sent a keyframe (`devices/vtdec_decode.c`,
  `devices/vtdec_decode.h`, `devices/vtdec_wire.c`, `tests/test_vtdec.c`,
  `docs/architecture.md`).

### The biometric unlock waits for the login screen's own picture, not the boot screen's
- The unlock latches on a process named `SecurityAgent` (the login window's password
  field), but SecurityAgent is already there while macOS draws its boot screen — the
  Apple logo and the progress bar over black — and waiting for the screen's first swaps
  passed over that same boot picture, so Face ID came up too early. The latch stays
  (`core/machine.c`, `core/proc_scan.c`), and the ask now waits for the login window's
  own picture instead: the boot screen is nearly all black and the login window fills
  the screen with its blurred wallpaper, so the app takes a small picture of the screen
  and waits for its lit share to rise above 0.12 (`MacPreview.litShare`,
  `ios/Henge/Theme.swift`; `ios/Henge/SessionView.swift`), bounded at 120 s so a guest
  whose screen the app cannot read still asks.
- A latch on `loginwindow` was tried instead and came too late: that process only shows
  after signing in by hand, so `loginwindow` stays out of the engine.
- The 1.5 s settle after the picture is gone: the lit share already ends at the login
  window, and the Face ID prompt came up a little late behind it.
- The password is typed again after Face ID succeeds: the prompt is a system sheet, so
  Henge goes inactive under it and the session pauses the Mac (`InstantResume.pause`);
  the ask still checked `state == 1` afterwards and dropped the typing. It now waits for
  the Mac to run on as the sheet closes (`cameBack`), then types (`ios/Henge/SessionView.swift`).

### A tab switch changes the page at zero: the page leaving fades to nothing, then the next arrives
- A tab switch crossfaded the two pages: the leaving page and the arriving one were both in
  the stack at full opacity for the half second the spring ran, so the chosen page was drawn
  over the one still fading out. The switch now fades the page leaving to nothing first
  (`easeIn`, 0.2 s), and the page coming takes the slot exactly when it has — its settle
  (`PageArrive`) and fade on the page's own spring — so the view change lands as the previous
  page reached zero and the two never overlap. The pages and the scroll edge follow `pageOn`,
  the page the screen has taken, not the pill's choice; back to the page still on calls the
  leave off, and Reduce Motion swaps at once (`ios/Henge/HengeApp.swift`).

### Every tab pill lifts its whole label under the pointer, and the bar answers the finger at once again
- Only the chosen tab answered the scale animation, and only its symbol moved: the other two
  pills' labels stayed still under the pointer, and the words never lifted on any. Each pill's
  whole label — symbol and words together — now lifts a step on hover and settles back as the
  pointer leaves (`onContinuousHover` on each pill, any of the three, chosen or not); the accent
  copy over the slab rides the same lift. It is the pointer's alone now: a finger's press no
  longer scales the label.
- The whole pill bar then waited about a second to lift under the finger: a per-pill drag
  gesture had replaced the button's own press, and like the bar's own simultaneous gesture it
  waited on the buttons before it heard the hand. The button style's immediate press is back
  (`TabPillButtonStyle`), handed to the bar through `pressing`, so the bar lifts the moment the
  finger lands again (`ios/Henge/HengeApp.swift`).

### The Details page arrives as the app's pages do, the pointer choice is a pill, and notes sit under their rows
- The Details sheet slid up from the bottom of the screen — the only page in the app that did
  not arrive the way the rest do. It is kept mounted in the session now and arrives with the
  pages' own `PageArrive`: 0.9 at its top-left with its frame made larger by the same scale,
  faded in on the page's own spring (`DeskMotion.arrive`). It is laid out in the safe area, so
  its Done bar stays under the status bar's strip while the page's grey reaches over that
  strip (`ios/Henge/SessionView.swift`, `ios/Henge/HengeApp.swift`).
- The pointer choice opened a menu ("Touch screen" with a chevron); it is the segmented pill
  now that the disk size and the resolution drag — and "Applies the next time a Mac starts."
  rides the same line as what the choice says, instead of a second note set apart
  (`ios/Henge/SettingsView.swift`).
- A hairline cut every description off the rows it explains: the Mac's memory note, the
  pointer's and the trackpad's, the Touch Bar's, the Shortcuts', the engine settings', the
  details page's and the two in the manage card. They are gone, so a note sits right under
  its rows the way every card's note does (`ios/Henge/SettingsView.swift`,
  `ios/Henge/EngineSettingsView.swift`, `ios/Henge/MacSettingsView.swift`,
  `ios/Henge/SessionView.swift`).
- The helper is "Guest Tools" where the app names it: the Details page's row and its note (the
  "Helper" row, Henge Helper there), and the Native touch note in Settings, which called it
  the Mac's sharing helper (`ios/Henge/SessionView.swift`, `ios/Henge/SettingsView.swift`).

### A tab switch's page draws out of its bounds at 0.9, so the bottom keeps its content through the settle
- The arriving page scaled from 98% anchored at the top and drew inside its own frame: the bottom 2%
  of the screen showed only the page's colour — the page's content was missing there until the
  spring finished. The page now settles from 0.9, anchored top-left, with its frame made larger by
  the same scale (`PageArrive`, an animatable modifier): the scaled page draws out of its bounds and
  renders the whole slot at every frame, so the content at the bottom of the screen is there from
  the first frame while the page zooms 0.9 → 1 (`ios/Henge/HengeApp.swift`).

### The glow follows its preview: it travels with a swap and a start's zoom, never waiting in the hero slot
- A Mac's screen light stood behind the hero's empty preview slot: during a swap it blended
  between the two Macs there while the pictures flew, and during a start it simply stayed at the
  hero — so the glow never went with the picture and only came back when the real preview
  returned at the landing. The empty slot is bare now, and each flying picture brings its own
  Mac's glow: the swap's two pictures in `SwitchTravel` (spread scaled to the picture's width,
  from a whisper on the row to the hero's own) and the start's zoom in `BootZoom` (behind the
  frame, scaled with the zoom and carried by the bounce), so the light travels and grows with
  the picture it belongs to and is already in place the frame the preview lands
  (`PreviewBezel.glowScale(for:)`, `ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).

### A Mac's start gives and the zoom picks up from it, and a close lands on the hero it left
- Starting a Mac showed the flying preview standing still at the hero for 120 ms, then scaling to the
  screen over 0.32 s — no welcome at all. It now begins with a bounce: the preview takes the hero's own
  size (no jump at the tap), gives inward to 93% — half as deep as the 86% it was, inside the hero's
  frame, never over it — and the zoom picks up from the bottom of it: the rise back to full (0.25 s,
  ease-in-out) runs with the start of the scale up (a whole second, a sharp ease-in-out), the bounce
  half a second in all (0.25 + 0.25 s, `zoomBounce`), the page fading out behind it. A rise back to
  full on its own before the zoom began read as a bounce, a pause at normal size, and only then the
  scale up — two movements, not one. The first pass started it already scaled down at 86% and let a
  bouncy spring carry it over the hero's size and back for two seconds; the bounce was outside and too
  long.
- Closing a session scaled the preview home over 0.32 s and simply cleared it. It now shrinks home over
  a whole second on the same sharp ease-in-out while the page fades back in, then gives the same inward
  bounce — down to 93% and back to full in half a second (0.25 + 0.25 s) — and the overlay clears,
  the hero picture taking its place at the same size the frame after. The hero's slot keeps reporting
  its rectangle with no picture in it too: the landing lands on where the hero is at the close, not
  where it was when the start left — a page re-laid or the window resized through the session landed
  the picture beside the slot. A spring to zero there was cut off mid-flight at about a tenth of its
  size when the overlay cleared, and clamped at the floor it jiggled. The wash is black now — like a
  device turned off, not lightening to the app's page (16) — and fades with the zoom's own curve, 0.02 s
  in, opaque as the flight ends. The session's swap transition is a plain fade (`MacSwapBlur` →
  `MacSwapFade`, no blur), and the zoom's picture blurs again in dark mode, clipped to the picture so
  the bezel stays sharp. So nothing snaps into place
  (`ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/Theme.swift`).

### A swap's incoming picture wears its own bezel from the first frame, never the hero's band
- The pictures flying between a row and the hero carried a bezel whose band was measured off the
  frame's layout width. While the frame animated from the row's 44 to the hero's 620 — and back on
  the outgoing picture — the first frame gave the incoming picture the hero's band on the row's
  size: a wash of black over the thumbnail until the frame moved and the band righted itself. Each
  picture now travels by its own progress (`SwitchTravel`, an animatable modifier): its rectangle,
  band, inner corner and outline are worked out together from the interpolated width and height, so
  the band is always the share of the size it is drawn at. The static thumbnails and hero work
  theirs from the frame's own size too — `switchPicture` takes the width outright, with no
  GeometryReader to read a target early (`ios/Henge/HomeView.swift`).

### The video decoder's device, read against the reference protocol and made ready for a session
- The vtpv layer was re-read against reims-vgpu's `paravirt` module, which implements the same
  protocol on the host side of Apple's kext, and what did not match it was fixed: `dsta`, `dfrm`
  and the session's other replies carried an `,err` Apple's do not (`dsta` and `dfrm` answer a
  frame's status as a bare `,err`; the rest answer `,err` and their parameters, or `,can`
  alone); `dsta`'s format description was parsed as if its 86-byte ImageDescription header were
  big-endian (its fields after the header are the guest's native order); the codec was read at
  the wrong offset of it; `Dfub` sent one `,uui` where the protocol has `,ui+`; nothing joined a
  message the guest splits into fragments (`0x10`), so a sample buffer would have been read as
  its first piece; the `rels` box a released surface is named in had no builder; and a reply too
  big for the device's one pending slot overwrote the one before it — replies now queue in an
  outbox of 32, oldest first, and a receive buffer too small for one is handed back empty
  (`devices/vtdec_wire.c`, `devices/vtdec_wire.h`).
- The device's log is what a run needs to finish the decode path, so it says it: every message
  with each parameter's key, type and value, payload bytes for anything that is not a scalar
  (a sample buffer, a format description, a property list), every element's segments and what the
  writable slot held before the status went in (where a lent surface's pages are), each queue's
  indexes at every kick, and — the answer to "was it taken?" — a line whenever the driver asks the
  same thing again with the same reply identifier after a status, or closes a session right after
  one. An end line totals the run. `HV_VTDEC_TRACE` opens all of it uncapped where
  `HV_VTDEC_LOG` stops at 1000 lines (`devices/vtdec.c`, `devices/vtdec.h`).
- `HV_VTDEC_SESSIONS` steps into the session path without writing a picture anywhere: 0 (the
  default) refuses the create, so the guest keeps its software path — the ghosting the typing
  loupe showed over the desktop's video wallpaper with creates opened and nothing to answer them
  stays away; 1 opens the session and refuses its format description, which captures a whole one
  in the log and still leaves the Mac decoding in software; 2 takes the format description, sends
  `Dpba`, and asks the guest for one output buffer per frame (`Dbuf`), then fails the frame
  (`Demt`) and names the buffer unused (`Dfub`) — no decoder runs and no guest memory is
  written, which is the run that settles where a lent surface is (`devices/vtdec_wire.c`,
  `ios/Henge/EngineTuning.swift`).
- `tests/test_vtdec.c` checks the session path in all three modes, the format description's size
  and codec read out of an ImageDescription, `dcan`, `dsup` and the property list reader;
  `tests/test_devices.c` checks the reply waiting in the outbox and then landing in queue 1's
  receive buffer, with its header, UUID and reply identifier intact (`devices/vtdec.h`,
  `docs/architecture.md`).

### The video decoder's device stops promising decodes it cannot carry
- The device opened the guest's decoder sessions (`+dec` answered with no error) while it
  still has no decode path — every ask the guest then sent fell to `SESSION_NOT_FOUND`, and
  the Mac's video layers, promised hardware decode that never came, blended their stale
  frames: the ghosting the typing loupe showed over the desktop's video wallpaper with
  `HV_VTDEC` on. A create is refused in its `,err` again, so the guest's VideoToolbox keeps
  its software path and decodes — the state the device answers-its-driver milestone checked —
  until the device can carry a decode ask (`devices/vtdec_wire.c`, `tests/test_vtdec.c`).

### The biometric unlock asks when the login screen is on screen, and only then
- The SecurityAgent latch is a *spawn* sign: loginwindow starts the agent a moment
  before its window paints, so asking right away put Face ID over the boot's
  picture. The app now waits for the login screen's own first frames through the
  GPU (the boot picture is a separate framebuffer the GPU never draws), settled,
  bounded at 15 s so a guest whose drawing it cannot count still asks
  (`ios/Henge/SessionView.swift`).
- A resumed Mac asked at the desktop: the restore set the latch (`login_screen_seen`)
  to 1, and a latch of 1 is exactly what the app asks on. It now starts at 0 on
  restore, and the guest's own process list answers instead — SecurityAgent runs
  only while the login screen is up, so a Mac paused there asks again and one
  paused at the desktop stays quiet (`host/snapshot.c`). The app skips the
  paint wait for a resumed Mac: its picture is already on screen, and a Mac
  paused at the login screen is looking at that same screen
  (`macResumed`, reset when a restart boots from cold).
- `core/proc_scan.o` joined the engine's link line: `machine.c`'s walk referenced
  it and every target that links the engine failed at the link (the walk's own
  test linked it alone and passed, so `make test` caught nothing).

### The zoom's flight accelerates out and eases home
- The start's and close's flying preview read as travelling flat and snapping into place:
  the flight's scale and travelling corner are Animatable modifiers, and the curves that
  were supposed to carry them sat on the chain's deprecated `.animation(_:value:)` and on a
  `zoomOut` set bare from a task resumption, which left the flight without its easing. The
  change is wrapped in the flight's own `withAnimation` now, and both modifiers re-assert
  the 0.32 s easeInOut on their own data, so the zoom accelerates out of the hero's slot
  and decelerates home, whichever path flips it
  (`ios/Henge/HengeApp.swift`).

### Henge Input appears as a Mac input source, so the keyboard opens when a text field takes focus
- The Mac's input-source picker skips a bundle whose identifier does not contain `inputmethod`,
  and imklaunchagent refuses a connection name that is not `<bundle id>_Connection`: Henge Input
  was `dev.henge.input` with `HengeInput_Connection`, so it never showed in System Settings and no
  focus report ever arrived. It is now `dev.henge.inputmethod` with a `Latin` mode, the four
  controller keys macOS 26 requires, and a background-only Info.plist (`tools/package_native_touch.py`,
  `tools/henge-agent.m`).
- The set up command now adds the mode and its parent to the enabled third-party list in
  `com.apple.inputsources` (`AppleEnabledThirdPartyInputSources`), because `TISEnableInputSource`
  is a no-op for third-party sources on macOS 15 and later and the picker hides ad-hoc signed
  bundles on macOS 26/27. It also clears the input-source caches and runs Henge Input from a
  login LaunchAgent (`dev.henge.inputmethod`) so its IMK service is there even when
  imklaunchagent refuses an ad-hoc signed bundle; the method selects itself once after login
  (`host/share.c`, `tools/henge-agent.m`). A new input-source identifier joins the list only at
  the next login, so the first set up after this change waits for one log out and back in.

### Face ID / Touch ID unlock asks when the login window is up, not after the first key press
- The unlock waited for a process sample that names `loginwindow`. A sample only sees a
  process while a CPU runs it, and `loginwindow` sleeps at the login screen, so the sample
  only caught it when typing woke it: the Face ID prompt then came after the user had already
  begun typing the password. The engine now watches for `SecurityAgent`, the login-window
  process that holds the password field, and finds it in the guest's process list while it
  sleeps: `core/proc_scan.c` walks XNU's `allproc` list in both directions from the last
  process a running-CPU sample read (every proc is linked through its first field), reading
  the name pair at whatever offset that kernel keeps it. `core/machine.c` runs the walk every 250 ms until the login screen latch
  is set; a running sample that names `SecurityAgent` still sets it at once. The latch is
  now `login_screen_seen` (`henge_vm_login_screen_seen`).
- The session now waits for the Mac's picture and Henge's active state before asking for
  Face ID instead of dropping the latch when the engine reports it before the first frame
  (`ios/Henge/SessionView.swift`). A Mac restored from an instant-resume file is past its
  boot, so its resident login-window processes do not ask at the desktop (`host/snapshot.c`).
- `tests/test_proc_scan.c` (new) builds and passes with gcc on a fake process list: a
  sleeping SecurityAgent is found from an older process at two name offsets, a list without
  it ends at its head, and malformed links stop the walk. The engine and app were not built
  here (no macOS toolchain or Xcode) and no guest was booted, so the timing on a real Mac
  still needs a Sonoma or macOS 27 boot.

### Face ID / Touch ID unlock now fires at the login screen, from the guest's own loginwindow
- The biometric unlock waited on a lock event the console scanner reads from the guest's
  serial line (`gIOScreenLockState/3`), and the kernels of macOS 15.6.1 and 27.2.1 never
  print that line (it is absent from their kernelcaches), so the prompt never came up. The
  engine now latches the guest's own `loginwindow` process: it is launched late in boot,
  just before the login window shows, and the per-second process sampler (`proc_sample`,
  `core/machine.c`) sets `loginwindow_seen` the first time a sample names it. The session
  polls both signs (`henge_vm_lock_events` and the new `henge_vm_loginwindow_seen`) every
  500 ms, marks both together so one login screen asks only once, and keeps the console
  scanner as the sign for the kernels that do print it. The latch is per boot (the machine
  is zeroed when it is made), so a fresh boot asks again (`core/machine.c`, `core/machine.h`,
  `ios/Henge/Native/henge-vm.c`, `ios/Henge/Native/henge-vm.h`, `ios/Henge/SessionView.swift`).

### The start's zoom and the close ease on their own curve, never snapping home
- The start's preview flew without acceleration and the close travelled straight and
  snapped into the hero's slot. The start set `zoomOut` with a bare state write from its
  task, so the flight's scale and travelling corners — the animatable data of `BootZoom`
  and `BootZoomScreenCorner` — had no animation to interpolate on, and the close, which
  already ran inside `withAnimation`, leaned on the same chain's `.animation(_:value:)`
  alone. The start now flips `zoomOut` inside `withAnimation(.easeInOut(duration: 0.32))`,
  and both animatable modifiers attach that ease-in-out curve to the scale and corners
  they draw (`value: t == 1`), so position, scale and corners ride one eased flight out
  and back in whichever way the state change arrives (`ios/Henge/HengeApp.swift`).

### The pill icons answer the hand with a scale, and the highlight lerps home on the lift
- The pill icons' bounce is gone: a finger on a pill scales its symbol up a step, and the
  finger leaving brings it back to size — the press's own answer, nothing playing on its
  own afterwards (`ios/Henge/HengeApp.swift`).
- The highlight snapped back to the chosen pill the moment a drag's finger lifted, wherever
  the hand had left it. The slab is drawn from its own rect now: the hand sets it at each
  move (unanimated, as the finger's own position), and on the lift it lerps home to the
  chosen pill's rect on the panel spring — a tap's slab travels to its new pill the same
  way, and the accent copy's mask rides the same lerp so nothing leaks outside the slab
  (`ios/Henge/HengeApp.swift`).

### The start's flying preview grows its corners with itself
- The flying preview's frame carried a clip whose corner travelled from the hero's to the
  host screen's, but the picture inside the bezel and the bezel's own hairline were both
  clipped to shapes fixed at the hero's corner — through the flight the corner read as
  standing still, never matching the iPad's as the frame grew. The picture's clip and the
  hairline ride the same travelling corner now (the screen's clip by its own modifier on
  the zoom's one curve; the hairline drawn by the zoom on the clip's edge, thinned by the
  scale so it stays a hairline), and the travelling clip no longer cuts the hairline's
  corners away mid-flight (`ios/Henge/HengeApp.swift`).

### A small Mac's preview wears a corner a thumbnail can read
- The preview frame's corner is the device's own as a share of its width, and at a
  minimized row's 44 points that share was under two points outside and half a point
  inside — the thumbnail read as a square with a sliver of bezel. A floor keeps small
  frames rounded: 14 % of the width, six points at most, and the hero and every larger
  frame are past it, so their corners stay the device's proportion
  (`ios/Henge/Theme.swift`).

### Apple Account compatibility: a macserial identity for a new Mac
- Signing in to an Apple Account failed with `icloud_device_not_supported`: the account servers
  check the device before any service, and the guest reported a Mac17,13 whose ECID-derived
  serial decodes to nothing. The account-compatibility work this tree already carries (the
  version-independent VMM hook) is the last layer; this adds the identity under it, ported from
  liukaixiang817/Henge's codex/icloud-macos15-26-27 (7fbc865), whose 27.2 runs completed
  password/MFA sign-in, iCloud Drive round-trips and Store downloads with it.
- Install macOS offers **Apple Account compatibility (experimental)** for the three verified
  builds (15.6.1, 26.6.2, 27.2). On, the new Mac gets a `SoftwareIdentity`: a macserial-decodable
  12-character serial (`C07…JYVX`, Mac mini (2018)), a board serial with the classic checksum, and
  a ROM MAC on Apple's public `00:16:cb` OUI. The identity is chosen once at install, persisted in
  the machine manifest and export/import, and refused if damaged; a second import of the same
  identity is refused. `devices/platform.c` reports it in place of the ECID's, the config region
  spreads the ROM across the four boot devices as before, and target-type keeps the firmware's own
  (the identity Apple checks is the serial and board serial). `hv_vm_create` carries it
  (`legacy_identity`), `hv_snapshot_save` refuses it (closing Henge means a cold boot), and
  `hv_legacy_mlb_valid` (devices/serial.c) checks the board checksum at the native bridge.
- Instant Resume is unavailable for these Macs (`InstantResume` guards), the session's Details
  sheet shows whether the guest's handler has been seen, and the install toggle only lists for the
  verified builds. The identity never reads the host's identifiers or carries credentials.
- `make test-software-identity` runs the generator's checks (6,021 of them: validity, persistence,
  export/import, env hand-off, and refusals).

### The video decoder's device answers its driver
- The log of a run with `HV_VTDEC` on said what the guest's driver sends and what it waits
  for: a `decs` or a `jcap`, and a create, one after another, each with a fresh session UUID
  and answered by nothing — the driver destroyed each ask and tried again, dozens of times,
  while the Mac decoded its backgrounds in software. The transport is in the log too: queue 0
  carries one element per message (the message's bytes, then a 4-byte writable slot), and the
  4-byte slot is the synchronous status the driver's send returns; the replies go back as
  messages of their own, which Apple's host writes into receive buffers the guest offers on
  queue 1 without kicking. `devices/vtdec.c` answers now: the status in the slot, the reply on
  queue 1, one that waits there while the guest has offered no receive buffer. The messages
  are the `vtpv` protocol of reims-vgpu's `reims-vgpu-video`; `devices/vtdec_wire.c` parses
  and builds them and `devices/vtdec_plist.c` writes the binary property lists their `=pls`
  parameters carry. The answers say the truth of this milestone: no decoders (`decs` empty,
  `dcap` NULL, no encoders, no motion estimation, no JPEG hardware, every create refused in
  its `,err`), so the guest's VideoToolbox keeps its software path but stops its retry storm.
  `HV_VTDEC_PROBE=1` keeps the old log-only device, `HV_VTDEC_LE` writes the status slot
  little-endian for the run that pins its byte order down, and `HV_VTDEC_LIST` lists the
  decoders the host decodes (H.264 and HEVC, whose sessions still do not open). The log with
  `HV_VTDEC_LOG=1` now shows each message with its answer and each reply's delivery: a run
  where `decs` is asked once instead of in a storm, and the wallpaper still decodes on the
  CPU, is the milestone's check. `tests/test_vtdec.c` checks the answers and the reply writer
  byte for byte against reims-vgpu's reference writer, and `tests/test_devices.c` checks the
  device (the status in the element's slot, the reply built and waiting for a receive buffer)
  (`devices/vtdec.c`, `devices/vtdec.h`, `devices/vtdec_wire.c`, `devices/vtdec_plist.c`,
  `tests/test_vtdec.c`, `tests/test_devices.c`, `ios/Henge/EngineTuning.swift`).

### No dash interrupts the app's own words
- Three descriptions still reached for an em dash to tack a clause on: the Face ID note in
  a Mac's settings, and the keyboard layout and Touch Bar notes in Settings. Their clauses
  are commas now, so every line the app shows reads in one breath
  (`ios/Henge/MacSettingsView.swift`, `ios/Henge/SettingsView.swift`).

### Present-async and the video decoder's probe are on by default
- `HV_PVG_PRESENT_ASYNC` (a new surface's first build off the frame path) and `HV_VTDEC`
  (the video decoder device's PCI probe) are on by default, in the engine and in Engine
  settings alike — the app writes every knob it shows on every apply, and the engine's own
  defaults now match, so a Mac run without the app's switches gets the same engine. The
  present-async knob was off since its build kept a surface the guest had let go (macOS 14
  bootlooped, macOS 27 went to Recovery); the insert is cancelled and the build re-reads
  the descriptor it builds from now, and the AES trace settled that the accelerator is not
  what stalled the runs that tried it — `HV_PVG_PRESENT_ASYNC=0` turns it off again if a
  boot still goes wrong (`ios/Henge/EngineTuning.swift`, `core/machine.c`,
  `devices/pvg_metal.m`).

### Every block's heading carries its symbol
- The small headers above each card were bare captions. They carry an SF Symbol at their
  left now, the block's own: memorychip above Memory, cpu above Processors, laptopcomputer
  above About This Mac, gauge above Performance, command above Shortcuts and so on — every
  DeskHeading on the Home, Install, machine settings, app settings, Keyboard, Engine
  settings, Mac app and Details screens, the Details sheet's state line by what the Mac is
  doing, and each Engine settings section by the block it holds
  (`ios/Henge/Theme.swift` and the pages listed).

### The cards wear no outline
- Every container in the app's UI drew a hairline round itself: the cards on the pages
  (`deskCard`, the hero's uneven one and the JIT screens' `hengeCard`), the minimized Macs'
  rows, and the JIT setup screen's close disc — the stroke sat on the card's edge over the
  fill, everywhere the same half point. The outlines are gone: a card reads as a surface by
  its shade against the page, and the pressed grey and corner radius it keeps are the only
  edge the hand sees. What is not a card keeps its line — the row dividers, the device
  frame's rim round the Mac previews, the guest display's own edge
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/JIT/JITSetupView.swift`).

### A chained exit can no longer be written into a page that was rewritten, and three ways to corrupt one are closed
- The app died with SIGILL inside its own code cache (`signal 4 in translated code`, build 0.3.5 (101)
  b7c489854ad6, macOS 27.3, iPad16,3): twice, both times at a `bl`/`B` of a `BLR`'s return-address path
  (`word 14000020`, 0x80 past the site), with `full flushes 0, evictions 0` and a `chain slot` still holding
  the address — so a chained `B` had been rewritten to an address that is not a block entry, and nothing had
  ever taken code back to do it. Three holes in the chaining path can do that; all three are closed.
- Placement chained a same-page exit to a block it found by (VA, PA, flags, gen) without asking whether that
  page still held what its blocks were made from. A guest write during the translation bumps `page_gen` and
  drops the page's blocks, but they stay in the hash under the old gen, so the lookup handed one back and the
  `B` was patched straight into a stale body — after the invalidation that would have unchained it, and with
  nothing on the page's list, because `commit_slots` is told `fresh = 0` for exactly this case. Nothing could
  ever undo it: the stale body then either runs instructions the page no longer holds, or is put back by
  `lookup()` under a new generation, and the `B` lands in the middle of a block. The early chain now happens
  only while the page still backs it, and each target is checked the same way before it is chained to
  (`core/translate.c`).
- `hv_translate_commit_slots` put a slot on the page's list whenever `slots[idx]` was non-zero, including an
  exit this placement never chained (its `B` still went through the stub, or had been chained later by the
  dispatcher). `hv_invalidate_code` takes a listed slot back to its stub, so it wrote over a `B` that pointed
  somewhere else entirely. Now only a slot this placement really patched is listed; `chain()` lists the rest
  on whichever page they chain into, which is where the undo belongs (`core/translate.c`).
- `hv_invalidate_code`'s unchain computed the stub offset without checking that a stub was recorded:
  `hv_slot_enc(NULL)` is 0, so a listed slot whose `slot_stub` was still 0 wrote `0 - site`, taken as a 26-bit
  branch offset, into live code. Both ends are checked now, as evict's unchain already did (`core/machine.c`).
- `hv_slot_enc` checks that a pointer is inside the code cache and says so, once, if not, instead of
  truncating it to the low 32 bits for `hv_slot_dec` to dereference anywhere (`core/machine.h`).
- `build/test_mmu` 271 checks, `build/test_jit` (12 programs × 2 seeds; the ring run still 0 full flushes),
  `build/test_trans_cache`, `build/test_classify` 43 cases, `build/test_devices` 489 checks and
  `build/test_exc` 100 checks all pass, and every touched file compiles clean. No guest was booted here:
  whether these are the whole of the SIGILL needs a login on the device, and `HV_REVIVE=0` stays the
  one-knob test that says whether the revive path is where it came from.

### The typing loupe breathes less, leaves with the keyboard, and the landscape pill slides behind the Mac
- The loupe showed a quarter of the Mac's screen; the zoom ran away with the line being
  typed. The piece is just under a third across now — the loupe's own size is unchanged, so
  the magnification is simply lower (`ios/Henge/SessionView.swift`).
- Closing the keyboard took the loupe away with the typing flag, in one frame. It is mounted
  and dismissed animated now (`loupeShown`): its own small scale and fade play as the
  keyboard slides away under it, its first picture rides the same transition in, and the
  Touch Bar strip's place is held while it goes so its last frames do not drop a step
  (`ios/Henge/SessionView.swift`).
- Hiding the controls in landscape made the floating pill vanish in an instant instead of
  playing its bring-up backwards. It stays mounted now: hiding runs the rise in reverse —
  the pill climbs back up out of the edge it rose from, by the same travel, on the rise's
  own curve — and the keyboard's closing and the reveal run the same motion; while it is
  gone the pill answers nothing (`ios/Henge/SessionView.swift`).

### The shutdown popups' pills run concentric with their cards
- Both shutdown popups wore free capsules for their answers, their rounding their own while
  the card's corners curved past them. The buttons in the anchored shut-down prompt and in
  the shutting-down card's Cancel and Force take the card's geometry now: the corner is the
  card's radius under the card's 16 of padding — concentric, the same arithmetic
  `DeskButtonStyle(corner:)` gives the page's own buttons — and the shutting-down card's
  pair is the prompt's own chrome (equal pills, the answer's colour on the fill) where the
  system's bordered buttons stood, so the two popups read as one shape. The two cards'
  radius stands a step above the page cards' (28) for it: at 22 the pills' concentric 6
  read as squares — 28 gives the answers 12 (`ios/Henge/SessionView.swift`).

### The AES trace says the accelerator is not what stalls macOS 27, and process names are readable again
- A full `HENGEVM_AES_LOG=1` run (0.3.5 (101) 23fdba4e6cba, macOS 27.3, iPad16,3) settles the
  question the trace was taken for: AES1 is used heavily and answers every command. The log shows
  built-in key selection (`key select 1`, `3`), IV setup, 16-, 32- and 4096-byte DATA jobs in CBC and
  ECB, and completion flags — with no `unknown command`, no `DMA outside RAM`, no `mode not
  modelled` and no `cipher failed` anywhere in the run, across both boots. `aes2`'s register page
  still answers zero and logs its writes, as upstream QEMU's does, and the guest does not wait on it:
  the boot that reached Setup Assistant kept issuing AES1 work throughout. So the engine is a
  supported, working accelerator here, not a stub the guest times out against, and the account step
  is not slow for want of it.
- Process sampling named almost nothing on this kernel: every `--stats` line showed `?` at 96–99%,
  with `guest processes running by QoS: not read 96–99%`. `proc_sample` read `p_name` at 24G90's
  `+0x5dd` only, so a guest that moved the field made every process anonymous, exactly when knowing
  which daemon was burning a core mattered most. The two other offsets measured in the field
  (`+0x5cd`, `+0x5dc`, and `+0x5cc`/`+0x5bc` from macOS 15, 26 and 27.2) are now tried in turn and
  the one that reads as a name is kept for the session, announced once in the log
  (`hengevm: process names: p_name is at +…`). `HV_PROC_OFFS` still pins the offsets and turns the
  second guess off (`core/machine.c`).
- `tests/test_mmu` builds and passes (271 checks, 0 failures) with the change; `core/machine.c`
  compiles clean. No guest was booted here.

### The swap's flying bezel keeps the frame's own band, and every band is a pixel lighter
- During a swap the flying pictures' band and inner corner were worked out from the flight's
  *target* width — a value that jumps when the flight's flag flips — while the frame itself
  animated: the outgoing picture carried the hero's full band while its frame was still most
  of the way home to the row, and the bezel read far thicker than idle over the flight's
  first frames. Both are read off the frame's animated size now, the way the bezel's own
  stroke already was, so the band holds its proportion through the whole flight
  (`ios/Henge/HomeView.swift`).
- The black band is generally a pixel thinner than its share (`PreviewBezel.width(for:)`),
  floored at a point so a row's thumbnail keeps a visible line
  (`ios/Henge/Theme.swift`).

### Each Mac keeps its own translation cache
- The persistent translation cache was one file for every machine (`Documents/tmp.cache`), so
  switching guests made the new one's plans evict the previous one's from a cache that was warm —
  the next boot of the first Mac translated everything again. Now `EngineTuning.setTransCache` sets
  `HV_TRANS_CACHE` to `Documents/caches/<machine id>.cache` before each Mac starts (SessionView.run
  and the installer; the installer now runs `apply()` too, which it skipped), the engine keeps the
  spill beside it at the same name plus `.spill` as it did, and deleting a machine deletes its cache
  files with it (`ios/Henge/EngineTuning.swift`, `ios/Henge/SessionView.swift`,
  `ios/Henge/Installer.swift`, `ios/Henge/Machines.swift`). The first Mac started adopts the old
  shared `tmp.cache` (and its spill) once, since a plan is replayed only for the guest bytes it was
  made from; the typed engine settings and `henge-env.txt` keep the last word on the variable.

### The Mac's CPU threads ask for the user-interactive class, and the class is a setting
- The guest's CPU threads ran at user initiated on iOS, and the only way to ask for user
  interactive was a line in `Documents/henge-env.txt` (`HV_QOS=ui`): with more Mac CPUs than
  this device has performance cores, a lower class is what lets iOS park one of the guest's
  CPUs on an efficiency core, and the env file is gone. The iOS default is user interactive
  now (`host/vm.c`, `HV_QOS`), and Settings > Performance > Engine settings has "The Mac's
  CPU threads' class" (user interactive / user initiated / system default) in Host and
  measuring, applied like every choice on each Mac start; `henge-env.txt` still wins. The
  Mac tool keeps the system default. The gain over user initiated is not measured here; a
  paired `HV_STATS=10` run at 3 and 4 vCPUs is the A/B that would say.

### Video decoding, behind `HV_VTDEC` (off): the device macOS looks for, and the host's decoder
- macOS 27 decodes its full-screen backgrounds (HEVC) and other video in software in a VM:
  VideoToolbox finds no hardware decoder, since the Mac has no paravirtual video decoder
  device. An arm64 guest's path is Apple's paravirtualization: `VideoToolboxParavirtualizationSupport`
  looks for the IOKit service `AppleVideoToolboxParavirtualizationDriver` (the guest's
  `AppleVideoToolboxParavirtualization.kext`) and runs its sessions as `vtpv` messages to the
  host; that kext binds only to Apple's PCI device `106b:1a03`, a virtio device like its
  virtio-blk `106b:1a00` and virtio-USB `106b:1a01`, whose queues, device config and message
  framing are not documented yet. `HV_VTDEC` (Engine settings › Video, off) makes
  `devices/vtdec.c` present that device as a probe: `HV_VTDEC_LOG` logs every device config
  read and write, each notification and the first bytes of each element offered, and the
  probe completes them with nothing written and raises its interrupt, so the guest's own
  driver says what it expects (`HV_VTDEC_QUEUES`, `HV_VTDEC_FEATURES` and `HV_VTDEC_CONFIG`
  change what the device offers, for the research). The host's decoder engine
  (`devices/vtdec_decode.c`) takes a stream's H.264 or HEVC parameter sets and Annex B
  access units, requires the hardware decoder
  (`kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder`) and returns the
  picture as BGRA; `tests/test_vtdec.c` encodes a frame with VideoToolbox on the host and
  decodes it back in both codecs, and skips where the host has no hardware H.264 decoder or
  its VideoToolbox's services cannot start (as on this build Mac, where the encoder's and the
  decoder's sessions fail to open), so the round trip waits for a Mac with them.
  `tests/test_devices.c` now also checks the probe device (with the knob on). Until the transport
  is known the knob does not decode for the Mac yet.

### The session goes before the page behind it comes back, so its insets do not move the page
- The session hides the status bar and the system overlays, which holds the window's safe
  areas down for its whole life — and the hidden page behind laid out to the smaller insets.
  Letting the session go at the fade's end restored the insets in front of the user, and the
  page behind jumped down as it re-laid (its title back under the status bar, everything
  below it with it). The session now goes at the mark where its fade has already ended,
  under the zoom's picture, which covers the screen: the insets come back while the page is
  still invisible, and it fades in already re-laid (`ios/Henge/HengeApp.swift`).

### The shut-down question is answered where it is asked
- Pressing Shut down opened a confirmation dialog at the screen's bottom, a window away
  from the button that was pressed — most of a screen off when the pill rides the top in
  landscape. The question is a card now, anchored to the pressed button: its top edge
  starts just below the Shut down tool (above it when there is no room under — the pill
  sits at a screen's bottom edge upright), clamped to the window's edge, wearing the
  session's own glass with Pause Instead and Shut Down on one line, and a tap anywhere
  else dismisses it. It hangs from either row's button — the upright row under the Mac and
  the floating pill both report where theirs sits; when the rows leave (the controls hid,
  the keyboard came up) the question goes with them. The force dialog keeps the bottom —
  it is the shutdown wait's verdict, with no pressed button to hang from
  (`ios/Henge/SessionView.swift`).

### The deferred surface build checks what the descriptor says now, not what the swap saw
- `HV_PVG_PRESENT_ASYNC` defers a surface's first build to a queue of its own, deciding plain-
  versus-planar from the descriptor as the swap saw it. The build re-reads the descriptor at build
  time, and the deferral never re-checked: a slot the guest had not finished writing at swap time
  (its driver names a surface before it writes the description) or has since rewritten can turn a
  plain surface planar in between, and a planar build then ran on the build queue — where it
  mutates `planar`, `planar_uses` and `planar_hashes`, tables only the worker touches and no lock
  guards. The build queue now reads the plane count again before it builds, and hands a planar
  surface to the worker, keeping the deferral's token so the surface still cannot come back under
  an id the guest has let go (`devices/pvg_metal.m`). How far this reaches towards the guest's
  `opendirectoryd` panic with the knob on is not known; the knob stays off by default until a run
  of a build with this says otherwise.

### The spill file gives its pages back, so pausing and saving stop climbing the memory limit
- The trans cache's spill is a mapped file written through the mapping, and the app sizes it in
  gigabytes (`HV_TRANS_CACHE_SPILL_MB=2048`). Dirty pages of a mapping are exactly what iOS's
  memory limit counts, and `spill_sync` only ever did `MS_ASYNC`, so the footprint climbed for as
  long as the session dropped plans -- pausing (which saves, and reads everything) is where it
  showed: the app's RAM usage filled until iOS killed it. Now once what has been written since the
  last release passes a threshold (64 MB, `HV_SPILL_RELEASE_MB` changes it, 0 releases on every
  batch), the range is written out with `MS_SYNC` and given back with `MADV_DONTNEED`; the next
  hit of one of those plans faults it in from the file again. Only the record region is released --
  the directory is hit on every add and find (`core/trans_cache.c`).
- `tests/test_trans_cache.c` passes with `HV_SPILL_RELEASE_MB=0`, which runs the release (and the
  fault-back-in read) on every batch.

### The machine settings' model list names each model's chip
- The About This Mac picker listed every model by name and identifier only, so choosing a
  Mac meant knowing which chip went with it. Each model in the list now carries the chip it
  ships with in the one parenthetical, without repeating its make — "MacBook Pro 14-inch
  (M5 Pro, Mac17,13)", the first row "This iPad (M4)" — the same SoC names the engine
  writes into the guest's tree. The card's summary says a model reports the Mac and its
  chip (`ios/Henge/Machines.swift`, `ios/Henge/MacSettingsView.swift`).

### The Mac is a Mac17,13, the loop's exit check is hoisted again, and the Touch Bar is on
- An unchanged Mac used to report one of three desktops the ECID picked from. It reports
  Mac17,13 now — the 2026 14-inch PROLED XDR M5 Pro, the notched machine the display identity
  (the tall menu bar, the Dynamic Island) reads, and the one the macOS 27 guest's identity
  work boots with. The serial, board serial, model number, UUID and MAC still come from the
  ECID, so a machine keeps its identity; only its model is named now instead of picked. The
  desktops and the other MacBooks stay choosable in the identity picker
  (`devices/platform.c`, `tests/test_platform.c`).
- A loop's conditional branch back tests the exit request before it again: the hoist knob
  (`HV_HOIST_CHECK`) is on by default, so chaining takes the guest's branch straight to the
  target block — one taken branch an iteration instead of two (Mac bench 2026-12-11: a
  two-instruction chained loop 2.02x → 1.12x JIT/native, a jump-table loop 1.09x → 0.96x,
  nothing else moved). It had been off for a day after a macOS 27 boot panic was reported
  with it on; the knob's description had also drifted to describe a page-end check, which is
  not what it does, and says what it does now (`core/machine.c`,
  `ios/Henge/EngineTuning.swift`).
- The Touch Bar switch is on by default: the Mac's own Touch Bar streams above the on-screen
  keyboard unless it is turned off — the setting keeps its stored value for anyone who
  already chose (`ios/Henge/TouchBar.swift`, `ios/Henge/SessionView.swift`,
  `ios/Henge/SettingsView.swift`).

### The pill keeps no Pause button, and slides out when hidden
- The session's floating pill carried its own Pause button beside Shut down, while pausing
  is offered only under the Shut down dialog ("Pause Instead") — a tap of that button
  stopped the Mac at once with no question asked. The Pause button is gone from the pill;
  pausing stays under Shut down (`ios/Henge/SessionView.swift`).
- Pressing Hide controls took the floating pill away in one frame, while the four-finger
  reveal slid it in: the pill's transition sat inside its `.position`, and a removal there
  went with no animation at all. The transition is applied outermost on the positioned pill
  now (as the cards and the portrait row's are), so hiding plays the move back out as the
  rise plays it in (`ios/Henge/SessionView.swift`).

### A page's settle can no longer bare the window's edge at the bottom
- The tab pages' settle scale (98% up to full, anchored at the top) lifted the page's
  whole bottom edge with it — background included — so for the spring a strip of
  whatever sits behind the pages showed at the window's bottom, reading as a cut-off
  bottom in a shade that belongs to neither page. Each page now carries its own
  full-bleed base under the scaling content and outside the scale: the page's colour
  runs to the window's edge at every moment of the settle, the content above it is all
  that moves, and the base fades with the page exactly as the page's own background
  always did, so the crossfade reads as it did — only with its bottom edge rendered
  (`ios/Henge/HengeApp.swift`).

### The install screen's figure names its phase, answers the hand, and its wheel never stops
- The icon beside the big percent was the stage's alone, so the rounds the restore repeats —
  writing and checking several times over, and the firmware, system files and last wait the
  Finish stage holds — all wore one icon per stage. It follows the restore's own step now:
  firmware, system files and the wait each have theirs, and every round of writing and
  checking shows its own as it goes (`ios/Henge/InstallView.swift`).
- The figure's symbol takes the pill icons' touch: it lifts and holds while the finger is
  down and bounces once at the lift, aesthetic only — a gesture and not a button, so the
  baseline with the percent stays put (`ios/Henge/InstallView.swift`).
- The steps list's turning wheel spun by the rotate effect's repeating, which stopped
  between every turn — a waiting wheel that keeps stopping reads as stuck. The turn is the
  view's own now, driven by the timeline, and it breathes: normal speed for two seconds,
  slowed (never stopped) for two more, back to normal, over and over. Each period turns
  exactly twice, so the loop's own seam is invisible (`ios/Henge/InstallView.swift`).

### The hero card's corner follows its own width again when the window resizes
- The hero card's top corner was decided in the body (`heroCardCorner`, off the window's
  bounds), so a Stage Manager window resized re-laid the picture inside out to the new
  width while the card kept the radius from the last body pass — the card's corner stopped
  being concentric with the picture's bezel. The card's top radius is read off its own
  drawn width as it lays out now (`deskCard(topInset:)`: the picture's corner plus the
  card's padding), so the two move together at any size
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`). `heroWidth` and
  `heroCardCorner` are gone — nothing decides the hero's radius outside the card itself.

### The keyboard's loupe holds its place, loses the pointer and the glass
- While text was typed the guest hides its cursor and parks it at the screen's corner, and
  the loupe followed that parked word — the picture jumped off to 0, 0, away from the field
  being typed in. The loupe now reads its centre once, where the pointer was when the
  keyboard came up, and stands still there for as long as the keyboard stays; between
  keyboards it keeps the centre at the pointer's place, so the next one opens where the
  pointer is (`ios/Henge/SessionView.swift`).
- The engine draws the guest's pointer into a region snapshot (`hv_pvg_metal_snapshot_region`),
  and the app has nowhere to say "hide it" to the guest, so the arrow sat in the loupe's
  piece of text. The region call takes a `with_cursor` flag now (through
  `henge_vm_snapshot_region` → `hv_vm_snapshot_region` → `hv_pvg_lite_snapshot_region` →
  `hv_pvg_metal_snapshot_region`), 0 leaves the pointer out, and the loupe reads it that way
  (`ios/Henge/Native/henge-vm.h`, `host/vm.h`, `devices/pvg_lite.h`, `devices/pvg_metal.m`,
  `ios/Henge/Theme.swift`).
- The loupe was a piece of glass around a picture: the thin material behind it and its
  padding are gone, and it wears the guest display's own outline instead — the same faint
  rim the screen itself has. It is a little smaller (0.42 of the screen across, was half)
  and is anchored to the bottom of the room the keyboard leaves, just above it, instead of
  floating mid-screen (`ios/Henge/SessionView.swift`).

### The display's rim stands down while the Mac fills the device
- The faint outline marking the display's edge drew whenever the display had rounded
  corners, including while the display filled the device screen — a line just inside the
  device's own edge, visible while the Mac sat idle. The layout now records whether the
  display is flush with the device's edges on every side (`Layout.fullBleed`) and the rim
  stands down there; a display pulled in from an edge (the upright window, the typing
  step-back, an iPad's insets) keeps it (`ios/Henge/SessionView.swift`).

### The preview's corner scale is decided once, from the display's own size
- The corner scale read `UIScreen.main.bounds` every time, and under Stage Manager those
  bounds are the window's, not the display's — resizing the window took the preview's corner
  radius with it. The scale now measures against `Device.displaySize`, the display's fixed
  coordinate space read once at the launch beside the corner radius itself
  (`ios/Henge/Hardware.swift`, `ios/Henge/Theme.swift`).

### The zoom lands on the session's black, and flies a beat quicker
- The zoom's last state was the app's page: the flying preview dissolved into a wash of
  `Desk.page`, and with the zoom landed but the session not yet open the screen sat on that
  page colour for a beat — the preview visibly gone, the app's background showing. The
  picture dissolves into the session's own black now (`Color.black` under the clip, timed
  to finish as the flight lands), so what the zoom leaves on screen is already the session
  it hands over to (`ios/Henge/HengeApp.swift`).
- The flight itself is quicker: 0.4 to 0.32 seconds, out and back (the close rides the same
  curve), with the waits that bookend it scaled to the new run
  (`ios/Henge/HengeApp.swift`).

### The preview's corners match the device's corner at the picture's own scale
- A preview's corner was scaled against the device's short side, but the Mac's picture is
  the screen on its side, so its width maps to the device's long side — the corner came out
  over rounded at every size. `PreviewBezel.corner(for:)` scales against the long side now
  (`ios/Henge/Theme.swift`).

### The waiting Touch Bar strip stands as tall as the Touch Bar itself
- The waiting strip ("Waiting for Guest Tools in order to display a Touch Bar") took its
  height from a hard-coded 2170 x 60 guess at the Mac's DFR, so where the guest's Touch Bar
  frame was taller it stood shorter than the bar that would replace it, and the shelf jumped
  as the real strip took its place. It now stands at the shape of the last strip the guest
  sent (`TouchBarRelay.lastStrip`, kept after the strip goes), falling back to the 2170 x 60
  guess only before a frame has ever been seen (`ios/Henge/TouchBar.swift`, and the typing
  loupe's room in `ios/Henge/SessionView.swift` takes the same shape).

### The waiting Touch Bar strip stands longer, and closes down behind the keyboard
- The waiting strip ("Waiting for Guest Tools in order to display a Touch Bar") stood for
  three seconds — too short to read its line — and it closed upward: its top edge held
  and the bottom rose to meet it, the way the strip would roll back up above the
  keyboard. It stands for five seconds now and closes downward — the bottom edge held
  and the top dropping to meet it — so the strip sinks back behind the keyboard
  (`ios/Henge/TouchBar.swift`).

### The minimized row shrinks with its outline and corners, the bezel sits inside its frame, and the page stays light while a Mac opens or closes
- The pressed minimized row's shrink still left its outline and corner radius behind: each row's
  own surface was a plain rectangle, with the card's rounded corners and hairline drawn outside
  the button, standing still. Only the top and bottom rows took the outer corners (through the
  list's clip), and the outline was one shared stroke round the list. Each row now draws its own
  share of the card — `UnevenRoundedRectangle` with the 22-point corner on the outer corners a
  row owns (both on a single row), square at the joins, with the pressed grey between the card
  and a hairline stroke — inside `MinimizedMacStyle`, so the whole minimized row shrinks with
  its outline and corners included, and the rows' separators and the outer clip are gone
  (`ios/Henge/HomeView.swift`).
- The black bezel was stroked centred on the picture's rim, so half of it covered the preview's
  edge and the hairline stroke at that rim ran through the middle of the band; the preview
  itself was still the full frame's size, and the part outside the frame ate the title's
  spacing. The bezel sits inside the frame now (`PreviewBezel.share` unchanged):
  `PreviewBezel.outerAspect(for:)` and `height(for:aspect:)` make the outer frame the screen
  plus the band on every side, the preview is scaled to the inner size and clipped to the inner
  corner (concentric with the outer, `corner(for:)` now the outer corner), and the hairline is
  a `strokeBorder` at the outer edge. The row's picture slot and the swap's row and hero targets
  take the new outer height, so the row title keeps its 8 points from the bezel's outer edge
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).
- The start's zoom faded the bezel away in its last quarter, so it disappeared while the
  picture was still scaling; the close played that backwards. The zoom now scales the frame for
  the *screen inside* to cover the display (`BootZoom` takes the band, inner corner and inner
  size's growth): the bezel stays at full strength through the whole zoom and is carried off
  the display's edges by the screen's own growth at the end, and the frame keeps the inner
  screen's corner concentric all the way (`ios/Henge/HengeApp.swift`).
- In light mode the page behind a closing session turned dark until the session cleared: the
  window's style was forced dark whenever a Mac ran, and the dynamic `Desk.page` followed it
  while the page faded back in under the shrinking picture. The window stays the appearance's
  own while a zoom is up (`bootZoom != nil`) and turns dark only while a full session is up, so
  the page stays light through the close (`ios/Henge/HengeApp.swift`).

### A swap across Mac shapes lands where the new hero is, and the whole minimized row shrinks on press
- Swapping a 16:9 Mac for one fitted to this screen (or back) broke the flight: the hero card
  took the incoming Mac's shape only as the flight started, 40 ms after the tap, inside the
  flight's own animation — so the page and the rows below it changed height mid-flight, the
  outgoing picture landed on a slot still measured against the old shape, the hero's size and
  the minimized row's place only settled at the landing, and everything jumped into place on
  the frame the flight was cleared. The card now takes the incoming Mac's shape on the tap
  frame itself (`mac`), so the page and the rows settle before the flight runs; the flight's
  landing rectangles are read again just before it starts (`rowTo` from the settled row,
  `heroTo` at the incoming Mac's aspect in `switchTo`), and the words still wait for the
  pictures to cover them (`heroWords`) (`ios/Henge/HomeView.swift`).
- A pressed minimized row scaled down its picture, words and pressed grey, but the card's
  surface behind every row was one shared background and stood still — so the original card
  was left showing round the shrunken row instead of the whole row giving way. Each row now
  brings its own `Desk.card` surface inside `MinimizedMacStyle`, with the pressed grey over
  it, so the entire minimized row shrinks and dims together; the rows' clip still rounds the
  first and last with the card, and the hairline edge is drawn outside it (`ios/Henge/HomeView.swift`).

### The Installing screen's title keeps its breath above the progress card
- The page title sat glued to the progress card in the installing screen: the card stood
  directly under `DeskTitle` with no gap, where the finished and failed cards keep 8 points
  under it. The progress card now takes the same 8 points above (`ios/Henge/InstallView.swift`).

### The accent blends as light, so blue to yellow no longer passes through green
- The accent mixed by hue, walking the short way round the wheel from one Mac's glow to the
  next's: blue to yellow came out green halfway through the swap — a colour on neither screen,
  worst in dark mode, where the accents are brightest. And a grey screen names no hue, so its
  accent answered hue 0 (red) and the blend set out from that red. `Desk.blend`, `blendGlow`
  mix the channels as light now (`mixed`), one lerp per channel, so any two accents cross
  through the neutral between them wherever they sit on the wheel, and the glow behind the
  hero does the same (`ios/Henge/Theme.swift`).
- The light accent's saturation was the dark one's 0.64 in a blend, so in light mode the blend
  ended paler than `Desk.accentLight` at rest and the accent changed a second time as it
  landed. The light form's saturation is 0.9 now (`accentLightHSB`), the same as the rest
  accent's own, so the landing changes nothing.

### The home page's small settle is kept for the start only, so the close does not jiggle its scroll
- The pages scaled from 0.96 (anchored at the bottom) as the session closed, and that scale
  moved the hero's slot under the shrinking picture — so the picture landed a hair off it, and
  the page's own scroll rode the scale for a jiggle in the middle of the animation. The page's
  settle now has its own flag (`pageScaled`): set with `pageHidden` as a start's preview flies
  out, released without animation as a close begins — while the page is still hidden — so the
  close fades in at full size, and the start still settles smaller
  (`ios/Henge/HengeApp.swift`).

### The app's page is a dark grey at all times, the zoom borrows it, and the session keeps black
- `Desk.page` was pitch black in dark mode, so the black bezel had no surface to read against.
  It is a dark grey (16) in dark mode now, at all times — and while the zoom flies it lightens to
  24, so the outside reads more against the bezel, back to 16 after (`ios/Henge/Theme.swift`).
- The zoom's backdrop was `Desk.card` (27), a grey of its own; it is the session's black
  now, so the picture hands over to the session and nothing stands between them
  (`ios/Henge/HengeApp.swift`).
- The session's own backdrop was `Desk.page` in portrait, which would have put that grey layer
  round the Mac upright: it is pitch black in every layout now
  (`ios/Henge/SessionView.swift`).

### The mini device's bezel, the portrait tool row, and the zoom's bezel and blur
- The bezel band is a little wider (`PreviewBezel.share`: 0.038 on iPad, 0.026 on iPhone),
  so the mini device reads as the device it frames, and it is stroked centred — half inside the
  picture's rim, half in the card's padding — with the outer edge concentric (the picture's
  corner plus half the band). The start's bezel (`BootZoom`) is the same centred stroke, holds
  through the zoom and fades only in its last quarter instead of emptying from the start.
- In light mode the zoom's picture no longer blurs into a grey smudge on the white page: the
  blur now applies in dark mode only, where the dark backdrop needs it
  (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).
- The portrait tool row is spaced wider (10 points) and takes the floating pill's divider before
  Shut down (`ios/Henge/SessionView.swift`).
- The Touch Bar shelf takes `zIndex(1)`, so it stays above the tool buttons while both cross the
  window as the keyboard opens.

### The zoom tool stays gone on a touch screen Mac while it closes
- `zoomAvailable` read the engine's pointer mode on every body evaluation. A Mac started
  with the touch screen has no zoom tools, but as it closed the engine stopped answering
  for its mode and the read fell back to the trackpad — so the zoom button came back into
  the row for a moment on its way out. The mode is now read once, the first time the Mac
  runs, and kept for the session (`zoomMode` in `ios/Henge/SessionView.swift`).

### The portrait Mac stays centred, its tools space and hide like the pill's
- With the keyboard up, the upright display always moved off centre and sat wherever the
  space above the keyboard left it. It now stays centred unless the keyboard and its bar
  would cover it — only then does it move up, to 8 points below the top safe edge, the same
  distance its sides keep (`ios/Henge/SessionView.swift`).
- The upright tools were spread across the width with even spacers. They now use the
  floating pill's spacing (`layout.touch.width < 440 ? 0 : 4`), a tight group under the Mac.
- Hiding the tools for the keyboard removed them from the tree, which drew them where they
  were — below a display that had already moved up — so they vanished instead of going
  behind it. They stay mounted and slide up 84 points behind the display, where the plate's
  cut-out hides them, and slide back down when the keyboard closes.

### A Mac that iBoot offers to reinstall after failed boots starts normally again
- After several failed boots in a row iBoot keeps the failure in the Mac's NVRAM and
  offers to reinstall macOS instead of booting it. A virtual Mac has no SMC (where
  real Apple Silicon keeps its boot-failure counter), so the record is in the
  guest's NVRAM inside `auxiliary.bin`, after Virtualization.framework's 16 KB
  header. The Mac's NVRAM is Apple's CHRP NVRAM ("nvram" or "2nvram", the one Apple
  Silicon Macs use; `IONVRAMCHRPHandler.cpp`, two 16 KB banks) or the v3 variable
  store ("3VVN", `IONVRAMV3Handler.cpp`, two 64 KB banks); both are looked for.
  *Clear Errors* under a Mac's Manage card (`hv_aux_clear_boot_failure()` in
  `host/diskgrow.c`, declared in `host/hvsparse.h`; `ios/Henge/Machines.swift`,
  `ios/Henge/MacSettingsView.swift`) clears the entries whose name holds both
  "boot" and "fail" (`boot-failure`, `boot-failure-reason`, …) in every bank: in
  CHRP NVRAM they are removed, the partitions compacted and zero-filled and
  adler32 recounted (the generation stays, so the bank in use stays the same); in
  the v3 store the active records are marked deleted, state 0x7F to 0x7C
  (`VAR_ADDED & VAR_DELETED & VAR_IN_DELETED_TRANSITION`), as the kernel deletes
  one. Nothing else in the NVRAM changes: `boot-args`, the boot volume and the
  rest stay, so no NVRAM reset is needed. The Mac must be shut down, and a saved
  Mac (instant resume) is dropped so the resumed RAM cannot write the record back.
  With no failed-boot record (or no store it knows) it says so and changes
  nothing (`tests/test_aux_nvram.c`).

### The bezel's corner is scaled from the display's, not from the bezel's outer edge
- The pictures' corner radii were already `Device.screenCornerRadius` — `_displayCornerRadius`,
  the display's own — scaled against the display's bounds (`PreviewBezel.corner(for:)`). But the
  black band, stroked on a rect expanded a band on every side, took its own corner from that
  wider rect: the radius was scaled to the bezel's outer edge and came out under-rounded
  against the display's. The band now takes the picture's corner plus its width, concentric
  with the display it frames (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).

### The start's zoom fills the screen seamlessly, the app's colour shows behind it, and the close runs it backwards
- The zoom's bezel was stroked inside the picture's clip and rode the scale all the way up, so
  the screen was filled with the bezel included and the picture was cut by it. The band is now
  outside the picture's edge and fades as the picture grows — there at the hero, gone by the
  time the picture fills the screen.
- The backdrop under the zoom was pure black, with no contrast against the black bezel: it is
  `Desk.card` now, so the app's own surface keeps a hint of its colour round the bezel.
- Closing a session now runs the start's zoom backwards: the Mac's saved picture takes the
  screen's place under the session, the session fades out over it, the picture shrinks back
  into the hero's slot while the page fades back in, and the session clears — no preview or
  Reduce Motion simply lets the session go, with the page always coming back
  (`ios/Henge/HengeApp.swift`).

### The corner radius is read once, the bezel sits outside the picture, and the hero card rounds only at its top
- `Device.screenCornerRadius` was read afresh every time and only answered while the app's
  scene was in front: with Control Centre open, or any other scene in front, it fell back to
  the device kind's usual radius and every corner went back to it. It is now decided once, on
  the first read the screen answers (or the first window scene), and kept for the launch
  (`ios/Henge/Hardware.swift`).
- The black bezel was stroked *inside* the picture's clip, so the band covered the picture's
  rim and the preview was cut off by its own outline. The band is now held a width outside
  the picture's edge (`padding(-band)` in `previewBezel`, `ios/Henge/Theme.swift`): the
  picture keeps its whole face and the frame sits round it.
- The hero card took the new corner on all four corners. Its top only now follows the picture
  (`deskCard(top:bottom:)` with `UnevenRoundedRectangle`); its bottom keeps the list card's
  own 30 points (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).

### The hoist check's default-on commit (`bd3376d`) is reverted
- `bd3376d` is reverted: `core/machine.c` sets `HV_HOIST_CHECK` only from the
  environment again, and the app's switch is back to the words it had before
  (`ios/Henge/EngineTuning.swift`). Its `defaultOn` stays false (`8f9e492`):
  the app writes every knob it shows on every apply, so that is what a Mac
  start gets, and the knob is off there. The hoisting code was not part of
  `bd3376d` and stays in `core/translate.c`, off (`c3de8d6`).
- A macOS 27 boot with the knob on still panics in the guest, unexplained:
  `HV_HOIST_CHECK=1` is not a supported setting for a 27 boot until the
  guest's panic says whether the hoisted test or its cold path is at fault.

### The device-tree fixup waits for iBoot to finalize before moving the tree, and the length it publishes is 32 bits
- iBoot writes `boot_args` (naming the tree) before it finalizes the tree, and its
  template still carries references into its own configuration (`syscfg/...`,
  `macaddr/...,syscfg/...` — `/chosen`'s `mac-address-ethernet0`, the root's
  `config-number` and `region-info`) that iBoot later resolves by writing into the
  tree. The root's `rom` insert (44 bytes, added in `366ddf9`), and a slot grown for
  a longer value, moved every byte after the root's properties (`/chosen` included)
  under iBoot's own references: iBoot then wrote the resolved value at where the
  property was before the move, over the bytes that had shifted there — the
  AppleImage4 "non-sensical crypto hash method" panic (the guest's
  `/chosen/crypto-hash-method` corrupted) and the iBootStage1 reset loop that
  followed (`host/dt_fixup.c`). `adt_unresolved()` checks the tree for a `syscfg/`
  reference: while one is left, the pass only patches values in place (a short slot
  is cut, nothing is inserted and no slot grows); once iBoot has resolved them and
  the tree has stood settled for 20 ms (its placeholder writes are done too),
  `patch_final` grows the slot and inserts the ROM and the display identity keys.
  The holding pass (`hv_dt_fixup_tree`) grows a slot only on a tree with none left.
- `boot_args`' `deviceTreeLength` is a `uint32_t` at +104, with `CommandLine` right
  behind it at +108 (XNU's `pexpert/arm64/boot.h`). `patch_final` read and wrote
  eight bytes there: the published length was unreadable whenever `CommandLine` held
  anything, and writing the grown length zeroed `CommandLine`'s first four
  characters (a boot's `boot-args`). It now reads and writes the 32-bit field and
  re-publishes the tree's length every poll while the fixup stands, so a length
  iBoot wrote from before the move is put right again.
- `tests/test_dt_fixup.c`: a tree with an unresolved `syscfg/` reference keeps its
  short serial cut and gains no ROM until the reference is resolved, then the slot
  grows and the root gains `rom`; a boot_args copy's uint32 length is republished
  after the ROM insert while `CommandLine`'s first four bytes stay untouched.
  `test_dt_fixup` passes (clang, all checks).

### A plan that came back is kept for one turn-over, not for the whole boot
- A plan's "came back" mark (`used`, set by a replay or a promotion) was never cleared, so after
  the first turn-over nearly everything in the arena was marked and making room went back to
  dropping by record order — which is the order the code cache's ring evicts by too. A field log
  (2026-12-15, macOS 27 setup) had 819K plans evicted in 11 minutes with 48% of them replayed
  from the spill afterwards.
- `make_room_locked` now spends the marks in the compaction that honours them: the next
  turn-over's first pass drops what nothing asked for since the last one, and the plans asked
  for in that window are kept ahead of it. A mark read from the file (record byte 37) is
  honoured by the boot's first turn-over, as before (`core/trans_cache.c`, `core/trans_cache.h`).
- `tests/test_trans_cache.c` covers a plan that came back before a turn-over being kept through
  it, its mark being spent there, and the plan going first in the next turn-over.

### The waiting Touch Bar strip says its piece, and the loupe leaves it the room
- With the Touch Bar on and no Guest Tools yet, the waiting strip ("Waiting for Guest Tools in
  order to display a Touch Bar") marked itself shown the moment it first appeared — before it
  was ever drawn — and the session drew the shelf again a frame later (the keyboard's own inset
  rising, the loupe's picture), which took the strip away at once, so the notice never showed.
  It is now marked shown when its five seconds are over and it has closed, so it stands over
  the keyboard for its five seconds and closes downward once a boot
  (`ios/Henge/TouchBar.swift`).
- The Touch Bar shelf also stands over the typing loupe now, and the loupe centres in the room
  left above the keyboard and the strip (`loupeRoom`), so the bigger loupe no longer covered
  the strip's place or the waiting strip's (`ios/Henge/SessionView.swift`,
  `ios/Henge/TouchBar.swift`).

### The typing loupe is big and centred, its picture is a whole frame, and the keyboard takes no fingers
- The keyboard's zoom popup (the typing loupe) was a 220-point tile in the screen's corner with a
  hairline ring in its middle, and its picture flickered where the Mac's picture moved: the crop
  read the display's memory from the CPU while the guest's GPU was drawing the next frame into
  it, so a frame caught half drawn tore across the loupe. The loupe is now half the screen
  across, centred in the part of the screen the keyboard leaves (so the whole of it stays above
  the keyboard), with no ring, and its picture is drawn by the GPU on the display's own queue
  after the frames already committed (`hv_pvg_metal_snapshot_region`), sampled with the linear
  filter, and only taken again when the guest draws a new frame or the pointer moves
  (`ios/Henge/SessionView.swift`, `devices/pvg_metal.m`).
- While the keyboard was up the screen still took fingers: a touch resting on the screen moved
  the Mac's pointer, and the loupe followed it about. The touch surface and the trackpad now
  take no touches while typing — one already down is lifted in the guest — so the Mac ignores
  touch until the iOS keyboard goes (`ios/Henge/NativeTouchSurface.swift`,
  `ios/Henge/Trackpad.swift`, `ios/Henge/SessionView.swift`).

### Every tab title sits a little further down alike, and the iPhone's pill floats over its pages
- The tab pages' titles now all share `Desk.pageTop` 8 points further from the top: 40
  below the safe area on a phone, and the pill's clearance plus 40 on an iPad, so Home,
  Install and Settings stand at one height, slightly more distant than before
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).
- The Details sheet took `Desk.contentTop(pushed: true)` for its title: on an iPad that is the
  78 points a pushed tab page keeps under the pill, but a sheet has no pill over it, only its
  own Done bar — so the title sat well below the bar. A sheet now takes `Desk.sheetTop`: 16
  points below its bar on an iPad and 8 on a phone (`ios/Henge/Theme.swift`,
  `ios/Henge/SessionView.swift`).
- On an iPhone the tab pill sat in a row below the pages, so the thin material only blurred
  the page's flat colour behind it and no view showed through, while on an iPad it floats
  over the pages. It is now a bottom safe-area inset over the pages on iPhone too: content
  scrolls beneath the pill and the material shows it through, as on iPad, while the inset
  keeps the scroll's end clear above the pill (`ios/Henge/HengeApp.swift`).

### The Mac's display wears the device's own corners, and the keyboard keeps them
- The session's Mac view was clipped square edge to edge and only rounded by a fixed 15
  points when pulled in — so opening the keyboard scaled the display down from a square
  picture to a rounded one. Its corner is now `Device.screenCornerRadius` at rest — the
  device's own round corners, exactly — and stays concentric with the device border when it
  is pulled in or stepped back, so the keyboard's animation starts from the device's
  corners (`ios/Henge/SessionView.swift`).

### A Mac's picture wears the device's corners, inside and out, and the hero card follows
- The preview outline rounded only its outside: the picture was clipped to a fixed 18 points and
  the black band was stroked inside it, so the band's inner edge was nearly square. Every
  picture — the hero, a row's thumbnail, the copy that flies between them — is now clipped to
  `PreviewShape`, a rounded rectangle whose corner is the device screen's own scaled to the
  picture's width (`PreviewBezel.corner(for:)`: the screen's radius over the device's shorter
  side), so the band follows evenly on both its edges. The start's zoom begins on that same
  corner (`BootZoom` in `ios/Henge/HengeApp.swift`).
- The hero card's corner now matches the picture it holds: the picture's corner plus the card's
  14 points of padding, so the two stay concentric. The top card only; the rows keep theirs
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).

### A press on a pill rises the bar at once again
- A still finger on a pill did not rise the bar, and then it did after about a second:
  the bar's own simultaneous gesture waited on the buttons before it heard the hand —
  and with a `SpatialTapGesture` beside it, a second. Each pill's `TabPillButtonStyle`
  now hands its press to the bar the moment it lands (the button knows it at once, as the
  minimized rows do), so the rise no longer waits on the bar's gesture; that gesture
  still carries drags across the bar and lifts on its own padding. The pill's symbol
  bounce and the click reset count from the same press (`ios/Henge/HengeApp.swift`).

### Every page's title stands a little further from the top
- Every page's title (Home, Install, Settings, and the pushed pages: a Mac's settings, Engine
  settings, Keyboard, and the session's Details) started 24 points from the top (32 below
  the pill's clearance on iPad, 8 below the bar for a pushed page on a phone) and read
  close to it. The gap is 32 points now (40 below the pill's clearance, 16 below the bar for
  a pushed page on a phone), and the JIT walkthrough's pages start 16 below the sheet's top
  instead of 8 (`ios/Henge/Theme.swift`, `ios/Henge/JIT/JITSetupView.swift`).

### A tab switch's page arrives on a spring with no bounce
- The tab switch's entrance sprang with `DeskMotion.appear`, whose bounce carried the
  page's `scaleEffect` (0.98 → 1, anchored at the top) a few points past its own bounds —
  the window's lower edge cut off the bottom of the incoming page for a moment. The page
  and its title's blur (`DeskTitleBlur(active:)`) now share `DeskMotion.arrive`, a spring
  with no bounce, so they still resolve together and nothing overshoots the page
  (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`).

### The Install screen says "Golden Gate", drops its sub-line, and settles without a bounce
- The progress screen's first line ("macOS Sequoia 15.6.1 on this iPhone. Keep Henge
  open.") is gone: the page's title already says "Installing", and the screen is the
  clock, the steps and the bar (`ios/Henge/InstallView.swift`).
- macOS 27 is Golden Gate in the list: `MacOSRelease.name(forVersion:)` names 27 versions
  "macOS Golden Gate 27.2", and the bundled 27.2 release is renamed to match
  (`ios/Henge/Installer.swift`).
- The cards' settle sprang with `DeskMotion.appear`, whose bounce carried the scale past
  the card's own size — the page clipped the overshoot for a moment, the same cut the
  slide gave. It now settles on `DeskMotion.glide` (a plain ease-out, no overshoot).

### On iPhone, the pages fade into the pill's row instead of being cut at it
- On iPad the pages scroll under the pill through a fade, and on iPhone the ScrollView's
  bottom edge cut the page off at a straight line just above the pill's row — the page
  read as missing, not as content under the controls. The iPhone now has the same edge
  at the bottom (`bottomEdge` in `ios/Henge/HengeApp.swift`): the page's own colour at
  80% at the very bottom, fading up to nothing, and it fades away with the page while a
  session opens.

### The JIT screen's wheel and lines show again
- `JITStatusOverlay` showed its wash with nothing on it: the reveal was two flags a task
  stepped through (`shown`, then `present` after a wait), and the wait was cancelled the
  moment the view was rebuilt for its own first flag — the screen appearing — so `present`
  was never set and the wheel and lines stayed at zero opacity. The reveal is now one
  progress the body reads (0 hidden, 1 standing) and the opacity and content scale are the
  animatable properties, so they run to their new values with no task to outlive
  (`ios/Henge/Theme.swift`).

### The pill bar's window has a smallest size, and the bar sits two points lower
- A window on an iPad (Stage Manager's, or a Mac's) could be made narrower than the
  three pills clear the page's own buttons at — the back button, the window's controls —
  and the bar overlapped them. The app's window now keeps a minimum of 636 × 600 points
  (`sizeRestrictions` in `ios/Henge/HengeApp.swift`); a phone's window is the device's
  own and is left alone.
- The pill bar drew a hair above the page's back button and the window's controls beside
  it: the bar now sits two points lower, level with them.

### The desk pill bar's highlight shows again
- The highlight slab was drawn *behind* the bar's thin material: once the pills were padded
  into the capsule, the material's background came before the slab's, and a background
  applied later sits further back — so the material covered the slab, and only the accent
  words through the mask were seen. The slab's background now goes on first and the
  material's after it, so the material is behind the highlight
  (`ios/Henge/HengeApp.swift`, `TabPill`).

### The Install page's cards settle into place as they change
- Pressing Install cut the whole page over in one frame: the choosing card was gone and the
  install screen, with its steps, was simply there. Each card now settles into its place as
  the one before gives way — the choosing card fades out and the next fades and scales into
  place on the page's own spring (`DeskMotion.appear`), a fade alone under Reduce Motion
  (`AnyTransition.deskRise` in `ios/Henge/Theme.swift`). The checking, progress, done and
  failed cards take the same settle (`ios/Henge/InstallView.swift`).
- The settle is a small scale about the card's centre, not a slide: the offset from below
  drew the card 16 points past the bottom of the place it was given, where the page clipped
  it, so the bottom of the screen was missing for a moment — and from above did the same to
  its top. Drawn smaller, the card stays inside its place on every side.

### With the Touch Bar on and no Guest Tools yet, the strip says so once a boot
- The Touch Bar strip only ever drew a frame the guest helper sent, so a Mac without Henge
  Helper (or with an old one) showed nothing at all. Now, with the switch on and no strip
  yet, the strip's own place above the keyboard shows once a boot for five seconds: black
  like the Touch Bar, an info sign and the grey line "Waiting for Guest Tools in order to
  display a Touch Bar". After the five seconds the line leaves by the page titles' blur
  swap (`deskTitle`) while the strip closes downward from its top edge; when the guest starts
  sending a real strip it takes its place, the notice not shown again that boot
  (`ios/Henge/TouchBar.swift`, `ios/Henge/SessionView.swift`).

### The Mac's own Touch Bar, streamed by the helper over the keyboard (off by default)
- Settings › Keyboard has a new switch, off by default: **Show the Touch Bar above the
  keyboard**. With it on and a Mac running, Henge Helper turns on macOS's built-in Touch Bar
  simulator — the DFR display the system draws its Touch Bar into for a Mac without the
  hardware, the one Xcode's Touch Bar window shows — and streams the strip to Henge as JPEG
  (`SLSDFRDisplayStreamCreate` and DFRFoundation's status and event calls, found by `dlsym`).
  What is drawn is the system's Touch Bar: the Control Strip and the focused app's items.
  Nothing of the hardware is emulated, so every Mac model has one, whatever it reports as.
  The strip sits just above the on-screen keyboard while it is up, and its touches go back
  into the Mac as the DFR display's own clicks. The Mac may ask to allow Henge Helper under
  Privacy & Security › Accessibility, and its helper has to be the new one
  (`tools/henge-agent.m`, `host/share.c`, `host/share.h`, `ios/Henge/TouchBar.swift`,
  `ios/Henge/SessionView.swift`, `ios/Henge/SettingsView.swift`,
  `ios/Henge/Native/henge-vm.h`, `ios/Henge/Native/henge-vm.c`).
- The exchange is over the share server: `GET /.henge/touchbar?since=N` long-polls for the
  switch and the device's touches, `POST /.henge/touchbar/frame?w=&h=` carries the strip the
  helper encoded. `tests/test_share.c` covers the switch, the frame taken once, the touch
  handed over by the poll and both dropped when the switch goes off: 52 checks, 0 failures.

### Translating the same block again is cheap, and the cache gets cheaper as it warms
- A plan the spill file handed back was placed, counted, and dropped from the arena for ever: the
  next lookup of those bytes was a walk of the ring, a hash, a parse and a copy again. A spill hit now
  goes back into the arena as well (`hv_trans_cache_promote`), marked as one that came back, so the
  hot set of a session collects in the 256 MB the replay path reads first instead of staying scattered
  through the ring. It is not promoted twice under one key.
- A lookup hashes the block's guest bytes once instead of up to four times: it asks the arena and the
  spill, each by exact key and by content, and all four hashed the same bytes. The hash is memoized for
  the length of one lookup, armed only by the replay path (a caller that hashes, rewrites its buffer and
  hashes again is never handed an old value), and it is computed eight bytes a round instead of one --
  a byte at a time was a serial chain of 512 multiply-and-xor rounds for an ordinary block. The format
  is version 6, since the hash values differ from any earlier build's.
- The content-addressed half of the index is per guest page, not per virtual address: the guest runs a
  page's code in address order, so the block after this one is almost always in the same one-probe run
  (`HV_TC_PAGE_PROBES`), instead of a second unrelated walk of the table.
- Each entry in the file keeps the one bit of the boot's bookkeeping that matters: whether anything
  replayed it in the boot that wrote the file (record byte 37, read back into `used`). A cache loaded from
  a file was dropped by insertion order at the warm boot's first eviction -- the first boot's first plans,
  which are the ones a boot runs first -- because at that moment nothing had been replayed yet and the
  half-full rule was the only thing keeping the rest.
- The cold-boot gate that records only while the arena is under half full now applies once the arena is
  warm, from a loaded file or from the first time making room drops anything: a boot with no file to
  start from has nothing worth defending, and it was leaving half of a 256 MB arena unused on exactly
  the boot every boot after it reads. The first boot fills its file; from a file or the first eviction
  the old rule holds.
- This does not raise the arena cap, change what compression would cost, or make the kernel's plans
  survive another boot's slide. Covered in `tests/test_trans_cache.c`; the interval stats line now says
  `promoted/s`.

### The typing loupe is sharp, the zoom tools belong to the pad, and mouse scrolling stays in place
- The keyboard's zoom popup (the typing loupe) cropped the zoom map's 224-wide snapshot of
  the whole screen down to a 60-pixel piece and stretched that across the popup, so what
  was typed was a blur. The engine now takes a snapshot of the region the loupe shows
  (`hv_pvg_metal_snapshot_region` / `henge_vm_snapshot_region`), sampled at the size the
  loupe draws it at the screen's own scale, so text is sharp (`devices/pvg_metal.m`,
  `ios/Henge/Theme.swift`, `ios/Henge/SessionView.swift`).
- The zoom tools in the session's controls are offered only while the session's Mac has
  the Magic Trackpad 2 pointer; a touch-screen Mac hides them, since the zoom follows the
  trackpad's pointer (`ios/Henge/SessionView.swift`).
- Scrolling with a physical mouse while The Mac's Pointer is Touch screen sent its wheel
  to a device that did not own the cursor (the port-3 pointer, or the touch screen face at
  a stale or centre place), which made the pointer jump around instead of scrolling where
  it was. A vertical wheel notch now rides the touch screen's own absolute-mouse face
  (`hv_xhci_scroll_at`) at the place the guest's pointer already has — read from its
  display page — so the Mac scrolls under the pointer and the pointer stays put; the
  "Two-finger gesture" hardware scrolling mode falls back to wheel notches on a touch
  screen too, since its finger pairs would be read as touches (`devices/xhci.c`,
  `host/vm.c`, `ios/Henge/Hardware.swift`).

### The row of keys above the keyboard is gone
- The session's on-screen keyboard carried a row of the Mac's own keys above it — esc, tab,
  ⌃, ⌥, ⌘, the four arrows and a hide-keyboard button — as its input accessory, beside
  iPadOS's own shortcut bar. Both are gone: nothing of Henge's sits above the keyboard now.
  iPadOS's hide key still stops the typing, and the session's controls still do too
  (`ios/Henge/Input.swift`).

### "Mac is starting" and the error veil scale with the guest display
- The session's boot and error veils were laid out against the whole window, so turning
  the device or opening the keyboard left them at the wrong size and, with the keyboard
  up in portrait, behind it — the guest picture moves up and is drawn with the same
  content fixed at the window's middle. `StatusOverlay` now takes the guest display's
  rectangle (`contentFrame` in `ios/Henge/Theme.swift`) and centres the wheel, the sign,
  the lines and the buttons on it, scaled by the display's width against the window's;
  `bootVeil` in `ios/Henge/SessionView.swift` passes `layout.screen`, which follows every
  layout change — rotation, the keyboard's step back, the zoom.

### The start's zoom keeps the device's outline sharp and lands on the screen's own corners
- Starting a Mac blurred and blacked out the whole flying preview, bezel and all, and the
  corner was a fixed 18 points that the scale multiplied up. Now only the picture (the Mac's
  screen) blurs and fades to black; the bezel sits over it, outside the blur, and stays a
  sharp outline around the fading picture all the way up. The scale and the clip corner are
  one animatable progress (`BootZoom`): the corner travels from the hero's 18 points to the
  host screen's own radius (`Device.screenCornerRadius`, read from the screen), laid out in
  the picture's pre-scale points so the rendered corner is exact, so the zoom ends exactly
  on the device's screen silhouette (`ios/Henge/HengeApp.swift`, `ios/Henge/Hardware.swift`).

### The pill bar rises anywhere on it, its accent shows only under the highlight, and its icons bounce
- A press on the bar's own surface — its padding, off the pills — neither rose the bar
  nor answered a tap: the gestures sat on the unpadded row, inside the padding and the
  capsule, so the bar's own surface was outside what they could see. The paddings now sit
  inside the capsule, the gestures and the `Capsule()` content shape cover the whole
  padded bar, and the pills, the highlight and the drag are measured in that one space.
- The chosen pill's accent stayed on its words until the tab switched, wherever the
  highlight was: the labels are now always dim ink, and an accent copy of each pill is
  drawn over them masked to the highlight's own capsule — so the words take the accent
  as the slab covers them and lose it as the slab leaves. The slab's colour rides the
  swap's blend as before. (`ios/Henge/HengeApp.swift`, `TabPill`.)
- A finger landing on a pill now bounces that pill's symbol once (`symbolEffect`), the
  same answer the bar's rise gives, and nothing under Reduce Motion.

### Install versions are name and size only, and engine knobs say their purpose and carry an undo
- The Install list's version rows carried a description under each version that said what the
  device runs measured (test data, not what the row is for): the rows now show the name and
  the download's size only, and `MacOSRelease` no longer carries a note
  (`ios/Henge/InstallView.swift`, `ios/Henge/Installer.swift`).
- Engine settings' Notes card is gone, with the two notes it listed (`EngineNote`,
  `EngineNoteView` and the page pushed for them): every knob's description now says only
  what the knob does, with no measurements or history in it. A knob that is not at its
  default shows an undo button left of its switch or picker, which puts that knob back to
  the engine's default (`ios/Henge/EngineSettingsView.swift`,
  `ios/Henge/EngineTuning.swift`, `ios/Henge/SettingsView.swift`).

### The Install list ends with Apple's newest, read from its catalog
- The versions offered were only the builds in the app, so a version Apple published after a
  build (27.3, 26C62) was not listed until another app update. The Install page now asks
  Apple's catalog (`mesu.apple.com`, `com_apple_macOSIPSW.xml`) for the newest restore
  image a virtual Mac takes (`VirtualMac2,1`), and lists its version, build and URL after
  the builds in the app — with the image's size from its own Content-Length (a HEAD
  request), so the space check and the progress bar know it before any of it is downloaded.
  A build already listed, or the same version, is not shown twice; a catalog that cannot
  be reached leaves the list as it was; and the hardcoded 27.2 no longer calls itself the
  newest (`ios/Henge/Installer.swift`, `ios/Henge/InstallView.swift`).

### A minimized Mac's press covers its whole cell, background included
- The pressed row's feedback — its shrink and its drop — carried only what was drawn on
  it (the picture, the words, the chevron), while the white card behind every row stood
  still: the press read as the content floating off the card. The row now brings the
  pressed grey itself — `Desk.raised` at 0.8, under its words and picture, the grey the
  trackpad keys take — over its whole cell, padding and all, so the shrink and the drop
  take the background with them. The rows' card is clipped to its corners so the top and
  bottom rows round with it (`ios/Henge/HomeView.swift`).

### Progress bars glide, the install figures roll, and the JIT screen scales in and out
- `DeskBar` now eases its fill to a new fraction (0.3 s ease-out, none under Reduce Motion),
  so the Install, Storage and backup bars glide instead of jumping. On the Install page the
  big percent and the step/time line under it roll to their new value, the current stage's
  own symbol sits to the left of the percent at the percent's own size, and the Steps list's
  spinner and tick are one symbol whose name changes, so they swap by the symbol replace.
  The disk size on the new-Mac card is a segmented row like the Resolution picker
  (`ios/Henge/Theme.swift`, `ios/Henge/InstallView.swift`).
- The JIT screen (`JITStatusOverlay`): its content — the wheel and the lines — scales up as
  it arrives and back down as it leaves, while the wash only fades so it stays full-screen
  the whole time; a status that changes as the work moves on, "Waiting for the helper to
  attach…" included, swaps by the page titles' blur (`DeskTitleBlur`) instead of cutting
  (`ios/Henge/Theme.swift`, `ios/Henge/HengeApp.swift`, `ios/Henge/JIT/JITSetupView.swift`).

### An imported IPSW can be deleted, with the same trash as a download
- The imported image's row in the Install list had no trash beside it, so the file (15-25 GB
  in `Restore images`) could only be removed by deleting Henge or reaching it in Files. The
  row carries the same trash as a downloaded version now, and Delete Image in its menu: it
  removes `imported.ipsw` (and any part of one) from storage and forgets the name. An image
  deleted while it was the chosen version hands the selection back to the recommended one, so
  the Install button does not try to download it from the picked file that is no longer there
  (`ios/Henge/InstallView.swift`).

### The swapped picture lands in its own row, and the placeholder greys read as slots
- A swap's outgoing picture (the hero's) landed in the row of the Mac pressed — the row
  the swap turns into the hero — rather than in the row born for it at the tap: the
  rows change places at the tap (`listLead`). `SwitchFlight` now carries the four rects
  it means — `heroFrom`, `heroTo`, `rowFrom`, `rowTo` — and `rowTo` takes the born
  row's own measure from the tap's layout (`RowSwitchFrameKey`), before the flight
  starts 40 ms in. The hero slot the incoming picture lands in takes the incoming Mac's
  own height (`other.aspect`), not the leaving Mac's shape. The press scale still
  never feeds a target (the width check keeps the full-size rect)
  (`ios/Henge/HomeView.swift`).
- Both empty preview slots — the hero's and the row's — read stronger: `Desk.raised`
  at 0.75 and full strength where they were 0.5 and 0.75, which was barely visible
  (`ios/Henge/HomeView.swift`).

### The Home preview wears the device's own black bezel
- The hero picture of the Mac sat on the card with only the hairline edge round it. It now
  carries a black bezel inside its rim, as the screen of the device this page is on does:
  three per cent of the picture's width on an iPad and two on an iPhone, so the tablet's
  border reads heavier than the phone's, as the hardware's does. The band is measured by the
  picture's own width, so the hero, a row thumbnail and the picture flying between them wear
  the same frame, and the start's flying copy carries it too and blurs with it
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).

### An imported IPSW is named by the macOS version it carries
- The Install list called an imported image by its file name ("UniversalMac_15.6.1_24G90_Restore"),
  not what it holds. The row now reads the macOS name for the version in the image's own
  manifest ("macOS Sequoia 15.6.1", as the downloaded images are named), and the note
  carries its build ("Imported from a file on this device (build 24G90)"). The version and
  build come from the image's Restore.plist, or its BuildManifest.plist where that is not
  there, read in the app: the zip's directory gives the entry (zip64's sizes and offset
  included, for a file past 4 GB), its bytes are unpacked with the system's zlib, and the
  plist is the one the restore will read. A manifest that cannot be read keeps the file's
  name (`ios/Henge/Installer.swift`, `ios/Henge/InstallView.swift`).

### A tree iBoot grows at finalize keeps being patched, and every copy stays tracked
- The held final tree was walked with the length `boot_args` published when it was
  held plus the zero slack after it. iBoot finalizes the tree later, and resolving one
  of its syscfg references can make it longer (Sonoma's `serial-number` goes from a
  29-byte reference to 64 bytes of serial area). The bytes past the old length are
  tree data then, so `slack_after` counted no slack, the walk with the old bound failed,
  and `patch_final` returned 0 on every poll after that: the eight-character serial and
  the bytes behind it, ending in `target-type`, are what the kernel took.
  `patch_final` now walks the tree fresh (1 MB window), follows the length field
  `boot_args` carries now, and counts growth slack from the tree's real end
  (`host/dt_fixup.c`).
- Every `boot_args` copy is scanned each pass, not only the first that parses, so a
  later `boot_args` naming another tree is patched and tracked too. Up to 64 ADT and
  FDT copies are tracked (was 8), the oldest dropped when full; a new ADT root inside
  an older tracked copy's span is no longer skipped, and the property anchor's 64-hit
  cap is raised to 4096.
- `tests/test_dt_fixup.c`: a held tree whose `serial-number` is rewritten from 32 to
  64 bytes at finalize, longer than `boot_args` published, is walked and repaired on
  the next poll; ten tree copies are tracked and the tenth is repaired right after its
  finalize write. `test_dt_fixup` passes.

### Building a surface off the frame path no longer brings a let-go surface back
- `HV_PVG_PRESENT_ASYNC` is off again by default (engine and Settings > Performance >
  Engine settings): it is the surface option that kept macOS 14 in a bootloop and sent
  macOS 27 to Recovery. The build runs on its own queue, and its insert into the `surfaces`
  table did not check that the guest still had the mapping: an unmap that happened while
  the surface was building only removed its pending key, and the build then inserted the
  dead surface under the mapping id anyway. When the guest gave that id to a new surface,
  the old surface (its pages and its size) is what drew and showed, so the GPU wrote over
  guest pages the Mac had already freed (`devices/pvg_metal.m`).
- Each deferral now carries a token in `surface_pending`; an unmap, or a later deferral of
  the same id, drops it, and a build whose token is gone is dropped instead of inserted.
  When the mapping is still the one the guest is showing, the swap is applied as the build
  lands (`showOnLayer:`) rather than `screenChanged` doing nothing before the first frame
  has a texture. The pool, its counters and the complaint list are locked (the build queue
  and the worker both touch them), the build queue is drained before teardown clears the
  tables, and the build runs in `@try` like the worker's. The surface pool and the 50 ms
  page check are unchanged and stay on.
- Turn `HV_PVG_PRESENT_ASYNC=1` on to try it; it still has not booted a Mac here. A second
  run (0.3.5 (101) 67c39121f99e, macOS 27.3, iPad16,3, 2026-12-16) crashed the guest 71 s
  into the session, right as the first surfaces were built and drawn with the knob on:
  the same deterministic `opendirectoryd` kernel data abort through
  `IOCryptoAcceleratorFamily`/`AppleS8000AES` as the earlier run's panic (same pc and
  fault address), 2 bytes past a 128-byte `kalloc.type.var2.128` element. The guest
  restarted and a second boot was stopped by hand before it answered the question. How
  the knob reaches that panic is not known — the token check above holds the specific
  insert race it was written for — so the knob stays off by default and a fix is not
  attempted without a profile of the crashing window.

### Portrait typing keeps the picture centred, and the typing loupe stays live
- In portrait, the Mac picture no longer sticks to the top while the keyboard is up:
  it stays centred in the space left above the keyboard, moving up only as far as it
  needs to avoid being covered.
- The typing loupe stays in landscape now; in portrait the picture already fills the
  width, so it says nothing new. Its visibility now reads the current layout, so a Mac
  started in portrait shows the loupe only after the turn to landscape. In landscape it
  refreshes on every tick instead of a frozen frame, so the text being typed shows live.
- A cold boot puts the Mac's pointer at the bottom centre, where the login password
  field sits, so the typing loupe opens on that field.

### Only the tree `boot_args` names may grow, and only into zero slack
- Every device-tree copy the pass patched could move its tail: a value too long for its slot (a short serial, a longer product name) took room from the 64 bytes behind the tree. Those copies are the ones iBoot is still building in iBootStage1, so iBoot could walk a tree whose tail had moved under it. Now only the tree `boot_args` names may grow -- the one iBoot has finished -- and a value that does not fit anywhere else is cut to a NUL-terminated prefix where the property is a string, or left as the firmware wrote it.
- The growth measured its slack from 64 bytes into the buffer, so the first 64 bytes past a tree were never checked. It now counts from the tree's own end, so a byte that belongs to another structure stops the growth instead of being overwritten. `room_after` and `slack_after` both start at zero.
- `HV_DT_FIXUP=0` (or `off`) turns the whole tree pass off for a boot (the log says so), so a guest that still stops with the pass off shows the fault is not in the tree. The default stays on.
- `tests/test_dt_fixup.c` gains a check that a short slot behind a non-zero byte keeps its size and takes a cut prefix, and that the same slot grows when the slack is all zero.

### The keyboard no longer drags the picture down with it, and the overlay buttons stay put
- Opening the on-screen keyboard no longer moves the Mac picture into a row below the
  controls, and no longer reveals the overlay buttons: they keep whatever shown or
  hidden state they had, and stay hidden while typing, the way the portrait tool row
  does. The picture stays centred at 0.95 of its size, with the keyboard and the
  controls layered over it.
- The picture's outline now follows its corners: a full screen (nothing scaled
  down) has no outline, and a scaled or rounded one keeps its hairline.

### The picture steps back less while typing, and its corners follow the device
- With the on-screen keyboard up in landscape, the Mac picture now steps back to 0.95 of
  its size, not 0.9 (`SessionView`'s landscape layout): it stays bigger under the
  controls.
- The picture keeps the rounded corners it wears upright, and they scale with it. The
  corner is now one value in `Layout`, shared by the picture's clip, its hairline and
  the portrait tool row's cut-out, so the three can never disagree. Edge to edge it stays
  square, as before. Pulled in from the edge — the typing step-back, or the turn from
  landscape to portrait — the corner is concentric with the device border: the host
  corner (the 15 pt of the upright picture) less the pull-in past the strip the picture
  must stay out of, at least that pull-in itself.

### What is being typed shows big while the keyboard is up
- While the on-screen keyboard is up, the corner popup that showed the zoom map now shows
  a magnified piece of the Mac's screen around its pointer instead, so the text in the
  field can be read while typing (`SessionView`'s typing loupe). It takes the popup's own
  shape and place, is fed by the same small screen snapshot the map uses, and goes away
  when the keyboard goes away. Zooming in hides it: there the whole screen is already big,
  and the map takes the corner back.
- The piece is centred on the Mac's pointer, held inside the screen's edges, so the caret
  stays in the picture at a corner too. It is the pointer that is shown, not the text
  caret: Henge does not know where the caret is, only where the pointer is, so after a
  click the pointer must be moved into the field for the loupe to look at what is typed.

### The account hook no longer trusts a stale process offset, and reshaped kernels match more carefully
- The process-name offset found by the first routed caller was cached for the whole boot and never re-checked. A first scan over the wrong buffer (or a short read) then misrouted every later caller, `akd` included, until the machine restarted. The hook now checks the cached offset against each caller's own name fields, forgets it when they do not fit, and scans the caller again; it also requires the process it reads to be a kernel address. The relaxed matcher for a reshaped handler now refuses a `vmm-present` pair when a later `ADRP x0` in the same window builds a different key, so the string name from earlier code in the window cannot claim the site.
- `HV_LEGACY_VMM=0` turns the hook off for a boot (the log says so), for the one-knob test of a guest that stops with it on. The default stays on.
- `tests/test_legacy_vmm.c`: 174 checks, 0 failures; `host/legacy_vmm.c` compiles clean with gcc. No guest was booted here (no macOS toolchain in this environment), so the next step is a Sonoma boot with the hook on and with `HV_LEGACY_VMM=0`.

### Account compatibility follows the Mac through macOS updates
- The `vmm-present` answer that Apple's account, activation and cloud services read is
  replaced for those processes only, and it now works on any macOS Henge runs instead of
  the three kernels that were measured. The guest's own sysctl handler is recognised by its
  instruction shape and the `vmm-present` key string it builds, and the process name is
  read where the process itself carries it, whatever its offset. A later release whose
  handler is reshaped is still recognised while the answer instruction and key are there.

### The sharing helper is now Henge Helper, and its description says macOS 27 native touch needs it
- The guest helper that mounts the shared folder, follows the clipboard and supervises the
  touch companion was `Henge Sharing Agent.app`. It is now `Henge Helper.app`
  (`tools/package_native_touch.py`: bundle name `Henge Helper`, bundle id `dev.henge.helper`),
  and the install script in `host/share.c` installs, starts and finds it under that name. The
  script still ends a leftover `Henge Sharing Agent.app` process and removes that bundle on
  update, and still uses the loose `henge-agent` binary when the bundle does not verify. The
  `--sharing-binary` packager flag is kept as an alias for `--helper-binary`.
- Its Local Network description now ends: "Henge Helper is required for native touch to work
  on macOS 27 guests." The same sentence is in the native-touch note in Settings, the Sharing
  note in Details, the README and `docs/native-touch.md`. The old menu bar app an earlier build
  installed in ~/Applications was also called Henge Helper; the install script still removes
  that app and its `com.henge.helper` login item, so only the Application Support bundle remains.
- `tools/check_install_script.py` passes with the new bundle path.
### Device-tree copies built after the held one are found and patched too
- The scan stopped looking for trees the moment one was held (`hv_dt_fixup_poll`
  returned after `patch_final`, and `find_boot_args_tree` returned early when a tree
  was held). iBoot builds more than one copy, and the copy the kernel takes is not
  always the one an earlier pass held: a Sonoma guest then printed iBoot's
  eight-character serial and the bytes behind it, ending in `target-type` (About This
  Mac, 2026-12-14), while a macOS 27 boot happened to hold the right copy. The scan now
  keeps running at its 50 ms pace while the window is open, and boot_args is read again
  then: a later tree is patched and tracked like the held one (`host/dt_fixup.c`).
- An ADT has no magic, so a copy with no stock string to anchor it stayed invisible until
  the 1 Hz property scan -- too late for a copy that appears just before the handoff.
  The page-aligned and 16-byte scans now recognise an ADT root (`prop_count`,
  `child_count`), validate the walk and require `/product` and `/arm-io`, then patch and
  track it (`consider_adt`). The string anchors keep their own pace, so the expensive
  whole-RAM search no longer runs on every pass once a tree is held.
- `tests/test_dt_fixup.c`: `test_late_tree_copy` holds a tree boot_args named, then adds
  a later copy whose product name is already the chosen one and whose serial is iBoot's
  eight characters plus set bytes; the next poll has to put the full serial in. It fails
  on the previous `dt_fixup.c` (both checks) and passes now, as does the rest of
  `test_dt_fixup` with gcc. Not built or run here: the engine (no macOS or arm64
  toolchain) and no guest was booted -- a Sonoma boot is what shows the timing result.
### The keyboard opens when a text field in the Mac takes the text
- A click on a Mac text field now brings the on-screen keyboard up by itself, and closing
  the field puts it away again. The set up command installs **Henge Input**, an input method
  that sits in front of the Mac's layout, passes every key through untouched and reports
  focus changes to Henge (`/.henge/focus`). It needs no Accessibility permission, which a
  background helper cannot be given. A keyboard opened with the button stays put.

### The keyboard lies over the Mac instead of shrinking it to a stamp
- On an iPad on its side, opening the on-screen keyboard shrank the guest picture until
  it fitted above the keyboard, and the Mac became tiny for as long as typing lasted. The
  picture now keeps 0.9 of its size and stays under the controls, and the keyboard lies
  over its lower part (`SessionView`'s landscape layout).

### The helper's login item belongs to its app, so it starts at login
- The set up command now registers `Henge Helper.app` with LaunchServices and the
  LaunchAgent names it in `AssociatedBundleIdentifiers`. macOS keeps a login item's approval
  against the app the item belongs to: a job whose program was only a file in
  `~/Library/Application Support` was a nameless background item, shown as allowed in Login
  Items, and launchd still started nothing at the next login.
- The touch helper is unchanged: Henge Helper starts it, so the one login item starts
  both, and the item is named Henge Helper rather than after a program or a shell.

### A swap's hero title changes unseen, and its minimized title blurs in
- The hero's title and summary cut over at the tap of a swap, long before the flying
  pictures were near them: `MacHero.leaving` held the leaving Mac until `swapProgress`
  was past 0.6, but the progress jumps from 0 to 1 in state, so the 0.6 read was true
  from the flight's first frame and the new title was on screen while the pictures were
  still in the row. The words are now held by `HomeView`'s `heroWords` and cut over in
  one frame 0.21 s into the 0.55 s flight, while the incoming and outgoing pictures are
  across the title — never before that cover, never after it, and never faded.
- The list under the hero changes places on the tap frame instead of a frame later, so
  the row taking the outgoing Mac's picture is on screen before the flight runs: it is
  drawn at progress 0, blurred, and resolves with the flight's own curve, where a row
  that first appeared at progress 1 had nothing to resolve from.
- A swap no longer starts from a pressed, shrunken row: while a row is held,
  `MinimizedMacStyle` scales it to 0.94, and the swap's frames were read from that
  scaled row. The press ends as the flight starts, the row's grey slot springs back to
  its full size, and the outgoing hero picture landed on the small rect, off the slot
  that had moved back under it. A row's picture slot is always 44 points wide, so a
  narrower frame is only ever the press and is now ignored (`HomeView`'s
  `onPreferenceChange(RowSwitchFrameKey.self)`).
- The swap now plays on every tap, not only the first: the hero picture and the row
  pictures shared one frame map, so the wider hero rect of a Mac that had just moved
  down into the list was kept over its row rect, and the next flight measured hero to
  hero and had nothing to travel. The two slots have a key each now
  (`HeroSwitchFrameKey`, `RowSwitchFrameKey`, mapped to `heroFrames` and `rowFrames`).

### The walk cache keeps a space's walks across a process switch, and says what a miss was
- On 27 (`HV_WC=1`, `HV_STATS=10`) the cache answered 15–28% of the walks it was asked
  (76–160K hits/s against 260–700K misses), and 60–74% only while the guest sat in kernel
  code: a process's walks died with every switch away from it, 4–26K a second in a busy
  window, whatever its table base had left. They are keyed on the process's TTBR0 value now
  — the table base *and* the ASID that names it, as the TLB stash is — so a switch away
  keeps a space's walks no shorter than the stash keeps its TLB entries, and a base `xnu`
  hands to another ASID is another space to the cache. `hv_tlb_switch_user` drops none of
  them (`core/mmu.c`); the walks go where the TLB entries do: a TLBI by ASID (ASIDE1;
  `hv_tlb_flush_user` no longer drops any, `hv_wc_drop_asid` drops the space that ASID was
  last switched in under and every stash holding it, whether or not it is the one running),
  a page or range TLBI, a whole-half one, and a TTBR0 value rewritten with the same one
  (`iBootStage1`, which still bumps). An ASID given to another base drops the old base's
  walks (`hv_ijc_switch`), so nothing is left that only an eviction could reclaim.
- The generation slots grew from 256 to 1024 (4 KB a CPU): with every space keeping its
  walks, two spaces in one slot lose both to either's drop, and the tens of spaces holding
  walks at once would have made that common -- a collision now costs a re-walk, never a
  wrong answer, as before.
- An insert no longer takes another space's walk in its set for a spent one: that entry's
  `bgen` is the other space's slot, not this one's, so every collision cost a live walk;
  replacing it is what kept the old space's entry out of the test below. A spent half
  (`gen`) still goes first, and a walk dropped by ASID or by a switch is the clock's within
  a few inserts of its set.
- `HvStats` counts `wc_replaced` (an insert with no empty way and no spent half: its set was
  full, so capacity -- or the spaces sharing the set -- rather than a drop, is what the miss
  cost) and `HV_STATS` prints it beside the hit rate, so a run says which of the two a miss
  was and whether growing the cache is the next lever.
- `tests/test_mmu.c` covers it: a walk kept across a switch away and back (the leaf
  remapped behind it with no TLBI naming it, so what a hit answers is the kept mapping, not
  a walk's), an ASIDE1 (`hv_wc_drop_asid`) dropping exactly the space it names while a
  third space's walk survives it, and the counters for both. 271 checks, 0 failures;
  `test_trans_cache`, `test_exc`, `test_jit`, `test_mem` and `test_devices` pass, `test_mmu`
  passes with `HV_WC=1` and with `HV_SWITCH_FLUSH=1`.
- Not measured on the Mac yet: `HV_WC=1 HV_STATS=10` is what says whether the hit rate
  moved. The retention is gated as the stash is (`pc_state`, ASIDs from TTBR0, no
  `HV_NO_STASH`), so `HV_NO_STASH=1` still drops every user space's walks at a switch, and
  the engine's `HV_SWITCH_FLUSH=0` (its default: `xnu`'s VMALLE1 right after a switch)
  still empties both halves. `sizeof(HvCpu)` grew by 3 KB (the generation slots), so an
  Instant Resume snapshot saved before this build is refused (`host/snapshot.c` mixes it into
  the format's fingerprint) and the Mac starts afresh once.

### A 1.8 GB code cache between 1.5 GB and 2 GB
- A 2 GB JIT region pushes the session over 3.5 GB of memory (the region plus
  its blocks' records at about 0.75 of its size), so the middle ground is 1.8
  GB: a new Code cache choice in Settings > Performance
  (`ios/Henge/JIT/JITBootstrap.swift` adds it to `jitBytes`, the picker in
  `ios/Henge/SettingsView.swift` lists it). The low-address hold the debugger's
  allocation lands in grew with it (`HENGE_JIT_HOLD_BYTES` in
  `ios/Henge/Native/henge-ios-jit.c` is the largest `jitBytes`, 1843 MB now --
  keep the two in step when a size is added, or the release is refused and the
  region can land where generated code does not run).
- Not run on a device: the 1.8 GB region's claim and its effect on the guest's
  RAM sizing (`GuestMemory.prepare` sizes the Mac to what is left after the
  region) are yours to try. If the claim fails on your device, the log says so
  and the picker goes back to 1.5 GB.

### The walk cache and the surface knobs are on by default
- `HV_WC` defaults to on now (`core/machine.c`, and the `HV_WC` switch in the app's
  Engine settings, `ios/Henge/EngineTuning.swift`): the cache only answers once the guest
  has drawn its first frame (`hv_wc_gate`, `host/vm.c`), so iBoot's own table-building is
  never served from it -- the rule the panic that kept it off was about. `HV_WC=0` still
  turns it off, and the panic dump still says whether it was answering.
- The surface knobs are on, and the page check at its longest interval: a window's
  surface is kept and handed back (`HV_PVG_SURFACE_POOL`), a new surface's first build
  runs off the frame path (`HV_PVG_PRESENT_ASYNC`), and the page table behind a mapping
  is compared every 50 ms instead of on every use (`HV_PVG_PAGE_CHECK_MS`). The engine's
  own defaults match (`devices/pvg_metal.m`: an unset variable is on, and the choice is
  50 ms), so a Mac run without the app's switches gets the engine the screen shows.

### Start no longer scrolls the page up before the picture flies
- Pressing Start scrolled the Home page to its title first and flew the picture once it had
  landed, so a start read as a scroll and then a scale, and the picture only ever left from
  under the pill. The scroll is gone: the button hands straight to the root, which flies the
  copy from the hero picture's own rectangle wherever the page currently sits. The
  measurement that scroll needed (`HomeTopKey`, `contentTop`, `pendingStart`) is gone with
  it (`ios/Henge/HomeView.swift`).

### The hero's words change when the new picture has covered the slot, not before it
- The hero cut its title at the *start* of a swap because it was timed on `swapProgress`,
  and that is state: it reads at its end value the moment the flight runs, so
  `swapProgress < 0.6` was already false while the incoming picture was still down in
  its row — the new Mac's name and version appeared over the old Mac's picture. The
  words are held for the flight's whole lifetime now (`MacHero.leaving` is
  `swapFlight?.from`), and cut, with no fade, in the frame the flight lands — the frame
  the incoming picture is fully over the slot and hands it back (`ios/Henge/HomeView.swift`).

### The minimized row's title blurs in, and its picture stops blurring
- The row's title never blurred because of one modifier: the progress form of
  `DeskTitleBlur` passed `nil` to `.animation(_:value:)`, which does not defer to whoever
  set the progress — it *disables* the animation for exactly that change. Every
  transaction restore around the row was putting back an animation that was stripped
  again one modifier later, so the words snapped between blurred and clear. The progress
  form now rides the flight's own curve, keyed to the progress the flight drives
  (`ios/Henge/Theme.swift`).
- No transition on the row. A transition covers the row's whole subtree, so the
  `deskTitle` one blurred the row's *picture* along with its words — and a picture is
  what a row is. The words carry the blur themselves; the picture, the slot and the
  chevron simply arrive (`ios/Henge/HomeView.swift`).

### The minimized row is visible again: the transition's two forms were swapped
- The row's `deskTitle` transition settled every row it touched into invisibility:
  `DeskTitleBlur(active:)` means *clear* when true (it is the page-title form, where
  "active" is the tab being on), so the transition's identity — the state a settled row
  renders in forever — was built with `active: false` and read as progress 0: blur 12,
  opacity 0. A row materialized from invisible into invisible and stayed there. The
  forms are swapped: the identity is `active: true` (clear), the active form the hidden
  one, and a born row now unblurs into a visible, tappable row
  (`ios/Henge/Theme.swift`).

### The hero's cut is back on the flight's start, and the row's blur hangs on the row
- The hero's covered cut was retimed to six tenths into the flight — and read late.
  The cut the first implementation had is the right one: the words change the frame the
  flight starts, while the flying pictures are on their way. `MacHero.leaving` is back
  on `swapProgress < 0.6` (which reads past its threshold the frame the flight runs),
  and the timed `covered` flag is gone (`ios/Henge/HomeView.swift`).
- The minimized row's blur never moved because it hung on the texts *inside* the row —
  and a transition on a child of a newly inserted parent never fires: the row itself is
  the view that is born (the outgoing Mac's, when the flight starts) or vacated (the
  incoming Mac's, as its picture flies up). The `deskTitle` transition now sits on the
  row: a born row materializes blurred and unblurs on the flight's curve as it lands, a
  vacated one dissolves the same way in reverse, and the row's own transaction restore
  gives that transition its curve under the settled page's cancelled transaction
  (`ios/Henge/HomeView.swift`).

### The walk cache opens at the guest's first frame, and the panic dump told on it
- HV_WC=1 still panicked macOS 27 in iBootStage1 (`1e87eca99c7dc29:8117`), and the new
  panic dump said why: cpu 0's cache was armed with 4096 live entries and 3846
  replacements before the stage's banner had printed. iBootStage1 switches TTBR0 to a new
  value very early, so arming on "the first changed-value process switch" was still inside
  its table-building window, and the cache -- which, unlike a real CPU's TLB, is unbounded
  -- then served stage 1 a stale walk for a page it had remapped. Every flush-shaped or
  switch-shaped signal is too early: `core/mmu.c` no longer arms on any of them. The cache
  answers only once the guest has drawn its first frame (`host/vm.c` calls
  `hv_wc_gate_set` there, and again with 0 at machine creation and on a stop), which is
  the one thing that actually means iBoot is over. The tests' `wc_armed` still opens it
  the same way, and `tests/test_mmu.c` checks the gate alone does.
- The panic dump's ring now records the *hits* the cache answered (va and pa), not the
  inserts, so a stale answer names its page; the dump line says whether the gate was open.

### /product gains its display identity on the finished tree again, and the three keys are back
- The tall menu bar and the Dynamic Island stopped: the guest's `/product` carries none of
  the display identity keys, and since `76ed1f5` the fixup only rewrote slots the tree
  already had -- so it wrote nothing. The insert (`887aba6`, scoped to the finished tree in
  `30814ab`) was taken out whole while the macOS 27 iBootStage1 panic had no name; the panic
  has since turned out to be the page-table walk cache answering before the tables were
  built (`core/mmu.c`), not the tree growth, so the insert is back on `30814ab`'s terms:
  set in place wherever a slot exists, inserted only on the tree `boot_args` names, whose
  tail may move by the ~296 bytes the seven keys need (up to 320 bytes of zero padding,
  length republished in `boot_args`) -- `host/dt_fixup.c`.
- The three keys `0b8bdb5` stopped writing (`artwork-device-subtype` = the panel's native
  height, `artwork-scale-factor` = 2, `front-cam-offset-from-center` = the 2026 blob) are
  written in place again beside the four flags. All of it is still the Mac's display
  identity switch (`Screen card`, on by default).
- `tests/test_dt_fixup.c`: the held tree gains the seven keys on the first poll after
  `boot_args` names it, the occlusion key first, a second pass adds nothing; a scan-found
  copy still gains nothing; the in-place case writes the three keys' real values now.

### The garbled serial is fixed for good: the tracked trees are re-patched every poll
- The scan's anchors patch each device-tree copy they find once, remember it,
  and the comment said "re-patched every pass" -- but only the FDT copies were
  ever re-patched. The ADT copies (every Sonoma and 27 guest tree) were
  remembered and then left alone: `scan_pass` re-patched `tracked[]` and
  `find_by_property` skipped hits inside them, so once iBoot's finalize wrote
  its own serial into the same buffer -- an eight-character prefix, the bytes
  behind it set and never NUL-terminated, running into the next property's
  name ("...target-type") -- nothing ever wrote the identity back. The guest
  printed the garbled serial again, and the chip that went in with the same
  pass went with it (the blank Chip row beside it). Now `hv_dt_fixup_poll`
  re-patches every tracked ADT at its own cadence -- every millisecond, the
  same treatment the boot_args-named final tree gets -- so a finalize write
  lands at most a millisecond before the identity is put back
  (`host/dt_fixup.c`).
- The Sonoma guest's stock tree itself was read to confirm the shape: the
  restore image's `DeviceTree.vma2macosap` carries `serial-number` as a
  twenty-nine-byte syscfg reference (`syscfg/SrNm/0x20,zeroes/0x20`), which
  iBoot resolves at the finalize into thirty-two bytes of the serial area --
  not NUL-terminated at the tree's own boundary -- followed by thirty-two zero
  bytes. The tools that read it (`tools/kcfetch.py`, `tools/kcdec.c`,
  `tools/dtdec.c`, `tools/dtnames.py`, `tools/ipswlist.py`) and the boot-ROM
  fetcher (`tools/romfetch.py`, `tools/romdec.c`) are kept as debug tools, and
  `tools/netstub.c` lets the Mac CLI build without libslirp.
- `tests/test_dt_fixup.c` covers it: an ADT found by its serial-number anchor
  (no stock name, the way a Sonoma guest's tree is), then iBoot's finalize
  write simulated over the serial and the model, and the next poll has to put
  both back.

### The page-end check is exact, and the branch cache says why it refuses
- The fast TLB check for a small access accepted an access only outside a page's
  last 15 bytes: the tag is the page minus HV_TLB_ADJ, and the check folded the
  access's length into that constant instead of adding it, so a small access
  landing in the last bytes missed, the refill refused it (`hv_tlb_refill`'s own
  check said a refill would come straight back), and it went to the helper every
  time it ran. On the device that was the biggest single slow-path cause -- up to
  873K accesses a second during one stretch, all of them for this arithmetic and
  nothing else. The check adds the access's length now (one word in the hot path;
  `put_add_imm` subtracts when the correction is negative), so any access that
  ends in its page passes inline, and only an access that truly crosses into the
  next page takes the helper (`core/translate.c`, both the single-access and the
  grouped forms). `hv_tlb_refill` fills those accesses again, and the helper's
  "page end" cause counts true crossings only (`core/memop.c`).
- That made the page-end recheck knob dead: a refused refill is a fault, device
  memory or a crossing, which the recheck's exact arithmetic cannot pass either.
  HV_RECHECK and its six words per access's slow path are gone (the knob leaves
  the app's engine settings with it).
- The branch cache's `odd` refusals -- up to 952K a second at boot -- now say
  which refusal they are: a stop pc or chain off, an EL mismatch with the flags
  the caller named, or an unaligned target (`core/mmu.c`, one new stats line).
  An EL mismatch would be a bug; the rest are expected.

### The swap's titles wait for the picture, and blur in with it
- The hero's covered cut never waited: the flight's progress is *state* — it reads as
  its end value (1) from the flight's first frame — so `swapProgress < 0.6` was false
  immediately and the hero's words cut in while the incoming picture was still at its
  row, over an empty slot. The cut is timed now: `covered` is set about six tenths into
  the flight's run (the late-biased curve has the picture most of the way over the slot
  by then), and the hero holds the leaving Mac's words until it, then cuts instantly —
  never before the picture, never fading (`ios/Henge/HomeView.swift`, `MacHero.leaving`).
- The outgoing Mac's row is *born* mid-flight (it appears when the flight starts), and a
  view with no earlier frame cannot animate its own attributes — its words appeared at
  full strength at once, however the progress-driven blur was fixed around them. The
  blur rides a transition now (`AnyTransition.deskTitle`, the same `deskTitleBlur`
  modifier as a transition): the row's name and summary arrive blurred away and
  transparent and unblur on the flight's curve as it lands, and a row vacated mid-flight
  (the incoming Mac's, as its picture flies up) runs the same transition in reverse and
  blurs out. The row itself carries the same restore the title had, so its arrival
  fades rather than popping in under the settled page's cancelled transaction
  (`ios/Henge/HomeView.swift`, `ios/Henge/Theme.swift`).

### HV_RECHECK is off by default now
- The exact check for an access in a page's last 15 bytes costs ~13% of the code, and on
  the phone the code cache filling every 40-60 s matters more than the helper trips it
  saves during a boot/login (80-240K such accesses a second). HV_RECHECK defaults to 0
  in the tests/`--phone` path (`core/machine.c`); the iOS path reads it in `knobs_init`
  from the environment, which the settings knob already defaults off. Set HV_RECHECK=1
  to bring the exact check back.

### The product name is Apple's own, at its full length
- The firmware's `product-name` slot is twenty-three characters ("Apple Virtual Machine 1"),
  and the fixup refused anything longer, so the M2 and M5 laptops carried names cut to fit
  ("MacBook Pro 14 M2 Pro") beside the model identifier macOS actually knows. Apple's own
  names are longer -- "MacBook Pro (13-inch, M2, 2022)" is thirty-one -- and are written as
  they are now.
- How: `host/dt_fixup.c` grows the slot in the tree iBoot builds, the same way it already
  grew iBoot's eight-byte serial slot. The property's size field follows, the rest of the
  tree moves along behind it, and where `boot_args` published the tree's length that length
  is republished, so the kernel takes the whole tree and not one missing its tail. The room
  it may grow into stays at the 64 bytes it was left at for the serial; a name past the
  fixup's own 39-character buffer is refused rather than written cut short, since a cut name
  is a different Mac's.
- A tree that cannot grow keeps the firmware's name: an FDT blob, whose properties have no
  size field to move a tail with, and a bare `product-name` string with no tree found. It is
  said once in the log and the boot is unaffected -- the ADT the kernel reads carries the
  whole name.
- `HvPlatformId.product_name` is 40 bytes now, from 24, and the app's bridge buffers with it.
  `tests/test_dt_fixup.c`'s "too long" case became a growth case: the grown slot, the
  property behind it still lining up and patched in its new place, and a second pass growing
  nothing; plus a name the fixup refuses outright, and an FDT keeping its own. `tests/test_platform.c`
  checks every offered model's name whole, and the M5 Airs' names with them.
- Mac17,13 and the three desktops keep their descriptive names ("MacBook Pro 14-inch",
  "Mac Studio", "Mac mini", "iMac 24-inch"): their own trees were not in the batch the others
  were read from, and an invented name is worse than a plain one.

### The Mac swap flies again, and the landing slot reads as a slot
- The swap's flight started one frame (16 ms) after the tap — exactly on the commit
  boundary of the settled page's own first render, which is a heavy one (the hero card
  swaps, the glow blurs re-lay). When that render overran the frame, the flight's start
  folded into it: the pictures were born already flying, `swapProgress` jumped straight
  to its end, and the whole swap was instantaneous however the titles and the accent
  were fixed around it. The start now waits a few frames instead of one, and the flying
  pictures carry the flight's curve on the flag itself
  (`.animation(_:value:)` on `flight.flying` — the same insurance the start's flying
  copy has on `zoomOut`), so neither a slow first commit nor a stripped transaction can
  take the run away (`ios/Henge/HomeView.swift`).
- The grey slot a row's preview leaves behind while it flies — and the one the
  outgoing picture lands on — is a step more present (0.75 instead of 0.5 of the
  raised grey), so a row whose picture is away reads as a slot, not a gap
  (`ios/Henge/HomeView.swift`).

### The portrait tools stay crisp over "Mac is starting", and hide backwards
- The portrait tool row still rose from *above* the display: the cut-out (`ScreenHoleMask`)
  hung on the row itself, inside the row's transition, and the row's own offset carried
  it along — the hole travelled with the row, so nothing was ever cut away, and the row
  slid in from above the window, scaled from the window's top edge. The cut-out sits on
  a plate the window's size now, and the transition rides the row's own bounds inside
  it (`uprightControls`, `ios/Henge/SessionView.swift`): the row starts wholly behind
  the screen, is hidden by the cut-out while it is there, and emerges from the screen's
  bottom edge on the same late-biased curve (`SessionToolsRise`,
  `ios/Henge/Theme.swift`).
- The portrait tool row sat below the display in the session's stack — which also put
  it below the boot veil, so the "Mac is starting" wash read its buttons grey (the
  landscape pill was already above the veil; portrait was the one left under it). The
  row now sits above the veil, and keeps its emerge-from-behind depth by a mask
  instead of z-order: the screen's own rounded rect is cut out of the row (even-odd
  fill, `ScreenHoleMask`), so the travelling part is invisible exactly as if the
  display still covered it, and the buttons stay full-strength over the veil
  (`ios/Henge/SessionView.swift`).
- The hide's reverse rise now carries its curve from the source transaction as well:
  `hideControls` and both reveals wrap the flag flip in `withAnimation(toolsRise)`
  instead of the panel spring, and the shared chrome (the floating pill, the hints)
  keeps panel through the stack-wide `.animation` on `chromeMotion` — the row's own
  transaction override re-asserts `toolsRise` beneath it. A removal transition takes
  its animation from the transaction the change rides, so the row sinks back behind
  the screen on the same curve it rose on, whatever the surrounding spring hands down
  (`ios/Henge/SessionView.swift`).

### Native touch stops dropping its connection at busy moments and reconnects without the registry's blessing
- A ready session lived on two 0.7-second heartbeats, the companion's and the
  sender's. The sender's sat behind the app's UI thread, whose gaps are ordinary
  jitter for this transport, so a busy moment ended the session, and the
  reconnect -- a full USB re-setup -- was the "touchscreen disconnects at random
  times". The sender's watchdog is gone: a held finger whose sender stops is the
  USB device's watchdog's case (`devices/xhci.c`), and silence with nothing held
  needs nothing. The companion's window is three seconds
  (`HV_TOUCH_READY_SECONDS`), still prompt for a dead companion, and the engine's
  log now says when it fires (`the Mac's companion went silent …`).
- The USB device's own watchdog widened to the same three seconds. At 0.7 s it
  tore the touchscreen out mid-touch whenever the companion stalled for less
  time than a busy guest takes; its firing is logged now too.
- The setup's detach phase waited for macOS to drop the previous touchscreen's
  registry entries before attaching the replacement. macOS keeps those entries
  for seconds after the controller has already dropped the device, so every
  reconnect after a helper restart started late. The attach waits now take a
  snapshot of the registry before the attach (`USBDisplayMapper`) and only the
  new device's entries satisfy them.

### The M2-generation MacBooks join the identity picker, with the notched-panel treatment
- The picker offers the M2 MacBooks beside the M5 ones now: the two M2 Airs (`Mac14,2`,
  `Mac14,15`), the 13-inch M2 MacBook Pro (`Mac14,7`) and the 2023 14- and 16-inch Pros in
  Pro and Max (`Mac14,9`/`Mac14,5`, `Mac14,10`/`Mac14,6`). Identifiers and target-types come
  from libirecovery's table (`j413ap`, `j415ap`, `j493ap`, `j414cap`/`j414sap`,
  `j416cap`/`j416sap`); the serial, board serial, UUID and model number stay the machine's
  own, as with the other choices.
- What Apple names them is measured now, not guessed: the real trees in the macOS 27.2
  restore image (`tools/kcfetch.py` + `tools/dtdec` + `tools/dtnames.py`) carry the full
  marketing name in `/product/product-name` and macOS shows it verbatim -- "MacBook Air
  (M2, 2022)", "MacBook Pro (14-inch, 2023)", "MacBook Neo" and so on, 22-31 characters,
  with the SoC names exactly as the profiles already used them ("Apple M2", "Apple M2 Pro",
  "Apple M2 Max", "Apple A18 Pro", "Apple M5"). Those names are what the profiles carry,
  whole: the fixup grows the firmware's shorter slot for them now (see above), so the 14- and
  16-inch Pros no longer drop "-inch" to name the chip, and the M5 Airs' names are their own
  rather than the 24-character ones that used to be cut to 22.
- Each of them carries its own panel through the same two paths Mac17,13's island does (the
  built-in display answer and `/product`'s display identity, behind the existing *Display
  identity (tall menu bar)* switch): the panel's native pixels and millimetres from Apple's
  specs (2560 x 1664 and 2880 x 1864 at 224 ppi for the Airs, 2560 x 1600 for the 13-inch
  Pro, the 3024 x 1964 and 3456 x 2234 254-ppi panels of the 14- and 16-inch Pros), and the
  cut-out macOS lays the menu bar from. On the 14- and 16-inch Pros that is the measured
  185 x 32 pt notch (370 x 64 panel pixels) -- the same panels Mac16,7's notch was measured
  on. On the Airs it is derived: the same housing at 224 ppi (326 x 64), because nobody has
  measured an Air panel's notch (the notch survey at crestnotch.app leaves those panels
  unverified rather than estimate them) and 64 px is the band those panels grow by over the
  M1 Air's. The 13-inch Pro keeps the Touch Bar panel: no notch, no display identity.
  Mac14,2's DisplayID 0xa052 is published -- the panel that really is its, which Mac17,3
  shares -- and the 13-inch Pro publishes none.
- `tests/test_platform.c` covers the new profiles: the model choice's name, target-type and
  chip, the built-in-display flag, each panel's geometry and cut-out, and the DisplayID.

### Both the display identity and the walk cache are switches now
- The walk cache is back to the form `b721c1e` had: a process switch and ASIDE1
  drop the whole user half again (`7325ee3` is reverted). The per-base generation
  `d1d76ac` added is gone, so the walk cache is 32 bytes an entry again. It stays
  off by default (the `HV_WC` switch in Engine settings); with it on, macOS 27
  still panics in iBootStage1, so the fault is in the cache itself, not in that
  narrowing.
- The `/product` display identity is one switch per Mac, in that Mac's settings
  (Screen card: `Display identity (tall menu bar)`, on by default). On, the four
  flags a notched panel's tree carries are set in place where the tree has the
  slots, as before; off, none of them is written. The three keys 887aba6 added
  (artwork-*, front-cam-*) stay out either way: removing the insert in 76ed1f5
  did not stop the macOS 27 iBootStage1 panic, whose log shows nothing patched
  before it. Resolution, the selected mode and the display page (`DisplayID`
  included) are untouched by the switch. Turn it off and boot 27 again to tell
  the remaining in-place writes from the walk cache.
- The walk cache is the `HV_WC` switch in Settings > Performance > Engine
  settings (`Memory and TLB`), off by default (`HV_WC=1` re-enables). A boot
  with it off that stops panicking names it; a boot with it on repeats the
  test with the display switch off.

### Pressing the pill no longer switches; only a crossing or a click does
- The pill bar's drag gesture ran with zero minimum distance, so its first update — the
  finger landing — set the slot under it and committed: a bare press on another pill
  highlighted the bar and switched the tab, highlight slab, label colours and page
  included. Worse, the release then fired the pill button's own action, which saw the
  tab already switched and *reselected*, popping that page to the top under a plain tap.
  A press now only raises the bar (`touching`): the slot under the hand commits once it
  has carried the finger into a different pill (`dragStartSlot`), and the release
  commits nothing — the button's own click does, so a tap switches exactly once
  (`ios/Henge/HengeApp.swift`, `TabPill`).
- The click now belongs to the gesture as well as the buttons: the drag's release, over
  the pill the finger landed on, pops the highlighted pill's page to the top (its
  reselect — which only the buttons carried before, and a finger that moved on its way
  cancels a button's tap, so pressing the highlighted pill and moving did nothing) or
  takes another pill's page. Whoever answers first takes the click (`clickTaken`), the
  other stands down, and a lift anywhere else is no click — the crossings the hand made
  on the way stand (`ios/Henge/HengeApp.swift`, `TabPill`).
- A hand that lands anywhere but the highlighted pill — another pill, the bar's own
  padding — now scrolls nothing: its drag neither moves the highlight (the slab stayed
  anchored to the pressed hand's travel and slid off the highlighted pill with any
  movement) nor changes the view (a crossing still committed). Only a hand that lands
  on the highlighted pill rides the highlight and switches on crossing; every other
  press just raises the bar and answers its click on the lift
  (`ios/Henge/HengeApp.swift`, `TabPill`).

### The tab pill's accent travels with the swap instead of snapping
- The pill — chosen label and highlight — read the accent blend the Home page publishes
  while a swap flies, but the blend arrives as the flight's final colours in one shot (a
  body read, not an animatable attribute), and nothing on the pill animated the change:
  both snapped to the incoming accent at the tap while the Start button was still
  travelling. They now run the change themselves on the flight's own curve
  (`DeskMotion.switchFly`), scoped to blend changes alone (`value: accentLight`, so tab
  presses and drags keep their own motion), and gated off while a finger is on the bar —
  there the highlight still answers the hand only (`ios/Henge/HengeApp.swift`, `TabPill`).

### Both swap titles travel with the flight again, instead of snapping
- Switching Macs snapped both titles (`HomeView`'s `switchTo` / `MacHero` /
  `rowTitleProgress`): the settled page runs under a cancelled transaction, which
  stripped the flight's animation exactly where `swapProgress` is read — and the
  restore that put it back only fired strictly between 0 and 1, missing the two
  endpoint frames the blur has to start and land on. The restore now fires for the
  whole run (`DeskTitleBlur`'s progress form, and the page's own mid-flight
  restore), the minimized row's name and summary carry their own restore, and the
  hero holds the leaving Mac's title until the incoming picture has covered most
  of the slot (`swapProgress` past 0.6, in `MacHero.leaving`) — so the new title
  cuts in covered, and the minimized one blurs in, instead of both swapping at
  the tap.

### A boot that can only dead-end takes the fullscreen veil
- Two boot failures used to land on the small "This Mac could not start" card: no room
  for the Mac's memory, and a boot the engine kept, where `finish` is never called and
  only a restart of Henge starts another Mac. Both take the failed-boot veil now
  (`BootFailure`, `ios/Henge/SessionView.swift`), with the description reporting the
  corresponding error — the memory failure names the room the Mac needs, and the kept
  boot says only a restart of Henge starts another. A boot the engine releases and
  allows to retry keeps the small card, with the engine's own words; whether it does is
  read from `henge_vm_can_start()` at the failure.

### The failed boot's buttons take touches, and the paste disc reads
- The boot veil draws just above the display again, below the session's own controls:
  while the starting or the failure veil was up, its wash sat **over** the floating
  pill and the portrait row revealed beneath it, and the controls read grey through
  the layer above them. The wash is under the chrome once more, and while the danger
  veil is up the input layer stands down for touches instead — so the veil's buttons
  take the taps that would otherwise land on the trackpad over it, and the revealed
  controls keep their own colours (`ios/Henge/SessionView.swift`).
- The portrait tool row's hide plays its own curve again: the session's shared chrome
  spring fires on the same flag (it drives the floating pill too), and between the two
  the row's hide arrived with no animation. The row's transaction is its own now — the
  late-biased toolsRise, on a wrapper that survives the removal
  (`ios/Henge/SessionView.swift`).
- The failed-boot veil's two buttons each carry their own chrome now — a 40-point
  capsule with the content centred in it (`veilAction`, `ios/Henge/SessionView.swift`).
  The chrome had sat on the pair's HStack, which made the two buttons render as one
  capsule with their contents adrift inside it, the Share log's icon and text off
  centre.
- The paste tool's highlight is the app's own disc at its 15 %, nothing over it and
  nothing under it (`pasteTool`, `ios/Henge/SessionView.swift`): the system
  `PasteButton` paints its own fill whatever its `tint` says, so every styling of it
  read as a flat light grey. The disc and the glyph are drawn by the session now, with
  the system button sitting over them invisible — it still carries the tap, and with it
  the permission-free paste. The floating pill only shows the tool while the clipboard
  has something in it, matching the portrait row (the system button, which used to hide
  itself, is invisible under the disc).
- The failed-boot veil's **Close** ends the machine, not just the view: a wedged boot's
  engine still runs the guest, and the plain close left it running with no UI over it,
  holding its memory until the app quit. The veil's Close takes `finish` — engine
  stopped, resume save discarded, session closed (`ios/Henge/SessionView.swift`).
- The failed-boot veil's Share log and Close did nothing with a pointer attached, even
  after the layering was fixed: the pointer stayed **locked to the Mac**, which the
  engine insists is still running in a wedged boot, so every click went into the guest.
  A failed boot now asks iPadOS for the pointer back (`pointerNeeded` includes
  `bootFailed` and the shutdown's finishing state), like the other states that need it —
  and with it, native touch stands down for the veil.
- The failed-boot veil's Share log and Close sat under the session's input layer, so
  they never answered a tap. The veil now draws above everything in the session
  (`ios/Henge/SessionView.swift`) and its buttons take touches; the starting veil stands
  down for them, so the Mac beneath still listens while it boots. When the engine itself
  reports the stop, the stopped Mac's card carries the interface (Start, Close) and the
  veil stands down for that card too — it no longer sits over the card's own buttons.
- The portrait tools' rise starts wholly *behind* the display
  (`SessionToolsRise`, `ios/Henge/Theme.swift`): 84 points of offset put the row entirely
  inside the screen the layer below occludes, and it slides down out from behind the
  screen's bottom edge — the display does the hiding, not a fade — with the scale-up
  still held to the second half. Hiding sinks it back up behind the display.


### The portrait controls rise from behind the display, and space evenly without Paste
- The session's portrait tool row (`uprightControls` in
  `ios/Henge/SessionView.swift`) appeared from *above* the guest display: drawn
  over it, offset down from over the screen and scaled from the top edge. It now
  emerges from below in depth: the row is drawn before `BootDisplay` in the stack,
  at a lower level than the guest screen, so its transition — slid down behind the
  screen's bottom edge, growing from that edge — is occluded by the screen itself
  until it clears it, and hiding plays the same transition backwards (removing a
  view runs its insertion transition in reverse), sinking back behind the display
  instead of dropping over it. The rise is a slide first and a scale-up second:
  one late-biased curve (`DeskMotion.toolsRise`, `AnyTransition.toolsRise` /
  `SessionToolsRise` in `ios/Henge/Theme.swift`) drives both, but the scale rides
  the progress squared, so at the midpoint the row is still near its starting
  size — smaller than a linear 50% — and only grows to full size in the second
  half, while the slide keeps its speed throughout.
- When there is nothing to paste, the row's Paste button — the system's
  `PasteButton`, which hides itself in that case — left a hole between its
  Spacers, so the tools keynote either side stood a slot further apart than every
  other pair. It is only in the row while `UIPasteboard.general.hasStrings`
  (the same question `PasteButton` answers for a String payload); without it the
  row rebuilds without it and its Spacers, and the remaining tools space evenly
  across the width again.

### A scrolled page no longer tears at the top on a view switch
- Switching views with a page scrolled down tore the top of the screen as the next
  view appeared: `RootView.page(_:_:)` scaled the page from its bottom anchor, and
  a scale moves the edge furthest from its anchor the most — so the top edge
  travelled the whole 2% while the content there was being read, shearing against
  the pill and the scroll edge as it settled. The switch scale is anchored at the
  top now (`ios/Henge/HengeApp.swift`): the top edge stays put, and the shrink runs
  down the page where nothing is being read.

### The failed-boot veil offers Share log and Close
- Under "This Mac couldn't start" (`bootVeil` in `ios/Henge/SessionView.swift`) there
  are now two buttons in the veil's own stack, centred with its lines: **Share log**,
  a `ShareLink` to `HengeLog.logFileURL` — the same share Settings' log card
  offers — and **Close** beside it, which closes the session. `StatusOverlay`
  (`ios/Henge/Theme.swift`) gained the slot (`buttons:`) both live in, so any status
  screen can put its actions under its lines rather than positioning them apart.

### The failed-boot veil is centred, two lines, and says so plainly
- The boot failure veil (`bootVeil` in `ios/Henge/SessionView.swift`) sat lifted
  26% of the screen height above centre to clear the stopped-Mac card, reading as
  off-centre. It is centred now, like the starting veil, and its title reads
  "This Mac couldn't start" with the subtext on two lines ("The guest couldn't
  boot. / The reason is reported in the log.") instead of one long line.

### Rotating while JIT is starting no longer breaks its screen
- The JIT starting screen (`StatusOverlay` in `ios/Henge/Theme.swift`, shown by
  `RootView` and the walkthrough while `jit.busy`) broke when the device was
  rotated mid-load: the overlay sat *inside* the blurred page subtree, so it was
  rasterized with that subtree, and the rotation rebuilt the blurred layer in the
  old geometry — the wash and wheel stranded half-covering the new window. The
  overlay is now a sibling of the blurred content at the root level (in
  `RootView` and in `JITSetupFlow` alike), outside the blur entirely, and it sizes
  itself to the window it is actually in (`GeometryReader`): it re-measures with
  the rotation like everything else. The session's boot veil shares the same
  overlay, so it benefits too.

### `/product` display identity is set in place, never inserted
- Commit `887aba6` added three keys and raised the tree growth room from 160
  to 320 bytes, so all seven display identity keys fit. That grow moved the
  tree tail by about 296 bytes while iBootStage1 still walked the tree, and
  macOS 27 panicked in iBootStage1 on every boot since. The seven keys are
  now set only where the tree already carries the slot (`host/dt_fixup.c`);
  nothing is inserted, on any copy, held or not. The room is back to the
  old 64 bytes, for a longer serial alone.
- Not checked against a guest: a macOS 27 boot should finish iBoot. The tall
  bar with the island is still the check for the identity; the VM firmware's
  tree may not carry the slots at all, in which case this change only stops
  the panic and the bar work needs another path.

### The built-in panel carries the 2026 panel's DisplayID
- The guest's own display overrides name the panel: `DisplayVendorID-610` in macOS 27.2.1
  holds `DisplayProductID-a06e` past `a069`, and the 14-inch panel of a pair takes the
  higher ID there (`a04d`/`a04e`, `a051`/`a052`), so `0xa06e` is the 2026 14-inch PROLED
  XDR panel.
- `Mac17,13` publishes `0xa06e` now, not the 2021 panel's `0xa04e`
  (`hv_platform_model_display_id` in `devices/platform.c`). The page's mode list and the
  selected mode are untouched.
- The panel's cut-out is that model's measured 59 x 40 pt camera pill (118 x 80 px), not
  the 185 x 32 pt notch of the 2021 14-inch panel.
- `tests/test_platform.c` and `tests/test_pvg_mapper.c` follow. Not checked against a
  guest yet: the boot's `hengevm: display: built-in ..., DisplayID 0xa06e` line and the
  island are the check.

### A boot that never draws a frame gets its presenter back
- A Mac could boot with the kernel running on every CPU at full block rate and
  the screen still never come up: `GPU frames/10s 0` for as long as it ran,
  and the second start stalled even earlier. The presenter (`presentLoop` in
  `devices/pvg_metal.m`) sizes its drawable to the layer's bounds, and the
  bounds-wait added for that returned without presenting when the layer was
  not laid out yet — the usual case at first attach, first frame included —
  re-dirtying the screen and scheduling a retry. But that exit was the one
  path that returned without clearing `presenter_running`, and `kickPresenter`
  does nothing while that flag is still set: the retry's kick was a no-op and
  every later frame/cursor kick with it, so no frame was ever presented again
  and the boot veil waited on a first frame that could not come. The exit now
  clears the flag, as the loop's other unscheduled exits do; the
  `prepareScreenForLayer` failure exit, which had the same shape when the
  layer changed mid-prepare, re-dirties and loops instead of stranding the
  flag set.

### A view switch settles in one motion, top included from the first frame
- Switching tabs sometimes made the incoming view jiggle between positions before
  standing still, and the content at the top of the screen sometimes appeared later
  than the rest. Three entrances were stacked on one switch, each on its own spring:
  the page's scale/fade (`RootView.page(_:_:)`), the title's blur (`DeskTitleBlur`,
  on a snappier spring of its own), and — on Home only — its own one-shot `arrived`
  scale/opacity, which also replayed whenever its content flipped between empty
  and a Mac. They now agree: the title blur's `active:` form runs on the page's own
  appear spring (the progress form a swap's words use is untouched, still carried
  by the flight), and Home's `arrived` entrance is gone — it replayed whenever
  its content flipped between empty and a Mac, scaling the top of the page in
  late and again, a frame behind the switch that carried it; its content is now
  carried by the page switch alone, from the first frame.

### The gradient under the pills sits with the pills, not with the page
- The scroll edge under the tab pill (`scrollEdge` in `ios/Henge/HengeApp.swift`)
  scaled down with the previous view on a swap, because it was still tied to the
  pages' own scale (the counter-scale fix before this one chased that scale rather
  than removing the tie). It is now plain root chrome, declared beside the pill in
  the root's own stack with no scale or transaction of its own: independent of the
  pages entirely, so a view switch or a start flight cannot move, freeze or shrink
  it. Its only motions are its own — fading with the page while a start flies, and
  standing down over a pushed page.

### The page's surfaces are grey, not blue-tinted
- The page, card and raised tones (`Desk.page`, `Desk.card`, `Desk.raised` in
  `ios/Henge/Theme.swift`) carried a blue cast — the sections in Settings, the cards
  on Home and Install, the raised rows and tiles all read faintly blue. They are
  neutral greys now at the same lightnesses (243 light / black page, 27 dark cards,
  42 dark raised), so every section and card reads grey. The accent is untouched
  and still follows the screen's hue (Start, the pill, links), and so are the text
  tones, the hero's glow, and good/warn/bad: only the surfaces changed.

### The sharing helper starts at login again, and the virtual touchscreen is gone
- The login item was correctly named and allowed, yet the helper never started at
  login. The trap was its own exit code: the plist asks launchd to restart the
  helper only when it exits non-zero (`KeepAlive` with `SuccessfulExit` false),
  and a helper that found another copy already running — the one the set up
  command starts by hand when launchd has not — left with status 0. Determinate
  enough on its own, but it meant every later login started nothing: launchd
  treated a clean exit as finished for good. A duplicate now exits 1, so
  `KeepAlive` reschedules it and it takes the lock when the hand-started copy
  is gone (`tools/henge-agent.m`).
- The CoreHID virtual touchscreen is removed entirely. It never worked here:
  it needed Accessibility for the touch helper, which macOS would not prompt
  for an ad-hoc companion TCC has no record of, and the shipped bundles carry
  no virtual-HID entitlement in any case. The USB touchscreen on port 4 is
  the one path — it needs no permission and no entitlement, and it is the
  path that was validated. Gone with it: `HIDVirtualDevice` and its delegate,
  the descriptor builder only it used, the authorization probe, the
  provisioning-profile machinery in the packager (which now signs both bundles
  ad-hoc with empty entitlements and fails the build if that claim changes),
  and the Accessibility logging and checks in the companion
  (`tools/henge-touch-agent.swift`, `tools/native-touch/SystemNativeTouchDevice.swift`,
  `tools/package_native_touch.py`; deleted `tools/native-touch-probe.swift` and
  `tools/native-touch/NativeTouchDescriptor.swift`). The host's `usb` flag in
  the touch command stays: it says whether a USB touchscreen is attached, and
  every command there is has one.
- `docs/native-touch.md` and `docs/architecture.md` describe the USB path only.

### The app's elements are grey, not blue
- Every blue in Henge came from one place: `Desk.accent` and `Desk.accentLight`
  (`ios/Henge/Theme.swift`) took the hue of the Mac's screen light and drew the
  app's controls — Start, the tab pill, links, toggles, progress — in it, so a yellow
  wallpaper made the whole interface yellow-blue. The derivation now takes the
  saturation out and keeps only the depth: grey at the same brightnesses (1.0 on
  the dark page, 0.52 deep on the light one, and the 0.92 / 0.45 a screen that names
  no hue already had), in `accent`, `accentLight`, `accent(from:)` and the blend's
  light ends alike — so a swap still blends its depth during the flight, just
  between greys. The light behind the hero preview is still the screen's own
  colour (`Desk.glow`, `blendGlow`): the Mac's screen stays the only colourful
  thing on the page, its controls no longer borrow its hue. Good, warn and bad
  are untouched: they were never blue.

### Pressing Start scales up at once, with no scroll to the top first
- A start used to bring the page to its top through its own animation first — a
  `pendingStart` wait in `HomeView` that scrolled the page up, held the picture until
  it landed, and only then let the root fly it — so pressing Start scrolled the page
  and *then* scaled the preview up. That pre-scroll is gone: Start now hands straight
  to the root (`start`), and the flying copy leaves from the hero picture's own
  rectangle wherever the page currently sits. The measurement that only existed to
  tell "it is coming up" from "it was already at its top" (`contentTop`,
  `HomeTopKey`) goes with it.

### A clean shutdown answers the Mac's own "Are you sure?" dialog
- Tapping Shut Down pressed the virtual power button and stopped there: macOS answered the
  press the way it answers a real one at the desktop, by putting up its own "Are you sure you
  want to shut down your computer now?" dialog and waiting — under Henge's shutting-down card,
  where nobody could click it — so a clean shutdown asked once and then waited for ever, and
  only Force Shut Down ended the Mac. Henge has already asked the user once (its own
  confirmation), so the press now answers the guest's dialog itself: `hv_vm_power_button`
  (`host/vm.c`) sends Return over the USB keyboard a few times in the first seconds, while the
  dialog is coming up on the emulated Mac; once it is confirmed the guest tears down and a
  stray Return has nothing to act on.
- A guest an app holds up has the same shape the other way round: an app that will not quit
  ("Safari is stopping shutdown") replaces the shutdown with LoginWindow's Retry/Cancel
  dialog, again under Henge's card, and the card offered only Force Shut Down — cut the Mac
  off or wait out the 90 seconds for the log line. The card now carries Cancel Shut Down
  beside Force: it stops the shutdown wait, drops the card and sends Escape, the guest
  dialog's Cancel key, so the Mac stays on and the session carries on as it was
  (`cancelShutDown` in `ios/Henge/SessionView.swift`).

### A minimized Mac shows its picture, and a swap changes its words and colours with its picture
- Switching Macs snapped both titles again: the settled page runs under a cancelled
  transaction (`.transaction { $0.animation = nil }`), which also stripped the
  minimized row's blur-in, and the hero's title followed `chosen` at the tap — before
  the flight had started covering the slot. Both are restored: `DeskTitleBlur`
  restores the flight's own animation when a surrounding transaction cancelled it
  (mid-flight only), so the row's title blurs in on `swapProgress` again; and the hero
  again holds the leaving Mac's title and version until the flight is actually
  running (`MacHero.leaving`), cutting to the new Mac's words in the same frame the
  flying picture starts covering the slot — instantly, no fade.
- The rows under Other Macs drew their saved picture only while a swap flight involved
  that Mac — at rest each row was the grey slot alone, so a minimized Mac showed no
  preview at all. A row now draws its Mac's picture at rest (`rowPicture` in
  `ios/Henge/HomeView.swift`), with the grey slot only behind it while the picture is
  away flying.
- Each Mac's screen light is tagged to the Mac (`DeskGlow.color(for:)`,
  `ios/Henge/Theme.swift`, keyed on its preview picture's stamp), so a swap knows the
  incoming Mac's glow and accent before the flight starts instead of measuring them when
  it lands: the incoming glow is tagged at the tap, and the accent blends between the
  two Macs' tagged glows over the flight on its own progress (`Desk.blend`,
  `HomeView.deskAccentNow`), riding the `deskAccent` environment into the hero's Start
  button (`DeskButtonStyle` takes the palette a swap is blending to). The landing hands
  over in one frame — the incoming glow is recorded first, then the flight is cleared
  with no animation — so the colour change runs once, not again from the hero's task
  re-recording its glow afterwards (`DeskGlow.set` also stands down when the colour
  recorded is the one already on show).
- The hero's title and version (its summary line) change with the image swap at the
  perfect frame, with no fade: the hero keeps reading the leaving Mac until the flight
  is actually running, then the incoming Mac's words cut in instantly in the same
  frame the flying picture starts covering the hero slot — never before the picture,
  never faded in, never lingering underneath. The
  minimized row's title, which used to snap when the settled page changed hands at the
  tap, now blurs in like a page title (`DeskTitleBlur` at the flight's progress,
  `rowTitleProgress` in `ios/Henge/HomeView.swift`), clear as the flight lands.
- Effects that belong to the page stay through a swap: the hero's glow now draws behind
  the empty preview slot too — blended between the two Macs' tagged glows on the
  flight's progress (`Desk.blendGlow`) — instead of going out with the picture while
  the overlay carries it; and the iPad scroll edge under the tab pill is exempt from
  the settled page's cancelled transaction for the swap, so it rides the flight
  instead of freezing with the page underneath.
- The tab pill fade-switches with the Start button during a swap, instead of waiting
  for the landing and switching instantly: the pill lives outside the page and read
  the recorded glow directly, which only flips when the flight lands (`switchTo`).
  The Home page now publishes the same accent blend it already gives its own Start
  button (`Desk.blend` via `deskAccentNow`, republished as `DeskAccentBlend` to the
  root), and the pill's chosen label and highlight draw in it — nil at rest, the
  recorded glow's accent as always.
- In light mode the accent for text and symbols now darkens *during* a swap, instead
  of only when it finished: `accentLight`'s ends are dynamic colours (dark 1.0,
  light 0.52 brightness), and the blend resolved them in the current trait, so in
  light mode it eased brightness *up* toward 0.52 for the whole flight and darkened
  only in the landing frame, when the page stopped answering the blend and answered
  the glow directly. `Desk.blend` now resolves both ends in the trait in force and
  lerps the numbers, so light mode darkens throughout and lands exactly on
  `accentLight`'s own value.
- The accent still cut instead of travelling during a swap, despite all of the above: the
  blend is read from `swapProgress` *inside* the settled page's cancelled transaction
  (`.transaction { $0.animation = nil }`), and nothing restored the flight's animation there —
  the titles carry their own restore (`DeskTitleBlur`), the palette had none — so the flight's
  animation was stripped exactly where the colours are computed, and the accent jumped between
  its end colours. The settled page now restores the flight's own animation mid-flight only,
  the same restore the titles carry, so the palette changes *during* the swap, not at its end
  (`ios/Henge/HomeView.swift`).
- The shutdown close had the old tab-switch defect at its bottom edge: both the closing
  session and the page returning under it scaled at the default centre anchor, so their
  bottom edges rode up for the whole spring and the bottom of the interface appeared late —
  and the start's fade-out lost its bottom early the same way. Both layers are anchored at
  the bottom now (`pages` and the session in `ios/Henge/HengeApp.swift`), on the one line
  they settle on together.
- The Keyboard settings page's title sat glued to its card: it was the one pushed page with no
  section heading, so no heading padding stood between `DeskSubtitle` and the first option.
  The page is headed sections now — `DeskHeading` above each card, the same 18 above and 12
  below every other heading in the app (`ios/Henge/SettingsView.swift`).
- Settings › Keyboard gained a keyboard language choice — Automatic (the default), US,
  British, German, French — and every keystroke Henge sends is translated through it: the
  on-screen typer and `typeSlowly` press the physical key and Shift state that make the guest
  — reading them through its own matching input source — produce the character meant, letter
  rows included where they move (QWERTZ, AZERTY). The choice is read at each keypress, so it
  applies in a running session at once, and the note under it says as much
  (`ios/Henge/Input.swift`, `ios/Henge/SettingsView.swift`).
- Automatic follows the Mac itself: the guest helper reports its current input source
  (`/.henge/keyboard`, at startup and whenever it changes; `tools/henge-agent.m`), the host
  stores and hands it over (`host/share.c`, drained in `Sharing.bridge()`), and Henge matches
  it to a layout — German, French/AZERTY, British, US — and translates through that. Until
  the helper has reported, or for a source none of the offered layouts match, US stands in;
  a manual choice always overrides (`ios/Henge/Sharing.swift`, `ios/Henge/Input.swift`).
- The Details page no longer tells you the Mac's keyboard layout must be U.S. — for the
  guest helper setup or for fixing Apple Sign In. With the layout choice above, what Henge
  types lands as typed in any of the offered layouts, so the requirement is gone
  (`ios/Henge/SessionView.swift`).

### The tab pill fades with the page on boot and shutdown
- The page and the iPad scroll edge faded out for a start's flying preview and back in
  behind the closing session, but the tab pill never took that fade: it stayed lit over
  the preview while a Mac started — floating at the top on iPad, a row at the bottom on
  iPhone — and on the way back it was simply revealed at full strength under the fading
  session, ahead of the page it belongs to. The pill now rides `pageHidden` exactly as
  the page does (`tabBar` in `ios/Henge/HengeApp.swift`): the flight's ease takes it out
  with the page and the close's swap brings it back with the page, and while it is out it
  takes no touches. A start with no preview to fly (or none recorded) hides the page the
  same way, so the pill's return on close matches the page's there too.

### The upright tools arrive from under the Mac, closer together
- The portrait session's row of tools slid in from the bottom edge of the window, which is the
  trackpad's: a long climb up from below the app that read as the app's controls rather than
  the Mac's. It now rises from just under the Mac's screen where it belongs — 22 points down
  and scaled to 0.88, growing back to full size as it lands — and leaves the same way
  (`ios/Henge/SessionView.swift`).
- The row is 26 points narrower than the pad, so the six tools stand closer to each other
  instead of stretching across the whole width (`ios/Henge/SessionView.swift`).

### A walk of the page tables is remembered
- A TLB miss walked four levels of descriptor before it could fill a slot, and the TLB's 32768
  slots are 512 MB of 16 KB pages, so on a working set larger than that the slots are taken back
  continuously and every one taken back was a walk thrown away. `core/mmu.c` now keeps what a
  walk found, in 1024 sets of four ways per CPU (a set one 128-byte cache line): the physical
  base, the mapping's size, its MAIR attribute and the permission bits. A hit is that line
  instead of three dependent descriptor reads, each of which looks its physical address up in
  `m->ram` (`read_desc`); misses, faults and the MMU being off are unchanged.
- It is keyed on what a walk reads, so a change to any of it misses by itself: the regime's table
  base (two address spaces sharing a VA never see each other's walks, and a process switch costs
  nothing), the page at the granule in force, and `TCR ^ MAIR ^ SCTLR.WXN`. `xnu` flips the PAC
  enables on every process switch, which is why `SCTLR` is in the key by its WXN bit alone: a key
  holding the whole register would miss for every page each time. Permissions are worked out
  again from the cached AP bits by `walk_perms`, which the walk itself now uses too, so PAN and
  the EL asked about stay the caller's.
- It is dropped exactly where the TLB entries it stands for are: a TLBI of one page clears that
  page's set, a range clears its pages (and, wider than the cache, bumps the half's generation),
  `hv_tlb_flush` bumps both halves, and `hv_tlb_flush_user` the user half. Another CPU's drop
  clears it inside the same `walk_seq` window the TLB entries are cleared in, so a fill that
  raced the drop is retried or left to that CPU. `hv_tlb_check_all` (`HV_SWITCH_FLUSH=2`) walks
  the page tables itself, since a cache is what it exists to catch out. `HV_WC=0` turns the cache
  off, for telling its answer from a walk's.
- `HvStats` counts the walk cache's answers (`wc_hits`, `wc_misses`), printed with `refills`
  and `fetch walks` under `HV_STATS`, so a run can say how many of its walks the cache took
  instead of only how many refills it did. A miss that faults counts as a miss: faults are not
  cached, so every one of them walks. `tests/test_mmu.c` checks the two counters.
- The cache is keyed on the address the walk translates, not the raw VA (`wc_va` in `core/mmu.c`):
  TBID turns TBI off for fetches, so a tagged VA a data access walks (top byte ignored) faults as
  an address-size error when fetched, and the two must not share an entry. Tag bits above 55 are
  cleared where the walk ignores them, so two taggings of one address are one walk. A page TLBI
  drops both taggings' entries, since it names a VA, not an access type. `tests/test_mmu.c`
  covers the TBID case both ways round.
- The state word is a hash of what a walk reads, not `TCR ^ MAIR ^ WXN`: fields of the two
  registers can cancel under XOR (a TCR bit and the same MAIR bit), sharing an entry across two
  different walks. The fields are mixed in one at a time now, and the granule is in the tag as
  well as the set index, so an entry made at one granule cannot answer a walk at another. Both
  are covered in `tests/test_mmu.c`.
- The drops are now the ones the TLB entries get, in full, and no wider: a process switch bumps
  only the old space's generation slot (`wc_bgen`, hashed by table base), so other spaces' walks
  survive it — bumping the whole half on every switch (5–27K/s in a busy window) had collapsed the
  hit rate from 85% idle to 20–40% busy, which is most of why the cache showed no gain. An ASIDE1
  (`hv_tlb_flush_user`) bumps only the named ASID's base, and the kernel half under TTBR1 is a
  different base again, untouched. `hv_mmu_walk` brackets its own walk in `walk_seq`, so an
  insert from a caller that does not bracket (the translator's cross-page lookup, a stats walk,
  an AT or IC IVAU scan) lands inside the window a remote TLBI checks instead of overwriting a
  drop that raced it. `walk_begin`/`walk_end` count depth now, so the nested brackets keep one
  window. All three are covered in `tests/test_mmu.c`.
- The bracket around a walk is one, not two: the TLB-miss paths (`hv_mmu_access`, `hv_mmu_fetch`,
  `hv_tlb_refill` and the light refill in `hv_ijc_resolve`) used to open their own `walk_begin` /
  `walk_end` around a walk that `hv_mmu_walk` brackets itself, so every miss paid the window's
  bookkeeping twice over. They take one window now (`walk_fill` in `core/mmu.c`), which spans the
  lookup *and* the fill it ends in — it has to: a remote TLBI's race check (`walk_seq`) is about
  the fill's install, so a window that closed between the walk and the fill would let a stale
  install survive the drop. Callers that only ask for the answer keep `hv_mmu_walk`'s own window.
  The depth counter stays, so a bracket inside another still keeps one window.
- `HvWalk` now also carries what the answer was derived from (`ap`, `ap_table`, `uxn`, `pxn`,
  `level`), which is what lets a hit work the permissions out again.
- `sizeof(HvCpu)` grew by 128 KB per CPU, so an Instant Resume snapshot saved before this build
  is refused (`host/snapshot.c` mixes it into the format's fingerprint) and the Mac starts
  afresh once.
- `tests/test_mmu.c` covers it: a hit answering as the walk did at each EL and PAN state, the
  block size and level coming back with a hit, MAIR and WXN changes missing without a flush, a
  page TLBI and a whole flush dropping it, two address spaces at one VA, another CPU's drop
  landing and the walk race around it, and `HV_WC=0`. The test's page-table arena grew from 1 MB
  to 4 MB for the roots those add.

### The built-in panel says it is built in
- The display page's tagged attribute list now carries two entries: tag 16 `BuiltIn` = 1
  and tag 55 `DisplayID`. `createDisplayAttributes` publishes tag 16 as the
  IOMobileFramebuffer property `BuiltIn` (presence ivar +0xe53, value +0xecd); tag 55
  was already written. Without `BuiltIn` the panel carries no sign that it is the
  machine's own display, so userspace does not use the cut-out in the panel description
  that `DisplayID` names.
- The list sits at the same offset, +0x80 -> +0xc00, and the mode list at +0x208/+0x210
  is untouched: the resolution and the selected mode stay.
- `tests/test_pvg_mapper.c` checks both entries, their order, the count, and that the
  driver's start clearing the count brings both back.
### A Mac stopped as it started leaves no failure behind it
- Shutting down a Mac that was still on "Mac is starting" closed the session, but the session
  spent its closing fade in the engine's terminal state: `henge_vm_stop` puts the Mac in state 2
  with the danger sign's branch of the veil, so the wheel and its line turned into the warning
  ("The Mac stopped") and the stopped Mac's card came up under them — a failure screen over a
  Mac the user had simply turned off. A close the session asked for itself now says so
  (`closing`): the veil keeps the line it was showing and the stopped card stands down, and a
  start still under way when the tap lands is dropped instead of booting a Mac with no session
  to show it (`ios/Henge/SessionView.swift`).
- The session's close blurred it out into the page, and that blur was opaque: with the alpha
  ignored, every line of text on the session — the stopped card's, the boot veil's, the
  controls' — smeared into solid blocks as it scaled down. The close fades the session out and
  settles it a little smaller with no blur, and the fade carries the close on its own
  (`ios/Henge/HengeApp.swift`).

### The helper is its own login item, and says whether launchd is running it
- General › Login Items listed the helper's background activity as **sh**, with "Not running
  in background": the LaunchAgent ran `start-helper.sh`, and macOS names a background item after
  the program it runs. The item is now the helper itself — `Henge Sharing Agent.app/Contents/
  MacOS/henge-agent` when the bundle verifies, the loose `henge-agent` otherwise — so it is
  listed as Henge Sharing Agent, and `KeepAlive` restarts it when it exits non-zero instead of a
  shell looping every two seconds. The wait for the session (AppKit, the pasteboard and the
  shared folder's mount need a window server session) moved into the helper
  (`waitForSession`, up to twenty seconds), so the login item needs no shell in front of it.
- The set up command now says whether the helper it just started has launchd as its parent,
  which is what "starts with the Mac" means, and names the login item to allow when it does not;
  it starts a helper itself only when launchd started none. A Mac that updates re-runs the
  command once, which also deletes the old `start-helper.sh`
  (`host/share.c`, `tools/henge-agent.m`, `docs/native-touch.md`).
- `test_share` now makes its temporary directory under the current directory: a Unix socket's
  address is bounded and a build machine's build directory is deeper than that, so the test
  could not start its server there (`tests/test_share.c`, `tools/check_install_script.py`).

### Native touch stops waiting for a screen answer that is not about the screen
- The USB touchscreen's setup ended by waiting for `NSScreen.touchCapabilities` to
  report the display as multi-touch, and reported `timed out waiting for the desktop to
  adopt the touchscreen (screen 1: no touch)` when it did not. That is not a per-display
  answer: Apple's TN3212 says it "returns true for all displays when a touch-capable
  Sidecar display is connected" and tells apps to handle events whatever the input
  source rather than check it. In a guest with no Sidecar screen it reads false on a
  display whose digitizer the guest's own HID stack had already accepted -- which is the
  state this setting had been stuck in, with the association phase passing and the last
  one always timing out.
- The setup now ends at the third phase -- the previous device detached, the new one
  attached, its event service created carrying the display's UUID -- because that is the
  last thing the guest can see for itself, and the digitizer's own reports are the test.
  helper.log records, once: the screen's own touch answer, the event service's name, and
  the `Transport`, `BuiltIn` and `DisplayIntegrated` macOS set on it, so a run that
  touches nothing still says what the desktop made of the device
  (`tools/native-touch/USBTouchTransport.swift`,
  `tools/native-touch/SystemNativeTouchDevice.swift`, `tools/henge-touch-agent.swift`,
  `docs/native-touch.md`).

### The start leaves from the hero's own place, with its corners, and the tab bar answers a finger
- The start's flying preview read as a plain rectangle: its clip ran before an opaque blur, and
  the blur filled the hero's rounded corners back in the moment the flight began. The blur is
  inside the clip now, so the copy leaves with the picture's own 18-point corners and keeps
  them all the way out (`ios/Henge/HengeApp.swift`).
- A start brings Home to its top first, through the page's own scroll animation: the copy
  leaves from the hero picture's rectangle in the window, and that rectangle is only there
  while the page is not scrolled past it — scrolled down, the picture flew in from below the
  fold. Whether the page moved at all is read off the page a frame later, so a page already at
  its top starts its picture at once rather than waiting out a scroll that never happened
  (`ios/Henge/HomeView.swift`).
- The page behind the flying picture fades and settles a little smaller over the flight's own
  run, with no blur: the blur moved the picture the copy had just left, which read as a cut
  rather than one movement. The scale-down stays (`ios/Henge/HengeApp.swift`).
- Pressing the pill of the page already on scrolls that page up to its title as well as popping
  its stack, as pressing a tab does in iOS. Install takes the same token, and had none before
  (`ios/Henge/HomeView.swift`, `ios/Henge/SettingsView.swift`, `ios/Henge/InstallView.swift`).
- The tab bar's highlight is one capsule placed from the three pills' measured frames instead of
  one carried by matched geometry: a drag across the bar rides the highlight between the two
  pills the finger is between, the tab under it becomes the tab, and the whole bar comes up to
  1.1 while the finger is on it (`ios/Henge/HengeApp.swift`).
- The drag now actually wins the touch, which it never did before: the drag was a plain
  gesture over the tab buttons, so the buttons took the touch — the view changed on the
  press, the highlight stayed put until the lift, and a held bar never rose, because both rode
  on the drag's own state. The bar carries a simultaneous zero-distance drag and tap on the
  padded bar itself, hit-testing over the whole capsule: the touch sets the finger's position
  and the bar's rise the moment it lands (a hold included), and the highlight slab is stripped
  of any transaction, so it rides the hand exactly instead of trailing a frame behind it
  (`ios/Henge/HengeApp.swift`).
- In the light appearance the bar's grey is a middle ground between the page's near-white and the
  darker shade it wore first, so the pill stands off the page without reading as a hole in it
  (`Desk.pillShade`, `ios/Henge/Theme.swift`).
- "Other Macs" sat a little further from its list than every other heading in the app sat from
  its card: the heading's own paddings were doubled by the page section's 14-point spacing.
  The section stack is zero-spacing now, its gaps each view's own bottom padding, so the
  heading stands exactly as it does everywhere else (`ios/Henge/HomeView.swift`).
- The session overlay's paste button wore `Desk.raised` — flat dark grey, 35/38/47 in dark
  appearance, nearly the session's own black — for its bordered circle, and vanished against
  the screen. It is mid-grey at 15% in either appearance now (`Desk.pasteHighlight`,
  `ios/Henge/Theme.swift`), so the circle reads clearer on a pale page and on the dark screen
  alike.
- The tab bar's rise scaled only the buttons: the scale sat inside the bar's paddings and its
  capsule background, so the labels came up and the pill stayed the old size under them. The
  scale is the outermost modifier now, capsule, paddings and all inside it, so the whole bar —
  background included — grows together (`ios/Henge/HengeApp.swift`).
- The highlight now rides the finger's *travel*, not its landing point: it was placed at the
  finger's x the moment the touch landed, so starting a drag on a pill away from the chosen
  one teleported the slab onto the finger. It is driven by the drag's translation from the
  chosen pill's centre instead — where it stood until the hand moves, then following the hand
  exactly, like iOS's own segmented controls (`ios/Henge/HengeApp.swift`).
- The scroll edge under the pill scaled down with the page while a start flew, pulling its top
  edge off the window's top and leaving a bare strip of page colour above the gradient's 80%
  top. It fades with the page now and never scales: it stays pinned to the top edge while the
  page settles smaller behind it (`ios/Henge/HengeApp.swift`).
- A kernel panic during boot spun on "Mac is starting" for ever: the danger sign only came up
  once the engine reached its stopped state, but a guest wedged in its panic trap never stops —
  the engine still reported it running, with one of three CPUs not yet halted, translating
  nothing and drawing nothing. The boot veil judges CPU count now: fewer CPUs on than the boot
  was given, held for five seconds with no frame drawn, is a failed boot, whatever the engine
  calls it, and shows the danger sign over "This Mac isn't starting" with the log pointed at
  for the reason (`ios/Henge/SessionView.swift`). The five seconds are the decision's grace —
  secondary CPUs come on one by one in a healthy boot, and at three seconds the judge was
  killing boots still on their way up.
- Share log's icon and text sat above the centre of their capsule no matter how the button
  was framed: a `Label` centres icon and text on the text's baseline, and
  `square.and.arrow.up`'s glyph sits high in its own bounds, so the pair rode up. The button
  now composes the icon and words by hand (`shareLogLabel` in
  `ios/Henge/SessionView.swift`) — an `HStack` on one centre line, dead centre in the capsule
  either way it is framed. The stack centres the glyph's bounds, and its ink sits low in
  them on the device, so the glyph alone rode a point under the words; it carries a
  1-point nudge up onto the ink's line.
- A Mac that shut down for good closed the session at once instead of leaving its stopped card
  on screen: `run` reads the exit outcome the moment the guest stops, and a clean shutdown
  goes through `finish` — the forced shutdown's own path, straight to the Macs list — so there
  is no "Mac shut down" card to dismiss or restart from. A restart, a panic and every other
  end keep the card: those are news (`ios/Henge/SessionView.swift`, `ios/Henge/StoppedMacView.swift`).
- Shutting down early in boot left Home lagging badly for seconds afterwards: `finish` captured
  a preview frame synchronously on the main thread before stopping the machine, and an early
  boot's framebuffer is mid-write, so the snapshot waited on the very CPUs being torn down —
  the close animation and every Home redraw behind it stalled on that wait. Before the screen
  is up there is no frame worth saving, so the capture is skipped there; a later shutdown
  still saves its last frame as it always has (`ios/Henge/SessionView.swift`).
- The same capture lagged Home after *every* closed guest, not only early boots: a later
  shutdown still ran `saveNow` synchronously on the main thread, so the framebuffer snapshot,
  the JPEG encode and the colour average all sat directly in the close animation's path — the
  session's fade-out and Home's return waited on them. `finish` now saves through `save(for:)`,
  the detached utility task the periodic save already uses, so the last frame is still saved
  and the close no longer waits on it (`ios/Henge/SessionView.swift`).
- Closing from the failed-boot veil flashed "Mac is starting" back for a beat: the danger
  branch was gated on `!closing` to keep a closing session from turning *into* the error, so
  the moment `finish` set `closing` the failure condition went false and the veil fell through
  to its starting branch for the rest of the fade. The error branch now also holds while
  closing — the veil keeps showing the error it was already showing, and a session closed
  while still starting keeps its starting line (`ios/Henge/SessionView.swift`).
- Dragging across the tab pill outran the finger: the highlight was interpolated between
  neighbouring pills by the finger's absolute position, and the pills are unequally spaced
  (Macs → Install is a shorter hop than Install → Settings), so the slab stretched and
  compressed the travel — moving from Macs toward Install already put it on Settings while the
  hand was still over Install. It is the anchor pill's own rectangle shifted by the drag's
  translation now, one-to-one at every point: the slab is exactly as far along as the finger
  is, wherever the drag started — and clamped to the row the pills span, so a finger running
  on past the last pill parks it there instead of carrying it out of the bar. The page switches
  the instant the finger reaches a pill, as it always did: the settle-and-wait commit that
  replaced it is gone, and with it the teleport that came from re-basing the slab onto each
  newly chosen pill while the finger was still down — the anchor is fixed when the drag begins
  and nothing mid-drag moves it (`ios/Henge/HengeApp.swift`).
- The moving slab kept the starting pill's size for the whole drag, so it only took on the
  selected pill's size when the touch left and the anchor re-based at rest. Its width and
  height now blend from the pill being left to the one being entered, by how far across the
  hop between their centres the hand has got — morphing during the crossing and exactly the
  entered pill's size on arrival, with no jump at the lift (`ios/Henge/HengeApp.swift`).

### The built-in panel has a DisplayID
- The display page carries a tagged attribute list: a count at +0x7c, the entries' byte
  offset at +0x80, and entries of {u16 tag, u16 words, u32 values[words]}. macOS 27.2's
  `createDisplayAttributes` walks it from the page pointer and keeps each value in its own
  ivar; tag 55 is `DisplayID` (+0x2f60), published as the IOMobileFramebuffer property of
  that name — the identity macOS matches the built-in panel's description, and the cut-out
  inside it, by. Henge wrote no entry, so the guest had no DisplayID at all.
- A model with its own screen now writes that one entry (`devices/pvg_lite.c`), with the
  DisplayID of a real panel of the same size (`hv_platform_model_display_id` in
  `devices/platform.c`: 0xa04e, the 14-inch PROLED XDR panel of a Mac14,5; 0xa052, the
  13.6-inch Liquid Retina of a Mac14,2). The mode list at +0x208/+0x210 is a separate
  table: the resolution and the selected mode do not change.
- `setupSharedState` zeroes the count once, when the driver starts; the device's poll puts
  the list back if it is missing. The old driver (macOS 14 seen) reads no list, so it keeps
  none.
- `tests/test_pvg_mapper.c` checks the entry, its offset and that the mode ladder stays;
  `tests/test_platform.c` checks the two panel IDs.

### The power button reaches macOS again
- Shut Down's press was a 150 ms pulse on PL061 pin 3. An emulated Mac can take longer
  than that to run its interrupt handler, so it read the line after the press had ended
  and macOS never saw one — the guest never began a clean shutdown. The line now stays
  high until the guest reads the data register, as Firecracker's power button does, with
  a 3-second fallback (`devices/pl061.c`, `host/vm.c`).
- The host also presses pin 6: Virtualization.framework's own device tree names that line
  as the key, while QEMU's vmapple names pin 3. Only a line the guest enabled an
  interrupt for can raise one, so pressing both costs nothing (`host/vm.c`).
- `tests/test_devices.c` covers a held press ending with the guest's read, and the press
  on pin 6.

### The boot veil arrives and leaves on its own, and Shut Down during a start just stops the Mac
- The boot's status line now rises and fades in like the Home page (98 % to full, the
  shared appear spring), and fades out before the Mac's first frame fades in, so the two
  never crossfade over each other. Its title is 32 point semibold instead of 34 medium
  (`ios/Henge/SessionView.swift`, `ios/Henge/Theme.swift`).
- Shut Down while the Mac is still starting ends it at once, with no question: the guest
  has no apps to close and does not answer its power button yet. The engine, not the
  view's polled state, decides whether a Mac was running (`ios/Henge/SessionView.swift`).
- When every CPU is off but the engine still reports it running, the shutdown card ends
  after two seconds and cuts the power, instead of waiting out the 90 seconds
  (`ios/Henge/SessionView.swift`).
- A stopped Mac no longer springs the whole session: the stopped card carries its own
  animation, so the screen's frame and the veil do not move with it
  (`ios/Henge/SessionView.swift`).
- The JIT overlay's blur fades with an ease instead of the shared spring, whose overshoot
  banded the page's gradients as the radius settled (`ios/Henge/HengeApp.swift`,
  `ios/Henge/JIT/JITSetupView.swift`).
- The start's flying preview grows faster (0.4 s) and eases in and out; the black rises
  with it sooner, and the session takes over at 640 ms (`ios/Henge/HengeApp.swift`).

### A notched Mac's product node carries what macOS draws the island from
- The display identity Henge wrote into `/product` was the iPhone's
  (`island-notch-location`, `thin-bezel`, `display-corner-radius`, from UniXNU's D94AP
  profile). macOS does not read those for the island. A real Mac17,13's product node
  (`DeviceTree.k114sap`, macOS 27.2.1) carries `partially-occluded-display = 1` — the
  camera housing the menu bar wraps and the Dynamic Island sits in — with
  `has-round-cornered-mac-display`, `oled-display` and `supports-burnin-mitigation` at 1
  (`host/dt_fixup.c`). A model with a cut-out now gets those four, the occlusion key first;
  the iPhone keys are rewritten only where a tree already has them.
- Only one property could ever land: the final ADT's published slack is 64 bytes, which
  fits one 4-byte property, and the insert also refused a `/product` that is the tree's
  last node. `room_after` takes up to 160 bytes — the four properties — from the zero
  padding after the published length, and stops at the first nonzero byte
  (`host/dt_fixup.c`).
- Mac17,13 is the 2026 14-inch PROLED XDR M5 Pro, and its own tree names the board
  `K114sAP` — not the notched 2025 14-inch `J714sap` it claimed (`devices/platform.c`).
- The tests cover the four keys, their order, and a model with no cut-out; the panel and
  board tests cover `K114sAP` (`tests/test_dt_fixup.c`, `tests/test_platform.c`). Not run
  against a guest: a boot's log should say `/product gains partially-occluded-display`,
  and the taller bar with the island is the check.

### The action buttons take the tab pill's palette, and the tab pages come up whole
- `DeskButtonStyle` — Start, Resume, Install, Download and Install, Turn On JIT, Back — takes the
  tab pill's palette: a thin-material background, a 24% accent tint, and `Desk.accentLight` for
  the label instead of white on solid blue (`ios/Henge/Theme.swift`).
- A tab's page comes up from 98 % again as it fades in, anchored at its bottom instead of its
  top: anchored at the top, the scale pulled the page's bottom edge up for the whole spring,
  and the bottom of the interface was missing until the animation ended
  (`ios/Henge/HengeApp.swift`).
- The scroll edge under the tab pill is the page's gradient alone. Its variable blur is gone,
  and with it the helper that drew it (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).
- `Desk.accentLight` keeps its light value on the dark page and goes deep on the light one,
  so accent text, the chosen tab's label and the buttons' labels read on the pale page
  instead of nearly matching it (`ios/Henge/Theme.swift`).
- `host/dt_fixup.c` declares `adt_node_name` with the helpers at the top, so the new
  `createDisplayAttributes` walk can call it before its definition and the build passes.

### Starting a Mac zooms the hero's preview to the screen
- Starting a Mac covered the page with a fullscreen opening before anything moved — it
  killed the page behind it. The opening is the launcher's now
  (`ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`): the page blurs out and scales
  down, and the hero's preview flies from its own place in the card — same picture, same
  corner radius — to cover the screen, blurring into black on the way.
  Then the session takes over, black, and "Mac is starting" appears over it — the subtext
  about CPUs working is gone. Without a preview to fly, or with Reduce Motion, the session
  opens with its own blur-in. The page unblurs as the session closes over it.
- The flying copy is the hero picture's measured rectangle in the window, and it keeps its
  own aspect as it grows until it covers the screen; its blur and a black over it rise as
  it lands, and the session appears under the black with no crossfade of its own. The old
  copy re-laid itself out inside a full-screen frame, and a second movement came in from
  the screen's left (`ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`).
- Choosing another Mac swaps the hero at once. The blur-out started after the choice, so
  the new data had already changed behind it (`ios/Henge/HomeView.swift`).
- The boot framebuffer picture (which only ever held the progress bar) and the fake Apple
  logo over it are gone (`ios/Henge/BootDisplay.swift`). When the GPU draws its first
  frames, the veil and the screen fade over each other into the live Mac, with no cut
  anywhere. If the guest died before it ever drew, the wheel is replaced by the danger
  sign (`exclamationmark.triangle.fill`), lifted above the stopped Mac's card.
- The fullscreen status is shared (`StatusOverlay`, `ios/Henge/Theme.swift`): the JIT
  connection's overlay and the boot's use the same wash, wheel and lines.

### The JIT connection's wash is darker and the blur deeper
- The JIT connection's overlay blurs the page to 24 (from 16) and lays a 45 % black wash
  over it, so the two lines read over anything behind them; the header sits closer to the
  subtext (9 points) and the wheel 24 above them
  (`ios/Henge/JIT/JITSetupView.swift`, `ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).

### Closing a session is the same swap it opened with
- Closing the session was a cut, and the removal transition that replaced that froze
  halfway for the same reason the Mac swap did: an update landing mid-flight (the glow a
  closing Mac records, for one) left the session's ghost hanging over the page. The
  blur-out is state-driven now: the session blurs back into the page over the swap spring,
  and leaves only once it is gone, whatever closed it
  (`ios/Henge/HengeApp.swift`).

### The scroll edge is the page's colour alone
- The scroll edge under the tab pill tried materials, then one variable-radius backdrop
  blur under a colour gradient — every blur read as a wide gray slab over the black page.
  It is the gradient alone now (`ios/Henge/HengeApp.swift`): the page's own colour, 80 %
  at the very top to 0 at the edge's bottom, so content sliding under the pill dissolves
  into the page. Nothing lightens, no hard cut.

### Switching Macs swaps without an animation
- Picking another Mac in Other Macs was a hard cut of the whole hero, and the blur swap
  that replaced it — whole block, then picture and titles only — read as everything
  darkening mid-swap, and fought the glow the new Mac's preview records into `DeskGlow`.
  The blur is gone (`ios/Henge/HomeView.swift`): the hero, its titles and the rest of the
  block change at once, and the app's recolour follows the screen as before.
- The later whole-card unfold ran the swap at about 10 fps: the outgoing card was a full
  second copy of the hero — its preview re-decoded and re-averaged on every frame under
  the glow's live blur — drawn over the incoming card scaling and fading with it. The
  swap is the pictures now (`ios/Henge/HomeView.swift`): the incoming Mac's already-loaded
  preview rises out of its row to cover the hero slot while the outgoing picture shrinks
  down into the row it now owns, both corners adapting as they cross. The page changes
  hands underneath the flight — the names, the tiles and the list settle with the choice
  at once, never animated — so only the two pictures move, on the GPU, in one state
  flight: an update landing mid-flight can only snap to the settled page, never freeze
  halfway. The row pictures are the Macs' own previews at last, and the flight's
  endpoints are the measured rectangles, so the picture leaves from exactly where the
  tapped row's picture stood.

### The settings' notes keep off the line above them
- A note that followed a divider — the second caption in the Mouse and Trackpad and
  Performance cards, the Keyboard page's — sat right against the line. `SettingsNote`
  carries a little room above it now, on every page that shares it
  (`ios/Henge/Theme.swift`).

### The JIT connection's screen: a hard blur, no card, a plain wheel
- The JIT connection's overlay dropped its card: the two lines sit wide over the blurred
  page, which now blurs to a bigger radius (16, from 6) so the frozen state reads at a
  glance, and the whole thing — blur, wheel, lines — fades in and out with the
  connection instead of cutting. The wheel lost the accent colour: a plain indicator over
  the blur
  (`ios/Henge/JIT/JITSetupView.swift`, `ios/Henge/HengeApp.swift`).
- The two lines are sized like a setup screen's own: a large, light header (34 pt) and a
  17 pt line under it, sitting a little closer together than the reference keeps them
  (`ios/Henge/JIT/JITSetupView.swift`).

### Bonjour / mDNS bridge
- The Mac's Bonjour traffic reaches the local network and back: user-mode NAT has no
  multicast, so the engine takes the guest's mDNS packets (UDP to 224.0.0.251:5353,
  `host/net_slirp.c`) and hands them to the session (`MdnsBridge`, `ios/Henge/Sharing.swift`),
  which sends them on the device's network and feeds every packet it receives back in as an
  Ethernet/IP/UDP frame. A 300 ms hash of what we sent keeps our own packets echoed through
  another interface from coming back to the guest as news. Printers, AirPlay and Mac-to-Mac
  discovery now work inside macOS.
- From [JacobSalih/iDream](https://github.com/JacobSalih/iDream) (commit 8466b90, the Bonjour
  part of it).

### Mac17,5 is the MacBook Neo
- The laptop the picker calls Mac17,5 is the MacBook Neo, not a MacBook Pro: the
  identity picker's name (`ios/Henge/Machines.swift`) and the engine profile's product
  name (`devices/platform.c`) now say so, so About This Mac and System Information
  describe the machine it actually is. It has no M5 and no notch: the Neo ships with
  an Apple A18 Pro (6-core CPU, 5-core GPU) behind a 13-inch 2408 x 1506 panel at
  219 ppi with rounded top corners, so the profile's chip is now "Apple A18 Pro" and
  its panel is that panel with no cut-out. The identifier and board (`J700ap`) are
  unchanged.

### Native touch: a virtual touchscreen macOS sets up itself, with the USB device as the fallback
- The desktop refused to adopt the emulated USB touchscreen on every display
  association tried, external one included. The companion now takes its CoreHID
  path first: it publishes `Henge touchscreen` as a `HIDVirtualDevice` whose
  properties carry the display's UUID and `DisplayIntegrated` from creation --
  the shape a panel the machine carries arrives in, so macOS associates and
  adopts it itself, with no USB publication to observe and no association or
  adoption wait to time out. This is the path for a model whose own screen is
  the display (MacBook Pro 14-inch, iMac) and for an external one alike.
- When the virtual device cannot run -- the activation refused, or the desktop
  would not take it -- the companion falls back to the USB touchscreen
  automatically, and helper.log names the path it took and why the other was
  refused. The Accessibility permission the virtual device needs is no longer
  one of these waits: posting input is what macOS gates, and it raises that
  prompt only for a process TCC can attribute, so a Mac that does not offer the
  prompt lists nothing in System Settings however long the session waits (a
  build waiting there was reported as "no accessibility" for ever). The
  companion attempts the virtual device once, says the permission is missing in
  one helper.log line, and goes on with the USB touchscreen, which needs no
  permission at all; Details reports what that path does
  (`tools/henge-touch-agent.swift`, `docs/native-touch.md`).

### The tab highlight travels, and the pill rides the top bar's line
- The tab pill's highlight is one capsule now, matched across the three: tapping another
  tab slides the highlight over to it instead of crossfading, and a drag across the pill
  carries the selection with the finger — the slot under the finger becomes the tab live,
  the highlight following (`ios/Henge/HengeApp.swift`). Reduce Motion keeps the change
  without the slide.
- The pill sits flush with the safe-area top, on the same line as iPadOS's own top
  controls (the Stage Manager window buttons) instead of 6 points below them
  (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).

### The pill dissolves the content under it, the way iOS 26 does
- The iPad pill now has a scroll edge of its own: the page's colour at full strength at
  the top fades out downwards, and the blur's *radius* falls off with it — five material
  layers stack over the top of the screen, each clearing out one band lower down, so the
  blur is five deep at the top and one at the bottom edge, in depth rather than opacity.
  Content sliding under the pill dissolves into the page instead of meeting it. iPhone
  keeps the pill below the pages, over nothing
  (`ios/Henge/HengeApp.swift`).
- What the first cut of that edge got wrong, twice, from the device: first the material
  read as a grey band and the last layer's fade was clipped (every mask now completes
  inside the edge), and then the page-colour washes stacked with the colour gradient into
  a near-solid bar over the content. The washes are gone — the materials alone dim the
  content they blur, which is what a material is for — and the colour gradient holds solid
  only through the pill's zone before fading, so the lower half of the edge shows blurred
  content dissolving into the page
  (`ios/Henge/HengeApp.swift`).
- The edge also drew over a pushed page's navigation bar, hiding its back button (machine
  settings, Keyboard, Engine settings): it stands down while the visible tab's stack sits
  on a pushed page — each stack reports its push state, and the edge fades out and back
  with the push and the pop
  (`ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`,
  `ios/Henge/SettingsView.swift`).
- The Start button kept drawing the old accent until something else re-rendered its page
  (a hover, a scroll): a button style's body is not re-run when the page above it is, so
  reading `Desk.accent` there was read once and kept. The button styles observe the
  screen's light themselves now, the way the rest of the UI does — the Start, Install,
  Resume and Turn On JIT buttons all redraw the moment the glow is recorded
  (`ios/Henge/Theme.swift`).
- Why the Start button stayed behind the accent: the launch measured the last-used Mac's
  preview *before* the machines were collected, so it always measured nothing and the
  first frame drew the old value; and a frame a session saved was only measured by the
  hero's task, which could miss it. The launch measure now runs after the machines are
  collected, a frame is recorded the moment it is saved (`MacPreview.write`), and the
  hero's task watches the picture's stamp and the Mac together
  (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).

### The touch screen's Scan Time element declared a range of 0..-1
- Port 2's touch-screen face declares a Scan Time element (HID usage 0x56) as a 16-bit
  field whose logical maximum was written with the two-byte encoding: 0xffff there
  sign-extends to -1, so the element's logical range was 0..-1, which a HID parser
  rejects or clamps -- on the one descriptor the event driver reads before it will
  adopt a screen. Port 4's descriptor has no Scan Time at all, so it never showed the
  same trouble. The maximum is now declared in the four-byte form, 0..65535, which the
  field's own 16 bits can carry every value of: the report already truncates the
  sample to 16 (`devices/xhci.c`).
- The descriptor is 677 bytes now, still under endpoint 0's 2048-byte reply, which the
  build-time assert checks; the comments and the test that named 675 follow it
  (`tests/test_usb_touchscreen.c`).

### Launch died reading the screen's glow, and the scene configuration line was its last
- The crash at launch whose last line was `scene configuration asked for role
  UIWindowSceneSessionRoleApplication` was the new accent at work: `DeskGlow`'s own
  initializer took its fallback from `Desk.glow`, which answers `DeskGlow.shared` — the
  singleton it is initializing. The first access of the singleton, in the root view the
  scene's configuration brings up, re-entered its own initialization and died there. The
  fallback is written out instead
  (`ios/Henge/Theme.swift`).

### The accent takes the screen's light, and the glow is brighter
- The Start, Install, Resume and Turn On JIT buttons take the accent through
  `DeskButtonStyle`, but the recorded light only reached them after the hero had loaded
  its picture: the first frame drew the old value, and a new frame a session saved was
  never measured again. The launch now measures the last-used Mac's preview before
  anything is drawn, and the hero's recording task watches the picture's own stamp
  instead of the Mac's identity, so a new frame is measured too
  (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`).
- The hero's glow is stronger: the last frame's average colour fills wider and brighter
  behind the picture (0.2, spread further, `ios/Henge/HomeView.swift`).
- The app's accent is that light now: its hue, at the depth the fixed blue had
  (`Desk.accent` and `accentLight` are computed from `DeskGlow.shared`, and
  `Theme.accent` answers them). The hero records the measured colour, the app's root
  observes it, so a Mac with a new wallpaper recolours every page at once, and the choice
  comes back when the app opens again. A grey or dark screen names no hue: the theme goes
  monochrome instead — the accent a neutral as deep as the accent was, so white on it
  still reads — and a screen too dark to throw light draws no glow at all, for a dark halo
  over a pale card would read as a shadow
  (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/HengeApp.swift`).

### Native touch: DisplayIntegrated is gone, and the built-in display is named as the open question
- The desktop refused to touch the screen with `DisplayIntegrated` present and with it absent,
  on a built-in display either way: the registry showed it as Yes on the event service, beside
  `displayUUID`, while the screen reported "no touch", and the transport read as USB2 -- a real
  integrated touch panel on a Mac arrives over I2C/SPI, and an integrated flag on a USB device
  is not an adoption the desktop accepts. The write is removed, returning the USB device to the
  property set upstream's validation passed on: only `displayUUID`, on a display that reports
  itself external (`tools/native-touch/USBTouchTransport.swift`).
- A Mac whose identity has its own screen can still take touch by setting `HV_DISPLAY_EXTERNAL=1`
  (or a model without a screen), which puts the display back on the external answer; whether a
  built-in display can be made touchable from a USB digitizer at all is open
  (`docs/native-touch.md`).

### Version 0.3.5, and a commit that copies
- The app's version is 0.3.5 (`ios/Henge/Info.plist`,
  `ios/HengeJITHelper/Info.plist`).
- Tapping the version swaps it for the commit as before; tapping the commit now copies it
  to the clipboard, and the copy icon beside it is a checkmark while it says so. The
  version comes back after the same two seconds
  (`ios/Henge/HomeView.swift`).

### No native title bar anywhere in the shell, and the last Forms are Desk cards
- The navigation bar never draws over the app's pages any more. The three tab pages hide it
  entirely — they draw their own titles, and an empty bar was only ever a slab that slid in
  over them as they scrolled. A page pushed over a tab (this Mac's settings, Keyboard,
  Engine settings) keeps the bar only as far as it has to: it carries no title and draws no
  background, so the back chevron and the swipe-back gesture work, and scrolling draws
  nothing over the page. The pushed pages draw their own title as content instead
  (`DeskSubtitle`, `deskBarless`, `deskClearBar`, `Desk.contentTop`,
  `ios/Henge/Theme.swift`, `ios/Henge/MacSettingsView.swift`, `ios/Henge/SettingsView.swift`,
  `ios/Henge/EngineSettingsView.swift`).
- The JIT walkthrough's sheets hide the bar too; its only content was the Close button,
  which now sits over the page in the session's glass
  (`ios/Henge/JIT/JITSetupView.swift`).
- The last two Form pages are Desk cards now, the same row style as every other settings
  page (the shared row views and `settingsRow` moved from SettingsView.swift into
  Theme.swift so both can use them): the Keyboard page's three toggles and note, and
  Engine settings — one card per knob section, each row with the variable's name in small
  type and what it does beneath, a card for the reset button and the file note. In a Form
  these were the same shapes the CPU stepper was: elements at the system's own sizes,
  differently padded from everything around them
  (`ios/Henge/EngineSettingsView.swift`, `ios/Henge/SettingsView.swift`).
- Pushed pages' titles are the same size as the tab pages' (`DeskSubtitle` at the
  large title), and the tab titles' blur on a switch reaches a wider radius (12) before it
  settles (`ios/Henge/Theme.swift`).
- The settings pages' rows are padded on every side like the machine settings' cards are:
  17 points, not 11 under and beside (`settingsRow`, `ios/Henge/Theme.swift`).

### Tabs that answer, and a JIT connection the screen can survive
- The Home page's settle-in spring now plays for every tab change instead of the plain
  crossfade: the page you leave shrinks a little and fades, the one you arrive at settles
  into place (`ios/Henge/HengeApp.swift`).
- Each page's title blurs out as its tab leaves and blurs into place as it arrives
  (`DeskTitleBlur`, `ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`,
  `ios/Henge/InstallView.swift`, `ios/Henge/SettingsView.swift`).
- Pressing the tab that is already on pops that page back to its top: Home and Settings keep
  their own NavigationStack paths, and a second press of the pill clears them
  (`ios/Henge/HengeApp.swift`, `ios/Henge/HomeView.swift`, `ios/Henge/SettingsView.swift`;
  the Engine settings link became a value-based push so it pops too).
- A guest starts with the controls hidden; the first three starts show the four-finger
  reveal hint, the way hiding them does. Hiding and showing take the same panel spring in
  both directions now, whatever asked for the change
  (`ios/Henge/SessionView.swift`).
- The JIT helper's connection can hold the app still for seconds while the debugger
  attaches. Where that begins, the display now blurs under a card naming what is
  happening, with a wheel that is UIKit's (it turns on the render server, so it keeps
  turning while the app's own threads are stopped) instead of a silent freeze. It covers
  the app during an enable at launch and the walkthrough while it is on screen
  (`ios/Henge/JIT/JITSetupView.swift`, `ios/Henge/HengeApp.swift`).
- The machine's Processors card is laid out as the Memory card is: the count as the card's
  figure, the stepper on its own row, the note under it, the card's own padding. The
  Stepper used to carry the count and the note as its label with 10 points of vertical
  padding, which cramped both (`ios/Henge/MacSettingsView.swift`).

### The Sound card is gone, and the build passes again
- The Sound card and the Sequoia audio view are removed completely: the leftover `soundSection`
  call, the copy-audio-tool code, the audio command strings, and the unused
  `SequoiaAudioSection.swift`. The card's definition was already gone, so the call stopped the
  build (`ios/Henge/MacSettingsView.swift`, `ios/Henge/Sharing.swift`).
- The session's shutdown path called `HardwareKeys.shared`, which does not exist; it now calls
  `HardwareKeys.releaseAll()`, as the other paths do (`ios/Henge/SessionView.swift`).

### One page layout for Home, Install and Settings, and a thin-material tab bar
- Settings was a Form capped at the same 680-point column as the other pages, so on iPad its
  scroll bar sat at the column's edge while the Home and Install bars sat at the screen's. All
  three pages are now the same full-width ScrollView with the content in one centered column,
  so the scroll bar is in the same place on every page (`ios/Henge/SettingsView.swift`).
- Every title starts at the same height (`Desk.pageTop`): 24 points below the pill's clearance
  on iPad, 24 on iPhone. Home and Install were 12 points closer than Settings, which had the
  right distance (`ios/Henge/Theme.swift`, `ios/Henge/HomeView.swift`,
  `ios/Henge/InstallView.swift`).
- The tab bar's capsule takes the thin material of the session's floating controls, not a plain
  colour, so the page blurs behind it as it scrolls (`ios/Henge/HengeApp.swift`).

### Shut Down asks macOS, and XNU's debugger trap is named
- The session's Shut Down cut the Mac's power through `henge_vm_stop`. It now presses the virtual
  power button (PL061 pin 3, QEMU's vmapple wiring) and lets macOS close its apps and flush its
  disks, so the next start does not find an unexpected shutdown. A 90-second wait ends in a "Force
  Shut Down" question, not an automatic cut (`ios/Henge/SessionView.swift`, `host/vm.c`,
  `ios/Henge/Native/henge-vm.c`).
- `0xe7ffdeff` is XNU's `TRAP_DEBUGGER`, which `Debugger()` executes (`osfmk/kern/debug.c`), not a
  word the translator failed to decode. Henge now says so, looks for the panic text in the first
  GiB of guest RAM once per machine, and stops the machine with a guest panic after 64 repeats at
  one pc. A panic that cannot finish then shows as a stopped Mac instead of running in the trap for
  ever (`core/exception.c`, `devices/vmapple.c`).

### The pages scroll behind the pill
- On iPad, the tab pill now floats over the pages instead of sitting in a row above them. A page
  keeps its title clear of the pill, then its content passes behind the pill as it scrolls, so no
  black row shows between the pill and the page (`ios/Henge/HengeApp.swift`,
  `ios/Henge/HomeView.swift`, `ios/Henge/InstallView.swift`, `ios/Henge/SettingsView.swift`).

### The titles sit lower and scroll, and Settings keeps the same column
- Every page's content starts 12 points below the tab pill, so its title is not tight under it
  (`ios/Henge/HomeView.swift`, `ios/Henge/InstallView.swift`).
- Settings' title is the Form's first row, so it scrolls away with the options as the Home and
  Install titles do. The Form is capped at the same 680-point column as those pages and centered,
  so its title and options start on the same line as the other pages' (`ios/Henge/SettingsView.swift`).

### Every tab pill is the same height, with the same padding
- The symbols are not all the same height at 14 pt, so the Macs pill's capsule was shorter than
  Install's and Settings' and the bar's 4-point padding around it looked bigger. Every label now
  takes a 20-point height with 15 points on each side, and the gap between pills matches the
  4 points at the bar's ends (`ios/Henge/HengeApp.swift`).

### Every page's title starts at the same height, and the + is gone
- The home page kept an empty navigation bar above its title, while Install and Settings hid it,
  and the Form moved Settings' title a little again. All three pages now keep the same empty
  inline bar and draw the title the home page's way: leading 8 on the page's 16, no padding
  above. Settings' title sits above its Form, so the Form's top inset cannot move it. The Home
  page's + menu is removed (`ios/Henge/HomeView.swift`, `ios/Henge/InstallView.swift`,
  `ios/Henge/SettingsView.swift`, `ios/Henge/Theme.swift`).

### The translation cache stopped on the first block of a boot, and the pill holds the top of the page
- `hv_translate_replay` takes `c->lock` for the whole replay, and `replay_fill` then asked
  `hv_trans_cache_spill_replay_content`, which takes the same lock again. It is a plain mutex, so
  the first block of every boot with a spill file (the default, 2048 MB) stopped there before its
  first instruction -- no crash, no error, `blocks/s` 0. The content lookup has a form without the
  lock for that caller; the public one still locks (`core/trans_cache.c`, `core/trans_cache.h`,
  `core/translate.c`).
- The tab pill holds its own row above the pages instead of floating over them, so a page's title
  starts below it whatever its navigation bar does -- Install and Settings were still drawing
  "Install macOS" and "Settings" under it. Every label is semibold: the hidden semibold copy that
  reserved the width made each pill's inner padding a different size, and the chosen tab's colour
  says which is chosen. The fill is `Desk.pill`, a hair off the cards' tone
  (`ios/Henge/HengeApp.swift`, `ios/Henge/Theme.swift`).

### The tab pills keep their width, and one glass under everything that floats
- Switching tabs widened the chosen pill's label (the weight steps to semibold) and nudged its
  neighbours. Each label now sits over a hidden semibold copy of itself that reserves the width
  (`ios/Henge/HengeApp.swift`).
- The session's floating overlays took the quieter ultra-thin glass where the tab pill had taken
  thin; the Desk now floats everything on one material (`ios/Henge/Theme.swift`).

### A content-addressed replay moves a plan's RAM pointers to the page it is placed in
- The content lookup from 6a007bc finds the same VA and bytes at another physical page, but
  `use_plan` resolved a plan's RAM pool values as the region's base plus the offset recorded for
  the page the plan was made from: replayed at another page, the emitted code's baked data pointer
  and its code-map guard named the old page -- memory the guest has since released. Refusing every
  plan with such a value gave the feature up for most blocks, so the values move instead: a content
  hit adds the page delta to each one, after checking that it names the plan's own page (the
  region's code map is one value every page shares). A value that names any other page refuses the
  hit, as before, and the exact lookups are unchanged (`core/translate.c`, `core/trans_cache.c`).

### The 1 ms kicker stops waking every CPU, and a masked due timer keeps its block
- A kick a CPU does not need is an exit and a dispatcher pass each, and four CPUs a thousand
  times a second were most of the platform's 27-31K idle wakeups a second. CPU 0 keeps its
  millisecond floor (its tick polls the devices); the other CPUs' QoS and accounting visit comes
  every fourth. The kicker now also kicks a CPU the moment its own timer is due, so a run of
  chained blocks that has not reached an exit still gets the dispatcher's tick.
  `hv_machine_kick_cpu` is the per-CPU form; the stats line says what it now counts
  (`core/machine.c`, `host/vm.c`).
- A due timer with interrupts masked keeps its block (from the cheap-exits work; the page-end
  refill stays out). The fast path only reads the line: the first tick leaves, so the dispatcher
  raises the line under the device lock as every timer event does, and a later fast resume while
  the line is up keeps the block. Nothing here runs the timer model from inside a block, and
  nothing here wakes the CPU it is running on (`core/dispatch.c`).

### The ceiling on a Mac's memory is gone
- The guard added at 89a9204 is removed: a start refused a Mac whose memory was more than the
  device's, after an 8 GB iPad stalled before the guest's first instruction. The memory was not
  the stall: the same build refused a 4 GB Mac too (`ac1fea5`), and what that build carried is
  fixed above. The memory picker's own warning is the only limit again (`ios/Henge/SessionView.swift`).

### The Install and Settings titles are the home page's, and the tab pill's glass is one step thicker
- Install and Settings carried their titles in the navigation bar's large title, which
  collapses on scroll and draws the bar's slab behind it. Both now draw the title as
  content, centred, the way the home page's is (HomeView has always used an empty inline
  bar) -- `DeskTitle` in Theme.swift -- and the bar stays empty, so scrolling never paints
  it (`ios/Henge/InstallView.swift`, `ios/Henge/SettingsView.swift`).
- The tab pill sits on the cards' own tone (a light gray page showed almost nothing through
  the material alone), and it has no edge line: an outline is not what gives it a body. The
  capsule's fill is `Desk.card`, the same in both appearances, like the cards beneath it
  (`ios/Henge/HengeApp.swift`).

### The translator's cheap exits: a page-end access costs a hit, a masked due timer keeps the block, and the 1 ms kicker stops waking every CPU
- A refill refused to fill for an access the fast TLB check cannot pass -- one crossing into
  the next page, or one sitting in a page's last 15 bytes -- and returned at once, so the
  helper's own access walked the page tables on every execution: `hv_mmu_access`'s TLB-first
  path found no entry. The refill fills the entry now, with a filled-already shortcut, so a
  crossing access in a loop costs a hit instead of a walk. Page ends were the second-largest
  slow-memory cause, 26-260K a second in the field log. The refill still returns 1: it never
  claims the fast check passes for an access it cannot hold (`core/mmu.c`;
  test_mem's 4 modes and test_mmu cover it).
- `fast_resume` refused every time the CPU's own timer was due, masked or not, which was a
  full dispatcher round trip per timer. A due timer with interrupts masked is a pending line,
  exactly as in hardware: the line-only tick (`hv_timer_update`, which the ISR_EL1 read and
  the WFE wait already run from guest context) now runs right there and the block keeps
  running; the line stays raised until the guest unmasks, and the next fast resume after
  that refuses through the interrupt check and the dispatcher delivers. Unmasked, the
  interrupt is being taken now and the CPU still leaves (`core/dispatch.c`).
- The 1 ms kicker woke all four vCPUs every millisecond: kick all 800-1000/s in the field
  log, most of the platform's 27-31K idle wakeups a second, each kick an exit and a
  dispatcher pass the CPU did not need. CPU 0 keeps the device-poll floor every millisecond;
  the other CPUs need only the QoS and accounting visit, which every fourth millisecond is
  plenty for -- their own timers and the requests other CPUs post reach the dispatcher
  sooner. `hv_machine_kick_cpu` is the per-CPU form (`core/machine.c`, `host/vm.c`).
- `test_trans_cache`'s fixtures honour TMPDIR (a sandboxed build machine has no writable
  /tmp) and `test_bench` builds again: two locals it renamed mid-edit were redeclared in one
  scope.

### An eviction's scan runs with the guest, not under its stop
- The scan that builds the list of exits chained into a segment reads each slot's placement site, an array
  80 MB away, 100-260K times a segment. It ran in the stop-the-world visit that takes the segment out of
  the hash, so its slice could become the longest stop the guest felt (15.1 ms in the 2026-12-11 field log).
  The dispatcher now runs it under the translation lock with the guest running, in the same sliced visit as
  the undo of the chains it finds; the stop keeps only the bookkeeping that must happen with every CPU parked.
- `hv_evict_run` is the dispatcher's half. `hv_evict_blocks` keeps the inline scan for a caller with no
  dispatcher (the tests), so both paths leave the same tables. Not built or run on a device here: the sandbox
  has no arm64 toolchain; `tests/test_jit` compares the two paths.

### A translation plan follows its bytes to another physical page
- A plan was found by (VA, PA, flags), so a page that the guest mapped again at the same virtual address lost
  its translation even when the bytes were identical. The cache now also indexes entries by (VA, flags) and
  hashes the page with the entry's own length: the same bytes at the same VA are replayed on another physical
  page when the plan's words carry no host pointer into a RAM region, and a different version of the page is
  refused. A plan with such a pointer -- a fast memory access's literal, an offset into the region or its code
  map -- names the page it was made in, so it is replayed only for that page; using it on another one would read
  and write the wrong guest memory. The plan is still placed only at the VA it was translated for, because its
  words name guest addresses; this does not make a cache from another boot usable when KASLR moved the VA.
  `plan_is_relocatable` is the check in `replay_fill`; both the arena and the spill content paths use
  it.
- The spill file's directory is keyed the same way, so a replaced page finds its plan there too. Its version is
  bumped, so an older file is made again rather than read with the old key.
- Not built or run on a device: `tests/test_trans_cache` covers two content versions of one VA, another
  physical page, a short buffer and another flags value, in the arena and in the spill.

### Native touch: a parked command no longer holds the absent window, and the digitizer tells macOS it belongs to the machine
- The helper's log now said every attempt died at the desktop-adoption wait ("screen 1:
  no touch"), and the engine's log showed sessions expiring at five seconds while the
  companion was mid-setup. Two things produced both shapes.
  First, the long poll: a GET parked in `hv_native_touch_next`'s 250 ms wait is woken by
  the enable itself, and that parked GET is the one carrying the new epoch with enabled
  true -- but the "companion took the command" marker fired when the request arrived,
  while touch was still off, so the session kept the five-second absent window and the
  host timed it out under a helper that was still configuring, moving the epoch and
  replugging the touchscreen with every attempt ("configuring USB touch", epochs 3..27).
  The taking is now marked when the command is served, on the state the companion is
  about to read.
  Second, the adoption wait itself: the display's identity alone associates the digitizer,
  but a screen only becomes touchable when the digitizer says it belongs to the machine,
  the way a built-in touchscreen's does. The USB device never said so, so the desktop
  received an event service with no touch to give and every setup died at the adoption
  wait on a model with its own screen. The companion now writes `DisplayIntegrated`
  beside `displayUUID` on the USB device as it publishes, before the event driver
  matches, so its event service inherits it the way it inherits the UUID; the CoreHID
  provider has always set this key on its virtual device
  (`host/native_touch.c`, `tools/native-touch/USBTouchTransport.swift`).

### Native touch: the setup window no longer hangs on a clock-tick comparison, the Mac's phase sentence travels with a failure, and the mapper reads every matching service
- Which setup window a waiting session gets -- five seconds for a companion that never
  takes the command, ninety for one that has -- was decided by `picked > started`. The
  companion parked in the long poll is woken by the enable itself (reset_locked
  broadcasts the condvar), so its taking the command can land in the same clock tick as
  the enable: the comparison then read false, the session kept the five-second absent
  window, timed out under a helper that was still configuring ("configuring USB touch"
  again and again, the epoch moving on every attempt), and the app replugged the
  touchscreen for ever. The decision is now an explicit `taken` flag
  (`host/native_touch.c`). The flaky test that found it had also drifted from the code:
  the Makefile's `-DHV_TOUCH_ABSENT_SECONDS`/`-DHV_TOUCH_SETUP_SECONDS` defines were
  dead (the expire logic hardcoded 5.0/90.0 as the env fallbacks), so the absent-window
  check was really waiting out five seconds; the defines are the defaults again, and the
  expiry asserts wait against a deadline instead of trusting one sleep's length.
- The pipe-transport revert (85b9c9f, kept when the per-phase windows came back in
  1756670) also dropped two of 02f692c's fixes. The touchscreen mapping and its
  association check read whichever IOHIDDevice or IOHIDEventService matched first; a
  device that re-enumerates briefly leaves two, so a UUID that had landed on the live
  device could be judged missing while the entry macOS was about to drop answered the
  query -- and the setup died at "the touchscreen to attach" or "the display to
  associate" on every attempt. Every match is considered now, and only a successful
  write is required (`tools/native-touch/USBTouchTransport.swift`).
- A failed setup carries the companion's own sentence about the phase that gave up with
  its status: share.c forwards it to the engine's log (`hengevm: native touch: the Mac
  says: …`), the command JSON carries it as `reason`, and the session's `native touch:`
  line ends with the same words (`host/native_touch.c`, `host/share.c`,
  `tools/henge-touch-agent.swift`, `ios/Henge/NativeTouchSession.swift`). The
  desktop-adoption timeout names which screens reported multi-touch, so "adopted, but
  the screen says it cannot be touched" is told apart from "the desktop has not adopted
  it at all" without opening the Mac's helper.log.

### The scaled resolutions are HiDPI, and the model identifier follows the choice
- The display's mode list now offers a ladder around the panel's native mode instead of one
  mode: the native one first (macOS's default) and the HiDPI backings of the scaled options
  around it (6/5 and 3/2 above it, 2/3 and 1/2 below), every mode at the panel's refresh. The
  entries are 16 bytes at +0x210 of the display's state page -- {u16 width, u16 height, u32
  refresh as 16.16, u8 flags} -- the stride and the flags byte the guest's createDisplay
  Attributes reads (macOS 27.2.1's kernelcache: entry = page + 0x210 + i << 4, dimensions as
  u16s at +0/+2, rate at +4, flags at +8 with both bits clear for a plain mode). macOS offers
  each mode's half-size points as a HiDPI option of a built-in display, so Larger Text and
  More Space now draw at twice their points, where the native mode alone left every option but
  the default drawn one-to-one (`devices/pvg_lite.c`).
- The Model Identifier follows the chosen Mac everywhere a real tree carries it. Decoding a
  real Mac's DeviceTree (macOS 27 era) settled where that is: the root's `model` is the
  identifier (`Mac16,11` on a Mac mini), and `/device-tree`'s `sub-product-type` and
  `fdr-product-type` carry the same value beside it, while `target-type` is the board's own
  name (`J773s`), not the identifier. All four are patched with the chosen model now
  (`host/dt_fixup.c`); the tree log names each one it rewrote.

### The device tree fixup patches every copy iBoot makes, and publishes a grown tree's length
- iBoot builds the guest's tree from a template, and writes its own placeholders (the
  eight-character serial, the stock target-type) into the copies when it finalizes them -- after
  an early patch had already run. Patching only the tree boot_args named left the guest with
  Sonoma's garbled serial and macOS 27's `VirtualMac2,1` model identifier. The fixup now patches
  every copy it finds in RAM: the scan's ADT anchors (the stock product name, a serial-number
  property) are remembered and re-patched on every pass, `find_by_property` visits each of the
  serial-number copies rather than the first, and a second tree found after the final one is held
  is patched and tracked beside it, with the tree boot_args named staying the held final one.
- A value too long for its slot (the serial, iBoot's eight-byte one) grows into the buffer's
  slack, and the tree's published length is updated with it: the length field boot_args copies
  from is rewritten after a grow, so the kernel takes the whole tree instead of one missing its
  tail. The walk covers the room a grown value needs, not only the tree's old span.
- `target-type` is patched by name wherever it sits, and the root's `model` only at the root, so
  a child node's own `model` property is no longer rewritten with the machine's identifier.

### The display reports as the built-in one on Macs that have a screen
- A Mac with an iMac or MacBook Pro identity (iMac21,1, Mac17,13) now tells macOS its display is
  the machine's own rather than an external one, which turns on the built-in display's behaviour:
  the native scaling options, the larger menu bar and the Dynamic Island. A Mac mini or Mac Studio
  keeps an external screen, as a real one has none. `HV_DISPLAY_EXTERNAL=1` puts the old answer
  back.
- The guest's own driver decides this, and how it decides was read out of AppleParavirtDisplay's
  binary in macOS 27.2.1's kernelcache: the display's shared state page carries a flag word at
  +0x60 (bit 0: this is the Mac's own display, which makes createDisplayAttributes publish
  "primary" and never the external property; bit 1: it is an external one -- left 0, the driver
  publishes "external" = 1 itself), and gfx register +0x1234 carries two bits per display port
  naming the connection's type, which start() reads whenever the negotiated protocol version's
  feature list allows it (byte +0x31 of getAPVFeaturesForVersion, set from 0xc8 up; Henge answers
  0xfc). Type 0 resolves to external and marks the port external; type 1 is internal and leaves it
  alone. Both now carry the answer for a model with a screen (`devices/pvg_lite.c`,
  `hv_platform_model_has_screen` in `devices/platform.c`), and the choice is logged at boot
  (`host/vm.c`).
- `tests/test_pvg_mapper.c` checks both answers on the display page and the register for the
  external and built-in settings; `tests/test_platform.c` checks which models have a screen.
- The built-in answer alone still drew the generic 24 pt menu bar on a notched model
  (Mac17,13): it says the panel is the machine's own, but the panel itself was still
  described as a 400 mm sheet at whatever resolution the machine was given, with no
  cut-out anywhere, so WindowServer had nothing to raise the bar over and no camera
  area to reserve for the island. Each model with a screen now carries its own panel
  (`hv_platform_model_display` in `devices/platform.c`: native pixels, physical
  millimetres at the panel's density, and the centre top cut-out in native pixels --
  measured on a panel of this size: 370 x 64 px of 3456 x 2234, a 38 pt safe-area
  inset at the 2056 pt mode) and vm.c hands it to the display beside the built-in
  answer. On the state page the physical size replaces the 400 mm assumption, so at
  the panel's native mode macOS works out the real density and the point size the
  menu bar is measured in, and the cut-out goes at +0xa10, scaled from the panel's
  native pixels to the mode's: the rectangle the menu bar wraps. An external display
  and the old driver read zeroes there, as they did before. Not run against a guest:
  whether the 27-era driver publishes the cut-out from +0xa10 is the next boot's log
  to say -- `NSScreen.safeAreaInsets` in the guest is the check. It does not: a
  Mac17,13 guest still drew the generic bar with the cut-out on the page, because
  +0xa10 is the colour matrix's first word (the identity matrix's 1.0f that was there
  before), not a cut-out field the driver reads -- overwriting it with a pixel count
  only corrupts the matrix for that guest. The page carries no cut-out geometry at
  all; what the guest keys the notch off is the machine the tree describes, and one
  field still described the firmware's virtual Mac: `/product/product-soc-name` said
  "Apple M1 (Virtual)" while model, name and the config region said Mac17,13 /
  Apple M5 Pro. The device-tree fixup now rewrites it with the chosen chip too
  (`host/dt_fixup.c`, `want_soc`; the stock-only path replaces only the firmware's
  string), and the boot log names the chip beside name and model. Still generic on a
  Mac17,13 guest after that, because the chip was not the field the display stack
  keys built-in-panel behaviour off -- `target-type` was, and it still named the
  virtual board ("vma2macosap") while model, name and chip said Mac17,13. It is now
  rewritten with the model's board identifier (`want_board` in `host/dt_fixup.c`;
  profiles in `devices/platform.c` carry each board's target-type -- Mac17,13, which
  has no entry in libirecovery's table yet, carries the 14-inch M5 Pro board's
  `J714sap`), instead of following the model identifier as it did before. The boot
  log names the board beside name, model and chip. Still generic after that, because
  the root node's `compatible` list still named the virtual machine: a real Mac's is
  `{board-id, model-identifier, family}` ("J414cAP","Mac14,5","AppleARM"), and the
  firmware's is the same shape with ("vma2macosap","VirtualMac2,1",
  "AppleVirtualPlatformARM"). IOKit name matching (`compareNames`, XNU
  `IOService.cpp`) tries each string in order, so the family entry is what drivers
  matching the virtual platform match on -- that is the benefit of keeping it, and
  the reason only the first two entries now follow the choice: the board and product
  entries become this machine's, the family entry stays exactly as the firmware
  wrote it. The rewrite is guarded like the rest of the identity fixup (this
  machine's own tree only, the exact stock three-string shape, the rebuilt list
  must fit the slot -- growing it in an ADT, left alone in an FDT when it does not),
  so a shape nobody checked is never half-rewritten. If the bar is still generic
  after that, the remaining suspect is the driver's own model table.
- The cut-out is not on the display page, and the writes that pretended it was are
  gone: `test_pvg_mapper` used to check a scaled cut-out rectangle at +0xa10..+0xa1c,
  but that is the colour matrix's first row (the identity 1.0f it had carried since
  before the cut-out code), so a built-in guest got a corrupted matrix for no cut-out
  in return. The matrix is the identity again for every model, built-in or not; the
  panel's physical size stays on the page (+0x14, +0x24, +0x28), which is the part
  macOS does read. Where the 27-era `AppleParavirtDisplay` really takes a cut-out
  from is still open: two independent reimplementations of its published attribute
  set (SnapAdreno's and the vphone/UniXNU line) show `DisplayAttributes` carrying
  only product, chromaticity, panel geometry, transport and scaling limits -- no
  safe area -- so the answer is in the driver's own decode. A CI job does exactly
  that by hand: Actions › Decode the guest display driver fetches only the
  kernelcache member of Apple's restore image over range requests
  (`tools/kcfetch.py`), decompresses it (`tools/kcdec.c`) and disassembles
  `createDisplayAttributes` and friends with a histogram of the page offsets each
  one reads, into the job's log.
- `tests/test_platform.c` checks each model's panel; `tests/test_pvg_mapper.c` checks
  the page's colour matrix stays the identity for every model, the panel's
  physical width, and that the external and old-driver answers stay zero;
  `tests/test_dt_fixup.c` checks the chip and the board follow the chosen model in
  the tree (`J714sap` in for `vma2macosap`), that the root `compatible` list becomes
  `{board, model, family}` with the family kept, and that a scan-found copy of
  another tree keeps its stock list.
- Staying on a scaled resolution (Display settings > Larger Text / More Space) put the
  desktop out of the visible range, and taps on the fallback touch-screen pointer
  landed offset once the scale was no longer the default. Two different coordinate
  spaces were being read as one. The state page's mode list is the panel's native mode
  plus the ladder around it, and the guest draws a scaled surface for a scaled choice;
  the presenter sized its drawable to the surface it was handed -- but `presentLoop`
  captured that size before waiting for a drawable, and compared the new surface
  against it only after, so a swap that landed during the wait drew the new frame into
  the old drawable's size (clipped) or kept the old frame stretched until something
  else reshaped the layer. It now records the surface each swap presents
  (`screen_owner`/`owner_w`/`owner_h` in `devices/pvg_metal.m`) and treats a size
  change on the same mapping as a mode change: the wait is abandoned and the frame is
  drawn into a drawable of the new size. And the absolute-pointer face (the touch
  screen before its helper is ready) normalized a finger over the whole touch view,
  which in the fullscreen layouts is the whole window while the layer letterboxes the
  desktop inside it -- so every tap was offset by the border and scaled wrong. It now
  takes its range over the visible screen's rect inside the view (`imageRect` in
  `ios/Henge/Trackpad.swift`, handed over from `SessionView` exactly as the native
  touch surface already gets it), clamped to that rect. The native touch path was
  already mapped on the image rect and is untouched. Not run against a guest: the
  scaled-mode check is the next boot's log -- `display scanout format ... (WxH, mode
  MxN)` against the surface's own size.

### Native touch: each USB phase gets a window that fits an emulated Mac, and names itself
- The one four-second window over the guest's whole four-phase setup ended healthy negotiations
  halfway on a slow guest: helper.log (2026-12-10) shows every attempt dead at the window's
  edge as `Error Code=-1001 "(null)"`, with the host's own five-second wait re-enabling the
  session behind it -- epochs 2..10, the touchscreen unplugged and replugged each time, and no
  word about which phase ran out. Each phase now has its own twenty-second window and its name
  in the timeout error (`setup failed: timed out waiting for the touchscreen to attach`), and
  the host waits five seconds for a companion to take the command at all and then up to ninety
  seconds for its first report, because the companion reports once, at the end
  (`HV_TOUCH_ABSENT_SECONDS` / `HV_TOUCH_SETUP_SECONDS`). Only the helper's own reports keep a
  ready session alive, and the log says when the companion takes the command, so a slow setup
  is told apart from an absent companion (`host/native_touch.c`,
  `tools/native-touch/USBTouchTransport.swift`).
- Kept despite the revert: helper.log writing in the companion, the sharing agent's
  disconnect for a stale epoch still being accepted, the install script and its login
  auto-start system as `main` has them, the surface reset that only fires on a change of
  the image's shape, and the pointer, scroll and descriptor-delivery work in the xHCI
  device.

### The spill file size is a dropdown
- Engine settings has a "Spill size" dropdown for `HV_TRANS_CACHE_SPILL_MB` (Off, 256 MB,
  512 MB, 1 GB; 256 MB as before), stored like the switches and applied the same way:
  after the legacy `KEY=VALUE` lines, still overridden by `Documents/henge-env.txt`.
  Stale wording that quoted measurements went out of the settings text.

### Native touch: opening the panel mid-setup no longer kills it, and each USB phase gets its own window
- The older log where the helper was running shows the touchscreen attaching and its display
  mapping accepted, then "the Mac's touch helper did not answer" at the next epoch, over and
  over. Two things in the current code still produce that shape. Opening Details (or
  backgrounding) while a setup is in flight called `hv_native_touch_enable(0)`, which moves the
  epoch under the companion: its connect, mapping and READY all carry the old one, so the host
  refuses them and the session times out. A waiting session is now left alone when the active
  surface goes away; a ready one still stops and releases its contacts, and turning the setting
  off still disables immediately.
- Restoring the pipe transport (`85b9c9f`) also restored the single shared four-second deadline
  in the companion's USB setup, where the own-socket version had a twenty-second window per
  phase (detach, attach, guest connect, associate, adopt) -- the windows `docs/native-touch.md`
  and the host's ninety-second setup window still describe. On an emulated Mac the teardown
  alone can eat four seconds, so a healthy attach timed out as a whole and reported a bare
  timeout with no phase. Each phase has its window again, the timeout names the phase, and the
  sentence travels with the companion's failure status (cut to the forwarder's 64-byte body
  bound), so Henge's log prints `the Mac says: …` instead of only "did not answer".
- `make test-guest-connection` runs the Python pipe driver again: the target ran the harness
  binary with no mode argument and died on an index out of range.
- Not run on a device. `tests/test_native_touch_session.swift` covers the panel-during-setup
  case; the companion and transport compile in `build/henge-touch-agent.tar.gz`.

### The spill file writes what making room drops again
- A whole boot's log (2026-12-10, build `02c8f7ea45a6`) reads `spill: 0 written, 0 replayed` at
  every interval, 178K arena plans evicted by 250 s. Making room appended a dropped plan only when
  this boot had replayed it from the arena (`used`), and the arena turns over in seconds while the
  code cache keeps a block for minutes, so a plan was dropped long before anything asked for its
  bytes again: nothing was ever marked used, nothing was ever written, and the file cost its
  open without ever paying.
- Every dropped plan is written again, as when the file was introduced. What bounds the writes is
  the recording gate that came with the used-only rule (nothing cold is recorded past a half-full
  arena), not the spill loop: that log dropped about 700 plans a second, where recording
  everything dropped 100K a second and turned the 256 MB ring over in seconds. At 700 a second
  the ring holds roughly ten minutes of drops, the time a block sits in the ring between being
  translated and being taken back.
- `tests/test_trans_cache.c` now expects a never-replayed dropped plan in the file. Not run on a
  device: the check is the log's `spill:` pair climbing (`written` with the evictions, `replayed`
  once the ring starts giving blocks back) and `from the spill` rising off zero.

### The fill lists hold a whole TLB code again
- `HV_TLB_BITS` went to 15 some time ago, which made a TLB code (`hv_tlb_code`, the index into
  `cpu->tlb`) need 17 bits: up to 131070 slot-major, 98303 table-major. `user_fills` and
  `kernel_fills` were still `uint16_t`, as were the stash slots and the three code fields packed
  into a page's write hint, so a code past 65535 wrapped onto another entry. A flush that trusts
  the list (`hv_tlb_flush`, and the big kernel-range drop that checks the kernel list instead of
  scanning) then cleared the wrong entry and left the entry it meant still valid, and a write
  hint could drop the write tag of an entry that maps some other page while leaving the one it
  meant writable onto a page that had become code.
- `tests/test_mmu.c` said so all along and was recorded as passing: 26 failures, all in the
  kernel-range test at offsets 0, 4 and 8191 across tables and layouts, exactly the codes that
  wrap. Both lists and the stash slots are `uint32_t` now, the hint fields are 21 bits
  (`HV_WHINT_BITS`, three fields and the MANY bit still fit a word), and the test's own
  `note_fill` logs by the address's half as `tlb_fill` does, whichever table was filled.
- `test_mmu` is 223 checks, 0 failures; `test_mem`, `test_jit`, `test_exc`, `test_classify` and
  `test_operands` pass as before. Not run on a device.

### A paused Mac no longer comes back as the Mac it was installed as
- A save holds the guest's RAM, and the device tree in that RAM holds the identity the Mac
  was started with. The save's key named the build, the Mac, the RAM, the CPUs and the
  screen, but not the serial, the model or the "report this device" choice. So a Mac
  paused before the identity was chosen resumed with the old tree: macOS 27 showed
  `VirtualMac2,1` as its Model Identifier, Sonoma a serial followed by junk, although the
  host had the chosen identity. The key now carries those choices, so a save made under
  another identity is not used and the Mac starts cold with the chosen one.
- Not built or run here (no macOS or Swift toolchain in this sandbox); the change is one
  string in `ios/Henge/InstantResume.swift`.

### Native touch goes back to the helper's pipes
- Native touch stopped answering after the companion was given its own socket. It is back
  to the implementation that was tested on hardware (`1e016c2`): the sharing helper starts
  it with `--stdio`, and it sends its three requests (status, USB connect, report) as JSON
  lines through the helper's standard-I/O pipes. The helper forwards only those endpoints
  and still restarts the companion when it exits.
- The companion keeps its line in `~/Library/Application Support/Henge/helper.log`, so a
  setup that fails still says which USB phase gave up.
- Not built or run here: this sandbox has no macOS or Swift toolchain. The companion's
  touch files are those of `1e016c2`, except the helper.log sink; the sharing helper keeps
  its later supervision and restart loop.

### The spill file writes only the plans that came back
- The first field log with the spill file (2026-12-09) appended 8.8M plans in 350 s and replayed 5. A
  boot drops tens of thousands of plans a second, so the 256 MB ring turned over in about twenty
  seconds, while a block sits in the 1.5 GB code cache for minutes: the plan of a block the ring gave
  back was always overwritten. Writing every plan also kept the arena turning over, so the plans that
  did come back were dropped again.
- `core/translate.c` records a cold plan only while the arena is under half full again, as it did
  before the spill existed, so the arena keeps what came back instead of the newest few seconds.
  `core/trans_cache.c` appends a plan to the spill only when this boot replayed it (`used`). What came
  back is about 1% of the translations, so 256 MB now covers the whole time a block stays in the
  ring instead of twenty seconds. With no written plan and no replay, the file costs nothing.
- The log's `spill:` pair is the check: `written` should stay near the number of arena replays, not
  the number of plans dropped, and `replayed` should climb in a long session. Not built or run on a
  device: `tests/test_trans_cache.c` covers a plan that came back being spilled, a plan that did not
  being left out, the round trip and the wrap.

### macOS 27's TLB traffic costs less per flush
- macOS 27 is slower than Sonoma mostly because it asks the MMU for more: 120-260 whole-TLB flushes a
  second where Sonoma sends none, big kernel-range TLBIs hundreds of times a second, and tens of
  thousands of TLBI-by-VA a second. Each of those did work proportional to the whole 3 x 32768-entry
  TLB, not to what the flush could actually cover.
- A big kernel-range TLBI now checks the kernel fill list (at most `HV_KERNEL_FILLS`, 4096 entries)
  instead of scanning the 3 x 32768 slots the range could occupy. Every kernel entry still valid was
  filled since the last whole-TLB flush, and that fill is in the list; a list that overflowed still
  falls back to the scan. This is the same list `hv_tlb_flush` already trusts.
- A big user-range TLBI whose fill list overflowed used to drop every process's entries. It now scans
  only the slots the range's pages occupy, and keeps the entries outside the range, so a large unmap
  of data no longer empties the code mappings of every other process.
- A TLBI by VA for a user page first tests the hashed page filter (`ijc_pages[0]`), so a page no
  process cached a branch target in costs one bit test instead of a probe of the 2 MB (id, page) set.
  macOS 27 sends tens of thousands of these a second, nearly all of them data.
- Not built or run on a device: this sandbox has no macOS or arm64 toolchain. `core/mmu.c` passes a
  syntax check with the Makefile's `-mgeneral-regs-only`, `tests/test_mmu.c` passes one too, and a
  scratch harness (12 checks) covers the fill-list path, its overflow, the user-range slot scan and a
  kernel entry left alone. `tests/test_mmu.c` now records the fills its direct pokes stand for, because
  the range flush reads that list.

### The plans that making room drops go to a file, not to nothing
- The code cache is 1.5 GB and a macOS 27 boot fills it in about three minutes, so the ring takes a
  64 MiB segment back every ten seconds or so; the translation cache's arena holds 24 MB of plans --
  a second or two of them -- and every plan the arena dropped was lost, so the blocks the ring had
  just dropped were decoded and emitted again the next time they ran. A boot dropped 4.8M blocks in
  the last field log, and the file could hold about 46K of their plans.
- `core/trans_cache.c` now keeps what making room drops in `<cache path>.spill`: a mapped ring of
  records (the entry's key and hash, its length, and the plan blob as the arena held it) with a
  mapped open-addressing directory, `HV_TRANS_CACHE_SPILL_MB` megabytes (256 by default, 0 turns it
  off). A plan is written once, when the arena drops it, not once per snapshot dump, so a file this
  size is affordable to keep -- which a file rewritten whole every five minutes is not.
- A replay that misses the arena asks the spill before it decodes anything, and places the plan it
  finds: no instruction is decoded and no word emitted, and an evicted block is back in the cache for
  the price of a copy. A record is used only when its key, its stamp, the guest bytes' length and
  their FNV-1a all match, so a wrapped ring, a torn record or a file from another emitter costs a
  translation, never a wrong one. `tests/test_trans_cache.c` covers the round trip, a plan found
  after a close and a reopen, another emitter's file being made again, and the ring wrapping.
- This does not stop the ring from turning over -- the code cache is still the size it is, and a
  block has to be in it to run -- and it does not undo the chains an eviction costs. It makes a block
  the ring took back cost a placement instead of a translation. `HV_EVICT_OWN` and the slice knobs
  are unchanged.

### Account compatibility for iCloud, activation and the App Store
- Ported from liukaixiang817/Henge's `codex/icloud-macos15-26-27` (`7fbc865`), and on for every guest
  it knows, with no switch. It is not the Secure Enclave: macOS's `vmm-present` sysctl handler takes
  its answer from one guarded `CSET` whose shape and whose kernel's exact Darwin version are both
  checked, and only the processes that choose an identity route for Apple's account, activation and
  cloud services get the software answer. The translator emits a helper at that one instruction; the
  guest's memory, the disk, SIP, the boot policy and every Apple private flag are untouched, and every
  other caller still reads the truth. The pinned kernels are 15.6.1 (`24G90`), 26.6.2 (`25G83`) and
  27.2 (`26B123`); other builds keep the truthful answer.
- The policy is `host/legacy_vmm_policy.c` (the handler's 26-instruction shape, the list of process
  names, and the two measured `proc` layouts 0x5cc and 0x5bc), the machine half is
  `host/legacy_vmm.c`, and `test_legacy_vmm` covers the shape, the processes that must keep the
  virtual machine's answer (graphics, Bluetooth, software update, the kernel) and the layouts.

### SEP emulation removed
- `devices/sep*.c`, the keybag, its tests and `SEP_EMULATION_ANALYSIS.md` are gone, and with them the
  `/arm-io/sep` node injection and the two Engine settings switches. The field logs had already said
  it could not be in the path: the vma2 board's kernel has no SEP driver, and no boot of either guest
  ever touched the mailbox, whatever the node looked like. iCloud was never behind the enclave.

### The whole identity goes into a tree no boot_args names
- A five-boot field log (2026-12-09, macOS 27 and a Sonoma 14 guest) shows the identity rewrite missing the tree on the macOS 27 installer stages: no
  boot_args was found, the scan saw no FDT magic (the tree is an ADT), and only the product-name
  string was patched. The guest then ran as "Mac mini" with the stock `VirtualMac2,1` model, serial
  and UUID — a different Mac from the one the previous boot showed, and macOS ties account, FileVault
  and activation state to that identity.
- `dt_fixup` now walks back from the product-name string to the ADT that owns it — checked to be
  `/product`'s `product-name`, with `/arm-io` beside it — and rewrites the whole identity in place:
  serial, board serial, model, model number, system ID and the name. Values only, so the tree keeps
  its size and address and no boot_args length has to change. `test_dt_fixup` covers a 4 MB RAM with
  no boot_args and no FDT magic.
- The Sonoma 14 guest showed the same stock identity with a different cause: its iBoot tree's
  product-name was already the chosen name, so the stock-string anchor found nothing and the serial,
  board serial, model number and UUID were left as the firmware's; the guest printed iBoot's
  eight-character serial and the bytes after it, ending in `target-type`, as its serial. A tree with
  no stock name is now found by its own `serial-number` property (ADT or FDT), checked against
  `/product` and `/arm-io`, and the whole identity goes in. `test_dt_fixup` covers it.
- A serial slot too short for the chosen serial no longer keeps the firmware's bytes: the final ADT
  moves the rest of the tree along by the few bytes it needs, inside the buffer size boot_args
  publishes, so About This Mac shows the whole chosen serial. A tree found only by its name uses the
  few bytes of slack iBoot's tree buffer carries.

### The serial and model are chosen in the Mac's settings
- A Mac's serial and model identifier were derived from its machine identifier and could only be
  changed by resetting that whole identity. They are now in the *About This Mac* box, as one
  identity picker and a serial field. The picker holds *From the machine identifier* (the derived
  one, as before), *This device* (the name and chip of the device Henge runs on, which the separate
  *Report this iPad* toggle used to do; its *Also report a model identifier* switch stays) and these
  models: Mac Studio (`Mac13,1`), Mac mini (`Macmini9,1`), iMac 24-inch (`iMac21,1`) and MacBook
  Pro 14-inch (`Mac17,13`, the 2026 model with the PROLED XDR display). The serial takes 10 to 12
  letters and digits without I and O, checked as it is typed.
  `henge_vm_set_machine_identity`
  hands them to the engine, which carries the serial in the config region and all of them into the
  device tree through `host/dt_fixup.c`. The chosen model also sets the tree's product name, so
  About This Mac says "MacBook Pro 14-inch" and not the old model's name beside the new identifier.
  macOS keeps the identity it was installed with, so they are set before the first start; resetting
  the identity clears them.

### The Screen card has a shape and a resolution
- The five screen segments became two pickers: shape (*This device* or *16:9*) and resolution
  (*Default*, *Retina* or *Performance*). Every pair has a size: This device and 16:9 are 1920 wide
  as before, Retina is the panel's own pixels at this device's shape or 3840 × 2160 at 16:9, and
  Performance is the same fewer pixels at either shape (1600 wide). Retina is on every device, iPhone
  too: the panel's own pixels, at 2x. The choice is stored in the same fields, so existing Macs keep
  the screen they had.

### Native touch: the companion builds, starts and says why
- The companion used `NSScreen.touchCapabilities` without an availability guard. That API is macOS
  27 and later, while the companion is built for macOS 15, so the helper build failed and the app's
  install carried an older companion (or none): nothing was launched, so nothing wrote a line. The
  transport's `start` and the USB branch are now guarded for macOS 27, and the bundle builds again.
- The companion now writes its own lines to `~/Library/Application Support/Henge/helper.log` (cut at
  256 KB) from its first instruction, before AppKit starts, as well as to the unified log. A
  companion started by hand in Terminal, or killed a moment after launch, leaves the "launching"
  line and its macOS version; a guest older than 27.2 gets one sentence saying so instead of silence.

### Native touch: a change of image geometry no longer kills the setup
- `henge.log` showed the touchscreen attaching and its display mapping accepted, then
  "the Mac's touch helper did not answer" at the next epoch, over and over: a geometry change (the
  guest's display settling on its size is one) called `hv_native_touch_reset`, which moved the epoch
  while the companion was still setting up, so its connect, mapping and READY all arrived for a
  generation the host had abandoned. The reset now releases contacts and keeps the epoch while a
  setup is in flight, and unplugs as before once a session is ready.
- The host's setup window is 90 seconds instead of 20: the companion reports once, at the end of
  four phases that each allow 20 seconds, so a slower setup was cut off and the sentence naming the
  phase that gave up never arrived.

### A guest restart no longer kills Henge
- The crash report in `henge-prev.log` (macOS 27, `eb59e53`) is a SIGSEGV in
  `hv_dt_fixup_poll` on its scan thread, right after `guest requested restart on cpu 0`: the guest's
  reset tore the machine down and freed guest RAM while the background scan still walked it.
  `hv_dt_fixup_stop` now clears the scan flag and waits for the thread to leave its pass, and
  `hv_vm_destroy` stops the scan before the board (and its RAM) goes. A restart at any point in the
  boot is now handled by the next boot instead of ending the app.
- Not built or run here: no macOS toolchain or device. `test_dt_fixup` passes natively, including a
  stop-then-free cycle of the scan thread; `host/vm.c` and `devices/vmapple.c` were only read through.

### A Mac's own identity instead of the firmware's placeholder
- The guest now reports a Mac Apple shipped instead of "Apple Virtual Machine 1" / "VirtualMac2,1":
  `devices/platform.c` picks `iMac21,1`, `Mac13,1` or `Macmini9,1` from the ECID, with that model's
  product name and chip, and carries them into the config region (`devices/cfg.c`) and the device
  tree (`host/dt_fixup.c`), so About This Mac, the installer and Apple's servers see a real model.
  Rocket9876/Henge's `GuestIdentity` is the same idea; this keeps it in C, where this tree already
  reads the identity from.
- The serial and the board serial use the 2021-and-later ten-character form (three for the plant,
  then seven) that goes with those models rather than the twelve-character one. An existing Mac
  therefore gets a new serial at its next boot, which macOS treats as a new machine for keychain and
  Apple-ID purposes: reset the Mac's identity or sign in again afterwards.
- The NIC's address is an Apple OUI plus three bytes from the ECID, and the reported ROM is that
  same address, so two Henge Macs on one network no longer share the firmware's
  `02:48:56:4d:00:01`.
- Not built or run here: this sandbox has no macOS toolchain or device. `test_platform`,
  `test_serial` and `test_dt_fixup` pass natively; `host/vm.c` only got a read-through (it needs
  Apple's headers), so the wiring into a boot is unverified. This is meant to give macOS 27's
  activation a machine it can recognise; whether that is enough is a field question, and the
  emulated SEP is still not in 27's attestation path.

### Native touch: one connection the companion owns, and two fingers to scroll
- The touch companion no longer borrows the sharing helper's standard-I/O pipes. It dials Henge itself over one
  keep-alive HTTP/1.1 connection to `10.0.2.4:80`, the connection the sharing agent already uses, and keeps it
  open across requests. That removes the per-message pipe envelope, the per-request socket setup and the 1 s
  forwarding timer that made a busy guest look like an absent helper, which is what left the app waiting for a
  companion that was there. The sharing helper now only launches the companion and restarts it when it exits;
  the companion's bundle declares the Local Network purpose, so macOS asks once.
- On the touch-screen pointer (the absolute-pointer face, used when native touch is not ready) two fingers now
  scroll: their travel becomes wheel notches for the guest's virtual mouse. One finger still points, taps and
  drags, and a two-finger tap is still a right click.
- Not built or run here: this sandbox has no macOS or arm64 toolchain. The C files pass a syntax check and the
  transport's own test now hosts a local server, but the guest behaviour needs a phone and a Mac.

### The hot traps, the device behind an MMIO storm, and an eviction that lets the guest run
- `henge-prev.log` (build `6a70e05`, iPad16,3, `HV_HZ=120`) puts the desktop phase's traps on TTBR0_EL1 written at
  27K/s (a process switch), the GIC's `IAR1`/`EOIR1` at 16K/s each and `TLBI VAE1IS` at 20K/s, not the timer reads.
  A TTBR0 write of the value it already holds now returns without saving or restoring its branch-cache stash; `IAR1`
  and `IAR0` read as spurious without the GIC lock when this CPU's line is clear (xnu reads IAR once more after every
  handler), and a spurious EOI (1023) is dropped before the lock.
- The stats line now names the busiest MMIO sites by device and offset (`hot mmio/s:`), so a register a device is
  being polled through can be read off directly instead of inferred from `slow mem causes: mmio N/s`.
- An eviction's unchain -- about 800 ms of a 64 MiB segment and the larger half of it -- is undone with the guest
  running, under the translation lock, on the path `chain()` already uses to rewrite a live branch; the segment's
  code is intact until the ring hands it over, and a CPU that meets it leaves by its stub, where the exit is
  translated afresh. Only the slot reclaim (`evict_drain`) stops every CPU, so the stop is now the scan (about 30 ms)
  and the drain (about 50 ms), not the whole eviction. `hv_evict_blocks` still finishes one for a caller that drives
  it (the tests).
- Not built or run here: this sandbox has no macOS or arm64 toolchain. The touched files pass a syntax check against
  stub Mach headers; the next phone log's `evictions` and `hot mmio/s` lines are what should settle them.

### A surface's page runs are remapped at once, not one at a time on the frame worker
- Stage Manager makes a surface for every window snapshot it draws, and a surface's pages are scattered in guest
  memory: `henge.log` (build 69d5040) counted about 131 runs for one 2080x1018 snapshot, and each run is a
  `vm_remap` syscall made on the GPU worker that also encodes the guest's frames. The runs are named first and,
  when there are many, remapped together on a concurrent queue; small surfaces keep the sequential walk, where
  dispatching costs more than it saves. The runs are disjoint, so they map the same pages either way, and the
  worker still waits for all of them before it makes the buffer over them.

### An eviction's longest stop was building its own work list, and is now spread over visits
- The ring takes a 64 MiB segment back every ten seconds or so of a boot, and a visit is allowed 2 ms with every
  CPU stopped (`evict_slice_us`). Building the list of exits chained into the segment from other segments was not
  one of the sliced parts: it ran after phase 0's timer had closed, reading each slot's placement site in an array
  80 MB away, 100-260K times for a segment. `henge.log` (build 575f06d, 2026-12-05) shows what that cost --
  `longest 895.2 ms` over 32 evictions, against `blocks 37` ms of block dropping in all of them; the 15.1 s of
  stopped time that session is the freeze the guest felt. The walk is now a phase of its own, sliced like the
  unchain and the drain after it: each visit reads a few more words of the incoming bitmap, and what it finds is
  grouped by the site's segment (pure array work, still in the visit that finishes the scan, so the rewrites to one
  segment's code pages still happen together) before the chains are undone. The bitmap is left alone until the scan
  is whole, because its bits are the work list; nothing can add one meanwhile, since the eviction's first visit has
  already dropped the segment's blocks and emptied every cache that could chain into it. The stats line prints it
  (`scan %.0f` beside `blocks`), so the next log says what is left of the longest stop.

### The cache keeps the plans that come back, not the newest few thousand
- A boot translates about 4M blocks and the default 24 MB arena holds about 46K plans -- a second or two of work --
  so recording every block kept the newest sliver of the boot and dropped everything else: 9.48M plans recorded and
  9.48M dropped in five minutes of `henge.log` (build 575f06d). A block that has not been translated before in the
  current window is now recorded only while the arena is under half full, where a cold boot still leaves a file of
  what it ran; past that the room goes to blocks that came back. "Came back" is `hv_trans_cache_hot`: a 1 MB
  bitmap of (VA, PA, flags) keys, cleared whenever making room turns the arena over, so it means translated twice
  since the last turn-over rather than ever. A collision only keeps a plan that may not have been wanted, and a
  plan still has to match the guest bytes to run.

### The cache keeps no host address, and a file that carries one is refused
- The exit stub's data is `{&m->slots[slot], target VA}`, and the first of those is an address of
  the run that emitted it -- the one host address in the emitted words that is not a pool value,
  which `record_plan` moves. A plan kept it verbatim, so replaying one placed a stub that read its
  chained target through the *recording* run's slot: `hv_chain_thunk` does `ldr x6, [x7]; ldr x15,
  [x6]; br x15`, so the guest branched wherever that word happened to point. That is the `unmapped`
  wedge after iBootStage1 (`pc` in the JIT region, reads at `pa a0`, writes at `pa -0x50`, about
  13M exceptions a second), and it happened on a boot whose cache file did not exist at all: a plan
  this boot recorded, for a block the JIT then dropped, is replayed by the same boot. The same
  build with `HV_TRANS_CACHE=` boots. The emitter now leaves those two words zero and
  `hv_translate_place` writes the slot it gave that exit, so a replayed block's stub names the slot
  replay took for it.
- `HV_TRANS_CACHE_VERSION` is 5, so a version 4 file (its stubs hold that slot address) is refused
  whole, as a version 3 file (whose blocks can hold the second placement's patched words, a branch
  to a host address of that run) already was. A replay that cannot take a slot for one of its sites
  is abandoned for a fresh translation, because a stub with no slot has nothing to name.
- The fingerprint now also carries `hv_translate_emitter_stamp`, `__TIMESTAMP__` of
  `core/translate.c`. Bumping the format string is something an author has to remember on every
  change to the emitter, and this is not: a rebuild that changed it refuses the file on its own.

### The translation cache now runs, keeps learning, and survives a kill
- It was never on in the app. The cache takes a path (`HV_TRANS_CACHE`) and nothing set one, so every
  start decoded every instruction again and henge.log had no `trans cache` line at all. Henge now
  points it at `Documents/tmp.cache`; a line in `henge-env.txt` still wins, and `HV_TRANS_CACHE=`
  turns it off.
- A boot that loaded a full file could not record a single new plan: `hv_trans_cache_load` sized the
  arena to what the file held, so the first miss found no room, and the cache stayed the first boot's
  first 24 MB for ever. Making room drops the oldest plans nothing replayed this boot (and, only if
  that is not enough, the oldest of the rest), compacts the arena and rebuilds the lookup index; the
  plans a boot does use are what survive.
- Replay placed every replayed block twice -- once itself, once through the caller's normal placement.
  That doubled the JIT region's growth for cached blocks, and the second pass's `record_plan` then
  wrote the first pass's *patched* words back into the cache: a chain into another block's host
  address, which the next boot would have replayed and jumped to. Replay now only fills the emitter's
  buffers, and placement (which patches and chains) runs once, exactly as for a fresh translation.
- The lookup index had no entry for anything recorded during a boot, and none at all until a file was
  loaded, so every miss in a recording boot walked up to 65,536 entries in a line. It is kept current
  as plans go in, which also lets a block the JIT drops be replayed from its own boot's plan instead
  of decoded again.
- Writing it out is now atomic (beside the file, then renamed), so a write cut short leaves the
  previous cache whole, and it is written while the Mac runs: every `HV_TRANS_CACHE_SAVE_SEC` (300 by
  default) and when the app goes to the background. A Mac that is swiped away never reached
  `hv_vm_destroy`, so waiting for the end to write lost exactly the work the next start wanted.
- `HV_TRANS_CACHE_MB` sets the arena (24 MB by default), and the interval stats line now says what
  the cache holds, how many blocks came from it and what share of translations that was, so whether it
  is working is a line in the log rather than a guess.

### A boot that loads a cache can record again
- `hv_trans_cache_add_plan` gave up as soon as the entry table was full, and a loaded file arrives
  with the table exactly as full as the file is: every boot after the first recorded nothing, so the
  cache never learned past its first boot's plans. Making room runs for a full table now, and frees a
  batch of entries (an eighth) rather than one per plan, which would have compacted the arena on
  every plan.
- A loaded cache gets headroom (an eighth more entries plus 256), a file smaller than the arena this
  boot asked for is read into that arena instead of leaving recording with the file's size, and an
  empty cache file (header only) no longer means "no room at all" for the rest of the boot.

### The cache is mapped, not read
- `hv_trans_cache_load` mapped nothing before: it read the whole 24 MB into a heap arena at every
  start, before the first block could be translated. The plans are now a `MAP_PRIVATE` view of the
  file -- nothing is read or copied, a replayed plan is a fault into the file's own page, and a page
  that making room moves is copied once. A file smaller than the configured arena is still read into
  the arena, because a small file must not cap what this boot can record.

### Plans are written grouped by guest page
- A dump wrote blobs in translation order, so the plans one page owns could sit 20 MB apart and cost
  a fault each. They are written grouped by guest page and VA, which is what a mapped load wants to
  read together. The entry table keeps its own order; only the blobs move, and each entry's offset
  follows its blob.

### A fault loop can no longer fill the disk
- Every undefined instruction was reported in full, backtrace and all, each time it was raised. A
  guest that keeps returning to one -- the last phone log ends on `undefined: pc fffffe00168c2e64
  insn e7ffdeff el1` -- faults thousands of times a second, and on the device that wrote a gigabyte
  of `henge.log` in a few seconds: stderr writes starved the boot, and the translation cache never
  got its own file written, so the next start had nothing to load. The first four strikes print in
  full; after that one line per 2^20 counts them, so the loop is still visible in the log.
- The same was true of `unmapped write/read` in the slow memory path, which a guest that stores
  through a bad pointer reaches every time (`unmapped write: pa ffffffffffffffb0 (va
  ffffffffffffffb0)` is a store through a null pointer with the MMU off -- the walk is flat then, so
  pa is va). It is capped the same way and now also says which EL faulted; first four in full, then
  one count line per 2^20.
- Loading the cache now says when there is simply no file yet, instead of reporting a first boot's
  missing file as one from another build; the two are different problems with different fixes.

### The display's refresh no longer waits for translation
- The refresh event and the time the Mac times its frames from (the display page's `+68`) were sent
  from `hv_pvg_lite_poll`, which runs on CPU 0's timer tick -- that is, when CPU 0 comes back to the
  dispatcher. A CPU translating through new code is away for milliseconds, so refreshes bunched and
  drifted by as much as translation took, and the Mac presented 15-25 frames a second where the mode
  asked for 60 or 120. They now come from a thread of their own, woken by the refresh's own due time
  rather than a poll twice a period, so the guest's frame clock is the wall clock whatever its CPUs
  are doing and an idle Mac is quiet: the old loop woke 2,000 times a second to find nothing due.
  CPU 0's tick keeps the GPU channel work, and falls back to sending refreshes if that thread could
  not be made.
- The cache's saver thread slept in 100 pieces of 10 ms to count seconds -- 100 wakeups a second for
  the whole life of the Mac. It waits on a condvar until the save is due now and the stop path
  signals it, so a shutdown is still immediate.

### The touch screen had a descriptor the guest could not read
- Endpoint 0's reply buffer was 512 bytes and port 2's touch-screen report descriptor is 675,
  so the guest got a short packet with the descriptor cut mid-collection. A HID driver cannot
  parse that, which left touch-screen mode with no digitizer contacts and no absolute-mouse
  face either, because report 0x08 is declared after the tenth finger. The reply now holds the
  whole descriptor (2048 bytes, checked at build time), and a reply a guest asks for in several
  data TRBs continues where the last one stopped instead of repeating its first bytes.
- A contact report is now always the 64 bytes its descriptor declares. It was 4 + 6 x contacts,
  so one finger went out as a 10-byte report for a report ID the driver parses as 64, and the
  driver drops those.
- Touch-screen mode sends the interface's absolute pointer until the Mac's touch helper reports
  its USB touchscreen ready, and the digitizer's contacts after that. Nothing writes a display
  UUID for port 2, so its digitizer could never reach the desktop on its own; the absolute
  pointer needs no association and every macOS follows it, which is what makes a tap land where
  the finger is. A lift repeats the last place instead of aiming at the screen's top left, and
  the face no longer presses its own button - a tap's click comes from the app, and both would
  click twice. `hv_xhci_set_native_touch` existed for this switch and nothing ever called it.
- The desktop-adoption wait now logs which screens report multi-touch when it times out, so the
  companion's log separates "the desktop has not adopted it" from "adopted, but the screen says
  it cannot be touched".
- `tests/test_usb_touchscreen.c` still expected the layout from before the fork merge (two ports
  without the touchscreen, three with it, and the touchscreen on port 3, where the absolute
  pointer now is), so it could not pass; it now checks the current four ports, the whole 675-byte
  descriptor, the absolute-pointer face with its position kept across a lift, and the full-length
  contact report.

### Native touch: the guest says which phase failed, and the mapping stops trusting the first match
- A setup that fails inside the Mac used to arrive as one status number: 5, "the Mac could not
  connect its touchscreen". The helper knows more than that -- which of its four phases ran out
  (the previous touchscreen detaching, the new one attaching, the display associating it, the
  desktop adopting it) -- and only it can know, because the engine cannot see inside the guest.
  It now sends that sentence with its status; Henge's log prints it as `hengevm: native touch: the
  Mac says: timed out waiting for the display to associate the touchscreen (gen 3)`, the status
  JSON carries it as `reason`, and Details shows it under Touch input instead of offering the same
  generic advice. A READY report clears it.
- The USB display mapper looked at whichever IOHIDDevice and IOHIDEventService matched first, and
  also failed the association check if the last property write had reported an error. A device that
  re-enumerates leaves two matching entries for a moment, so a UUID that had landed on the live
  device could be judged missing while the entry macOS was about to drop answered the query. Every
  match is now considered, and only a successful write is required.

### Machine identity: a model number, and a board serial that passes its check
- The board serial's seventeenth character is now its check character, the rule macserial's
  FORMAT.md documents for the 17-character format: each character counts as its base-34 value,
  tripled when its index has the same parity as the length, and the total is a multiple of 34.
  Before this the last character was just another digit of the mix, so the board serial was one
  that anything validating the shape -- a guest, a recovery server -- rejects.
- `devices/platform.c` also derives the Model Number (System Information's field beside the model
  identifier): eleven characters with the leading `Z` of a build-to-order part number, from the
  same ECID, so it is stable for a machine and differs between machines. `host/dt_fixup.c` writes
  it into the tree's `model-number` while iBoot runs, one shot like the serials, and the boot log
  prints it. The model identifier was already reported (`--model-id`, and the app's "Also report a
  model identifier"); this adds the number that goes beside it.
- What this does not do is sign in to iCloud or the App Store. Apple documents iCloud in a macOS VM
  only for macOS 15 and later, with an identity derived from the host's Secure Enclave
  (Virtualization framework); a JIT-emulated vmapple has none, so no serial, board serial or model
  number here makes Apple's servers accept the guest as one of its Macs. These values are one
  coherent machine identity -- About This Mac, model-aware installers, recovery servers -- not
  Apple-issued credentials.

### Persistent translation cache, phase 3: the translation itself, keyed on the guest's bytes
- Phase 1 kept block metadata and phase 2 re-translated it, which is the same work as a cold miss.
  The cache now keeps what `hv_translate_emit` produced -- the hot part's words, the cold part's
  with its literal pool, the branches between the two parts, and the chainable exits -- as a plan
  per block, and `hv_translate_place` is run on it, so no guest instruction is decoded again.
  Nothing written is a host address: the pool's two pointer values (a RAM region's host pointer and
  its code map) are stored as an offset and a region index, and placement turns them back into this
  run's pointers. A block whose pool holds an address the format cannot move is not cached.
- An entry is used only for the exact bytes it was made from: each keeps the FNV-1a of the
  instructions, and `lookup()` compares it against the page it is about to translate at the same VA,
  PA and flags. A cache from another boot, another macOS build or another machine is skipped block
  by block, and the file is refused whole when the emitter's fingerprint differs -- format version,
  every knob, `HV_MAX_BLOCK_INSNS`, `sizeof(HvBlock)`, chaining and slow memory. That fingerprint
  covers what the per-block hash cannot see: the same bytes translated by another emitter.
- Replay happens on a miss in `lookup()`, not at start-up. Phase 2 replayed in `hv_machine_init_jit`,
  before the firmware was in guest RAM, so the bytes were not there to check and every entry whose
  page generation matched (which a fresh boot's all do) placed whatever memory held then. Replayed
  blocks now take exactly the path a fresh translation takes after placement: exit slots handed out
  again (a slot number means nothing across a boot), early chaining to blocks already there, and a
  full flush no longer drops the plans, because a plan is the translation of a page's bytes and a
  flush does not change those.
- Keepers: 65536 entries and 24 MB of plans per boot, both bounded in `hv_machine_init_jit`, and
  the arena's size is the file's. Recording costs a copy of each block's words and a lock (CPUs
  place in parallel, outside the translation lock), so it only runs when a dump path is set; the
  boot says `hengevm: trans cache: N plans (M MB) from ...` on load and `wrote ...` at shutdown.
  `docs/trans-cache.md` has the env vars and what each line means.
- `tests/test_trans_cache.c` rewritten for the new file: plans round-trip byte for byte, the pool's
  offsets and kinds survive, a file from another fingerprint is refused, a plan whose length was
  damaged is refused whole, a full arena stops recording without moving the count, and the index
  finds an entry by VA, PA, flags and hash. gcc here builds and runs it (`trans_cache: 0
  failures`) and syntax-checks `core/translate.c` with `-Wall -Wextra`; placement from a plan was
  not run -- that needs an arm64 host with the hypervisor frameworks, which this sandbox does not
  have.

### The Mac's helper starts even when launchd will not start it
- The wrapper launchd runs waited for the Dock by name for up to three hundred sleeps of a second
  before starting the helper: five minutes of a login item that was only sleeping, and on a guest
  whose session takes longer the wait ended without a helper at all. It now waits ten seconds,
  accepts Dock, Finder or loginwindow, and starts the helper anyway — the loop starts it again two
  seconds after it exits, so one started too early costs a restart, not a login.
- When launchd had the job loaded but never ran it (a background item macOS has not been allowed to
  run, a job launchd is throttling after it kept exiting), the set up command finished and the
  helper simply was not there, which is what "the helper never starts" looks like from the Mac. It
  now starts the helper itself, as a child of the Terminal that ran it, so touch and the clipboard
  work in that session and launchd owns it from the next login. `tools/henge-agent.m` takes a lock
  in its own directory and a second copy exits, so a job that was only slow cannot leave two
  helpers pumping the clipboard or two touch companions claiming the USB device.
- Why the touch companion never came up was only in the unified log, where nobody looks first: a
  launch macOS refused logged nothing but "did not launch", and a companion the system killed
  logged "stopped after 0 s" with no reason. The helper now records the `NSError` from
  `launchAndReturnError:` and every exit's status or terminating signal, and appends those lines to
  `~/Library/Application Support/Henge/helper.log` (cut at 256 KB) as well as NSLog; the set up
  command prints the file's last lines when the companion is missing, which is the half that was
  silent.
- Not built or run here: `tools/henge-agent.m` and `host/share.c` need a macOS SDK. The set up
  command it writes is checked: `tools/check_install_script.py` extracts it from `host/share.c` and
  `sh -n` accepts it.

### MMU fast path: wider TLB (phase 4)
- `HV_TLB_BITS` raised from 14 to 15: 32768 entries per EL (512 MB of 16 KB pages) instead of 16384 (256 MB), so xnu's working set overflows the software TLB less often. `HV_CPU_RET_TAB` moved to 0x401000 to make room; the layout `_Static_assert`s and `put_tlb_slot`/`hv_tlb_code` adapt through the macro, so translated code and the C side agree.
- `hv_tlb_refill` keeps its miss/device handling on the cold path; only the ordinary RAM hit fills and returns 0.

### Persistent translation cache, phase 2: population, invalidation, replay and file I/O
- `HvMachine` now owns an `HvTransCache` (capacity 2^18 entries). `hv_machine_init`/`_init_jit` load it from the `HV_TRANS_CACHE_LOAD`/`HV_TRANS_CACHE` path when set, then replay it; `hv_machine_free` dumps it to `HV_TRANS_CACHE_DUMP`/`HV_TRANS_CACHE` when set.
- Every block published in `lookup()` (dispatch.c) records a metadata entry; a full flush (`hv_flush_blocks`) resets the cache, and stale entries are skipped on replay by `page_gen`/`jit_gen` mismatch.
- `hv_machine_replay_trans_cache` re-translates entries whose guest page and full-flush generation still match, repopulating the hash and chunks. `hv_trans_cache_find` added for targeted lookup.
- `hv_alloc_block_in_seg` exposed (renamed from the static helper) so the replay path shares one allocation path with the translator.

### Persistent translation cache, phase 1: metadata only
- `core/trans_cache.c` adds a metadata-only translation cache: `HvTransCache` stores block metadata (guest VA/PA,
  flags, instruction count, page and JIT generations) with no host code pointers or JIT bytes, so nothing in it can
  be replayed into stale memory. It can be dumped to and loaded from a small binary file (magic, version, count,
  fixed 32-byte records) with validation of magic, version, count and trailing bytes, and its path comes from
  `HV_TRANS_CACHE` (or `HV_TRANS_CACHE_PATH` / `HV_CACHE_FILE`, with `HV_TRANS_CACHE_DUMP` / `HV_TRANS_CACHE_LOAD`
  overriding for the two directions). `HV_TRANS_CACHE=0`-style use is left to the caller; this phase wires nothing
  into the JIT, so behaviour is unchanged. `tests/test_trans_cache.c` covers init/free, capacity, round trip,
  corruption, trailing bytes, reset and the env hook.

### Engine settings: a switch for every knob, not a text box to spell them in
- Settings > Performance > Engine settings was a `TextEditor` for KEY=VALUE lines, which meant spelling
  `HV_TLB_FLUSH_ALL=0` exactly right to leave a knob alone, and knowing the name of every knob. It is now one switch
  per knob (`EngineTuning.knobSections`), each showing a sentence about what it does and writing the value the knob
  means when on and when off -- `HV_RANGE_DROP` 256 against 0, `HV_SMC_FINE` 2048 against 0, `HV_EVICT_OWN` 1 against
  0 -- so the screen never shows an on switch the engine read as something else.
- Sixteen of the engine's twenty-four knobs are on the screen. Five stay on Performance, where they already had toggles:
  refresh rate, superblocks, grouped accesses, idle spin and the disk flush. Three are the tests' experiment hooks
  (`HV_K1`-`K3`), and `HV_JIT_SEGMENTS` and `HV_JIT_CAP` take a count rather than on or off; the screen's footer says
  so instead of pretending they are switches.
- Every switch is written on every apply, in `EngineTuning.apply` after the typed lines and before
  `Documents/henge-env.txt`: what the screen shows is what the engine is given, a line left in the old field cannot
  quietly win over a switch, and the file copied from a build machine still has the last word. "Back to the engine's
  defaults" clears every choice and shows the engine's own value again.
- Not built or run here: SwiftUI needs an iOS SDK. `ios/scripts/check_display.sh` type-checks the app on a Mac; this
  sandbox has neither, so the screen was written against the same `onChange(of:)` and `Form`/`Section` style the rest
  of Settings uses and not compiled.

### The Mac's serial, board serial, UUID and ROM, all from one ECID
- The serial itself was never garbled: `hv_serial_from_ecid` writes twelve ASCII characters from an alphabet without
  I or O (`tests/test_serial`: `W80NMYM84G8C from ECID 0x1234`). What reads as symbols is what a guest prints for an
  identity field that holds something else: the vmapple config region has a slot for the serial and, as far as its
  layout can be read (`VMAppleCfg` in QEMU's vmapple machine, serial at 0x380 there and 0x500 here), not for a board
  serial, a platform UUID or a ROM, and macOS asks for all four. The firmware fills the parts Henge leaves alone with
  QEMU's defaults (`unk8` is the literal string `"D/A"`, the rest zero), and those are the fields that come back as
  junk where a Mac's identity belongs.
- `devices/platform.c` now derives the whole set from the ECID and the NIC's address, as OpenCore's PlatformInfo
  supplies it: the serial unchanged (a disk installed before this keeps its name), a seventeen-character board serial
  from the same alphabet that starts with the serial's first five characters so `--serial` takes its board serial with
  it, a version 4 UUID over bytes derived from the ECID rather than random (a real Mac's IOPlatformUUID survives a
  reboot, and so does this one), and the ROM, which is `mac_en0` itself -- the address the guest's NIC already reports,
  so the two cannot disagree. `host/vm.c` logs all four at boot, before the guest runs.
- They reach the guest through the device tree's own properties, which is where macOS reads them: `host/dt_fixup.c`
  rewrites `serial-number` and `mlb-serial-number` when the firmware's tree carries them as printable strings, and
  `system-id` when it is sixteen bytes (a UUID, not a string). A tree without them is left untouched, and a property
  that is binary or shorter than the value is not ours to set, so nothing is invented that the firmware does not
  already have; the installer keeps the stock identity. The handoff is one-shot (`hv_dt_fixup_set_identity` before
  `start`), so the next machine does not inherit this one's names.
- Built and run here with gcc: `tests/test_platform.c` (12 and 17 characters from the alphabet, board serial following
  the serial, version-4 UUID and variant bits, ROM, stability across calls, 1000 consecutive ECIDs with no shared
  serial or UUID, `--serial` kept as given) and the new cases in `tests/test_dt_fixup.c` (an ADT and an FDT with the
  properties, a second pass changing nothing, an 8-byte `system-id` left alone, the next start without an identity
  leaving the stock serial). Not built or run here: the engine and the app (no macOS, arm64 toolchain or iOS SDK), and
  no guest was booted -- whether the guest's tree carries these properties at all is what the boot log will show, and
  if it does not, the config region's serial is still the only identity the firmware exposes.

### An eviction does not have to undo the chains that die with their segment
- Phase 1 of an eviction (`evict_unchain`) undoes every chain into the segment being taken back, and it is nearly
  all of what an eviction costs: `henge.log` (2026-12-05, `HV_CHAIN_SEG=0`, 120 Hz) has `12 evictions: 9036 ms
  (blocks 18, exits 8936, icache 29, 3190 visits, longest 40.5 ms, 0 rushed)`, 3244K exits at 2.75 us a slot. The
  `HV_CHAIN_SEG=1` run in the same log (below) puts a quarter of a segment's chains in the hands of another
  segment's code, so three quarters are chains whose source block is in the same segment as their target.
- Those need nothing undone here. When the ring takes the segment back, the code the site's B lives in goes with it,
  so there is no surviving branch to point back at its stub, and the slot is already in `seg_slots[seg]`, because
  placing the site put it there: `evict_drain` frees it with the rest of the segment's own slots, in memory order at
  0.12 us a slot rather than the 2.8 us this walk costs a slot in the order of the bitmap.
- `HV_EVICT_OWN=1` (off unless asked) skips a chain whose site (`slot_site`, in the source block's code) is inside
  the segment being evicted, and leaves `slot_tseg` and `slots[idx]` for the drain, which removes the bitmap entry,
  unlinks a cross-page slot and frees it. The chains that keep their stop are the ones that must be undone: another
  segment's block branching into this one, whose site does survive.
- What that should do to the run above: the exits phase falls from 745 ms a segment to about the 180 ms the 65K
  cross-segment chains cost at 2.8 us, and with the drop (18 ms) and the drain (~50 ms over 12 evictions) the stop a
  segment costs goes from ~750 ms to ~250 ms. It costs nothing at run time -- every chain is still made, so
  `chained/s` and `ijc fills/s` should read like the `=0` run, not like the knob run's 1M/s of refusals.
- Not built or run here: this sandbox has no macOS or arm64 toolchain. `own`, a new counter printed after `through
  slot alone`, says how many slots a walk skipped; with `HV_EVICT_OWN=1` it should be about three times `exits
  unchained`, and `evictions ... ms` should fall by that factor with frames unchanged or better. `HV_EVICT_OWN=0`
  against `=1` on the same build is the A/B, and the drain's work is the invariant: `own` slots must never be freed
  twice, which `seg_slots[seg]` and the frozen `evict_slots_n` keep apart.
- Measured on the phone (`henge.log`, 2026-12-05, iPad16,3, 8192 MB, 1536 MB cache, `HV_HZ=60`, `HV_RECHECK=0`,
  `HV_SYNC_WAIT=0`, `HV_EVICT_OWN=1`): `10 evictions: 4012 ms (blocks 15, exits 3936, icache 2, 1148 visits,
  longest 103.5 ms, 0 rushed), 1683K blocks dropped, 650K exits unchained, 488K through slot alone, 1923731 own`. The
  split is the one the `HV_CHAIN_SEG` run predicted, to a tenth of a percent: 1923K of 2573K slots (74.8%) are chains
  whose site is in the segment being taken back, and 650K are the ones another segment's code keeps.
- Per segment that is 401 ms against the `=0` run's 753 (12 evictions, 9036 ms, 3244K exits, the same ~270K slots a
  segment): 47% less, 4.0 s of a 135 s session (3.0%) where it was about 7.5 s. Not the predicted 180 ms, and the
  reason is a cost the prediction spread evenly over the walk: `810K x 6.05 + 2430K x 1.66 = 8936 ms` reproduces the
  `=0` run and `650K x 6.05 = 3933 ms` the `=1` one, so a chain undone inside its own segment cost 1.66 us (its site is
  in the same segment, so the misses that reach the target reach it too) and a cross-segment one 6.05 us -- its site
  is in another segment's code, a second miss stream, plus the branch rewrite and its instruction-cache line. The
  three quarters this knob skips were the cheap three quarters: 401 ms is the floor of this idea, not a step on the
  way to 180, and the remaining quarter is where an eviction's time now lives.
- The worst single stop grew, 40.5 ms to 103.5 ms, which is the number that matters for a visible hitch: unproven, not
  refuted. The visit budget is the same in both logs and the `=1` session ran at 60 Hz with `HV_QOS=ui` and its CPU
  thread took 43-97% of intervals (a 103.5 ms visit with 2.8-3.4 ms average visits is one preempted slice), so a
  `=0`/`=1` pair on one build is still what would settle it. What the run does show is that the invariant held: 10
  evictions, `own + unchained` = 2573K slots for 10 segments of the same 257K, the guest ran on to 153 s and 24-35
  GPU frames a second, and nothing suggests a slot freed twice.
- Stayed off unless asked (`HV_EVICT_OWN=1` in `henge-env.txt`): 3% of a session for a bookkeeping change whose one
  invariant cannot be seen from the counters is not a default until a paired run says the worst stop does not grow.
  Nothing in the run points at a runtime cost (the chains are still made: `chained/s` 37-248K/s across the session),
  but that too is a paired run's business.

### The serial a Mac reports is at the offset iBoot reads
- `devices/cfg.c` placed the serial, model, SoC name and the rest at 0x500, following the array sizes in QEMU's source, but iBoot reads them at 0x380 (the offsets the QEMU patch documents). Every machine therefore reported whatever sat at 0x380 -- zeros and the scratch area -- as its serial, which is the garbled value. The fields now sit at 0x380, with the cpu-id array kept at its full size and the scratch area shortened to the padding iBoot never reads.

### A Mac's identity can be reset from its settings
- Machine settings now has **Reset Machine Identity**, which derives a fresh serial, board serial, UUID and ROM from a
  new random ECID (the same way a new Mac gets one at install). The Mac must be shut down first; any instant-resume
  image for it is discarded, since it belongs to the old identity. macOS keeps the identity it was installed with, so
  a Mac installed before this still reports its original serial unless it is reinstalled.

### Cross-segment exits are now undone in site order
- `evict_unchain` used to walk the evicted segment's incoming bitmap in target-slot order, so the sites it rewrote
  jumped from segment to segment with every slot: the code pages of one segment were touched, then another, then the
  first again, and the instruction-cache lines each rewrite needs were never warm. The cross-segment slots (the ones
  `HV_EVICT_OWN` leaves for the stop) are now collected in `evict_begin` and reordered by the segment their placement
  site lives in, one segment's code pages at a time, before the walk starts; the incoming bitmap is consumed and cleared
  in the same pass, and own entries are counted there rather than during the walk.
- What changes is the order of the rewrites and the prefetch that goes with it (slot arrays and the site/cond words a
  few entries ahead, in the new order); what an eviction does, and what it leaves in `slot_tseg`, `slots`, `incoming`,
  `seg_slots` and the rewritten words, does not. `tests/test_jit.c`'s `test_evict_slices` compares the one-visit and
  sliced runs byte for byte, and that is the invariant this change has to keep. Not built or run here (no macOS, arm64
  toolchain): the next `henge.log`'s `evictions ... ms` and `longest` are what say whether site order bought anything,
  and `HV_EVICT_OWN` stays off unless asked until a paired run settles the worst stop.

### A chain into another segment is not what an eviction pays for (measured, not taken)
- Refusing a chain whose source and target are in different ring segments (`HV_CHAIN_SEG`) was built on the reading
  that `evict_unchain`'s 4.07M exits -- 13.7 s of a 240 s session, `henge.log` build `55840e6` -- were cross-segment
  chains that a same-segment rule could remove. Three runs on the build with the knob say otherwise (`henge.log`,
  2026-12-05, iPad16,3, 1536 MB cache, `HV_JIT_POISON` off):
  - `HV_CHAIN_SEG=0`, 120 Hz: `12 evictions: 9036 ms (blocks 18, exits 8936, icache 29, 3190 visits, longest 40.5
    ms, 0 rushed), 2059K blocks dropped, 3244K exits unchained, 635K through slot alone` -- 745 ms of exits a
    segment, 270K slots a segment.
  - `HV_CHAIN_SEG=1`, 120 Hz: `5 evictions: 2700 ms (... exits 2676 ...)` at 96 s and `7 evictions: 4183 ms (…
    exits 4111 …)` at 134 s -- 535 and 588 ms of exits a segment for 205K and 206K slots, which is 2.6 and 2.9 us
    a slot against 2.8 in the `=0` run: a quarter less work, at the same cost a slot, and nothing like the collapse
    the rule was for.
- The walk is over the segment's own exits, not over chains into it. `hv_translate_commit_slots` registers every
  exit's slot under the segment of its stub, which lives in the source block's own code, so reclaiming a segment
  meets ~1.8 slots per block of it (270K for ~153K blocks) whether anything chained or not; refusing cross-segment
  chains removed only the 65K of those registrations that named another segment, 24%, and could not touch the rest.
  The number to attack is the 270K slots a segment's own exits leave behind, at 3.4 us each, with the site's B
  rewritten back to its stub in an instruction-cache pass -- not the chains.
- What the rule cost is why it is reverted instead of kept as a knob: a refused chain is attempted again the next
  time that exit runs, so the refusals are not one-off. `refused/s` ran 300K-1.4M/s against `chained/s` 6-59K/s,
  the stub's indirect-jump cache filled 380K-1.5M/s (mostly `same salt`), and `translation lock` waits went from
  25/s in an idle baseline to 26-137K/s, 1-8% of a CPU an interval, on the lock every chain attempt takes. No
  frames can settle the trade either way: the `=1` run's `GPU frames/10s` 317 at 132 s (translating 25K blocks/s)
  and the `=0` run's 225 at 196 s and 248 at 206 s (`wfi 6067/s`, 295% idle) are different phases of a boot.
- The 60 Hz session in the same log is not a baseline for anything: its `[tuning]` list names no `HV_CHAIN_SEG`, yet
  `refused` is 143K-1.4M/s from its first stats line, so it ran with a knob its environment did not name (the knob
  table is process-global; the value reads as carried over from the session before, or set outside the environment).
  It presented 310 frames per 10 s of 600 refreshes (52%) in its first 50 s, while booting.

### An app launch pays for the code cache, and the first minute is the guest's own
- `henge.log` (build `55840e6`, 2026-12-05, iPad16,3, HV_HZ=120, HV_REVIVE=1, 4 CPUs, 8 GB, 1536 MB cache) is the
  log after the `+68` revert, and it splits what is left of the stutter in two:
  - 3-120 s: `display swaps/10s` 11-215, and in the intervals sampled there (18 s, 21 s, 23 s) `wfi 0/s (0%
    idle)` with `cpu thread ran 88-92%`: all four guest CPUs are running guest code, while `translated` is 40-195K
    blocks a second. That is macOS booting, logging in and starting its desktop, and the host withholds nothing:
    `GPU frames/10s` tracks `display swaps/10s` in 20 of the 23 intervals and is at most 30% ahead in the others.
  - 130-242 s: 147-568 swaps per 10 s, `translated` down to 200-500/s from 112 s on and `wfi` 123-246% idle. The
    same guest with nothing left to translate is smooth: 31-57 frames a second.
- The code cache fills at 62 s (1536 MB, ~4M blocks) and the ring then takes back 15 segments: `evictions: 13768
  ms (blocks 20, exits 13683, icache 35, 4836 visits, longest 43.8 ms, 0 rushed)`. Those three numbers are
  `evict_phase[0..2]` in ms, so all but 55 ms of it is phase 1, undoing the exits in other segments that were
  chained into the one being taken back: 4.07M of them at ~3.4 us, in 4836 visits that each stop every vCPU, so
  13.7 s of the session with the guest held still. `rushed` is 0, so this is not a writer that ran out of room
  between slices: it is the cost of the chains.
- A new app is what spends it. At ~233 s the guest starts translating again (22K blocks a second and 28% of the
  interval in the translator at 239 s) and the ring takes back six segments in that burst, the last six at ~1.2 s
  each: about a million cold translations and 7 s of all-CPU stops, and then smooth again. That is the few
  seconds of lag a launch costs. The two worst intervals of the first session sit on evictions as well: 11 swaps
  at 80 s (evictions 3-5, with `wfi 16143/s (310% idle)` at 75 s) and 55 at 110 s.
- Nothing in the display path is changed here: `refreshes/10s` is 976-1189 throughout, and the Mac shows every
  frame it makes except in those three intervals. What this says for the next change is that the ~1 s a segment
  the unchain costs is the number to cut -- the slices keep up already -- or that the work has to happen without
  parking the vCPUs, which is what phase 1's safety argument would have to carry.

### A guest shutdown runs into an instruction this build cannot decode
- The same log's first session ends at ~242 s with `undefined: pc fffffe00137287f4 insn e7ffdeff el1` repeated
  some eighty times (208 bytes a dump), with the same backtrace and `vbar fffffe00136db000` every time, until
  Henge is restarted at 255.7 s. The stats block just before it reads `translated 22129/s (28% of time)`, `15
  evictions`, and `waits: tlbi acks 7872/s 98.8%`. Every dump is `hv_raise_sync(HV_EC_UNKNOWN)`, so the guest
  took a synchronous unknown exception at that pc and came back to the same one: it is not making progress
  through the instruction, whatever it is.
- That session was ended by the operator restarting the Mac, and macOS reports its own shutdown as "your computer
  restarted because of a problem", so this is not a crash to chase first: the loop is on the way out, not on a
  desktop that had been drawing for 230 s. Two things still put a kernel pc on an instruction this build cannot
  name -- the guest really runs an encoding the translator does not decode, or a pc was sent somewhere wrong, and
  the ring had just taken back six segments (a chain into one being the way a pc goes wrong). `HV_JIT_POISON=1`
  makes anything still leading into an evicted segment fault where it is used, which tells the two apart; the
  next run (this build, these settings plus that knob) says which.

### A refresh's time is when it happened, not when it was due
- `8211fd2` (cherry-picked as `a2d926f`, `088243a`) moved the time at `+68` from the moment `vblank()` sent the
  event to the time the refresh was *due* on a series it began keeping, and `2d3abe1` kept that series through a
  late poll. The stutter was bisected to that commit, and the runs bear it out: before it, `henge.log` (build
  `d670c4f`, 2026-12-03, HV_HZ=60) has the Mac presenting 11-27 frames a second; after it, `1.6-1.8` at 60 Hz
  (build `692a6de`, 2026-12-05) and 14.8 at 30 Hz (build `a4be4d1`, 2026-12-05). Keeping the phase (build `a4be4d1`)
  did not recover it.
- `henge.log` (build `a4be4d1`, 2026-12-05, iPad16,3, HV_REVIVE=1, 4 CPUs, 8 GB) is two sessions, 30 Hz for 90 s
  and then a reboot into 120 Hz for 80 s, and it clears everything downstream of the guest: the host sends every
  refresh the mode asks for (`refreshes/10s` 247-306 at 30 Hz, 997-1246 at 120 Hz), every flip is shown
  (`GPU frames/10s` equals `display swaps/10s`), there are no evictions, and 95 s of drawing took `encoding 0.18 s`
  and `waiting for the GPU 0.01 s`. The Mac still presents 48-271 swaps per 10 s at 30 Hz and 72-587 at 120 Hz -- 15
  and 25 frames a second -- so it is the guest that decides when a frame is ready, and the only thing this device
  hands it that changed at `8211fd2` is `+68`, which WindowServer times its frames from.
- `+68` is the delivery time again, on the guest's own clock, and the next refresh is due one period after this
  poll -- the two lines `8211fd2` replaced, restored. A due time is always a little behind the event that carries
  it (up to a tick, and up to a period with the series), which is a deadline already gone by the time the guest sees
  it.
- The `display swaps/10s`, `refreshes/10s` and `GPU frames/10s` in the 10 s perf line stay: they are what separates
  a Mac that draws slowly from a display that drops what it is handed, and in `a4be4d1` they say the display drops
  nothing.
- The next log (`henge.log`, build `55840e6`, 2026-12-05, iPad16,3, HV_HZ=120, 1536 MB cache) has the Mac
  presenting 147-568 swaps per 10 s -- 31 to 57 frames a second -- for the 110 s after it finished booting
  (130-242 s), against 11-215 while it was still booting. The 60 Hz session of `692a6de` presented 16-18 per 10 s
  and the 30 Hz one of `a4be4d1` 48-271, so the due time was the stutter. 60 Hz has no log on this build yet, and
  `SettingsView`'s "60 Hz is smoother" is still unmeasured.
- The 10 s intervals understate it: on this build at 120 Hz, the operator's Activity Monitor graph of a later
  27-minute session (`64000 execs, 684320 draws`) is a flat low line at 120 frames a second while the desktop is
  idle, about 40 with a window animating (smooth, with the occasional missed frame), and an app launch shows as a
  short burst of CPU with a brief lag. The display is not what limits the Mac any more.
- Not built or run here: this sandbox has no macOS or arm64 toolchain.

### An eviction stops slicing once the writer has no room to run in
- `henge.log` (build `693894e`, 2026-12-04, iPad16,3) is the log the slicing was supposed to fix, and it is worse:
  5 evictions, `5043 ms` of phase 1, but `1100 visits` for them -- 220 stops of every CPU per 64 MiB segment, `83.5 ms`
  the longest. `longest` fell as intended, and the rest got worse. The log says why: the guest fills a segment in
  ~0.45 s (597 to 1450 MB in 6 s) while an eviction needs ~1 s of work, so the eviction cannot keep up, and once the
  writer is at the ring's end it cannot place a block at all. Every failed translation then sets `flush_pending` and
  kicks every CPU (`hv_translate`'s `evict`), and the visit that buys is another 2 ms slice the guest cannot use: 220
  full stop-the-world round trips, each a kick and three parks and three unparks, for one segment. The gaps add ~1 s
  of wall time to the ~1 s of work, so the ring starves and translation stops, which is what the stutter became.
- The writer now says when it has run out: `HvMachine.evict_hurry`, set where a translation finds no room (and at
  `evict_begin` when the ring has none already). With it set the visit is not sliced -- no deadline, no gap -- so the
  rest of the eviction, chains and slots, is done in that one stop and the writer gets the segment back. The slices
  are kept for the case they were meant for, a ring with room to fill, where the guest really does run between them.
- The unchain's prefetch was one bitmap word ahead, two or three slots, which is *less* than one slot's own stall:
  `1377K` unchained exits took 5.0 s (3.6 us a slot) while the drain of a segment's own slots, the same eight arrays
  but contiguous and prefetched sixteen slots ahead, took `0.12 us`. It now asks for the slot arrays `16` words ahead
  and for the two words each rewrite stores into (`site`, and `cond` when there is one) `8` words ahead, by which
  time their entries are in memory. A slice's deadline is also checked every 64 slots instead of every 256, so a visit
  overruns by a sixty-fourth of itself and not by a quarter.
- `--stats` adds `rushed N` to the eviction line: how many visits had to finish the eviction in one go because the
  writer was out of room. A log where `rushed` is most of `visits` is a cache too small for what the guest translates,
  not a pacing problem, and the next step is the eviction off the barrier rather than another slice size.

### A segment is taken back a segment before it is needed, so the chains into it are sliced too
- `henge.log` (build `6e95877`, 2026-12-04, iPad16,3) says what the first version of this missed: 7 evictions in 90 s,
  `5848 ms` of phase 1 over all of them -- about 840 ms each -- in 44 visits. The sliced pass (the segment's own
  exits' slots) did its ~50 ms an eviction; the rest was the exits in *other* segments chained into the one being
  taken back, which that build still undid in the one visit with every CPU stopped. The stalls did not change.
- The ring now takes a segment back one segment before the writer needs the room (`hv_jit_evict_due`: the writer has
  entered the last segment it may use) and keeps the writer out of it until the whole eviction is done
  (`hv_jit_evict_done`, which is what moves the ring's writable end -- the taking back no longer does). The gap is
  filled by the rest of the current segment, about 12 s on the phone at the 5 MB/s the last log translated at, for
  ~0.9 s of work. That work is the chains into the segment, and then its own exits' slots, both in slices
  (`HV_EVICT_SLICE_US`, now 2 ms, with 4 ms of the guest running in between, `HV_EVICT_GAP_US`). The slot reclaim
  starts in the visit where the chains are done, with every CPU stopped, so no CPU is inside the segment while its
  slots are handed out again.
- A CPU can still meet the segment while the chains are being undone: by a site not reached yet, whose code is
  intact -- the ring does not write there until the eviction is done -- and is a translation of the guest's own
  words, so it runs the block it expected and leaves by its stub, where the exit is translated afresh. The first
  visit (hash unlink, front and branch caches, return predictions, ~2 ms) is what stops any new chain being made.
- `--stats` adds `longest N ms` to the eviction line: the longest stop any single visit cost, which is the number
  the display shows. `tests/test_jit.c` gains `test_evict_slack` for the ring's arithmetic. Neither can be compiled
  or run on a Mac from this machine; the next log is what says the stalls are gone.

### An eviction's freeze is now bounded, not the whole segment
- `hv_evict_blocks` freed a whole 64 MiB segment of the code cache with every vCPU stopped: taking the blocks out
  of the hash, emptying the caches, unchaining the exits that led into it and then reclaiming its own exits' slots, which
  is nearly all cache misses in arrays tens of MB apart. `henge.log` (build `7842e4e`, 2026-12-04) puts 1392 ms of one
  eviction in the slots' phase alone (`exits 1389`), which is the 1.4 s the display stalls for.
- Everything that keeps a CPU from entering the segment now happens in one visit with every CPU stopped as before: the
  hash unlink, the front/branch caches, and the exits in other segments chained into it. Only the reclaim of the
  segment's own exits' slots is sliced, seven or a time budget a visit (`HV_EVICT_SLICE_US`, 8 ms, and
  `HV_EVICT_GAP_US`, 8 ms, of the guest running in between), so the guest keeps time flowing and the worst stall is a
  slice, not the segment. The total work is the same, spread over a few more stops, and the stutter a slice shorter
  rather than one long freeze.
- A ring that wraps back to the segment gets code placed in it while the rest is drained: those slots are new entries
  after the ones the eviction owns, kept for the next eviction, and the segment is not poisoned then (nor reused at
  once). A full flush resets an eviction in progress rather than walking tables it is about to drop.
- `--stats` ends the eviction line `(blocks N, exits N, icache N, N visits)`, so the next log says whether slicing
  engaged and what a visit cost. Nothing here can be timed on a Mac from this machine.

### A surface's pages are mapped where the descriptor put them
- The runs change below handed a surface's page entries to `map_guest_pages`, the helper the task-memory path uses,
  and that helper takes 16 KB page numbers. A surface's descriptor is not that: it names each 16 KB of the surface
  with `physical >> 12` and bit 0 for present (`surface_pages`' own comment says so), so its entries step by 4 and
  an entry's address is its own `<< 12`. Every 16 KB of every surface was mapped from four times its real guest
  address, and left as a zero page once that address ran past the end of guest RAM.
- That is a GPU writing window snapshots over unrelated guest memory. `henge.log` (build `22a2c49`, 2026-12-04) is
  the first build with it, and the first log of this Mac that panics in a loop: WindowServer died three times in
  290 s, each time `panic(cpu 3 caller 0xfffffe0022716920): Invalid queue linkage:
  elt:0xfffffe002690e8d0 {prev:0xfffffe2017e587c0, next:0xfffffe2017b294c0, prev->next:0,
  next->prev:0xfffffe002690e8d0} @mpsc_queue.c:46`, with the same element and the same pointers on all three boots
  -- the same pixels over the same kernel addresses, which is not what chance corruption looks like. One 43-surface
  interval in the same log reads `surface setup 0.00 s in 43 (remaps 0)`: every entry of those surfaces, taken 4x
  too far, was past the end of the guest's memory, so the buffer had nothing mapped in it at all (`pass loads ref
  ...: a texture with no memory behind it` is in the same seconds). The boot before this change (`a2d926f`) ran
  sessions to the end without a guest panic.
- `map_surface_pages` now maps a surface from its own entries: one `vm_remap` per run of entries that step by 4, the
  fallback page by page where a run crosses a RAM region, absent pages left zero, and the same `remaps` count in the
  perf line. `map_guest_pages` is back to its old signature, used only by the task path. Nothing here can be
  compiled or timed on a Mac from this machine: the next log is what says the panics are gone.

### A new surface maps its guest pages in runs
- `newSurface:` built a surface by `vm_remap`ing each 16 KB page of its descriptor on its own. A 2420x1668 screen is
  990 pages and a window snapshot 2048x1336 is 838, so every surface Stage Manager makes for a window it draws cost
  up to a thousand mappings, on the GPU worker, which is also where the guest's frames are encoded. In `henge.log`
  (build `a2d926f`, 2026-12-04) the log's last full 10 s interval, a Stage Manager slam, shows `display swaps/10s 45`
  with `refreshes/10s 1214`: the Mac drew 4.5 frames a second while its CPUs were 317% idle (they were waiting), and
  the same interval made a dozen surfaces -- 2420x1668, 2272x1664, 2048x1336, 1840x872, plus the 48-pixel strips
  -- which is exactly the pattern of a snapshot per window drawn. Two intervals earlier, at 157 s and 167 s, the same
  session held `597` and `660` swaps in 10 s, so the pipeline is not capped at 30: it does 60 when nothing is making
  surfaces.
- The pages now go through a run-coalescing mapper of the surface path's own (`map_surface_pages`, see above: the
  first attempt reused the task path's helper and used the wrong page unit): one `vm_remap` per run of consecutive
  guest pages, falling back page by page only where a run crosses a RAM region the host cannot map in one piece.
  Same pixels, same holes, fewer syscalls -- and the fallback is the old path.
- The 2000-exec perf line now ends `surface setup N s in M (remaps K)`, so the next log says what surface setup
  actually costs and how much the runs saved. Nothing here can be timed on a Mac from this machine.

### An eviction's freeze is mostly waiting for memory
- `hv_evict_blocks` frees one 64 MiB segment of the code cache with every vCPU stopped. The per-slot tables it
  walks are 20M entries each (`max_slots` is two per block, and the arrays are 80-160 MB), and a slot number
  stops being memory order as soon as one is handed out again, so the walk is nearly all miss: `tseg`, `xpa`, the
  page list's neighbours and the slot itself sit in arrays tens of MB apart. `henge-prev.log` (build `8211fd2`,
  2026-12-03) put 4577 ms of 15 evictions in that phase -- ~300 ms each, for the segment's own ~300K slots and
  ~78K unchained exits, about 0.8 us a slot, which is latency, not work. The frame counters show the same thing:
  at `HV_HZ=120` the only two 10 s intervals under 1100 refreshes (1092 at 97.8 s, 1095 at 107.9 s) are the two
  with the fewest frames (79 and 130), i.e. the refresh misses the vCPUs lost while stopped.
- Both loops now issue the loads for the slots a few iterations ahead (`prefetch_slot_arrays`: 16 slots ahead for
  the arrays, 8 for the incoming bitmap word, which sits behind a load of its own). These are hints on loads the
  loops were about to make, so they cannot change what an eviction does, only how long every CPU waits for it.
  Nothing here can be timed on a Mac, so the next log's `evictions: N ms` per eviction is what will say whether it
  helped (307 ms an eviction now).
- The log after this one (`henge.log`, build `a2d926f`, 2026-12-04) predates the prefetch and says nothing about it;
  its `5 evictions: 2485 ms (blocks 13, exits 2470, icache 2)` is the old code again, at ~500 ms an eviction for
  814K blocks dropped and 473K exits unchained in a session that stayed under 1536 MB from 60 s to 129 s only
  because it was paused in between (`the Mac is paused` at 139 s).

### The display's refreshes are evenly spaced
- `vblank()` timed the next refresh from whenever CPU 0's tick happened to look (`next = now + period`), not
  from the last refresh, so every one was delivered up to a tick late and the lateness accumulated. The page's
  refresh time (+68) was that poll time too, and WindowServer times its frames from it: its own timer and the
  refresh then fall either side of each other from frame to frame, and it skips the refresh whenever its timer
  wins. In `henge.log` (build `d670c4f`, `HV_HZ=60`, 2026-12-03) the screen took 11-27 frames a second while the
  Mac's five CPUs ran 2-3 busy and the GPU worker waited 0.01 s per 10 s -- it was waiting, not short of CPU.
  Each refresh is now due one period after the last, the time written at +68 is when it was due, and a pause of
  a period or more (a stop-the-world, a CPU 0 that did not run) starts again from now instead of sending a
  burst.
- The 10 s perf line now carries `display swaps/10s N refreshes/10s M` next to `GPU frames/10s`: what the Mac
  asked to show and what the mode could take, so a Mac that draws slowly can be told apart from a display that
  drops what it is handed.

### The CPU threads are not demoted by default any more
- `HV_EFFICIENCY` defaulted to `background` on iOS: 3 s after the last input, below 1.5 busy foreground vCPUs
  and with no guest thread filling a CPU, every vCPU dropped to `QOS_CLASS_BACKGROUND`, and 4.0 busy foreground
  vCPUs (a load a five-CPU guest rarely shows) were needed to come back. A Mac launching an app was demoted in
  the middle of the launch and ran the rest of it on the efficiency cores. Turning the policy off, with
  `HV_SYNC_WAIT=0` as well, is what made every app load much faster on the M4 iPad (build `d670c4f`,
  2026-12-02). Off is the default on iOS now, and the marks are 1.0 up and 0.6 down, so the policy, when it is
  asked for, promotes on one vCPU's worth of foreground work; `tests/test_devices.c` pins the pair.
  `HV_EFFICIENCY=background` still exists, and `HV_EFFICIENCY_POINTER` is inert while it is off, because
  `hv_qos_pointer` returns before it reads the knob.

### Native touch stays up across a missed helper heartbeat
- `NativeTouchSession.poll` stopped the session whenever `Sharing.helperRunning` was false — that is only
  "the agent pinged in the last 40 s", while the agent pings at most every 25 s — and stopping is
  `hv_native_touch_enable(0)`: the guest's USB touchscreen was unplugged and the next ask took a new epoch. On
  a loaded guest a lapse is normal, and the churn it caused is in the log: epoch 4's disconnect refused
  (status 6), the three setup retries spent on that, and a new epoch after the next lapse. A lapse before the
  first ask still reports "waiting for the Mac's helper"; after it, the session is left to the touch
  companion's own USB watchdog.

### A serial per machine
- The serial the guest reports comes from the vmapple config region, whose QEMU default is `"1234"`:
  every Henge Mac showed the same one. When nothing sets it (`--serial` still does), `devices/serial.c`
  derives a twelve-character Apple-shaped serial from the machine's ECID, so a Mac keeps its serial
  across boots and no two machines share one. A Mac installed before this build reports a different
  serial on its next boot, once. `tests/test_serial.c` checks the form, stability, spread and the
  absence of collisions.

### Apple's matrix instructions
- `HV_AMX=1` asks the engine to probe the host by running AMX_SET under a `SIGILL` guard, and where that
  works, to copy AMX_SET and AMX_CLR through instead of raising the guest's undefined instruction. The rest
  of Apple's AMX block stays undefined: their GPR holds the address of the guest block they work on, which
  is not a host address, and SPTM's `genter`/`gexit` in the same block have no monitor here. Off by default:
  a data word that looks like AMX would otherwise run on the host. The guest kernel's own AMX enable path is
  still closed, so XNU does not reach AMX yet.

### The iPad fork's work, merged
- Merged `hartlco/Henge` (99 commits up to 2026-12-01) into this fork: Henge Helper, the menu
  bar app inside the Mac (the iPad's battery and temperature, the clipboard, the shared folder,
  Lighter macOS, audio routing, Pause Mac); pause and resume from the session or the Home
  Screen; three CPU classes and the efficiency-core scheduling behind them; the shortcut
  settings in Settings › Keyboard; the absolute pointer; hardware scroll and pointer fixes;
  and the engine's network, disk, JIT, cache and Metal work (per-CPU counters, the eight-segment
  code-cache ring, superblocks, batched virtio-net receive, sparse RAM restore, pipeline
  archives).
- That fork's absolute pointer takes xHCI port 3, where native touch used to be, so native
  touch moved to port 4. Both devices exist; the touch helper itself is unchanged.
- The install script now installs both helpers: Henge Helper in the menu bar, and the sharing
  helper as before, because the sharing helper is what supervises the Mac's touch companion.
  With Henge Helper installed the sharing helper leaves the clipboard and the shared folder to
  it, so the two do not write back each other's changes.
- Reverted that split: Henge Helper is gone again, and the sharing helper
  (`tools/henge-agent.m`) mounts the folder, follows the clipboard and supervises the touch
  companion by itself, as it did before the fork. The set up command also removes Henge Helper
  and its login item from a Mac that had it, so two clipboard pumps cannot survive the update.
  The set up still writes `start-helper.sh`, waits for the desktop, enables the LaunchAgent and
  restarts it, so the helper starts at login rather than by hand.

### Tomba247's translator and disk work, taken
- The translator answers more system registers itself instead of leaving the block for the helper:
  `TTBR0_EL1` reads, `CONTEXTIDR_EL1` reads and writes (each of which used to end its block) and
  `DCZID_EL0`'s constant, through `put_far_field` for the fields past one load's reach. A
  cross-page jump now carries only three instructions in the hot path: its 16 bytes of flags and
  target go in the literal pool beside the cold code, where the thunk already reads them. From
  `Tomba247/Henge`'s `perf-night`, with its tests: `xpage` (direct branches to another 16 KB
  page), `p_farregs` at EL1, and `build/density` for translated-code size on real binaries.
- Export is now Back Up: the disk is packed compressed, each piece checked with a CRC, and the
  whole backup is read back before the one before it is removed. Bring in a Mac reads the new
  backups as well as the old exports.
- Make Disk Bigger, in a Mac's settings: 64, 128, 256 or 512 GB, keeping everything, with the
  space taken only as macOS uses it. The Mac must be shut down, a saved Mac (instant resume) is
  dropped because it belongs to the old disk, and macOS takes the room with
  `diskutil apfs resizeContainer disk0s2 0` in its Terminal. A disk can't be made smaller again.
- A new Mac's disk size is chosen at install instead of always being 64 GiB (64/128/256/512),
  from `hazerbvisor`'s PR #127 through `Tomba247/Henge`; a Mac recovered from a finished install
  now reads its disk size from `disk.img` rather than assuming 64 GB.
- Lighter macOS also turns off the automatic downloads of macOS updates, which is a system-wide
  setting and so needs the Mac's password once; checks and security files stay on and the undo
  puts it back. Updates are then found in System Settings › General › Software Update.
- Only that disk work is taken from the fork's `mac-apps-terminal-upstream` branch: the rest of
  it is the coding terminal for the Mac Apps screen, and this fork builds Mac Apps out of the
  app on purpose (`MacApps.swift` and `MacScreen.swift` are excluded in `ios/project.yml`), so
  the terminal would have no screen to open from.

### A guest JIT's writes keep the rest of the page's code
- **`HV_SMC_FINE`, on by default**: a write to a page with translated code drops its blocks only when it lands on
  the 256-byte part their instructions came from, or while one is being translated from the page; writes elsewhere
  in the page leave them chained and running. From `Tomba247/Henge`'s `claude/blissful-cori-6o3jo3` branch (upstream's
  line), where a Node program on a phone wrote 530 times a second, 1.5 million stale blocks sat in the hash and 40%
  of a CPU waited for the translation lock. A page that takes 2048 such writes is dropped anyway, so it can be
  written inline again; atomics always drop it (`smc_atomic`); `HV_SMC_FINE=0` restores the old behaviour.
- The check before and after the write also closes a wrong-code race that affects every guest: when the first check
  dropped the page's blocks, another CPU could translate the old bytes under the new generation between the drop and
  the write landing, and keep that translation. Upstream measured 88-124 runs of replaced code in 20,000 two-CPU
  rounds. It is one load on a write to a page that has no code.
- The stats line gains `writes to code pages/s: N kept the page's blocks (HV_SMC_FINE), M dropped them (...)`,
  which is the number to read before deciding on `HV_REVIVE`.
- `tests/test_exc.c` gains `smc_far`: data and a new subroutine written elsewhere in the page keep the code's blocks,
  and rewriting the subroutine makes the new code run; with the knob off, all four writes drop the page.

### Reusing code the guest did not rewrite (`HV_REVIVE`, off, branch `hv-revive-ab`)
- **`HV_REVIVE`, off by default, on its own branch on top of the `HV_SMC_FINE` commit**: a write to a code page still
  drops its blocks, and a guest JIT rewriting a page leaves the old blocks in the hash; with the knob, `lookup()` looks
  in the bucket for a stale block of the same VA, PA and flags whose instructions still sum to what it was made from
  and gives it the page's present generation instead of translating the same instructions again. From
  `Tomba247/Henge`'s line, where with Claude Desktop open on the phone there were 215 rewritten pages a second, two
  thirds of the translations were re-translations of blocks made before from the same instructions, and the code cache
  (1.5 GB) turned over every minute or two.
- The sum is taken while the page still counts the translation and under the generation the code was read with, so a
  write that lands meanwhile drops the page and the block is published with no sum; a lookup's sum is read under the
  same count. Upstream takes the sum from the translator's copy of the instructions; this port reads the page again
  under the count, which holds the same invariant without changing the translator.
- Exits chained within a page go on the page's list too now, so dropping a page sends every exit into it back to its
  stub (the conditional branch as well) and a revived block is only entered where `chain()` has checked since;
  unchaining them is one instruction-cache pass per page rather than one per exit. `chain()` lists them too, not only
  the slots chained as a block was placed: a revived body's patched within-page exit led into a body the page's write
  had left stale, with no page check on the way (what the iBoot stage 1 panic with the knob on looked like); with them
  listed the knob boots macOS on the M4, two runs 2026-12-02 (`d670c4f`), `0 published stale/s` throughout. `HvBlock`
  grows by 8 bytes for the sums (this fork's block had no spare padding).
- Off so that one build is both arms of the A/B: `HV_REVIVE=1` against `HV_REVIVE=0` on the same base, from the
  environment, `knob HV_REVIVE 1`, or the Engine settings field on the device. The stats line gains blocks put back/s,
  lookups that found the page written, blocks published stale, and in-page exits unchained/s.
- Not run here: the engine needs the macOS SDK, and upstream's `tests/test_revive.c` (arm64 Linux or qemu) was not
  ported. With the knob at 0 the branch differs from `main` only by the sums' memory and one knob read per miss.

### The screen is a Magic Trackpad 2
- The session's trackpad is no longer a relative mouse: the engine presents it to the Mac as
  a Magic Trackpad 2 (Apple's vendor multitouch format) on the xHCI USB bus, so the guest's
  own multitouch engine does the pointing and gestures: two-finger scroll, three-finger
  swipes for Spaces, Mission Control and App Exposé, two-finger taps for right-click, and so
  on. Settings > Trackpad picks the input mode: the touchscreen itself, or the volume buttons.
- **Touchscreen mode**: a quick tap is a left click, a quick two-finger tap is a right click,
  and touching then holding presses the button down so moving drags.
- **Volume-button mode** (iPhone): up is left click, down is right click (or swap them), and
  the surface only points and gestures. Settings offers three ways to read the buttons:
  *delay hold* (wait to detect a hold, so the click lags), *tap then drag* (click at once,
  then press down if still held), and *camera intercept* (true press/release via the camera;
  it always runs a frame stream, which the capture interaction needs, so the camera stays on).
- The session controls are now shown with a four-finger tap, leaving three fingers free for
  the Mac's own gestures.
- `devices/xhci.c` generalises the xHCI host to two USB devices (the keyboard and the
  trackpad). The report format follows the Linux kernel's `hid-magicmouse` MT2 support and
  VoodooInput's Magic Trackpad II emulation.
- **Native touch (macOS 27.2 or later, experimental)**: Details > Touch input sends up to five
  direct finger contacts to the Mac through a standard USB HID touchscreen on a fourth xHCI
  port, after the keyboard, the trackpad and the absolute pointer (usage page 0x0D, usage 0x04,
  five finger collections, X and Y in 0..32767). macOS only
  routes a digitizer to the desktop when its HID service carries a `displayUUID` matching a
  display, and that property has to exist when the service is created. The guest's touch
  helper takes the main display's UUID with `CGDisplayCreateUUIDFromDisplayID`, watches for
  the USB device's publication and writes the UUID onto it; the controller holds the digitizer
  report-rate query until the helper acknowledges, so the event service is created already
  associated. No virtual-HID entitlement, provisioning profile, SIP change or feature flag is
  involved. The screen stays a trackpad until a helper is ready, falls back to it whenever
  native touch is unavailable, and Details names the reason.

### Native touch starts, and comes back
- The sharing helper launched the Mac's touch companion once and never again. When the companion
  went away (a guest reboot or a controller reset closes its end of the pipe), the helper kept
  forwarding touch requests into a closed pipe: the engine waited out its 5 s, Details said the
  touch helper did not answer, and every later attempt failed the same way until the helper was
  restarted by hand. `tools/henge-agent.m` now supervises it: started again 1 s after it stops,
  doubling to 30 s, and back to 1 s once a run has lasted a minute, so a crash loop settles down
  and a guest reboot recovers at once.
- A Mac whose sharing helper was never started at login had no way to say so. The app could only
  see that the helper never connected, and Details said touch "connects after you close Details".
  The set up script now checks that `com.henge.agent` is loaded after loading it and says so in
  Terminal, and Details > Touch input names the sharing helper as the missing half.
- Details offered three buttons that all typed the same helper command: Touch input had "Type the
  Set Up Command" (while the helper was not running) and "Type the Helper Update Command", and
  Sharing had another "Type the Set Up Command", two of them calling the same
  `Sharing.typeSetUpCommand()`. There is now one, in Sharing: **Set Up the Helper on the Mac**, or
  **Type the Helper Command Again** once the helper is connected. Its script already installs the
  agent, the touch companion and the LaunchAgent and restarts what is loaded.
- **The helper starts by itself at login.** It only ever ran when the command was typed again,
  because the LaunchAgent launchd loaded at login named the helper binary itself (the app bundle's
  copy, or `~/Library/Application Support/Henge/henge-agent`): an agent started that early has no
  usable AppKit, pasteboard or shared-folder mount yet, and the helper that Details ever saw
  connect was always one started by hand after the desktop was up. The job now runs
  `~/Library/Application Support/Henge/start-helper.sh`, which waits for the session's Dock (up to
  five minutes), resolves the helper on every start (the bundle's copy when it verifies, so an
  update cannot leave the login item pointing at a path that is gone), runs it, and starts it
  again two seconds after it exits — launchd's KeepAlive throttles a job that keeps exiting. The
  plist is written once, naming only that script. The set up script also ends a helper and touch
  companion left over from an earlier install before starting the new ones, so two of them cannot
  claim the touchscreen at once.
### Processors
- **3 CPUs by default**, not 4: a Mac started at 5 CPUs on an iPad Pro M4 had every CPU thread
  running only 33% of the interval (henge.log: `cpu thread ran 33%`, `kick all 795/s`, 1.5K TLBI
  posts/s), and the same Mac is markedly quicker at 3, which leaves the host a core for
  translating and drawing. The Processors stepper in a Mac's settings says so.

### Engine settings
- **Engine settings on the device** (Settings > Performance): KEY=VALUE lines in the same format as
  `Documents/henge-env.txt`, typed on the iPad and kept with Henge's settings, so trying an engine
  variable no longer needs a Mac and the Files app. A Mac reads them when it starts; the file, when
  it exists, still wins.

### Screen
- **16:9 Retina**: a Mac's Screen setting offers 16:9 at Retina density on any device: 3840×2160,
  exactly twice 16:9's 1920×1080 in each direction, so it is the same 1920×1080 desktop at 2x
  (four times the pixels, and four times the GPU work). Before, 16:9 was always 1920×1080 at 1x,
  and 2x only came with an iPad's screen ratio.

### A Mac's memory
- **A Mac now gets its RAM on every device.** The sizes were measured against the address space while 60 of the 64 GB
  iOS gives the app were still held for a Mac app's large reservations, so the free space was left in pieces smaller
  than any Mac's RAM and `GuestMemory.prepare()` cut every Mac down to nothing: "There is not room for this Mac's
  memory", or the engine's "not enough memory for the guest's RAM" (upstream issue 221). Those blocks are given back
  just before the measurement now (`henge_ios_release_high_room()`), as they already were at QEMU's start.

### Graphics
- **Icons and pictures near the end of a buffer** are drawn again: a linear texture needs only its
  last row to hold its width, not its whole stride, and asking for whole rows refused textures
  that fit (a 72×72 BGRA8 icon on 1440-byte rows, 114480 of 114688 bytes, came out empty).
  Metal's own rule, measured with `MTL_DEBUG_LAYER=1`, is what the check now follows
  (upstream issue 137).
- A draw or compute dispatch that the replay drops because no pipeline is set now says so in the
  log, per tag, instead of leaving the target's previous contents (often the guest's magenta
  clear, which is what a purple region on screen turns out to be) with no explanation.
- **Textures whose rows sit on the guest's 16-byte alignment** are no longer left empty. This host's Metal wants
  rows on its own, coarser alignment (256 bytes for R8Unorm, 64 for most), and the guest lays them out on 16 — so a
  36x32 BGRA8 app icon on 160-byte rows and a 210x210 surface on 848-byte rows were refused outright, taking every
  render pass that used one as an attachment with them (missing icons; a pass skipped is a region that never draws,
  which shows as purple). Those textures now get host memory of their own and the guest's rows are copied in and out
  around the GPU's work, the way a heap's bytes already travel, so their bytes stay the guest's.
- **A private copy is only called valid once its bytes arrived**: `page:toGuest:` now returns whether it moved
  anything, and the upload path no longer marks a copy valid on the strength of a copy that never happened -- when
  an object's buffer has no guest pages yet it has nothing to read, and the unfilled private texture holds whatever
  private Metal memory had: noise of uninitialised memory, which a pass that draws into it then hands to the guest.
  Such an object is left invalid, asked again on the next exec, and named once: "private copy of format ... row ...
  waits: no guest bytes to read yet".
- **A private copy is no longer called valid without its bytes**, in the two places that still could. An
  `invalidate` that says the guest's memory is the current side now makes a private copy read that memory again,
  instead of holding the texture valid: a copy is of memory and never the GPU's own newest bytes, and one made that
  way (a symbol just created, an icon's plate) was left bound as an empty private texture, which draws whatever
  private Metal memory it was given — uninitialised memory, the rainbow. And `page:toGuest:` reports that it moved
  nothing when no image of a texture's layout lies inside its buffer, so a caller cannot take an empty texture for a
  filled one. A pass that loads an attachment whose copy was never filled now names it in the log ("its private copy
  was never filled"), so a rainbow region can be traced to what reads it.
- **A copy marked stale is the newer side only if the GPU ever wrote it**, and a blit through a private copy is now
  watched as well. The guest marks a texture "this exec writes it", and the copy was then called valid with nothing
  uploaded: true when a pass really stored into it, false when nothing ever did — and a copy that never got a byte
  holds undefined private Metal memory, which is the rainbow; a blit reading one puts that straight into the guest's
  own buffer, where every later view of it (a surface, a composite, the screen) reads it back. A private copy now
  records whether the GPU has ever put bytes into it (a pass that stores, a blit that writes, rows read in from
  memory), and only then can a stale mark make it valid; a `Load` that would read an unwritten copy reads the
  guest's rows first. A blit that reads a copy with nothing in it says so: "blit reads ref ... its private copy was
  never filled".
- **A pass that loads a texture nothing has ever written now says so.** Not every texture has guest memory behind it:
  a heap's, or one the guest asked to be private, is filled by passes and by nothing else. Until a pass stores into
  one, what a load reads there is private Metal memory, which is undefined -- a window's shadow or an icon's plate
  drawn out of one is the rainbow of blocks. Nothing here can supply those bytes, and nothing named them either: the
  check for an unfilled copy climbs to the object that is copied from memory, and these have none. A pass that loads
  one is now named once, and traces stop after 4000 lines, so `Documents/trace-on` left in place cannot fill the log.
- **A private copy of a surface's rows is kept current**: the guest goes on drawing into that surface through its
  own mapping, and nothing tells the texture the copy was made for, so it kept whatever it caught before the
  guest drew — the magenta clear behind a close button, the desktop picture's square: the purple that survived
  the private copies themselves. Guest memory is now compared with the copy's last upload (a sample of it, twenty
  times a second; twice a second above 8 MB, where a change costs the whole picture in a blit) and the rows are
  read again when it differs. The stats line counts both directions (`row uploads`, `row hand-backs`).
- **A private copy of a texture's rows is kept current too**, not only one of a surface's: a texture over a buffer
  (an icon or symbol atlas) is written by one task and read by another through its own texture, and the second
  one's copy was never compared with memory again — the writing task's "I wrote it" bit is on its own object, not
  this one. So a symbol whose rows first read as zero stayed missing and a region whose picture arrived later stayed
  purple, however many fixes the copy paths got. Those copies now read the buffer's own bytes (as a surface copy
  does) and join the set exec keeps current; a copy whose buffer was remapped is passed over until it is made again.
- **A surface's own pixels get a private copy too**, not only a texture over a buffer: the desktop picture is
  a 3842×3842 BGRA surface on 15696-byte rows, which the host's alignment refused as "not possible"
  (`surface 12: format 80 row 15696 not possible`) and bound as an empty private texture — the purple
  wallpaper, and the same undefined private memory is the flickering rainbow in Spotlight. Such a texture now
  copies its rows to and from the surface's own buffer.
- **A private copy's rows go back to the guest's memory as soon as a pass draws them**, not only when the
  guest later asks for them back. Every other view of that buffer (another texture in the same task, or the
  task that composites it, WindowServer) reads memory, not this texture, so until the rows went back the
  buffer still held the guest's magenta clear: that is the purple where a close button or a wallpaper's
  picture had drawn. A copy also reads its rows again once anything else has written memory, and a pass that
  loads what the guest left there reads it before it draws rather than starting from an undefined texture.
- **Large surfaces and GPU write ordering**: above 64 MiB a surface's pages are a two-level
  directory, which was read as a flat list, so a 6016×6016 wallpaper's GPU writes could land
  outside the image and corrupt unrelated guest memory; unmaps were also acknowledged before
  queued GPU writes finished, so the guest could reuse pages too early. Both are fixed, with
  portable page-list and mapper-ordering tests and a Metal lifecycle test.
  — [clyecao](https://github.com/clyecao)

### The first fault in a boot now says why the pointer was NULL
- A guest that dereferences a NULL pointer in firmware with the MMU off loops on the same external
  abort for minutes (2.6 billion stores to `pa 0xffffffffffffffb0` from `pc 0x700fe398` in one log)
  and the capped line only says *what* the access was. The first unmapped access of a boot now also
  prints `SCTLR_EL1`, `VBAR_EL1`, `TTBR0_EL1`, `TTBR1_EL1`, `TCR_EL1`, SP, LR, x0-x7 and the eight guest
  instructions ending at the faulting PC, so the next log names the cause. One report per boot; the
  repeats stay counted.

## 0.2.0 (100)

Based on upstream `main` at b744a78.

### Display colour
- macOS no longer looks pale: the half-float display surface is shown as WindowServer wrote it
  instead of being sRGB-encoded a second time. Colour probe for diagnosis (`HV_COLOR_PROBE`).
  — [hungbenjamin402](https://github.com/hungbenjamin402/Henge)
- Colour matching for the iPad's P3 panel (the Mac's frames are tagged sRGB), with live
  *Color matching*, *Linear color conversion* and *Brightness* controls in the session's Details.
  — [sonnx0868](https://github.com/sonnx0868/Henge)

### iPad, Magic Keyboard and trackpad
- Magic Keyboard scrolling calibrated, smoother input, and the device's thermal state in Details.
- Smaller, sharper pointer on iPad, with a size and a sharp-edges setting.
- Video planes copied through the IOSurface's real layout.
  — all three: [sonnx0868](https://github.com/sonnx0868/Henge)
- iPadOS's own hide-keyboard key ends typing, so the Mac takes the full screen again.
  — [gavinnolan](https://github.com/gavinnolan/Henge)
- Screen modes for a Mac on iPad: *Retina* (every pixel of the panel, at 2x), *Performance*
  (about 30% fewer pixels), *Fit this iPad* and *16:9*. Retina is opt-in: it costs a lot of
  emulated GPU work.
  — Retina from [AdamLovattDevOps](https://github.com/AdamLovattDevOps/Henge), Performance from sonnx0868
- 120 Hz ProMotion support, 4 GB default memory on 8 GB iPads, sampling profiler and GPU
  trace/shader dump tools. — [AdamLovattDevOps](https://github.com/AdamLovattDevOps/Henge)

### External display
- A Mac on an external display before iOS 27 too (iOS 17–26), the picture coming back to the
  device when the monitor is unplugged, and unplugging one display no longer freezes the others.
  — [hungbenjamin402](https://github.com/hungbenjamin402/Henge)

### JIT
- At launch, LocalDevVPN is connected first when it is off.
  — [braedonsaunders](https://github.com/braedonsaunders/Henge) (upstream PR #3)
- JIT on cellular: explains the failure and retries instead of blaming LocalDevVPN.
- Personal (free) teams can sign the app: `HENGE_ENTITLEMENTS`.
  — both: [hungbenjamin402](https://github.com/hungbenjamin402/Henge)

### Additions
- **About This Mac can report the device Henge runs on**: a per-Mac *About This Mac*
  setting makes the Mac say it is this iPhone/iPad, with its chip (the config region's
  SoC name) and its name (a boot-time fixup of the firmware's Apple ADT device tree,
  `host/dt_fixup.c`; nothing on disk is patched). A second toggle also reports a model
  identifier so the guest shows a matching icon: the real one when the guest macOS
  knows it, else the newest equivalent it recognises — an iPhone 18 Pro Max on Sequoia
  reports iPhone17,2 (the 16 Pro Max) while the name stays "iPhone 18 Pro Max"
  (`DeviceIdentity.swift`, `make test-identity`).
  CLI: `--soc-name`, `--product-name`, `--model-id`, `--serial`, `--model`.
- **Performance settings** (Settings → Performance), applied each time a Mac starts:
  - *Mac refresh rate*: 60 Hz by default. Every frame is emulated and replayed, so 120 Hz
    halves the CPU left to apps; 120 Hz stays available.
  - *Faster disk writes* (on): `F_BARRIERFSYNC` instead of a full `fsync`.
  - *Quicker wake from idle* (off): an idle CPU watches for work for 50 µs before sleeping.
  - *Superblocks (experimental)* (off): translated code runs on past conditional branches.
  - `Documents/henge-env.txt` still overrides everything.
- **Hide the session controls**: a button left of Keyboard hides the bar over the Mac; a
  four-finger tap brings it back (a hint says so the first three times). iPadOS's own
  three-finger undo/copy/paste bar is turned off inside the session so it doesn't interfere.
- Merges kept the Xcode 27 build: the built-in StikJIT helper and the Liquid Glass icon stay
  (the m4 fork's Xcode 16 changes, which remove them, are left out).
- Display name back to *Henge*; version 0.2.0 (100) so sideloading stores treat it as an update.

### Not included
- `HV_GROUPS` (grouped memory accesses): upstream measured it no faster and it fills the JIT
  region sooner.

## Building

As upstream (see README): Xcode 27, `xcodegen`, `meson`, `rustup` with `aarch64-apple-ios`,
and a built [Husk](https://github.com/Leviidev/Husk) at `~/Documents/Coding/Husk`. Only Husk's
`build_ios.sh libffi glib libslirp` and `build_rppairing_ios.sh` are needed for Henge.

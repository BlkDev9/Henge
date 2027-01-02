# How Henge works

A virtual Mac without a hypervisor: arm64 guest code runs through an arm64-to-arm64
JIT instead of hardware virtualization, so the same engine can run on iOS, where
apps have no hypervisor access. The engine is built and tested on the Mac
(`build/hengevm`) and linked into the iPhone app (`make ios-lib`).

The guest's terminal power requests and iOS session cleanup are described in
[Guest shutdown](guest-shutdown.md).

## Layout

- `core/`: guest CPU state, the block translator, the software MMU, and exceptions.
- `devices/`: the virtual Mac's devices (interrupt controller, timers, UART, RTC,
  config region, AES, PCIe with virtio block, network, input, sound and USB, and
  the virtual GPU).
- `host/`: what runs around the engine (memory, JIT region, disk files, the
  install and USB shims, and the Mac's command-line tool).
- `ios/`: the iPhone app. See [ios/README.md](../ios/README.md).
- `tests/`: instruction-level and block-level tests that run on the Mac.
- `third_party/`: the restore stack, from upstream sources. See
  [licensing.md](licensing.md).

## How the translator works

The guest and host are both arm64, so most guest instructions are copied into a
translated block unchanged. Only these are rewritten:

- loads and stores, which go through the guest MMU (an inline TLB, with a slow
  path for misses and device accesses);
- PC-relative instructions and branches, which get the guest PC filled in;
  same-page branches chain directly to the target block, including conditional
  ones, and cross-page branches check that the page still maps the same code.
  Indirect branches go through a per-CPU cache of 16 flags tables, each 32768 sets of
  eight ways (256K entries, 4 MB): translated code checks way 0 inline, the shared thunk
  scans the other seven, and a fill puts the newest target at way 0 and shifts the rest
  down (the old two-way layout threw a live target out on every third collision -- the
  boot27 benchmark's 8 targets hashing to one set missed every branch), and fall back to
  the dispatcher;
  and returns go through a per-CPU return table (32768 entries for each flags
  value -- 15-bit index, 8 MB at the front of the HvCpu, with the TLB after it
  at 0x801000; 4x the old table, which collided call sites 32 KB apart). Its user
  salt is the current address space's id plus that process's generation
  (`ret_gen[cid]`) and a global generation (`ret_gen_all`), so a process switch keeps
  each process's returns and switching back finds them, while a user page or range
  flush bumps only the named address space's generation, once per TLBI instruction
  (not page by page), so other processes' returns stay valid, and a flush of every
  address space bumps the one global counter instead of walking the process ids (on
  the CPU itself or from another CPU's thread); the kernel salt is bumped on kernel
  mapping changes, once per range and only for a range holding EL1 code;
- system register access, exceptions, and barriers that touch guest state, which
  call helpers; a DSB runs inline unless a broadcast TLBI this CPU posted has an
  acknowledgement still owed (`HvCpu.tlbi_pend`), in which case `HV_OP_BARRIER`
  waits for it and then issues the barrier;
- pointer-authentication instructions, which become a strip or a no-op, since the
  host's keys cannot be the guest's;
- any instruction that uses a register the translator reserves for itself; those
  registers are kept in the guest context instead. Guest x6, x7, x15, x18 and
  x28 are kept in the CPU context, so the host's x6, x7 and x15 are free scratch.

Each block has a hot part and a cold part, so the paths rarely taken don't sit
between the ones that are.

The block's plan goes into the persistent translation cache under an anchor:
the kernel image's blocks under its text anchor, a user mapping's blocks under
the base of the contiguous run the page sits in (`core/anchor.c`, found once
per run per boot by walking the guest's page tables down), so a plan replays at
the next boot's -- and the next process's -- addresses. And when a user page is
first translated, the page's other plausible block starts (its own start, every
in-page branch target, the word after every call and indirect branch) are
decoded and recorded as plans without being placed (`HV_PRECACHE`), so a return,
an indirect branch or another process's entry into the same code is answered
from the cache instead of decoded; the recording gate still decides what the
arena keeps. Both are engine settings switches (`HV_ANCHORS`, `HV_PRECACHE`).

### The pinned tier and page units

The JIT region has two parts (`HV_PIN_MB`). Its tail is the pinned tier: code
placed there is never evicted, and the ring's segment turn-over only walks the
front. The kernel's high-address EL1 text (the kernel and its kexts) and the
dyld shared cache's read-only mapping (an anchored run whose first page carries
`dyld_v1`; in the shared region the descent steps over lazily unpresent cache
pages to reach that header) are placed there (`hv_translate_block_pins`), with their own
per-thread chunk and trampoline; a pinned block's exit refuses a direct chain
into a ring block (the ring's turn-over would leave its B over rewritten code),
so it either chains within the pinned tier or keeps its slot and stub. A full
flush clears both tiers (`hv_jit_reset`), and an eviction never touches the pin
tier's block records or slots.

With `HV_UNIT`, a page's first translation runs a page-unit pass
(`hv_translate_unit_try`): the page's other plausible starts are translated in
one pass, placed, and published, and every same-page exit whose target is one of
the unit's starts is emitted as a direct B (`put_branch_exit`'s unit link: the
`site` record's slot is the `HV_TC_SITE_UNIT` marker, with a cold fallback
exit in the emitted words so the block is correct even before the link is made
or when a plan is replayed outside a unit). Once all blocks are placed, the unit
linker patches each link to the target block only when that block is in the
link's own JIT segment (the pinned tier included, which is never evicted), with
one instruction-cache pass covering them all: a unit link has no slot to
unchain it, so a link across segments would keep branching into freed code
after the ring took the target's segment back. The unit's blocks carry
`HV_MAKER_UNIT` and the pass runs once per page generation and flags
(`HvRam.unit`); links that fall outside B's reach, cross into another segment,
or go to a block the unit did not place keep the fallback.

Where the unit pass does not run, `HV_AOT` gives the same pre-placement to the
translation cache's plans (`hv_translate_precache_page`): a page whose first
block was just placed has its other plausible starts placed from the cache at
once — replayed where a plan answers, emitted and placed where it does not —
and published as plain blocks, instead of only being recorded as plans for a
later boot (`HV_PRECACHE`'s behaviour, which stays what runs without the knob).
The pass arrives once per page generation and flags, exactly where the unit
pass would, so it costs what placing those starts later would, paid earlier;
it covers an unanchored mapping, a trace or a verbose run, and a region without
a unit array. It needs a recording translation cache (the app always sets one),
and it is runtime policy: the emitted words are the same, so it neither changes
the emitter fingerprint nor refuses a saved cache. The stages it sits between
are measured by `build/test_aot`, which runs one block of code through the whole
pipeline and prints what each stage costs: the cold decode+emit+place, the plan
replay+place in this boot and from the file a previous boot wrote, the hot
pre-placed run, and the AOT pass. On the build Mac it answers (macOS 15.6.1
build of 2026-12-29, dyld's 36,065 `__text` blocks): the cold block costs about
586 ns, the replayed one about 420 ns, and the pre-placed one nothing at all —
so placement and its exits are most of what remains of a warm block's first
touch, which is what a plan replay already removed the decoding from.

### The placed-code image

`HV_JIT_IMAGE` (`core/jit_image.c`) goes one step further than the plans: what
the code cache *placed* is kept across boots, at the offsets it was written
to. At a save (the timer, the app going away, the machine ending — every caller
of the translation cache's dump), the live blocks are walked out of the hash in
batches under the translation lock, each block's plan is read under the cache's
lock for what the restore cannot see in the placed words (the pool's kinds, the
sites, the branch records), and the block's words go into `<cache path>.jit`
beside the ring's own state — the writer's position, the oldest code kept, the
segments' map, epochs and stamps. The file is refused whole when the emitter's
fingerprint differs or the region's geometry (size, segments, pinned tier,
`HV_JIT_CAP` limit) is not what it was written for; every block is refused
singly when its page no longer holds the bytes it was made from.

The restore rides the stop-the-world flush. The ask is posted the moment this
boot's text anchor is found (`host/legacy_vmm.c`) — the one point where the
slide to the recording boot is known — and at the next flush, with every CPU
parked and the region reset, the blocks go back: each at its recorded JIT word
offset (the chunk trampolines go back where the blocks' own branches to their
chunk's loaders name them), the pool rebuilt for this boot (host pointers from
this boot's mappings, guest addresses moved by the block's VA slide, host
pointers naming the block's page moved by the physical page delta), fresh slot
numbers written into the stubs and the slots' side state filled as placement
fills it, and the exits re-chained exactly as placement chains them — same-page
exits to blocks that are here now, the page units' links within their own
segment, everything else left on its stub. Then one instruction-cache pass over
the extent, and the ring continues after it. What this removes is the ~420-550 ns
a warm block's first touch costs past the lookup (the stage-1' number above): no
per-block placement, no per-block pool move, no per-block cache maintenance —
one copy of the words and one barrier for all of them. A block that cannot be
restored — its page changed, its slots are gone, its mapping has no anchor — is
left out, and its plan replays as before; nothing falls back on luck. A user
record whose app mapping is not up yet stays pending in the retained image
(indexed by its in-page offset, flags and first-words fingerprint, record bytes
84..87, image version 3); the first lookup of a block with those bytes at a new
VA and physical page restores that record's native words at its recorded offset
and chains it, under the translation lock, instead of replaying the plan. A
record whose ring segment was evicted first, or whose build generation was
flushed, is left to its plan.

### Deferred TLB acknowledgement, the async page pass, and fast device reads

`HV_TLBI_DEFER` moves the wait for a broadcast TLBI's remote acknowledgements from
the TLBI instruction to the guest's DSB after it, which is where the Arm
architecture puts that completion (`hv_tlbi_defer_sync`, `hv_tlbi_sync_pending`,
`core/machine.c`). The postings and kicks happen at the TLBI as before; the CPU
records the (target, sequence) pair, bumps its `HvCpu.tlbi_pend` count and goes
on. Translated DSB code tests that count inline (`ldr` + `cbnz`), runs the guest's
own DSB when zero, and otherwise takes the helper op `HV_OP_BARRIER`, which waits
and issues the barrier. A run of TLBIs between two DSBs therefore syncs once, and
the round trip overlaps the instructions before the barrier. The list holds 16
waits (a full list is drained before the next pair is added), WFI drains it before
sleeping, and `HV_TLBI_DEFER=0` waits at the TLBI itself. Separately, an `ASIDE1`
naming an address space other than the running one no longer flushes the live
user TLB: only the running space's entries are ever live (the others are in its
stashes), so such a TLBI drops only the named space's stash, its walks
(`hv_wc_drop_asid`) and its branch-cache targets, leaving the running process's
entries intact (`core/sysreg.c`).

`HV_ASYNC` runs the page pass (the unit pass, or `HV_AOT`'s cached starts) on a
worker thread at utility class instead of on the translating CPU's thread
(`hv_page_async_enqueue`, `page_async_loop` in `core/machine.c`;
`hv_translate_page_async` in `core/translate.c`), so an app launch does not pay
the pass on its own vCPU. The queue is a bounded FIFO (512 pages): with no worker
the pass runs inline, and when the worker is behind the page is dropped (its
blocks still translate on demand). The worker checks the page's generation when
it starts, and the unit pass stamps a page with a compare-exchange so a racing
CPU and worker run it once. Because the worker is not one of the CPUs an
eviction parks, its publishes also check, under the translation lock, that the
full-flush generation and the placed segment's epoch still match (`placed_stale`,
`core/translate.c`): a block or unit link whose segment was taken back (or is
being taken back) is discarded instead of published into code the writer is
refilling, and an exit whose early-chained target's segment epoch moved is put
back on its stub. `evict_begin` holds the translation lock from before phase 0's
hash unlink to the state flip, so the worker's hash insert and incoming-list
append cannot race them. The worker's placement itself also takes the translation
lock (`hv_translate_place` when `hv_self` is NULL, around `chunk_take` and the code
writes), and `evict_drain` holds it across the state flip and `hv_jit_evict_done`:
the worker's reservation and writes cannot straddle an epoch bump or the handover
of the segment to the writer, which would let its code land in a segment already
refilled under a live block. A full flush's ring reset and image restore are under
the same lock. A stale placement whose full-flush generation changed leaves the
slot numbers the flush restarted alone (`discard_placed_slots`) instead of clearing
indices a new block may own.

`HvMmio.fast_read` lets a device answer a simple GPR load without the helper's
save and restore of all 32 Q registers: `hv_mem_fast_device` (`core/mmu.c`,
compiled `-mgeneral-regs-only`) runs in the TLB-miss slow path with the guest's
SIMD live and completes the load when the device has a callback that is itself
general-registers-only and call-free. The AES engine's first page provides one
for its status registers (`devices/aes_fast.c`); FIFO writes and every other
device access still take the helper. The AES DATA command no longer mallocs a
buffer per command (one scratch buffer kept on the device, and a command whose
source and destination do not overlap is encrypted/decrypted straight into the
guest's destination).

The translation-cache format is version 29: the outlined shared thunks (`HV_OUTLINE`) have blocks
branch to new chunk trampoline entries (their rel targets name the longer trampoline), a constant
that fits one MOVZ/MOVN leaves the pool, IC IVAU reads the main RAM's code-page pointer from the
HvCpu instead of a pool value, the group scan runs past in-block conditional branches and to the
block limit, and superblocks go to the block limit, so a version 28 file is refused whole and
made again.


The out-of-line TLB-miss slow paths are shared: each memory access carries a two-word descriptor in the pool
and a two- or three-word stub (a MOV when the address is not already in x6, an ADR to the descriptor and a
branch to the block's 1 MB chunk's shared `hv_memslow_thunk` loader). The chunk's trampoline block at its
start also loads the helper, indirect-branch, xjump, raw-return and exit thunks, so those call sites lose
their `LDR`/`BR` pair for one `B` (or `BL` when x30 must be the return address). The thunk tries
`hv_tlb_refill` first and jumps straight to the access's retry site (a word offset from `m->jit.base`,
patched at placement into the descriptor's second pool word), else calls `hv_helper` and jumps to the join
site (retry + the distance stored in the descriptor). The older per-site helper tail stays for a live-base
reload, `HV_K_TEST3` and joins more than 63 words away. That removes about 60% of the TLB-miss cold words and
about 6% of all emitted code words (measured with `build/density`); the chunk loaders take another ~5%
(overall 7.27 -> 6.93 words per guest instruction with `HV_SUPERBLOCKS=1 HV_GROUPS=1` on dyld/ls/zsh).

Guest and host both use 16 KB pages, so guest RAM maps onto host pages directly.

### Walking the page tables once per page

The TLB holds what a page maps to, and a miss walks four levels of descriptor to fill it. A
slot is one 16 KB page, so a working set larger than 1 GB of pages (65536 slots per table) keeps
taking entries back, and each one taken back was a walk thrown away. Each entry keeps its read
and write tags next to the addend so translated memory accesses fetch a tag and addend with one
`LDP`; the table-major layout's base is 4 KB-aligned, folding the table offset and `HV_CPU_TLB`
into one rotated `ADD` for the pointer. A writable page that carries
translated code keeps a code-page write sentinel (`HV_TLB_WRITE_CODE`) in its entry instead of an
invalid write tag: the inline check still sends every write to the slow path, while C paths read
the mapping from the entry's read tag, so a write to a code page needs no walk while its code is
still there. A plain store into such a page whose write the SMC check keeps is answered in the
block by the code-page store island (`HV_SMC_ISLAND`, `emit_smc_island`): the sentinel's slot
names the page's word pair (`HvRam.smc`: the noted-part mask and the translations under way) in
`pc_state->tlb_smc`, and the island runs hv_code_written's before/after check with two `LDAR`
loads and the store inline, falling through to the refill stub (the helper path) when the write
lands on noted code, crosses the page, or races a translation; the guest's flags (the host NZCV)
are saved and restored around it.
`core/mmu.c`'s walk cache remembers the *walk* (on by default, and a switch in the app's Engine settings; `HV_WC=0` turns it off; the cache answers only once the guest has drawn its first frame -- every weaker arm rule let iBootStage1's own table-building be served from it, and its memory panicked macOS 27 there): 16384 sets of four ways per CPU (65536 entries, 4 MB), a set 256 bytes (two cache lines, two ways each), holding the physical base, size, MAIR attribute, permission bits and the leaf descriptor it found and where it was read. The 2026-12-26/27 macOS 27 boots (`dc64c73b77bf`, `a314926d0d3c`) showed the 4096- and 8192-set caches at 22-44% hit rate late with 59-181K/s inserts into a full set, so the extra 2 MB and a per-set tree pseudo-LRU (replacing the global clock's arbitrary way choice) target both capacity and thrash. A hit is that entry and one read of the leaf descriptor (looking its address up in `m->ram`) instead of the walk's four dependent descriptor reads, and it answers only if the leaf still says what the walk read: xnu changes descriptors in place without a TLBI the cache saw (clearing access flags, invalidating PTEs), and they would otherwise be answered from the cache. A table above the leaf changed without a TLBI is not seen there; `HV_WC_CHECK` walks every hit for real and logs such an answer. `ram_of` and `ram_of_host` keep the last region on each thread, and a TLB-miss lookup checks the walk cache before the device TLB and computes its effective address, space, tag and set once for the lookup and the fill that follows.

What it holds is keyed on everything a walk reads: the address space (`TTBR0` with the ASID that
names it for a process, the table base alone for the kernel, so two address spaces never see each
other's walks), the page at the granule in force, and `TCR ^ MAIR ^ SCTLR.WXN` -- mixed field by
field, never XORed, since fields of the two registers can cancel. A change to any of those misses
by itself, which is why `xnu` flipping the PAC enables on every process switch does not empty it
-- those are not in the key. Permissions are not cached but worked out again from the cached AP
bits, so PAN and the EL asked about are the caller's, as they are for a walk.

What it cannot be keyed on is the page tables themselves, so it is dropped exactly where their
TLB entries are, and no sooner: a TLBI of a page clears that page's set, a range
clears its pages (or bumps the half's generation when the range is wider than the cache), ASIDE1
drops the space that ASID was last switched in under (`asid_base`, and every stash holding it),
a process switch drops nothing -- the stash keeps the incoming space's TLB entries, and the cache
keeps every space's walks the same way -- a TTBR0 value rewritten with the same one drops that
space (`iBootStage1` building its tables), and a flush of everything bumps the half's generation,
which is one store rather than a memset of the cache's half. A TTBR1 table change with TCR.A1 clear
flushes only the kernel half (the `TTBR1`-to-`hv_tlb_flush_kernel` path in `core/mmu.c`), leaving
every process's TTBR0 entries, walks and branch targets intact. Another CPU's TLBI drops it in the same window
`walk_seq` guards for the TLB, so a fill that raced it is retried or left to that CPU. Each walk
sits in one such window and no more: the TLB-miss paths' (`walk_fill` in `core/mmu.c`) spans the
lookup and the fill it ends in, since the race check is about the fill's install; a caller that
only asks for the answer takes `hv_mmu_walk`'s own. `HV_STATS` prints its hit rate and the inserts
that evicted a walk still in the cache (`wc_replaced`), which is how a run tells capacity from
drops. `HV_WC=0` turns it off, and `HV_WC_CHECK=1` walks every hit again to count the stale
answers the leaf read cannot see.

`HV_STATS` also prints the shared TLB-miss slow path's outcome (`refill_failed`: fills that had to fall
back to the helper), slow-memory causes and TLB miss kinds, the translation lock's hold and wait ticks by
holder (publishing, chaining, eviction unchain, invalidation, flush), the persistent translation cache's
recording gate (file coverage, warm threshold, spill-only plans, drops, turn-overs) and a memory breakdown
by region, live blocks, slot-array prefix, trans-cache arena and entries, spill mapping and guest RAM.
The diagnostics switches (stats, stats hash, scroll trace, walk-cache check, whole-TLB flush, JIT cap,
predictor stats and video-decoder log/trace) share the **Diagnostics** section of the app's Engine settings
(`ios/Henge/EngineTuning.swift`).

### Apple's matrix instructions

`0x00201xxx` is Apple's block, not Arm's: AMX (the matrix coprocessor) is `0x00201000 | op << 5 | gpr`,
and with bit 10 set the same block holds SPTM's `gexit` and `genter`. The classifier leaves the block
undefined, which is what the guest sees unless `HV_AMX=1`; with it on, the engine probes the host by running
AMX_SET and AMX_CLR under a `SIGILL` guard, and where that works, those two words are copied.

Only that pair. Every other AMX word carries the address of the block it loads, stores or takes its offsets
from in its GPR, and a guest address is not a host address (see the SP note in `host/enter.S`), so copying
one would make the host dereference an address it does not have. Those words need the GPR rewritten to the
host address of the guest block, with each op's operand size and fault behaviour checked on a Mac, before
they can be copied too.

The guest kernel's own AMX path is closed either way: `AMXIDR_EL1` and the IMPDEF register whose bit 63
enables AMX read as 0 (`core/translate.c`), so XNU never turns AMX on and never runs the 175 AMX words in
its context-switch path. Opening that needs those two registers identified and modelled on a Mac.

## Device model

The machine follows the memory map and devices of QEMU's open-source `vmapple`
machine (hw/vmapple in QEMU, GPL-2.0-or-later). That code is the reference for
device behaviour, and `devices/aes.c` takes its command and register layout from
it. Nothing here comes from Virtualization.framework.

## Graphics

macOS draws through Apple's paravirtual GPU. iOS has no ParavirtualizedGraphics
framework, so `devices/pvg_lite.c` takes the guest's command streams and
`devices/pvg_metal.m` replays them with Metal.

The display reports itself as the Mac's built-in one when the model identifier
names a machine with its own screen (iMac, MacBook Pro), and as external
otherwise, as a real Mac mini or Studio has none. How the guest decides this was
read out of `AppleParavirtDisplay`'s binary in macOS 27.2.1's kernelcache: the
display's shared state page carries a flag word at +0x60 (bit 0: the machine's
own display, which makes the driver publish "primary" and never the external
property; bit 1: external — left 0, the driver publishes "external" = 1 itself),
and gfx register +0x1234 carries two bits per display port naming the
connection's type, which the driver reads when the negotiated protocol version's
feature list allows it (byte +0x31 of `getAPVFeaturesForVersion`, set from 0xc8
up; Henge answers 0xfc). `HV_DISPLAY_EXTERNAL=1` puts the external answer back.
A model with a screen also carries its own panel (`hv_platform_model_display`): native
pixels, physical millimetres and the centre top cut-out (notch / Dynamic Island) in
native pixels. The physical size replaces the 400 mm assumption on the page, so the
built-in answer arrives with the density the taller menu bar is laid out from; an
external display and the old driver read the old 400 mm there. The cut-out is not a page
field of its own: it comes from the description of the panel whose DisplayID the page's
attribute list names (below); the earlier guess overwrote the page's identity colour
matrix at +0xa10 instead.

Where the cut-out really comes from was decoded from the driver's binary directly
(Actions › Decode the guest display driver, macOS 27.2 kernelcache), and the answer is
that the kernel side never carries it. `createDisplayAttributes` reads the page (through
the pointer at ivar +0x1fe8) at +0x00, +0x14/+0x16 (the physical size), +0x60 (the flags)
and +0x208/+0x210 (the mode list). The gate is page +0x60 masked with ~2 (`ands w19, w8,
#0xfffffffd; b.ne` — bit 0 clear and bit 1 set means "not the machine's own display").
The low block +0x2c…+0x58, +0x7c and +0xe00 is initialised by `setupSharedState` itself
(16-byte constants to +0x2c and +0x3c, 0xffff to +0x4c/+0x4e, zero to +0x7c, -1 to
+0xe00). But +0x7c is the *count* of the page's tagged attribute list, and the driver
zeroes it once at start and then reads it: `ldr x8, [x26, #0x1fe8]` (the page),
`ldr w9, [x8, #0x7c]` (zero: no list; capped at 0x39), `ldr w9, [x8, #0x80]` (the
entries' byte offset), `add x28, x8, x9`. Each entry is `{u16 tag, u16 words, u32
values[words]}` (`ldrh w8, [x28]; ldrh w8, [x28, #2]; ldr w8, [x28, #4]`), tags 1…56
dispatch through a jump table, and tag 55 stores its single word into ivar +0x2f60 — the
published `DisplayID`. So the panel's identity is a page input: `devices/pvg_lite.c` writes two entries
(`hv_pvg_lite_set_display_id`, with the panel ID from
`hv_platform_model_display_id` in `devices/platform.c`) and puts the count back when
the driver's start has cleared it. Tag 16 is `BuiltIn` (one word, 1): the driver
publishes it as the IOMobileFramebuffer property of that name (presence +0xe53, value
+0xecd), the sign that the panel is the machine's own display. Tag 55 is `DisplayID`
(one word): the name userspace matches the built-in panel's description, and the
cut-out inside it, by. The other tags are the driver's own (`MaxNitsPanel`, the `gcp-`
keys, …). There is still no cut-out/safe-area property name in the kernelcache:
userspace finds the cut-out in the panel description that the DisplayID names. The
mode list at +0x208/+0x210 is a separate table, so the resolution and the selected
mode do not change.

A device-shaped Mac screen also follows the host's rotation on this device: the app swaps its
guest display's width and height (`henge_vm_set_display_swap` in `ios/Henge/Native/henge-vm.c`
→ `hv_vm_set_display_swap` in `host/vm.c` → `hv_pvg_lite_apply_swap` in `devices/pvg_lite.c`).
The swap follows the host framework's unplug path (`PGDisplayDescriptor.optIntoUsingUnplugMethod`):
the page's mode count (+0x208) is cleared and the unplug event (+0x100 bit 8) is raised, which
makes the guest's AppleParavirtDisplay call `destroyDisplayAttributes` and tell its clients; about
100 ms later (`swap_advance`, run from the refresh thread and CPU 0's tick) the turned physical
size (+0x14, +0x24, +0x28) and mode ladder are written, the mode-list sequence (+0x200) advances,
the configuration epoch (+0x58, read by `createDisplayAttributes` as `configEpoch`) is bumped,
the ack is marked pending (+0xfa9, +0xfc0) and the mode-change event (+0x100 bit 4) is raised
with the GPU interrupt pended. The refresh event (+0x100 bit 8, which Henge's vblank raises at
the mode rate and whose guest handler also destroys the display attributes) is held off for a
second afterwards (`vblank_hold_until`) so the rebuilt attributes stay up long enough for
WindowServer to read the new mode list and switch the mode. A page first written while the host
is already turned starts in the turned size, and a restored snapshot page takes the current
orientation on resume. A fixed 16:9 screen and a Mac on an external display keep their own shape;
the session's layout, pointer grid, loupe and previews read the live mode size (`displayAspect` /
`displayPixels` in `ios/Henge/SessionView.swift`).

The built-in signals now number three: page flag +0x60, gfx register +0x1234 port
type internal, and the page's `BuiltIn` attribute. The tree also carries the
board/model/`compatible` rewrite and `/product`'s display identity. The panel ID is
the 2026 14-inch panel's own, `0xa06e`: the guest's override folder
(`DisplayVendorID-610`) holds it past `a069`, and the 14-inch panel of a pair takes the
higher ID there (`a04d`/`a04e`, `a051`/`a052`). A real Mac17,13's DisplayID is not
published in its device tree, so the guest's own override list is where it came from.
Every notched model publishes its panel's ID now: `0xa04e`/`0xa04d` for the 14- and
16-inch PROLED XDR panels (`Mac14,5`/`14,9`, `Mac14,6`/`14,10`), `0xa052`/`0xa051`
for the 13.6- and 15-inch Liquid Retina ones (`Mac14,2`/`Mac17,3`, `Mac14,15`/`17,4`).
The panel's cut-out is the measured 59 x 40 pt camera pill (118 x 80 px), not the
185 x 32 pt notch of the 2021 14-inch panel. The boot is still the check: the island
is drawn only if the description `0xa06e` names carries that pill.
`/chosen/display-corner-radius` (a u32, 0 on Apple's own trees: square corners) takes
the host device's own screen corner in points (`hv_dt_fixup_set_display_corner`, set
from `Device.screenCornerRadius`), so the guest's display corners match the device
the Mac is shown in.

That last step is reachable after all, from the product node: a real Mac17,13's tree
(`DeviceTree.k114sap` in macOS 27.2) carries `partially-occluded-display = 1` — the camera
housing the menu bar wraps and the island sits in — with `has-round-cornered-mac-display`,
`oled-display` and `supports-burnin-mitigation` at 1 beside it. Three more keys of the
same `/product` identity are the ones that turned the island on in UniXNU's macOS
profile (Jakjjeong's UniXNU-gts8wifi, which builds its whole tree):
`artwork-device-subtype` — the panel's native height in pixels, 1986 on the 14-inch
trees and 2266 on the 16-inch — `artwork-scale-factor` = 2, and
`front-cam-offset-from-center`, the same 20-byte blob on all four 2026 trees. `/product` is the host's to
write, and `host/dt_fixup.c` sets the model's own keys wherever the tree already carries the
slot, and inserts the missing ones: only the keys that model's real tree carries
(`hv_platform_model_display_keys` in `devices/platform.c`) — every MacBook the two artwork
keys, every notched model `partially-occluded-display = 1` too (the macOS 27.2 trees of
Mac14,2/15/9/5/10/6 and Mac17,3/4 carry it beside the artwork keys and none of the PROLED
flags), and Mac17,13 alone `has-round-cornered-mac-display`, `oled-display`,
`supports-burnin-mitigation` and the front-camera blob. The iPhone keys it used to insert are
not read by macOS for the island. Mac17,13's insert is the full seven keys (about 296 bytes),
and goes in only on the finished tree `boot_args` names: the scan and the string anchors run
while iBootStage1 still builds that tree and its copies, and `30814ab` scoped the insert to
the finished tree for that (the panic
those days' boots died of later turned out to be the walk cache answering before the tables
were built, not the growth — `76ed1f5` had taken the insert out whole while the panic had no
name). A copy may still grow only 64 bytes, for a longer serial alone; the finished tree may
grow into the zero run from its real end (up to 368 bytes: the seven keys and the root's
rom), and `patch_final` republishes its length in `boot_args` after a grow. `boot_args` is
read at every poll tick and the scan pass runs in short slices; the final tree is held and
patched while iBoot is still finalizing it or, at the latest, by the kernel-entry hook before
XNU's first instruction (see below), and frozen there so a later poll cannot move it past
XNU's `DTEnd`. All of it goes in
only with the Mac's
display identity switch on (in the app's machine settings, on by default;
`HvVmConfig.omit_display_identity` / `hv_dt_fixup_set_display_identity()`). Resolution, the
selected mode and the display page are untouched.

## Video

macOS 27 plays its full-screen backgrounds (HEVC) and other video in software in a VM:
VideoToolbox finds no hardware decoder and decodes on the CPU. An arm64 guest has Apple's
paravirtual path for video instead, and Henge's `devices/vtdec.c` is the device it finds.

`VideoToolboxParavirtualizationSupport.framework` (private, in macOS and iOS) is the guest's
side of that path. It looks for the IOKit service `AppleVideoToolboxParavirtualizationDriver`
— the guest kext `/System/Library/Extensions/AppleVideoToolboxParavirtualization.kext`, which
binds only to Apple's PCI device `106b:1a03` — and opens its user client, whose five selectors
are (reversed in reims-vgpu's `reims-vgpu-video` docs): 0 sizes the message buffer (at most
10 MiB) and returns its capacity and the user addresses of the message buffer and of the
host-message queue (an IOSharedDataQueue the kext maps into the process); 1 and 2 register and
deregister a 16-byte session UUID; 3 sends the buffer's first `length` bytes, lending the
host the IOSurfaces of up to five IDs, and returns the host's status; 4 moves host messages
kept while the queue was full into the queue. Where that service opens, the guest's
VideoToolbox counts itself as running in a guest: it asks the host for its decoders and
encoders (`decs`, `dcap`, `encs`), registers each as `paravirtualized:<ID>`, and runs every
H.264, HEVC (or VP9) decode session as `vtpv` messages to the host (`+dec`, `dsta`, `Dbuf`,
`dfrm`, `Demt`, `dfin`, `-dec`, `-uui`, `Bye!`, `rels`), property lists carrying format
descriptions and sample buffers (`reims-vgpu-video`'s `paravirt` module is an open
implementation of the host's side). Apple's VMs carry those messages over a virtio device of
their own: like Apple's virtio-blk (`106b:1a00`) and virtio-USB (`106b:1a01`), it takes
virtio device type 0 and the driver matches its PCI ID alone. The transport is in the probe's
log of the guest's own driver: queue 0 carries the requests, one element per message — the
readable segments are the message's bytes (the `vtpv` protocol's 48-byte header atom, then its
parameter atoms, all big-endian) and one writable segment of 4 bytes takes the synchronous
status the driver's send returns. The replies go back as messages of their own on queue 1,
written into receive buffers the guest offers there (it may post them without kicking, or
kick queue 1 when it adds more), so the host reads that queue whenever it has something to
send and never treats its elements as requests. Nothing of the device config the driver reads
has been seen.

`devices/vtdec_wire.c` reads the guest's messages and builds the replies (`devices/vtdec_plist.c`
writes, and reads back the little of them the device needs, the binary property lists the `=pls`
parameters carry). The shapes are reims-vgpu's `paravirt` module's, measured against Apple's host:
`decs` with the decoder list, `dcap` with a codec's capabilities or NULL, `encs` and `meps` with no
encoders and no processors (`meps` from a guest older than protocol 6: status `-19960`, no reply),
every create with an `,err`, the protocol version and the host's info, `jcap`, `jdec` and `jenc`
with no JPEG hardware, `dsup`/`dcop`/`dset`/`dmul` the properties and their statuses, `dcan` with
`,can` alone, and every close (`-all`, `-dec`, `-enc`, `-mep`, `-uui`) with the status alone; a
message for a session there is none of is answered session-not-found. The status (0 or the
OSStatus) goes in the element's 4-byte slot, big-endian (`HV_VTDEC_LE` writes it little-endian, for
the run that pins the slot's byte order down); a reply a receive buffer does not take yet waits in
the device's outbox (32 messages, oldest first) until the guest offers one, and a buffer too small
for the message is handed back empty. A message split into fragments (`0x10`) has its pieces joined
before it is answered.

Three things matter to a run and are logged for it. Whether an answer was *taken*: the driver
repeating a request with the same reply identifier after a nonzero status did not get its status,
and its closing a session right after one did (`retried`, `closed_after_error`, in the end line).
Where a lent surface is: a send that lends surfaces names them in a 48-byte `subs` atom before
its `vtpv` header — up to five big-endian u64 IOSurface IDs, the first nonzero one the picture's
(the guest's `dtil` tiles name 12, 13, … in the last log) — and that ID is the PVG mapper's
mapping id (`devices/pvg_lite.c`, `devices/pvg_metal.m`): the guest's Metal driver maps its
IOSurfaces under their IOSurface IDs. The host reads the surface's descriptor from the mapper's
table (its page list at +0, its fourcc at +4, its allocation at +0x18, size at +0x20 and +0x28,
rows at +0x30, planes at +0x3e, first byte at +0x60, and each plane at +0x80: offset, size,
width, height, row), resolves its page list to the guest's 16 KB pages (`devices/pvg_surface.c`),
and writes the decoded picture into them before the status goes back (the element's writable
segments past the 4-byte slot are only the fallback where a message lends no surface the mapper
has). The picture is `x420` (10-bit two-plane 4:2:0 video-range, the 10 bits in the high end of
each 16-bit word); an `x420` surface is copied row for row, and any other format is converted —
the wallpaper's tiles are `444f` (8-bit two-plane 4:4:4 full range), their chroma duplicated from
the 4:2:0 picture, and `420v`/`420f`/`422v`/`422f`/`444v`/`x422`/`x444`/`xf20`/`xf22`/`xf44` are
written too. A surface the host keeps a copy of the guest's planes for — the two-plane formats Metal
makes over an IOSurface only, which is every still wallpaper's tile — is told the copy is stale as
soon as the picture is in (`devices/pvg_metal.m`'s `hv_pvg_metal_surface_written`): it is made then,
on the worker, rather than at the next draw, because that check is throttled (`HV_PVG_PAGE_CHECK_MS`)
and a tile decoded into its surface and drawn once inside the interval was sampled while its planes
were still zero, which as YCbCr is green. The trace logs every segment and what the slot held
*before* the status was written, and the reply's message bytes for any parameter whose value is not
a scalar. And what the guest asks, with every parameter's value and payload: `HV_VTDEC_TRACE` opens
it all.

`HV_VTDEC` (Engine settings › Video, on) adds the device (`devices/vtdec.c`): a virtio device at
`106b:1a03` with 256 bytes of device config (zeros unless `HV_VTDEC_CONFIG="offset=value,..."`), 2
queues (`HV_VTDEC_QUEUES`, 1-4), no feature bits (`HV_VTDEC_FEATURES`) and the video class
(`0x040000`). While it is on, the guest's VideoToolbox decodes through it; only with it off does the
guest keep its software path. `HV_VTDEC_LOG` (or the machine's log level 2) logs the first 1000 lines
of it: every device config read and write, every queue notification, each message with its
parameters, the status it was answered, and each reply's delivery. `HV_VTDEC_TRACE` logs the same
uncapped, with payload bytes and each queue's state at every kick. Those switches (and
`HV_VTDEC_PROBE`, `HV_VTDEC_LE`) are on when set and not `0`: the engine settings write every
switch to the environment, the off ones too, as `0`. `HV_VTDEC_LIST` makes `decs` and `dcap` name the
decoders the host decodes (H.264's and HEVC's profiles and levels).

A create of a codec the host's hardware decoder takes opens the session (refused in its `,err`,
`-12906`, where it has none or the codec is not one it knows, so the guest keeps its software path
for that codec). The session's format description is taken (refused, `-12910`, where the host has no
hardware decoder for its codec; the device reads its codec and size out of the ImageDescription and
stores it), sends `Dpba` with the attributes the guest's output buffers are to have, and on a `dfrm`
asks the guest for one buffer (`Dbuf`), waiting `HV_VTDEC_DBUF_WAIT_MS` (1100, the reference host's
`BUFFER_REPLY_WAIT`) for the answer: a frame whose buffer never comes fails (`Demt` with
`kVTParameterErr`, no buffer), and an answer that arrives then is a buffer no frame takes, named
unused (`Dfub`) with its surface let go of (`rels`). A synchronous frame (no
`kVTDecodeFrame_EnableAsynchronousDecompression` in its `,dfl`) is answered only once it is emitted,
as the reference host orders it, so the guest's VideoToolbox sees the decoded frame before its
decode call returns; an asynchronous one is answered at once, its callback coming with the emit. A
frame the guest sends while the one before still waits for its buffer is kept behind it on the
session (the guest's VideoToolbox keeps several decodes in flight), up to 32 MB of sample buffers;
the next buffer is asked for when the frame before it is answered, and a frame past them fails at
once (`Demt` with `kVTVideoDecoderBadDataErr`, no buffer). The queue grows with the frames that come
because one dropped here is a frame the hardware decoder never saw: the frames after it that
reference it fail (`kVTVideoDecoderMalfunctionErr`, -12909), and until a keyframe comes the
stream cannot go on from the decoder it left. The 0.3.5 (101) log of 2026-12-22 is that, measured:
a queue of 8 dropped 775 of the guest's 856 frames and the 67 that followed all failed. The frame's
sample buffer is kept on the session whole (the message joined from its fragments), and the guest's
answer (`Dbuf`) decodes it: the device builds the frame's Annex B access unit from the sample
buffer's `sdat` atom and the format description's record (`hvcC` or `avcC`), decodes it with the
host's hardware decoder and emits the frame (`Demt` with no error and the buffer's UUID; no `Dfub`).
The surface the frame lent is let go of with `rels` once the emit is out, as the reference host
releases every surface it borrowed after emitting the frame: the guest's kext holds each surface it
lends until the host lets go of it, so one never released is one the guest's buffer pool never sees
again. The guest's buffer is the surface the `Dbuf` answer lent: its `subs` atom names the IOSurface ID
(which is the PVG mapper's mapping id), the device reads the mapper's descriptor for it, and the
picture is written into its guest pages and converted into the surface's own format before the
status comes back (a per-session word is not it: the last log's surface IDs were 12, 13, …). A
frame the decoder fails fails (`Demt` with `kVTVideoDecoderBadDataErr`, no buffer) and its buffer
is named unused (`Dfub`), so the guest shows nothing rather than a stale frame. The frame is tried
once more on a decoder made fresh from the stream's own parameter sets, as a tile is; a decoder that
fails the picture twice goes, and the stream then waits for a keyframe, which makes the decoder
anew. Without that, one frame failing left the guest's frames failing for the rest of the session.
The log says
whether the picture was written into the guest's surface or stays on the host (no surface named, no
mapper descriptor, a format this host does not write, or one too small), why a decode did not come
back, and counts the luma samples of one that did (every 101st, the 10-bit value in the high end,
lit and their sum), so a blank picture reads 0 lit; the end line counts the frames decoded and
failed.

Tile sessions (`HV_VTDEC_TILES`, on) are the still wallpaper's path: the guest's CMPhoto decodes a
HEIC grid through them, and a refused `dsts` (the old behaviour, `kVTUnimplementedErr`) is what made
macOS 27 fall back to the golden-gate default while the selected wallpaper decoded in software. The
host now answers Apple's hardware decoder's measured tile requirements (`TDrs`: `,cba` the output
buffer attributes — the format, 512-byte rows, 4 KB planes, IOSurface backing — and `,trd` the tile
limits — 8-pixel and 64-byte alignment, pictures 16x16 to 16384x16384), decodes each `dtil`'s sample
with the host's hardware decoder and emits the tile (`TDem`, with the tile's UUID where its picture
landed), and lets the tile's surface go with `rels` once the emit is out, as a frame's is. Each tile's picture is written into the guest's surface the `dtil` lent — its `subs`
atom names the IOSurface ID, which is the PVG mapper's mapping id, and the mapper's descriptor
lays the tile surface out (`devices/pvg_lite.c`, `devices/pvg_metal.m`; the wallpaper's tiles are
`444f` and `420f`) — its region (`,tco`, `,tcd` and `,opb`) at its place in the surface. The
device asks the mapper for the surface's format (`hv_vtdec_lent_format`) before decoding and has
the hardware decoder return the picture in that format first, so a tile of the same format is
copied row for row; only a host that gives another format converts, as a frame's is (below). Only
a tile session that decoded one tile is kept in a pool (`HV_VTDEC_DECODE_POOL`, 4) when the guest
closes it and taken again by the next single-tile session with the same parameter sets, so a
desktop wallpaper's one session per tile does not make a `VTDecompressionSession` each; a session
that decoded a sequence of tiles (a wallpaper HEIC's grid, whose tiles share one session) is
dropped with its references, and a tile a pooled decoder fails is decoded once more on a fresh
decoder of the stream's own (the failure and the fresh decoder are logged, up to 8 times, past the
log's cap). The log says the same of a tile (its picture's format, luma samples
counted, failures named, and whether it was written), and `dtfi` answers noErr.
`HV_VTDEC_TILES=0` refuses `dsts` again, for the run that says whether the fallback is gone.

`devices/vtdec_decode.c` is the host's decoder engine the message layer calls: it takes a
stream's H.264 or HEVC parameter sets (SPS/PPS, or VPS/SPS/PPS) and each Annex B access unit (start
codes 00 00 01, parameter sets ahead of the picture) for the guest session's own slot (one decoder
session per guest session, `HV_VTDEC_DECODE_SLOTS` of them), makes one `VTDecompressionSession` per
slot with `kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder` so a host without the
hardware decoder fails instead of decoding in software, decodes synchronously and copies the picture
into its planes in the format the hardware returned: `420f`/`420v` (8-bit 4:2:0), `444f`/`444v`
(8-bit 4:4:4) or `x420`/`xf20` (10-bit 4:2:0). The engine's caller passes the guest surface's
format (`surface_fourcc`, 0 when unknown) and the decoder asks the hardware for it first, then the
other planar formats, and only a host whose hardware decoder gives none of them falls back to 8-bit
BGRA, which it converts on the CPU into `x420` (BT.709, video range, 10-bit in the high end of
each 16-bit word). A slot's session is
made again where its parameter sets (or codec) changed, and dropped when the guest closes its
session, a new format description replaces its stream, or the
device goes (`hv_vtdec_decode_forget`); a tile session's decoder that decoded one tile goes into
the pool (`HV_VTDEC_DECODE_POOL`) instead. Two guest sessions of one codec never share a decoder: when
one decoder for each codec was shared, the second stream's parameter sets rebuilt the session under
the first, and every frame after that failed with `kVTVideoDecoderReferenceMissingErr` (-17694) —
the run that said so: 319 frames decoded, 507 failed, every failing one `decoder returned -17694`.
The `HV_VTDEC_LOG=1` run after the surface's format was asked for decoded the tiles it showed
directly (`decoded a 512x512 tile ('444f')` and `('420f')`, written into the guest's surface), but
its end line reads 166 frames decoded, 208 failed to decode: the failures came after the log's
1000-line cap, the desktop wallpaper's first 48 tiles having used it up. The guest then decoded
those tiles in software (blocks/s 80-90 k with `GPU frames/10s 0` for minutes), which is what made
the Settings Wallpapers pane take forever. The wallpaper HEICs decode many tiles in one guest
session; the pool had kept the first one's decoder and reused it for the next stream whose
parameter sets matched, and a tile the reused decoder failed was not retried. A decode the decoder
refuses now carries the sample's NAL count, its first NAL's type (19/20/21
an IDR frame, 1 a P frame) and that NAL's first bytes (8 of them, hex), which say whether a frame
failed for its reference or was never a keyframe at all, and what the slice names; for HEVC also
the NAL header's TemporalId and the number of temporal sub-layers the stream's SPS names. The
re-pasted log's HEVC wallpaper stream names 5 temporal sub-layers (`sps_max_sub_layers_minus1`
4, `temporal_id_nesting_flag` 0) but its TSA pictures carry TemporalId 5 (`06 06`,
`nuh_temporal_id_plus1` 6) — a sub-layer the SPS does not name — while its other TSA pictures
carry TemporalId 3 (`06 04`); every frame the log shows failing after the IDR is a TSA picture
(1 NAL unit, the first type 3, -12909). The device now puts a HEVC NAL unit whose TemporalId is
past the record SPS's sub-layers at the highest it names (TID 4); this is not yet confirmed on
the iPad — the next log says whether the clamp is what the hardware decoder refused.
`tests/test_vtdec.c` encodes a frame with VideoToolbox's encoder on the host,
builds its Annex B access unit, and decodes it back through the engine in both codecs, checking the
picture's two halves; a host with no hardware H.264 decoder, or whose VideoToolbox services cannot
start (as on the build Mac used here, where both the encoder's and the decoder's sessions fail to
open), skips it. `tests/test_vtdec.c` checks the access unit built from a synthetic record and
sample buffer (including a TSA NAL unit put from TemporalId 5 to 4, one left at 4, and one left as
it is where the record has no SPS), the frame's way to the decoder, where no decoder runs, the
slot's bounds, and the surface layout the guest lays a buffer out by; it reads a synthetic 1 KB
PVG mapper descriptor (the 512x512 `444f` tile surface: 768 KB, 48 pages, its planes) and the
leading `subs` atom, and checks a picture converted into a synthetic `444f` surface, copied into
an `x420` one and copied row for row into a `420f` one, whole and for a tile's region;
`tests/test_devices.c` writes a picture into a
synthetic lent surface's runs, a tile's region into another, and an `444f` surface's page from
the mapper's descriptor and page list, checking the bytes and that a surface too small is left
alone.

## The trackpad

The device's screen is the Mac's trackpad. It is presented to the guest as a
Magic Trackpad 2 on the xHCI USB bus (`devices/xhci.c`): Apple's vendor-defined
multitouch format, report ID 2 with a 12-byte prefix and nine bytes a finger,
in the pad's 8134 x 5206 sensor units. Because the guest's own multitouch
engine sees a real Apple pad, it does the pointing, the scrolling and the
gestures itself — the app sends only finger positions. Clicking is the volume
buttons' job on iPhone (`VolumeClicks.swift`): up left, down right, hold to drag.
The format follows the Linux kernel's
`hid-magicmouse` MT2 support and VoodooInput's Magic Trackpad II emulation.

Port 3 is an absolute pointer (QEMU's usb-tablet report, three buttons and X, Y in
0..32767): "Pointer" in Settings hands the Mac's pointer a place on the screen
when the app cannot lock the device's own pointer.

Port 4 is an optional native touch screen (Details › Touch input, macOS 27.2 or
later): a standard precision-touch digitizer (usage page 0x0D, usage 0x04, five
finger collections, X and Y in 0..32767), which macOS reads as a digitizer. macOS
only routes a digitizer to the desktop when its HID service carries a `displayUUID`
matching a display, and the property has to be there when the service is created.
The guest's touch helper (`tools/henge-touch-agent.swift`) takes the main display's
UUID with `CGDisplayCreateUUIDFromDisplayID`, watches the USB device's publication
and writes the UUID onto it; the controller holds the Digitizer Report Rate feature
reply until the helper acknowledges the mapping, so the event service is created
already associated. The pad on port 2 stays the fallback, and a guest older than
27.2 or without the helper never notices port 4.

Port 2 offers two faces in one HID interface when The Mac's Pointer is **Touch
screen**: a ten-contact digitizer, which needs the same display UUID as port 4 and
therefore only reaches the desktop once the guest's helper has written it, and an
absolute pointer (report 0x08, X and Y in 0..32767) that every macOS follows with no
association at all. Henge sends the absolute pointer until the helper's USB
touchscreen reports ready and the digitizer's contacts after that, so touch screen
mode works with no helper installed: the Mac's pointer goes where the finger is, and
the app's click lands there. A lift repeats the last place rather than the screen's
corner, because an absolute report carries a place and not a move.

## The boot ROM

The first code a virtual Mac runs is Apple's AVPBooter, which starts macOS or, for an
install, waits in DFU mode. It lives in macOS's system image, and since macOS 15 those are
encrypted, but the one in Apple's macOS 14.6.1 restore image is not, and its ROM runs later
versions. `ios/Henge/BootROM.swift` fetches it from Apple: the file is part of one
compressed block of that image, so one request of under a megabyte gets all of it. It then
checks the result against a SHA-256 hash. Nothing is decrypted.

## The guest's identity

`devices/cfg.c` holds the strings the boot ROM passes to the guest: the serial, a
model number and the SoC name — "About This Mac" reads the SoC name as its chip,
through `/product/product-soc-name` in the device tree (XNU's brand string).
There is no SMBIOS on an arm64 Mac, so the serial is the firmware's: when nothing
names one (`--serial` still does), `devices/serial.c` derives it from the ECID,
which the machine already has and keeps, so a Mac keeps one serial across boots
and no two share one — QEMU's default of "1234" gave every machine the same
identity. Two more strings are hardcoded in the firmware's device tree: `/product/product-name`
("Apple Virtual Machine 1", the About title and System Information's Model Name)
and the root `model` (`VirtualMac2,1`, `hw.model`). When a Mac reports its host
(the app's *About This Mac* setting, or `--soc-name`/`--product-name`/`--model-id`),
`host/dt_fixup.c` rewrites those two in guest RAM while iBoot runs: iBoot verifies
the tree once at load and then fixes it up in place itself (serial, MACs, memory —
the firmware's placeholders are sized for that), so the kernel takes the edited
tree as it takes iBoot's own fixups. Nothing on disk changes. The tree is found by
the address `boot_args` names (`DeviceTreeP`, a virtual address: physical is
vaddr − virtBase + physBase) and by the product-name string itself, re-patched every
tick until the guest's GPU has drawn — by then the kernel has the tree in its registry.
The firmware's product-name slot is twenty-three characters, and Apple's own names are
longer ("MacBook Pro (13-inch, M2, 2022)" is thirty-one, and macOS shows it whole), so a
name that does not fit grows the slot in the ADT: the rest of the tree moves along behind
it, the property's size field follows, and where `boot_args` published the tree's length
that length is republished. The room it may grow into is the same 64 bytes the short serial
grows by. A tree that cannot grow — an FDT blob, whose properties have no size field to move
a tail with, or a bare product-name string with no tree found — keeps the firmware's name,
said once in the log; the ADT the kernel reads carries the whole name either way.
The tree is Apple's ADT — no FDT magic: nodes of property and child counts, properties
of a 32-byte name, a size and a value (m1n1's adt.py documents it). The fixup rewrites
`product-name` and `model` by property name, leaving `compatible` (driver matching)
alone. The model identifier is reported with the device identity: the app snaps it to the
newest iPhone the guest macOS recognises, same variant, so the About artwork follows
(`DeviceIdentity.swift`); macOS keys some hardware decisions off `hw.model`.
The tree is only moved once iBoot has finalized it: `boot_args` can name the tree
while its template still carries iBoot's own references into its configuration
(`syscfg/...`, e.g. `/chosen`'s `mac-address-ethernet0`, the root's `config-number`
and `region-info`), and iBoot then writes the resolved values into the tree.
A grown slot or the root's `rom` insert (44 bytes) moves every byte after the
root's properties, `/chosen` included, so it runs only once iBoot has resolved
its references and the tree has stood settled for 20 ms (an early one wrote the
resolved values over the shifted bytes: the AppleImage4 "non-sensical crypto
hash method" panic, 2026-12-15). That wait came from 41c18ae (12-16, the
rounded-corners commit), and it also caught the `/product` display identity
insert, which had run at the first poll after `boot_args` named the tree,
while iBoot still ran. The display identity insert runs at the first poll after `boot_args` names the
tree (the tall menu bar and Dynamic Island worked there, and need no knob), or in
the kernel-entry hook below if no poll gets there first; the root's
rom insert is off unless `HV_DT_INSERTS=1` (or `on`): it waits for iBoot's
finalize, and before the hook the log of
22:01 shows it landing after the guest's kernel had the tree: the kernel's own
vmm-present answer was 1 for apsd and
WindowServer until `root gains rom` (the root's rom moved every child node by
44 bytes, `/chosen` among them), then 0 at the hook's block, the hook took 0
for not being the handler and stood down, and the guest -- answering bare
metal -- died in Image4's manifest check with "non-sensical crypto hash
method". Nothing needs it: the guest's ROM already comes from `/chosen`'s
`mac-address-ethernet0`, which iBoot resolves from the config region `vm.c`
fills with the same NIC address. In-place writes (the identity strings, and
display keys the tree already carries, `display-corner-radius` among them)
are made either way; a short slot still grows where the slack is all zero.
The tree's length is
`boot_args`' `deviceTreeLength`, a 32-bit field
at +104 (with `CommandLine` at +108); after a grow it is republished there as a
uint32, every poll while the fixup stands, in every `boot_args` copy that names the
tree, so a length iBoot wrote from before the move is put right again. A length
already covering the tree (iBoot's page-rounded value) is left as iBoot wrote it:
XNU uses it as its DTEnd radius, so the fixup never shrinks it. XNU fixes its own
`DTEnd` once, from that length at `SecureDTInit` (its first instructions), so the
last grow must happen before the kernel runs: the dispatcher calls the host's
kernel-entry hook (`HvMachine.on_kernel_entry` in `core/machine.h`,
`hv_dt_fixup_kernel_entry` in `host/dt_fixup.c`) on the first high-VA EL1 block,
before that block is translated or executed. There the final tree is found through
`boot_args`, patched (the display identity insert, a grown slot, the root's rom) and
a length it outgrew is republished; the tree is frozen before the scan, so any
other copy the scan finds is only patched in place, and after that only in-place
writes are made. A tree grown after XNU started left nodes past `DTEnd` and panicked
in `device_tree.c` ("Device tree pointer outside of device tree region"), or stalled
the 3 GB boot in the kernel with no frame; turning the display identity switch off
avoided it. The scan thread and the kernel-entry hook share a mutex so a poll cannot
grow the tree while the hook freezes it.

## Sharing

`host/share.c` is a small WebDAV server, because macOS has a WebDAV client built in. The
guest reaches it at 10.0.2.4, which the user-mode network hands to a Unix socket in the
app's storage: no TCP port is open, so other apps on the device can't reach it. Under
`/.henge/` it also has the clipboard and what it takes to install `tools/henge-agent.m`, a
small invisible app (a login item) that runs inside macOS, mounts the folder at `~/Henge` and
follows the clipboard. The app types the set up command but never presses Return: it can't
see what has the keyboard on the Mac.

## Installing macOS (no Mac needed)

`hengevm --install IPSW` (and the iOS app's Install macOS) install macOS on a
blank machine the way Virtualization.framework's installer does: the boot ROM
starts in DFU mode (cfg `run_installer`) and shows up as a USB device, and a
standard restore runs over that link. Apple's signing server personalizes the
boot chain for the machine's ECID, as for any Mac; nothing is decrypted or
patched on the host (encrypted images go to the guest as they are, and the
restore OS asks for its keys itself; the host only fetches the URL it names).

- The USB port: Apple's virtio USB device controller, PCI 0x106b:0x1a01 for the
  kernel (`AppleVirtIOUSBDeviceController`), and channel 0x100000 of the boot
  ROM's bdif MMIO transport for AVPBooter and iBoot (devices/virtio_usb.c,
  devices/bdif.c). Requests (host to guest) carry {u32 len, u8 endpoint, u8 type}
  and the data; responses {u8 type, u8 endpoint} and the data.
- The host side: libirecovery, usbmuxd and idevicerestore (third_party, upstream
  sources; the boot-ROM exploit is left out) linked against host/libusb_shim.c,
  a libusb whose one device is that port. usbmuxd sends 16 KB transfers (each
  request is one read on the device side), and ASR sends wait for a slow disk.
- iOS: tools/build_ios_restore.sh builds the same stack (with libplist,
  libimobiledevice, libtatsu, libzip, mbedtls for compiling only) and
  host/curl_shim.m puts libcurl's easy API on NSURLSession.

## Clearing the failed-boot record

After several failed boots in a row iBoot keeps the failure in the Mac's NVRAM and
offers to reinstall macOS instead of booting it. A virtual Mac has no SMC (where
real Apple Silicon counts boot failures), so the record is in the guest's NVRAM
inside `auxiliary.bin`, somewhere after the 16 KB header Virtualization.framework
keeps for itself. XNU reads either Apple's CHRP NVRAM (`iokit/Kernel/IONVRAMCHRPHandler.cpp`,
which Apple Silicon Macs use) or the v3 variable store (`iokit/Kernel/IONVRAMV3Handler.cpp`),
and `hv_aux_clear_boot_failure()` looks for both.

A CHRP bank (16 KB; "nvram" v1 or "2nvram" v2) starts with a 32-byte header: a
16-byte CHRP header (signature 0x5A, an 8-bit checksum, the length in 16-byte blocks,
the name), then adler32 of the bank from the generation field (offset 20) on, the
generation and 8 bytes of padding. Partitions follow from offset 32, each a CHRP
header (signature 0x70, checksum, length) named "common"/"system"
("2common"/"2system" in v2), and their entries are `name=data` ended by a NUL.
Deleting an entry compacts the partition and zero-fills the rest; adler32 is
recounted. The generation stays as it is, so the bank with the newer one (the one
iBoot and the kernel read) stays the same.

A v3 bank (64 KB) starts with a 24-byte header (`"3VVN"`, size, generation, state,
flags, version 1, reserved, and the system and common regions' sizes), then records:
a 36-byte header (start id 0x55AA, state, reserved, attributes, name and data
sizes, GUID, CRC over the data), the name (NUL included) and the data. A record in
use has state 0x7F; marking one deleted sets 0x7C (`VAR_ADDED & VAR_DELETED &
VAR_IN_DELETED_TRANSITION`), as the kernel does, so readers skip it. 0xFD is
deleted, 0xFE deleted in transition, 0xFB a record whose CRC failed.

*Clear Errors* in a Mac's settings (Manage) calls `hv_aux_clear_boot_failure()`
(`host/diskgrow.c`) with the Mac shut down. It scans `auxiliary.bin` from 16 KB on
for either store, and in every bank of it clears the entries whose name holds both
"boot" and "fail" (in any case). Nothing else in the store, or in the file,
changes: `boot-args` and the rest of the NVRAM stay, and a Mac with no failed-boot
record (or no store it knows: the message says "neither 3VVN nor 2nvram") says so
and changes nothing (`tests/test_aux_nvram.c`). A saved Mac (instant resume) is
dropped first: it would resume with the NVRAM it had and could write the record
back.

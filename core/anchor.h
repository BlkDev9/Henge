#ifndef HENGEVM_ANCHOR_H
#define HENGEVM_ANCHOR_H

#include "machine.h"

/* User-space mappings' translation anchors (core/anchor.c).

   The translation cache records the kernel image's plans under its text anchor and replays them
   at another boot's addresses, because the image slides as one piece every boot. Nothing else
   was anchored: user code (the dyld shared cache, every app's binary) was recorded by its raw
   VA, and a user VA is good for one boot -- the shared cache slides per boot, an app binary per
   process -- so the desktop's translations, which are almost all user code, were made again
   every boot and every process (the 2026-12-27 log: 35-65% of the desktop's translations were
   fresh decodes, and the warm file's desktop hit rate was no better than a cold boot's).

   The kernel anchor's rule generalizes: every mapping slides as one piece too. A block's anchor
   is the base of the contiguous mapped run it executes in, found by walking the page tables
   down from the block's page until the run ends (a hole, an unreadable page) or the dyld shared
   cache header's magic shows (the shared cache's first page). A page whose access flag xnu
   cleared is mapped and readable, not the run's end, so an aged mapping stays one run and the
   header page can still be reached. In the macOS shared region, whose cache pages fault in
   lazily, an unpresent page is stepped over too: the descent walks down through the holes to the
   dyld_v1 header (or the window's bottom) instead of ending a run at the first hole. The same
   build lays the same mappings out the same way every boot, so va - anchor is the same value
   for the same block every boot -- and for every process that maps the same binary, whatever
   slide each chose.
   Plans recorded under it replay at the other boot's (or process's) addresses, moved by the
   difference of the two bases, exactly as the kernel's plans are.

   Discovery runs on the translating CPU's own thread, once per run per boot: the registry
   answers for every block after that, through a per-thread cache of the pages' answers (the
   extent, or that the page has none) in front of the registry. A descent that hits its step cap
   publishes the range it walked as one that has no anchor, so a mapping whose base is far above
   the block (or whose neighbours abut it) costs the walk once and nothing after. Once the 2048
   extents are used no further descent is paid: a page not in any extent records raw and is
   remembered as unanchored. A block that gets no anchor is recorded by its raw VA, as before. The
   bytes' hash at replay is what keeps a plan recorded under one mapping from being placed over
   another mapping's code, as it does for the kernel's.

   HV_ANCHORS=0 turns the whole thing off: user blocks record by their raw VA, as before. */

/* One-time: the registry's mutex. */
void hv_anchor_init(HvMachine *m);

/* The anchor a block at va is recorded and looked up under: `user` (an EL0 block) takes this
   boot's base for the mapping whose confirmed extent holds va, and anything else takes the
   kernel image's text anchor when the kernel rule names va (unchanged behaviour) -- an EL1 block
   at a low VA must never be anchored to a user mapping's extent. 0 when nothing applies. No
   walking: discovery is the caller's (hv_anchor_for_block). */
uint64_t hv_map_anchor_lookup(HvMachine *m, uint64_t va, int user);
/* 1 when the confirmed extent holding va is the dyld shared cache's read-only run (its first page carried
   the dyld_v1 magic): such a mapping never turns writable, so its blocks go to the pinned tier. */
int hv_anchor_pinned(HvMachine *m, uint64_t va);

/* The same, discovering the mapping's anchor first when no extent holds va: the translating
   CPU's page tables are walked down once (bounded), the registry is grown, and the anchor (or 0)
   comes back. `user` gates it to EL0 blocks: kernel blocks keep the text-anchor rule alone. */
uint64_t hv_anchor_for_block(HvCpu *cpu, uint64_t va, int user);

#endif /* HENGEVM_ANCHOR_H */

#ifndef HENGEVM_JIT_IMAGE_H
#define HENGEVM_JIT_IMAGE_H

#include <stddef.h>
#include <stdint.h>

struct HvMachine;

/* The placed-code image: what the translation cache's plans only describe.

   A plan is the block's words before placement patched anything, and every boot runs
   hv_translate_place on it again -- the ~420-550 ns a warm block's first touch costs past the
   lookup and the pool move (tests/test_aot's stage 1'). This file keeps what placement produced
   instead: each live block's hot and cold words as they sit in the JIT region, at the JIT word
   offsets they were written to, with the ring's own state (used, end, the segments' map and
   epochs) beside them. A boot that finds the file puts every block back at the offset it was
   written at, in one memcpy a run and one instruction-cache pass over the whole extent, and the
   slot numbers -- the one thing that means nothing across a boot -- are taken again and written
   into the stubs. Nothing else in the placed words moves: the rel branches and the stubs' BL to
   their chunk trampoline are PC-relative within the block's own chunk, and the image restores the
   chunk trampolines at the offsets the first block of each chunk names, so the geometry the words
   were patched for is the geometry they are restored to. What does move is rebuilt from the
   record: the pool's host pointers (this boot's RAM mappings), the pool's guest addresses and
   the exit targets (this boot's slide over the anchor the plan was recorded under), and the
   early chains and the page units' links (re-chained here, where placement chains them at
   placement). A block whose page no longer holds the bytes it was made from, whose mapping has
   no anchor this boot, or that finds no slot for an exit is left out; its plan replays as before.

   Capture walks the live blocks out of the hash in batches under the translation lock (the same
   lock chain() and the evictions hold, so the words copied are the words that stay), reads each
   block's plan under the cache's lock for the pool's kinds and the sites, and writes the file
   beside the translation cache as `<path>.jit`. Restore rides stop_the_world: the ask is posted
   when the boot's text anchor is found (host/legacy_vmm.c, the one moment the slide from the
   recording boot is known), the flush drops the boot's first blocks, and with every CPU parked
   the image goes in. The whole file is refused when the emitter's fingerprint differs, when the
   region's geometry (segment size, count, pinned tier, limit) is not what it was written for, or
   when a record does not read as this build's -- the per-block checks then decide block by block.

   Captured only while HV_JIT_IMAGE is on, off unless asked in the core build and on in the app's
   Engine settings; the file it writes is as large as the code cache was live, bounded by
   HV_JIT_IMAGE_MB (512). */

#define HV_JIT_IMAGE_MAGIC   0x494a4748u /* "HGJI" */
#define HV_JIT_IMAGE_VERSION 2u /* 2: the chunk trampoline grew (HV_OUTLINE's loaders) and the emitted words changed */

/* Write the image beside the translation cache at `path` (as `<path>.jit`). Called after the
   cache's own dump; safe while the guest runs. Returns 0 when a file was written. */
int hv_jit_image_save(struct HvMachine *m, const char *path, uint64_t fingerprint);

/* Put the image back: the stop-the-world hook's work, exposed for the tests, which call it after
   their own flush with every CPU (there are none) parked. Every block is checked against the page
   it was made from; a block that does not match is left to its plan. */
int hv_jit_image_restore(struct HvMachine *m, const char *path, uint64_t fingerprint);

/* Ask for the restore: posted once the boot's text anchor is known. The stop-the-world hook
   (below) does the work at the next flush, with every CPU parked. */
void hv_jit_image_ask(struct HvMachine *m);

/* stop_the_world's hook, after hv_flush_blocks with the translation lock held: when the anchor
   has been found and the ask is pending, restore the image. Returns 1 when it ran. */
int hv_jit_image_due_stw(struct HvMachine *m);

#endif /* HENGEVM_JIT_IMAGE_H */

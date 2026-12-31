#ifndef HENGEVM_DT_FIXUP_H
#define HENGEVM_DT_FIXUP_H

#include <stdint.h>

#include "platform.h"

/* The guest's device tree hardcodes two identity strings the config region
   cannot reach: /product/product-name ("Apple Virtual Machine 1", the About
   This Mac title and System Information's Model Name) and the root `model`
   ("VirtualMac2,1", hw.model and the Model Identifier). iBoot verifies the
   tree's signature once when it loads it, then fixes it up in place (serial,
   MACs, memory: the firmware's placeholders are sized for exactly that) and
   hands the same buffer to the kernel. While iBoot runs, this rewrites those
   two strings in guest RAM the same way. Nothing on disk changes.

   The window is iBoot's run: once the kernel has copied the tree into the
   IORegistry, editing the blob no longer reaches userspace. Two ways in: a
   magic scan of guest RAM early on, and — precise — the exact tree boot_args
   names (hv_dt_fixup_tree), re-patched every tick until the GPU draws, which
   catches a tree iBoot only finalises at the handoff. */

/* Copies the strings (NULL or empty: leave that one alone). Returns 1 if there
   is anything to do. ram is the guest's RAM (ram_base its physical base, for
   reading boot_args pointers), which the scan reads and writes. The board
   identifier rewrites the root node's `compatible` list's first entry (and the
   tree's target-type); its family entry is left as the firmware wrote it. A model
   with its own panel also gets the product node's display identity -- only the
   keys that model's real tree carries (hv_platform_model_display_keys): every
   MacBook the two artwork keys (artwork-device-subtype, artwork-scale-factor),
   every notched model partially-occluded-display too, and Mac17,13 alone the
   PROLED panel flags and front-cam-offset-from-center -- each value the one the
   model's real tree names (devices/platform.c; the Airs' artwork-device-subtype
   is 1665), which macOS reads for the taller menu bar / Dynamic Island, with the
   panel's DisplayID (display_attributes in devices/pvg_lite.c) naming the
   description it finds the cut-out in (see display_identity_prop and the
   /product insert in dt_fixup.c).
   Slots the tree
   already carries are set in place anywhere; missing keys are inserted only
   on the finished tree boot_args names, never on a copy iBoot is still
   building in iBootStage1 (the inserts move the tree's tail by about
   296 bytes, and 30814ab scoped them to the finished tree for that; the root's
   rom, 44 bytes, follows the same rule -- see hv_dt_fixup_set_identity).
   A value too long for its slot (a short serial, a longer name) is the same
   rule: only the finished tree may move its tail, and only into slack that is
   all zero from the tree's own end. Every copy iBoot is still building keeps
   its size; a string there is cut to a NUL-terminated prefix instead.
   "Finished" means iBoot has resolved its own references in the tree
   (`syscfg/...`): boot_args can name the tree before iBoot finalizes it, and
   moving the tail while one is left leaves iBoot writing its resolved value
   over the bytes that shifted there. The tree's last growth and its length
   update happen no later than hv_dt_fixup_kernel_entry, which runs before
   XNU's first high-VA block: XNU fixes its DTEnd from boot_args'
   deviceTreeLength at startup, so a tree grown after that panics in
   device_tree.c. Once the kernel is entered the tree is frozen (in-place
   writes only). The root's rom (44 bytes, the second insert) is off unless
   HV_DT_INSERTS=1 (or "on") asks for it: it waits for iBoot's finalize (and
   now lands at kernel entry, before XNU runs; an old build that let it land
   after the kernel had the tree is what the log of 22:01 shows: the kernel's
   own vmm-present answer was 1 for apsd and
   WindowServer until `root gains rom` (the root's rom moved every child node
   by 44 bytes, /chosen among them), then 0 at the hook's block, the hook took
   the 0 for not being the handler and stood down, and the guest -- answering
   bare metal -- died in Image4's manifest check with "non-sensical crypto
   hash method"). The guest's ROM already comes from /chosen's
   mac-address-ethernet0, which iBoot resolves from the config region vm.c
   fills with the same address, so nothing needs the insert. In-place writes
   (the identity strings, and display keys the tree already carries) are made
   either way; a slot too short for its value still grows where the slack is
   all zero.
   HV_DT_FIXUP=0 (or "off") turns the whole pass off for one boot. All of
   /product's display identity writes are gated by hv_dt_fixup_set_display_identity()
   (the Mac's own switch; on when it is not called). Resolution, the selected
   mode and the display page are untouched either way. */
int hv_dt_fixup_start(uint8_t *ram, uint64_t ram_size, uint64_t ram_base, const char *product_name, const char *model_id,
                      const char *soc_name, const char *board_id);

/* The rest of the machine's identity (devices/platform.c), written into the tree's own properties
   when the firmware's tree has them: serial-number, mlb-serial-number and model-number as strings
   (only into a slot with room for the value), system-id as sixteen bytes, and rom as six bytes
   (the primary interface's address, the same one the NIC card reports). The rom is the one
   property no firmware tree carries (checked against DeviceTree.vma2macosap and a real Mac's
   DeviceTree.j714sap in the macOS 27.2 restore image: the address lives only as /chosen's
   mac-address-ethernet0 syscfg reference, resolved in place by iBoot at finalize), so where no
   slot is carried the finished tree boot_args names gains one -- the same rule, and the same
   grow_final_only gate, as /product's display identity insert -- and no other tree is touched.
   A tree with a rom slot keeps it, set in place. The installer keeps the stock identity. Call
   before hv_dt_fixup_start; it applies to that start only, so a later machine does not inherit it. */
void hv_dt_fixup_set_identity(const HvPlatformId *id);
/* Whether /product's display identity is written at all for the next start (the
   per-Mac switch in the app's machine settings). One shot, like the identity
   above: start() takes it, and a start with no call writes it, as before. */
void hv_dt_fixup_set_display_identity(int enabled);
/* The display's own corner radius in points for the next start: the host device's
   screen corner, written where the tree carries display-corner-radius -- every Mac
   tree's /chosen does (a u32, 0 on Apple's own trees: square corners), and the
   iPhone-shaped /product key (two words) is rewritten the same way. It makes the
   guest's display corners match the device the Mac is shown on. One shot, like
   the identity: start() takes it, and a start with no call writes 0, as Apple's
   own trees do. */
void hv_dt_fixup_set_display_corner(uint32_t radius);
/* Whether the vCPUs are split across an efficiency cluster for the next start: when there
   are more than `perf` CPUs, CPUs 0..perf-1 are the performance cluster (Aff1 0) and the
   rest the efficiency cluster (Aff1 1), and the finished tree's CPU nodes get the cluster
   keys XNU reads (cluster-type, cluster-id, Aff1 in reg). One shot, like the identity:
   start() takes it and clears it. Call before hv_dt_fixup_start. */
void hv_dt_fixup_set_cpu_clusters(int ncpus, int perf);
/* Start the background scan thread (does not stall the guest's CPU). */
void hv_dt_fixup_run(void);
/* The guest's kernel is about to execute its first high-VA EL1 block (XNU entry), before
   it has read boot_args' deviceTreeLength into its own DTEnd. Everything that moves the
   tree's tail -- the /product display identity insert, a grown identity slot, the root's
   rom -- happens here at the latest, and a grown tree's new length is published in every
   boot_args copy naming it (a length iBoot published that already covers the tree is left
   alone); after this call the tree is frozen (in-place writes only, other copies the scan
   finds included), because XNU's DTEnd is fixed. */
void hv_dt_fixup_kernel_entry(void);
/* One synchronous pass (tests; the thread calls this too). */
void hv_dt_fixup_poll(void);
/* The exact tree boot_args names, as a RAM offset and length: the final blob
   iBoot hands the kernel. Re-patched every poll until hv_dt_fixup_stop.
   Returns 1 if it took the address (a valid tree is there). */
int hv_dt_fixup_tree(uint64_t offset, uint64_t len);
/* The guest's GPU has drawn: the kernel has the tree in its registry now.
   Logs what became of the rewrite. */
void hv_dt_fixup_stop(void);
/* Rewrites one blob in place; returns how many strings changed. (Also tests.) */
int hv_dt_fixup_blob(uint8_t *blob, uint64_t avail);

#endif
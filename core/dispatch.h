#ifndef HENGEVM_DISPATCH_H
#define HENGEVM_DISPATCH_H

#include "cpu.h"
#include "machine.h"

/* Runs translated code until the CPU halts, the test stop PC is reached, or
   something the dispatcher cannot handle happens. Returns the HV_EXIT_* reason. */
int hv_run(HvCpu *cpu);
/* The fault handler's recovery: whether this thread's dispatcher run is armed to unwind
   (the thread is inside hv_run), and the unwind itself -- it does not return when it works. */
int hv_run_no_ram_armed(void);
int hv_run_no_ram_unwind(void);
/* Runs a single block (after interrupt checks). */
int hv_run_one(HvCpu *cpu);

/* Drops every translated block (the JIT region is reused from the start). Every CPU stopped. */
void hv_flush_blocks(HvMachine *m);
/* Takes back the oldest segment of the code cache (ring): drops the blocks there and undoes the exits chained into
   them; the rest stay. A full flush when there is no ring or it cannot make room. The first visit stops every CPU to
   take the segment out of the hash and empty the caches; the scan for the chains into it, the undo of those chains and
   the slot reclaim then run in bounded slices (HvMachine.evict_slice_us, evict_gap_us). The dispatcher runs the scan
   and the undo with the guest running (hv_evict_run); a caller that drives the eviction itself -- the tests -- keeps
   the inline path. The ring asks for it a segment before the room is needed, and keeps the writer out of the segment
   until the last visit. */
void hv_evict_blocks(HvMachine *m);
/* The dispatcher's half of an eviction: scan and unchain with the guest running. No-op unless one is in flight. */
void hv_evict_run(HvMachine *m);

void hv_enter(HvCpu *cpu, void *block);
/* While hv_run runs, the host FPCR/FPSR hold the guest's; these move them in and out. */
void hv_fp_enter(HvCpu *cpu);
void hv_fp_leave(HvCpu *cpu);

void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what);

#endif

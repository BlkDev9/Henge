#ifndef HENGEVM_DISPATCH_H
#define HENGEVM_DISPATCH_H

#include "cpu.h"
#include "machine.h"

/* Runs translated code until the CPU halts, the test stop PC is reached, or
   something the dispatcher cannot handle happens. Returns the HV_EXIT_* reason. */
int hv_run(HvCpu *cpu);
/* Runs a single block (after interrupt checks). */
int hv_run_one(HvCpu *cpu);

/* Drops every translated block (the JIT region is reused from the start). Every CPU stopped. */
void hv_flush_blocks(HvMachine *m);
/* Takes back the oldest segment of the code cache (ring): drops the blocks there and undoes the exits chained into
   them; the rest stay. A full flush when there is no ring or it cannot make room. Every CPU stopped for each visit:
   the first takes the segment out of the hash and empties the caches, and the visits after it undo the chains into
   the segment and then free its own exits' slots, in bounded slices with the guest running between them
   (HvMachine.evict_slice_us, evict_gap_us). The ring asks for it a segment before the room is needed, and keeps the
   writer out of the segment until the last visit. */
void hv_evict_blocks(HvMachine *m);

void hv_enter(HvCpu *cpu, void *block);
/* While hv_run runs, the host FPCR/FPSR hold the guest's; these move them in and out. */
void hv_fp_enter(HvCpu *cpu);
void hv_fp_leave(HvCpu *cpu);

void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what);

#endif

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
   them; the rest stay. A full flush when there is no ring or it cannot make room. Every CPU stopped: the first
   visit does all the work that keeps a CPU out of the segment, then the guest runs between visits while the rest
   (its own exits' slots) is freed in bounded slices (HvMachine.evict_slice_us, evict_gap_us). */
void hv_evict_blocks(HvMachine *m);

void hv_enter(HvCpu *cpu, void *block);
/* While hv_run runs, the host FPCR/FPSR hold the guest's; these move them in and out. */
void hv_fp_enter(HvCpu *cpu);
void hv_fp_leave(HvCpu *cpu);

void hv_debug_el0_in_kernel(HvCpu *cpu, const char *what);

#endif

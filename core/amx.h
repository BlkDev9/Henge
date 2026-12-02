#ifndef HENGEVM_AMX_H
#define HENGEVM_AMX_H

#include <stdint.h>

/* Apple's matrix coprocessor (AMX). Its instructions are in the block Arm leaves unallocated:
   "0x00201000 | op << 5 | gpr", with the GPR holding the address of the operand block. Ops 0..23 are the
   ones corsix/amx documents; SPTM's gexit and genter (0x00201400, 0x00201420) share the block, with bit 10
   set, and are calls into a monitor this engine does not have. */
int hv_amx_word(uint32_t insn);

/* The AMX words that are safe to copy: AMX_SET and AMX_CLR (op 17), which only enable and disable the
   coprocessor. Every other AMX word names a memory operand in its GPR - the address of the block it loads,
   stores or reads its offsets from - and that is a guest virtual address here, not a host one (see the SP
   note in host/enter.S). Copied, the host would dereference it at an address it does not have. Those stay
   undefined until the translator can rewrite the GPR to the host address of the guest block, which needs each
   op's operand size checked on a Mac first. */
int hv_amx_copyable(uint32_t insn);

/* 1 when AMX words may be copied to the host. Off unless HV_AMX=1 and the host was seen to run one: an AMX
   word a host does not implement is a SIGILL there, which would kill the engine instead of reaching the
   guest as the undefined instruction it is. */
int hv_amx_passthrough(void);
void hv_amx_set(int on); /* tests: say the host can (1) or cannot (0) run AMX, without probing */
void hv_amx_init(void);  /* once, from the machine's start: what HV_AMX asks the host */

#endif

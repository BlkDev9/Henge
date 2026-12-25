#ifndef HENGEVM_CHAIN_LAYOUT_H
#define HENGEVM_CHAIN_LAYOUT_H

/* The emitter can branch to any of the fixed-size entries in hv_chain_thunk.
   Each entry's code fits in 64 bytes (the slot number decode in the chained path added words). */
#define HV_CHAIN_ENTRIES 16
#define HV_CHAIN_ENTRY_SHIFT 6

#endif

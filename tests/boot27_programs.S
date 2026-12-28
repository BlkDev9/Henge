// Benchmarks shaped like the macOS 27 boot's hot paths (tests/test_boot27.c):
// a return table collision across call sites 32 KB apart, an indirect-branch
// cache thrash of targets that hash to one set, stores to a translated code page
// that keep its blocks (HV_SMC_FINE), a grouped load/store memory mix over a
// 1 MB buffer, and many small blocks for warm translation-cache replay.
#include "harness.h"

    .text
    .p2align 14
    .globl _boot27_programs_begin
    .globl _boot27_programs_finish
    .globl _boot27_leaf
_boot27_programs_begin:

// Two instructions copied into a writable page: executing this once translates
// the page, so later stores to it take the code-page sentinel slow path.
    .p2align 2
_boot27_leaf:
    mov x0, #7
    ret

// Return table collisions. The outer call site's return address is 32 KB before
// the inner one's (both at offset 8 in 32 KB-aligned blocks), so with 8192-entry
// tables the inner `bl` overwrites the slot the outer `ret` needs: every outer
// return misses into hv_ijc_resolve. A 32768-entry table gives them separate
// slots. x20 counts the iterations down to 0.
PROGRAM boot27_returns
    movz x20, #0x86a0
    movk x20, #0x1, lsl #16   // 100000 iterations
    b _boot27_ret_outer

    .globl _boot27_ret_outer
    .globl _boot27_ret_inner
    .p2align 15
_boot27_ret_outer:
    nop
    bl _boot27_ret_inner      // return address at outer + 8
    subs x20, x20, #1
    b.ne _boot27_ret_outer
    b _boot27_returns_end

    .p2align 15
_boot27_ret_inner:
    mov x9, x30               // 4 bytes, matching the outer nop
    bl _boot27_ret_leaf       // return address at inner + 8 = outer + 32768 + 8
    mov x30, x9
    ret
_boot27_ret_leaf:
    ret
END boot27_returns

// Indirect branches among eight targets that hash to one indirect-branch cache
// set (their addresses differ by XOR masks whose low two hash terms cancel):
// two ways missed every lookup (as macOS 27's ~1M/s light fills did); the
// eight-way set keeps them after the first visit. x0 = 8-entry table of target
// VAs, x1 = iterations; returns the iteration count.
PROGRAM boot27_ibc
    mov x20, x0
    mov x2, x1
    mov x3, #0
1:  and x4, x3, #7
    ldr x4, [x20, x4, lsl #3]
    add x3, x3, #1
    adr x30, 2f
    br x4
2:  subs x2, x2, #1
    b.ne 1b
    mov x0, x3
END boot27_ibc

// Kept stores to a translated code page: x0 = page holding _boot27_leaf, x1 =
// iterations. Calls the leaf first so the page carries code, then stores a word
// at +0x400 (outside the leaf's 256-byte code-mask piece) in a loop.
PROGRAM boot27_kept_writes
    mov x20, x0
    blr x20
    mov x2, x1
    movz x3, #0x7788
    movk x3, #0x5566, lsl #16
    movk x3, #0x3344, lsl #32
    movk x3, #0x1122, lsl #48
1:  str x3, [x20, #0x400]
    subs x2, x2, #1
    b.ne 1b
    ldr x0, [x20, #0x400]
END boot27_kept_writes

// The same, with a direct store the code-page store island takes (HV_SMC_ISLAND):
// x0 = page holding _boot27_leaf, x1 = iterations. Calls the leaf first so the
// page carries code, lifts the store's base past the leaf with one add (a direct
// store's base is the address the island checks with), then stores in a loop.
PROGRAM boot27_island_writes
    mov x20, x0
    blr x20
    add x21, x20, #0x400
    mov x2, x1
    movz x3, #0x7788
    movk x3, #0x5566, lsl #16
    movk x3, #0x3344, lsl #32
    movk x3, #0x1122, lsl #48
1:  str x3, [x21]
    subs x2, x2, #1
    b.ne 1b
    ldr x0, [x21]
END boot27_island_writes

// A store to the page that aliases _boot27_leaf's TLB slot: x0 = the leaf's
// page VA, x1 = another page's VA in the same TLB slot. The store must land
// in x1's page, not through the leaf entry's addend.
PROGRAM boot27_island_alias
    mov x20, x0
    mov x21, x1
    blr x20
    movz w3, #0x1234
    str w3, [x21]
    ldr w0, [x21]
END boot27_island_alias

// Grouped memory mix over a 1 MB buffer: a 32-byte block per iteration with two
// pair accesses and two single accesses on the same base (one group), x1 passes.
// Copies bytes 0..15 of every 32-byte block to 16..31.
PROGRAM boot27_mem_mix
    mov x10, x0
    mov x20, x1
1:  mov x3, x10
    movz x5, #0x10, lsl #16   // 1 MB
    add x5, x10, x5
2:  ldp x11, x12, [x3]
    stp x11, x12, [x3, #16]
    ldr x13, [x3, #8]
    str x13, [x3, #24]
    add x3, x3, #32
    cmp x3, x5
    b.lo 2b
    subs x20, x20, #1
    b.ne 1b
    mov x0, #0
END boot27_mem_mix

// Many small blocks for the warm translation-cache replay benchmark: each
// add is followed by a branch to the next instruction, so every pair is its own
// 2-instruction block (4096 blocks). Returns the number of additions.
PROGRAM boot27_blocks
    mov x0, #0
    .rept 4096
    add x0, x0, #1
    b 1f
1:
    .endr
END boot27_blocks

    .p2align 14
_boot27_programs_finish:

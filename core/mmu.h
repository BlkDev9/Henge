#ifndef HENGEVM_MMU_H
#define HENGEVM_MMU_H

#include <stdint.h>
#include <stdio.h>

#include "cpu.h"

struct HvRam;

typedef enum { HV_ACC_READ = 0, HV_ACC_WRITE = 1, HV_ACC_EXEC = 2 } HvAccess;

/* Result of a stage 1 translation for the EL1&0 regime. */
typedef struct HvWalk {
    uint64_t pa;
    uint32_t fsc;        /* 0 on success, otherwise the abort's fault status code */
    int s1ptw;           /* the fault happened reading a table */
    uint64_t block_size; /* size of the mapping that was found */
    uint8_t r, w, x;     /* permissions at the EL that was asked about */
    uint8_t attr;        /* MAIR attribute byte */
    /* What r, w and x were derived from: the descriptor's AP, the tables' accumulated
       APTable, UXN and PXN, and the level it was found at. The walk cache (mmu.c) keeps
       these, so a hit answers the permissions again exactly as the walk did -- PAN and the
       EL asked about are the caller's, and change without the mapping changing. */
    uint8_t ap, ap_table, uxn, pxn, level;
    /* The leaf descriptor the walk found and where it was read: the walk cache keeps both,
       and a hit reads the descriptor again, so one changed behind the cache's back (xnu
       clearing an access flag or invalidating a PTE, no TLBI) is walked again. */
    uint64_t desc_pa, desc;
} HvWalk;

/* Fault status codes (ESR ISS DFSC/IFSC). */
#define HV_FSC_ADDR_SIZE(l)   (0x00 + (l))
#define HV_FSC_TRANSLATION(l) (0x04 + (l))
#define HV_FSC_ACCESS(l)      (0x08 + (l))
#define HV_FSC_PERMISSION(l)  (0x0c + (l))
#define HV_FSC_EXTERNAL       0x10
#define HV_FSC_ALIGNMENT      0x21

/* el is the EL whose permissions apply (0 for LDTR/STTR at EL1). */
void hv_mmu_walk(HvCpu *cpu, uint64_t va, HvAccess acc, int el, HvWalk *out);

void hv_tlb_flush(HvCpu *cpu);
void hv_tlb_flush_va(HvCpu *cpu, uint64_t va);
/* The kernel half's TLB entries, walks and branch targets only: a TTBR1 table change whose ASID
   field (only used with TCR.A1) did not change leaves every TTBR0 mapping and process's cached
   targets as they were. */
void hv_tlb_flush_kernel(HvCpu *cpu);
/* The user half's TLB entries only: the walk cache's walks are the caller's, by the space it
   names (hv_wc_drop_asid, or hv_tlb_switch_user with no stash to keep them). */
void hv_tlb_flush_user(HvCpu *cpu);
/* A TLBI by ASID (ASIDE1): every walk of the space that ASID names, or of every ASID (-1). */
void hv_wc_drop_asid(HvCpu *cpu, int asid);
/* HV_WC_CHECK: walk every hit again and log a hit whose answer the tables no longer give (mmu.c). */
void hv_wc_check_set(int on);
/* The ASID of the address space this CPU runs (the TTBR0 value's), -1 when none names it. */
int hv_tlb_current_asid(HvCpu *cpu);
/* The address space this CPU translates for: its TTBR0 value (table base and ASID), or ~0 when the
   guest puts the ASID in TTBR1 (TCR.A1) and switches cannot be told apart. */
uint64_t hv_space_key(HvCpu *cpu);
/* The guest's panic dump: the walk cache's armed state and last inserts (HV_WC). */
struct HvMachine;
void hv_wc_dump(struct HvMachine *m);
/* The walk cache answers only once the guest has drawn its first frame
   (host/vm.c calls this with 1 then, 0 at machine creation): iBoot's own
   table-building must never be served from it. */
void hv_wc_gate_set(int on);
void hv_kva_hist_dump(FILE *f); /* HV_KVA_HIST, see mmu.c */
/* One line of the periodic stats: where the kernel's TLB fills are (HV_KVA_HIST), so a run on the
   device answers where a direct-mapped window (issue #2) would go and how much it would catch.
   dt_ns is the stats interval; integer only (mmu.c runs with the guest's SIMD registers live). */
void hv_kva_stats(FILE *f, uint64_t dt_ns);
/* A big range of kernel VAs: its kernel entries and cached branch targets, not every process's entries. */
void hv_tlb_flush_kernel_range(HvCpu *cpu, uint64_t va, uint64_t len);
void hv_tlb_flush_user_range(HvCpu *cpu, uint64_t va, uint64_t len);
void hv_tlb_switch_user(HvCpu *cpu, uint64_t old_ttbr0, uint64_t new_ttbr0); /* a process switch */
void hv_tlb_stash_drop(HvCpu *cpu, int asid); /* asid -1: all */
/* The same, for npages pages from va: one pass over the stashes, whatever
   npages is -- a range TLBI's pages, not the whole address space. */
void hv_tlb_stash_drop_range(HvCpu *cpu, uint64_t va, uint64_t npages, int asid);
/* Empty the indirect-branch cache for all user (0) or for kernel (1) VAs. */
void hv_ijc_reset(HvCpu *cpu, int kernel);
/* The indirect-branch cache's set of a tag (VA ^ salt); translated code computes the same
   hash and shifts it by HV_IJC_SET_SHIFT to the set's byte offset. */
static inline uint32_t hv_ijc_set(uint64_t tag) {
    return (uint32_t)(((tag ^ tag >> 16 ^ tag >> 46) >> 2) & ((1u << HV_IJC_SET_BITS) - 1));
}
/* The set's first {tag, code} pair: HV_IJC_WAYS of them, way 0 the one translated code checks. */
static inline uint64_t *hv_ijc_set_ptr(uint64_t *table, uint64_t tag) {
    return table + (size_t)hv_ijc_set(tag) * HV_IJC_SET_U64S;
}
/* Find a cached target in a set, way 0 first; returns its {tag, code} pair or NULL. */
static inline uint64_t *hv_ijc_lookup(uint64_t *table, uint64_t tag) {
    uint64_t *set = hv_ijc_set_ptr(table, tag);
    for (int w = 0; w < HV_IJC_WAYS; w++)
        if (set[2 * w] == tag) return &set[2 * w];
    return NULL;
}
static inline uint32_t hv_ijc_key(uint64_t va, uint64_t salt) {
    return (uint32_t)(((va >> 14) * 0x9e3779b97f4a7c15ull ^ (salt >> 48) * 0xc2b2ae3d27d4eb4full) >> 44);
}
/* Forget one address space's cached user targets. */
void hv_ijc_drop_asid(HvCpu *cpu, uint16_t asid);
/* TTBR0 changed: use the new address space's user entries. */
void hv_ijc_switch(HvCpu *cpu);
void hv_tlb_flush_va_asid(HvCpu *cpu, uint64_t va, int asid); /* asid -1: every address space */
void hv_tlb_flush_va_range(HvCpu *cpu, uint64_t va, uint64_t len, int asid); /* asid -1: every address space */
void hv_tlb_flush_va_page(HvCpu *cpu, uint64_t va, int asid);
int hv_tlb_check_all(HvCpu *cpu); /* one page: stashes lose only its entries */
void hv_ijc_drop_va(HvCpu *cpu, uint64_t va, int asid);
/* Translated code's TLB miss: walk and fill without the full helper (see mmu.c). */
int hv_tlb_refill(HvCpu *cpu, uint64_t va, uint32_t flags);
/* A simple GPR load from a device with a SIMD-safe fast_read (HvMmio.fast_read): 0 when completed,
   1 for the helper. Called from hv_memslow_thunk with the guest's SIMD registers live. */
int hv_mem_fast_device(HvCpu *cpu, uint64_t va, uint32_t rflags, uint32_t insn, uint64_t pc);
/* A grouped access's whole-range TLB miss: fill the page for va and say 0 when the hot range
   check (len up to 4096, table 0..2, write bit) now passes, else 1 for the dispatcher's plain block. */
int hv_tlb_group_refill(HvCpu *cpu, uint64_t va, uint32_t params);
struct HvBlock;
void hv_ijc_fill(HvCpu *cpu, struct HvBlock *b);
int hv_ijc_fill_checked(HvCpu *cpu, struct HvBlock *b); /* only if the TLB still maps it (0: not cached) */
void *hv_ijc_resolve(HvCpu *cpu, uint64_t va, uint32_t flags, int raw);
/* Another CPU's TLBI of one page: drop target's entries for it from here. 1 if
   that is enough (no page walk of target's raced it), 0 if target must do it
   itself and be waited for. Its branch cache is still target's own business. */
/* asid -1: all. 1: done; 0: raced the target's own page walk or cache fill
   (try again); -1: the target has to do it itself. */
int hv_tlbi_drop_remote_va(HvCpu *target, uint64_t va, int asid);       /* just the cached branch targets in the page */
/* The same for npages pages from va in one go (big range TLBIs; HV_RANGE_DROP sets how big). */
int hv_tlbi_drop_remote_range(HvCpu *target, uint64_t va, uint64_t npages, int asid);
void hv_ijc_drop_range(HvCpu *cpu, uint64_t va, uint64_t len, int asid);
void hv_ucode_add(HvCpu *cpu, uint64_t va); /* a user target was cached in this page (current address space) */
struct HvPageSmc; /* HvRam's per-page HV_SMC_FINE word pair (machine.h) */
void hv_tlb_protect_code(HvCpu *cpu, const uint8_t *host_page, struct HvPageSmc *word); /* a whole TLB scan */
void hv_tlb_protect_code_page(HvCpu *cpu, struct HvRam *ram, uint64_t pg); /* the same, through the page's write hints */

/* Translates for a C access of `len` bytes that stays inside one 16 KB page,
   filling the TLB when the page is ordinary RAM. Returns 0 and sets *pa, or the
   fault status code. */
uint32_t hv_mmu_access(HvCpu *cpu, uint64_t va, HvAccess acc, int el, uint64_t *pa);

/* For the dispatcher: host pointer to the guest instructions at va and how many
   can be read before the page ends. On a fault, the instruction abort is taken
   and NULL is returned. */
const uint32_t *hv_mmu_fetch(HvCpu *cpu, uint64_t va, uint64_t *pa, uint32_t *avail);

/* Measuring a kernel window (issue #2; HV_KWINDOW_SIM=1): pages it would map in and give back, and why. */
enum { HV_KW_MAPS, HV_KW_UNMAPS, HV_KW_VA_OPS, HV_KW_RANGE_OPS, HV_KW_ALL_OPS, HV_KW_ALL_LOCAL, HV_KW_ALL_PAGES, HV_KW_STATS };
extern uint64_t hv_kw_stats[HV_KW_STATS];
void hv_kw_tlbi(uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt);
uint64_t hv_kw_live(void);

#endif

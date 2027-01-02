// Stage 1 walker: granules, block sizes, TTBR0/TTBR1, TBI, permissions and
// fault codes, checked directly against hv_mmu_walk.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "anchor.h"
#include "memop.h"
#include "mmu.h"
#include "sysreg.h"

#define PT_PA 0x80000000ull
#define PT_SIZE (8u << 20) /* the tables these checks build: the walk cache's need a few roots of their own */

static uint8_t *pt;
static uint64_t pt_next;
static int failures, checks;

static uint64_t *host(uint64_t pa) {
    return (uint64_t *)(pt + (pa - PT_PA));
}

static uint64_t alloc_table(void) {
    uint64_t pa = PT_PA + pt_next;
    pt_next += 65536; /* big enough and aligned for any granule */
    memset(host(pa), 0, 65536);
    return pa;
}

/* Install a leaf for va at `leaf_level`, creating tables from the start level. */
static uint64_t *map(uint64_t root, int g, int inputsize, uint64_t va, int leaf_level, uint64_t desc,
                     uint64_t table_bits) {
    int stride = g - 3;
    int levels = (inputsize - g + stride - 1) / stride;
    uint64_t table = root;
    for (int level = 4 - levels;; level++) {
        int shift = g + stride * (3 - level);
        int idx_bits = level == 4 - levels ? inputsize - shift : stride;
        uint64_t *e = &host(table)[(va >> shift) & ((1ull << idx_bits) - 1)];
        if (level == leaf_level) {
            *e = desc;
            return e;
        }
        if (!(*e & 1)) *e = alloc_table() | 3 | table_bits;
        table = *e & 0x0000fffffffff000ull & ~((1ull << g) - 1);
    }
}

/* The descriptor of va at table level `want` (0..3), the tables map built. */
static uint64_t *desc_at(uint64_t root, int g, int inputsize, uint64_t va, int want) {
    int stride = g - 3;
    int levels = (inputsize - g + stride - 1) / stride;
    uint64_t table = root;
    for (int level = 4 - levels; level <= want; level++) {
        int shift = g + stride * (3 - level);
        int idx_bits = level == 4 - levels ? inputsize - shift : stride;
        uint64_t *e = &host(table)[(va >> shift) & ((1ull << idx_bits) - 1)];
        if (level == want) return e;
        table = *e & 0x0000fffffffff000ull & ~((1ull << g) - 1);
    }
    return NULL;
}

#define AF (1ull << 10)
#define PAGE 3ull
#define BLOCK 1ull
#define AP(x) ((uint64_t)(x) << 6)
#define PXN (1ull << 53)
#define UXN (1ull << 54)

static void expect(const char *what, HvCpu *cpu, uint64_t va, HvAccess acc, int el, uint64_t want_pa, uint32_t want_fsc) {
    HvWalk w;
    hv_mmu_walk(cpu, va, acc, el, &w);
    checks++;
    if (w.fsc != want_fsc || (!want_fsc && w.pa != want_pa)) {
        printf("  FAIL %s: va %llx -> pa %llx fsc %02x, expected pa %llx fsc %02x\n", what, (unsigned long long)va,
               (unsigned long long)w.pa, w.fsc, (unsigned long long)want_pa, want_fsc);
        failures++;
    }
}

/* A test pokes an entry directly; a flush that trusts the fill list (as the engine's does) must
   see it there too. */
static void note_fill(HvCpu *cpu, uint64_t va, int table) {
    uint32_t code = hv_tlb_code((uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), table);
    if (!((va >> 55) & 1)) { /* tlb_fill logs by the address's half, whichever table it filled */
        if (cpu->nuser_fills < HV_USER_FILLS) cpu->user_fills[cpu->nuser_fills] = code;
        if (cpu->nuser_fills <= HV_USER_FILLS) cpu->nuser_fills++;
    } else {
        if (cpu->nkernel_fills < HV_KERNEL_FILLS) cpu->kernel_fills[cpu->nkernel_fills] = code;
        if (cpu->nkernel_fills <= HV_KERNEL_FILLS) cpu->nkernel_fills++;
    }
}

int main(void) {
    static HvMachine m;
    static HvCpu cpu;
    hv_machine_init(&m, 1 << 20);
    pt = aligned_alloc(65536, PT_SIZE);
    hv_machine_add_ram(&m, PT_PA, PT_SIZE, pt, 0);
    static uint8_t zva_ram[16384] __attribute__((aligned(16384)));
    hv_machine_add_ram(&m, 0xA0000000ull, sizeof zva_ram, zva_ram, 0);
    hv_cpu_reset(&cpu, &m);

    expect("mmu off", &cpu, 0x12345678, HV_ACC_WRITE, 1, 0x12345678, 0);

    /* 16 KB granule, 48-bit TTBR0 (four levels), 39-bit TTBR1 (three levels). */
    uint64_t r0 = alloc_table(), r1 = alloc_table();
    cpu.ttbr0_el1 = r0 | 0x1234ull << 48; /* an ASID must not leak into the table address */
    cpu.ttbr1_el1 = r1;
    cpu.mair_el1 = 0x00ff;
    cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37; /* T0SZ 16, TG0 16K, T1SZ 25, TG1 16K, TBI0 */
    cpu.sctlr_el1 |= 1;

    map(r0, 14, 48, 0x100004000, 3, 0x40008000 | PAGE | AF | AP(0), 0);
    expect("16K page", &cpu, 0x100004abc, HV_ACC_READ, 1, 0x40008abc, 0);
    expect("16K page, next page unmapped", &cpu, 0x100008000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(3));
    expect("16K, no level 1 table", &cpu, 0x7f0000000000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(1));
    expect("16K, VA above T0SZ", &cpu, 0x0001000000000000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    expect("TBI0 ignores the top byte", &cpu, 0x5a00000100004010, HV_ACC_READ, 1, 0x40008010, 0);
    cpu.tcr_el1 &= ~(1ull << 37);
    expect("without TBI0 a tag faults", &cpu, 0x5a00000100004010, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 |= 1ull << 37;

    map(r0, 14, 48, 0x200000000, 2, 0x82000000 | BLOCK | AF, 0);
    expect("16K: 32 MB block", &cpu, 0x201234560, HV_ACC_WRITE, 1, 0x83234560, 0);
    map(r0, 14, 48, 0x300000000, 3, 0x40010000 | PAGE, 0);
    expect("access flag clear", &cpu, 0x300000000, HV_ACC_READ, 1, 0, HV_FSC_ACCESS(3));

    /* Permissions. */
    map(r0, 14, 48, 0x100010000, 3, 0x40010000 | PAGE | AF | AP(2), 0); /* EL1 RO */
    expect("EL1 RO: read", &cpu, 0x100010000, HV_ACC_READ, 1, 0x40010000, 0);
    expect("EL1 RO: write", &cpu, 0x100010000, HV_ACC_WRITE, 1, 0, HV_FSC_PERMISSION(3));
    expect("EL1 only: EL0 read", &cpu, 0x100004000, HV_ACC_READ, 0, 0, HV_FSC_PERMISSION(3));
    map(r0, 14, 48, 0x100014000, 3, 0x40014000 | PAGE | AF | AP(1), 0); /* EL0 and EL1 RW */
    expect("EL0 RW: EL0 write", &cpu, 0x100014000, HV_ACC_WRITE, 0, 0x40014000, 0);
    expect("EL0 RW: EL1 cannot execute", &cpu, 0x100014000, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(3));
    expect("EL0 RW: EL0 executes", &cpu, 0x100014000, HV_ACC_EXEC, 0, 0x40014000, 0);
    cpu.pstate_extra |= HV_PSTATE_PAN;
    expect("PAN: EL1 read of an EL0 page", &cpu, 0x100014000, HV_ACC_READ, 1, 0, HV_FSC_PERMISSION(3));
    expect("PAN: EL1 page unaffected", &cpu, 0x100004000, HV_ACC_READ, 1, 0x40008000, 0);
    expect("PAN: LDTR uses EL0 rights", &cpu, 0x100014000, HV_ACC_READ, 0, 0x40014000, 0);
    cpu.pstate_extra |= HV_PSTATE_UAO;
    expect("PAN+UAO: EL1 read of an EL0 page", &cpu, 0x100014000, HV_ACC_READ, 1, 0x40014000, 0);
    expect("PAN+UAO: EL1 write of an EL0 page", &cpu, 0x100014000, HV_ACC_WRITE, 1, 0x40014000, 0);
    expect("PAN+UAO: the EL1 table serves it", &cpu, 0x100004000, HV_ACC_READ, 1, 0x40008000, 0);
    cpu.pstate_extra &= ~(uint64_t)HV_PSTATE_UAO;
    expect("PAN again: EL1 read denied", &cpu, 0x100014000, HV_ACC_READ, 1, 0, HV_FSC_PERMISSION(3));
    cpu.pstate_extra &= ~(uint64_t)HV_PSTATE_PAN;
    map(r0, 14, 48, 0x100018000, 3, 0x40018000 | PAGE | AF | AP(3) | UXN, 0); /* RO both, EL0 XN */
    expect("UXN: EL0 exec", &cpu, 0x100018000, HV_ACC_EXEC, 0, 0, HV_FSC_PERMISSION(3));
    expect("UXN: EL1 exec", &cpu, 0x100018000, HV_ACC_EXEC, 1, 0x40018000, 0);
    map(r0, 14, 48, 0x10001c000, 3, 0x4001c000 | PAGE | AF | PXN, 0);
    expect("PXN: EL1 exec", &cpu, 0x10001c000, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(3));
    cpu.sctlr_el1 |= 1u << 19;
    expect("WXN: writable is not executable", &cpu, 0x100004000, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(3));
    cpu.sctlr_el1 &= ~(1ull << 19);
    expect("no WXN: executable", &cpu, 0x100004000, HV_ACC_EXEC, 1, 0x40008000, 0);

    /* APTable on a new level 1 table: bit 61 = no EL0, bit 62 = no writes. */
    map(r0, 14, 48, 0x500000000000, 3, 0x40020000 | PAGE | AF | AP(1), 1ull << 61);
    expect("APTable no-EL0", &cpu, 0x500000000000, HV_ACC_READ, 0, 0, HV_FSC_PERMISSION(3));
    map(r0, 14, 48, 0x600000000000, 3, 0x40024000 | PAGE | AF | AP(0), 1ull << 62);
    expect("APTable read-only", &cpu, 0x600000000000, HV_ACC_WRITE, 1, 0, HV_FSC_PERMISSION(3));
    expect("APTable read-only: read", &cpu, 0x600000000000, HV_ACC_READ, 1, 0x40024000, 0);

    /* TTBR1, 39-bit: starts at level 1. */
    map(r1, 14, 39, 0xffffffc012340000, 3, 0x40028000 | PAGE | AF, 0);
    expect("TTBR1 page", &cpu, 0xffffffc012343210, HV_ACC_READ, 1, 0x4002b210, 0);
    expect("TTBR1: hole between ranges", &cpu, 0xffff000012340000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 |= 1u << 23;
    expect("EPD1 disables TTBR1 walks", &cpu, 0xffffffc012343210, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(0));
    cpu.tcr_el1 &= ~(1ull << 23);

    /* The TLB only takes 16 KB or larger mappings. */
    uint64_t pa;
    hv_tlb_flush(&cpu);
    hv_mmu_access(&cpu, 0x100004000, HV_ACC_READ, 1, &pa);
    checks++;
    /* 0x40008000 is not RAM here, so nothing may be filled */
    if ((*hv_tlb_ent(&cpu, (0x100004000 >> 14) & (HV_TLB_SIZE - 1), 1)).read_tag != HV_TLB_INVALID) {
        printf("  FAIL TLB filled for non-RAM\n");
        failures++;
    }

    /* 4 KB granule, 39-bit TTBR0 (levels 1-3): pages, 2 MB and 1 GB blocks. */
    pt_next = 2 * 65536;
    uint64_t r4 = alloc_table();
    cpu.ttbr0_el1 = r4;
    cpu.tcr_el1 = 25 | 0u << 14 | 1u << 23 | 5ull << 32;
    map(r4, 12, 39, 0x12345000, 3, 0x40001000 | PAGE | AF, 0);
    expect("4K page", &cpu, 0x12345678, HV_ACC_READ, 1, 0x40001678, 0);
    map(r4, 12, 39, 0x40200000, 2, 0x80400000 | BLOCK | AF, 0);
    expect("4K: 2 MB block", &cpu, 0x40212345, HV_ACC_READ, 1, 0x80412345, 0);
    map(r4, 12, 39, 0x4000000000 - 0x40000000, 1, 0xc0000000 | BLOCK | AF, 0);
    expect("4K: 1 GB block", &cpu, 0x3fc0123456, HV_ACC_READ, 1, 0xc0123456, 0);
    hv_tlb_flush(&cpu);
    hv_mmu_access(&cpu, 0x12345678, HV_ACC_READ, 1, &pa);
    checks++;
    if ((*hv_tlb_ent(&cpu, (0x12345678 >> 14) & (HV_TLB_SIZE - 1), 1)).read_tag != HV_TLB_INVALID) {
        printf("  FAIL a 4K mapping went into the 16K TLB\n");
        failures++;
    }

    /* 64 KB granule, 42-bit TTBR0 (levels 2-3): pages and 512 MB blocks. */
    uint64_t r6 = alloc_table();
    cpu.ttbr0_el1 = r6;
    cpu.tcr_el1 = 22 | 1u << 14 | 1u << 23 | 5ull << 32;
    map(r6, 16, 42, 0x123450000, 3, 0x40050000 | PAGE | AF, 0);
    expect("64K page", &cpu, 0x12345abcd, HV_ACC_READ, 1, 0x4005abcd, 0);
    map(r6, 16, 42, 0x200000000, 2, 0x60000000 | BLOCK | AF, 0);
    expect("64K: 512 MB block", &cpu, 0x21234abcd, HV_ACC_READ, 1, 0x7234abcd, 0);
    map(r6, 16, 42, 0x300000000, 3, 0x40060000 | BLOCK | AF, 0);
    expect("block descriptor at level 3 is invalid", &cpu, 0x300000000, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(3));

    /* TLBI RVAE1IS: 6 pages of 16 KB from the base drop, the ones after stay; also for a kernel range. */
    {
        static const uint64_t bases[2] = {0x100000000ull, 0xfffffe0012340000ull};
        for (int b = 0; b < 2; b++) {
            hv_tlb_flush(&cpu);
            int table = (bases[b] >> 55) & 1 ? 1 : 0;
            for (int k = 0; k < 8; k++) {
                uint64_t va = bases[b] + ((uint64_t)k << 14);
                HvTlbEntry *t = &(*hv_tlb_ent(&cpu, (va >> 14) & (HV_TLB_SIZE - 1), table));
                t->read_tag = va - HV_TLB_ADJ;
                t->addend = 0;
            }
            cpu.el = 1;
            cpu.x[1] = 5ull << 48 | 2ull << 46 | 0ull << 44 | 2ull << 39 | ((bases[b] >> 14) & 0x1fffffffffull);
            hv_sysreg_sys(&cpu, 0xd5088221u, 0); /* tlbi rvae1is, x1 */
            for (int k = 0; k < 8; k++) {
                uint64_t va = bases[b] + ((uint64_t)k << 14);
                int dropped = (*hv_tlb_ent(&cpu, (va >> 14) & (HV_TLB_SIZE - 1), table)).read_tag == HV_TLB_INVALID;
                checks++;
                if (dropped != (k < 6)) {
                    printf("  FAIL range TLBI, base %llx page %d: %s\n", (unsigned long long)bases[b], k,
                           dropped ? "dropped" : "kept");
                    failures++;
                }
            }
        }
    }

    /* A big kernel-range TLBI drops the kernel pages in the range and keeps the rest, the processes' entries included
       (it used to flush everything). 512 pages goes page by page, 6144 pages by a scan. */
    {
        static const struct { uint32_t scale, num, pages; } ranges[2] = {{1, 7, 512}, {2, 2, 6144}};
        const uint64_t base = 0xfffffe0040000000ull;
        for (int r = 0; r < 2; r++) {
            hv_tlb_flush(&cpu);
            const int32_t ks[6] = {0, 1, (int32_t)ranges[r].pages / 2, (int32_t)ranges[r].pages - 1, (int32_t)ranges[r].pages, (int32_t)ranges[r].pages + 300};
            for (int k = 0; k < 6; k++) {
                uint64_t va = base + ((uint64_t)ks[k] << 14);
                HvTlbEntry *t = hv_tlb_ent(&cpu, (va >> 14) & (HV_TLB_SIZE - 1), 1);
                t->read_tag = va - HV_TLB_ADJ;
                t->addend = 0;
                note_fill(&cpu, va, 1);
            }
            uint64_t uva = 0x100000000ull + ((uint64_t)7000 << 14); /* a process's page, in a slot outside the range's */
            HvTlbEntry *u = hv_tlb_ent(&cpu, (uva >> 14) & (HV_TLB_SIZE - 1), 0);
            u->read_tag = uva - HV_TLB_ADJ;
            u->addend = 0;
            cpu.el = 1;
            cpu.x[1] = 0ull << 48 | 2ull << 46 | (uint64_t)ranges[r].scale << 44 | (uint64_t)ranges[r].num << 39 | ((base >> 14) & 0x1fffffffffull);
            hv_sysreg_sys(&cpu, 0xd5088221u, 0); /* tlbi rvae1is, x1 */
            for (int k = 0; k < 6; k++) {
                uint64_t va = base + ((uint64_t)ks[k] << 14);
                int dropped = hv_tlb_ent(&cpu, (va >> 14) & (HV_TLB_SIZE - 1), 1)->read_tag == HV_TLB_INVALID;
                checks++;
                if (dropped != (ks[k] < (int32_t)ranges[r].pages)) {
                    printf("  FAIL big kernel range %u pages, page %d: %s\n", ranges[r].pages, ks[k], dropped ? "dropped" : "kept");
                    failures++;
                }
            }
            checks++;
            if (hv_tlb_ent(&cpu, (uva >> 14) & (HV_TLB_SIZE - 1), 0)->read_tag == HV_TLB_INVALID) {
                printf("  FAIL big kernel range %u pages dropped a process's entry\n", ranges[r].pages);
                failures++;
            }
        }
    }

    /* Unaligned ranges can wrap the slot index or end at the top of the VA space.
       Populate each access tag alone so the test also covers execute-only pages. */
    {
        const uint64_t page = 1ull << HV_TLB_PAGE_BITS;
        const uint64_t bases[] = {0xfffffe0040000000ull - 3 * page, 0ull - 8192 * page};
        int layout = hv_tlb_tmajor;
        for (int tmajor = 0; tmajor <= 1; tmajor++) {
            hv_tlb_tmajor = tmajor;
            cpu.nkernel_fills = 0; /* the codes below are for this layout */
            for (unsigned b = 0; b < sizeof bases / sizeof *bases; b++) {
                const int offsets[] = {-1, 0, 4, 8191, 8192};
                for (unsigned k = 0; k < sizeof offsets / sizeof *offsets; k++) {
                    uint64_t va = bases[b] + offsets[k] * page;
                    uint64_t tag = (va & 0x00ffffffffffffffull) | 0xb400000000000000ull;
                    for (int table = 0; table < 3; table++) {
                        HvTlbEntry *e = hv_tlb_ent(&cpu, (va / page) & (HV_TLB_SIZE - 1), table);
                        memset(e, 0x80, sizeof *e);
                        e->addend = 0x100000;
                        if (table == 0) e->read_tag = tag - HV_TLB_ADJ;
                        if (table == 1) e->write_tag = tag - HV_TLB_ADJ;
                        if (table == 2) e->exec_tag = hv_exec_key(tag, e->addend);
                        note_fill(&cpu, va, table);
                        hv_tlb_flush_kernel_range(&cpu, bases[b] + 4096, 8192 * page - 4096);
                        int gone = e->read_tag == HV_TLB_INVALID && e->write_tag == HV_TLB_INVALID && e->exec_tag == HV_TLB_INVALID;
                        checks++;
                        if (gone != (offsets[k] >= 0 && offsets[k] < 8192)) {
                            printf("  FAIL kernel range at %llx, offset %d, table %d, layout %d\n",
                                   (unsigned long long)bases[b], offsets[k], table, tmajor);
                            failures++;
                        }
                    }
                }
            }
        }
        hv_tlb_tmajor = layout;
    }

    /* A TLBI by VA and ASID forgets the indirect-branch cache entries of that page
       for that address space, and nothing else. Entries are filled the way the dispatcher does it. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        cpu.ttbr0_el1 = 7ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t salt = cpu.ijc_salt[0];
        static const uint64_t vas[3] = {0x100004010ull, 0x100007ffcull, 0x100008010ull}; /* page P twice, then page Q */
        uint64_t *ents[3];
        static HvBlock fake[3];
        for (int i = 0; i < 3; i++) {
            fake[i] = (HvBlock){.va = vas[i], .flags = 0, .code = (uint32_t *)(uintptr_t)0x1234};
            hv_ijc_fill(&cpu, &fake[i]);
            ents[i] = hv_ijc_set_ptr(m.percpu[0].ijc, vas[i] ^ salt);
        }
        hv_tlb_flush_va_asid(&cpu, 0x100004000ull, 7);
        int want[3] = {0, 0, 1};
        for (int i = 0; i < 3; i++) {
            checks++;
            if ((ents[i][0] != 0) != want[i]) {
                printf("  FAIL branch cache after TLBI of page P: entry %d %s\n", i, ents[i][0] ? "kept" : "dropped");
                failures++;
            }
        }
        /* Another address space's TLBI of page Q leaves this one's entry alone. */
        hv_tlb_flush_va_asid(&cpu, 0x100008000ull, 9);
        checks++;
        if (!ents[2][0]) {
            printf("  FAIL another ASID's TLBI dropped our entry\n");
            failures++;
        }
        hv_tlb_flush_va_asid(&cpu, 0x100008000ull, -1); /* all address spaces */
        checks++;
        uint64_t now = vas[2] ^ cpu.ijc_salt[0]; /* what a lookup would compare against now */
        if (hv_ijc_set_ptr(m.percpu[0].ijc, now)[0] == now) {
            printf("  FAIL an all-ASID TLBI kept the entry\n");
            failures++;
        }
    }

    /* The indirect-branch cache has eight ways a set: targets hashing to one set stay cached
       until a ninth arrives, a fill of a cached target moves it back to way 0 without losing
       another, and a kernel high-VA target (top 16 bits 0xffff) fills and is found the same. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        cpu.ttbr0_el1 = 7ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t salt = cpu.ijc_salt[0];
        const uint64_t deltas[3] = {(1ull << 19) | (1ull << 3), (1ull << 20) | (1ull << 4),
                                    (1ull << 21) | (1ull << 5)};
        static uint64_t vas[9];
        static HvBlock fake[9];
        for (int k = 0; k < 8; k++) {
            uint64_t a = 0x100000000ull;
            for (int b = 0; b < 3; b++)
                if ((k >> b) & 1) a ^= deltas[b];
            vas[k] = a;
            fake[k] = (HvBlock){.va = a, .flags = 0, .code = (uint32_t *)(uintptr_t)(0x1000 + k * 0x10)};
        }
        /* The first eight share one set (their hash terms cancel); bit 17 of a VA only reaches
           hash bits outside the 15-bit set index, so this ninth does too. */
        uint64_t want_set = hv_ijc_set(vas[0] ^ salt);
        int same = 1;
        for (int k = 0; k < 8; k++)
            if (hv_ijc_set(vas[k] ^ salt) != want_set) same = 0;
        vas[8] = 0x100020000ull;
        fake[8] = (HvBlock){.va = vas[8], .flags = 0, .code = (uint32_t *)(uintptr_t)0x1080};
        if (hv_ijc_set(vas[8] ^ salt) != want_set) same = 0;
        checks++;
        if (!same) printf("  FAIL ibc ways: test targets do not collide\n"), failures++;
        uint64_t *tab = m.percpu[0].ijc;
        uint64_t *set = hv_ijc_set_ptr(tab, vas[0] ^ salt);
        for (int k = 0; k < 8; k++) hv_ijc_fill(&cpu, &fake[k]);
        int all = 1;
        for (int k = 0; k < 8; k++) all &= hv_ijc_lookup(tab, vas[k] ^ salt) != NULL;
        checks++;
        if (!all || set[2 * (HV_IJC_WAYS - 1)] != (vas[0] ^ salt)) {
            printf("  FAIL ibc ways: 8 colliding targets not all kept (all %d, oldest %llx)\n", all,
                   (unsigned long long)set[2 * (HV_IJC_WAYS - 1)]);
            failures++;
        }
        hv_ijc_fill(&cpu, &fake[3]); /* refresh an entry: moves to way 0, keeps the others */
        all = hv_ijc_lookup(tab, vas[3] ^ salt) == set && set[0] == (vas[3] ^ salt);
        for (int k = 0; k < 8; k++) all &= hv_ijc_lookup(tab, vas[k] ^ salt) != NULL;
        checks++;
        if (!all) printf("  FAIL ibc ways: refilling a cached target lost another\n"), failures++;
        hv_ijc_fill(&cpu, &fake[8]); /* a ninth target drops one */
        int n = 0;
        for (int w = 0; w < HV_IJC_WAYS; w++) n += set[2 * w] != 0;
        all = hv_ijc_lookup(tab, vas[8] ^ salt) != NULL && n == HV_IJC_WAYS;
        checks++;
        if (!all) printf("  FAIL ibc ways: ninth target or way count wrong (%d ways)\n", n), failures++;
        HvBlock kb = {.va = 0xfffffe0010004010ull, .flags = HV_BLOCK_EL1, .code = (uint32_t *)(uintptr_t)0x5678};
        hv_ijc_fill(&cpu, &kb);
        uint64_t *tab1 = m.percpu[0].ijc + (size_t)(HV_BLOCK_EL1 & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
        uint64_t ktag = kb.va ^ cpu.ijc_salt[1];
        checks++;
        if (hv_ijc_set_ptr(tab1, ktag)[0] != ktag || hv_ijc_lookup(tab1, ktag) == NULL) {
            printf("  FAIL ibc ways: kernel high-VA target not cached and found\n");
            failures++;
        }
    }

    /* A big range TLBI (128 MB) of one address space: only the cached targets in it go, found through the 32 MB chunks
       that hold any; the address space keeps its id (and so its other targets). */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        cpu.ttbr0_el1 = 7ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t salt = cpu.ijc_salt[0];
        uint16_t cid = cpu.asid_cid[7];
        static const uint64_t vas[2] = {0x203004010ull, 0x210000020ull}; /* in the range (its 3rd chunk), past it */
        uint64_t *ents[2];
        static HvBlock fake[2];
        for (int i = 0; i < 2; i++) {
            fake[i] = (HvBlock){.va = vas[i], .flags = 0, .code = (uint32_t *)(uintptr_t)0x1234};
            hv_ijc_fill(&cpu, &fake[i]);
            ents[i] = hv_ijc_set_ptr(m.percpu[0].ijc, vas[i] ^ salt);
        }
        hv_ijc_drop_range(&cpu, 0x200000000ull, 128ull << 20, 7);
        checks += 3;
        if (ents[0][0] == (vas[0] ^ salt)) printf("  FAIL big range kept a target in it\n"), failures++;
        if (ents[1][0] != (vas[1] ^ salt)) printf("  FAIL big range dropped a target past it\n"), failures++;
        if (cpu.asid_cid[7] != cid) printf("  FAIL big range dropped the whole address space\n"), failures++;
    }

    /* An all-ASID TLBI of one page, and of a big range, drops the targets in each live address space's
       cached code pages only: every space keeps its id, and the pages and address spaces outside the
       TLBI keep their targets (xnu's VAALE1IS/VAAE1IS name nearly every single-page unmap). */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        uint64_t ra = alloc_table(), rb = alloc_table();
        static const uint64_t vas[3] = {0x200004010ull, 0x200008010ull, 0x200004020ull}; /* page P, page Q, P again */
        static HvBlock fake[3];
        cpu.ttbr0_el1 = ra | 0x31ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sa = cpu.ijc_salt[0], cida = cpu.asid_cid[0x31];
        for (int i = 0; i < 2; i++) { /* P and Q in space A */
            fake[i] = (HvBlock){.va = vas[i], .flags = 0, .code = (uint32_t *)(uintptr_t)(0x1234 + i)};
            hv_ijc_fill(&cpu, &fake[i]);
        }
        cpu.ttbr0_el1 = rb | 0x32ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sb = cpu.ijc_salt[0], cidb = cpu.asid_cid[0x32];
        fake[2] = (HvBlock){.va = vas[2], .flags = 0, .code = (uint32_t *)(uintptr_t)0x1238};
        hv_ijc_fill(&cpu, &fake[2]); /* P in space B */
        uint64_t *tab = m.percpu[0].ijc;
        hv_ijc_drop_va(&cpu, 0x200004010ull, -1);
        checks += 5;
        if (hv_ijc_lookup(tab, vas[0] ^ sa)) printf("  FAIL all-ASID page TLBI kept space A's target in the page\n"), failures++;
        if (hv_ijc_lookup(tab, vas[1] ^ sa) == NULL) printf("  FAIL all-ASID page TLBI dropped space A's target in another page\n"), failures++;
        if (hv_ijc_lookup(tab, vas[2] ^ sb)) printf("  FAIL all-ASID page TLBI kept space B's target in the page\n"), failures++;
        if (cpu.asid_cid[0x31] != cida || cpu.asid_cid[0x32] != cidb) printf("  FAIL all-ASID page TLBI gave the spaces new ids\n"), failures++;
        if (cpu.ijc_salt[0] != sb) printf("  FAIL all-ASID page TLBI started the user half over\n"), failures++;

        /* A big all-ASID range: both spaces lose what is in it, and keep what is past it. */
        uint64_t rin = 0x204000010ull, rout = 0x210000020ull; /* 0x200000000 + 64 MB, and past 128 MB */
        HvBlock ba = {.va = rin, .flags = 0, .code = (uint32_t *)(uintptr_t)0x2000};
        HvBlock bb = {.va = rin + 0x8000, .flags = 0, .code = (uint32_t *)(uintptr_t)0x2010};
        HvBlock ca = {.va = rout, .flags = 0, .code = (uint32_t *)(uintptr_t)0x2020};
        hv_ijc_fill(&cpu, &ba); /* B: in the range */
        cpu.ttbr0_el1 = ra | 0x31ull << 48;
        hv_ijc_switch(&cpu);
        sa = cpu.ijc_salt[0];
        hv_ijc_fill(&cpu, &bb); /* A: in the range */
        hv_ijc_fill(&cpu, &ca); /* A: past it */
        hv_ijc_drop_range(&cpu, 0x200000000ull, 128ull << 20, -1);
        checks += 5;
        if (hv_ijc_lookup(tab, bb.va ^ sa)) printf("  FAIL all-ASID range kept space A's target in it\n"), failures++;
        if (hv_ijc_lookup(tab, ca.va ^ sa) == NULL) printf("  FAIL all-ASID range dropped space A's target past it\n"), failures++;
        if (hv_ijc_lookup(tab, ba.va ^ sb)) printf("  FAIL all-ASID range kept space B's target in it\n"), failures++;
        if (cpu.asid_cid[0x31] != cida || cpu.asid_cid[0x32] != cidb) printf("  FAIL all-ASID range gave the spaces new ids\n"), failures++;
        if (cpu.ijc_salt[0] != sa) printf("  FAIL all-ASID range started the user half over\n"), failures++;
    }

    /* EL1 at a low VA (iBootStage1/2 run at 0x700...): the branch cache keeps its entries in the EL1 tables under
       the kernel salt, even though bit 55 of the VA is clear; resolving, dropping by VA, by range and on a code
       change all take that half too. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        cpu.ttbr0_el1 = 7ull << 48;
        hv_ijc_switch(&cpu);
        const uint64_t va = 0x100004010ull; /* low VA, bit 55 clear, EL1 flags */
        uint64_t salt = cpu.ijc_salt[1];
        uint64_t *tab1 = m.percpu[0].ijc + (size_t)(HV_BLOCK_EL1 & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8);
        uint64_t *ent1 = hv_ijc_set_ptr(tab1, va ^ salt);
        HvBlock fake = {.va = va, .flags = HV_BLOCK_EL1, .code = (uint32_t *)(uintptr_t)0x1234};
        hv_ijc_fill(&cpu, &fake);
        checks++;
        if (ent1[0] != (va ^ salt) || !m.percpu[0].low_el1) {
            printf("  FAIL low-VA EL1 block was not cached in the EL1 half\n");
            failures++;
        }
        hv_tlb_flush_va_asid(&cpu, 0x100004000ull, 7);
        checks++;
        if (ent1[0] != 0) {
            printf("  FAIL a TLBI by VA kept a low-VA EL1 branch target\n");
            failures++;
        }
        hv_ijc_fill(&cpu, &fake);
        hv_ijc_drop_range(&cpu, 0x100004000ull, 0x4000, 7);
        checks++;
        if (ent1[0] != 0) {
            printf("  FAIL a TLBI by range kept a low-VA EL1 branch target\n");
            failures++;
        }
        hv_ijc_fill(&cpu, &fake);
        hv_ijc_drop_code_page(&cpu, 0x100004000ull | 2);
        checks++;
        if (ent1[0] != 0) {
            printf("  FAIL a code change kept a low-VA EL1 branch target\n");
            failures++;
        }

        /* And resolving a low-VA EL1 target caches it in that half (the old VA-bit-55 EL check refused it). */
        hv_cpu_reset(&cpu, &m);
        uint64_t r0 = alloc_table();
        cpu.ttbr0_el1 = r0 | 0x1full << 48;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        const uint64_t rva = 0x400000000ull, rpa = 0xA0000000ull;
        map(r0, 14, 48, rva, 3, rpa | PAGE | AF | AP(0), 0);
        HvRam *zram = hv_ram_lookup(&m, rpa);
        uint32_t zpg = (uint32_t)((rpa - zram->pa) >> HV_TLB_PAGE_BITS);
        uint32_t gen = __atomic_load_n(&zram->page_gen[zpg], __ATOMIC_ACQUIRE);
        HvBlock *b = &m.blocks[0];
        uint32_t h = hv_block_hash(rva, rpa, HV_BLOCK_EL1);
        HvBlock *saved = m.hash[h];
        *b = (HvBlock){.va = rva, .pa = rpa, .code = m.jit.base + 16, .ram = zram, .gen = gen, .flags = HV_BLOCK_EL1, .ninsns = 1};
        b->next = saved;
        m.hash[h] = b;
        void *code = hv_ijc_resolve(&cpu, rva, HV_BLOCK_EL1, 0);
        uint64_t rsalt = cpu.ijc_salt[1];
        uint64_t *rent = hv_ijc_set_ptr(m.percpu[0].ijc + (size_t)(HV_BLOCK_EL1 & (HV_IJC_TABLES - 1)) * (HV_IJC_TABLE_BYTES / 8),
                                        rva ^ rsalt);
        checks += 2;
        if (code != b->code) {
            printf("  FAIL low-VA EL1 target did not resolve from the branch cache lookup\n");
            failures++;
        }
        if (rent[0] != (rva ^ rsalt)) {
            printf("  FAIL resolved low-VA EL1 target was not filled into the EL1 half\n");
            failures++;
        }
        /* An eviction unlinks the block from the hash and bumps the front-cache epoch (the chunk
           memory is handed out again). The slot just filled must then resolve nothing, not the
           dropped block's code. */
        m.hash[h] = saved;
        m.percpu[0].jc_epoch++;
        void *gone = hv_ijc_resolve(&cpu, rva, HV_BLOCK_EL1, 0);
        checks++;
        if (gone) {
            printf("  FAIL a front-cache slot from before an eviction resolved a dropped block\n");
            failures++;
        }
    }

    /* A code change drops the cached branch targets into its page (HV_IJC_PAGES): noted under one VA page when they
       were cached, just that page's; noted under none, none (only the return predictions); under several, all. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        cpu.ttbr0_el1 = 7ull << 48;
        hv_ijc_switch(&cpu);
        HvCpu *self = hv_self;
        hv_self = &cpu;
        int knob = hv_knob[HV_K_IJCPAGES];
        hv_knob[HV_K_IJCPAGES] = 1;
        HvRam *r = &m.ram[0];
        const uint64_t P = 0x100004000ull, Q = 0x100008000ull;
        static HvBlock fb[2];
        struct { uint64_t note; int p_kept, q_kept; const char *what; } cases[] = {
            {P | 2, 0, 1, "noted at P"}, {0, 1, 1, "noted nowhere"}, {~0ull, 0, 0, "noted at several"}};
        for (int c = 0; c < 3; c++) {
            uint64_t salt = cpu.ijc_salt[0];
            uint64_t *ents[2];
            for (int i = 0; i < 2; i++) {
                fb[i] = (HvBlock){.va = (i ? Q + 0x20 : P + 0x10), .flags = 0, .code = (uint32_t *)(uintptr_t)0x1234};
                hv_ijc_fill(&cpu, &fb[i]);
                ents[i] = hv_ijc_set_ptr(m.percpu[0].ijc, fb[i].va ^ salt);
            }
            r->code_pages[10] = 1;
            r->ijc_va[10] = cases[c].note;
            hv_invalidate_code(&m, r->pa + (10ull << 14));
            for (int i = 0; i < 2; i++) {
                int kept = ents[i][0] == (fb[i].va ^ salt) && cpu.ijc_salt[0] == salt;
                checks++;
                if (kept != (i ? cases[c].q_kept : cases[c].p_kept)) {
                    printf("  FAIL code change %s: the target in %s %s\n", cases[c].what, i ? "Q" : "P", kept ? "kept" : "dropped");
                    failures++;
                }
            }
            checks++;
            if (r->ijc_va[10] != 0) printf("  FAIL code change left the page's note\n"), failures++;
        }
        hv_knob[HV_K_IJCPAGES] = knob;
        hv_self = self;
    }

    /* User return-table salts belong to the address space: a switch keeps each space's returns
       (the salt's top 16 bits are the ASID's cid), switching back restores the same salt, and a
       page or range flush of one address space bumps only that space's generation; the current
       process's salt is untouched until the next switch to it. An ASID drop gives the space a
       fresh id. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 0;
        uint64_t ra = alloc_table(), rb = alloc_table();
        cpu.ttbr0_el1 = ra | 0x31ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sa = cpu.ret_salt[0], ca = cpu.asid_cid[0x31];
        checks++;
        if (ca == 0 || (sa >> 48) != ca) printf("  FAIL return salt: not tied to the ASID's id\n"), failures++;
        uint64_t ks = cpu.ret_salt[1];
        cpu.ttbr0_el1 = rb | 0x32ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sb = cpu.ret_salt[0];
        checks += 2;
        if ((sb >> 48) == (sa >> 48)) printf("  FAIL return salt: two processes share an id\n"), failures++;
        if (cpu.ret_salt[1] != ks) printf("  FAIL return salt: a user switch moved the kernel salt\n"), failures++;
        cpu.ttbr0_el1 = ra | 0x31ull << 48;
        hv_ijc_switch(&cpu);
        checks++;
        if (cpu.ret_salt[0] != sa) printf("  FAIL return salt: switching back lost the process's entries\n"), failures++;
        hv_ijc_drop_range(&cpu, 0x200000000ull, 128ull << 20, 0x32); /* a range in a non-current space */
        checks++;
        if (cpu.ret_salt[0] != sa) printf("  FAIL return salt: a non-current range flush moved the current process's salt\n"), failures++;
        cpu.ttbr0_el1 = rb | 0x32ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sg = cpu.ret_salt[0];
        checks += 2;
        if ((sg >> 48) != (sb >> 48) || ((sg >> 32) & 0xffff) == ((sb >> 32) & 0xffff))
            printf("  FAIL return salt: a range flush did not bump the space's generation\n"), failures++;
        cpu.ttbr0_el1 = ra | 0x31ull << 48;
        hv_ijc_switch(&cpu);
        hv_ijc_drop_va(&cpu, 0x200000010ull, 0x32); /* a page in a non-current space */
        checks++;
        if (cpu.ret_salt[0] != sa) printf("  FAIL return salt: a non-current page flush moved the current process's salt\n"), failures++;
        cpu.ttbr0_el1 = rb | 0x32ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sp = cpu.ret_salt[0];
        checks += 2;
        if ((sp >> 48) != (sb >> 48) || ((sp >> 32) & 0xffff) == ((sg >> 32) & 0xffff))
            printf("  FAIL return salt: a page flush did not bump the space's generation\n"), failures++;
        cpu.ttbr0_el1 = ra | 0x31ull << 48;
        hv_ijc_switch(&cpu);
        checks++;
        if (cpu.ret_salt[0] != sa) printf("  FAIL return salt: switch restored a flushed generation\n"), failures++;
        uint64_t sr = cpu.ret_salt[0];
        hv_tlb_flush_va_range(&cpu, 0x200000000ull, 64ull << 14, 0x31); /* 64 pages: one bump, not 64 */
        uint64_t sr2 = cpu.ret_salt[0];
        checks += 2;
        if ((sr2 >> 48) != (sr >> 48) || ((sr2 >> 32) & 0xffff) != (((sr >> 32) & 0xffff) + 1))
            printf("  FAIL return salt: a 64-page range did not bump the generation exactly once\n"), failures++;
        hv_ijc_drop_va(&cpu, 0x200000010ull, -1); /* every address space: one global generation */
        uint64_t sg2 = cpu.ret_salt[0];
        checks += 2;
        if ((sg2 >> 48) != (sa >> 48) || (sg2 >> 32) != (sr2 >> 32) || (uint32_t)sg2 == (uint32_t)sr2)
            printf("  FAIL return salt: an all-address-space page flush did not bump the global generation alone\n"), failures++;
        hv_ijc_drop_asid(&cpu, 0x31);
        checks++;
        if (cpu.ret_salt[0] == sg2 || !(cpu.ret_salt[0] >> 48)) printf("  FAIL return salt: ASID drop kept the old salt\n"), failures++;
        cpu.ttbr0_el1 = rb | 0x32ull << 48;
        hv_ijc_switch(&cpu);
        uint64_t sb2 = cpu.ret_salt[0];
        checks += 2;
        if ((sb2 >> 32) != (sp >> 32) || (uint32_t)sb2 != (uint32_t)sg2)
            printf("  FAIL return salt: switching back after an all-address-space drop kept the old global generation\n"), failures++;
    }

    /* An all-address-space drop from another CPU's thread bumps one global generation for the
       target, whatever number of process ids it has given out (it used to walk them all, and
       past 8192 left the drop to the target as a posted TLBI). */
    {
        static HvCpu cpu8;
        hv_cpu_reset_index(&cpu8, &m, 1);
        uint64_t r = alloc_table();
        cpu8.ttbr0_el1 = r | 0x21ull << 48;
        cpu8.tcr_el1 = 16 | 2u << 14 | 5ull << 32;
        hv_ijc_switch(&cpu8);
        uint64_t s0 = cpu8.ret_salt[0];
        cpu8.next_cid = 0xffff;
        checks++;
        if (hv_tlbi_drop_remote_va(&cpu8, 0x800000000ull, -1) != 1)
            printf("  FAIL remote all-ASID drop past 8192 ids was left to the target\n"), failures++;
        checks += 2;
        uint64_t s1 = cpu8.ret_salt[0];
        if ((s1 >> 48) != (s0 >> 48) || (s1 >> 32) != (s0 >> 32) || (uint32_t)s1 == (uint32_t)s0)
            printf("  FAIL remote all-ASID drop did not bump the global generation in place\n"), failures++;
    }

    /* A user mapping's translation anchor: the descent from a block's page finds the bottom of
       the contiguous readable run it executes in (an image's text sits on its PAGEZERO hole, so
       the run's base is the text's first page), the registry answers for the whole extent
       afterwards, and a run the descent cannot finish is remembered so it is not walked for
       again. The kernel rule still answers kernel blocks. */
    {
        hv_cpu_reset(&cpu, &m);
        cpu.tcr_el1 = 16 | 2u << 14 | 5ull << 32;      /* T0SZ 16, TG0 16K, IPS 48 bits */
        cpu.sctlr_el1 |= 1;
        uint64_t r = alloc_table();
        cpu.ttbr0_el1 = r | 0x40ull << 48;
        hv_ijc_switch(&cpu);
        /* Two runs: one with a hole below (an image's text on its PAGEZERO), one mapped
           contiguously below itself further than the descent's step cap (the descent gives up,
           remembers the range, and a later block there does not walk again). */
        const uint64_t image_text = 0x0000001000000000ull;
        const uint64_t deep_top = 0x000000100000000ull;   /* 256 MB, mapped 24 pages below itself */
        setenv("HV_ANCHOR_WALK_STEPS", "8", 1);           /* the cap the descent reads on its first use */
        uint64_t pa = 0xA0000000ull;
        map(r, 14, 48, image_text, 3, pa | PAGE | AF | AP(1), 0);
        map(r, 14, 48, image_text + (1ull << 14), 3, (pa + 0x4000) | PAGE | AF | AP(1), 0);
        for (int i = 0; i < 24; i++)
            map(r, 14, 48, deep_top - (uint64_t)i * (1ull << 14), 3,
                (pa + 0x80000 + (uint64_t)i * 0x4000) | PAGE | AF | AP(1), 0);
        /* A block at the image's text: the descent stops at the hole below it. */
        uint64_t a1 = hv_anchor_for_block(&cpu, image_text, 1);
        checks++;
        if (a1 != image_text) printf("  FAIL anchor: image anchor %llx, expected %llx\n",
                                     (unsigned long long)a1, (unsigned long long)image_text), failures++;
        checks++;
        if (hv_map_anchor_lookup(&m, image_text + 0x4000, 1) != 0)
            printf("  FAIL anchor: the extent covered a page no descent had confirmed\n"), failures++;
        /* A block there walks down to the known base, and the extent grows over what it walked. */
        checks++;
        if (hv_anchor_for_block(&cpu, image_text + 0x4000, 1) != a1)
            printf("  FAIL anchor: a block beside the extent did not find the same base\n"), failures++;
        checks++;
        if (hv_map_anchor_lookup(&m, image_text + 0x4000, 1) != a1)
            printf("  FAIL anchor: the extent did not grow over the block's page\n"), failures++;
        /* The long run: the descent walks past its cap and publishes a no-anchor range. */
        checks++;
        if (hv_anchor_for_block(&cpu, deep_top, 1) != 0)
            printf("  FAIL anchor: a run past the descent's cap got an anchor\n"), failures++;
        checks++;
        if (hv_anchor_for_block(&cpu, deep_top - 4 * (1ull << 14), 1) != 0)
            printf("  FAIL anchor: the capped run was walked for again\n"), failures++;
        unsetenv("HV_ANCHOR_WALK_STEPS");
        /* Kernel blocks keep the text anchor's rule, whatever their mapping; an EL1 block at a
           user VA is never anchored to a user mapping's extent. */
        checks++;
        if (hv_map_anchor_lookup(&m, image_text, 0) != 0)
            printf("  FAIL anchor: an EL1 block took a user mapping's extent\n"), failures++;
        m.text_anchor = 0xfffffe0000000000ull;
        checks++;
        if (hv_anchor_for_block(&cpu, 0xfffffe0001000000ull, 0) != m.text_anchor)
            printf("  FAIL anchor: a kernel block lost the text anchor\n"), failures++;
        checks++;
        if (hv_anchor_for_block(&cpu, image_text, 1) != a1)
            printf("  FAIL anchor: the kernel anchor shadowed a user mapping\n"), failures++;
        m.text_anchor = 0;
        /* The registry holds more than the first 24 mappings of a boot: the 2026-12-28 log filled
           that first table with early tiny segments and left the shared cache and every desktop
           mapping unanchored. */
        const uint64_t many = 0x0000002000000000ull;
        for (int i = 0; i < 26; i++) {
            uint64_t b = many + (uint64_t)i * 0x8000;
            map(r, 14, 48, b, 3, (pa + 0x100000 + (uint64_t)i * 0x4000) | PAGE | AF | AP(1), 0);
            checks++;
            if (hv_anchor_for_block(&cpu, b, 1) != b)
                printf("  FAIL anchor: mapping %d did not anchor\n", i), failures++;
        }
        uint64_t last = many + 25ull * 0x8000;
        checks++;
        if (hv_map_anchor_lookup(&m, last + 0x1000, 1) != last)
            printf("  FAIL anchor: a mapping past the old 24-slot registry is not found\n"), failures++;
        /* A page whose access flag xnu cleared is still part of the run: the descent steps over it,
           and finds the dyld_v1 magic on an aged page too, so the shared cache is pinned. The
           2026-12-28 Sequoia log filled all 2048 slots with one-page anchors and pinned none. */
        const uint64_t shared = 0x0000003000000000ull;
        memcpy(zva_ram, "dyld_v1", 7);
        map(r, 14, 48, shared, 3, 0xA0000000ull | PAGE | AP(1), 0);
        map(r, 14, 48, shared + (1ull << 14), 3, 0xB0000000ull | PAGE | AP(1), 0);
        map(r, 14, 48, shared + 2 * (1ull << 14), 3, 0xB0004000ull | PAGE | AF | AP(1), 0);
        uint64_t top_shared = shared + 2 * (1ull << 14);
        checks++;
        if (hv_anchor_for_block(&cpu, top_shared, 1) != shared)
            printf("  FAIL anchor: an access-flag-clear page split the shared cache run\n"), failures++;
        checks++;
        if (!hv_anchor_pinned(&m, top_shared))
            printf("  FAIL anchor: the shared cache header on an access-flag-clear page was not pinned\n"), failures++;
        /* The dyld shared cache's pages fault in lazily on Sequoia: the tables between a block's
           page and the dyld_v1 header are holes, so the descent steps over them inside the
           shared region and pins the header's extent -- the 2026-12-28 log's shared anchors
           were all one page and none pinned. */
        const uint64_t sh_base = 0x180008000ull;   /* two pages above the shared window's bottom */
        const uint64_t sh_perm = sh_base + 2 * (1ull << 14); /* present, but not readable at EL0 */
        const uint64_t sh_top = sh_base + 3 * (1ull << 14);
        map(r, 14, 48, sh_base, 3, 0xA0000000ull | PAGE | AP(1), 0); /* AF clear, carries dyld_v1 */
        map(r, 14, 48, sh_perm, 3, 0xB0000000ull | PAGE | AF | AP(2), 0);
        map(r, 14, 48, sh_top, 3, 0xB0004000ull | PAGE | AF | AP(1), 0);
        checks++;
        if (hv_anchor_for_block(&cpu, sh_top, 1) != sh_base)
            printf("  FAIL anchor: the descent did not cross lazy pages to the shared cache header\n"), failures++;
        checks++;
        if (!hv_anchor_pinned(&m, sh_top))
            printf("  FAIL anchor: the lazily mapped shared cache extent was not pinned\n"), failures++;
        /* A block above the extent walks through the holes to it and grows it. */
        const uint64_t sh_above = sh_base + 5 * (1ull << 14);
        map(r, 14, 48, sh_above, 3, 0xB0008000ull | PAGE | AF | AP(1), 0);
        checks++;
        if (hv_anchor_for_block(&cpu, sh_above, 1) != sh_base)
            printf("  FAIL anchor: a block above the shared cache extent lost its base\n"), failures++;
        checks++;
        if (!hv_anchor_pinned(&m, sh_above) || hv_map_anchor_lookup(&m, sh_above + 0x1000, 1) != sh_base)
            printf("  FAIL anchor: the shared cache extent did not grow and stay pinned\n"), failures++;
    }

    /* A code change unchains the exits from other pages chained into its page, and only those: each page's are a list
       (HvRam.xhead through slot_xnext), as chain() in dispatch.c makes it. */
    {
        HvRam *r = &m.ram[0];
        uint32_t base = m.nslots + 16, pages[4] = {10, 11, 10, 10}, n0 = m.nxchained;
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t idx = base + i, pg = pages[i];
            m.slots[idx] = 0x1000 + i;
            m.slot_site[idx] = 0;
            m.slot_xpa[idx] = hv_xpa_enc(&m, r, pg);
            m.slot_xnext[idx] = r->xhead[pg];
            r->xhead[pg] = idx + 1;
            m.nxchained++;
        }
        r->code_pages[10] = 1;
        hv_invalidate_code(&m, r->pa + (10ull << 14) + 0x40);
        for (uint32_t i = 0; i < 4; i++) {
            int gone = m.slots[base + i] == 0 && m.slot_xpa[base + i] == 0;
            checks++;
            if (gone != (pages[i] == 10)) printf("  FAIL code change %s an exit chained into page %u\n", gone ? "unchained" : "kept", pages[i]), failures++;
        }
        checks += 3;
        if (r->xhead[10]) printf("  FAIL the changed page's list is not empty\n"), failures++;
        if (r->xhead[11] != base + 2) printf("  FAIL the other page's list changed\n"), failures++;
        if (m.nxchained != n0 + 1) printf("  FAIL chained count %u, want %u\n", m.nxchained, n0 + 1), failures++;
        r->code_pages[11] = 1;
        hv_invalidate_code(&m, r->pa + (11ull << 14));
        checks++;
        if (m.slots[base + 1] || r->xhead[11] || m.nxchained != n0) printf("  FAIL the second page's exit stayed chained\n"), failures++;
    }

    /* DC ZVA on a page that carries translated code: the first block drops the
       page's code, which clears code_pages and leaves a valid write tag for the
       rest of the zeroing (the inline DC ZVA checks that tag). */
    {
        hv_cpu_reset(&cpu, &m);
        uint64_t r = alloc_table();
        cpu.ttbr0_el1 = r | 0x1aull << 48;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        const uint64_t va = 0x300000000ull;
        map(r, 14, 48, va, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        HvRam *ram = hv_ram_lookup(&m, 0xA0000000ull);
        uint8_t *page = ram->host + (0xA0000000ull - ram->pa);
        memset(page, 0xa5, 16384);
        uint64_t pa = 0;
        checks++;
        if (hv_mmu_access(&cpu, va, HV_ACC_WRITE, 1, &pa) || pa != 0xA0000000ull)
            printf("  FAIL DC ZVA: page did not fill (%llx)\n", (unsigned long long)pa), failures++;
        __atomic_store_n(&ram->code_pages[0], 1, __ATOMIC_SEQ_CST);
        ram->smc[0].mask = ~0ull;
        hv_tlb_protect_code_page(&cpu, ram, 0);
        HvTlbEntry *e = hv_tlb_ent(&cpu, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), hv_tlb_table(&cpu, 1));
        checks++;
        if (e->write_tag != HV_TLB_WRITE_CODE) printf("  FAIL DC ZVA: code page did not get the write sentinel\n"), failures++;
        cpu.x[0] = va + 0x83;
        checks++;
        if (hv_sysreg_sys(&cpu, 0xd50b7420u, 0) != 0) printf("  FAIL DC ZVA: took a fault\n"), failures++;
        checks += 4;
        if (ram->code_pages[0]) printf("  FAIL DC ZVA: page stayed marked as code\n"), failures++;
        if (ram->smc[0].mask) printf("  FAIL DC ZVA: page's code mask stayed set\n"), failures++;
        if (e->write_tag != va - HV_TLB_ADJ)
            printf("  FAIL DC ZVA: write tag was not refilled (%llx)\n", (unsigned long long)e->write_tag), failures++;
        int block_ok = 1;
        for (int i = 0; i < 16384; i++) {
            uint8_t want = i >= 0x80 && i < 0xc0 ? 0 : 0xa5;
            if (page[i] != want) { block_ok = 0; break; }
        }
        if (!block_ok) printf("  FAIL DC ZVA: wrong bytes zeroed\n"), failures++;
    }

    /* A writable code page keeps its mapping in the TLB as a code-page sentinel: the inline check cannot
       use the tag, but C paths need no walk while the page still carries code; clearing the page's code
       makes the next access refill an ordinary write tag. */
    {
        hv_cpu_reset(&cpu, &m);
        uint64_t r = alloc_table();
        cpu.ttbr0_el1 = r | 0x1bull << 48;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        const uint64_t va = 0x310000000ull;
        map(r, 14, 48, va, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        HvRam *ram = hv_ram_lookup(&m, 0xA0000000ull);
        uint64_t pa = 0;
        HvTlbEntry *e = hv_tlb_ent(&cpu, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
        checks++;
        if (hv_mmu_access(&cpu, va + 0x40, HV_ACC_WRITE, 1, &pa) != 0 || pa != 0xA0000000ull + 0x40)
            printf("  FAIL sentinel: first write did not fill (%llx)\n", (unsigned long long)pa), failures++;
        checks++;
        if (e->write_tag != va - HV_TLB_ADJ) printf("  FAIL sentinel: ordinary page did not get a write tag\n"), failures++;
        ram->code_pages[0] = 1;
        hv_tlb_protect_code_page(&cpu, ram, 0);
        checks++;
        if (e->write_tag != HV_TLB_WRITE_CODE) printf("  FAIL sentinel: code page did not get the write sentinel\n"), failures++;
        uint32_t fills0 = cpu.nuser_fills;
        uint32_t rflags = 1u | 1u << 1 | 3u << 3; /* write, table 1, 8 bytes */
        checks++;
        if (hv_tlb_refill(&cpu, va + 0x40, rflags) != 1 || cpu.nuser_fills != fills0 || e->write_tag != HV_TLB_WRITE_CODE)
            printf("  FAIL sentinel: refill walked a mapped code page (fills %u -> %u)\n", fills0, cpu.nuser_fills), failures++;
        checks++;
        pa = 0;
        if (hv_mmu_access(&cpu, va + 0x40, HV_ACC_WRITE, 1, &pa) != 0 || pa != 0xA0000000ull + 0x40 ||
            cpu.nuser_fills != fills0 || e->write_tag != HV_TLB_WRITE_CODE)
            printf("  FAIL sentinel: write access walked a mapped code page (%llx, fills %u -> %u)\n",
                   (unsigned long long)pa, fills0, cpu.nuser_fills), failures++;
        checks++;
        if (hv_tlb_group_refill(&cpu, va + 0x40, 7u | 1u << 12 | 1u << 14) != 1 ||
            cpu.nuser_fills != fills0 || e->write_tag != HV_TLB_WRITE_CODE)
            printf("  FAIL sentinel: group refill walked a mapped code page (fills %u -> %u)\n", fills0, cpu.nuser_fills), failures++;
        /* A code-page store through the helper is still a code-page write, not a TLB conflict. */
        HvStats before, after;
        m.stats_interval = 1000000;
        hv_stats_total(&m, &before);
        uint64_t word = 0x1122334455667788ull;
        int rc = hv_vmem_xfer(&cpu, va + 0x40, &word, 8, 1, 1, 0);
        hv_stats_total(&m, &after);
        m.stats_interval = 0;
        checks++;
        if (rc != 0 || after.tlb_miss_kind[3] != before.tlb_miss_kind[3] || after.tlb_miss_kind[2] != before.tlb_miss_kind[2] ||
            after.slow_why[1] != before.slow_why[1] + 1 || *(uint64_t *)(ram->host + 0x40) != word)
            printf("  FAIL sentinel: code-page write counted as a TLB miss (slow %llu, conflicts %llu)\n",
                   (unsigned long long)(after.slow_why[1] - before.slow_why[1]),
                   (unsigned long long)(after.tlb_miss_kind[3] - before.tlb_miss_kind[3])), failures++;
        /* A plain store through the helper into a code page the write keeps (the sentinel's read tag
           names the mapping) is performed in place: no walk, no code drop, and the kept count rises. */
        {
            const uint32_t str_w1_x0 = 0xb9000001u; /* str w1, [x0] */
            cpu.x[0] = va + 0x80;
            cpu.x[1] = 0xdeadbeefu;
            uint64_t gen0 = __atomic_load_n(&ram->page_gen[0], __ATOMIC_RELAXED);
            uint64_t kept0 = m.stats.smc_kept;
            m.stats_interval = 1000000;
            hv_stats_total(&m, &before);
            rc = hv_mem_emulate(&cpu, str_w1_x0, 0x1000);
            hv_stats_total(&m, &after);
            m.stats_interval = 0;
            checks++;
            if (rc != 0 || *(uint32_t *)(ram->host + 0x80) != 0xdeadbeefu || !ram->code_pages[0] ||
                __atomic_load_n(&ram->page_gen[0], __ATOMIC_RELAXED) != gen0 ||
                after.slow_why[1] != before.slow_why[1] + 1 || m.stats.smc_kept != kept0 + 1)
                printf("  FAIL kept store: kept write of a code page failed (bytes %08x, code %u)\n",
                       *(uint32_t *)(ram->host + 0x80), ram->code_pages[0]), failures++;
            /* A write that does land on a block's bytes drops the page and still writes the word. */
            __atomic_store_n(&ram->smc[0].mask, hv_code_bits(0x80, 4), __ATOMIC_SEQ_CST);
            cpu.x[1] = 0x12345678u;
            rc = hv_mem_emulate(&cpu, str_w1_x0, 0x1000);
            checks++;
            if (rc != 0 || *(uint32_t *)(ram->host + 0x80) != 0x12345678u || ram->code_pages[0] ||
                __atomic_load_n(&ram->page_gen[0], __ATOMIC_RELAXED) == gen0)
                printf("  FAIL kept store: store on a block's bytes did not drop the page\n"), failures++;
            /* Put the page back as the sentinel checks below expect it. */
            ram->code_pages[0] = 1;
            hv_tlb_protect_code_page(&cpu, ram, 0);
        }
        ram->code_pages[0] = 0;
        checks++;
        pa = 0;
        if (hv_mmu_access(&cpu, va + 0x40, HV_ACC_WRITE, 1, &pa) != 0 || pa != 0xA0000000ull + 0x40 ||
            e->write_tag != va - HV_TLB_ADJ)
            printf("  FAIL sentinel: cleared code page kept the sentinel (%llx)\n", (unsigned long long)e->write_tag), failures++;
    }

    /* A refill whose page is already in the TLB for this access returns 1 (the helper's job): the
       inline check did not fail for a missing mapping, so it failed for something a refill cannot
       change (a misaligned atomic, say), and returning 0 would send the retry back to the same
       failing check for ever. */
    {
        hv_cpu_reset(&cpu, &m);
        uint64_t r = alloc_table();
        cpu.ttbr0_el1 = r | 0x1bull << 48;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        const uint64_t va = 0x320000000ull;
        map(r, 14, 48, va, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        uint32_t rflags = 1u << 1 | 3u << 3; /* read, table 1, 8 bytes */
        checks++;
        if (hv_tlb_refill(&cpu, va + 0x40, rflags) != 0)
            printf("  FAIL refill progress: first refill did not fill\n"), failures++;
        checks++;
        if (hv_tlb_refill(&cpu, va + 0x40, rflags) != 1)
            printf("  FAIL refill progress: refill of an already-mapped page returned 0\n"), failures++;
        checks++;
        if (hv_tlb_refill(&cpu, va + 0x3ffc, rflags) != 1)
            printf("  FAIL refill progress: page-crossing access returned 0\n"), failures++;
    }

    /* Another CPU's big range TLBI (64 user pages of ASID 5: over the 32 done from here by default). With HV_RANGE_DROP it is done from here in one pass:
       the second CPU's TLB slots and stashed entries in the range go, the rest stay, nothing is queued for it.
       Without, it is queued for that CPU to do (as before) and only happens when it does. */
    {
        static HvCpu cpu2;
        hv_cpu_reset_index(&cpu2, &m, 1);
        cpu2.sctlr_el1 = cpu.sctlr_el1, cpu2.tcr_el1 = cpu.tcr_el1, cpu2.mair_el1 = cpu.mair_el1;
        cpu2.ttbr0_el1 = 5ull << 48 | (cpu.ttbr0_el1 & 0x0000fffffffffffeull); /* running ASID 5: its live entries are that one's */
        HvPerCpu *p2 = cpu2.pc_state;
        const uint64_t base = 0x100000000ull;
        const int32_t ks[6] = {0, 1, 32, 63, 64, 100};
        for (int knob = 1; knob >= 0; knob--) {
            hv_knob[HV_K_RANGEDROP] = knob ? 1024 : 0;
            hv_tlb_flush(&cpu2);
            for (int k = 0; k < 6; k++) {
                uint64_t va = base + ((uint64_t)ks[k] << 14);
                HvTlbEntry *t = hv_tlb_ent(&cpu2, (va >> 14) & (HV_TLB_SIZE - 1), 0);
                t->read_tag = va - HV_TLB_ADJ;
                t->addend = 0;
            }
            /* a stashed (switched-out) address space of ASID 5: one page inside the range, one past it */
            HvTlbStash *st = &p2->stash[0];
            st->ttbr0 = 5ull << 48 | 0x4000;
            st->n = 2;
            st->ent[0] = (HvTlbEntry){.read_tag = base + (40ull << 14) - HV_TLB_ADJ, .write_tag = HV_TLB_INVALID, .exec_tag = HV_TLB_INVALID};
            st->ent[1] = (HvTlbEntry){.read_tag = base + (200ull << 14) - HV_TLB_ADJ, .write_tag = HV_TLB_INVALID, .exec_tag = HV_TLB_INVALID};
            p2->nreq = 0, p2->req_flags = 0;
            cpu.el = 1;
            cpu.x[1] = 5ull << 48 | 2ull << 46 | 0ull << 44 | 31ull << 39 | ((base >> 14) & 0x1fffffffffull); /* (31+1) << 1 = 64 pages */
            hv_sysreg_sys(&cpu, 0xd5088221u, 0); /* tlbi rvae1is, x1 */
            int queued = p2->nreq != 0 || p2->req_flags != 0;
            checks++;
            if (queued == knob) {
                printf("  FAIL remote range, HV_RANGE_DROP %d: %s\n", knob ? 1024 : 0, queued ? "queued for the other CPU" : "not queued");
                failures++;
            }
            if (!knob) hv_cpu_process_requests(&cpu2); /* what it does when it next runs */
            for (int k = 0; k < 6; k++) {
                uint64_t va = base + ((uint64_t)ks[k] << 14);
                int dropped = hv_tlb_ent(&cpu2, (va >> 14) & (HV_TLB_SIZE - 1), 0)->read_tag == HV_TLB_INVALID;
                checks++;
                if (dropped != (ks[k] < 64)) {
                    printf("  FAIL remote range (knob %d), page %d: %s\n", knob, ks[k], dropped ? "dropped" : "kept");
                    failures++;
                }
            }
            if (knob) { /* the stash is the dropping CPU's job only on this path; the target's own TLBI handles it otherwise */
                checks += 2;
                if (st->ent[0].read_tag != HV_TLB_INVALID) printf("  FAIL remote range kept a stashed page in the range\n"), failures++;
                if (st->ent[1].read_tag == HV_TLB_INVALID) printf("  FAIL remote range dropped a stashed page past the range\n"), failures++;
            }
            st->ttbr0 = 0, st->n = 0;
        }
        hv_knob[HV_K_RANGEDROP] = 0;
        /* A target in the middle of a page walk (of a page in the range): raced, so it is queued instead. */
        hv_tlb_flush(&cpu2);
        p2->walk_page[(p2->walk_seq >> 1) & 7] = base + (3ull << 14);
        __atomic_store_n(&p2->walk_seq, p2->walk_seq | 1, __ATOMIC_SEQ_CST);
        checks++;
        if (hv_tlbi_drop_remote_range(&cpu2, base, 64, 5) != 0) printf("  FAIL remote range ignored a page walk in progress\n"), failures++;
        __atomic_store_n(&p2->walk_seq, p2->walk_seq + 1, __ATOMIC_SEQ_CST);
    }

    /* HV_WALK_LOG: a drop races only a walk of one of its pages, or a process switch's (any page); a walk of another
       page is let through. Walks under way, set up as walk_begin does (the page logged, then walk_seq odd). */
    {
        static HvCpu cpu3;
        hv_cpu_reset_index(&cpu3, &m, 1);
        HvPerCpu *p3 = cpu3.pc_state;
        const uint64_t P = 0x100004000ull, Q = 0x100008000ull;
        struct { const char *what; uint64_t walked; int knob, range, want; } cases[] = {
            {"a walk of another page", Q, 1, 0, 1},       {"a walk of the page", P + 0x10, 1, 0, 0},
            {"a process switch", ~0ull, 1, 0, 0},         {"a walk of another page, knob off", Q, 0, 0, 0},
            {"a range with the walked page in it", Q, 1, 1, 0}, {"a range without it", Q + (8ull << 14), 1, 1, 1},
            {"a tagged walk of another page", 0x5a00000000000000ull | Q, 1, 0, 1},
            {"a tagged walk of the page", 0x5a00000000000000ull | P, 1, 0, 0},
        };
        for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            hv_knob[HV_K_WALKLOG] = cases[c].knob;
            uint32_t seq = __atomic_load_n(&p3->walk_seq, __ATOMIC_SEQ_CST) & ~1u;
            uint64_t pg = cases[c].walked == ~0ull ? ~0ull : cases[c].walked & 0x00ffffffffffc000ull;
            p3->walk_page[(seq >> 1) & 7] = pg;
            __atomic_store_n(&p3->walk_seq, seq + 1, __ATOMIC_SEQ_CST);
            int r = cases[c].range ? hv_tlbi_drop_remote_range(&cpu3, P, 2, 5) : hv_tlbi_drop_remote_va(&cpu3, P, 5);
            __atomic_store_n(&p3->walk_seq, seq + 2, __ATOMIC_SEQ_CST);
            checks++;
            if ((r == 1) != cases[c].want) {
                printf("  FAIL remote drop during %s: %s\n", cases[c].what, r == 1 ? "done" : "raced");
                failures++;
            }
        }
        hv_knob[HV_K_WALKLOG] = 1;
    }

    /* A process comes back after a shared page became code. Its aliases still read the
       page, but none may write it directly. An unrelated data page stays writable. */
    {
        HvRam *ram = &m.ram[0];
        uint64_t a = (11ull << 48) | PT_PA, b = (12ull << 48) | PT_PA;
        for (int aliases = 1; aliases <= 4; aliases++) {
            hv_cpu_reset(&cpu, &m);
            cpu.ttbr0_el1 = a;
            ram->whint[2] = ram->whint[3] = 0;
            ram->code_pages[2] = ram->code_pages[3] = 0;
            for (int i = 0; i <= aliases; i++) {
                uint64_t va = 0x120000000ull + ((uint64_t)i << HV_TLB_PAGE_BITS);
                uint32_t slot = hv_tlb_code((va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
                uint8_t *host_page = ram->host + ((i == aliases ? 3 : 2) << HV_TLB_PAGE_BITS);
                HvTlbEntry *e = &cpu.tlb[slot];
                e->read_tag = e->write_tag = va - HV_TLB_ADJ;
                e->addend = (int64_t)((uintptr_t)host_page - va);
                cpu.user_fills[cpu.nuser_fills++] = slot;
            }
            for (int pass = 0; pass < 5; pass++) {
                cpu.ttbr0_el1 = b;
                hv_tlb_switch_user(&cpu, a, b);
                if (pass == 1) {
                    ram->code_pages[2] = 1;
                    hv_tlb_protect_code_page(&cpu, ram, 2);
                }
                if (pass == 3) ram->code_pages[2] = 0; /* its code went while the space was away */
                cpu.ttbr0_el1 = a;
                hv_tlb_switch_user(&cpu, b, a);
                for (int i = 0; i <= aliases; i++) {
                    uint64_t va = 0x120000000ull + ((uint64_t)i << HV_TLB_PAGE_BITS);
                    HvTlbEntry *e = hv_tlb_ent(&cpu, (va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
                    uint64_t write = (pass == 1 || pass == 2) && i < aliases ? HV_TLB_WRITE_CODE : va - HV_TLB_ADJ;
                    checks++;
                    if (e->read_tag != va - HV_TLB_ADJ || e->write_tag != write) {
                        printf("  FAIL restored permissions for alias %d of %d, pass %d\n", i, aliases, pass);
                        failures++;
                    }
                }
                if (!pass) {
                    checks++;
                    if (!!(ram->whint[2] & HV_WHINT_MANY) != (aliases > 3))
                        printf("  FAIL write hints after restoring %d aliases\n", aliases), failures++;
                }
            }
        }
    }

    /* The stash holds each slot once. A page refilled between switches names its
       slot in the fill log again; the save replaces the entry it already has with
       the fill that is live, instead of adding a copy. A log past its cap -- the
       scan's case -- saves what the tables hold instead of nothing. A page-precise
       stash drop (the range TLBI's pass) takes just its pages from a stashed
       space, and hv_tlb_flush_va_asid takes none: its callers scope the stash. */
    {
        HvRam *ram = &m.ram[0];
        uint64_t a = (13ull << 48) | PT_PA, b = (14ull << 48) | PT_PA;
        hv_cpu_reset(&cpu, &m);
        cpu.ttbr0_el1 = a;
        const uint64_t v[3] = {0x120000000ull, 0x121000000ull, 0x122000000ull};
        uint32_t code[3];
        const uint64_t second = (uintptr_t)(ram->host + (5 << HV_TLB_PAGE_BITS)) - v[0];
        for (int i = 0; i < 3; i++) {
            code[i] = hv_tlb_code((v[i] >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
            HvTlbEntry *e = &cpu.tlb[code[i]];
            e->read_tag = e->write_tag = v[i] - HV_TLB_ADJ;
            e->addend = (int64_t)((uintptr_t)(ram->host + ((i + 2) << HV_TLB_PAGE_BITS)) - v[i]);
        }
        cpu.user_fills[cpu.nuser_fills++] = code[0]; /* filled, then refilled: the log names it twice */
        cpu.user_fills[cpu.nuser_fills++] = code[0];
        cpu.tlb[code[0]].addend = (int64_t)second;
        cpu.user_fills[cpu.nuser_fills++] = code[1];
        cpu.user_fills[cpu.nuser_fills++] = code[2];
        hv_tlb_switch_user(&cpu, a, b);
        const HvTlbStash *st = NULL;
        for (int i = 0; i < HV_STASHES; i++)
            if (cpu.pc_state->stash[i].ttbr0 == a) st = &cpu.pc_state->stash[i];
        checks++;
        if (!st || st->n != 3)
            printf("  FAIL a refilled slot took %s in the stash\n", !st ? "no stash" : "a second copy"), failures++;
        else {
            checks++;
            if (st->ent[0].addend != (int64_t)second)
                printf("  FAIL a refilled slot kept an older fill's mapping\n"), failures++;
        }
        cpu.ttbr0_el1 = a;
        hv_tlb_switch_user(&cpu, b, a);
        checks++;
        if (cpu.tlb[code[0]].addend != (int64_t)second)
            printf("  FAIL the restored slot is not the last fill\n"), failures++;
        for (int i = 1; i < 3; i++) {
            checks++;
            if (cpu.tlb[code[i]].read_tag != v[i] - HV_TLB_ADJ)
                printf("  FAIL page %d did not come back\n", i), failures++;
        }
        /* A log past its cap: the scan decides what is live, and saves it. */
        hv_cpu_reset(&cpu, &m);
        cpu.ttbr0_el1 = a;
        for (int i = 0; i < 3; i++) {
            HvTlbEntry *e = &cpu.tlb[code[i]];
            e->read_tag = e->write_tag = v[i] - HV_TLB_ADJ;
            e->addend = (int64_t)((uintptr_t)(ram->host + ((i + 2) << HV_TLB_PAGE_BITS)) - v[i]);
        }
        cpu.user_fills[0] = code[1];
        cpu.nuser_fills = HV_USER_FILLS + 1; /* the overflow marker: the scan decides */
        hv_tlb_switch_user(&cpu, a, b);
        st = NULL;
        for (int i = 0; i < HV_STASHES; i++)
            if (cpu.pc_state->stash[i].ttbr0 == a) st = &cpu.pc_state->stash[i];
        checks++;
        if (!st || st->n != 3)
            printf("  FAIL the scan's save %s\n", !st ? "found no stash" : "kept the wrong count"), failures++;
        /* One page of the stashed space goes (the range's pass); a single page's
           flush_va_asid takes none of it; the rest come back. */
        hv_tlb_stash_drop_range(&cpu, v[1], 1, 13);
        checks++;
        if (!st || st->n != 3) printf("  FAIL the stash drop changed the count\n"), failures++;
        else {
            int gone = -1;
            for (uint32_t j = 0; j < st->n; j++)
                if (st->ent[j].read_tag == HV_TLB_INVALID && st->ent[j].write_tag == HV_TLB_INVALID &&
                    st->ent[j].exec_tag == HV_TLB_INVALID)
                    gone = (int)j;
            checks++;
            if (gone < 0 || st->slot[gone] != code[1])
                printf("  FAIL the range's page did not go from the stash\n"), failures++;
            checks++;
            int kept = 0;
            for (uint32_t j = 0; j < st->n; j++)
                if ((int)j != gone && st->ent[j].read_tag != HV_TLB_INVALID) kept++;
            if (kept != 2) printf("  FAIL the range's drop took %d other entries\n", 2 - kept), failures++;
        }
        hv_tlb_flush_va_asid(&cpu, v[2], 13);
        checks++;
        int still = 0;
        for (uint32_t j = 0; j < st->n; j++)
            if (st->ent[j].read_tag != HV_TLB_INVALID) still++;
        if (still != 2) printf("  FAIL flush_va_asid took %d stash entries\n", 2 - still), failures++;
        cpu.ttbr0_el1 = a;
        hv_tlb_switch_user(&cpu, b, a);
        checks++;
        if (cpu.tlb[code[1]].read_tag != HV_TLB_INVALID)
            printf("  FAIL the dropped page came back from the stash\n"), failures++;
        for (int i = 0; i < 3; i++) {
            if (i == 1) continue;
            checks++;
            if (cpu.tlb[code[i]].read_tag != v[i] - HV_TLB_ADJ)
                printf("  FAIL page %d did not come back after the drop\n", i), failures++;
        }
    }

    /* A single-page TLBI tests the stash's page filter before scanning its entries:
       a stashed page's entry goes whether the page came from a read/write or an
       exec tag, and an absent page leaves the stash alone. */
    {
        uint64_t a = (15ull << 48) | PT_PA, b = (16ull << 48) | PT_PA;
        hv_cpu_reset(&cpu, &m);
        cpu.ttbr0_el1 = a;
        const uint64_t v[2] = {0x130000000ull, 0x131000000ull};
        uint32_t code[2];
        for (int i = 0; i < 2; i++) {
            code[i] = hv_tlb_code((v[i] >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
            HvTlbEntry *e = &cpu.tlb[code[i]];
            *e = (HvTlbEntry){.read_tag = HV_TLB_INVALID, .write_tag = HV_TLB_INVALID,
                              .exec_tag = HV_TLB_INVALID, .addend = 0};
            if (i == 0) e->read_tag = e->write_tag = v[i] - HV_TLB_ADJ;
            else e->exec_tag = hv_exec_key(v[i], 0);
            cpu.user_fills[cpu.nuser_fills++] = code[i];
        }
        hv_tlb_switch_user(&cpu, a, b);
        HvTlbStash *st = NULL;
        for (int i = 0; i < HV_STASHES; i++)
            if (cpu.pc_state->stash[i].ttbr0 == a) st = &cpu.pc_state->stash[i];
        checks++;
        if (!st || st->n != 2)
            printf("  FAIL stash filter: save %s\n", !st ? "found no stash" : "kept the wrong count"), failures++;
        if (st) {
            hv_tlb_flush_va(&cpu, 0x140000000ull);
            checks++;
            if (st->ent[0].read_tag == HV_TLB_INVALID || st->ent[1].exec_tag == HV_TLB_INVALID)
                printf("  FAIL stash filter: an absent page dropped an entry\n"), failures++;
            hv_tlb_flush_va(&cpu, v[0]);
            checks += 2;
            if (st->ent[0].read_tag != HV_TLB_INVALID)
                printf("  FAIL stash filter: a stashed read/write page stayed\n"), failures++;
            if (st->ent[1].exec_tag == HV_TLB_INVALID)
                printf("  FAIL stash filter: a single-page drop took another page\n"), failures++;
            hv_tlb_flush_va(&cpu, v[1]);
            checks++;
            if (st->ent[1].exec_tag != HV_TLB_INVALID)
                printf("  FAIL stash filter: a stashed exec page stayed\n"), failures++;
        }
    }

    /* The walk cache: a page walked twice answers from it, and answers what the walk did -- the
       same address, permissions worked out again for the EL and PAN of this caller, the same
       fault, and the same mapping size. A hit reads the leaf descriptor again and misses if it
       changed (xnu clearing an access flag or invalidating a PTE, no TLBI). A TLBI of the page
       drops it, one of everything drops the half, and a change to what the walk reads of
       TCR/MAIR/SCTLR misses by itself, no flush. */
    {
        hv_cpu_reset(&cpu, &m);
        /* The machine opens the cache with hv_wc_gate_set (host/vm.c, at the
           guest's first frame); a test has no host, so it arms the per-CPU
           flag the same condition reads. */
        cpu.wc_armed = 1;
        uint64_t r = alloc_table();
        cpu.ttbr0_el1 = r | 0x1bull << 48;
        cpu.mair_el1 = 0x00ff;
        cpu.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu.sctlr_el1 |= 1;
        const uint64_t va = 0x400000000ull; /* page A, with a 32 MB block above it */
        /* EL0 and EL1 may both read page A, so which EL asks and whether PAN is set are what the
           same cached walk answers differently by. */
        uint64_t *leaf = map(r, 14, 48, va, 3, 0x50000000 | PAGE | AF | AP(1), 0);
        /* The counters HV_STATS prints: off, nothing counts; on, a first walk is a miss and the
           next is a hit. hv_cpu_reset does not clear the per-CPU copy, so snapshot it. */
        int wc_on = hv_wc_on;
        hv_wc_on = 1;
        m.stats_interval = 1000000;
        HvStats before, after;
        hv_stats_total(&m, &before);
        expect("walk cache: first walk", &cpu, va + 0x20, HV_ACC_READ, 1, 0x50000020, 0);
        expect("walk cache: hit", &cpu, va + 0x20, HV_ACC_READ, 1, 0x50000020, 0);
        hv_stats_total(&m, &after);
        m.stats_interval = 0;
        checks++;
        if (after.wc_misses - before.wc_misses != 1 || after.wc_hits - before.wc_hits != 1)
            printf("  FAIL walk cache counters: %llu misses, %llu hits, expected 1 and 1\n",
                   (unsigned long long)(after.wc_misses - before.wc_misses), (unsigned long long)(after.wc_hits - before.wc_hits)), failures++;
        expect("walk cache: hit, EL0 reads it", &cpu, va + 0x20, HV_ACC_READ, 0, 0x50000020, 0);
        cpu.pstate_extra |= HV_PSTATE_PAN;
        expect("walk cache: hit, PAN denies EL1", &cpu, va + 0x20, HV_ACC_READ, 1, 0, HV_FSC_PERMISSION(3));
        expect("walk cache: hit, PAN leaves EL0", &cpu, va + 0x20, HV_ACC_READ, 0, 0x50000020, 0);
        cpu.pstate_extra &= ~(uint64_t)HV_PSTATE_PAN;
        /* The page remapped behind it: a TLBI of the page is what makes the new mapping visible. */
        *leaf = 0x60000000 | PAGE | AF | AP(1);
        hv_tlb_flush_va_page(&cpu, va, -1);
        expect("walk cache: a page TLBI drops it", &cpu, va + 0x20, HV_ACC_READ, 1, 0x60000020, 0);
        expect("walk cache: and it is cached again", &cpu, va + 0x20, HV_ACC_READ, 1, 0x60000020, 0);
        /* A whole-TLB flush: the generation moves, and nothing of it answers any more. */
        *leaf = 0x70000000 | PAGE | AF | AP(1);
        hv_tlb_flush(&cpu);
        expect("walk cache: a full flush drops it", &cpu, va + 0x20, HV_ACC_READ, 1, 0x70000020, 0);
        /* MAIR is what a walk reads for the attribute: another value is another walk. */
        cpu.mair_el1 = 0x55;
        HvWalk w;
        hv_mmu_walk(&cpu, va + 0x20, HV_ACC_READ, 1, &w);
        checks++;
        if (w.attr != 0x55) printf("  FAIL walk cache answered MAIR %02x after it changed\n", w.attr), failures++;
        cpu.mair_el1 = 0x00ff;
        /* A block above it: its size and its level come back with the hit, and WXN reaches it. */
        map(r, 14, 48, va + (1ull << 25), 2, 0x82000000 | BLOCK | AF, 0);
        expect("walk cache: a block", &cpu, va + (1ull << 25) + 0x30, HV_ACC_READ, 1, 0x82000030, 0);
        expect("walk cache: the block hit", &cpu, va + (1ull << 25) + 0x30, HV_ACC_READ, 1, 0x82000030, 0);
        expect("walk cache: the block executes", &cpu, va + (1ull << 25) + 0x30, HV_ACC_EXEC, 1, 0x82000030, 0);
        hv_mmu_walk(&cpu, va + (1ull << 25) + 0x30, HV_ACC_READ, 1, &w);
        checks++;
        if (w.block_size != (32ull << 20)) printf("  FAIL walk cache kept a block of %llu bytes\n", (unsigned long long)w.block_size), failures++;
        cpu.sctlr_el1 |= 1u << 19; /* WXN: nothing writable at EL0 may be executed */
        expect("walk cache: WXN denies execution", &cpu, va + (1ull << 25) + 0x30, HV_ACC_EXEC, 1, 0, HV_FSC_PERMISSION(2));
        cpu.sctlr_el1 &= ~(uint64_t)(1u << 19);
        /* Two address spaces at the same VA: the tag holds the table, so neither sees the other. */
        uint64_t r2 = alloc_table();
        map(r2, 14, 48, va, 3, 0x80000000 | PAGE | AF | AP(0), 0);
        uint64_t ttbr0 = cpu.ttbr0_el1;
        cpu.ttbr0_el1 = r2 | 0x1bull << 48;
        expect("walk cache: another address space", &cpu, va + 0x20, HV_ACC_READ, 1, 0x80000020, 0);
        cpu.ttbr0_el1 = ttbr0;
        expect("walk cache: the first one again", &cpu, va + 0x20, HV_ACC_READ, 1, 0x70000020, 0);
        /* TBID0 with TBI0: a fetch ignores the tag byte, a data access does not. The cache is keyed
           on the address the walk translates (wc_va), so a data entry must not answer a fetch of
           the same tagged VA, which the walk faults as an address-size error (top byte above the
           input size with TBI off). The reverse order too: the fault caches nothing. */
        cpu.tcr_el1 |= 1ull << 51; /* TBID0 */
        hv_tlb_flush(&cpu);
        *leaf = 0x70000000 | PAGE | AF | AP(0); /* EL1-only RW: an EL1 fetch of AP(1) would fault on permissions */
        hv_tlb_flush_va_page(&cpu, va, -1);
        const uint64_t tagged = va | 0x5aull << 56;
        expect("walk cache TBID: tagged fetch faults", &cpu, tagged + 0x20, HV_ACC_EXEC, 1, 0, HV_FSC_TRANSLATION(0));
        expect("walk cache TBID: tagged read walks", &cpu, tagged + 0x20, HV_ACC_READ, 1, 0x70000020, 0);
        expect("walk cache TBID: tagged read hits", &cpu, tagged + 0x20, HV_ACC_READ, 1, 0x70000020, 0);
        expect("walk cache TBID: fetch still faults", &cpu, tagged + 0x20, HV_ACC_EXEC, 1, 0, HV_FSC_TRANSLATION(0));
        expect("walk cache TBID: untagged fetch walks", &cpu, va + 0x20, HV_ACC_EXEC, 1, 0x70000020, 0);
        /* A page TLBI names a VA, not an access type: it drops both taggings' entries. */
        *leaf = 0x90000000 | PAGE | AF | AP(0);
        hv_tlb_flush_va_page(&cpu, va, -1);
        expect("walk cache TBID: read after TLBI", &cpu, tagged + 0x20, HV_ACC_READ, 1, 0x90000020, 0);
        expect("walk cache TBID: fetch after TLBI", &cpu, va + 0x20, HV_ACC_EXEC, 1, 0x90000020, 0);
        cpu.tcr_el1 &= ~(1ull << 51);
        /* The state word is a hash, not an XOR: TCR and MAIR fields that cancel under XOR must
           not share an entry. T0SZ bit 0 (input size) in TCR and the same bit in MAIR byte 0:
           the XOR is unchanged, the walk is not, so the cache must miss by itself. Page A's leaf
           has attr index 0, and MAIR byte 0 is 0xff here, so flipping its bit 0 changes the
           attribute the walk reports (0xff -> 0xfe): the cached answer would still say 0xff. */
        {
            uint64_t tcr0 = cpu.tcr_el1, mair0 = cpu.mair_el1;
            expect("walk cache state: baseline", &cpu, va + 0x20, HV_ACC_READ, 1, 0x90000020, 0);
            cpu.tcr_el1 ^= 1ull; /* T0SZ bit 0 */
            cpu.mair_el1 ^= 1ull; /* same bit in MAIR byte 0: cancels the XOR */
            HvWalk w1, w2;
            hv_mmu_walk(&cpu, va + 0x20, HV_ACC_READ, 1, &w1);
            hv_wc_on = 0;
            hv_mmu_walk(&cpu, va + 0x20, HV_ACC_READ, 1, &w2);
            hv_wc_on = 1;
            checks++;
            if (w1.pa != w2.pa || w1.fsc != w2.fsc || w1.attr != w2.attr)
                printf("  FAIL walk cache state alias: cached pa %llx attr %02x fsc %x, walk pa %llx attr %02x fsc %x\n",
                       (unsigned long long)w1.pa, w1.attr, w1.fsc, (unsigned long long)w2.pa, w2.attr, w2.fsc), failures++;
            cpu.tcr_el1 = tcr0;
            cpu.mair_el1 = mair0;
        }
        /* The granule is in the tag: an entry made at 16K must not answer a walk at 4K (or the
           reverse), whose block size and level differ. Switch TG0 to 4K under the same table
           built for 16K stride: the walk faults translation at the level it reaches, which is the
           walk's answer either way, so compare cached against uncached directly. */
        {
            uint64_t tcr0 = cpu.tcr_el1;
            cpu.tcr_el1 = (cpu.tcr_el1 & ~(3ull << 14)) | 0ull << 14; /* TG0 4K */
            HvWalk w1, w2;
            hv_mmu_walk(&cpu, va + 0x20, HV_ACC_READ, 1, &w1);
            hv_wc_on = 0;
            hv_mmu_walk(&cpu, va + 0x20, HV_ACC_READ, 1, &w2);
            hv_wc_on = 1;
            checks++;
            if (w1.pa != w2.pa || w1.fsc != w2.fsc || w1.block_size != w2.block_size)
                printf("  FAIL walk cache granule: cached pa %llx fsc %x size %llu, walk pa %llx fsc %x size %llu\n",
                       (unsigned long long)w1.pa, w1.fsc, (unsigned long long)w1.block_size,
                       (unsigned long long)w2.pa, w2.fsc, (unsigned long long)w2.block_size), failures++;
            cpu.tcr_el1 = tcr0;
            hv_tlb_flush(&cpu);
        }
        /* hv_tlb_flush_user (a TTBR0's or an ASID's user TLB entries) drops no walk: that is
           hv_wc_drop_asid's, by the space the ASID names. A kernel-half entry made under TTBR1
           survives it and still answers (its leaf unchanged: the hit reads the leaf descriptor
           again, so a leaf remapped behind it would be walked again and prove nothing about the
           flush). The counter check below is what proves it survived rather than re-walked. */
        {
            uint64_t rk = alloc_table();
            cpu.ttbr1_el1 = rk;
            const uint64_t kva = 0xffffffc040000000ull;
            map(rk, 14, 39, kva, 3, 0xb0000000 | PAGE | AF | AP(0), 0);
            expect("walk cache flush_user: kernel first walk", &cpu, kva + 0x20, HV_ACC_READ, 1, 0xb0000020, 0);
            m.stats_interval = 1000000;
            HvStats before, after;
            hv_stats_total(&m, &before);
            hv_tlb_flush_user(&cpu);
            expect("walk cache flush_user: kernel walk survives", &cpu, kva + 0x20, HV_ACC_READ, 1, 0xb0000020, 0);
            hv_stats_total(&m, &after);
            m.stats_interval = 0;
            checks++;
            if (after.wc_hits - before.wc_hits != 1 || after.wc_misses - before.wc_misses != 0)
                printf("  FAIL walk cache flush_user: kernel walk did not survive (%llu hits, %llu misses)\n",
                       (unsigned long long)(after.wc_hits - before.wc_hits), (unsigned long long)(after.wc_misses - before.wc_misses)), failures++;
            hv_tlb_flush(&cpu);
        }
        /* A process switch keeps the old space's walks, as the stash keeps its TLB entries: the
           cache is keyed on the whole TTBR0 value (base and ASID), so no other space can answer
           for it, and only a TLBI naming it -- by ASID, by page, or the whole half -- drops
           them. The sequence is sysreg.c's: set ttbr0_el1, switch, then hv_ijc_switch. */
        {
            uint64_t first = cpu.ttbr0_el1; /* ASID 0x1b */
            uint64_t rb = alloc_table();
            map(rb, 14, 48, va, 3, 0xd0000000 | PAGE | AF | AP(1), 0);
            expect("walk cache switch: before", &cpu, va + 0x20, HV_ACC_READ, 1, 0x90000020, 0);
            /* Walk the other space too, so both have entries. */
            cpu.ttbr0_el1 = rb | 0x1dull << 48;
            hv_tlb_switch_user(&cpu, first, cpu.ttbr0_el1);
            hv_ijc_switch(&cpu);
            expect("walk cache switch: other space", &cpu, va + 0x20, HV_ACC_READ, 1, 0xd0000020, 0);
            /* Away and back with the first space's leaf unchanged and no TLBI: the walk it made
               is still there to answer (0x90000020), which is what the cache keeps across a
               switch; the other space's entry survives both switches. */
            cpu.ttbr0_el1 = first;
            hv_tlb_switch_user(&cpu, rb | 0x1dull << 48, first);
            hv_ijc_switch(&cpu);
            m.stats_interval = 1000000;
            HvStats before, after;
            hv_stats_total(&m, &before);
            expect("walk cache switch: kept across it", &cpu, va + 0x20, HV_ACC_READ, 1, 0x90000020, 0);
            hv_stats_total(&m, &after);
            m.stats_interval = 0;
            checks++;
            if (after.wc_hits - before.wc_hits != 1 || after.wc_misses - before.wc_misses != 0)
                printf("  FAIL walk cache switch: the space's walk was not kept (%llu hits, %llu misses)\n",
                       (unsigned long long)(after.wc_hits - before.wc_hits),
                       (unsigned long long)(after.wc_misses - before.wc_misses)), failures++;
            /* The leaf remapped behind the cached walk, no TLBI: the next hit of this space
               would read the leaf again and walk (the cache answers nothing from the old one),
               but the ASID drop below is what drops the space's walk. */
            *leaf = 0xe0000000 | PAGE | AF | AP(1);
            /* A third space, walked and then switched away from, and an ASIDE1 that names the first
               space while the third is not running: only the first space's walks go (hv_wc_drop_asid
               finds it by asid_base), so it is re-walked and sees the new mapping, while the third
               space's still answers after its switch back. */
            uint64_t rc = alloc_table();
            map(rc, 14, 48, va, 3, 0xf0000000 | PAGE | AF | AP(1), 0);
            cpu.ttbr0_el1 = rc | 0x1eull << 48;
            hv_tlb_switch_user(&cpu, first, cpu.ttbr0_el1);
            hv_ijc_switch(&cpu);
            expect("walk cache switch: third space", &cpu, va + 0x20, HV_ACC_READ, 1, 0xf0000020, 0);
            cpu.ttbr0_el1 = first;
            hv_tlb_switch_user(&cpu, rc | 0x1eull << 48, first);
            hv_ijc_switch(&cpu);
            m.stats_interval = 1000000;
            hv_stats_total(&m, &before);
            hv_wc_drop_asid(&cpu, 0x1b); /* the first space's ASID: its walk goes */
            expect("walk cache ASID drop: the space re-walked", &cpu, va + 0x20, HV_ACC_READ, 1, 0xe0000020, 0);
            cpu.ttbr0_el1 = rc | 0x1eull << 48;
            hv_tlb_switch_user(&cpu, first, cpu.ttbr0_el1);
            hv_ijc_switch(&cpu);
            expect("walk cache ASID drop: the third space survives", &cpu, va + 0x20, HV_ACC_READ, 1, 0xf0000020, 0);
            hv_stats_total(&m, &after);
            m.stats_interval = 0;
            checks++;
            if (after.wc_hits - before.wc_hits != 1 || after.wc_misses - before.wc_misses != 1)
                printf("  FAIL walk cache ASID drop: %llu hits, %llu misses, expected 1 and 1\n",
                       (unsigned long long)(after.wc_hits - before.wc_hits),
                       (unsigned long long)(after.wc_misses - before.wc_misses)), failures++;
            cpu.ttbr0_el1 = first;
            hv_tlb_flush(&cpu);
        }
        /* hv_mmu_walk brackets its own walk: an insert from a bare caller is inside the window a
           remote TLBI checks, so a drop racing it is retried (0) rather than overwritten. The
           test sets up walk_seq mid-walk for this page, as walk_begin would, and drops remotely. */
        {
            uint32_t seq = (__atomic_load_n(&cpu.pc_state->walk_seq, __ATOMIC_SEQ_CST) & ~1u) + 1;
            __atomic_store_n(&cpu.pc_state->walk_seq, seq, __ATOMIC_SEQ_CST);
            cpu.pc_state->walk_page[((seq >> 1)) & 7] = va & 0x00ffffffffffc000ull;
            checks++;
            if (hv_tlbi_drop_remote_va(&cpu, va, -1) != 0)
                printf("  FAIL bracketed walk: remote drop of a walk under way was done\n"), failures++;
            __atomic_store_n(&cpu.pc_state->walk_seq, seq + 1, __ATOMIC_SEQ_CST);
            hv_tlb_flush(&cpu);
        }
        /* The host's gate (hv_wc_gate_set) opens the cache without the per-CPU
           flag the tests arm: the flush above emptied it, so the first walk is
           a miss and the next a hit, as the counters say. */
        cpu.wc_armed = 0;
        hv_wc_gate_set(1);
        m.stats_interval = 1000000;
        HvStats gbefore, gafter;
        hv_stats_total(&m, &gbefore);
        expect("walk cache gate: first walk", &cpu, va + 0x20, HV_ACC_READ, 1, 0xe0000020, 0);
        expect("walk cache gate: hit", &cpu, va + 0x20, HV_ACC_READ, 1, 0xe0000020, 0);
        hv_stats_total(&m, &gafter);
        m.stats_interval = 0;
        checks++;
        if (gafter.wc_misses - gbefore.wc_misses != 1 || gafter.wc_hits - gbefore.wc_hits != 1)
            printf("  FAIL walk cache gate: %llu misses, %llu hits, expected 1 and 1\n",
                   (unsigned long long)(gafter.wc_misses - gbefore.wc_misses),
                   (unsigned long long)(gafter.wc_hits - gbefore.wc_hits)), failures++;
        hv_wc_gate_set(0);
        hv_wc_on = wc_on;
    }

    /* The same for another CPU's TLBI: its walk of the page goes with its TLB entry, and one that
       raced its own walk is left to it (0), as the TLB entry is. */
    {
        static HvCpu cpu4;
        hv_cpu_reset_index(&cpu4, &m, 1);
        uint64_t r = alloc_table();
        cpu4.ttbr0_el1 = r | 0x1cull << 48;
        cpu4.mair_el1 = 0x00ff;
        cpu4.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu4.sctlr_el1 |= 1;
        const uint64_t va = 0x500000000ull;
        uint64_t *leaf = map(r, 14, 48, va, 3, 0x90000000 | PAGE | AF | AP(0), 0);
        expect("remote walk cache: first walk", &cpu4, va + 0x40, HV_ACC_READ, 1, 0x90000040, 0);
        uint32_t seq = __atomic_load_n(&cpu4.pc_state->walk_seq, __ATOMIC_SEQ_CST) & ~1u;
        __atomic_store_n(&cpu4.pc_state->walk_seq, seq, __ATOMIC_SEQ_CST);
        *leaf = 0xa0000000 | PAGE | AF | AP(0);
        checks++;
        if (hv_tlbi_drop_remote_va(&cpu4, va, -1) != 1) printf("  FAIL remote walk cache drop was not done\n"), failures++;
        expect("remote walk cache: dropped", &cpu4, va + 0x40, HV_ACC_READ, 1, 0xa0000040, 0);
        /* A walk of it under way when the drop comes: the drop is left to that CPU, so the entry stays
           for it to replace itself (the TLB entry does the same). */
        expect("remote walk cache: walked again", &cpu4, va + 0x40, HV_ACC_READ, 1, 0xa0000040, 0);
        __atomic_store_n(&cpu4.pc_state->walk_seq, seq + 1, __ATOMIC_SEQ_CST); /* mid-walk, of another page */
        cpu4.pc_state->walk_page[((seq + 1) >> 1) & 7] = 0x700000000ull;
        checks++;
        if (hv_tlbi_drop_remote_va(&cpu4, va, -1) != 1) printf("  FAIL a walk of another page held up the drop\n"), failures++;
        __atomic_store_n(&cpu4.pc_state->walk_seq, seq + 1, __ATOMIC_SEQ_CST); /* and of the page itself */
        cpu4.pc_state->walk_page[((seq + 1) >> 1) & 7] = va;
        checks++;
        if (hv_tlbi_drop_remote_va(&cpu4, va, -1) != 0) printf("  FAIL a walk of the page did not hold up the drop\n"), failures++;
        __atomic_store_n(&cpu4.pc_state->walk_seq, seq + 2, __ATOMIC_SEQ_CST);
    }

    /* The walk cache's leaf check and HV_WC_CHECK: a leaf descriptor changed behind the cache
       (no TLBI) is read again on the next hit, which is then a miss and walks the tables, so
       the cache answers what they say now: an access flag xnu cleared faults, an invalidated
       PTE faults, and a remapped page gives the new pa. HV_WC_CHECK walks the hit for real
       after that and counts the stale ones it still finds, a table above the leaf pointing at
       another leaf table being what the leaf check cannot see. */
    {
        static HvCpu cpu5;
        hv_cpu_reset_index(&cpu5, &m, 1);
        cpu5.wc_armed = 1;
        uint64_t r = alloc_table();
        cpu5.ttbr0_el1 = r | 0x1dull << 48;
        cpu5.mair_el1 = 0x00ff;
        cpu5.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu5.sctlr_el1 |= 1;
        const uint64_t va = 0x600000000ull;
        uint64_t *leaf = map(r, 14, 48, va, 3, 0xb0000000 | PAGE | AF | AP(0), 0);
        int wc_on = hv_wc_on;
        hv_wc_on = 1;
        hv_wc_check_set(1);
        HvStats before, after;
        expect("walk cache check: first walk", &cpu5, va + 0x10, HV_ACC_READ, 1, 0xb0000010, 0);
        hv_stats_total(&m, &before);
        expect("walk cache check: a right hit counts nothing", &cpu5, va + 0x10, HV_ACC_READ, 1, 0xb0000010, 0);
        hv_stats_total(&m, &after);
        checks++;
        if (after.wc_check_bad - before.wc_check_bad != 0)
            printf("  FAIL walk cache check counted a right hit (%llu)\n",
                   (unsigned long long)(after.wc_check_bad - before.wc_check_bad)), failures++;
        /* The access flag cleared in the leaf, no TLBI: the hit reads it again, misses, and the
           walk faults as hardware would (access flag, level 3). The old entry stays, its leaf
           descriptor still away from the one it read. */
        *leaf = 0xb0000000 | PAGE | AP(0);
        expect("walk cache leaf: access flag cleared faults", &cpu5, va + 0x10, HV_ACC_READ, 1, 0, HV_FSC_ACCESS(3));
        /* Put back as it was: its descriptor is the cached one again and the old entry answers. */
        *leaf = 0xb0000000 | PAGE | AF | AP(0);
        expect("walk cache leaf: put back, the entry answers", &cpu5, va + 0x10, HV_ACC_READ, 1, 0xb0000010, 0);
        /* The PTE invalidated behind the cache: the hit misses and the walk faults translation. */
        *leaf = 0;
        expect("walk cache leaf: invalidated PTE faults", &cpu5, va + 0x10, HV_ACC_READ, 1, 0, HV_FSC_TRANSLATION(3));
        /* Remapped behind it: the hit misses, walks, and answers the new page, which is cached. */
        *leaf = 0xc0000000 | PAGE | AF | AP(0);
        m.stats_interval = 1000000;
        hv_stats_total(&m, &before);
        expect("walk cache leaf: remapped, the new mapping", &cpu5, va + 0x10, HV_ACC_READ, 1, 0xc0000010, 0);
        hv_stats_total(&m, &after);
        m.stats_interval = 0;
        checks++;
        if (after.wc_hits - before.wc_hits != 0 || after.wc_misses - before.wc_misses != 1 ||
            after.wc_check_bad - before.wc_check_bad != 0)
            printf("  FAIL walk cache leaf: %llu hits, %llu misses, %llu bad, expected 0, 1 and 0\n",
                   (unsigned long long)(after.wc_hits - before.wc_hits),
                   (unsigned long long)(after.wc_misses - before.wc_misses),
                   (unsigned long long)(after.wc_check_bad - before.wc_check_bad)), failures++;
        /* A table above the leaf pointing at another leaf table: the old leaf descriptor is
           still where the entry read it and still says what it read, so the hit is stale and
           answers 0xc0000010; HV_WC_CHECK walks the hit for real, finds 0xd0000010, and counts
           it. */
        uint64_t alt = alloc_table();
        host(alt)[0] = 0xd0000000 | PAGE | AF | AP(0);
        *desc_at(r, 14, 48, va, 2) = alt | 3;
        hv_stats_total(&m, &before);
        expect("walk cache check: a table above the leaf counts one", &cpu5, va + 0x10, HV_ACC_READ, 1, 0xc0000010, 0);
        hv_stats_total(&m, &after);
        checks++;
        if (after.wc_check_bad - before.wc_check_bad != 1)
            printf("  FAIL walk cache check did not count a stale hit (%llu)\n",
                   (unsigned long long)(after.wc_check_bad - before.wc_check_bad)), failures++;
        /* The check off: the same stale hit still answers from the cache (the check is diagnostic
           only), and counts nothing. */
        hv_wc_check_set(0);
        hv_stats_total(&m, &before);
        expect("walk cache check: off, the stale hit answers", &cpu5, va + 0x10, HV_ACC_READ, 1, 0xc0000010, 0);
        hv_stats_total(&m, &after);
        checks++;
        if (after.wc_check_bad - before.wc_check_bad != 0)
            printf("  FAIL walk cache check counted with it off (%llu)\n",
                   (unsigned long long)(after.wc_check_bad - before.wc_check_bad)), failures++;
        hv_wc_on = wc_on;
    }

    /* TTBR1 with TCR.A1=1: the ASID field is live, but our TLB entries are keyed by VA alone and
       user entries are dropped on the TTBR0 switch, so a changed ASID changes no translation at
       all. A changed table base drops only the kernel half, whether or not the ASID field moved
       with it; an ASID-only write drops nothing (macOS 27's first boot second rewrites TTBR1 with
       a new ASID ~16K times a second). With A1=0 the ASID field is ignored. */
    {
        static HvCpu cpu9;
        hv_cpu_reset_index(&cpu9, &m, 1);
        cpu9.el = 1;
        uint64_t r0 = alloc_table(), r1 = alloc_table(), r2 = alloc_table();
        cpu9.ttbr0_el1 = r0 | 0x22ull << 48;
        cpu9.ttbr1_el1 = r1 | 0x1234ull << 48;
        cpu9.mair_el1 = 0x00ff;
        cpu9.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37 | 1u << 22;
        cpu9.sctlr_el1 |= 1;
        const uint64_t vu = 0x710000000ull, vk = 0xffffffc060000000ull;
        map(r0, 14, 48, vu, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        map(r1, 14, 39, vk, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        map(r2, 14, 39, vk, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        uint64_t pa;
        hv_mmu_access(&cpu9, vu + 0x20, HV_ACC_READ, 1, &pa);
        hv_mmu_access(&cpu9, vk + 0x20, HV_ACC_READ, 1, &pa);
        HvTlbEntry *eu = hv_tlb_ent(&cpu9, (uint32_t)(vu >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
        HvTlbEntry *ek = hv_tlb_ent(&cpu9, (uint32_t)(vk >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
        uint64_t f3 = m.stats.flush_why[3], bfl = m.stats.ttbr1_base_flushes, afl = m.stats.ttbr1_asid_flushes;
        checks++;
        if (eu->read_tag == HV_TLB_INVALID || ek->read_tag == HV_TLB_INVALID)
            printf("  FAIL A1 setup: TLB entries not filled\n"), failures++;
        cpu9.x[1] = r2 | 0x1234ull << 48; /* base changed, ASID unchanged under A1=1 */
        checks++;
        if (hv_sysreg_msr(&cpu9, (0xC101u << 5) | 1, 0) != 0) printf("  FAIL A1 MSR TTBR1\n"), failures++;
        checks += 3;
        if (eu->read_tag == HV_TLB_INVALID) printf("  FAIL A1 base change dropped a user TLB entry\n"), failures++;
        if (ek->read_tag != HV_TLB_INVALID) printf("  FAIL A1 base change kept a kernel TLB entry\n"), failures++;
        if (m.stats.flush_why[3] - f3 != 1 || m.stats.ttbr1_base_flushes - bfl != 1 || m.stats.ttbr1_asid_flushes != afl)
            printf("  FAIL A1 base change counts: flush %llu base %llu asid %llu\n",
                   (unsigned long long)(m.stats.flush_why[3] - f3), (unsigned long long)(m.stats.ttbr1_base_flushes - bfl),
                   (unsigned long long)(m.stats.ttbr1_asid_flushes - afl)), failures++;
        hv_mmu_access(&cpu9, vk + 0x20, HV_ACC_READ, 1, &pa); /* refill the kernel entry */
        uint64_t f3b = m.stats.flush_why[3], aflb = m.stats.ttbr1_asid_flushes;
        cpu9.x[1] = r1 | 0x5678ull << 48; /* base and ASID both changed under A1=1: kernel half only */
        hv_sysreg_msr(&cpu9, (0xC101u << 5) | 1, 0);
        checks += 3;
        if (eu->read_tag == HV_TLB_INVALID) printf("  FAIL A1 base+ASID change dropped a user TLB entry\n"), failures++;
        if (ek->read_tag != HV_TLB_INVALID) printf("  FAIL A1 base+ASID change kept a kernel TLB entry\n"), failures++;
        if (m.stats.flush_why[3] - f3b != 1 || m.stats.ttbr1_asid_flushes - aflb != 1)
            printf("  FAIL A1 base+ASID change counts: flush %llu asid %llu\n", (unsigned long long)(m.stats.flush_why[3] - f3b),
                   (unsigned long long)(m.stats.ttbr1_asid_flushes - aflb)), failures++;
        hv_mmu_access(&cpu9, vk + 0x20, HV_ACC_READ, 1, &pa); /* refill the kernel entry */
        uint64_t f3d = m.stats.flush_why[3], aod = m.stats.ttbr1_asid_only;
        cpu9.x[1] = r1 | 0x9abcull << 48; /* ASID only under A1=1: nothing changes */
        hv_sysreg_msr(&cpu9, (0xC101u << 5) | 1, 0);
        checks += 3;
        if (eu->read_tag == HV_TLB_INVALID || ek->read_tag == HV_TLB_INVALID)
            printf("  FAIL A1 ASID-only change flushed the TLB\n"), failures++;
        if (m.stats.flush_why[3] != f3d) printf("  FAIL A1 ASID-only change counted a flush\n"), failures++;
        if (m.stats.ttbr1_asid_only - aod != 1)
            printf("  FAIL A1 ASID-only change not counted (asid_only %llu)\n", (unsigned long long)(m.stats.ttbr1_asid_only - aod)), failures++;
        cpu9.tcr_el1 &= ~(1ull << 22); /* A1 clear: the ASID field is ignored */
        hv_mmu_access(&cpu9, vu + 0x20, HV_ACC_READ, 1, &pa);
        hv_mmu_access(&cpu9, vk + 0x20, HV_ACC_READ, 1, &pa);
        uint64_t f3c = m.stats.flush_why[3];
        cpu9.x[1] = r1 | 0xdef0ull << 48;
        hv_sysreg_msr(&cpu9, (0xC101u << 5) | 1, 0);
        checks += 3;
        if (eu->read_tag == HV_TLB_INVALID || ek->read_tag == HV_TLB_INVALID)
            printf("  FAIL A1=0 ASID-only change flushed the TLB\n"), failures++;
        if (m.stats.flush_why[3] != f3c) printf("  FAIL A1=0 ASID-only change counted a flush\n"), failures++;
        if (m.stats.ttbr1_asid_only != aod + 1) printf("  FAIL A1=0 ASID-only change counted asid_only\n"), failures++;
    }

    /* Device translations (non-RAM leaves) are cached in the small device TLB: a second access answers
       without walking (one fill for the page), a leaf change behind its back is noticed by the
       descriptor re-read, the cached permissions are applied per access, and a page TLBI drops it. */
    {
        static HvCpu cpu10;
        hv_cpu_reset_index(&cpu10, &m, 1);
        uint64_t r = alloc_table();
        cpu10.ttbr0_el1 = r | 0x23ull << 48;
        cpu10.mair_el1 = 0x00ff;
        cpu10.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu10.sctlr_el1 |= 1;
        const uint64_t va = 0x720000000ull;
        uint64_t *leaf = map(r, 14, 48, va, 3, 0x40008000ull | PAGE | AF | AP(0), 0);
        uint64_t pa = 0;
        int si = m.stats_interval;
        m.stats_interval = 1000000;
        HvStats before, after;
        hv_stats_total(&m, &before);
        uint32_t fsc1 = hv_mmu_access(&cpu10, va + 0x40, HV_ACC_READ, 1, &pa);
        uint64_t pa1 = pa;
        uint32_t fsc2 = hv_mmu_access(&cpu10, va + 0x80, HV_ACC_WRITE, 1, &pa);
        hv_stats_total(&m, &after);
        checks += 3;
        if (fsc1 != 0 || fsc2 != 0 || pa1 != 0x40008040 || pa != 0x40008080)
            printf("  FAIL device TLB access: fsc %x/%x pa %llx/%llx\n", fsc1, fsc2, (unsigned long long)pa1, (unsigned long long)pa), failures++;
        if (after.dtlb_fills - before.dtlb_fills != 1 || after.dtlb_hits - before.dtlb_hits < 1)
            printf("  FAIL device TLB counters: fills %llu hits %llu\n",
                   (unsigned long long)(after.dtlb_fills - before.dtlb_fills), (unsigned long long)(after.dtlb_hits - before.dtlb_hits)), failures++;
        *leaf = 0x40008000ull | PAGE | AF | AP(2); /* EL1 read-only now */
        uint64_t pa2 = 0;
        uint32_t fsc3 = hv_mmu_access(&cpu10, va + 0x40, HV_ACC_WRITE, 1, &pa2);
        uint32_t fsc4 = hv_mmu_access(&cpu10, va + 0x40, HV_ACC_READ, 1, &pa2);
        checks += 3;
        if (fsc3 != HV_FSC_PERMISSION(3)) printf("  FAIL device TLB leaf change: write fsc %x\n", fsc3), failures++;
        if (fsc4 != 0 || pa2 != 0x40008040) printf("  FAIL device TLB leaf change: read fsc %x pa %llx\n", fsc4, (unsigned long long)pa2), failures++;
        hv_tlb_flush_va_page(&cpu10, va, -1);
        int anyvalid = 0;
        for (int i = 0; i < HV_DEV_TLB_ENTRIES; i++)
            if (__atomic_load_n(&cpu10.pc_state->dev_tlb[i].valid, __ATOMIC_RELAXED)) anyvalid = 1;
        checks++;
        if (anyvalid) printf("  FAIL device TLB entry survived its page TLBI\n"), failures++;
        m.stats_interval = si;
    }

    /* A TTBR1 table change without TCR.A1 (the kernel's first boot second rewrites it ~14K times a
       second): only the kernel half's TLB entries, walks and branch targets go; the user half's stay. */
    {
        static HvCpu cpu8;
        hv_cpu_reset_index(&cpu8, &m, 1);
        cpu8.wc_armed = 1;
        uint64_t r0 = alloc_table(), r1 = alloc_table();
        cpu8.ttbr0_el1 = r0 | 0x1eull << 48;
        cpu8.ttbr1_el1 = r1;
        cpu8.mair_el1 = 0x00ff;
        cpu8.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu8.sctlr_el1 |= 1;
        const uint64_t vu = 0x700000000ull, vk = 0xffffffc050000000ull;
        map(r0, 14, 48, vu, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        map(r1, 14, 39, vk, 3, 0xA0000000ull | PAGE | AF | AP(1), 0);
        int wc_on = hv_wc_on;
        hv_wc_on = 1;
        uint64_t pa;
        hv_mmu_access(&cpu8, vu + 0x20, HV_ACC_READ, 1, &pa);
        hv_mmu_access(&cpu8, vk + 0x20, HV_ACC_READ, 1, &pa);
        HvTlbEntry *eu = hv_tlb_ent(&cpu8, (uint32_t)(vu >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
        HvTlbEntry *ek = hv_tlb_ent(&cpu8, (uint32_t)(vk >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 1);
        checks += 3;
        if (eu->read_tag == HV_TLB_INVALID || ek->read_tag == HV_TLB_INVALID || cpu8.nuser_fills != 1 || cpu8.nkernel_fills != 1)
            printf("  FAIL kernel flush setup: user %llx kernel %llx fills %u/%u\n",
                   (unsigned long long)eu->read_tag, (unsigned long long)ek->read_tag, cpu8.nuser_fills, cpu8.nkernel_fills), failures++;
        uint64_t salt0 = cpu8.ijc_salt[0], salt1 = cpu8.ijc_salt[1];
        uint32_t gen0 = cpu8.wc_gen[0], gen1 = cpu8.wc_gen[1];
        hv_tlb_flush_kernel(&cpu8);
        checks += 5;
        if (eu->read_tag == HV_TLB_INVALID) printf("  FAIL kernel flush dropped a user TLB entry\n"), failures++;
        if (ek->read_tag != HV_TLB_INVALID) printf("  FAIL kernel flush kept a kernel TLB entry\n"), failures++;
        if (cpu8.nuser_fills != 1 || cpu8.nkernel_fills != 0)
            printf("  FAIL kernel flush changed the fill logs (%u/%u)\n", cpu8.nuser_fills, cpu8.nkernel_fills), failures++;
        if (cpu8.wc_gen[0] != gen0 || cpu8.wc_gen[1] == gen1)
            printf("  FAIL kernel flush dropped the wrong walk-cache half (%u/%u -> %u/%u)\n", gen0, gen1, cpu8.wc_gen[0], cpu8.wc_gen[1]), failures++;
        if (cpu8.ijc_salt[0] != salt0 || cpu8.ijc_salt[1] == salt1)
            printf("  FAIL kernel flush changed the user branch salt or kept the kernel one\n"), failures++;
        m.stats_interval = 1000000;
        HvStats before, after;
        hv_stats_total(&m, &before);
        expect("kernel flush: user walk stays cached", &cpu8, vu + 0x20, HV_ACC_READ, 1, 0xA0000020, 0);
        expect("kernel flush: kernel walk is cached again", &cpu8, vk + 0x20, HV_ACC_READ, 1, 0xA0000020, 0);
        hv_stats_total(&m, &after);
        m.stats_interval = 0;
        checks++;
        if (after.wc_hits - before.wc_hits != 1 || after.wc_misses - before.wc_misses != 1)
            printf("  FAIL kernel flush walk cache: %llu hits, %llu misses, expected 1 and 1\n",
                   (unsigned long long)(after.wc_hits - before.wc_hits), (unsigned long long)(after.wc_misses - before.wc_misses)), failures++;
        /* An overflowed kernel fill log falls back to scanning the tables, still keeping the user half. */
        hv_mmu_access(&cpu8, vk + 0x20, HV_ACC_READ, 1, &pa);
        cpu8.nkernel_fills = HV_KERNEL_FILLS + 1;
        hv_tlb_flush_kernel(&cpu8);
        checks += 3;
        if (ek->read_tag != HV_TLB_INVALID) printf("  FAIL kernel flush scan kept a kernel TLB entry\n"), failures++;
        if (eu->read_tag == HV_TLB_INVALID) printf("  FAIL kernel flush scan dropped a user TLB entry\n"), failures++;
        if (cpu8.nkernel_fills != 0 || cpu8.nuser_fills != 1)
            printf("  FAIL kernel flush scan changed the fill logs (%u/%u)\n", cpu8.nuser_fills, cpu8.nkernel_fills), failures++;
        hv_wc_on = wc_on;
    }

    /* HV_SWITCH_FLUSH=2's check: every entry the CPU holds is walked again in its own space, the live TLB's
       included, and what the tables no longer say counts. Its window (walk_seq odd) covers all of it, so no
       remote TLBI acts on a half-walked TLB: a drop arriving meanwhile is left to this CPU. Afterwards the
       window is shut again, which a check that opened one and never closed, or the other way round, would show. */
    {
        static HvCpu cpu6;
        hv_cpu_reset_index(&cpu6, &m, 1);
        uint64_t r = alloc_table();
        cpu6.ttbr0_el1 = r | 0x1eull << 48;
        cpu6.mair_el1 = 0x00ff;
        cpu6.tcr_el1 = 16 | 2u << 14 | 25u << 16 | 1u << 30 | 5ull << 32 | 1ull << 37;
        cpu6.sctlr_el1 |= 1;
        const uint64_t va = 0x700000000ull;
        /* A page inside this machine's RAM (0x80000000..), so the entry's addend is a host address the check
           can match a walk against. */
        uint64_t *leaf = map(r, 14, 48, va, 3, PT_PA | PAGE | AF | AP(1), 0);
        uint64_t host_page = PT_PA;
        HvTlbEntry *e = hv_tlb_ent(&cpu6, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
        e->read_tag = e->write_tag = va - HV_TLB_ADJ;
        e->addend = (int64_t)((uintptr_t)(m.ram[0].host + (host_page - m.ram[0].pa)) - va);
        cpu6.user_fills[cpu6.nuser_fills++] = hv_tlb_code((uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
        checks++;
        if (hv_tlb_check_all(&cpu6) != 0) printf("  FAIL switch-flush check counted a current entry\n"), failures++;
        checks++;
        if (cpu6.pc_state->walk_depth != 0 || (__atomic_load_n(&cpu6.pc_state->walk_seq, __ATOMIC_SEQ_CST) & 1))
            printf("  FAIL switch-flush check left its walk window open (depth %u, seq %u)\n",
                   cpu6.pc_state->walk_depth, __atomic_load_n(&cpu6.pc_state->walk_seq, __ATOMIC_SEQ_CST)), failures++;
        /* The leaf now maps another page: the entry is out of date, and the check says so. */
        *leaf = (PT_PA + (2ull << HV_TLB_PAGE_BITS)) | PAGE | AF | AP(1);
        checks++;
        if (hv_tlb_check_all(&cpu6) != 1) printf("  FAIL switch-flush check did not count an out-of-date entry\n"), failures++;
        checks++;
        if (cpu6.pc_state->walk_depth != 0 || (__atomic_load_n(&cpu6.pc_state->walk_seq, __ATOMIC_SEQ_CST) & 1))
            printf("  FAIL switch-flush check left its walk window open after a bad entry (depth %u, seq %u)\n",
                   cpu6.pc_state->walk_depth, __atomic_load_n(&cpu6.pc_state->walk_seq, __ATOMIC_SEQ_CST)), failures++;
        /* A TLBI arriving while the check runs is raced: its window says a walk is under way (HV_WALK_ANY, the
           process-switch kind), so the drop is left to this CPU rather than clearing an entry under the walk. */
        {
            uint32_t seq = __atomic_load_n(&cpu6.pc_state->walk_seq, __ATOMIC_SEQ_CST) & ~1u;
            cpu6.pc_state->walk_page[(seq >> 1) & 7] = ~0ull;
            __atomic_store_n(&cpu6.pc_state->walk_seq, seq + 1, __ATOMIC_SEQ_CST);
            hv_knob[HV_K_WALKLOG] = 1;
            int r2 = hv_tlbi_drop_remote_va(&cpu6, va, -1);
            __atomic_store_n(&cpu6.pc_state->walk_seq, seq + 2, __ATOMIC_SEQ_CST);
            hv_knob[HV_K_WALKLOG] = 0;
            checks++;
            if (r2 != 0) printf("  FAIL a drop was done during a check's window\n"), failures++;
        }
    }

    /* A whole-TLB flush clears every entry it cannot vouch for. Its fill log is written by tlb_fill and by a
       process switch's restore; a restore that runs past HV_USER_FILLS used to be written past the array, and the
       flush then cleared the slot that garbage named and left the restored entries live -- a flush that does not
       flush, which at the ~800 a second a macOS 27 boot sends leaves stale translations in use. The log must stop
       at the array (with the count one past the cap as the "clear everything" marker), and a log holding a code
       that is not a TLB slot makes the flush clear all four tables rather than trust it. */
    {
        static HvCpu cpu7;
        hv_cpu_reset_index(&cpu7, &m, 1);
        const uint64_t va = 0x900000000ull;
        uint32_t code = hv_tlb_code((uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
        HvTlbEntry *e = &cpu7.tlb[0] + code;
        e->read_tag = e->write_tag = va - HV_TLB_ADJ;
        e->addend = 0;
        /* A log written the way the fill writes it, twice with the code and once with the marker: the array is not
           written past its end and the count ends one past the cap, which is what makes the flush clear all four
           tables. */
        cpu7.nuser_fills = HV_USER_FILLS - 1;
        cpu7.user_fills[HV_USER_FILLS - 1] = code;
        cpu7.nuser_fills++;
        if (cpu7.nuser_fills < (uint32_t)HV_USER_FILLS) cpu7.user_fills[cpu7.nuser_fills] = code;
        if (cpu7.nuser_fills <= (uint32_t)HV_USER_FILLS) cpu7.nuser_fills++;
        checks++;
        if (cpu7.nuser_fills != (uint32_t)HV_USER_FILLS + 1)
            printf("  FAIL a full fill log was not marked (%u)\n", cpu7.nuser_fills), failures++;
        hv_tlb_flush(&cpu7);
        checks++;
        if (e->read_tag != HV_TLB_INVALID)
            printf("  FAIL a flush left the entry live with its log full\n"), failures++;
        checks++;
        if (cpu7.nuser_fills || cpu7.nkernel_fills)
            printf("  FAIL a flush left the fill logs set (%u, %u)\n", cpu7.nuser_fills, cpu7.nkernel_fills), failures++;
        /* A log whose code is not a slot: the flush clears the tables instead of clearing that "entry". */
        HvTlbEntry *f = &cpu7.tlb[0] + code;
        f->read_tag = f->write_tag = va - HV_TLB_ADJ;
        f->addend = 0;
        cpu7.nuser_fills = 1;
        cpu7.user_fills[0] = HV_TLB_SIZE * 4u + 8; /* past the array of entries */
        hv_tlb_flush(&cpu7);
        checks++;
        if (f->read_tag != HV_TLB_INVALID)
            printf("  FAIL a flush trusted a log code that is not a TLB slot\n"), failures++;
    }

    /* macOS 27's iBootStage1 asserts usable RAM is at least 2 GB; the image's linked base is
       0x7006c000 and the check is the block at image+0xedbc. A 2 GB guest (below 2 GB + 10 MB)
       has its cbz replaced with a nop, while 3 GB, another build or the stock bytes are left. */
    {
        static uint8_t iboot[0x7ae00];
        memset(iboot, 0, sizeof iboot);
        memcpy(iboot + 0x6c000 + 0x280, "iBootStage1 for vma2", 20);
        memcpy(iboot + 0x6c000 + 0x300, "mBoot-20457.41.3", 16);
        /* Another build of the same mBoot-20457 with the same check bytes (27.3's .61.4) patches too. */
        static const uint8_t sig[8] = {0x08, 0xfc, 0x5f, 0xd3, 0xa8, 0x06, 0x00, 0xb4};
        uint8_t *at = iboot + 0x6c000 + 0xedbc;
        memcpy(at, sig, sizeof sig);
        checks++;
        if (!hv_iboot_stage1_patch(iboot, 0x80000000ull, 0x70000000ull))
            printf("  FAIL iBootStage1 patch did not match the mBoot-20457 image\n"), failures++;
        uint32_t patched;
        memcpy(&patched, at + 4, sizeof patched);
        checks++;
        if (patched != 0xd503201fu)
            printf("  FAIL iBootStage1 patch left the branch as %08x\n", patched), failures++;
        checks++;
        if (hv_iboot_stage1_patch(iboot, 0x80000000ull, 0x70000000ull))
            printf("  FAIL iBootStage1 patch matched twice\n"), failures++;
        memcpy(at, sig, sizeof sig);
        checks++;
        if (hv_iboot_stage1_patch(iboot, 0x80a00000ull, 0x70000000ull))
            printf("  FAIL iBootStage1 patch touched a 3 GB guest\n"), failures++;
        memcpy(at, sig, sizeof sig);
        memcpy(iboot + 0x6c000 + 0x300, "mBoot-20457.61.4", 16);
        checks++;
        if (!hv_iboot_stage1_patch(iboot, 0x80000000ull, 0x70000000ull))
            printf("  FAIL iBootStage1 patch did not match another mBoot-20457 build\n"), failures++;
        memcpy(at, sig, sizeof sig);
        memcpy(iboot + 0x6c000 + 0x300, "mBoot-99999.00.0", 16);
        checks++;
        if (hv_iboot_stage1_patch(iboot, 0x80000000ull, 0x70000000ull))
            printf("  FAIL iBootStage1 patch matched another build\n"), failures++;

        /* iBootStage2 replaces Stage1 at the same base and repeats the check somewhere in
           its own image: the page scanner patches the LSR/CBZ pair wherever it sits. */
        static const uint8_t sig2[8] = {0x08, 0xfc, 0x5f, 0xd3, 0xa8, 0x06, 0x00, 0xb4};
        uint8_t *check = iboot + 0x4000 + 0x124;
        memcpy(iboot + 0x6c000 + 0x300, "mBoot-20457.61.4", 16);
        memcpy(check, sig2, sizeof sig2);
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70004000ull) != 1)
            printf("  FAIL iBootStage2 page patch did not match the check\n"), failures++;
        uint32_t got = 0;
        memcpy(&got, check + 4, sizeof got);
        checks++;
        if (got != 0xd503201fu)
            printf("  FAIL iBootStage2 page patch left the branch as %08x\n", got), failures++;
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70004000ull))
            printf("  FAIL iBootStage2 page patch matched twice\n"), failures++;
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0xc0000000ull, 0x70000000ull, 0x70004000ull))
            printf("  FAIL iBootStage2 page patch touched a 3 GB guest\n"), failures++;
        /* Sequoia's iBoot (iBoot-11881) boots at 2 GB already and is not patched. */
        memcpy(iboot + 0x6c000 + 0x300, "iBoot-11881.140.96", 18);
        memcpy(check, sig2, sizeof sig2);
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70004000ull))
            printf("  FAIL iBoot page patch touched Sequoia's iBoot\n"), failures++;
        memcpy(iboot + 0x6c000 + 0x300, "mBoot-20457.61.4", 16);
        memcpy(check, sig2, sizeof sig2);

        /* macOS 27.3's iBootStage2 also panics at 2 GB in its region allocator
           (iBoot Panic 12fee2c9d9c358a:703): the page scanner moves the free span to
           [0xD1400000, 0xE0A00000) and cuts the kernelcache reservation from 480 MB to
           128 MB. The stage's check and kernelcache request share a page; the free-span
           init is on another page. Each sequence is matched by its exact instructions. */
        static const uint32_t free_init[3] = {0x52ae1408u, 0x8b080261u, 0x52bd1520u};
        static const uint32_t free_new[3] = {0x52ae1408u, 0x8b080261u, 0x52ba2800u};
        static const uint32_t kcache_init[3] = {0x52803f40u, 0x52a3c001u, 0xd2800002u};
        static const uint32_t kcache_new[3] = {0x52803f40u, 0x52a10001u, 0xd2800002u};
        uint8_t *kc0 = iboot + 0x4000 + 0x200;
        uint8_t *fr = iboot + 0x8000 + 0x100;
        uint8_t *kc = iboot + 0x8000 + 0x200;
        memcpy(kc0, kcache_init, sizeof kcache_init);
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70004000ull) != 2)
            printf("  FAIL iBootStage2 page patch did not patch the check and kernelcache reservation\n"), failures++;
        checks++;
        if (memcmp(kc0, kcache_new, sizeof kcache_new) != 0)
            printf("  FAIL iBootStage2 page patch left the kernelcache reservation wrong\n"), failures++;
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70004000ull))
            printf("  FAIL iBootStage2 check/kernelcache patch matched twice\n"), failures++;
        memset(kc0, 0, sizeof kcache_init);
        memcpy(check, sig2, sizeof sig2);
        memcpy(kc, kcache_init, sizeof kcache_init);
        memcpy(fr, free_init, sizeof free_init);
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70008000ull) != 2)
            printf("  FAIL iBootStage2 allocator patch did not patch the free span and kernelcache reservation\n"), failures++;
        checks++;
        if (memcmp(fr, free_new, sizeof free_new) != 0)
            printf("  FAIL iBootStage2 free-span patch left the wrong span\n"), failures++;
        checks++;
        if (memcmp(kc, kcache_new, sizeof kcache_new) != 0)
            printf("  FAIL iBootStage2 allocator patch left the kernelcache reservation wrong\n"), failures++;
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70008000ull))
            printf("  FAIL iBootStage2 allocator patch matched twice\n"), failures++;
        memcpy(fr, free_init, sizeof free_init);
        memcpy(kc, kcache_init, sizeof kcache_init);
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0xc0000000ull, 0x70000000ull, 0x70008000ull))
            printf("  FAIL iBootStage2 allocator patch touched a 3 GB guest\n"), failures++;
        checks++;
        if (memcmp(fr, free_init, sizeof free_init) != 0 || memcmp(kc, kcache_init, sizeof kcache_init) != 0)
            printf("  FAIL iBootStage2 allocator patch changed a 3 GB guest's bytes\n"), failures++;
        /* Sequoia's iBoot gets neither allocator patch either. */
        memcpy(iboot + 0x6c000 + 0x300, "iBoot-11881.140.96", 18);
        memcpy(fr, free_init, sizeof free_init);
        memcpy(kc, kcache_init, sizeof kcache_init);
        checks++;
        if (hv_iboot_patch_low_ram_page(iboot, 0x80000000ull, 0x70000000ull, 0x70008000ull))
            printf("  FAIL iBootStage2 allocator patch touched Sequoia's iBoot\n"), failures++;
        checks++;
        if (memcmp(fr, free_init, sizeof free_init) != 0 || memcmp(kc, kcache_init, sizeof kcache_init) != 0)
            printf("  FAIL iBootStage2 allocator patch changed Sequoia's iBoot bytes\n"), failures++;
        memcpy(iboot + 0x6c000 + 0x300, "mBoot-20457.61.4", 16);
        memset(fr, 0, sizeof free_init);
        memset(kc, 0, sizeof kcache_init);
    }

    /* ASIDE1 names one address space: the live user TLB holds only the running space's entries, so
       an ASIDE1 for another ASID must leave them alone (it still drops that ASID's stash, walks and
       branch-cache targets); an ASIDE1 for the running space drops them. It used to flush every
       live user entry for any ASID. */
    {
        static HvMachine ma;
        static HvCpu ca, unused;
        checks++;
        if (hv_machine_init(&ma, 1u << 20) != 0) printf("  FAIL ASIDE1 scope: machine\n"), failures++;
        else {
            hv_cpu_reset_index(&ca, &ma, 0);
            hv_cpu_reset_index(&unused, &ma, 1);
            (void)unused;
            ca.tcr_el1 = 0; /* ASIDs live in TTBR0 (TCR.A1 clear) */
            ca.ttbr0_el1 = (0x31ull << 48) | 0x80000000ull;
            hv_ijc_switch(&ca);
            const uint64_t va = 0x100004000ull;
            HvTlbEntry *e = hv_tlb_ent(&ca, (uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
            e->read_tag = va - HV_TLB_ADJ;
            e->addend = 0;
            e->write_tag = HV_TLB_INVALID;
            e->exec_tag = HV_TLB_INVALID;
            ca.user_fills[0] = hv_tlb_code((uint32_t)(va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1), 0);
            ca.nuser_fills = 1;
            HvPerCpu *p = ca.pc_state;
            p->stash[0].ttbr0 = (0x42ull << 48) | 0x4000ull;
            p->stash[0].n = 1;
            p->stash[0].gen = 0;
            p->stash[0].saved_gen = 0;
            p->stash[0].used = 1;
            p->stash[0].ent[0] = (HvTlbEntry){.read_tag = 0x200004000ull - HV_TLB_ADJ, .write_tag = HV_TLB_INVALID,
                                              .exec_tag = HV_TLB_INVALID};
            ca.el = 1;
            ca.x[1] = 0x42ull << 48; /* tlbi aside1is, x1: another address space */
            hv_sysreg_sys(&ca, 0xd5088141u, 0);
            checks++;
            if (e->read_tag == HV_TLB_INVALID)
                printf("  FAIL ASIDE1: the running space's live entry was dropped by another ASID's TLBI\n"), failures++;
            checks++;
            if (p->stash[0].gen == p->stash[0].saved_gen)
                printf("  FAIL ASIDE1: the named ASID's stashed entries were not dropped\n"), failures++;
            ca.x[1] = 0x31ull << 48; /* the running space's own ASIDE1 */
            hv_sysreg_sys(&ca, 0xd5088141u, 0);
            checks++;
            if (e->read_tag != HV_TLB_INVALID)
                printf("  FAIL ASIDE1: the running space's own TLBI kept its live entry\n"), failures++;
            hv_machine_free(&ma);
        }
    }

    /* HV_TLBI_DEFER: a broadcast TLBI's acknowledgement wait is deferred to the guest DSB. Two
       TLBIs post onto the same list (one wait); hv_tlbi_sync_pending drains it; with the knob off
       the wait happens at the TLBI itself and leaves nothing pending. */
    {
        static HvMachine mb;
        static HvCpu pa, pb;
        int saved = hv_knob[HV_K_TLBIDEFER];
        checks++;
        if (hv_machine_init(&mb, 1u << 20) != 0) printf("  FAIL TLBI defer: machine\n"), failures++;
        else {
            hv_cpu_reset_index(&pa, &mb, 0);
            hv_cpu_reset_index(&pb, &mb, 1);
            pa.tcr_el1 = 0;
            pa.ttbr0_el1 = 0x11ull << 48;
            hv_ijc_switch(&pa);
            pb.tcr_el1 = 0;
            pb.ttbr0_el1 = 0x22ull << 48;
            hv_ijc_switch(&pb);
            __atomic_store_n(&pb.pc_state->tlb_live, 0, __ATOMIC_SEQ_CST); /* parked: a sync costs nothing */
            mb.stats_interval = 1000000;
            hv_knob[HV_K_TLBIDEFER] = 1;
            pa.el = 1;
            pa.x[1] = 0x22ull << 48;
            hv_sysreg_sys(&pa, 0xd5088141u, 0); /* tlbi aside1is: posted to CPU 1, wait deferred */
            checks += 3;
            if (pa.tlbi_pend != pa.npend_sync || pa.npend_sync == 0)
                printf("  FAIL TLBI defer: the posted wait was not recorded (%llu, %llu)\n",
                       (unsigned long long)pa.tlbi_pend, (unsigned long long)pa.npend_sync), failures++;
            if (pb.pc_state->nreq == 0)
                printf("  FAIL TLBI defer: the broadcast was not posted to the other CPU\n"), failures++;
            HvStats st;
            hv_stats_total(&mb, &st);
            if (st.tlbi_deferred == 0)
                printf("  FAIL TLBI defer: tlbi_deferred not counted\n"), failures++;
            uint32_t n1 = pa.npend_sync;
            hv_sysreg_sys(&pa, 0xd5088141u, 0); /* a second TLBI batches onto the same list */
            checks++;
            if (pa.npend_sync != n1 + 1)
                printf("  FAIL TLBI defer: a second TLBI was not batched (%u -> %u)\n", n1, pa.npend_sync), failures++;
            hv_tlbi_sync_pending(&pa);
            checks++;
            if (pa.tlbi_pend != 0 || pa.npend_sync != 0)
                printf("  FAIL TLBI defer: hv_tlbi_sync_pending left the list non-empty\n"), failures++;
            hv_cpu_process_requests(&pb); /* the parked CPU catches up when it runs */
            pb.pc_state->nreq = 0;
            pb.pc_state->req_flags = 0;
            hv_knob[HV_K_TLBIDEFER] = 0;
            hv_sysreg_sys(&pa, 0xd5088141u, 0);
            checks++;
            if (pa.tlbi_pend != 0 || pa.npend_sync != 0)
                printf("  FAIL TLBI defer: with the knob off something stayed pending\n"), failures++;
            hv_knob[HV_K_TLBIDEFER] = saved;
            mb.stats_interval = 0;
            hv_machine_free(&mb);
        }
    }

    printf("%d checks, %d failures\n", checks, failures);
    return failures != 0;
}

#include "legacy_vmm.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "machine.h"
#include "mmu.h"
#include "jit_image.h"
#include "trans_cache.h"

/* Account compatibility, from liukaixiang817/Henge's codex/icloud-macos15-26-27 (7fbc865). XNU's
   `vmm-present` sysctl handler computes "is this a virtual machine" once per call, in the guarded
   CSET at the end of its shape taken from the kernel's own hw.optional.hv. Apple's account,
   activation and cloud daemons read it and take the virtual-machine path; every other caller reads
   it too and must keep the true answer, so the replacement is made only for the process names in
   legacy_vmm_policy.c, inside this one instruction.

   Two facts come from the guest itself, not from a table of kernels, so the answer survives a macOS
   update: the handler is recognised by its 26-instruction shape and by the "vmm-present" string its
   own ADRP/ADD pair names, and the caller by the process name fields found in its proc_t (the offset
   of those fields moves between releases, so it is scanned for once and remembered).

   Nothing is patched on disk, in the kernel's files, in SIP, in the boot policy or in any Apple
   private flag: the guest's memory is not written either. The translator emits a helper at that one
   instruction, and the helper puts back the instruction's own result or the policy's 0. */

static int read_virtual(HvCpu *c, uint64_t va, void *out, size_t n, int el) {
    for (size_t i = 0; i < n;) {
        HvWalk w;
        hv_mmu_walk(c, va + i, HV_ACC_READ, el, &w);
        if (w.fsc) return 0;
        size_t part = 0x4000 - ((va + i) & 0x3fff);
        if (part > n - i) part = n - i;
        const void *p = hv_phys_ptr(c->m, w.pa, part);
        if (!p) return 0;
        memcpy((uint8_t *)out + i, p, part);
        i += part;
    }
    return 1;
}

static int read_kernel(HvCpu *c, uint64_t va, void *out, size_t n) {
    return va >> 40 == 0xfffffe && read_virtual(c, va, out, n, 1);
}

/* As much of a kernel buffer as its pages allow: the end of a proc_t may sit in a page that is not
   mapped for reading, and the part before it is still worth having. */
static size_t read_kernel_up_to(HvCpu *c, uint64_t va, void *out, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t part = 0x4000 - ((va + i) & 0x3fff);
        if (part > n - i) part = n - i;
        if (!read_kernel(c, va + i, (uint8_t *)out + i, part)) break;
        i += part;
    }
    return i;
}

/* One line per process the policy answers for, so a field log shows what it reached. */
static pthread_mutex_t scope_lock = PTHREAD_MUTEX_INITIALIZER;
static char scope_names[64][33];
static unsigned scope_count;
/* The hook saw the kernel's own answer 0 at the handler: it is not the vmm-present handler, and it
   leaves every site alone from then on. Cleared for each new boot (hv_legacy_vmm_configure), so one
   release's shape does not turn the hook off for every later machine in the same app run. */
static int refused;

static void log_scope(const char *caller, unsigned truth, unsigned result) {
    pthread_mutex_lock(&scope_lock);
    unsigned i = 0;
    for (; i < scope_count; i++)
        if (!strcmp(caller, scope_names[i])) break;
    if (i == scope_count && i < sizeof scope_names / sizeof *scope_names) {
        memcpy(scope_names[scope_count++], caller, strlen(caller) + 1);
        /* The kernel's own answer beside the one the policy gives: the two together say whether a
           caller was routed, kept the truth, or -- the case worth seeing -- was given 0 when the
           kernel itself had said 1, which is a caller this hook should not have touched. */
        fprintf(stderr, "hengevm: account compatibility: %s reads VMM=%u (the kernel's own answer was %u)\n", caller, result, truth);
    }
    pthread_mutex_unlock(&scope_lock);
}

/* The instruction: CSET w8, ne after CMP w8, #0. Every other register, flag, memory and SYSCTL_OUT
   effect stays as it was, including callers the policy does not route. */
static void legacy_apply(HvCpu *c) {
    unsigned result = (c->nzcv & (1u << 30)) == 0;
    unsigned truth = result;
    uint64_t proc = 0;
    size_t comm = __atomic_load_n(&c->m->compat_proc_comm, __ATOMIC_ACQUIRE);
    /* The kernel's own answer at this instruction decides whether the hook is even in the right place.
       The vmm-present handler runs on a virtual platform, so its own CSET yields 1 there; an answer of
       0 means this site is not that handler (the relaxed shape matched a neighbouring one on another
       release, or the kernel is already reporting bare metal), and answering 0 at such a site changes
       something the guest needs left alone -- on macOS 27.3 that showed up as every process reading
       VMM=0 and the boot dying in Image4's manifest check. Once seen, the hook steps out of the way of
       every site for the rest of the boot and says so. */
    if (!result) {
        if (!__atomic_exchange_n(&refused, 1, __ATOMIC_ACQ_REL))
            fprintf(stderr, "hengevm: account compatibility: the kernel's own answer at the block %llx (the handler "
                            "at %llx) is 0, so this is not the vmm-present handler; the hook is leaving every site "
                            "alone\n", (unsigned long long)c->pc,
                    (unsigned long long)__atomic_load_n(&c->m->compat_pc, __ATOMIC_ACQUIRE));
        c->x[8] = result;
        return;
    }
    /* x19 holds this call's process in the measured handlers. Read it as a pointer and check the
       result is a kernel address too, so a handler that keeps something else in x19 on another
       release simply keeps the truthful answer instead of scanning the wrong buffer. */
    if (c->el != 1 || !read_kernel(c, c->x[19], &proc, sizeof proc) ||
        (proc >> 40) != 0xfffffe || !proc) {
        c->x[8] = result;
        return;
    }
    uint8_t fields[HV_LEGACY_PROC_SCAN]; /* one proc_t: the next allocation's name is not this caller's */
    size_t want = comm && comm + 17 + 33 <= sizeof fields ? comm + 17 + 33 : sizeof fields;
    size_t got = read_kernel_up_to(c, proc, fields, want);
    if (comm) {
        char caller[33];
        if (hv_legacy_vmm_process_name_at(fields, got, comm, caller)) {
            /* The offset is known and this process really carries its name there. */
            const char *name = NULL;
            if (hv_legacy_vmm_process_at(fields, got, comm, &name)) result = 0;
            log_scope(caller, truth, result);
            c->x[8] = result;
            return;
        }
        if (got < comm + 17 + 33) { /* the fields ran off the readable part: keep the truth */
            c->x[8] = result;
            return;
        }
        /* The cached offset does not fit this process. It was taken from a first caller whose
           buffer was not the proc_t the hook expects (or from a stale scan), and keeping it
           would misroute every later caller, akd included. Forget it and look again below. */
        __atomic_store_n(&c->m->compat_proc_comm, 0, __ATOMIC_RELEASE);
        if (got < sizeof fields) {
            got = read_kernel_up_to(c, proc, fields, sizeof fields);
            if (got < comm + 17 + 33 && got < sizeof fields) { /* nothing more to scan */
                /* fall through with what was read; the scan below refuses short buffers */
            }
        }
    }
    /* No trusted offset yet: find the name fields in this caller's own proc_t and keep the offset
       for every later call. The read is one proc_t, short of the next allocation, so the pair can
       only be this caller's own name; the pair check inside the scan is what makes an offset
       believable. */
    {
        size_t found = hv_legacy_vmm_find_offset(fields, got);
        if (found) {
            __atomic_store_n(&c->m->compat_proc_comm, found, __ATOMIC_RELEASE);
            result = 0;
            char caller[33];
            if (hv_legacy_vmm_process_name_at(fields, got, found, caller)) log_scope(caller, truth, result);
        }
    }
    c->x[8] = result;
}

/* The address an ADRP/ADD pair at `at` builds, resolved only if it names the vmm-present key. */
static int names_vmm_present(HvCpu *c, const uint8_t *code, size_t at, uint64_t base) {
    uint32_t adrp, add;
    memcpy(&adrp, code + at, 4);
    memcpy(&add, code + at + 4, 4);
    if ((adrp & 0x9f00001f) != 0x90000000 || (add & 0xffc003ff) != 0x91000000) return 0;
    int64_t imm = ((adrp >> 5 & 0x7ffff) << 2) | (adrp >> 29 & 3);
    if (imm & (1 << 20)) imm -= 1 << 21;
    uint64_t key = ((base + at) & ~0xfffull) + imm * 4096 + (add >> 10 & 0xfff);
    char text[12];
    return read_kernel(c, key, text, sizeof text) && !memcmp(text, "vmm-present", 12);
}

/* A later kernel may reshape the handler around the answer. Two facts still name it: the answer
   instruction follows CMP w8, #0, and an ADRP/ADD pair in the same window builds the vmm-present
   key. Used only when the exact shape above does not match, so a reshaped release keeps the hook. */
static int relaxed_handler(HvCpu *c, uint64_t va) {
    uint8_t code[104];
    if (!read_kernel(c, va, code, sizeof code)) return 0;
    uint32_t before;
    memcpy(&before, code + 52, 4);
    if (before != 0x7100011f) return 0; /* CMP w8, #0 */
    for (size_t at = 0; at + 8 <= 56; at += 4) {
        if (!names_vmm_present(c, code, at, va)) continue;
        /* The pair must be the last thing built into x0 before the answer: if another ADRP x0
           follows it, the vmm-present key belongs to earlier code in the window (for example the
           tail of the sysctl registration above this handler), not to this CSET, and this site is
           not the handler. */
        int shadowed = 0;
        for (size_t later = at + 8; later < 56; later += 4) {
            uint32_t op;
            memcpy(&op, code + later, 4);
            if ((op & 0x9f00001fu) == 0x90000000u) { shadowed = 1; break; } /* ADRP x0 */
        }
        if (!shadowed) return 1;
    }
    return 0;
}

int hv_legacy_vmm_handle(HvCpu *cpu, uint64_t pc) {
    if (!cpu || cpu->el != 1) return 0;
    HvMachine *m = cpu->m;
    /* One handler per boot: once it is found, no other CSET is it, and every re-translation of the
       same site is answered without touching guest memory again. */
    uint64_t known = __atomic_load_n(&m->compat_pc, __ATOMIC_ACQUIRE);
    if (known) return known == pc;
    if (pc >> 40 != 0xfffffe || pc < 56) return 0;
    uint64_t va = pc - 56;
    uint8_t code[104];
    int strict = read_kernel(cpu, va, code, sizeof code) && hv_legacy_vmm_match(code, sizeof code) &&
                 names_vmm_present(cpu, code, 28, va);
    if (!strict && !relaxed_handler(cpu, va)) return 0;
    if (__atomic_exchange_n(&m->compat_pc, pc, __ATOMIC_ACQ_REL) != pc) {
        fprintf(stderr, "hengevm: account compatibility: the verified VMM answer is in use (handler at %llx, %s shape)\n",
                (unsigned long long)pc, strict ? "the exact" : "a reshaped");
        /* The handler is the boot's text anchor: where the guest's kernel image sits this boot.
           The translation cache records plans under it, and plans from an earlier boot replay with
           their guest addresses moved by the difference between the two images' positions. */
        __atomic_store_n(&m->text_anchor, pc, __ATOMIC_RELEASE);
        hv_trans_cache_set_anchor(&m->trans_cache, pc);
        /* The placed-code image (HV_JIT_IMAGE): from here the slide to the boot that recorded it
           is known, which is what its pool values and exit targets move by. The restore runs at
           the next stop-the-world flush, with every CPU parked (core/jit_image.c). */
        hv_jit_image_ask(m);
    }
    return 1;
}

void hv_legacy_vmm_configure(HvMachine *m) {
    if (!m) return;
    scope_count = 0;
    __atomic_store_n(&refused, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&m->compat_proc_comm, 0, __ATOMIC_RELEASE);
    /* HV_LEGACY_VMM=0 leaves the guest's answer untouched (the matcher stays NULL, so the
       translator never emits the helper). This is the one-knob test for a guest that stops
       with the hook on: the same build boots with the hook off, and the log says which ran. */
    const char *off = getenv("HV_LEGACY_VMM");
    if (off && (!strcmp(off, "0") || !strcmp(off, "off"))) {
        m->compat_match = NULL;
        m->compat_apply = NULL;
        __atomic_store_n(&m->compat_pc, 0, __ATOMIC_RELEASE);
        fprintf(stderr, "hengevm: account compatibility: off (HV_LEGACY_VMM=0)\n");
        return;
    }
    m->compat_match = hv_legacy_vmm_handle;
    m->compat_apply = legacy_apply;
}

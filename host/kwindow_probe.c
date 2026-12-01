/* Measuring for a direct-mapped window onto the guest kernel's memory (issue #2): how big a reservation this process
   gets in one piece, what aliasing one guest RAM page into it costs (vm_remap, as the JIT's two views use) with tens of
   thousands of such pages in place, what taking one back costs, and what a fault that maps its page on first touch costs
   from the faulting load to the load's retry. hv_kwindow_probe runs it once and returns one line for the log; it puts
   back the signal handlers it borrows and everything it maps. Run with no other thread faulting on purpose (before the
   machine starts), and never while a debugger is attached (it would take each fault first). */
#include "kwindow_probe.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/vm_map.h> /* vm_remap: mach_vm.h is absent from the iOS SDK */
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define PAGE ((size_t)16384)
#define RAM_BYTES ((size_t)512 << 20)
#define MAPS 20000u   /* pages aliased into the window at once, about what the guest kernel touched in a lab benchmark */
#define MORE 2000u    /* timed again with MAPS of them in place */
#define FAULTS 4000u

static uint8_t *window, *ram;
static size_t window_bytes;
static volatile uint64_t faults_seen;

static double us(uint64_t ticks) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)ticks * tb.numer / tb.denom / 1000.0;
}

/* The window slot for the i-th page: spread over the reservation, as kernel pages spread over 1 GB regions. */
static uint8_t *slot(uint32_t i) {
    uint64_t pages = window_bytes / PAGE;
    return window + ((uint64_t)i * 2654435761u % pages) * PAGE;
}

static int alias(uint8_t *at, uint8_t *src) {
    vm_address_t dst = (vm_address_t)at;
    vm_prot_t cur, max;
    return vm_remap(mach_task_self(), &dst, PAGE, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), (vm_address_t)src, FALSE, &cur, &max,
                    VM_INHERIT_NONE) == KERN_SUCCESS && dst == (vm_address_t)at ? 0 : -1;
}

/* Back to reserved and empty, keeping the reservation whole. */
static int unalias(uint8_t *at, size_t bytes) {
    return mmap(at, bytes, PROT_NONE, MAP_FIXED | MAP_PRIVATE | MAP_ANON, -1, 0) == at ? 0 : -1;
}

/* A fault in the window: alias its page and go back to the load, which then runs again; elsewhere, not ours. */
static struct sigaction old_segv, old_bus;
static int fault_maps = 1;
static void on_fault(int sig, siginfo_t *info, void *context) {
    uint8_t *at = info->si_addr;
    if (at >= window && at < window + window_bytes) {
        uint8_t *page = window + ((size_t)(at - window) & ~(PAGE - 1));
        faults_seen++;
        if (fault_maps) {
            if (alias(page, ram + (size_t)(page - window) % RAM_BYTES / PAGE * PAGE) == 0) return;
        } else {
            ucontext_t *uc = context; /* skip the load instead: the bare cost of taking a fault and coming back */
#if defined(__arm64__)
            uc->uc_mcontext->__ss.__pc += 4;
#endif
            return;
        }
    }
    struct sigaction *old = sig == SIGBUS ? &old_bus : &old_segv;
    sigaction(sig, old, NULL); /* someone else's fault: as before */
}

const char *hv_kwindow_probe(void) {
    static char line[512];
    /* The biggest power-of-two reservation, up to 1 TB. */
    window_bytes = 0;
    for (size_t gb = 1024; gb >= 4 && !window_bytes; gb /= 2) {
        void *p = mmap(NULL, gb << 30, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
        if (p != MAP_FAILED) window = p, window_bytes = gb << 30;
    }
    if (!window_bytes) return "kwindow probe: no reservation of 4 GB or more";
    vm_address_t r = 0;
    if (vm_allocate(mach_task_self(), &r, RAM_BYTES, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        munmap(window, window_bytes);
        return "kwindow probe: no 512 MB for the stand-in RAM";
    }
    ram = (uint8_t *)r;
    for (size_t off = 0; off < RAM_BYTES; off += PAGE) ram[off] = (uint8_t)(off / PAGE); /* resident, as guest RAM is */

    /* Aliasing MAPS pages, then MORE with all of those in place. */
    int bad = 0;
    uint64_t t0 = mach_absolute_time();
    for (uint32_t i = 0; i < MAPS; i++) bad |= alias(slot(i), ram + (size_t)i % (RAM_BYTES / PAGE) * PAGE);
    uint64_t t1 = mach_absolute_time();
    for (uint32_t i = MAPS; i < MAPS + MORE; i++) bad |= alias(slot(i), ram + (size_t)i % (RAM_BYTES / PAGE) * PAGE);
    uint64_t t2 = mach_absolute_time();
    for (uint32_t i = 0; i < 64; i++) bad |= *slot(i) != (uint8_t)(i % (RAM_BYTES / PAGE)); /* the alias reads the RAM */
    /* Taking MORE back one by one, then everything at once. */
    uint64_t t3 = mach_absolute_time();
    for (uint32_t i = MAPS; i < MAPS + MORE; i++) bad |= unalias(slot(i), PAGE);
    uint64_t t4 = mach_absolute_time();
    bad |= unalias(window, window_bytes);
    uint64_t t5 = mach_absolute_time();

    /* Faults: each first touch of a window page maps it in the handler; then the bare round trip, skipping the load. */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);
    faults_seen = 0;
    fault_maps = 1;
    volatile uint8_t sink = 0;
    uint64_t t6 = mach_absolute_time();
    for (uint32_t i = 0; i < FAULTS; i++) sink += *(volatile uint8_t *)slot(i);
    uint64_t t7 = mach_absolute_time();
    uint64_t mapped_faults = faults_seen;
    bad |= unalias(window, window_bytes);
    fault_maps = 0;
    faults_seen = 0;
    uint64_t t8 = mach_absolute_time();
    for (uint32_t i = 0; i < FAULTS; i++) sink += *(volatile uint8_t *)slot(i);
    uint64_t t9 = mach_absolute_time();
    uint64_t bare_faults = faults_seen;
    sigaction(SIGSEGV, &old_segv, NULL);
    sigaction(SIGBUS, &old_bus, NULL);
    (void)sink;

    munmap(window, window_bytes);
    vm_deallocate(mach_task_self(), (vm_address_t)ram, RAM_BYTES);
    snprintf(line, sizeof line,
             "kwindow probe: reservation %zu GB; alias %.2f us/page (%u), %.2f us with %u in place; unalias %.2f us/page, all at once %.0f us; "
             "fault that maps %.2f us (%llu), bare fault %.2f us (%llu)%s",
             window_bytes >> 30, us(t1 - t0) / MAPS, MAPS, us(t2 - t1) / MORE, MAPS, us(t4 - t3) / MORE, us(t5 - t4),
             mapped_faults ? us(t7 - t6) / (double)mapped_faults : 0.0, (unsigned long long)mapped_faults,
             bare_faults ? us(t9 - t8) / (double)bare_faults : 0.0, (unsigned long long)bare_faults, bad ? "; SOMETHING FAILED" : "");
    return line;
}

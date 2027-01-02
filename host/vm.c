#include "vm.h"
#include "pvg_lite.h"

#include <TargetConditionals.h>
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach_time.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <signal.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "usb_host.h"
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "audio_mac.h"
#include "dispatch.h"
#include "dt_fixup.h"
#include "legacy_vmm.h"
#include "mmu.h" /* hv_wc_gate_set: the walk cache opens at the guest's first frame */
#include "trans_cache.h" /* the persistent cache's env paths, written out while the Mac runs */
#include "platform.h" /* the identities the guest is given (dt_fixup.h includes it too) */
#include "net_slirp.h"
#include "sysreg.h"
#include "native_touch.h"
#include "share.h" /* the device's ask drives the panel's presence; its touches drive the panel's HID */

/* The board's machine and CPUs are anonymous memory, not statics: their BSS sat in the
   executable's __DATA, and with the 1843 MB JIT hold (henge-ios-jit.c) the image's preferred
   end passed 0x180000000, where the arm64 dyld shared cache starts -- 0.3.5 builds 474 and
   475 died at launch with "DYLD 1 Library missing / libz.1.dylib, no dyld cache" and the
   snapshot note "dyld_process_snapshot_get_shared_cache failed" (the shared cache is the
   library, and it could not be mapped under the image). Anonymous pages are lazily
   zero-filled exactly as the BSS was, and cost the image nothing. Allocated once, page
   aligned (HvCpu's return tables and TLB are 4096-aligned members), and never given back:
   a boot frees the machine's own tables (hv_machine_free), the next one starts over in
   the same boards. */
static HvMachine *m;
static HvCpu *cpus; /* the board takes them as an array */
static int ncpus = 1;

/* Reserve the board on first use: callers read the zeroed machine before a Mac is made
   (the CLI's profiling, a restore's state), as they did with the statics. */
static void board_reserve_once(void) {
    size_t msz = sizeof(HvMachine), csz = sizeof(HvCpu) * HV_MAX_CPUS;
    void *mp = mmap(NULL, msz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    void *cp = mmap(NULL, csz, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mp == MAP_FAILED || cp == MAP_FAILED) {
        fprintf(stderr, "hengevm: cannot reserve the board (%zu + %zu MB)\n", msz >> 20, csz >> 20);
        abort(); /* a launch without the boards cannot run a Mac at all */
    }
    m = mp, cpus = cp;
}
static void board_reserve(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, board_reserve_once);
}
/* Input arrives from any thread, before a Mac exists (the CLI's warm-up move, a touch while
   the page is still open): the zeroed statics took it, so the board is reserved here too. */
static HvMachine *board_m(void) { board_reserve(); return m; }
static int pointer_mode = HV_POINTER_TRACKPAD;
static HvVmapple board = {.ram_fd = -1};
static _Atomic int input_stopping = 1;
static void stop_pointer(void);
/* UI display changes may arrive before or during the background machine creation. */
static os_unfair_lock display_lock = OS_UNFAIR_LOCK_INIT;
static CFTypeRef display_layer;
static int display_layer_set;
static _Atomic(HvPvgLite *) display_pvg; /* published only when the board is ready */
/* The host's screen is on its side: the display's offered modes swap width and height. */
static int display_swap_wanted;
/* The walk cache's gate (HV_WC, mmu.c) was opened: this boot has drawn. */
static int wc_gate_on;
/* 1 while the refresh thread runs (see refresh_loop): board_poll is the fallback when it could not
   be made, and has to know before it reaches the thread's definition below. */
static int refresh_started;
/* This Mac carries an opted-in software identity (Apple Account compatibility). */
static int legacy_identity;
static HvDisk disk = {.fd = -1, .wfd = -1}, aux = {.fd = -1, .wfd = -1};
static int machine_created, signals_installed;
static uint64_t boot_args_offset;
static double boot_last_scan;
static int net_on;
static int dt_fixup_on;
/* XNU entry: the engine's dispatcher calls this on CPU 0 before the first high-VA block runs,
   so the device tree's last growth and boot_args length update happen before XNU's DTEnd is set. */
static void on_kernel_entry(HvMachine *mm) {
    (void)mm;
    if (dt_fixup_on) hv_dt_fixup_kernel_entry();
}
static void (*extra_poll)(void);
static void (*exit_cb)(int);
static pthread_t secondary_threads[HV_MAX_CPUS], kicker;
static int secondary_started[HV_MAX_CPUS], kicker_started;
static _Atomic int kicker_stopped, kicker_waiting;
static pthread_mutex_t kicker_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t kicker_cv = PTHREAD_COND_INITIALIZER;
static pthread_t primary_thread;
static int primary_started, cpu0_ours, sound_on;
/* Instant resume: a pause stops the CPUs and quiets the devices without taking the machine apart. */
static pthread_mutex_t pause_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pause_cv = PTHREAD_COND_INITIALIZER;
static int pause_state; /* 0 running, 1 pausing, 2 paused, 3 it stopped instead */
static int pause_clean; /* paused with nothing in flight: it can be saved */
static int run_ended;   /* CPU 0's thread is on its way out for good: nothing will finish a pause */
static uint64_t paused_counter; /* the guest's virtual counter when its CPUs stopped */
static int64_t paused_wall_ns;  /* and the wall clock then */
static _Atomic int nudge_after_start; /* resumed: tell the guest someone is here as soon as it runs */

HvMachine *hv_vm_machine(void) { board_reserve(); return m; }
HvVmapple *hv_vm_board(void) { return &board; }
HvCpu *hv_vm_cpu(int index) { board_reserve(); return index >= 0 && index < ncpus ? &cpus[index] : NULL; }
int hv_vm_ncpus(void) { return ncpus; }

/* The boot veil's "the guest isn't starting": say what the CPUs are doing, once per boot.
   A guest stalled before its secondary CPUs come on has its boot CPU in a WFE wait (a
   ticket lock or a wait loop); the monitored word and the recent block PCs say where. */
void hv_vm_note_stall(void) {
    static int told;
    if (told || !machine_created) return;
    told = 1;
    int on = 0;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && !m->cpus[i]->off && !m->cpus[i]->halted) on++;
    fprintf(stderr, "hengevm: stall: %d of %d CPUs on\n", on, m->ncpus);
    for (int i = 0; i < m->ncpus; i++) {
        HvCpu *c = m->cpus[i];
        if (!c) continue;
        HvPerCpu *p = c->pc_state;
        fprintf(stderr, "  cpu %d: %s el%u pc %llx daif %llx halted %d in_wait %d irq %d excl %llx size %u val %llx x0 %llx x1 %llx\n",
                i, c->off ? "off" : "on", c->el, (unsigned long long)c->pc, (unsigned long long)c->daif, c->halted,
                p ? p->in_wait : -1, p ? p->irq_line : -1, (unsigned long long)c->excl_addr, c->excl_size,
                (unsigned long long)c->excl_val[0], (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
        if (c->excl_addr != ~0ull && c->sctlr_el1 & 1) {
            HvWalk w;
            hv_mmu_walk(c, c->excl_addr, HV_ACC_READ, c->el, &w);
            if (w.fsc) {
                fprintf(stderr, "    monitored word at %llx: walk faulted (%x)\n", (unsigned long long)c->excl_addr, w.fsc);
            } else {
                HvRam *r = hv_ram_lookup(m, w.pa);
                uint64_t v = 0;
                if (r && w.pa - r->pa + 8 <= r->size) memcpy(&v, r->host + (w.pa - r->pa), 8);
                fprintf(stderr, "    monitored word at %llx (pa %llx) = %llx\n", (unsigned long long)c->excl_addr,
                        (unsigned long long)w.pa, (unsigned long long)v);
            }
        }
        if (p) {
            fprintf(stderr, "    recent:");
            for (int k = 0; k < 8 && k < (int)p->nrecent; k++) {
                uint64_t e = p->recent[(p->nrecent - 1 - k) & 15];
                fprintf(stderr, " %llx/el%llu", (unsigned long long)(e & ~1ull), (unsigned long long)(e & 1));
            }
            fprintf(stderr, "\n");
        }
    }
}

/* arm64 boot_args: {u16 Revision, u16 Version, u64 virtBase, physBase, memSize,
   topOfKernelData, Video {baseAddr, display, rowBytes, width, height, depth}, ...}.
   Found by scanning page starts for one whose physBase is the RAM base. */
int hv_vm_boot_display(HvBootDisplay *d) {
    /* What the guest's GPU has drawn, once it has drawn anything. */
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg) return -1;
    const uint8_t *frame;
    uint32_t fw, fh;
    if (hv_pvg_lite_frame(pvg, &frame, &fw, &fh) == 0) {
        d->pixels = (uint8_t *)frame;
        d->width = fw, d->height = fh, d->stride = fw * 4;
        return 0;
    }
    uint8_t *ram = board.ram;
    uint64_t size = board.ram_size;
    if (!ram) return -1;
    for (int pass = 0; pass < 2; pass++) {
        if (!boot_args_offset || pass) {
            /* A full scan at most every 2 s; boot_args sits low in RAM
               (iBoot puts it near 0x78ed0000), so the first GB is enough. */
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            double now = ts.tv_sec + ts.tv_nsec * 1e-9;
            if (now - boot_last_scan < 2) return -1;
            boot_last_scan = now;
            if (pass && boot_args_offset) boot_args_offset = 0;
            uint64_t limit = size < (1ull << 30) ? size : 1ull << 30;
            for (uint64_t off = 0; off + 0x1000 <= limit && !boot_args_offset; off += 0x4000) {
                const uint64_t *q = (const uint64_t *)(ram + off);
                const uint16_t *h = (const uint16_t *)(ram + off);
                if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* boot_args: revision, version */
                if (q[1] >> 40 != 0xfffffe || q[2] < VMAPPLE_MEM || q[2] >= VMAPPLE_MEM + size || q[3] == 0 || q[3] > size) continue;
                uint64_t base = q[5], row = q[7], w = q[8], hh = q[9], depth = q[10];
                if (w < 320 || w > 8192 || hh < 200 || hh > 8192 || row < w * 4 || (depth & 0xff) != 32) continue;
                if (base < VMAPPLE_MEM || base - VMAPPLE_MEM + row * hh > size) continue;
                boot_args_offset = off;
            }
        }
        if (!boot_args_offset) return -1;
        const uint64_t *q = (const uint64_t *)(ram + boot_args_offset);
        uint64_t base = q[5], row = q[7], w = q[8], hh = q[9];
        if (q[1] >> 40 == 0xfffffe && w >= 320 && w <= 8192 && hh >= 200 && hh <= 8192 && base >= VMAPPLE_MEM &&
            base - VMAPPLE_MEM + row * hh <= size) {
            d->pixels = ram + (base - VMAPPLE_MEM);
            d->width = (uint32_t)w, d->height = (uint32_t)hh, d->stride = (uint32_t)row;
            return 0;
        }
    }
    return -1;
}
void hv_vm_set_poll(void (*poll)(void)) { extra_poll = poll; }

const char *hv_vm_reason_name(int r) {
    switch (r) {
    case HV_EXIT_HALT: return "halt";
    case HV_EXIT_WFI: return "wfi with nothing to wake it";
    case HV_EXIT_UNSUPPORTED: return "unsupported";
    case HV_EXIT_FAULT_LOOP: return "fault on the exception vector";
    case HV_EXIT_NO_RAM: return "the system took guest RAM back";
    default: return "other";
    }
}

/* What port 2's touch screen sends, and how often that has been re-checked. The host
   owns this because only the host can see whether the guest's helper has a USB
   touchscreen ready: its digitizer contacts need a display UUID that the helper writes
   from inside the guest, while the absolute-pointer face needs nothing at all. */
static int touch_native, touch_native_tick;
static int touchbar_on;

/* The emulated panel's finished strip goes to the device's frame store, where the
   app's polls find it like a helper frame. */
static void touchbar_frame_out(void *ctx, int w, int h, const unsigned char *bgr, unsigned long n) {
    (void)ctx;
    hv_share_touchbar_panel_frame(w, h, bgr, n);
}

/* A touch on the device's strip rides into the guest as the panel's HID report. */
static void touchbar_touch_in(void *ctx, int phase, double x, double y) {
    (void)ctx;
    if (!board.usb) return;
    hv_xhci_touchbar_touch(board.usb, phase, (int)(x * (HV_TB_W - 1) + 0.5), (int)(y * (HV_TB_H - 1) + 0.5));
}

/* Host-side device work on CPU 0's thread each tick. */
static void board_poll(void) {
    if (extra_poll) extra_poll();
    /* Every sixteenth tick is often enough for a mode that changes once a session. */
    if (board.usb && !(touch_native_tick++ & 15)) {
        int native = hv_native_touch_status() == HV_TOUCH_READY;
        if (native != touch_native) { touch_native = native; hv_xhci_set_native_touch(board.usb, native); }
        /* The panel is on the bus while the device asks for the strip. */
        int on = hv_share_touchbar_on();
        if (on != touchbar_on) {
            touchbar_on = on;
            hv_xhci_touchbar_connect(board.usb, on);
        }
    }
    if (dt_fixup_on) {
        /* The identity scan runs on its own thread (dt_fixup.c). Once the guest's
           GPU has drawn, the kernel has the tree in its registry: stop. */
        if (hv_vm_gpu_frames() > 0) {
            hv_dt_fixup_stop();
            dt_fixup_on = 0;
        }
    }
    if (!wc_gate_on && hv_vm_gpu_frames() > 0) {
        /* The first frame: iBoot is over, and the walk cache (HV_WC) may answer.
           Before it, the cache stays shut -- iBootStage1 builds its tables in
           place, and its memory served stage 1 a stale walk (the macOS 27
           `1e87eca99c7dc29:8117` panic; see mmu.c's hv_wc_gate). */
        hv_wc_gate_set(1);
        wc_gate_on = 1;
    }
    if (net_on) hv_net_poll();
    /* Only if the refresh thread could not be made: the display still has to keep time. */
    if (!refresh_started) hv_pvg_lite_refresh(board.pvg);
}

static int touch_usb_connect(void *context, int connected) { return hv_xhci_touchscreen_connect(context, connected); }
static int touch_usb_connected(void *context) { return hv_xhci_touchscreen_connected(context); }
static int touch_usb_report(void *context, const uint8_t report[32]) { return hv_xhci_touchscreen_report(context, report); }
static void touch_usb_keepalive(void *context) { hv_xhci_touchscreen_keepalive(context); }
static int touch_usb_mapped(void *context) { return hv_xhci_touchscreen_mapped(context); }

static int fail(char *err, size_t n, const char *msg) {
    if (err && n) snprintf(err, n, "%s", msg);
    return -1;
}

/* An 8-4-4-4-12 UUID in text into its sixteen bytes. 1 if it reads as one. */
static int parse_uuid(const char *s, uint8_t out[16]) {
    if (!s || strlen(s) != 36) return 0;
    int j = 0, hi = 1; /* hi: this nibble is a byte's first; a byte starts after every two hex
                          characters, not only after a dash -- taking the dash as the only
                          boundary counted 27 bytes into out[16] and wrote eleven past it,
                          over the fields that follow in HvPlatformId (the ROM among them). */
    for (int i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return 0; continue; }
        int c = (unsigned char)s[i];
        int v = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (v < 0) return 0;
        if (hi) { out[j] = (uint8_t)(v << 4); hi = 0; }
        else { out[j++] |= (uint8_t)v; hi = 1; }
    }
    return j == 16;
}

/* A branch landing where no translation is (an illegal instruction, or a fault
   fetching one): say where, and which direct branches in translated code lead
   there, for a crash report cannot. */
static struct sigaction prior_ill, prior_bus, prior_segv;

/* Where a host address is in the machine's RAM, for the crash handler: "ram 1
   +1a0 (pa ...)" or "not in ram". */
static const char *host_where(uint64_t p, char *buf, size_t n) {
    for (int r = 0; r < m->nram; r++) {
        uint64_t base = (uint64_t)(uintptr_t)m->ram[r].host;
        if (p >= base && p - base < m->ram[r].size) {
            snprintf(buf, n, "ram %d +%llx (pa %llx)", r, (unsigned long long)(p - base),
                     (unsigned long long)(m->ram[r].pa + (p - base)));
            return buf;
        }
    }
    snprintf(buf, n, "not in ram");
    return buf;
}

static void on_ill(int sig, siginfo_t *info, void *ctx) {
    ucontext_t *uc = ctx;
    uint64_t pc = uc->uc_mcontext->__ss.__pc, rx = (uint64_t)(uintptr_t)m->jit.base, size = (uint64_t)m->jit.capacity * 4;
    uint64_t used = (uint64_t)hv_jit_extent(&m->jit) * 4;
    int in_rx = pc >= rx && pc < rx + size;
    int fetch = (uint64_t)(uintptr_t)info->si_addr == pc;
    uint32_t esr = uc->uc_mcontext->__es.__esr;
    uint64_t far = uc->uc_mcontext->__es.__far;
    unsigned ec = (esr >> 26) & 0x3f;
    {
        unsigned fsc = esr & 0x3f;
        const char *what = ec == 0x20 ? "instruction abort, lower EL" : ec == 0x21 ? "instruction abort, same EL" :
                           ec == 0x24 ? "data abort, lower EL" : ec == 0x25 ? "data abort, same EL" :
                           ec == 0x22 ? "PC alignment" : ec == 0x26 ? "alignment" :
                           ec == 0x2f ? "SError" : ec == 0x3c ? "BRK" : "other";
        fprintf(stderr, "  exception: esr %08x (EC %x: %s, %s %x%s), far %llx, si_code %d\n", esr, ec, what,
                (ec == 0x20 || ec == 0x21) ? "IFSC" : "DFSC", fsc,
                (ec == 0x24 || ec == 0x25) ? ((esr >> 6) & 1 ? ", write" : ", read") : "",
                (unsigned long long)far, (int)info->si_code);
    }
    /* A guest RAM page the system took back: mapped but inaccessible, so any read of guest RAM
       faults with it -- this run: two CPUs translating the same page, both in placement's hash
       of the guest bytes, at the same host address. The guest cannot carry on -- its memory is
       gone -- but the process can: unwind the CPU thread and let the machine stop with its own
       reason, instead of dying and taking the log with it. Engine threads only; everything
       else chains to the crash handler below, as before. */
    if (sig == SIGSEGV && hv_self) {
        HvMachine *em = hv_self->m;
        int in_ram = 0;
        for (int r = 0; r < em->nram; r++) {
            uint64_t base = (uint64_t)(uintptr_t)em->ram[r].host;
            if (far - base >= em->ram[r].size) continue;
            in_ram = 1;
            char w1[64];
            fprintf(stderr, "hengevm: the system took guest RAM back: %s at host %llx (cpu %d at pc %llx el%u); the Mac is stopped\n",
                    host_where(far, w1, sizeof w1), (unsigned long long)far,
                    hv_self->index, (unsigned long long)hv_self->pc, hv_self->el);
            if (hv_run_no_ram_unwind()) return; /* the thread left; the machine stop follows it */
            /* The unwinder was not armed (the thread was not inside hv_run): the fault goes to
               the app's crash handler, and the log has to say why the recovery passed on it. */
            fprintf(stderr, "hengevm: the guest RAM fault's unwinder was not armed (cpu %d was not inside hv_run); the app's crash handler takes the fault\n", hv_self->index);
            break; /* report it like any other fault */
        }
        if (!in_ram) {
            /* Not in RAM: this was never a page the system took back, and nothing below prints
               for a data abort outside translated code, so the log needs this line to know the
               recovery looked at the fault and declined it. */
            fprintf(stderr, "hengevm: the fault at %llx is in no guest RAM region: not a page the system took back; the app's crash handler takes the fault\n", (unsigned long long)far);
            for (int r = 0; r < em->nram; r++)
                fprintf(stderr, "  ram [%d] host %llx size %llx\n", r,
                        (unsigned long long)(uintptr_t)em->ram[r].host, (unsigned long long)em->ram[r].size);
        }
    }
    if (sig == SIGILL || in_rx || fetch) {
        fprintf(stderr, "hengevm: signal %d in translated code: pc %llx (rx %llx size %llx used %llx, pc is rx%+lld), full flushes %llu, evictions %llu, lr %llx, addr %p\n",
                sig, (unsigned long long)pc, (unsigned long long)rx, (unsigned long long)size, (unsigned long long)used, (long long)(pc - rx),
                (unsigned long long)m->stats.block_flushes, (unsigned long long)m->stats.evictions, (unsigned long long)uc->uc_mcontext->__ss.__lr, info->si_addr);
        for (int i = 0; i < 29; i++) fprintf(stderr, "x%d=%llx%c", i, (unsigned long long)uc->uc_mcontext->__ss.__x[i], i % 6 == 5 ? '\n' : ' ');
        fprintf(stderr, "\n");
        {
            char w1[64], w2[64], w3[64], w4[64], w5[64];
            fprintf(stderr, "sp=%llx ram %llx size %llx (addr is %s; pc is %s; x6 %s; x7 %s; x15 %s)\n",
                    (unsigned long long)uc->uc_mcontext->__ss.__sp, (unsigned long long)(uintptr_t)board.ram,
                    (unsigned long long)board.ram_size,
                    host_where((uint64_t)(uintptr_t)info->si_addr, w1, sizeof w1), host_where(pc, w2, sizeof w2),
                    host_where(uc->uc_mcontext->__ss.__x[6], w3, sizeof w3),
                    host_where(uc->uc_mcontext->__ss.__x[7], w4, sizeof w4),
                    host_where(uc->uc_mcontext->__ss.__x[15], w5, sizeof w5));
            fprintf(stderr, "  ram regions:");
            for (int r = 0; r < m->nram; r++)
                fprintf(stderr, " [%d] pa %llx size %llx host %llx", r, (unsigned long long)m->ram[r].pa,
                        (unsigned long long)m->ram[r].size, (unsigned long long)(uintptr_t)m->ram[r].host);
            fprintf(stderr, "\n");
        }
        fprintf(stderr, "jit: evict seg %u state %d, ring %u x %zu words (%llu bytes), used %zu end %zu wrapped %d fill seg %u, seq %u moved %llu, blocks %d\n",
                m->evict_seg, m->evict_state, m->jit.nseg, m->jit.seg_words,
                (unsigned long long)((uint64_t)m->jit.seg_words * m->jit.nseg * 4), m->jit.used, m->jit.end,
                m->jit.wrapped, m->jit.fill_seg, m->jit.evict_seq, (unsigned long long)m->jit.evict_moved, m->nblocks);
        fprintf(stderr, "  eviction: scan %u/%u done %d, list %u/%u, slots %u/%u, resume %llu; pc is seg %u",
                m->evict_scan_at, m->evict_scan_n, m->evict_scan_done, m->evict_inc_at, m->evict_inc_n,
                m->evict_slots_at, m->evict_slots_n, (unsigned long long)m->evict_resume_at,
                hv_jit_seg_of(m, (const uint32_t *)(uintptr_t)pc));
        if (in_rx && m->jit.seg_words) {
            uint64_t segb = (uint64_t)m->jit.seg_words * 4, off = pc - rx;
            fprintf(stderr, " (offset +%llx, chunk %llu +%llx)", (unsigned long long)(off % segb),
                    (unsigned long long)((off % segb) >> 20), (unsigned long long)((off % segb) & 0xfffff));
        }
        fprintf(stderr, "\n  ring slots (slot:segment/epoch/used):");
        for (uint32_t k = 0; k < m->jit.nseg && k < HV_JIT_MAX_SEGS; k++) {
            uint32_t s2 = m->jit.seg_map[k];
            fprintf(stderr, " %u:%u/%u/%u", k, s2, m->jit.seg_epoch[s2], m->jit.seg_used[s2]);
        }
        fprintf(stderr, "\n");
        int ci = -1;
        {
            uint64_t x6 = uc->uc_mcontext->__ss.__x[6], x7 = uc->uc_mcontext->__ss.__x[7],
                     x28 = uc->uc_mcontext->__ss.__x[28];
            for (int i = 0; i < ncpus && i < HV_MAX_CPUS; i++)
                if (x28 == (uint64_t)(uintptr_t)&cpus[i]) { ci = i; break; }
            if (ci >= 0) {
                HvCpu *cpu = &cpus[ci];
                /* The address space the faulting code ran in: a user entry is only trusted for the space it
                   was filled for, and every way the inline check can be fooled begins with these differing
                   from what they were when the entry was made. */
                fprintf(stderr, "  cpu %d now: el %u ttbr0 %llx ttbr1 %llx tcr %llx sctlr %llx pstate %llx, asid %d\n",
                        ci, cpu->el, (unsigned long long)cpu->ttbr0_el1, (unsigned long long)cpu->ttbr1_el1,
                        (unsigned long long)cpu->tcr_el1, (unsigned long long)cpu->sctlr_el1,
                        (unsigned long long)cpu->pstate_extra, hv_tlb_current_asid(cpu));
                /* T (often x7) is the TLB entry pointer put_tlb_slot computed: x28 + HV_CPU_TLB +
                   slot*32, plus the table offset in table-major. Slot-major leaves table*32 to the
                   load; in table-major the offset from x28 is HV_CPU_TLB plus the entry's offset in
                   cpu->tlb. */
                uint64_t off = x7 >= x28 ? x7 - x28 : ~0ull;
                uint64_t tlb_off = off >= HV_CPU_TLB ? off - HV_CPU_TLB : ~0ull;
                uint64_t tlbsz = (uint64_t)HV_TLB_SIZE * 32u * 4u;
                if (tlb_off != ~0ull && tlb_off < tlbsz) {
                    if (hv_tlb_tmajor) {
                        uint32_t table = (uint32_t)(tlb_off / ((uint64_t)HV_TLB_SIZE * 32u));
                        uint32_t slot = (uint32_t)((tlb_off % ((uint64_t)HV_TLB_SIZE * 32u)) / 32u);
                        const HvTlbEntry *e = hv_tlb_ent(cpu, slot, table);
                        fprintf(stderr, "tlb entry at +%llx (cpu %d, table %u slot %u, table-major): read %llx write %llx exec %llx addend %llx\n",
                                (unsigned long long)off, ci, table, slot,
                                (unsigned long long)e->read_tag, (unsigned long long)e->write_tag,
                                (unsigned long long)e->exec_tag, (unsigned long long)(uint64_t)e->addend);
                    } else {
                        uint32_t slot = (uint32_t)(tlb_off / 128u);
                        fprintf(stderr, "tlb entry at +%llx (cpu %d, slot %u, slot-major):", (unsigned long long)off, ci, slot);
                        for (int t = 0; t < 3; t++) {
                            const HvTlbEntry *e = hv_tlb_ent(cpu, slot, t);
                            fprintf(stderr, " [table %d read %llx write %llx exec %llx addend %llx]", t,
                                    (unsigned long long)e->read_tag, (unsigned long long)e->write_tag,
                                    (unsigned long long)e->exec_tag, (unsigned long long)(uint64_t)e->addend);
                        }
                        fprintf(stderr, "\n");
                    }
                }
                /* The TLB entry, if any, whose guest VA + addend is the fault address (or the page of it):
                   a data fault inside the translated range can be a stale or wrong addend. */
                {
                    uint64_t want = (uint64_t)(uintptr_t)info->si_addr, wp = want & ~(uint64_t)0x3fffu;
                    char wb[64];
                    int shown = 0;
                    for (int t = 0; t < 3 && shown < 4; t++)
                        for (uint32_t slot = 0; slot < HV_TLB_SIZE && shown < 4; slot++) {
                            const HvTlbEntry *e = hv_tlb_ent(cpu, slot, t);
                            uint64_t rt = e->read_tag, wt = e->write_tag, xt = e->exec_tag;
                            if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) continue;
                            uint64_t va = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : wt != HV_TLB_INVALID ? wt + HV_TLB_ADJ : hv_exec_key(xt, e->addend);
                            uint64_t host = va + (uint64_t)e->addend;
                            if (host != want && !(host >= wp && host < wp + 0x4000)) continue;
                            fprintf(stderr, "  addr is mapped by tlb table %d slot %u: va %llx host %llx %s; read %llx write %llx exec %llx addend %llx\n",
                                    t, slot, (unsigned long long)va, (unsigned long long)host, host_where(host, wb, sizeof wb),
                                    (unsigned long long)rt, (unsigned long long)wt, (unsigned long long)xt,
                                    (unsigned long long)(uint64_t)e->addend);
                            shown++;
                        }
                }
                /* The slot the guest VA in x6 would index (x6 is host scratch: it is an address only
                   when the faulting instruction is an inline TLB check's compare), in every table, and
                   where each addend would put it. */
                uint32_t slot = (uint32_t)((x6 >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1));
                fprintf(stderr, "if x6 is the access address: tlb slot %u for va %llx (cpu %d):\n", slot, (unsigned long long)x6, ci);
                for (int t = 0; t < 3; t++) {
                    const HvTlbEntry *e = hv_tlb_ent(cpu, slot, t);
                    uint64_t host = x6 + (uint64_t)e->addend;
                    char wb[64];
                    fprintf(stderr, "  table %d: read %llx write %llx exec %llx addend %llx; x6+addend %llx %s\n",
                            t, (unsigned long long)e->read_tag, (unsigned long long)e->write_tag,
                            (unsigned long long)e->exec_tag, (unsigned long long)(uint64_t)e->addend,
                            (unsigned long long)host, host_where(host, wb, sizeof wb));
                }
                /* A data abort on the instruction after an `add Rd, Rd, x15`: that is the store or load the
                   inline TLB check guards, and the check passed, so the entry's addend was added to the guest
                   address in Rd. Rd - x15 is what the check compared, and the slot it read is that address's
                   page slot, not the fault address's (the host one). Print every table's entry at that slot as
                   it stands now, and what a walk of the address gives now: an entry whose tag matches but
                   whose addend does not is a stale or a torn one; a slot whose tags do not match the address
                   at all says the check cannot have run, and the pc was entered in its middle. */
                if ((ec == 0x24 || ec == 0x25) && in_rx && pc >= rx + 4) {
                    uint32_t prev = *(const uint32_t *)(uintptr_t)(pc - 4);
                    int rd = (int)(prev & 0x1f), rn = (int)((prev >> 5) & 0x1f), rm = (int)((prev >> 16) & 0x1f);
                    uint64_t addr = uc->uc_mcontext->__ss.__x[rd], addend = uc->uc_mcontext->__ss.__x[15];
                    if ((prev & 0xffe0fc00u) == 0x8b000000u && rd == rn && rm == 15 &&
                        addr == (uint64_t)(uintptr_t)info->si_addr) {
                        uint64_t va = addr - addend, page = va & ~(uint64_t)0x3fffull;
                        uint32_t slot = (uint32_t)((va >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1));
                        char wb[64];
                        fprintf(stderr, "  the check's add: guest va %llx, addend %llx, host %llx; its slot %u (page %llx):\n",
                                (unsigned long long)va, (unsigned long long)addend, (unsigned long long)addr, slot,
                                (unsigned long long)page);
                        for (int t = 0; t < 3; t++) {
                            const HvTlbEntry *e = hv_tlb_ent(cpu, slot, t);
                            uint64_t host = va + (uint64_t)e->addend;
                            fprintf(stderr, "    table %d: read %llx write %llx exec %llx addend %llx; va + it is %llx %s\n",
                                    t, (unsigned long long)e->read_tag, (unsigned long long)e->write_tag,
                                    (unsigned long long)e->exec_tag, (unsigned long long)(uint64_t)e->addend,
                                    (unsigned long long)host, host_where(host, wb, sizeof wb));
                        }
                        /* What the page tables say for it now: the TLB entry the fast path should have read. */
                        HvWalk w;
                        hv_mmu_walk(cpu, va, HV_ACC_WRITE, cpu->el, &w);
                        if (w.fsc) {
                            fprintf(stderr, "    a walk now: fsc %x (no mapping)\n", w.fsc);
                        } else {
                            HvRam *ram = hv_ram_lookup(m, w.pa);
                            uint64_t host = ram ? (uint64_t)(uintptr_t)(ram->host + (w.pa - ram->pa)) : 0;
                            fprintf(stderr, "    a walk now: pa %llx -> host %llx %s\n", (unsigned long long)w.pa,
                                    (unsigned long long)host, ram ? host_where(host, wb, sizeof wb) : "not in ram");
                        }
                    }
                }
                /* The same addend in any other entry: this CPU's live TLB and every CPU's stashes. A stashed
                   entry put back after a mapping changed is how a wrong addend can outlive the space it was
                   filled for. */
                {
                    uint64_t addend = uc->uc_mcontext->__ss.__x[15];
                    int shown = 0;
                    for (int i = 0; i < ncpus && shown < 8; i++) {
                        HvCpu *c = &cpus[i];
                        for (int t = 0; t < 3 && shown < 8; t++)
                            for (uint32_t slot = 0; slot < HV_TLB_SIZE && shown < 8; slot++) {
                                const HvTlbEntry *e = hv_tlb_ent(c, slot, t);
                                if ((uint64_t)e->addend != addend) continue;
                                uint64_t rt = e->read_tag, wt = e->write_tag, xt = e->exec_tag;
                                if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) continue;
                                uint64_t va = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : wt != HV_TLB_INVALID ? wt + HV_TLB_ADJ : hv_exec_key(xt, e->addend);
                                fprintf(stderr, "  addend %llx is live too: cpu %d table %d slot %u va %llx (read %llx write %llx exec %llx)\n",
                                        (unsigned long long)addend, i, t, slot, (unsigned long long)va,
                                        (unsigned long long)rt, (unsigned long long)wt, (unsigned long long)xt);
                                shown++;
                            }
                        if (!c->pc_state || shown >= 8) continue;
                        for (int k = 0; k < HV_STASHES && shown < 8; k++) {
                            const HvTlbStash *s = &c->pc_state->stash[k];
                            uint32_t n = s->n > HV_STASH_CAP ? HV_STASH_CAP : s->n;
                            for (uint32_t j = 0; j < n && shown < 8; j++) {
                                const HvTlbEntry *e = &s->ent[j];
                                if ((uint64_t)e->addend != addend) continue;
                                uint64_t rt = e->read_tag, wt = e->write_tag, xt = e->exec_tag;
                                if (rt == HV_TLB_INVALID && wt == HV_TLB_INVALID && xt == HV_TLB_INVALID) continue;
                                uint64_t va = rt != HV_TLB_INVALID ? rt + HV_TLB_ADJ : wt != HV_TLB_INVALID ? wt + HV_TLB_ADJ : hv_exec_key(xt, e->addend);
                                fprintf(stderr, "  addend %llx is stashed too: cpu %d stash %d (ttbr0 %llx, gen %u/%u) va %llx\n",
                                        (unsigned long long)addend, i, k, (unsigned long long)s->ttbr0,
                                        s->gen, s->saved_gen, (unsigned long long)va);
                                shown++;
                            }
                        }
                    }
                }
                /* Which return-table and branch-cache entries still name code in pc's page. */
                {
                    uint64_t pg = pc & ~(uint64_t)0x3fffull;
                    int rshown = 0, ishown = 0;
                    for (int t = 0; t < HV_IJC_TABLES && rshown < 4; t++) {
                        const uint64_t *tab = (const uint64_t *)cpu->ret_tab[t];
                        for (size_t k = 0; k < ((size_t)1 << HV_RET_BITS) && rshown < 4; k++) {
                            uint64_t host = tab[k * 2 + 1];
                            if (host < pg || host >= pg + 0x4000) continue;
                            fprintf(stderr, "  return table %d entry %zu holds rx+%llx (tag %llx, salt now %llx)\n",
                                    t, k, (unsigned long long)(host - rx), (unsigned long long)tab[k * 2],
                                    (unsigned long long)cpu->ret_salt[t & 1]);
                            rshown++;
                        }
                    }
                    if (cpu->pc_state && cpu->pc_state->ijc) {
                        for (int t = 0; t < HV_IJC_TABLES && ishown < 8; t++) {
                            const uint64_t *tab = (const uint64_t *)(cpu->pc_state->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8));
                            for (size_t i = 0; i < HV_IJC_TABLE_BYTES / 8 / HV_IJC_SET_U64S && ishown < 8; i++)
                                for (int w = 0; w < HV_IJC_WAYS && ishown < 8; w++) {
                                    uint64_t tag = tab[i * HV_IJC_SET_U64S + w * 2], host = tab[i * HV_IJC_SET_U64S + w * 2 + 1];
                                    if (!tag || host < pg || host >= pg + 0x4000) continue;
                                    fprintf(stderr, "  ijc table %d set %zu way %d holds rx+%llx (tag %llx, salt now %llx)\n",
                                            t, i, w, (unsigned long long)(host - rx), (unsigned long long)tag,
                                            (unsigned long long)cpu->ijc_salt[(t & 1)]);
                                    ishown++;
                                }
                        }
                    }
                }
            }
        }
        for (int i = 0; i < ncpus; i++)
            fprintf(stderr, "  cpu %d: guest pc %llx el%u miss site %llx last stub %llx helper ret %llx refill ret %llx\n",
                    i, (unsigned long long)cpus[i].pc, cpus[i].el, (unsigned long long)cpus[i].miss_site,
                    (unsigned long long)cpus[i].last_stub, (unsigned long long)cpus[i].helper_ret,
                    (unsigned long long)cpus[i].refill_ret);
        { /* Which translated block owns the code it is running (its slow path may run past its end). */
            HvBlock *blk = hv_block_at(m, (uint32_t *)(uintptr_t)pc);
            if (blk) fprintf(stderr, "  owning block: va %llx flags %x, %u insns, gen %u, code at rx+%llx, pc is rx%+lld into it\n",
                             (unsigned long long)blk->va, blk->flags, blk->ninsns, blk->jit_gen,
                             (unsigned long long)((uint64_t)(uintptr_t)blk->code - rx), (long long)((int64_t)(pc - (uint64_t)(uintptr_t)blk->code)));
        }
        if (in_rx) { /* the code it ran up to here, as it stands */
            uint64_t from = pc - 0x300 < rx ? rx : pc - 0x300;
            fprintf(stderr, "  words from rx+%llx:", (unsigned long long)(from - rx));
            for (uint64_t at = from; at < pc + 0x600 && at < rx + size; at += 4) {
                if (((at - from) & 0x1f) == 0) fprintf(stderr, "\n   ");
                fprintf(stderr, " %08x", *(const uint32_t *)(uintptr_t)at);
            }
            fprintf(stderr, "\n");
        }
        { /* x15 after a chained exit's check: the literal it loaded. Which exits, and where do they go now? */
            uint64_t x15 = uc->uc_mcontext->__ss.__x[15];
            const uint32_t *w15 = (const uint32_t *)(uintptr_t)rx;
            uint64_t n15 = used / 4 < m->jit.capacity ? used / 4 : m->jit.capacity;
            int shown = 0;
            for (uint64_t k = 0; k + 8 < n15 && shown < 12; k++) {
                if ((w15[k] & 0xff00001fu) != 0x5800000fu) continue; /* ldr x15, literal */
                int64_t lo = (int64_t)(int32_t)(w15[k] << 8) >> 13;
                uint64_t at = k + (uint64_t)lo;
                if (at + 1 >= n15) continue;
                uint64_t lit = w15[at] | (uint64_t)w15[at + 1] << 32;
                if (lit != x15) continue;
                /* eor x6; orr; cbnz; B */
                uint32_t b = w15[k + 4];
                if ((b & 0xfc000000u) != 0x14000000u) continue;
                int64_t off = (int64_t)(b << 6) >> 6;
                fprintf(stderr, "  exit at rx+%llx: B word %08x to rx+%llx\n", (unsigned long long)(k + 4) * 4, b, (unsigned long long)((int64_t)(k + 4) + off) * 4);
                shown++;
            }
        }
        { /* Who branches there? Runs even when the pc is inside the used region:
             the words a slow path ran past are literal-pool data within it. */
            const uint32_t *w = (const uint32_t *)(uintptr_t)rx;
            int found = 0;
            uint64_t words = used / 4 < m->jit.capacity ? used / 4 : m->jit.capacity;
            for (uint64_t k = 0; k < words && found < 8; k++) {
                uint32_t i = w[k];
                int64_t off;
                if ((i & 0x7c000000u) == 0x14000000u) off = (int64_t)(i << 6) >> 6;
                else if ((i & 0xff000010u) == 0x54000000u || (i & 0x7e000000u) == 0x34000000u) off = (int64_t)(int32_t)(i << 8) >> 13;
                else if ((i & 0x7e000000u) == 0x36000000u) off = (int64_t)(int32_t)(i << 13) >> 18;
                else continue;
                if (rx + k * 4 + (uint64_t)(off * 4) != pc && rx + k * 4 + (uint64_t)(off * 4) != pc - 4) continue;
                found++;
                fprintf(stderr, "  branch at rx+%llx (word %08x) leads there; around it:", (unsigned long long)k * 4, i);
                for (int64_t d = -6; d <= 3; d++)
                    if ((int64_t)k + d >= 0 && (uint64_t)((int64_t)k + d) < words) fprintf(stderr, " %08x", w[k + d]);
                fprintf(stderr, "\n");
            }
            if (!found) fprintf(stderr, "  no direct branch in %llu MB of code leads there\n", (unsigned long long)(used >> 20));
            /* Which slot holds it, or names code in its chunk or its page? */
            {
                uint32_t lim = m->nslots < m->max_slots ? m->nslots : m->max_slots;
                uint64_t chunk = pc & ~(uint64_t)0xfffffull, page = pc & ~(uint64_t)0x3fffull;
                int same = 0, near = 0;
                for (uint32_t k = 0; m->slots && k < lim; k++) {
                    uint64_t v = (uint64_t)(uintptr_t)hv_slot_dec(m, m->slots[k]);
                    if (!v) continue;
                    if (v == pc) fprintf(stderr, "  chain slot %u holds it\n", k);
                    if (near < 8 && v >= chunk && v < chunk + 0x100000) {
                        const uint32_t *ss = hv_slot_dec(m, m->slot_site[k]), *st = hv_slot_dec(m, m->slot_stub[k]);
                        fprintf(stderr, "  chain slot %u names rx+%llx%s (tseg %x, site rx%+lld, stub rx%+lld, xa %llx)\n", k,
                                (unsigned long long)(v - rx), v >= page && v < page + 0x4000 ? ", same page" : "",
                                m->slot_tseg[k],
                                ss ? (long long)((intptr_t)ss - (intptr_t)rx) : -1,
                                st ? (long long)((intptr_t)st - (intptr_t)rx) : -1, (unsigned long long)m->slot_xa[k]);
                        near++;
                    }
                    if (v >= page && v < page + 0x4000) same++;
                }
                if (same) fprintf(stderr, "  %d slot(s) name code in pc's page\n", same);
            }
            /* And which names what x15 holds: the chain thunk enters the code a slot names with x15 that address,
               so a slot that still names a block of a segment taken back and filled again leads into another
               block's middle (its first word is then no block entry). */
            {
                uint32_t lim = m->nslots < m->max_slots ? m->nslots : m->max_slots;
                uint64_t landing = uc->uc_mcontext->__ss.__x[15];
                if (m->slots && landing && landing != pc && landing >= rx && landing < rx + size) {
                    int shown = 0;
                    for (uint32_t k = 0; k < lim && shown < 8; k++)
                        if ((uint64_t)(uintptr_t)hv_slot_dec(m, m->slots[k]) == landing) {
                            const uint32_t *site = hv_slot_dec(m, m->slot_site[k]), *stub = hv_slot_dec(m, m->slot_stub[k]);
                            fprintf(stderr, "  chain slot %u holds x15 (%llx): tseg %x, site rx%+lld, stub rx%+lld, xa %llx\n", k,
                                    (unsigned long long)landing, m->slot_tseg[k],
                                    site ? (long long)((intptr_t)site - (intptr_t)rx) : -1,
                                    stub ? (long long)((intptr_t)stub - (intptr_t)rx) : -1, (unsigned long long)m->slot_xa[k]);
                            shown++;
                        }
                }
            }
            /* A slot whose value is a little before pc: a chain into the middle of this block. Its first word
               would then be no block entry, and the code before pc the tail of whatever translation lives there
               now (the one that was entered is the block whose start a slot names, never the middle). */
            if (in_rx) {
                uint32_t lim = m->nslots < m->max_slots ? m->nslots : m->max_slots;
                int shown = 0;
                for (uint32_t k = 0; m->slots && k < lim && shown < 8; k++) {
                    uint64_t v = (uint64_t)(uintptr_t)hv_slot_dec(m, m->slots[k]);
                    if (!v || v < pc - 0x40 || v > pc) continue;
                    const uint32_t *site = hv_slot_dec(m, m->slot_site[k]), *stub = hv_slot_dec(m, m->slot_stub[k]);
                    fprintf(stderr, "  chain slot %u names rx%+lld, %lld before pc: tseg %x, site rx%+lld, stub rx%+lld\n", k,
                            (long long)((intptr_t)v - (intptr_t)rx), (long long)((intptr_t)pc - (intptr_t)v), m->slot_tseg[k],
                            site ? (long long)((intptr_t)site - (intptr_t)rx) : -1,
                            stub ? (long long)((intptr_t)stub - (intptr_t)rx) : -1);
                    shown++;
                }
                /* The same for the return tables and the branch caches: an entry landing in the middle of this
                   block is how a return or a cached target would get there. */
                {
                    int rshown = 0;
                    for (int i = 0; i < ncpus && rshown < 6; i++) {
                        HvCpu *c = &cpus[i];
                        for (int t = 0; t < HV_IJC_TABLES && rshown < 6; t++) {
                            const uint64_t *tab = (const uint64_t *)c->ret_tab[t];
                            for (size_t k = 0; k < ((size_t)1 << HV_RET_BITS) && rshown < 6; k++) {
                                uint64_t v = tab[k * 2 + 1];
                                if (v < pc - 0x40 || v > pc) continue;
                                fprintf(stderr, "  cpu %d return table %d entry %zu names rx%+lld, %lld before pc (tag %llx, salt %llx)\n",
                                        i, t, k, (long long)((intptr_t)v - (intptr_t)rx), (long long)((intptr_t)pc - (intptr_t)v),
                                        (unsigned long long)tab[k * 2], (unsigned long long)c->ret_salt[t & 1]);
                                rshown++;
                            }
                        }
                    }
                }
            }
        }
        fflush(stderr);
    }
    struct sigaction *prior = sig == SIGILL ? &prior_ill : sig == SIGBUS ? &prior_bus : &prior_segv;
    sigaction(sig, prior, NULL);
}

void (*hv_prof_register)(void);

void hv_vm_set_display_layer(void *layer) {
    CFTypeRef retained = layer ? CFRetain(layer) : NULL;
    os_unfair_lock_lock(&display_lock);
    CFTypeRef previous = display_layer;
    display_layer = retained;
    display_layer_set = 1;
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (pvg) hv_pvg_lite_set_layer(pvg, layer);
    os_unfair_lock_unlock(&display_lock);
    if (previous) CFRelease(previous);
}

void hv_vm_set_display_swap_desired(int swapped) {
    swapped = swapped != 0;
    __atomic_store_n(&display_swap_wanted, swapped, __ATOMIC_RELEASE);
    hv_pvg_lite_set_orientation(swapped);
}

void hv_vm_apply_display_swap(void) {
    int swapped = __atomic_load_n(&display_swap_wanted, __ATOMIC_ACQUIRE);
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (pvg) hv_pvg_lite_apply_swap(pvg, swapped);
    else hv_pvg_lite_set_orientation(swapped);
}

void hv_vm_set_display_swap(int swapped) {
    hv_vm_set_display_swap_desired(swapped);
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (pvg) hv_pvg_lite_apply_swap(pvg, swapped != 0);
}

uint64_t hv_vm_gpu_frames(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    return pvg ? hv_pvg_lite_gpu_frames(pvg) : 0;
}

uint64_t hv_vm_display_swaps(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    return pvg ? hv_pvg_lite_swaps(pvg) : 0;
}

uint64_t hv_vm_display_refreshes(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    return pvg ? hv_pvg_lite_vblanks(pvg) : 0;
}

static void start_refresh(void);
static void stop_refresh(void);
static void start_cache_saver(void);
static void stop_cache_saver(void);

/* The persistent translation cache, written out while the Mac runs. A Mac that is killed -- the
   app swiped away, jetsam, a device shutting down -- never reaches hv_vm_destroy, so waiting for
   the end to write meant a boot's translation was lost exactly when the next start would have
   wanted it most. Two callers: a timer (HV_TRANS_CACHE_SAVE_SEC, 300 s by default) and the app
   going to the background. The dump copies under the cache's own lock and writes beside the file,
   so a write cut short leaves the previous cache whole. */
static pthread_mutex_t cache_save_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_t cache_thread;
static int cache_started;
static volatile int cache_stopped;
/* Cleared, under cache_save_mu, before the machine is torn down: a save that arrives from the app
   while the Mac stops (the background call and a shutdown can be the same moment) waits for the
   mutex, finds this at zero and touches nothing. */
static int cache_available;

void hv_vm_trans_cache_save(void) {
    if (!machine_created) return;
    /* The machine's own path, read at its init: the settings' unsetenv cannot pull
       the environment out from under a save that is running. */
    const char *path = m->trans_cache_path;
    if (!path) return;
    pthread_mutex_lock(&cache_save_mu);
    if (cache_available) hv_machine_trans_cache_save(m, path, 0); /* the guest runs: no image walk (core/machine.c) */
    pthread_mutex_unlock(&cache_save_mu);
}

/* The condvar a stop signals, so the saver sleeps the whole interval in one wait instead of
   waking 100 times a second to count seconds (which is what it did). */
static pthread_mutex_t cache_wait_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cache_wait_cv = PTHREAD_COND_INITIALIZER;

static void *cache_loop(void *unused) {
    (void)unused;
    const char *v = getenv("HV_TRANS_CACHE_SAVE_SEC");
    int every = v ? atoi(v) : 300; /* seconds; 0: only when the machine ends or the app goes away */
    if (every <= 0) return NULL;
    pthread_mutex_lock(&cache_wait_mu);
    while (!cache_stopped) {
        struct timespec due;
        clock_gettime(CLOCK_REALTIME, &due);
        due.tv_sec += every;
        while (!cache_stopped && pthread_cond_timedwait(&cache_wait_cv, &cache_wait_mu, &due) != ETIMEDOUT) {}
        if (cache_stopped) break;
        pthread_mutex_unlock(&cache_wait_mu);
        hv_vm_trans_cache_save();
        pthread_mutex_lock(&cache_wait_mu);
    }
    pthread_mutex_unlock(&cache_wait_mu);
    return NULL;
}

static void start_cache_saver(void) {
    cache_stopped = 0;
    pthread_mutex_lock(&cache_save_mu);
    cache_available = m->trans_cache.recording;
    pthread_mutex_unlock(&cache_save_mu);
    cache_started = m->trans_cache.recording && pthread_create(&cache_thread, NULL, cache_loop, NULL) == 0;
}

static void stop_cache_saver(void) {
    if (!cache_started) return;
    pthread_mutex_lock(&cache_wait_mu);
    cache_stopped = 1;
    pthread_cond_signal(&cache_wait_cv);
    pthread_mutex_unlock(&cache_wait_mu);
    pthread_join(cache_thread, NULL);
    cache_started = 0;
}

int hv_vm_create(const HvVmConfig *c, char *err, size_t errlen) {
    board_reserve();
    if (machine_created) return fail(err, errlen, "The previous machine has not been released.");
    if (primary_started) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    if (!c->rom || !c->disk || !c->aux) return fail(err, errlen, "The ROM, disk and auxiliary storage are all needed.");
    int disk_ready = 0, aux_ready = 0, machine_ready = 0, board_ready = 0;
    const char *errmsg = NULL;
    /* A new boot starts with the walk cache's gate shut: only this boot's first
       drawn frame opens it (board_poll). */
    hv_wc_gate_set(0);
    wc_gate_on = 0;
    struct sigaction ill = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
    ill.sa_sigaction = on_ill;
    if (!signals_installed) {
        sigaction(SIGILL, &ill, &prior_ill);
        sigaction(SIGBUS, &ill, &prior_bus);
        sigaction(SIGSEGV, &ill, &prior_segv);
        signals_installed = 1;
    }
    signal(SIGPIPE, SIG_IGN); /* a guest connection closing at the far end must not end the machine */
    if (hv_disk_open(&disk, c->disk, 0, 0) != 0) {
        errmsg = "Cannot open the disk image.";
        goto create_fail;
    }
    disk_ready = 1;
    if (hv_disk_open(&aux, c->aux, c->aux_offset ? c->aux_offset : 16384, 0) != 0) {
        errmsg = "Cannot open the auxiliary storage.";
        goto create_fail;
    }
    aux_ready = 1;
    size_t jit = c->jit_bytes ? c->jit_bytes : (size_t)768 << 20;
    int r = c->jit_rx ? hv_machine_init_jit(m, c->jit_rx, c->jit_rw, jit) : hv_machine_init(m, jit);
    machine_ready = 1; /* hv_machine_free releases whatever part of the init got as far as allocating */
    if (r != 0) {
        errmsg = "Cannot set up the JIT region.";
        goto create_fail;
    }
    m->log = c->log;
    m->gen_checks = getenv("HV_JIT_POISON") != NULL;
    if (getenv("HV_SLOW_MEM")) m->slow_mem = 1; /* debugging: every load and store through the helper */
    ncpus = c->ncpus < 1 ? 1 : c->ncpus > HV_MAX_CPUS ? HV_MAX_CPUS : c->ncpus;
    m->big_lock_on = ncpus > 1 && getenv("HV_BIG_LOCK"); /* debugging: one CPU in guest code at a time */
    /* The identity this Mac reports (devices/platform.c): a Mac Apple shipped, in the ten-character
       serial form, with the board serial, UUID, model number and ROM that go with it, all from the
       ECID. The NIC reports the same address the ROM does, so the two cannot disagree. */
    uint8_t mac[6];
    hv_platform_mac_from_ecid(c->ecid, mac);
    /* Apple Account compatibility (HvVmConfig.legacy_identity): the profile's own identity instead
       of the ECID's -- a macserial-coherent twelve-character serial, the board serial that goes
       with it, and the profile's ROM MAC, which the NIC's three others spread from. The model is
       the one that serial decodes to (Macmini8,1), and target-type keeps the firmware's own: the
       identity Apple checks is the serial and board serial, not the virtual board. */
    if (c->mac_address) memcpy(mac, c->mac_address, 6);
    HvPlatformId id;
    hv_platform_from_ecid(&id, c->ecid, mac, c->serial);
    if (c->legacy_identity) {
        hv_platform_model(&id, "Macmini8,1");
        if (c->mlb && *c->mlb) snprintf(id.mlb, sizeof id.mlb, "%s", c->mlb);
        id.board_id[0] = 0;
        snprintf(id.serial, sizeof id.serial, "%s", c->serial);
    }
    /* The model chosen in About This Mac is the machine's identity for the config region and the
       device tree, not only a name in the settings: the profile supplies the product name and the
       chip, and the DT walk rewrites the tree's model and product-name with them. Before this the
       tree kept the ECID's profile (Mac13,1 / Mac Studio) even when the picker said Mac17,13. */
    if (c->model && *c->model) hv_platform_model(&id, c->model);
    if (c->product_name && *c->product_name)
        snprintf(id.product_name, sizeof id.product_name, "%s", c->product_name);
    if (c->soc_name && *c->soc_name)
        snprintf(id.soc_name, sizeof id.soc_name, "%s", c->soc_name);
    /* The rest of the identity the Mac's settings can change (HvVmConfig): the board serial, the
       model number and the UUID, over whatever the ECID or the software identity gave. */
    if (c->mlb && *c->mlb) snprintf(id.mlb, sizeof id.mlb, "%s", c->mlb);
    if (c->model_number && *c->model_number)
        snprintf(id.model_number, sizeof id.model_number, "%s", c->model_number);
    if (c->identity_uuid) parse_uuid(c->identity_uuid, id.uuid);
    legacy_identity = c->legacy_identity != 0;
    HvCfgParams cfg = {.nr_cpus = (uint32_t)ncpus, .ecid = c->ecid, .seed = c->seed,
                       .omit_sound_device = c->omit_sound_device, .serial = id.serial,
                       .model = id.model, .soc_name = id.soc_name};
    memcpy(cfg.mac_en0, mac, 6);
    /* The other addresses the firmware hands the guest: distinct, stable, and the Wi-Fi one is what
       the legacy NAC signing path reads even when the guest uses Ethernet. */
    if (!c->installer) {
        uint8_t *other[3] = {cfg.mac_en1, cfg.mac_wifi0, cfg.mac_bt0};
        for (unsigned i = 0; i < 3; i++) {
            memcpy(other[i], mac, 6);
            other[i][5] ^= (uint8_t)(i + 1);
        }
    }
    if (c->installer) cfg.run_installer1 = cfg.run_installer2 = 1;
    if (getenv("HV_RUN_INSTALLER")) { /* experiment: "a,b" for the two installer words */
        unsigned a = 0, b2 = 0;
        sscanf(getenv("HV_RUN_INSTALLER"), "%u,%u", &a, &b2);
        cfg.run_installer1 = a, cfg.run_installer2 = b2;
    }
    {
        char uuid[37];
        hv_platform_uuid_text(id.uuid, uuid);
        fprintf(stderr, "hengevm: platform: %s (%s, %s), serial %s, board %s, model number %s, uuid %s, rom %02x:%02x:%02x:%02x:%02x:%02x%s\n",
                id.model, id.product_name, id.soc_name, id.serial, id.mlb, id.model_number, uuid,
                id.rom[0], id.rom[1], id.rom[2], id.rom[3], id.rom[4], id.rom[5],
                c->installer ? " (an install keeps the firmware's own in the tree)" : "");
    }
    board_ready = 1; /* hv_vmapple_destroy releases whatever create got as far as allocating */
    if (hv_vmapple_create(&board, m, cpus, (c->ram_mb ? c->ram_mb : 2048) << 20, &disk, &aux, &cfg, mac) != 0) {
        errmsg = "Cannot build the machine (not enough memory for the guest's RAM?).";
        goto create_fail;
    }
    if (board.usb) hv_xhci_set_pointer_mode(board.usb, pointer_mode);
    touch_native = 0; /* a new controller starts on the absolute-pointer face */
    touchbar_on = 0;  /* a new controller starts with the panel off the bus */
    if (hv_vmapple_load_rom(&board, c->rom) != 0) {
        errmsg = "Cannot read the ROM (AVPBooter.vmapple2.bin).";
        goto create_fail;
    }
    if (board.usb && board.usb->ts_enabled) {
        HvNativeTouchUSB transport = {board.usb, touch_usb_connect, touch_usb_connected, touch_usb_report, touch_usb_keepalive, touch_usb_mapped};
        hv_native_touch_set_usb(&transport);
    }
    if (board.usb && board.usb->tb_enabled) {
        hv_xhci_touchbar_frame_out(board.usb, touchbar_frame_out, NULL);
        hv_share_touchbar_touch_sink(touchbar_touch_in, NULL);
    } else {
        hv_share_touchbar_touch_sink(NULL, NULL);
    }
    hv_vmapple_reset_cpu(&board);
    hv_legacy_vmm_configure(m); /* account compatibility: on for every guest the policy knows */
    hv_dt_fixup_set_identity(c->installer ? NULL : &id); /* the tree's own properties, if it has them */
    hv_dt_fixup_set_display_identity(!c->omit_display_identity); /* the Mac's display identity switch */
    hv_dt_fixup_set_display_corner(c->display_corner); /* the device's screen corners */
    /* The tree's model identifier and product name become the same Mac the config region names;
       an app that asked for the device Henge runs on (reportHostIdentity) still wins. */
    const char *product_name = c->product_name && *c->product_name ? c->product_name : id.product_name;
    const char *model_id = c->model_id && *c->model_id ? c->model_id : id.model;
    const char *soc_name = c->soc_name && *c->soc_name ? c->soc_name : id.soc_name;
    const char *board_id = id.board_id[0] ? id.board_id : NULL;
    /* A Mac whose model has its own screen (iMac, MacBook Pro) tells macOS its display is the
       built-in one, which turns on the built-in display's behaviour; a Mac mini or Mac Studio
       keeps an external screen, as a real one has none. HV_DISPLAY_EXTERNAL=1 puts the old
       external answer back. */
    if (board.pvg) {
        int external = getenv("HV_DISPLAY_EXTERNAL") != NULL;
        int builtin = !external && hv_platform_model_has_screen(model_id);
        /* The model's own panel with it: its native pixels and physical size, and its
           cut-out (notch / Dynamic Island), so the built-in answer carries the
           geometry the taller menu bar and the island are laid out from. */
        uint32_t mpx_w = 0, mpx_h = 0, mmm_w = 0, mmm_h = 0, mcut_w = 0, mcut_h = 0;
        hv_platform_model_display(model_id, &mpx_w, &mpx_h, &mmm_w, &mmm_h, &mcut_w, &mcut_h);
        hv_pvg_lite_set_builtin_display(builtin);
        hv_pvg_lite_set_model_display(builtin ? mpx_w : 0, builtin ? mpx_h : 0,
                                      builtin ? mmm_w : 0, builtin ? mmm_h : 0,
                                      builtin ? mcut_w : 0, builtin ? mcut_h : 0);
        /* The panel's DisplayID with it: macOS matches the built-in panel's description
           (the cut-out included) by that identity. The page's mode list is untouched,
           so the resolution and the selected mode stay as they were. */
        uint32_t panel_id = builtin ? hv_platform_model_display_id(model_id) : 0;
        hv_pvg_lite_set_display_id(panel_id);
        fprintf(stderr, "hengevm: display: %s (%s), DisplayID %#x\n",
                builtin ? "built-in" : "external", model_id, panel_id);
    }
    dt_fixup_on = !c->installer && hv_dt_fixup_start(board.ram, board.ram_size, VMAPPLE_MEM, product_name, model_id, soc_name, board_id);
    if (dt_fixup_on) {
        hv_dt_fixup_run();
        m->on_kernel_entry = on_kernel_entry;
    }
    if (board.net && !c->no_net) {
        if (hv_net_attach(m, board.net) != 0) fprintf(stderr, "hengevm: user-mode network unavailable\n");
        else net_on = 1;
    }
    sound_on = board.snd && !c->no_sound;
    if (sound_on) hv_audio_attach(board.snd);
    pause_state = 0;
    board.poll = board_poll;
    if (board.vusb && getenv("HV_VUSB_PROBE")) hv_usb_probe_start(board.vusb);
    // The setter and publication share this lock: an older preboot target can
    // never overwrite a monitor change made while the board was being built.
    os_unfair_lock_lock(&display_lock);
    if (display_layer_set && board.pvg) hv_pvg_lite_set_layer(board.pvg, (void *)display_layer);
    atomic_store_explicit(&display_pvg, board.pvg, memory_order_release);
    os_unfair_lock_unlock(&display_lock);
    hv_vm_apply_display_swap(); /* the orientation the host asked for before the page is written */
    atomic_store(&input_stopping, 0);
    start_refresh();
    start_cache_saver();
    machine_created = 1;
    return 0;

create_fail:
    if (board_ready) hv_vmapple_destroy(&board);
    if (disk_ready) hv_disk_close(&disk);
    if (aux_ready) hv_disk_close(&aux);
    if (machine_ready) {
        m->trans_cache_saved = 1; /* nothing ran: the loaded cache need not be written back over a failed boot */
        hv_machine_free(m);
    }
    return fail(err, errlen, errmsg ? errmsg : "Cannot create the machine.");
}

/* Set while the guest's CPU threads run, cleared when CPU 0 has finished with them. A restore writes
   the display page and the device's own state between create and start, and a stopped machine's
   board is about to go: the refresh pends interrupts, so it has to know neither is happening. It is
   declared up here because the teardown below clears it before the refresh thread is stopped. */
static volatile int machine_running;

void hv_vm_destroy(void) {
    if (primary_started && !pthread_equal(primary_thread, pthread_self())) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    if (!machine_created) return;
    /* The bridge excludes readers. Unpublish the display before draining
       queued GPU work; completion callbacks still need the GIC and RAM. */
    os_unfair_lock_lock(&display_lock);
    atomic_store_explicit(&display_pvg, NULL, memory_order_release);
    os_unfair_lock_unlock(&display_lock);
    stop_pointer();
    machine_running = 0;
    hv_native_touch_set_usb(NULL);
    hv_net_detach();
    net_on = 0;
    hv_audio_detach();
    if (dt_fixup_on) { /* the scan thread reads board.ram; it must be done before the RAM goes */
        hv_dt_fixup_stop();
        dt_fixup_on = 0;
    }
    /* Both threads touch the board and the cache: they end before either is torn down. A save that
       is running finishes first, and one arriving after this finds nothing to save. */
    stop_refresh();
    pthread_mutex_lock(&cache_save_mu);
    cache_available = 0;
    pthread_mutex_unlock(&cache_save_mu);
    stop_cache_saver();
    /* Before the board unmaps the guest RAM: the placed-code image reads each block's page to check
       it against the plan, so it cannot be written once vmapple_destroy has unmap'ed it. */
    hv_machine_trans_cache_save(m, m->trans_cache_path, 1);
    m->trans_cache_saved = 1;
    hv_vmapple_destroy(&board);
    hv_disk_close(&disk);
    hv_disk_close(&aux);
    hv_machine_free(m); /* the cache was written above, with RAM still mapped */
    memset(cpus, 0, sizeof(HvCpu) * HV_MAX_CPUS);
    ncpus = 0;
    boot_args_offset = 0;
    boot_last_scan = 0;
    extra_poll = NULL;
    machine_created = 0;
    hv_wc_gate_set(0); /* the next boot starts with the walk cache's gate shut */
    wc_gate_on = 0;
    legacy_identity = 0;
}

int hv_vm_legacy_identity(void) { return legacy_identity; }

static int any_cpu_active(void) {
    for (int i = 0; i < ncpus; i++)
        if (__atomic_load_n(&m->percpu[i].active, __ATOMIC_SEQ_CST)) return 1;
    return 0;
}

static void wake_kicker(void) {
    if (!atomic_load(&kicker_waiting)) return;
    pthread_mutex_lock(&kicker_mu);
    pthread_cond_signal(&kicker_cv);
    pthread_mutex_unlock(&kicker_mu);
}

static void stop_kicker(void) {
    atomic_store(&kicker_stopped, 1);
    wake_kicker();
}

/* The display's refresh runs here, not on a guest CPU's tick: a CPU can spend milliseconds inside
   one chain of translations, and every frame the guest times from that refresh waited for it. The
   poll path (hv_pvg_lite_poll) keeps the GPU channel work, which is device work for CPU 0. */
static pthread_t refresh_thread;
static volatile int refresh_stopped;

static void *refresh_loop(void *unused) {
    (void)unused;
    /* Sleep to the refresh's own due time. This used to poll every 500 us -- twice the rate of the
       fastest mode -- which is 2,000 wakeups a second for the life of the Mac doing nothing, and
       battery the guest never gets back. The refresh tells us when the next one is due (one period
       on from this one, on the clock the guest is handed at +68), so waiting until then is what the
       poll was approximating. Waking a little early absorbs the scheduler's latency and the loop's
       own "is it due yet" check then waits the remainder, which keeps a refresh on its time rather
       than behind it; the bounds notice a display being turned on, a mode change, and a machine
       stopping, none of which can wait 8 ms to be seen. */
    while (!refresh_stopped) {
        HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
        uint64_t due = 0;
        if (pvg && machine_running && !hv_vm_paused()) due = hv_pvg_lite_refresh(pvg);
        uint64_t now = mach_absolute_time();
        uint64_t wait = due ? (due > now ? due - now : 0) : 20000000ull; /* no refresh to keep time for */
        if (due && wait > 250000ull) wait -= 200000ull;
        if (wait < 50000ull) wait = 50000ull;          /* a spurious early return must not spin */
        if (wait > 20000000ull) wait = 20000000ull;    /* 20 ms: display off, stopped, a mode change */
        mach_wait_until(now + wait);
    }
    return NULL;
}

static void start_refresh(void) {
    refresh_stopped = 0;
    refresh_started = pthread_create(&refresh_thread, NULL, refresh_loop, NULL) == 0;
    if (!refresh_started) fprintf(stderr, "hengevm: display refresh: no thread; it runs on CPU 0's tick instead\n");
}

static void stop_refresh(void) {
    if (!refresh_started) return;
    refresh_stopped = 1;
    pthread_join(refresh_thread, NULL);
    refresh_started = 0;
}

static void *kicker_thread(void *unused) {
    (void)unused;
    unsigned kicks = 0;
    while (!atomic_load(&kicker_stopped)) {
        if (!any_cpu_active()) {
            pthread_mutex_lock(&kicker_mu);
            /* Publish before checking again so a CPU leaving WFI cannot miss this waiter. */
            atomic_store(&kicker_waiting, 1);
            while (!any_cpu_active() && !atomic_load(&kicker_stopped))
                pthread_cond_wait(&kicker_cv, &kicker_mu);
            atomic_store(&kicker_waiting, 0);
            pthread_mutex_unlock(&kicker_mu);
            if (atomic_load(&kicker_stopped)) break;
        }
        usleep(1000);
        if (any_cpu_active()) {
            /* CPU 0 keeps the device-poll floor every millisecond. The other CPUs need the QoS
               and accounting visit, which every fourth millisecond is plenty for -- a kick a CPU
               does not need is an exit and a dispatcher pass each, and four CPUs a thousand
               times a second were most of the platform's idle wakeups (henge.log: kick all
               800-1000/s, idle wakeups 27-31K/s). A CPU whose own timer has come due is kicked at
               once: its timer is the dispatcher's to raise, and a run of chained blocks that has
               not reached an exit would otherwise wait for the fourth. */
            uint64_t now = mach_absolute_time();
            int sample = !(++kicks & 3);
            hv_machine_kick_cpu(m, 0);
            for (int i = 1; i < m->ncpus; i++) {
                HvCpu *c = m->cpus[i];
                if (c && (sample || (__atomic_load_n(&c->timer_due, __ATOMIC_RELAXED) &&
                                     now >= __atomic_load_n(&c->timer_due, __ATOMIC_RELAXED))))
                    hv_machine_kick_cpu(m, i);
            }
            /* Which guest processes and QoS the CPUs run: --stats, the efficiency cores'
               load (HvQos), and the login screen's search. The sampler is what runs
               SecurityAgent's process-list walk, and the Face ID unlock's trigger is the
               latch it sets, so it runs while the login screen is unresolved -- not seen,
               or seen and the Mac not logged in yet -- even with the stats and efficiency
               knobs off (HV_STATS's default is 0 now, and HV_EFFICIENCY is off on iOS).
               Seen and gone together, the walk inside is done and a boot with both knobs
               off pays for the sampler no longer. */
            int login_resolved = __atomic_load_n(&m->login_screen_seen, __ATOMIC_RELAXED) &&
                                 __atomic_load_n(&m->login_gone, __ATOMIC_RELAXED);
            if ((m->stats_interval || m->qos.on || !login_resolved) && sample) hv_proc_sample_all(m);
        }
    }
    return NULL;
}

/* A thread that runs guest code. While a block runs its SP register holds the
   guest's SP, a guest address, so the kernel must never push a signal frame
   there: other threads take the asynchronous signals, and a handler that does
   run here (a fault) gets a stack of its own. */
static pthread_key_t stack_key;
static pthread_once_t stack_key_once = PTHREAD_ONCE_INIT;
static void free_cpu_stack(void *memory) {
    stack_t disabled = {.ss_flags = SS_DISABLE};
    sigaltstack(&disabled, NULL);
    free(memory);
}
static void make_stack_key(void) { pthread_key_create(&stack_key, free_cpu_stack); }

void hv_vm_prepare_cpu_thread(void) {
    static __thread int done;
    if (done) return;
    done = 1;
    if (hv_prof_register) hv_prof_register();
    stack_t ss = {.ss_sp = malloc(1u << 16), .ss_size = 1u << 16, .ss_flags = 0};
    if (ss.ss_sp) {
        sigaltstack(&ss, NULL);
        pthread_once(&stack_key_once, make_stack_key);
        pthread_setspecific(stack_key, ss.ss_sp);
    }
    sigset_t set;
    sigfillset(&set);
    sigdelset(&set, SIGSEGV), sigdelset(&set, SIGBUS), sigdelset(&set, SIGILL), sigdelset(&set, SIGTRAP), sigdelset(&set, SIGFPE);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

#if TARGET_OS_IPHONE
/* How many performance cores the host device has: hw.perflevel0.physicalcpu on Apple Silicon
   (3 on a 9-core M4 iPad, 4 on the 10-core models, 4 on an M1/M2 iPad Pro). 3 if the sysctl
   cannot be read, which is the count this app's 3-CPU default was chosen for. */
static int hv_vm_perf_cores(void) {
    static int n = -1;
    if (n < 0) {
        int v = 0;
        size_t sz = sizeof v;
        if (sysctlbyname("hw.perflevel0.physicalcpu", &v, &sz, NULL, 0) == 0 && v > 0) n = v;
        else n = 3;
    }
    return n;
}
#endif

/* iOS parks lower-class threads on efficiency cores readily. With HV_QOS=ui (the default) the
   vCPUs up to the host's performance-core count ask for user interactive, which keeps them on
   the big cores; any vCPU beyond that asks for user initiated instead, so iOS parks it on an
   efficiency core rather than time-slicing it with another vCPU on a performance core (the
   4-CPU log of 2026-12-31: four user-interactive vCPUs on three performance cores). Methods
   that need the extra cores, like a compile or Spotlight's indexing, then get a core of their
   own; the first three keep the whole performance cores. HV_QOS=init or default still puts
   every CPU at that one class, for testing. */
void hv_vm_cpu_qos(int cpu_index) {
    hv_vm_prepare_cpu_thread();
    /* HV_QOS=ui|init|default (testing): the class the guest's CPUs run at. */
    const char *q = getenv("HV_QOS");
#if TARGET_OS_IPHONE
    qos_class_t c = QOS_CLASS_USER_INTERACTIVE;
#else
    qos_class_t c = QOS_CLASS_DEFAULT;
#endif
    if (q && !strcmp(q, "ui")) c = QOS_CLASS_USER_INTERACTIVE;
    else if (q && !strcmp(q, "init")) c = QOS_CLASS_USER_INITIATED;
    else if (q && !strcmp(q, "default")) c = QOS_CLASS_DEFAULT;
    int perf = 0, split = 0;
#if TARGET_OS_IPHONE
    perf = hv_vm_perf_cores();
    if (c == QOS_CLASS_USER_INTERACTIVE && cpu_index >= perf) c = QOS_CLASS_USER_INITIATED, split = 1;
#else
    (void)cpu_index;
#endif
    if (c != QOS_CLASS_DEFAULT) pthread_set_qos_class_self_np(c, 0);
    if (cpu_index >= 0 && cpu_index < HV_MAX_CPUS && cpus[cpu_index].pc_state)
        cpus[cpu_index].pc_state->qos_base = (int)c; /* what this CPU goes back to from the efficiency-core policy (HvQos) */
    if (cpu_index == 0) {
        hv_qos_base = c;
#if TARGET_OS_IPHONE
        if (split || (ncpus > perf && c == QOS_CLASS_USER_INTERACTIVE))
            fprintf(stderr, "hengevm: CPU threads: %d performance core(s); CPUs 0-%d user interactive, %d-%d user initiated (efficiency cores)\n",
                    perf, perf - 1, perf, ncpus - 1);
#else
        (void)perf;
        (void)split;
#endif
    }
}

/* CPUs 1 and up: run whenever PSCI CPU_ON starts them; the machine stops with CPU 0. */
static void *secondary_thread(void *arg) {
    HvCpu *c = arg;
    hv_vm_cpu_qos((int)c->index);
    int r = hv_run(c);
    if (!c->halted)
        fprintf(stderr, "hengevm: cpu %u stopped (%s) at pc %llx el%u\n", c->index, hv_vm_reason_name(r),
                (unsigned long long)c->pc, c->el);
    return NULL;
}

/* The network cable out for a moment and back in, as a Mac waking from sleep sees its network come back: macOS
   renews its address and lets connections that died while it was saved go at once. */
void hv_vm_link_flap(void) {
    if (!machine_created || !board.net) return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        if (!machine_created || !board.net || hv_vm_paused()) return;
        hv_dev_lock(m);
        hv_virtio_net_set_link(board.net, 0);
        hv_dev_unlock(m);
        fprintf(stderr, "hengevm: network link down (after a resume)\n");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            if (!machine_created || !board.net) return;
            hv_dev_lock(m);
            hv_virtio_net_set_link(board.net, 1);
            hv_dev_unlock(m);
            fprintf(stderr, "hengevm: network link up\n");
        });
    });
}

int hv_vm_disk_identity(char *out, size_t n) {
    struct stat a, b;
    if (disk.fd < 0 || aux.fd < 0 || fstat(disk.fd, &a) != 0 || fstat(aux.fd, &b) != 0) return -1;
    snprintf(out, n, "disk %llu %lld %ld.%09ld aux %llu %lld %ld.%09ld", (unsigned long long)a.st_ino, (long long)a.st_size,
             (long)a.st_mtimespec.tv_sec, (long)a.st_mtimespec.tv_nsec, (unsigned long long)b.st_ino, (long long)b.st_size,
             (long)b.st_mtimespec.tv_sec, (long)b.st_mtimespec.tv_nsec);
    return 0;
}

void hv_vm_flush_disks(void) {
    hv_disk_flush(&disk);
    hv_disk_flush(&aux);
}

int hv_vm_run_cpu0(void) {
    return hv_run(&cpus[0]);
}

int hv_vm_paused(void);
static void set_pause_state(int v) {
    pthread_mutex_lock(&pause_mu);
    pause_state = v;
    pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_mu);
}

/* Every CPU halted to be saved (a CPU stopping the machine itself at the same moment keeps its own reason). */
static int all_saving(void) {
    for (int i = 0; i < ncpus; i++)
        if (atomic_load(&cpus[i].halted) != HV_HALT_SAVE) return 0;
    return 1;
}

int hv_vm_finish_pause(void) {
    stop_kicker();
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    memset(secondary_started, 0, sizeof secondary_started);
    if (!all_saving()) return -1;
    paused_counter = hv_counter() - m->cntvoff;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    paused_wall_ns = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
    hv_virtio_blk_stop(board.root_blk);
    hv_virtio_blk_stop(board.aux_blk);
    if (sound_on) hv_audio_detach(); /* the host's player stops; the stream's state stays in the device */
    hv_pvg_lite_quiesce(board.pvg);
    hv_dev_lock(m);
    int idle = hv_virtio_blk_idle(board.root_blk) && hv_virtio_blk_idle(board.aux_blk);
    hv_dev_unlock(m);
    if (!idle) fprintf(stderr, "hengevm: pause: disk requests still in flight; it cannot be saved like this\n");
    pause_clean = idle;
    hv_vm_flush_disks();
    set_pause_state(2);
    return 0;
}

int hv_vm_pause_clean(void) { return hv_vm_paused() && pause_clean; }

/* Where the guest's counter goes on from after a pause or a restore: as much later as the wall clock moved meanwhile, so
   its clock is right at once (macOS then also checks it with the network) -- the counter on a host (an iPhone asleep)
   stops for longer than the wall clock does. A jump of 10 minutes was seen to do no harm beyond what a Mac left alone
   that long does (its display goes off for being idle: hv_vm_start nudges the pointer after it). HV_RESUME_CLOCK=
   continuous: no time passes for the guest at all (its clock is then behind until macOS sets it, which can be hours). */
uint64_t hv_vm_resume_counter(uint64_t counter, int64_t wall_ns) {
    const char *how = getenv("HV_RESUME_CLOCK");
    if (how && !strcmp(how, "continuous")) return counter;
    struct timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    int64_t gone = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec - wall_ns;
    if (getenv("HV_RESUME_SKEW")) gone += (int64_t)atoll(getenv("HV_RESUME_SKEW")) * 1000000000; /* testing: as if away longer */
    atomic_store(&nudge_after_start, 1);
    return gone > 0 ? counter + (uint64_t)gone / 125 * 3 : counter; /* 24 MHz: 3 ticks every 125 ns */
}
uint64_t hv_vm_paused_counter(void) { return paused_counter; }
int64_t hv_vm_paused_wall_ns(void) { return paused_wall_ns; }

int hv_vm_pause(void) {
    pthread_mutex_lock(&pause_mu);
    if (pause_state == 2) {
        pthread_mutex_unlock(&pause_mu);
        return 0;
    }
    if (run_ended) {
        pthread_mutex_unlock(&pause_mu);
        return -1;
    }
    pause_state = 1;
    pthread_mutex_unlock(&pause_mu);
    atomic_store(&input_stopping, 1);
    hv_machine_halt(m, HV_HALT_SAVE);
    pthread_mutex_lock(&pause_mu);
    while (pause_state == 1) pthread_cond_wait(&pause_cv, &pause_mu);
    int r = pause_state == 2 ? 0 : -1;
    pthread_mutex_unlock(&pause_mu);
    return r;
}

int hv_vm_paused(void) {
    pthread_mutex_lock(&pause_mu);
    int r = pause_state == 2;
    pthread_mutex_unlock(&pause_mu);
    return r;
}

int hv_vm_continue(void) {
    pthread_mutex_lock(&pause_mu);
    int paused = pause_state == 2;
    pthread_mutex_unlock(&pause_mu);
    if (!paused) return -1;
    if (cpu0_ours && primary_started && !pthread_equal(primary_thread, pthread_self())) {
        pthread_join(primary_thread, NULL);
        primary_started = 0;
    }
    m->cntvoff = hv_counter() - hv_vm_resume_counter(paused_counter, paused_wall_ns);
    for (int i = 0; i < ncpus; i++) {
        cpus[i].cntvoff = m->cntvoff;
        atomic_store(&cpus[i].halted, HV_HALT_NONE);
    }
    hv_virtio_blk_start(board.root_blk);
    hv_virtio_blk_start(board.aux_blk);
    if (sound_on) {
        hv_audio_attach(board.snd);
        hv_virtio_snd_resume(board.snd);
    }
    atomic_store(&input_stopping, 0);
    set_pause_state(0);
    int r = hv_vm_start(cpu0_ours, exit_cb);
    if (r == 0) hv_vm_apply_display_swap(); /* the host may have turned while the Mac was paused */
    return r;
}

static void *cpu0_thread(void *unused) {
    (void)unused;
    hv_vm_cpu_qos(0);
    int r = hv_vm_run_cpu0();
    if (atomic_load(&cpus[0].halted) == HV_HALT_SAVE && hv_vm_finish_pause() == 0) return NULL;
    pthread_mutex_lock(&pause_mu);
    run_ended = 1;
    if (pause_state == 1) pause_state = 3, pthread_cond_broadcast(&pause_cv);
    pthread_mutex_unlock(&pause_mu);
    /* Finish CPU activity before flushing or telling the UI the Mac stopped.
       CPU 0 can also leave for a fatal execution error. */
    hv_machine_halt(m, HV_HALT_HOST);
    stop_kicker();
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    memset(secondary_started, 0, sizeof secondary_started);
    machine_running = 0; /* the display's refresh has nothing to keep time for now */
    /* A DMA worker can still be writing after the guest CPUs have exited. */
    hv_virtio_blk_stop(board.root_blk);
    hv_virtio_blk_stop(board.aux_blk);
    hv_audio_detach();
    hv_vm_flush_disks();
    if (exit_cb) exit_cb(r);
    return NULL;
}

int hv_vm_start(int cpu0, void (*on_exit)(int reason)) {
    exit_cb = on_exit;
    cpu0_ours = cpu0;
    if (atomic_exchange(&nudge_after_start, 0)) /* someone is back: macOS counts the time away as idle (display off) */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            hv_vm_mouse_move(1, 0);
            hv_vm_mouse_move(-1, 0);
        });
    pthread_mutex_lock(&pause_mu);
    run_ended = 0;
    pthread_mutex_unlock(&pause_mu);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20);
    m->cpu_became_active = wake_kicker;
    atomic_store(&kicker_stopped, 0);
    /* Publish all join handles before CPU 0 can reach its exit callback. */
    for (int i = 1; i < ncpus; i++) {
        secondary_started[i] = pthread_create(&secondary_threads[i], &attr, secondary_thread, &cpus[i]) == 0;
        if (!secondary_started[i]) goto failed;
    }
    kicker_started = pthread_create(&kicker, NULL, kicker_thread, NULL) == 0;
    if (!kicker_started) goto failed;
    if (cpu0) {
        primary_started = pthread_create(&primary_thread, &attr, cpu0_thread, NULL) == 0;
        if (!primary_started) goto failed;
    }
    pthread_attr_destroy(&attr);
    machine_running = 1; /* from here the display's refresh keeps the guest's frame clock */
    return 0;
failed:
    pthread_attr_destroy(&attr);
    hv_machine_halt(m, HV_HALT_HOST);
    stop_kicker();
    for (int i = 1; i < ncpus; i++)
        if (secondary_started[i]) pthread_join(secondary_threads[i], NULL);
    memset(secondary_started, 0, sizeof secondary_started);
    if (kicker_started) pthread_join(kicker, NULL);
    kicker_started = 0;
    return -1;
}

void hv_vm_stop(void) {
    hv_machine_halt(m, HV_HALT_HOST);
}

/* macOS's virtio mouse driver drops BTN_RIGHT, so the right button is a Control-click, with the right
   Control. The USB keyboard is read every 10 ms and the click goes over virtio, so Control goes down
   50 ms before the click and comes up 50 ms after it. The waits run on a serial queue that the pointer's
   moves and buttons all go through, so they stay in order and the caller (often the main thread) never
   waits. The guest's right Control and left button each have two owners, and stay down while either holds them. */
#define HID_RIGHT_CONTROL 0xe4
#define LINUX_KEY_RIGHTCTRL 97
static os_unfair_lock rctrl_lock = OS_UNFAIR_LOCK_INIT;
static int rctrl_user, rctrl_click;
static int left_user, left_click, left_sent; /* only the pointer queue touches these */

static dispatch_queue_t pointer_queue(void) {
    static dispatch_queue_t q;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("henge.pointer", DISPATCH_QUEUE_SERIAL); });
    return q;
}

static void stop_pointer(void) {
    atomic_store(&input_stopping, 1);
    /* The bridge excludes new input. Finish a click already in progress and
       discard queued input before releasing the keyboard and mouse. */
    dispatch_sync(pointer_queue(), ^{
        left_user = left_click = left_sent = 0;
        os_unfair_lock_lock(&rctrl_lock);
        rctrl_user = rctrl_click = 0;
        os_unfair_lock_unlock(&rctrl_lock);
    });
}

static void rctrl_hold(int *owner, int down) {
    os_unfair_lock_lock(&rctrl_lock);
    *owner = down;
    hv_xhci_key(board.usb, HID_RIGHT_CONTROL, rctrl_user || rctrl_click);
    os_unfair_lock_unlock(&rctrl_lock);
}

void hv_vm_key(uint16_t code, int down) {
    hv_qos_input(board_m());
    if (code == LINUX_KEY_RIGHTCTRL) rctrl_hold(&rctrl_user, down);
    else hv_xhci_key_linux(board.usb, code, down);
}

void hv_vm_key_hid(uint8_t usage, int down) {
    hv_qos_input(board_m());
    if (usage == HID_RIGHT_CONTROL) rctrl_hold(&rctrl_user, down);
    else hv_xhci_key(board.usb, usage, down);
}

int hv_vm_key_pending(void) {
    return board.usb ? hv_xhci_key_pending(board.usb) : 0;
}

static void move_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    int64_t packed = (int64_t)(intptr_t)ctx;
    int32_t dx = (int32_t)(packed >> 32), dy = (int32_t)packed;
    /* Always both axes. macOS's virtio mouse keeps the last value of an axis a report leaves out,
       so a report without X or Y moved the pointer by the previous amount again (the pointer kept drifting the
       last way it went while a page scrolled). */
    const HvInputEvent report[] = {
        {HV_EV_REL, HV_REL_X, (uint32_t)dx}, {HV_EV_REL, HV_REL_Y, (uint32_t)dy}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_send_events(board.mouse, report, 3);
}

void hv_vm_cursor_source(int touch) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (pvg) hv_pvg_lite_set_cursor_touch(pvg, touch);
}

void hv_vm_cursor_refresh(void) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (pvg) hv_pvg_lite_cursor_refresh(pvg);
}

void hv_vm_mouse_move(int dx, int dy) {
    hv_qos_pointer(board_m());
    hv_vm_cursor_source(0);
    int64_t packed = (int64_t)((uint64_t)(uint32_t)dx << 32 | (uint32_t)dy);
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)packed, move_now);
}

/* The Mac's power button: PL061 pin 3, which is what QEMU's vmapple wires, and pin 6, which is
   the line Virtualization.framework's own device tree names as the key. Only a line the guest
   enabled an interrupt for can raise one, so pressing both costs nothing. A press asks macOS to
   shut down and lets it close its apps and flush its disks itself; cutting the machine's power at
   once is what leaves the next start reporting an unexpected shutdown.

   The press stays high until the guest reads the line (pl061.c), as Firecracker's power button
   does. A fixed short pulse was gone before an emulated Mac had run its interrupt handler, so
   macOS never saw a press at all. The release after 3 s is a fallback, and lets a second press
   raise a new edge if the first one was missed. */
int hv_vm_power_button(void) {
    if (!machine_created || !board.gpio || !machine_running) return -1;
    /* From here a debugger trap is a panic during an asked-for shutdown: the guest trap gives up in
       repeats instead of dozens (exception.c), so the power-off the user asked for finishes. */
    hv_machine_power_off_asked(m);
    hv_dev_lock(m);
    hv_pl061_set_input(board.gpio, 3, 1);
    hv_pl061_set_input(board.gpio, 6, 1);
    hv_dev_unlock(m);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        if (!machine_created || !board.gpio || !machine_running) return;
        hv_dev_lock(m);
        hv_pl061_set_input(board.gpio, 3, 0);
        hv_pl061_set_input(board.gpio, 6, 0);
        hv_dev_unlock(m);
    });
    /* The press only asks. At the desktop macOS answers a short power-button press with its own
       "Are you sure you want to shut down your computer now?" dialog (LoginWindow's, Shut Down
       the default button) and waits there for Return or a click. Henge has already asked the
       user -- its own confirmation stands in for this one -- and its shutting-down card covers
       the Mac's screen meanwhile, so nobody can answer the guest's dialog: left alone it waits
       for ever, which reads as a shutdown that never happens. So the engine answers it with
       Return itself. The dialog takes a moment to come up on an emulated Mac, and a Return sent
       before it is up would land on the app behind it, so the answer repeats over the first
       seconds; once the dialog is confirmed the guest is tearing down and a stray Return has
       nothing left to act on. */
    for (int i = 0; i < 3; i++) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 + i * 3) * NSEC_PER_SEC),
                       dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            if (!machine_created || !machine_running) return;
            hv_vm_key_hid(0x28, 1); /* Return: the dialog's default button */
            hv_vm_key_hid(0x28, 0);
        });
    }
    return 0;
}

/* Include both zero deltas on a stationary click or scroll, as for motion above. */
static void mouse_action(uint16_t type, uint16_t code, int value) {
    const HvInputEvent report[] = {
        {HV_EV_REL, HV_REL_X, 0}, {HV_EV_REL, HV_REL_Y, 0}, {type, code, (uint32_t)value}, {HV_EV_SYN, 0, 0}
    };
    hv_virtio_input_send_events(board.mouse, report, 4);
}

static void left_update(void) {
    int down = left_user || left_click;
    if (down == left_sent) return;
    left_sent = down;
    mouse_action(HV_EV_KEY, HV_BTN_LEFT, down);
}

static void button_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    intptr_t v = (intptr_t)ctx;
    int button = (int)(v >> 1), down = (int)(v & 1);
    if (button == 0) {
        left_user = down;
        left_update();
    } else if (button == 1 && down != left_click) {
        if (down) {
            rctrl_hold(&rctrl_click, 1);
            usleep(50000);
        }
        left_click = down;
        left_update();
        if (!down) {
            usleep(50000);
            rctrl_hold(&rctrl_click, 0);
        }
    } else if (button == 2) {
        mouse_action(HV_EV_KEY, HV_BTN_MIDDLE, down);
    }
}

void hv_vm_mouse_button(int button, int down) {
    hv_qos_input(board_m());
    if (button < 0 || button > 2) return;
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)(button << 1 | !!down), button_now);
}

/* The guest takes a wheel event as 8 bits: -200 arrives as +56, the wrong way. So big moves go in pieces. */
static void wheel(uint16_t axis, int amount) {
    while (amount) {
        int piece = amount > 100 ? 100 : amount < -100 ? -100 : amount;
        mouse_action(HV_EV_REL, axis, piece);
        amount -= piece;
    }
}

/* The wheel goes through the pointer queue too, so its events stay in order with motion and buttons. */
static void wheel_now(void *ctx) {
    if (atomic_load(&input_stopping)) return;
    int64_t packed = (int64_t)(intptr_t)ctx;
    wheel((uint16_t)(packed & 0xffff), (int32_t)(packed >> 32));
}
static void wheel_async(uint16_t axis, int amount) {
    hv_qos_input(board_m());
    int64_t packed = (int64_t)((uint64_t)(uint32_t)amount << 32 | axis);
    dispatch_async_f(pointer_queue(), (void *)(intptr_t)packed, wheel_now);
}
void hv_vm_mouse_wheel(int dy) { wheel_async(HV_REL_WHEEL, dy); }
void hv_vm_mouse_hwheel(int dx) { wheel_async(HV_REL_HWHEEL, dx); }

void hv_vm_scroll_step(int dx, int dy) {
    hv_qos_input(board_m());
    hv_vm_cursor_source(0);
    /* In touch screen mode a vertical wheel notch rides the touch screen's own absolute-mouse
       face, at the place the guest's pointer already is (its display page), so the Mac scrolls
       under the pointer and the pointer stays put (xhci.c). Sent to the virtio mouse instead,
       the wheel landed under a pointer another device owned, and the touch screen's next
       absolute report pulled the cursor back: scrolling jumped the pointer around instead of
       scrolling in place. A horizontal notch has no face that declares one, so it keeps the
       virtio mouse below. */
    if (pointer_mode == HV_POINTER_TOUCHSCREEN && dy) {
        uint32_t width = 0, height = 0;
        hv_pvg_lite_mode(&width, &height);
        int px = 0, py = 0;
        if (width > 1 && height > 1 && hv_vm_pointer(&px, &py) == 0) {
            /* Display pixels to the absolute face's 0..32767 grid, across pixel centres. */
            int ux = (int)(((long long)px * HV_PT_UNITS + (width - 1) / 2) / (long long)(width - 1));
            int uy = (int)(((long long)py * HV_PT_UNITS + (height - 1) / 2) / (long long)(height - 1));
            hv_xhci_scroll_at(board.usb, ux, uy, dy);
        } else {
            hv_xhci_scroll_at(board.usb, HV_PT_UNITS / 2, HV_PT_UNITS / 2, dy);
        }
        dy = 0;
    }
    if (!dx && !dy) return;
    /* The pointer queue orders wheel steps with clicks. A delayed click can hold
       the queue for 50 ms; discard steps older than one wheel interval. */
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    dispatch_async(pointer_queue(), ^{
        if (!atomic_load(&input_stopping) && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - now < NSEC_PER_SEC / 24)
            hv_virtio_input_scroll_step(board.mouse, dx, dy);
    });
}

void hv_vm_set_pointer_mode(int mode) {
    pointer_mode = mode == HV_POINTER_TOUCHSCREEN ? HV_POINTER_TOUCHSCREEN : HV_POINTER_TRACKPAD;
    if (board.usb) hv_xhci_set_pointer_mode(board.usb, pointer_mode);
    touch_native = 0; /* the controller's face was reset; the next poll asks again */
}
int hv_vm_pointer_mode(void) { return pointer_mode; }

void hv_vm_touch(int id, int phase, int x, int y, uint32_t ts_ms) {
    hv_qos_input(board_m());
    if (pointer_mode == HV_POINTER_TOUCHSCREEN) hv_vm_cursor_source(1);
    int max_x = HV_TP_SENSOR_X, max_y = HV_TP_SENSOR_Y;
    if (pointer_mode == HV_POINTER_TOUCHSCREEN) max_x = max_y = 32767;
    if (x < 0) x = 0;
    if (x > max_x) x = max_x;
    if (y < 0) y = 0;
    if (y > max_y) y = max_y;
    hv_xhci_touch(board.usb, id, phase, x, y, ts_ms);
}

void hv_vm_touch_frame(uint32_t ts_ms) { hv_xhci_touch_frame(board.usb, ts_ms); }

void hv_vm_scroll_pair(int id, int phase, int left, int right, int y, uint32_t ts_ms) {
    hv_qos_input(board_m());
    if (pointer_mode != HV_POINTER_TOUCHSCREEN) hv_vm_cursor_source(0);
    hv_xhci_scroll_pair(board.usb, id, phase, left, right, y, ts_ms);
}

void hv_vm_touch_button(int down) {
    hv_qos_input(board_m());
    hv_xhci_touch_button(board.usb, down);
}

void hv_vm_pointer_at(double x, double y) {
    hv_qos_pointer(board_m());
    hv_xhci_pointer(board.usb, (int)(x * HV_PTR_MAX + 0.5), (int)(y * HV_PTR_MAX + 0.5));
}

void hv_vm_mouse_counts(uint64_t *queued, uint64_t *delivered, uint64_t *dropped, uint32_t *waiting, uint32_t *buffers) {
    hv_virtio_input_counts(board.mouse, queued, delivered, dropped, waiting, buffers);
}

int hv_vm_pointer(int *x, int *y) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    const uint8_t *page = pvg ? hv_pvg_lite_display_page(pvg) : NULL;
    if (!page) return -1;
    uint32_t at = *(const volatile uint32_t *)(page + 0xe00);
    if (at == 0xffffffff) return -1;
    *x = (int)(at & 0xffff), *y = (int)(at >> 16);
    return 0;
}

int hv_vm_snapshot(uint8_t *bgra, int width, int height) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg || width <= 0 || height <= 0) return -1;
    return hv_pvg_lite_snapshot(pvg, bgra, (uint32_t)width, (uint32_t)height);
}

int hv_vm_snapshot_region(uint8_t *bgra, int width, int height, double x, double y, double width_share, double height_share, int with_cursor) {
    HvPvgLite *pvg = atomic_load_explicit(&display_pvg, memory_order_acquire);
    if (!pvg || width <= 0 || height <= 0) return -1;
    return hv_pvg_lite_snapshot_region(pvg, bgra, (uint32_t)width, (uint32_t)height, x, y, width_share, height_share, with_cursor);
}

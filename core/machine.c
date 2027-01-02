#include "machine.h"

#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <os/os_sync_wait_on_address.h>
#include <pthread/qos.h>
#include <TargetConditionals.h>
#include <arm_acle.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "amx.h"
#include "anchor.h"
#include "jit_image.h"
#include "mmu.h"
#include "proc_scan.h"
#include "sysreg.h"
#include "translate.h" /* hv_branch_retarget, for the exits HV_REVIVE unchains; HV_MAX_BLOCK_INSNS, for the cache's fingerprint */

extern void hv_exit(void);
extern void hv_helper_entry(void);
extern void hv_helper_thunk(void);
extern void hv_memslow_thunk(void);
extern void hv_chain_thunk(void);
extern void hv_ijc_thunk(void);
extern void hv_ijc_exit_thunk(void);
extern void hv_ijc_raw_thunk(void);
extern void hv_xjump_thunk(void);
extern void hv_ret_thunk(void);
extern void hv_call_thunk(void);
extern void hv_ijc0_thunk(void);
extern void hv_exit_pc_thunk(void);

static int init_rest(HvMachine *m);
static void page_async_start(HvMachine *m);

int hv_knob[HV_K_COUNT];
/* HV_SYNC_BOOST: hv_cpu_sync's nudge, declared here for knobs_init (its helpers sit below). */
static int sync_boost_on;
static const char *const hv_knob_names[HV_K_COUNT] = {"HV_NO_RAS", "HV_SUPERBLOCKS", "HV_GROUPS", "HV_WFI_SPIN", "HV_FLUSH", "HV_K1", "HV_K2", "HV_K3", "HV_TLBT", "HV_JIT_CAP", "HV_SYNC_WAIT", "HV_SWITCH_FLUSH", "HV_RANGE_DROP", "HV_MOVIMM", "HV_PREDSTAT", "HV_WALK_LOG", "HV_HOIST_CHECK", "HV_IJC_PAGES", "HV_DNS_PROXY", "HV_JIT_SEGMENTS", "HV_TLB_FLUSH_ALL", "HV_SMC_FINE", "HV_REVIVE", "HV_EVICT_OWN", "HV_VTDEC", "HV_ANCHORS", "HV_PRECACHE", "HV_SMC_ISLAND", "HV_UNIT", "HV_AOT", "HV_ASYNC", "HV_TLBI_DEFER", "HV_JIT_IMAGE", "HV_EVICT_INC", "HV_OUTLINE"};
static void knobs_init(void) {
    for (int i = 0; i < HV_K_COUNT; i++)
        hv_knob[i] = getenv(hv_knob_names[i]) ? atoi(getenv(hv_knob_names[i])) : 0;
    /* HV_ANCHORS (user mappings' translation anchors) and HV_PRECACHE (a page's other block
       starts recorded as it is first translated) are on by default: they change what the cache
       holds, not what any emitter writes, so they are runtime policy, not emitter shape. */
    if (!getenv("HV_ANCHORS")) hv_knob[HV_K_ANCHORS] = 1;
    if (!getenv("HV_PRECACHE")) hv_knob[HV_K_PRECACHE] = 1;
    /* HV_UNIT: a user page's blocks are translated in one pass (its own start, every in-page branch
       target and the word after every call and indirect branch) and their in-page exits linked
       directly at placement instead of through the dispatcher's chaining. Runtime policy only: the
       emitted words are the same as a plain translation's. Off unless asked in the core build; the
       app's Engine settings turn it on by default. */
    if (!getenv("HV_UNIT")) hv_knob[HV_K_UNIT] = 0;
    /* HV_AOT: a page's other block starts are placed from the translation cache when the page is
       first translated, not only recorded as plans (hv_translate_precache_page). Runtime policy:
       the emitted words are the same. Off unless asked in the core build; the app's Engine settings
       turn it on. It needs a recording translation cache: the pass runs from the cache's plans. */
    if (!getenv("HV_AOT")) hv_knob[HV_K_AOT] = 0;
    /* HV_ASYNC: the page pass runs on a worker thread instead of the translating CPU's own thread
       (hv_page_async_enqueue, core/machine.c; hv_translate_page_async, core/translate.c). A runtime
       choice only (the emitted words are the same); off unless asked in the core build, on in the
       app's Engine settings. */
    if (!getenv("HV_ASYNC")) hv_knob[HV_K_ASYNC] = 0;
    /* HV_TLBI_DEFER: a broadcast TLBI's acknowledgement wait moves from the TLBI instruction to the
       next guest DSB (hv_tlbi_defer_sync; the translated DSB reads HvCpu.tlbi_pend inline and takes
       HV_OP_BARRIER only when something is pending). On unless asked off. */
    if (!getenv("HV_TLBI_DEFER")) hv_knob[HV_K_TLBIDEFER] = 1;
    /* HV_JIT_IMAGE: the placed-code image (core/jit_image.c) -- the previous boot's placed words go
        back at the offsets they were written at, under the translation cache's plans. A runtime
        choice (nothing in the emitter changes); off unless asked in the core build, on in the app's
        Engine settings, like HV_AOT. Capture needs a recording translation cache, whose plans carry
        the pool's kinds and the sites the restore rebuilds from. */
    if (!getenv("HV_JIT_IMAGE")) hv_knob[HV_K_IMAGE] = 0;
    /* HV_EVICT_INC: the eviction's scan reads the segment's own list of the exits other segments
        chained into it (HvMachine.slot_inc, appended at hv_slot_target_insert) instead of walking
        every slot's tag byte. A runtime choice: the appends never stop, so the scan's mode can
        turn mid-boot, and the flat scan stays for a segment whose list could not grow. Off unless
        asked in the core build (the tests drive both), on in the app's Engine settings. */
    if (!getenv("HV_EVICT_INC")) hv_knob[HV_K_EVICTINC] = 0;
    /* HV_OUTLINE (15 unless asked; a mask: 1 returns, 2 calls, 4 indirect branches, 8 dispatcher
       exits; 0 turns them all off): the emitter's hot sequences that every block of a kind
       carries -- a return's lookup, a call's return-table store, an indirect branch's lookup and
       the dispatcher exit's PC -- branch to shared thunks in host/enter.S through the block's
       chunk loader instead of carrying their own copy of the words. The emitted words change
       (smaller blocks), so it is in knob_affects_cache; the tests and the bench run with parts
       off to price the hop of each against the density win. */
    if (!getenv("HV_OUTLINE")) hv_knob[HV_K_OUTLINE] = 15;
    if (getenv("HV_NO_RAS") && !*getenv("HV_NO_RAS")) hv_knob[HV_K_NO_RAS] = 1;
    /* HV_SWITCH_FLUSH=2 (the checked skip): a local TLBI VMALLE1 within 20 us of a TTBR0 change is left out, one
       skip in 128 verified first with hv_tlb_check_all and the flush done if anything it kept no longer matches.
       It used to be off unless asked, after a checked skip on the phone found a kept user entry out of date (a
       stack page, no mapping) -- the stale state that flush exists to retire, since xnu reusing a hardware ASID
       can leave every process's kept entries stale, not just the incoming one's. But with the skip off, macOS 27
       panics in the guest and with it checked it reaches the desktop: xnu issues that flush about 800 times a
       second, so doing it each time is what the boot cannot survive. What is wrong with a whole-TLB flush at that
       rate is the next thing to find (HV_TLB_FLUSH_ALL=1 clears all four tables instead of the entries logged as
       filled since the last flush, and is the first test: an entry installed without being logged would then be
       the one that never goes). 1: skip unchecked. 3 (the default since the switch_flush_pc table grew
       to 16 kernel-half PCs and its window to 500 us): also leaves out the ones 20-500 us after the
       switch when they are at a switch PC, which is most of what a loaded boot issues. */
    hv_knob[HV_K_SWITCHFLUSH] = getenv("HV_SWITCH_FLUSH") ? atoi(getenv("HV_SWITCH_FLUSH")) : 3;
    if (!getenv("HV_IJC_PAGES")) hv_knob[HV_K_IJCPAGES] = 1;
    if (!getenv("HV_DNS_PROXY")) hv_knob[HV_K_DNSPROXY] = 1;
    if (!getenv("HV_RANGE_DROP")) hv_knob[HV_K_RANGEDROP] = 256;
    if (!getenv("HV_SYNC_WAIT")) hv_knob[HV_K_SYNCWAIT] = 1;
    sync_boost_on = getenv("HV_SYNC_BOOST") ? atoi(getenv("HV_SYNC_BOOST")) : 1;
    /* On: a write to a page with translated code only drops its blocks when it lands on instructions one was made
       from (hv_code_written); the value is how many other writes a page takes before it is dropped anyway. */
    if (!getenv("HV_SMC_FINE")) hv_knob[HV_K_SMCFINE] = 2048;
    /* On: a plain store into a code page whose write the SMC check would keep answers in the block (the
       code-page store island), instead of leaving for the helper. Needs HV_SMC_FINE, whose protocol it
       carries out; the emitted words change, so it is in knob_affects_cache. */
    if (!getenv("HV_SMC_ISLAND")) hv_knob[HV_K_SMCISLAND] = 1;
    /* Off: HV_REVIVE puts back a stale block whose instructions did not change instead of translating it again. Off
       by default so the same build can be compared with it on and off, from the knob or the phone's settings. */
    if (!getenv("HV_REVIVE")) hv_knob[HV_K_REVIVE] = 0;
}

static uint64_t trans_cache_fingerprint(HvMachine *m);

/* Which knobs change what the translator emits (and so what a plan contains). Every other knob is a
   runtime policy: switching it between boots must not refuse a whole saved cache (the 2026-12-26 log
   lost a 1.2 GB cache to HV_SWITCH_FLUSH 2 -> 3 alone). Keep in step with the reads of hv_knob in
   core/translate.c; the emitter stamp catches a translator change itself. */
static int knob_affects_cache(int k) {
    switch (k) {
    case HV_K_NO_RAS:
    case HV_K_SUPERBLOCKS:
    case HV_K_GROUPS:
    case HV_K_TEST1:
    case HV_K_TEST2:
    case HV_K_TEST3:
    case HV_K_TLBT:
    case HV_K_MOVIMM:
    case HV_K_PREDSTAT:
    case HV_K_HOIST:
    case HV_K_SMCISLAND:
    case HV_K_OUTLINE:
        return 1;
    default:
        return 0;
    }
}

int hv_knob_set(HvMachine *m, const char *name, int value) {
    for (int i = 0; i < HV_K_COUNT; i++)
        if (!strcmp(name, hv_knob_names[i])) {
            hv_knob[i] = value;
            /* A plan made under another emitter setting is not a plan under this one: the cache holds
               what the knobs were when each block was emitted, and a file written now must not be
               replayed by a boot whose emitter knobs are the others (the fingerprint names exactly
               the knobs that change the words, init_rest). An emitter knob changed while a Mac runs
               starts the cache again from the new setting; a runtime-only knob leaves the saved plans
               alone, since its fingerprint did not move. */
            if (m && knob_affects_cache(i) && m->trans_cache.entries &&
                (m->trans_cache.capacity || m->trans_cache.arena_capacity)) {
                pthread_mutex_lock(&m->trans_cache.lock);
                hv_trans_cache_reset(&m->trans_cache);
                m->trans_cache.fingerprint = trans_cache_fingerprint(m);
                pthread_mutex_unlock(&m->trans_cache.lock);
            }
            __atomic_store_n(&m->flush_pending, 1, __ATOMIC_SEQ_CST);
            hv_machine_kick_all(m);
            return 1;
        }
    return 0;
}

int hv_machine_init(HvMachine *m, size_t jit_bytes) {
    knobs_init();
    memset(m, 0, sizeof *m);
    if (hv_jit_region_open(&m->jit, jit_bytes) != 0) return -1;
    return init_rest(m);
}

int hv_machine_init_jit(HvMachine *m, void *rx, void *rw, size_t jit_bytes) {
    knobs_init();
    memset(m, 0, sizeof *m);
    if (hv_jit_region_attach(&m->jit, rx, rw, jit_bytes) != 0) return -1;
    return init_rest(m);
}

/* Efficiency cores (HvQos). HV_EFFICIENCY=off (the default, here and on iOS since 2026-12-02) | background |
   utility: the class the CPU threads take when nobody is using the Mac and it is not busy. Off by default because a
   guest at background class runs its launches on the efficiency cores: an iPad measured every app loading much faster
   with it off (see CHANGELOG), and the Mac's CPU threads are what a person waits on. HV_EFFICIENCY_HOLD_MS: how
   long input keeps them fast (3000). HV_EFFICIENCY_UP / _DOWN: busy CPU threads, smoothed, at which they go fast
   without input (1.0: one vCPU's worth, since a launch spreads over threads and windowserver and four busy foreground
   vCPUs, the old value, is a load a five-CPU guest rarely shows) and below which they go back (0.6, held for
   HV_EFFICIENCY_SETTLE_MS, 2000). Busy counts only the guest's foreground work, the share of the
   CPUs' samples whose guest thread has HV_EFFICIENCY_FG_QOS (4: default, xnu's legacy) or higher: macOS gives its
   chores (Spotlight, software update, trustd's database refresh, accessory updates) utility or background QoS, and
   on a Mac they would run on its efficiency cores too. 0 counts everything. HV_EFFICIENCY_THREAD_UP / _KEEP: see
   HvQos.thread_up. HV_EFFICIENCY_POINTER=default|utility|off: see HvQos.pointer_class (default on iOS, off on the
   Mac tool, like HV_EFFICIENCY). Inert while HV_EFFICIENCY is off, which is now the default: hv_qos_pointer returns
   at once then. */
int hv_qos_base = QOS_CLASS_DEFAULT;

static void qos_init(HvMachine *m) {
    HvQos *q = &m->qos;
    const char *e = getenv("HV_EFFICIENCY");
    /* Off, not background: while the policy ran the guest's launches were demoted to the efficiency cores 3 s after
       the last input and stayed there until 4.0 foreground vCPUs were busy, which a desktop launch does not reach. */
#if TARGET_OS_IPHONE
    if (!e) e = "off";
#endif
    q->on = 1;
    if (e && !strcmp(e, "background")) q->slow = QOS_CLASS_BACKGROUND;
    else if (e && !strcmp(e, "utility")) q->slow = QOS_CLASS_UTILITY;
    else q->on = 0;
    const char *v;
    q->hold = (uint64_t)((v = getenv("HV_EFFICIENCY_HOLD_MS")) ? atoi(v) : 3000) * 24000;
    q->settle = (uint64_t)((v = getenv("HV_EFFICIENCY_SETTLE_MS")) ? atoi(v) : 2000) * 24000;
    q->period = 100 * 24000; /* 100 ms */
    q->up = (v = getenv("HV_EFFICIENCY_UP")) ? atof(v) : 1.0;
    q->down = (v = getenv("HV_EFFICIENCY_DOWN")) ? atof(v) : 0.6;
    /* Fast for the start (HV_EFFICIENCY_GRACE_S, 90): a boot is busy from the start, and long stretches of it run on
       one CPU, which never looks busy enough to go fast for load. */
    q->grace = (uint64_t)((v = getenv("HV_EFFICIENCY_GRACE_S")) ? atoi(v) : 90) * 24000000ull;
    q->fg_qos = (v = getenv("HV_EFFICIENCY_FG_QOS")) ? atoi(v) : 4;
    q->thread_up = (v = getenv("HV_EFFICIENCY_THREAD_UP")) ? atof(v) : 0.9;
    q->thread_keep = (v = getenv("HV_EFFICIENCY_THREAD_KEEP")) ? atof(v) : 0.35;
    v = getenv("HV_EFFICIENCY_POINTER");
#if TARGET_OS_IPHONE
    if (!v) v = "default"; /* an iPad left idle while only the pointer moved ran cooler and drew less battery (build 162) */
#endif
    if (v && !strcmp(v, "default")) q->pointer_class = QOS_CLASS_DEFAULT;
    else if (v && !strcmp(v, "utility")) q->pointer_class = QOS_CLASS_UTILITY;
    q->want = q->apply = HV_QOS_FAST;
}

/* Slow -> fast: input, the start (grace), more busy CPU threads than the efficiency cores carry (up, measured
   there), or a foreground guest thread running nearly all the time (thread_up). Fast -> slow: no input, busy below
   down (measured on the performance cores) for settle, and no such thread still above thread_keep. */
int hv_qos_decide(HvQos *q, uint64_t now, double busy, double top, int input) {
    if (now < q->grace_until) input = 1;
    if (top >= q->thread_up) q->held = 1; /* fast or slow: a thread that fills a CPU */
    else if (top < q->thread_keep) q->held = 0;
    if (busy >= q->down || q->held) q->low_since = 0; /* input does not restart it: idle through an input's hold, slow at its end */
    else if (!q->low_since) q->low_since = now;
    if (q->want == HV_QOS_SLOW) {
        if (input || busy >= q->up || q->held) q->want = HV_QOS_FAST;
    } else if (!input && q->low_since && now - q->low_since >= q->settle) {
        q->want = HV_QOS_SLOW;
    }
    if (q->want == HV_QOS_FAST) q->why = input ? 0 : 1;
    return q->want;
}

int hv_qos_apply(HvQos *q, uint64_t now, double busy, double top, int input, int pointer) {
    if (pointer && busy >= q->down) input = 1; /* pointing while the Mac works: as any input */
    int want = hv_qos_decide(q, now, busy, top, input);
    return want == HV_QOS_SLOW && pointer ? HV_QOS_POINTER : want;
}

/* One CPU at a time (eval_at taken with a compare-and-swap) measures how busy the CPU threads were; each CPU thread
   then moves itself, as only a thread can (pthread_set_qos_class_self_np). */
void hv_qos_follow(HvCpu *cpu, uint64_t now) {
    HvMachine *m = cpu->m;
    HvQos *q = &m->qos;
    uint64_t due = __atomic_load_n(&q->eval_at, __ATOMIC_RELAXED);
    if (now >= due && __atomic_compare_exchange_n(&q->eval_at, &due, now + q->period, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        uint64_t dt = q->last_eval ? now - q->last_eval : 0;
        double busy_ns = 0;
        for (int i = 0; i < m->ncpus && i < 8; i++) {
            mach_port_t t = m->percpu[i].thread;
            if (!t) continue;
            thread_basic_info_data_t ti;
            mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
            if (thread_info(t, THREAD_BASIC_INFO, (thread_info_t)&ti, &n) != KERN_SUCCESS) continue;
            uint64_t ns = ((uint64_t)ti.user_time.seconds + (uint64_t)ti.system_time.seconds) * 1000000000ull +
                          ((uint64_t)ti.user_time.microseconds + (uint64_t)ti.system_time.microseconds) * 1000ull;
            if (q->cpu_ns[i] && ns >= q->cpu_ns[i]) busy_ns += (double)(ns - q->cpu_ns[i]);
            q->cpu_ns[i] = ns;
        }
        if (!q->last_eval) q->grace_until = now + q->grace;
        q->last_eval = now;
        uint64_t fg = 0, all = 0; /* guest-thread samples since the last evaluation (an unread QoS counts as foreground) */
        for (int k = 0; k < 8; k++) {
            uint64_t c = __atomic_load_n(&q->qos_n[k], __ATOMIC_RELAXED), d = c - q->qos_seen[k];
            q->qos_seen[k] = c;
            all += d;
            if (!k || k >= q->fg_qos) fg += d;
        }
        if (dt) {
            double busy = busy_ns / ((double)dt * 125.0 / 3.0); /* 24 MHz ticks to ns */
            double a = (double)dt / (12000000.0 + (double)dt); /* about half a second */
            q->busy += (busy - q->busy) * a;
            q->fg_w += ((double)fg - q->fg_w) * a;
            q->all_w += ((double)all - q->all_w) * a;
            q->busy_fg = q->busy * (q->all_w >= 0.5 ? q->fg_w / q->all_w : 1.0); /* too few samples: all of it */
            int before = q->apply, why = q->why;
            q->ticks[before == HV_QOS_SLOW ? 2 : before == HV_QOS_POINTER ? 3 : why] += dt;
            int input = now - __atomic_load_n(&q->input_at, __ATOMIC_RELAXED) < q->hold;
            int pointer = q->pointer_class && now - __atomic_load_n(&q->pointer_at, __ATOMIC_RELAXED) < q->hold;
            double top = (double)__atomic_load_n(&q->top_pm, __ATOMIC_RELAXED) / 1000.0;
            int apply = hv_qos_apply(q, now, q->busy_fg, top, input, pointer);
            if (apply != before) q->switches++;
            __atomic_store_n(&q->apply, apply, __ATOMIC_RELAXED);
        }
    }
    int want = __atomic_load_n(&q->apply, __ATOMIC_RELAXED);
    HvPerCpu *p = cpu->pc_state;
    if (want != p->qos_have) {
        /* Each CPU's fast class is its own: vCPUs beyond the host's performance cores run at
           user initiated instead of user interactive (host/vm.c, hv_vm_cpu_qos), and coming
           back from the efficiency-core policy must not put them on the wrong class. */
        qos_class_t base = (qos_class_t)(p->qos_base ? p->qos_base : hv_qos_base);
        pthread_set_qos_class_self_np(want == HV_QOS_SLOW ? (qos_class_t)q->slow : want == HV_QOS_POINTER ? (qos_class_t)q->pointer_class
                                                                                                        : base, 0);
        p->qos_have = want;
        hv_cpu_stats(cpu)->qos_moves++;
    }
}

/* Which guest process and QoS each CPU is running, sampled by the kicker every fourth millisecond while the CPU is
   active (one asleep in WFI is not: the samples are the CPUs' running time), for --stats and the efficiency cores.
   xnu keeps the current thread in TPIDR_EL1; from it thread->t_tro->tro_proc->p_name. HV_PROC_OFFS=t_tro,tro_proc,
   p_name: the offsets, macOS 15.6.1 (24G90) by default (current_thread_ro, current_proc and proc_selfname there). A
   name that is not plain text counts as "?": a kernel that moved p_name is tried at the other measured offset, and
   one that moved it somewhere else has no name and no QoS read. HV_THREAD_QOS_OFFS=effective_policy,base_pri: the
   thread's fields thread_get_ipc_propagate_attr reads (24G90: 0x4b0, 0x1e6). */
int hv_guest_qos(uint32_t effective_policy, int base_pri) {
    int qos = (int)(effective_policy >> 14 & 7); /* thep_qos */
    if (qos) return qos;
    /* None set (kernel threads, fixed-priority ones like WindowServer's): what thread_user_promotion_qos_for_pri
       makes of the base priority. */
    return base_pri > 45 ? 6 : base_pri > 36 ? 5 : base_pri > 30 ? 4 : base_pri > 19 ? 3 : base_pri >= 4 ? 2 : 1;
}

static int read_kva(HvCpu *cpu, uint64_t va, void *out, size_t n) {
    uint8_t *o = out;
    while (n) {
        HvWalk w;
        hv_mmu_walk(cpu, va, HV_ACC_READ, 1, &w);
        if (w.fsc) return -1;
        HvRam *ram = hv_ram_lookup(cpu->m, w.pa);
        size_t in_page = (size_t)(0x4000 - (va & 0x3fff));
        size_t k = n < in_page ? n : in_page;
        if (!ram || w.pa < ram->pa || w.pa - ram->pa + k > ram->size) return -1;
        memcpy(o, ram->host + (w.pa - ram->pa), k);
        o += k, va += k, n -= k;
    }
    return 0;
}

/* The guest's kernel memory for the process-list walk (proc_scan.c): up to n bytes from va,
   stopping at the first page that is not mapped. */
static size_t proc_mem_read(void *ctx, uint64_t va, void *out, size_t n) {
    HvCpu *cpu = ctx;
    size_t got = 0;
    while (got < n) {
        size_t part = 0x4000 - (size_t)((va + got) & 0x3fff);
        if (part > n - got) part = n - got;
        if (read_kva(cpu, va + got, (uint8_t *)out + got, part)) break;
        got += part;
    }
    return got;
}

/* The name at proc + off, if what is there reads as one. p_name is a NUL-terminated C string of up to 17
   bytes (the pair hv_legacy_vmm_process_name_at checks is command_t then proc_name_t, 17 bytes apart). */
static int proc_name_at(HvCpu *cpu, uint64_t proc, uint64_t off, char name[24]) {
    char raw[24];
    if (read_kva(cpu, proc + off, raw, sizeof raw - 1)) return 0;
    raw[sizeof raw - 1] = 0;
    int ok = raw[0] != 0;
    for (int i = 0; raw[i]; i++) ok &= raw[i] >= 0x20 && raw[i] < 0x7f;
    if (!ok) return 0;
    memcpy(name, raw, sizeof raw);
    return 1;
}

/* w: the time since the last sampling round (ticks), which this sample stands for. */
static void proc_sample(HvCpu *cpu, uint64_t w) {
    HvPerCpu *p = cpu->pc_state;
    if (!p) return;
    static uint64_t offs[5];
    static uint64_t named_with_other; /* the alternate p_name offset this kernel needed, once reported */
    static int got, fixed;
    if (!got) {
        offs[0] = 0x3d8, offs[1] = 0x18, offs[2] = 0x5dd, offs[3] = 0x4b0, offs[4] = 0x1e6;
        const char *e = getenv("HV_PROC_OFFS");
        fixed = e != NULL; /* the offsets were given: used as they are, with no second guess */
        if (e) sscanf(e, "%lli,%lli,%lli", (long long *)&offs[0], (long long *)&offs[1], (long long *)&offs[2]);
        if ((e = getenv("HV_THREAD_QOS_OFFS"))) sscanf(e, "%lli,%lli", (long long *)&offs[3], (long long *)&offs[4]);
        got = 1;
    }
    HvProcSample *t = p->procs;
    if (!t) {
        if (!(t = calloc(HV_PROC_SLOTS, sizeof *t))) return;
        __atomic_store_n(&p->procs, t, __ATOMIC_RELEASE);
    }
    uint32_t gen = __atomic_load_n(&cpu->m->proc_gen, __ATOMIC_RELAXED);
    if (p->proc_gen != gen) {
        for (int i = 0; i < HV_PROC_SLOTS; i++) __atomic_store_n(&t[i].n, 0, __ATOMIC_RELAXED), t[i].el1 = t[i].low = 0, t[i].proc = 0;
        p->proc_gen = gen;
    }
    uint64_t thread = cpu->tpidr_el1, tro = 0, proc = 0;
    char name[24] = "?";
    int qos = 0, idle = __atomic_load_n(&p->in_wait, __ATOMIC_RELAXED);
    if (idle) {
        strlcpy(name, "(idle wait)", sizeof name); /* the guest's idle loop, waiting in place */
        proc = 1;
    } else if (cpu->sctlr_el1 & 1 && thread >> 48 == 0xffff && !read_kva(cpu, thread + offs[0], &tro, 8) && tro >> 48 == 0xffff &&
        !read_kva(cpu, tro + offs[1], &proc, 8) && proc >> 48 == 0xffff) {
        if (!proc_name_at(cpu, proc, offs[2], name) && !fixed) {
            /* Nothing readable at the 24G90 offset. p_name sits at another place on a later kernel; the two
               measured ones are tried in turn, and whichever reads as a name is kept for the session, so the
               per-sample cost stays one read. A kernel that moved it further still names every process "?" --
               this only widens which releases are named, it does not guess past a wrong read. */
            static const uint64_t other[] = {0x5cd, 0x5dc, 0x5cc, 0x5bc, 0x5bd};
            for (size_t i = 0; i < sizeof other / sizeof *other; i++) {
                if (other[i] == offs[2]) continue;
                if (!proc_name_at(cpu, proc, other[i], name)) continue;
                if (!__atomic_exchange_n(&named_with_other, other[i], __ATOMIC_ACQ_REL))
                    fprintf(stderr, "hengevm: process names: p_name is at +%llx on this kernel, not +%llx\n",
                            (unsigned long long)other[i], (unsigned long long)offs[2]);
                offs[2] = other[i];
                break;
            }
        }
        uint32_t policy;
        int16_t base_pri;
        /* Only where the name read right: the offsets fit this kernel. */
        if (name[0] != '?' && !read_kva(cpu, thread + offs[3], &policy, 4) && !read_kva(cpu, thread + offs[4], &base_pri, 2))
            qos = hv_guest_qos(policy, base_pri);
        /* The login screen's password field is SecurityAgent's window (Authorization
           Services' login-window agent): a sign the login window is open. It is already
           there over the boot's Apple logo, so the latch is not the moment to ask —
           SessionView's biometricUnlock waits for the login window's own picture. It
           sleeps between key presses and can be missed while it runs, so
           hv_proc_sample_all also finds it on the process list (proc_scan.c). */
        if (!strncmp(name, "SecurityAgent", sizeof "SecurityAgent" - 1) &&
            !__atomic_exchange_n(&cpu->m->login_screen_seen, 1, __ATOMIC_RELAXED))
            fprintf(stderr, "hengevm: process samples named SecurityAgent: the login screen is up\n");
    }
    /* The last proc_t read while it ran: a live process for the process-list walk to
       start from (proc_scan.c). Kept fresh, so a process that exits before the next walk
       is never the only start. */
    strlcpy(p->proc_name, name, sizeof p->proc_name); /* print_stats names the CPU with it */
    if (proc && (proc >> 40) == 0xfffffe)
        __atomic_store_n(&cpu->m->proc_sample_ptr, proc, __ATOMIC_RELAXED);
    if (!idle) { /* only the kicker writes these */
        HvQos *q = &cpu->m->qos;
        uint64_t *c = &q->qos_n[qos];
        __atomic_store_n(c, *c + 1, __ATOMIC_RELAXED);
        if ((!qos || qos >= q->fg_qos) && thread >> 48 == 0xffff) { /* this foreground thread's time this second */
            uint32_t h = (uint32_t)((thread >> 4) * 0x9e3779b97f4a7c15ull >> 58);
            for (int k = 0; k < 64; k++) {
                int i = (int)((h + (uint32_t)k) & 63);
                if (q->thr[i].thread == thread || !q->thr[i].thread) {
                    q->thr[i].thread = thread, q->thr[i].ticks += w;
                    break;
                }
            }
        }
    }
    if (name[0] == '?') proc = 0;
    int el1 = cpu->el != 0, low = qos >= 1 && qos <= 3;
    uint32_t slot = (uint32_t)((proc >> 4) * 0x9e3779b97f4a7c15ull >> 59);
    for (int k = 0; k < HV_PROC_SLOTS; k++) {
        HvProcSample *s = &t[(slot + k) % HV_PROC_SLOTS];
        if (s->n && s->proc == proc) {
            __atomic_store_n(&s->n, s->n + 1, __ATOMIC_RELAXED);
            s->el1 += el1, s->low += low;
            return;
        }
        if (!s->n) {
            s->proc = proc;
            memcpy(s->name, name, sizeof s->name);
            s->el1 = el1, s->low = low;
            __atomic_store_n(&s->n, 1, __ATOMIC_RELEASE);
            return;
        }
    }
}

void hv_proc_sample_all(HvMachine *m) {
    HvQos *q = &m->qos;
    uint64_t now = mach_absolute_time();
    /* Each sample stands for the time since the last round; after the kicker slept (every CPU idle), 10 ms at most. */
    uint64_t w = q->sampled_at ? now - q->sampled_at : 4 * 24000;
    if (w > 10 * 24000) w = 10 * 24000;
    q->sampled_at = now;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i] && __atomic_load_n(&m->percpu[i].active, __ATOMIC_RELAXED)) proc_sample(m->cpus[i], w);
    /* The process list is checked for the login screen's SecurityAgent until the login
       screen is resolved: not seen yet, or seen and the Mac not logged in yet. Seen and
       gone together the walk is done, and host/vm.c's kicker calls none of this any
       more with the stats and efficiency knobs off -- the sampler's whole cost goes
       with the boot's login. A running-CPU sample only catches a process while a CPU
       runs it, and the login window's agent sleeps at the login screen, so the sample
       alone catches it only when a key press wakes it -- after the user has begun
       typing. Every 250 ms. A walk counts an absence only when it entered the list (the
       start proc read and named), so a walk that could not read it decides nothing;
       three absences in a row call the login screen gone, the Mac logged in. */
    int seen = __atomic_load_n(&m->login_screen_seen, __ATOMIC_RELAXED);
    int gone = __atomic_load_n(&m->login_gone, __ATOMIC_RELAXED);
    if (!(seen && gone) && (!m->proc_walk_at || now - m->proc_walk_at >= 6000000ull)) {
        m->proc_walk_at = now;
        uint64_t start = __atomic_load_n(&m->proc_sample_ptr, __ATOMIC_RELAXED);
        HvCpu *c = NULL;
        for (int i = 0; i < m->ncpus && !c; i++)
            if (m->cpus[i] && m->cpus[i]->pc_state && __atomic_load_n(&m->percpu[i].active, __ATOMIC_RELAXED))
                c = m->cpus[i];
        if (!c && start)
            for (int i = 0; i < m->ncpus && !c; i++)
                if (m->cpus[i] && m->cpus[i]->pc_state) c = m->cpus[i];
        int entered = 0, has = 0;
        if (start && c) {
            uint8_t window[0x1000]; /* proc_scan.c's PROC_WINDOW: enough to name the start proc */
            size_t got = proc_mem_read(c, start, window, sizeof window);
            entered = got && hv_proc_name_offset(window, got) != 0;
            has = entered && hv_proc_list_has("SecurityAgent", start, proc_mem_read, c);
        }
        if (has) {
            __atomic_store_n(&m->login_absent, 0, __ATOMIC_RELAXED);
            if (!__atomic_exchange_n(&m->login_screen_seen, 1, __ATOMIC_RELAXED))
                fprintf(stderr, "hengevm: the guest's process list has SecurityAgent: the login screen is up\n");
        } else if (seen && entered) {
            if (__atomic_fetch_add(&m->login_absent, 1, __ATOMIC_RELAXED) >= 2 &&
                !__atomic_exchange_n(&m->login_gone, 1, __ATOMIC_RELAXED))
                fprintf(stderr, "hengevm: three walks found no SecurityAgent: the Mac is logged in\n");
        } else if (!entered) {
            /* No list entered, no absence decided: the streak starts over, so a run of
               unreadable walks cannot bank a gone that a later readable one contradicts. */
            __atomic_store_n(&m->login_absent, 0, __ATOMIC_RELAXED);
        }
    }
    if (!q->win_start) q->win_start = now;
    if (now - q->win_start >= 24000000) { /* a second: publish its busiest foreground thread, start the next */
        uint64_t top = 0;
        for (int i = 0; i < 64; i++)
            if (q->thr[i].ticks > top) top = q->thr[i].ticks;
        uint64_t pm = top * 1000 / (now - q->win_start);
        __atomic_store_n(&q->top_pm, (uint32_t)(pm > 1000 ? 1000 : pm), __ATOMIC_RELAXED);
        memset(q->thr, 0, sizeof q->thr);
        q->win_start = now;
    }
}

/* Any thread, on every input event: the CPUs go fast as each next looks (an input's interrupt wakes one at once). */
void hv_qos_input(HvMachine *m) {
    if (!m->qos.on) return;
    __atomic_store_n(&m->qos.input_at, mach_absolute_time(), __ATOMIC_RELAXED);
    if (__atomic_load_n(&m->qos.want, __ATOMIC_RELAXED) != HV_QOS_FAST || __atomic_load_n(&m->qos.apply, __ATOMIC_RELAXED) != HV_QOS_FAST) {
        m->qos.why = 0;
        __atomic_store_n(&m->qos.want, HV_QOS_FAST, __ATOMIC_RELAXED);
        __atomic_store_n(&m->qos.apply, HV_QOS_FAST, __ATOMIC_RELAXED);
    }
}

/* A pointer move: with HV_EFFICIENCY_POINTER, the middle class at once if the CPUs are slow, and nothing more. */
void hv_qos_pointer(HvMachine *m) {
    if (!m->qos.on) return;
    if (!m->qos.pointer_class) {
        hv_qos_input(m);
        return;
    }
    __atomic_store_n(&m->qos.pointer_at, mach_absolute_time(), __ATOMIC_RELAXED);
    int slow = HV_QOS_SLOW;
    __atomic_compare_exchange_n(&m->qos.apply, &slow, HV_QOS_POINTER, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

/* What the persistent cache's whole file is keyed by: the emitter's format version, the emitter knobs and
   the things a block's code depends on that are not per block. A file written with another of these is not
   replayed -- the per-block hash only covers the guest's bytes, not what made the code. The emitter's own
   stamp is part of it too, so a rebuild that changed it refuses an older file by itself: the format string
   is bumped by hand, and was not the time replay stopped placing its own copy -- which left files holding
   blocks with a branch to that run's host address. Runtime-only knobs (HV_SWITCH_FLUSH, HV_SMC_FINE,
   HV_WALK_LOG, ...) are deliberately left out: knob_affects_cache lists the ones that reach the emitter. */
static uint64_t trans_cache_fingerprint(HvMachine *m) {
    struct {
        int32_t slow_mem, chain, stopping, max_insns, block_bytes;
    } shape = { m->slow_mem || getenv("HV_SLOW_MEM") != NULL, m->chain,
                m->stop_pc != ~0ull || m->stop_pc2 != ~0ull,
                HV_MAX_BLOCK_INSNS, (int32_t)sizeof(HvBlock) };
    int knobs[HV_K_COUNT];
    size_t nknobs = 0;
    for (int i = 0; i < HV_K_COUNT; i++)
        if (knob_affects_cache(i)) knobs[nknobs++] = hv_knob[i];
    /* slow_mem is read here and not from m: host/vm.c sets it straight after init, after this fingerprint
       is taken, and a plan made with slow memory translated differently. An emitter knob changed while a Mac
       runs (hv_knob_set) takes the fingerprint again and empties the cache's arena. */
    uint64_t fp = hv_trans_cache_fingerprint(knobs, nknobs, &shape, sizeof shape);
    fp = hv_trans_cache_hash(hv_translate_emitter_stamp(), strlen(hv_translate_emitter_stamp())) ^
         (fp * UINT64_C(0x100000001b3));
    /* The guest this boot runs: the app tags every boot with the Mac's own id
       (HV_GUEST_CACHE_ID, ios/Henge/EngineTuning.swift setTransCache). Two guests must not
       answer each other's plans even when one file holds them both: the per-block hash covers
       only the guest's bytes, and two macOS kernels are linked at the same fixed addresses, so
       another guest's plan can pass the byte test for a block it was never made for -- the
       content lookup names no physical page, and the slide it would read under (this boot's
       anchor less the other kernel's) means nothing between two different kernels. A Sonoma
       boot sharing a Mac17,13 boot's file panicked with a fetch abort at the other kernel's
       text this way. Unset on the Mac tool and the tests, whose fingerprint is as it was. */
    const char *guest = getenv("HV_GUEST_CACHE_ID");
    if (guest && *guest)
        return hv_trans_cache_hash(guest, strlen(guest)) ^ (fp * UINT64_C(0x100000001b3));
    return fp;
}

uint64_t hv_machine_cache_fingerprint(HvMachine *m) { return trans_cache_fingerprint(m); }

/* Append a slot to the incoming list of the segment its exit chains into (hv_slot_target_insert,
   core/machine.h). Never aborts: a grow that fails marks the segment, whose next eviction takes
   the flat scan and recovers the slot from its tag. Appends happen whatever HV_EVICT_INC says, so
   the scan's mode can turn mid-boot. Called under the translation lock (the tag's writers hold
   it); the list is read at the segment's eviction, with every CPU parked. */
void hv_slot_inc_push(HvMachine *m, uint32_t seg, uint32_t idx) {
    if (seg >= HV_JIT_SEG_SLOTS) return;
    HvSlotInc *li = &m->slot_inc[seg];
    if (li->len == li->cap) {
        size_t want = li->cap ? (size_t)li->cap * 2 : 64;
        uint32_t *grown = realloc(li->v, want * sizeof *grown);
        if (!grown) {
            m->slot_inc_failed[seg] = 1;
            return;
        }
        li->v = grown;
        li->cap = (uint32_t)want;
    }
    li->v[li->len++] = idx;
    /* A segment whose list once failed to grow keeps the flag until its flat-scan eviction: an
       append lost then is gone from the list for good, and only the flat walk (which reads the
       tags) is allowed to answer for that segment. */
}

static int init_rest(HvMachine *m) {
    hv_amx_init(); /* HV_AMX: whether this host runs Apple's matrix instructions, once */
    qos_init(m);
    hv_anchor_init(m); /* user mappings' translation anchors (core/anchor.c) */
    pthread_mutex_init(&m->big_mu, NULL);
    pthread_cond_init(&m->big_cv, NULL);
    pthread_mutexattr_t ra;
    pthread_mutexattr_init(&ra);
    pthread_mutexattr_settype(&ra, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->dev_mu, &ra);
    pthread_mutexattr_destroy(&ra);
    pthread_mutex_init(&m->tr_mu, NULL);
    pthread_mutex_init(&m->evict_mu, NULL);
    pthread_mutex_init(&m->stw_mu, NULL);
    pthread_cond_init(&m->stw_cv, NULL);
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        pthread_mutex_init(&m->percpu[i].wake_mu, NULL);
        pthread_cond_init(&m->percpu[i].wake_cv, NULL);
        pthread_mutex_init(&m->percpu[i].req_mu, NULL);
    }
    m->locks_initialized = 1;
    if (hv_knob[HV_K_ASYNC]) page_async_start(m);
    /* HV_JIT_CAP (testing): MB of the region to use from the start, not only after the first full flush, so a
       device reaches its full flushes in minutes (henge-env.txt on iOS). */
    if (getenv("HV_JIT_CAP")) hv_knob[HV_K_JITCAP] = atoi(getenv("HV_JIT_CAP"));
    m->jit.limit = hv_knob[HV_K_JITCAP] > 0 ? ((size_t)hv_knob[HV_K_JITCAP] << 20) / sizeof(uint32_t) : 0;
    /* HV_PIN_MB: the pinned tier's size in MB (0 or unset: none). The kernel (EL1, high VA) and the dyld
       shared cache's read-only mapping are placed there and never evicted, so the ring only holds code
       that can turn over. The app's Engine settings pass it (256 MB by default); nothing here assumes one,
       so a test's region is the whole ring. */
    {
        size_t cap = m->jit.limit ? m->jit.limit : m->jit.capacity;
        size_t pin = 0;
        const char *pm = getenv("HV_PIN_MB");
        if (pm && *pm) pin = ((size_t)atoi(pm) << 20) / sizeof(uint32_t);
        m->jit.pin_words = pin && pin < cap ? pin : 0;
    }
    /* The TLB layout (cpu.h): HV_TLBT from the environment here too, so the Mac tool and the tests can pick it. */
    hv_knob[HV_K_TLBT] = getenv("HV_TLBT") ? atoi(getenv("HV_TLBT")) : 1; /* table-major unless asked: 9-20% faster in 5 of 6 paired rounds of the mix */
    hv_tlb_tmajor = hv_knob[HV_K_TLBT] != 0;
    /* The walk cache (mmu.c, cpu.h): ON by default, now that its gate holds. macOS 27
       panicked in iBootStage1 (`1e87eca99c7dc29:8117`) with it answering there, and
       every weaker arm rule was too early: the cache was full before the stage's
       banner had printed, so neither a flush nor stage 1's first changed-value TTBR0
       switch means its tables are done. The rule: the cache answers only once the
       guest has drawn its first frame (host/vm.c calls hv_wc_gate_set there, 0 at
       machine creation) -- iBoot is over. The panic dump (hv_wc_dump, through the
       pvpanic write) says whether the cache was answering and what it last answered.
       HV_WC=0 turns it off. */
    hv_wc_on = getenv("HV_WC") ? atoi(getenv("HV_WC")) != 0 : 1;
    /* HV_MOVIMM=1: constants built in registers instead of loaded from the pool (translate.c put_lit). Off: no
       measured gain (Mac mix 24.1 s either way, 2026-11-08); the tests pass with it on (HV_MOVIMM=1 make test). */
    hv_knob[HV_K_MOVIMM] = getenv("HV_MOVIMM") ? atoi(getenv("HV_MOVIMM")) : 0;
    /* On unless asked: the Mac bench (2026-11-08) posted 130-400 raced remote drops/s with it against 710-1370
       without (most walks a drop met were of other pages), and the phone's login storm waits up to 24% of a CPU. */
    hv_knob[HV_K_WALKLOG] = getenv("HV_WALK_LOG") ? atoi(getenv("HV_WALK_LOG")) : 1;
    /* HV_HOIST_CHECK: a loop's conditional branch back tests exit_req in the hot part instead of its exit
       doing so, which lets chaining take the guest's branch straight to the target block (one taken branch an
       iteration instead of two). Mac bench 2026-12-11, 25 rounds, median JIT/native: a two-instruction chained
       loop 2.02x -> 1.12x, a jump-table loop 1.09x -> 0.96x; nothing else moved (see the PR). ON, which it was
       not between 8f9e492 (a macOS 27 boot panicked in the guest with it on) and this: that panic was the
       hoisted exit's own exit_req test being skipped -- the slow code its asked path jumps to chained into the
       target block and went on running with a request pending (put_branch_exit emits the test again now). A 27
       boot with it on reaches the desktop. HV_HOIST_CHECK=0 turns it off; HV_EXIT_CHECKS overrides it either way. */
    hv_knob[HV_K_HOIST] = getenv("HV_HOIST_CHECK") ? atoi(getenv("HV_HOIST_CHECK")) : 1;
    /* On unless asked: a code change used to drop every CPU's whole branch cache (~100/s with JavaScriptCore's JIT
       on the Mac bench, 300-390K refills/s after); now only the page's targets (Mac 2026-11-09: resets 195 -> 2/s,
       a JIT check of 200 recompiled functions correct; bench times the same within noise). */
    hv_knob[HV_K_IJCPAGES] = getenv("HV_IJC_PAGES") ? atoi(getenv("HV_IJC_PAGES")) : 1;
    hv_knob[HV_K_DNSPROXY] = getenv("HV_DNS_PROXY") ? atoi(getenv("HV_DNS_PROXY")) : 1;
    hv_knob[HV_K_RANGEDROP] = getenv("HV_RANGE_DROP") ? atoi(getenv("HV_RANGE_DROP")) : 256;
    hv_knob[HV_K_SYNCWAIT] = getenv("HV_SYNC_WAIT") ? atoi(getenv("HV_SYNC_WAIT")) : 1;
    /* As in knobs_init, for the tests and --phone paths, which reach the translator through here. */
    hv_knob[HV_K_SMCFINE] = getenv("HV_SMC_FINE") ? atoi(getenv("HV_SMC_FINE")) : 2048;
    hv_knob[HV_K_REVIVE] = getenv("HV_REVIVE") ? atoi(getenv("HV_REVIVE")) : 0;
    /* HV_VTDEC: the video decoder's device (devices/vtdec.c). Until the transport is known the device
        is a probe -- it answers the driver with nothing and logs only under HV_VTDEC_LOG -- so on is
        the default and costs nothing a guest can see. */
    hv_knob[HV_K_VTDEC] = getenv("HV_VTDEC") ? atoi(getenv("HV_VTDEC")) : 1;
    /* HV_TLB_FLUSH_ALL=1: a whole-TLB flush clears all four tables instead of the entries logged as filled (issue #75
       measured the logged clear ~2.4-2.9 s slower over a cold boot on a Mac; off until a device A/B says the same). */
    if (getenv("HV_TLB_FLUSH_ALL")) hv_knob[HV_K_FLUSHALL] = atoi(getenv("HV_TLB_FLUSH_ALL"));
    /* So the tests can run the translator these ways too (the iOS and --phone paths read them in knobs_init). */
    if (getenv("HV_SUPERBLOCKS")) hv_knob[HV_K_SUPERBLOCKS] = atoi(getenv("HV_SUPERBLOCKS"));
    if (getenv("HV_JIT_SEGMENTS")) hv_knob[HV_K_JITSEGS] = atoi(getenv("HV_JIT_SEGMENTS"));
    if (getenv("HV_GROUPS")) hv_knob[HV_K_GROUPS] = atoi(getenv("HV_GROUPS"));
    /* As many blocks as the region holds (a block is at least ~160 bytes of
       code), so the region filling, not this table, is what flushes; two
       chainable exits each at most. Untouched entries cost nothing. */
    size_t bytes = m->jit.capacity * sizeof(uint32_t);
    m->max_blocks = (uint32_t)(bytes / 160 < 4096 ? 4096 : bytes / 160);
    m->max_slots = m->max_blocks * 2;
    m->block_chunk = m->max_blocks >= (1u << 16) ? 4096u : 32u;
    m->nblock_chunks = m->max_blocks / m->block_chunk;
    m->blocks = calloc(m->max_blocks, sizeof(HvBlock));
    if (!m->blocks) return -1;
    m->block_cold = calloc(m->max_blocks, sizeof *m->block_cold);
    if (!m->block_cold) return -1;
    m->chunk_len = calloc(m->nblock_chunks ? m->nblock_chunks : 1, sizeof *m->chunk_len);
    m->chunk_seg = calloc(m->nblock_chunks ? m->nblock_chunks : 1, sizeof *m->chunk_seg);
    m->chunk_next = calloc(m->nblock_chunks ? m->nblock_chunks : 1, sizeof *m->chunk_next);
    if (!m->chunk_len || !m->chunk_seg || !m->chunk_next) return -1;
    hv_reset_block_chunks(m);
    m->stop_pc = ~0ull;
    m->stop_pc2 = ~0ull;
    m->chain = 1;
    m->slots = calloc(m->max_slots, sizeof *m->slots);
    m->slot_target = calloc(m->max_slots, 6);
    m->slot_site = calloc(m->max_slots, sizeof *m->slot_site);
    m->slot_stub = calloc(m->max_slots, sizeof *m->slot_stub);
    m->slot_cond = calloc(m->max_slots, sizeof *m->slot_cond);
    m->slot_xa = calloc(m->max_slots, sizeof *m->slot_xa);
    m->slot_xpa = calloc(m->max_slots, sizeof *m->slot_xpa);
    m->slot_xnext = calloc(m->max_slots, sizeof *m->slot_xnext);
    m->slot_xprev = calloc(m->max_slots, sizeof *m->slot_xprev);
    m->slot_tseg = calloc(m->max_slots, sizeof *m->slot_tseg);
    m->free_words = (uint32_t)(((size_t)m->max_slots + 63) / 64);
    m->free_bits = calloc(m->free_words, sizeof *m->free_bits);
    if (!m->free_bits) return -1;
    /* Reclaim 64 MiB at a time in the app's 1.5 GiB cache. Every guest CPU waits while one is taken back, but not for
       all of it: the ring takes the segment a segment's fill before the writer needs it, so the exits chained into it
       and the slots its own exits used can both be done in slices, the guest running between them (HV_EVICT_SLICE_US,
       HV_EVICT_GAP_US). On the phone one eviction of a 64 MiB segment measured 1392 ms with every CPU stopped, of
       which only ~50 ms was the slots' own reclaim and ~800 ms the chains into it (henge.log, build 6e95877): the
       slices are sized for a stop the display does not show, 2 ms, with 4 ms of the guest in between. A writer that
       has run out of room says so (HvMachine.evict_hurry) and the rest is done in one visit instead: once it cannot
       place a block there is nothing for the gaps to let run (henge.log, build 693894e, 2026-12-04: 220 stops a
       segment, the guest idle between all of them). */
    const char *v = getenv("HV_EVICT_SLICE_US");
    m->evict_slice_us = v ? (uint32_t)atoi(v) : 2000;
    v = getenv("HV_EVICT_GAP_US");
    m->evict_gap_us = v ? (uint32_t)atoi(v) : 4000;
    /* HV_JIT_SEGMENTS: the code cache is a ring of this many segments (1: no ring, a full region drops
       everything). The default is the ring helper's -- segments of about 8 MiB, up to 64, so the LRU has fine
       enough resolution to keep hot code in a small cache and each turn-over stays short. */
    hv_jit_ring(&m->jit, hv_knob[HV_K_JITSEGS] ? (uint32_t)hv_knob[HV_K_JITSEGS] : hv_jit_default_segs(&m->jit));
    if (!m->slots || !m->slot_target || !m->slot_site || !m->slot_stub || !m->slot_cond || !m->slot_xa || !m->slot_xpa ||
        !m->slot_xnext || !m->slot_xprev || !m->slot_tseg || !m->free_bits) return -1;
    for (int i = 0; i < HV_MAX_CPUS; i++) { /* untouched pages cost nothing, so every CPU gets its tables now */
        HvPerCpu *p = &m->percpu[i];
        p->ijc = calloc(HV_IJC_TABLES * HV_IJC_TABLE_BYTES / 8, 8);
        p->ucode = calloc(1u << HV_UCODE_BITS, 8);
        p->cid_chunks = calloc(65536, sizeof *p->cid_chunks);
        if (!p->ijc || !p->ucode || !p->cid_chunks) return -1;
        for (int k = 0; k < HV_STASHES; k++) {
            p->stash[k].slot = calloc(HV_STASH_CAP, sizeof *p->stash[k].slot);
            p->stash[k].ent = calloc(HV_STASH_CAP, sizeof *p->stash[k].ent);
            if (!p->stash[k].slot || !p->stash[k].ent) return -1;
        }
    }
    /* Persistent translation cache (phase 3): a plan per block, placed again when the guest bytes
       at that VA and flags are the same (the physical page may differ). Recording costs a copy of
       each block's words, so it only runs when a dump path is set; nothing is read when no load path
       is. The arena bounds what one boot keeps (and therefore what the file can be). */
    /* HV_TRANS_CACHE_MB: how much translation one boot keeps (and so how large the file can be).
       256 MB was about half a million plans of an ordinary mix, against the ~4M blocks a macOS boot
       translates, so a warm boot finds more of what it ran. It used to be 24 MB, about 24k plans: the
       first second or two of a boot, which a boot then evicted anyway. Rebasing plans on place made a
       plan from one boot serve another at whatever slide the guest chose (the file carries the writing
       boot's virtual base), which turns the arena from a per-boot ceiling into the only bound on how
       much a warm boot can replay: the boot that fills a 1.8 GB code cache makes about 1.4 GB of plans,
       so 512 MB kept about a third of them and the rest were decoded again (the arena pinned at
       512.0 MB of 512.0 in every log).
       The arena is therefore 1.5 GB by default whatever the code cache is, and a code cache above
       1.5 GB takes its own size (the 1.8 GB choice asks for 1.8 GB): a boot keeps what it
       translated, and a warm boot whose file is at least this big maps it instead of reading it,
       so the arena costs nothing until the guest fills it. It used to be 256 MB under a 1.5 GB
       code cache; with the code cache's default back at 1 GB (ios/Henge/JIT/JITBootstrap.swift),
       256 MB would keep a fifth of what one boot makes. What is real is the save's copy -- a dump
       copies the live plans while the Mac runs, so while a save is live the cache costs twice the
       plans it holds. A boot that is already near the app's limit dies at that moment, not in the
       translation; HV_TRANS_CACHE_MB lower is the way back. HV_TRANS_CACHE_MB names the arena
       exactly, up to 4 GB -- past that a 32-bit plan offset cannot point into it. */
    {
        size_t mb = 1536;
        const char *v = getenv("HV_TRANS_CACHE_MB");
        if (v && atoi(v) >= 4) mb = (size_t)atoi(v) > 4096 ? 4096 : (size_t)atoi(v);
        else if (bytes > (size_t)1536 << 20) mb = bytes >> 20;
        /* An entry is 48 B and the mean plan in the 2026-12-27 log (build 4af7f0d, macOS 27) was
           353.3 B (1342.3 MB for 3,984,714 plans): the compact format's 384 B a plan left the entry
           table at 95% when the loaded file held 87.4% of the arena's bytes, so the warm gate was
           closed at boot start on entry count and spilled/dropped 2.06M plans. 352 B a plan gives
           4,575,604 entries at 1.5 GB (~219 MB), putting both gates at ~87% for that file so the
           gate stays open through the first boot second (bytes and entries then close together).
           If plans average larger than 352 B the arena fills first instead; make_room_locked then
           drops a quarter of it, so the stall stays bounded. The absolute ceiling stays 2^23 entries. */
        size_t plans = (mb << 20) / 352;
        if (plans < (1u << 16)) plans = 1u << 16;
        if (plans > (1u << 23)) plans = 1u << 23;
        if (hv_trans_cache_init(&m->trans_cache, plans, mb << 20) != 0) return -1;
    }
    {
        /* What a plan means: the emitter's format version, every knob, and the things a block's
           code depends on that are not per block. A file written with another of these is not
           replayed -- the per-block hash only covers the guest's bytes, not what made the code. */
        m->trans_cache.fingerprint = trans_cache_fingerprint(m);
        m->trans_cache.recording = hv_trans_cache_dump_env() != NULL;
        /* The save path is read once, here, and kept: at the stop the save runs while the app's
           settings may be unsetting HV_TRANS_CACHE (a switch change reapplies them), and a getenv
           pointer handed over that race printed an empty "could not write" and lost the boot's
           plans. Where this boot loaded from is where it saves. */
        if (m->trans_cache.recording) {
            const char *dp = hv_trans_cache_dump_env();
            m->trans_cache_path = strdup(dp);
            if (!m->trans_cache_path) m->trans_cache.recording = 0;
        }
        const char *lp = hv_trans_cache_load_env();
        if (lp) {
            /* A fresh install has no file at all, and the first boot's file is the only one there
               can be: say which it is, so "not one of this build's" is not printed for the ordinary
               case of a cache that has never been written and nobody goes looking for a version
               mismatch that is not there. What refused the file, when it did, says what to do about
               it: the check that failed, from hv_trans_cache_load_why (core/trans_cache.c). A probe
               that read the file's header here took the plan count for the fingerprint -- the
               count is at +16, the fingerprint at +8 -- so a file this build refused for its plans
               was named another build's. */
            int refused = HV_TRANS_CACHE_LOADED;
            if (hv_trans_cache_load_why(&m->trans_cache, lp, &refused) == 0)
                fprintf(stderr, "hengevm: trans cache: %zu plans (%.1f MB) from %s; %s (arena %.1f MB)\n", m->trans_cache.count,
                        (double)m->trans_cache.arena_len / (1024.0 * 1024.0), lp,
                        m->trans_cache.warm ? "warm" : "cold fill (under half the arena)",
                        (double)m->trans_cache.arena_capacity / (1024.0 * 1024.0));
            else if (refused == HV_TRANS_CACHE_LOAD_MISSING)
                fprintf(stderr, "hengevm: trans cache: no file at %s yet; translating everything once\n", lp);
            else {
                static const char *const why[] = {
                    [HV_TRANS_CACHE_LOAD_OPEN] = "cannot be read (an I/O error)",
                    [HV_TRANS_CACHE_LOAD_FORMAT] = "does not read as a cache (another format, or a write that never finished)",
                    [HV_TRANS_CACHE_LOAD_HEADER] = "is short of its header (a write that stopped partway)",
                    [HV_TRANS_CACHE_LOAD_FINGERPRINT] = "is from another build, another set of engine settings or another guest",
                    [HV_TRANS_CACHE_LOAD_COUNT] = "names more plans or a longer arena than this build writes",
                    [HV_TRANS_CACHE_LOAD_LENGTH] = "is short or torn (its header, entries and plans do not add up)",
                    [HV_TRANS_CACHE_LOAD_ENTRY] = "has an entry that names a plan outside its arena",
                    [HV_TRANS_CACHE_LOAD_MEMORY] = "could not be given the memory it needs",
                    [HV_TRANS_CACHE_LOAD_PLAN] = "has a plan that does not read as this build's",
                    [HV_TRANS_CACHE_LOAD_INDEX] = "could not be indexed",
                };
                const char *w = refused > 0 && (size_t)refused < sizeof why / sizeof why[0] && why[refused]
                                     ? why[refused] : "was refused";
                fprintf(stderr, "hengevm: trans cache: %s %s; translating everything\n", lp, w);
            }
        }
        /* HV_TRANS_CACHE_SPILL_MB: keep the plans that making room drops, in `<cache path>.spill`,
           instead of losing them (core/trans_cache.h). 256 MB holds a few hundred thousand plans --
           several times the arena -- and each plan is written once, when it is dropped, not once per
           dump. 0 turns it off, and a file that cannot be mapped leaves the cache as it was: without
           it a boot replays only what its arena holds, which is the behaviour it had before. */
        if (m->trans_cache.recording) {
            size_t spill_mb = 256;
            const char *sv = getenv("HV_TRANS_CACHE_SPILL_MB");
            if (sv) {
                int n = atoi(sv);
                spill_mb = n <= 0 ? 0 : (size_t)n > 4096 ? 4096 : (size_t)n;
            }
            /* HV_TRANS_PROMOTE (on unless asked): a plan the spill hands back goes into the arena
               too, so a block replayed again is one index probe instead of a walk of the ring. */
            m->trans_cache.promote = getenv("HV_TRANS_PROMOTE") ? atoi(getenv("HV_TRANS_PROMOTE")) != 0 : 1;
            const char *sp = hv_trans_cache_dump_env();
            if (spill_mb >= 8 && hv_trans_cache_spill(&m->trans_cache, sp, spill_mb) == 0)
                fprintf(stderr, "hengevm: trans cache: keeping what it drops in %s.spill (%zu MB)\n", sp, spill_mb);
        }
    }
    return 0;
}

__thread HvCpu *hv_self;

void hv_dev_lock(HvMachine *m) {
    if (pthread_mutex_trylock(&m->dev_mu) == 0) return;
    uint64_t t0 = m->stats_interval ? mach_absolute_time() : 0;
    pthread_mutex_lock(&m->dev_mu);
    if (m->stats_interval) {
        m->stats.dev_waits++;
        m->stats.dev_wait_ticks += mach_absolute_time() - t0;
    }
}

void hv_dev_unlock(HvMachine *m) {
    pthread_mutex_unlock(&m->dev_mu);
}

static uint64_t post_locked_done(HvCpu *target, HvPerCpu *p) {
    uint64_t seq = __atomic_add_fetch(&p->req_seq, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&p->req_mu);
    __atomic_store_n(&target->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory"); /* a WFE waiting in place (wfe() in dispatch.c) sees it now */
    if (target->m->stats_interval) target->m->stats.kick_src[0]++;
    return seq;
}

uint64_t hv_cpu_post_tlbi(HvCpu *target, uint32_t op1, uint32_t crn, uint32_t crm, uint32_t op2, uint64_t xt) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    if (p->nreq < sizeof p->req / sizeof p->req[0]) {
        p->req[p->nreq].op1 = op1, p->req[p->nreq].crn = crn, p->req[p->nreq].crm = crm, p->req[p->nreq].op2 = op2;
        p->req[p->nreq].xt = xt;
        p->nreq++;
    } else {
        p->req_flags |= HV_REQ_TLB_ALL; /* too many queued: drop everything instead */
    }
    return post_locked_done(target, p);
}

/* Code changed in a page whose blocks were cached as branch targets at VA page v (| 2), or v = 1: only the return
   predictions. Too many queued: the whole branch cache instead. */
uint64_t hv_cpu_post_ijc_page(HvCpu *target, uint64_t v) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    if (p->nijc_page < sizeof p->ijc_page / sizeof p->ijc_page[0]) p->ijc_page[p->nijc_page++] = v;
    else p->req_flags |= HV_REQ_IJC_RESET;
    return post_locked_done(target, p);
}

uint64_t hv_cpu_post(HvCpu *target, uint32_t flags) {
    HvPerCpu *p = target->pc_state;
    pthread_mutex_lock(&p->req_mu);
    p->req_flags |= flags;
    return post_locked_done(target, p);
}

/* HV_SYNC_WAIT: a CPU waiting for another's acknowledgement sleeps (after a short spin) instead of
   spinning and yielding, so a host core is free for the CPU it waits on: the phone has two fast cores
   for three guest CPUs, the display and the app. The kernel's compare-and-wait on a 32-bit word. */
extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value, uint32_t timeout_us);
extern int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);
#define HV_UL_COMPARE_AND_WAIT 1u
#define HV_ULF_WAKE_ALL 0x100u
#define HV_ULF_NO_ERRNO 0x1000000u

/* Wake whoever sleeps on p's ack_seq (it moved, or p stopped using its TLB). */
static void ack_wake(HvPerCpu *p) {
    if (__atomic_load_n(&p->ack_waiters, __ATOMIC_SEQ_CST))
        __ulock_wake(HV_UL_COMPARE_AND_WAIT | HV_ULF_WAKE_ALL | HV_ULF_NO_ERRNO, &p->ack_seq, 0);
}

void hv_cpu_ack_wake(HvCpu *cpu) {
    if (cpu->pc_state) ack_wake(cpu->pc_state);
}

/* A nudge (HV_SYNC_BOOST): a sync that has waited past 1 ms for a CPU whose thread is off a core raises that
   thread's importance for the rest of the wait, so the scheduler, not the guest, stops being what the flush waits
   on -- the phone's sync probes put the waited-for CPU off a core far more often than on one. THREAD_QOS_POLICY is
   macOS-only, so this is THREAD_PRECEDENCE_POLICY: importance rides on the thread's own band rather than moving it
   to another one. One credit per waiter: the first waiter of several on one target saves the importance to put
   back, the last to leave restores it -- and only when the thread still sits at the importance the nudge left it
   at (hv_qos moves these threads itself, and a restore must not fight that). A waiter that joined an existing
   nudge re-applies it while it waits (the target may have been demoted since) but never saves an importance again:
   only the waiter that raised it knows what was there. */
#define SYNC_BOOST_DELTA 16

static void sync_boost_apply(HvCpu *target, int first) {
    HvPerCpu *t = target->pc_state;
    thread_t th = (thread_t)t->thread;
    if (!th) return;
    if (first) {
        int expected = 0;
        if (!__atomic_compare_exchange_n(&t->sync_boost_active, &expected, 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
            return; /* another waiter has the nudge out */
        thread_precedence_policy_data_t now;
        mach_msg_type_number_t n = THREAD_PRECEDENCE_POLICY_COUNT;
        boolean_t dflt;
        if (thread_policy_get(th, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&now, &n, &dflt) != KERN_SUCCESS) {
            __atomic_store_n(&t->sync_boost_active, 0, __ATOMIC_SEQ_CST);
            return;
        }
        t->sync_boost_save = (int)now.importance;
        if (t->sync_boost_save <= 0) /* nothing had raised it before: it sat at its band's base */
            __atomic_add_fetch(&target->m->stats.sync_boost_low, 1, __ATOMIC_RELAXED);
    }
    thread_precedence_policy_data_t now;
    mach_msg_type_number_t n = THREAD_PRECEDENCE_POLICY_COUNT;
    boolean_t dflt;
    if (thread_policy_get(th, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&now, &n, &dflt) != KERN_SUCCESS) return;
    if ((int)now.importance == t->sync_boost_save + SYNC_BOOST_DELTA) return; /* still up */
    if ((int)now.importance != t->sync_boost_save) return; /* something else moved it since: leave it */
    thread_precedence_policy_data_t up = { t->sync_boost_save + SYNC_BOOST_DELTA };
    if (thread_policy_set(th, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&up, THREAD_PRECEDENCE_POLICY_COUNT) == KERN_SUCCESS)
        __atomic_add_fetch(&target->m->stats.sync_boosts, 1, __ATOMIC_RELAXED);
}

/* 1 when this waiter holds (or has joined) a nudge: it owes hv_cpu_sync's tail a leave. */
static int sync_boost_join(HvCpu *target) {
    HvPerCpu *t = target->pc_state;
    thread_t th = (thread_t)t->thread;
    if (!th) return 0;
    thread_basic_info_data_t ti;
    mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    if (thread_info(th, THREAD_BASIC_INFO, (thread_info_t)&ti, &cnt) != KERN_SUCCESS) return 0;
    if (ti.run_state == TH_STATE_RUNNING) return 0; /* it has a core; nothing to move */
    __atomic_add_fetch(&t->sync_boost_waiters, 1, __ATOMIC_SEQ_CST);
    sync_boost_apply(target, 1);
    return 1;
}

static void sync_boost_leave(HvCpu *target) {
    HvPerCpu *t = target->pc_state;
    if (__atomic_sub_fetch(&t->sync_boost_waiters, 1, __ATOMIC_SEQ_CST)) return; /* another waiter still holds it */
    int expected = 1;
    if (!__atomic_compare_exchange_n(&t->sync_boost_active, &expected, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    thread_t th = (thread_t)t->thread;
    if (!th) return;
    thread_precedence_policy_data_t now;
    mach_msg_type_number_t n = THREAD_PRECEDENCE_POLICY_COUNT;
    boolean_t dflt;
    if (thread_policy_get(th, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&now, &n, &dflt) == KERN_SUCCESS
        && (int)now.importance == t->sync_boost_save + SYNC_BOOST_DELTA) {
        thread_precedence_policy_data_t back = { t->sync_boost_save };
        thread_policy_set(th, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&back, THREAD_PRECEDENCE_POLICY_COUNT);
    }
}

void hv_cpu_process_requests(HvCpu *cpu) {
    HvPerCpu *p = cpu->pc_state;
    uint64_t seq = __atomic_load_n(&p->req_seq, __ATOMIC_ACQUIRE);
    if (seq == __atomic_load_n(&p->ack_seq, __ATOMIC_RELAXED)) return;
    static __thread struct { uint32_t op1, crn, crm, op2; uint64_t xt; } q[64];
    static __thread uint64_t pages[16];
    pthread_mutex_lock(&p->req_mu);
    seq = p->req_seq;
    uint32_t flags = p->req_flags, n = p->nreq, npages = p->nijc_page;
    memcpy(q, p->req, n * sizeof q[0]);
    memcpy(pages, p->ijc_page, npages * sizeof pages[0]);
    p->req_flags = 0;
    p->nreq = 0;
    p->nijc_page = 0;
    pthread_mutex_unlock(&p->req_mu);
    if (flags & HV_REQ_TLB_ALL) {
        cpu->m->stats.flush_why[7]++;
        hv_tlb_flush(cpu);
    } else {
        for (uint32_t i = 0; i < n; i++) hv_tlbi_apply(cpu, q[i].op1, q[i].crn, q[i].crm, q[i].op2, q[i].xt);
    }
    if (flags & HV_REQ_IJC_RESET) {
        hv_ijc_reset(cpu, 0);
        hv_ijc_reset(cpu, 1);
    } else {
        for (uint32_t i = 0; i < npages; i++) hv_ijc_drop_code_page(cpu, pages[i]);
    }
    __atomic_store_n(&p->ack_seq, seq, __ATOMIC_RELEASE);
    ack_wake(p);
}

void hv_cpu_sync(HvCpu *self, HvCpu *target, uint64_t seq) {
    HvPerCpu *t = target->pc_state, *s = self ? self->pc_state : NULL;
    HvMachine *mm = target->m;
    uint64_t t0 = mach_absolute_time();
    if (s) {
        __atomic_store_n(&s->tlb_live, 0, __ATOMIC_SEQ_CST); /* others need not wait for this one meanwhile */
        ack_wake(s);
    }
    /* The probes and the nudge run whether stats are on or not: off_core is what lets the wait
       back off for a target the host has descheduled (4 vCPUs on 3 P-cores + 1 E-core: the
       waited-on thread is off a core 180-350 times a second in the 2026-12-31 log). */
    int sleep = hv_knob[HV_K_SYNCWAIT], probed = 0, probed_long = 0, off_core = 0;
    int boosting = 0;
    uint64_t boost_at = t0 + 4800; /* 200 us: past this, a nudge may go out */
    if (s) __atomic_store_n(&s->phase, HV_PHASE_SYNC, __ATOMIC_RELAXED);
    for (uint32_t spins = 0;; spins++) {
        uint64_t ack = __atomic_load_n(&t->ack_seq, __ATOMIC_ACQUIRE);
        if (ack >= seq) break;
        /* A spinning turn is short, so every 64 of them is often enough; once the loop sleeps
           (HV_SYNC_WAIT, 100 us a turn past 64 spins), 64 spins are up to 6.4 ms, so check the
           clock every turn: a wait of 1-5 ms otherwise gets no probe and no nudge. */
        int sample = !(spins & 63) || (sleep && spins >= 64);
        if (sample) {
            uint64_t now = mach_absolute_time();
            if (!probed && now - t0 >= 2400) { /* 100 us: what is it doing? */
                probed = 1;
                thread_basic_info_data_t ti;
                mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
                int on = !t->thread || (thread_info(t->thread, THREAD_BASIC_INFO, (thread_info_t)&ti, &cnt) == KERN_SUCCESS && ti.run_state == TH_STATE_RUNNING);
                off_core = !on;
                if (mm->stats_interval) {
                    mm->stats.sync_probe[on ? 1 : 0]++;
                    if (__atomic_load_n(&t->walk_seq, __ATOMIC_RELAXED) & 1) mm->stats.sync_probe[2]++;
                    if (__atomic_load_n(&t->ijc_seq, __ATOMIC_RELAXED) & 1) mm->stats.sync_probe[3]++;
                }
            }
            if (!probed_long && now - t0 >= 24000) { /* 1 ms */
                probed_long = 1;
                thread_basic_info_data_t ti;
                mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
                int on = !t->thread || (thread_info(t->thread, THREAD_BASIC_INFO, (thread_info_t)&ti, &cnt) == KERN_SUCCESS && ti.run_state == TH_STATE_RUNNING);
                off_core = !on;
                if (mm->stats_interval) mm->stats.sync_phase[on ? __atomic_load_n(&t->phase, __ATOMIC_RELAXED) % 5 : 5]++;
            }
            if (sync_boost_on && t->thread && now >= boost_at) {
                boost_at = now + 120000; /* every 5 ms, while it is still off a core */
                if (!boosting) boosting = sync_boost_join(target);
                else sync_boost_apply(target, 0); /* re-apply; the importance was read at the join */
            }
        }
        if (!__atomic_load_n(&t->tlb_live, __ATOMIC_SEQ_CST)) break; /* parked: it does the work before it runs again */
        if (self) hv_cpu_process_requests(self);
        /* A target whose thread is off a core is not running: every 100 us wake here is another
           chance this waiter takes the one core the target is queued for, and 64 spins before it
           sleeps only burn that core. Once the probe has seen it off a core, sleep a millisecond
           a turn instead (hv_cpu_ack_wake wakes this ulock the moment the ack lands, so the longer
           timeout costs nothing), and do not spin before sleeping. */
        if (sleep && spins >= (off_core ? 8u : 64u)) {
            __atomic_add_fetch(&t->ack_waiters, 1, __ATOMIC_SEQ_CST);
            /* Asleep until ack_seq's low word moves or the timeout passes (a missed wake costs no more than that). */
            if (__atomic_load_n(&t->ack_seq, __ATOMIC_SEQ_CST) == ack && __atomic_load_n(&t->tlb_live, __ATOMIC_SEQ_CST))
                __ulock_wait(HV_UL_COMPARE_AND_WAIT | HV_ULF_NO_ERRNO, &t->ack_seq, (uint32_t)ack, off_core ? 1000 : 100);
            __atomic_sub_fetch(&t->ack_waiters, 1, __ATOMIC_SEQ_CST);
        } else if (spins > 200) {
            sched_yield();
        }
    }
    if (boosting) sync_boost_leave(target);
    if (s) {
        __atomic_store_n(&s->tlb_live, 1, __ATOMIC_SEQ_CST);
        hv_cpu_process_requests(self); /* anything that came in while we were not live */
        __atomic_store_n(&s->phase, HV_PHASE_HELPER, __ATOMIC_RELAXED); /* TLBIs are waited for from a helper */
    }
    if (mm->stats_interval) {
        uint64_t dt = mach_absolute_time() - t0;
        int b = dt < 240 ? 0 : dt < 2400 ? 1 : dt < 24000 ? 2 : 3; /* 24 MHz ticks */
        mm->stats.syncs++;
        mm->stats.sync_ticks += dt;
        mm->stats.sync_len[b]++;
        mm->stats.sync_len_ticks[b] += dt;
    }
}

/* ---- Deferred TLBI acknowledgement (HV_TLBI_DEFER) ---------------------------------------------

   A broadcast TLBI whose remote drop cannot be made from the issuing CPU posts the work to the other
   CPUs and, by the architecture, only has to be visible after the DSB that follows it: TLBI itself
   only starts the invalidation. Waiting for the acknowledgements at the TLBI instruction made every
   posted TLBI a cross-CPU round trip on the guest's critical path; with this deferred, the post
   stands (the other CPUs are kicked as before) and its (target, sequence) waits here until the
   guest's next DSB. Translated DSB code reads HvCpu.tlbi_pend inline and takes HV_OP_BARRIER, which
   calls hv_tlbi_sync_pending, only when something is waiting. A run of TLBIs between two DSBs thus
   syncs once, and the wait overlaps the instructions between. hv_tlbi_sync_pending is idempotent
   and is also called before a WFI sleep and when the list fills, so a guest that never follows a
   TLBI with a DSB (which is not a correct Arm sequence, but costs nothing to tolerate) still waits
   at the next one. */
void hv_tlbi_sync_pending(HvCpu *cpu) {
    if (!cpu || !cpu->npend_sync) return;
    while (cpu->npend_sync) {
        uint32_t n = cpu->npend_sync;
        cpu->npend_sync = 0;
        cpu->tlbi_pend = 0;
        for (uint32_t i = 0; i < n; i++) hv_cpu_sync(cpu, cpu->pend_sync[i].target, cpu->pend_sync[i].seq);
    }
}

void hv_tlbi_defer_sync(HvCpu *self, HvCpu *target, uint64_t seq) {
    if (!self || !self->m) { hv_cpu_sync(self, target, seq); return; }
    if (!hv_knob[HV_K_TLBIDEFER]) { hv_cpu_sync(self, target, seq); return; }
    if (self->npend_sync >= HV_PEND_SYNC) hv_tlbi_sync_pending(self); /* drain the oldest batch first */
    self->pend_sync[self->npend_sync].target = target;
    self->pend_sync[self->npend_sync].seq = seq;
    self->npend_sync++;
    self->tlbi_pend = self->npend_sync;
    if (self->m->stats_interval) hv_cpu_stats(self)->tlbi_deferred++;
}

/* ---- Async page pre-placement (HV_ASYNC) -------------------------------------------------------

   The worker is one thread per machine at utility class (an efficiency core where the device has
   them, and never ahead of the guest's own CPU threads). It takes jobs from the bounded FIFO
   callers fill in hv_page_async_enqueue; hv_translate_page_async does the work. Drain: tests, and
   callers that want to know a machine's pages are handled before reading the stats. */

static void *page_async_loop(void *arg) {
    HvMachine *m = arg;
    pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
    for (;;) {
        HvPageJob job;
        pthread_mutex_lock(&m->async_mu);
        while (!m->async_n && !m->async_stop) pthread_cond_wait(&m->async_cv, &m->async_mu);
        if (m->async_stop) { pthread_mutex_unlock(&m->async_mu); break; }
        job = m->async_q[m->async_head];
        m->async_head = (m->async_head + 1) % HV_ASYNC_Q;
        m->async_n--;
        m->async_busy = 1;
        pthread_mutex_unlock(&m->async_mu);
        hv_translate_page_async(m, &job);
        pthread_mutex_lock(&m->async_mu);
        m->async_busy = 0;
        if (!m->async_n) pthread_cond_broadcast(&m->async_cv); /* a drain may be waiting for this one */
        pthread_mutex_unlock(&m->async_mu);
    }
    return NULL;
}

static void page_async_start(HvMachine *m) {
    if (m->async_started || !hv_knob[HV_K_ASYNC]) return;
    pthread_mutex_init(&m->async_mu, NULL);
    pthread_cond_init(&m->async_cv, NULL);
    m->async_stop = 0;
    m->async_head = m->async_tail = m->async_n = m->async_busy = 0;
    if (pthread_create(&m->async_thread, NULL, page_async_loop, m) == 0) m->async_started = 1;
    else {
        pthread_mutex_destroy(&m->async_mu);
        pthread_cond_destroy(&m->async_cv);
    }
}

static void page_async_stop(HvMachine *m) {
    if (!m->async_started) return;
    pthread_mutex_lock(&m->async_mu);
    m->async_stop = 1;
    pthread_cond_broadcast(&m->async_cv);
    pthread_mutex_unlock(&m->async_mu);
    pthread_join(m->async_thread, NULL);
    pthread_mutex_destroy(&m->async_mu);
    pthread_cond_destroy(&m->async_cv);
    m->async_started = 0;
}

int hv_page_async_enqueue(HvMachine *m, const HvPageJob *job) {
    if (!m || !m->async_started || !hv_knob[HV_K_ASYNC]) return 1; /* no worker (or switched off): the caller runs the pass inline */
    pthread_mutex_lock(&m->async_mu);
    if (m->async_n >= HV_ASYNC_Q) {
        pthread_mutex_unlock(&m->async_mu);
        if (m->stats_interval) m->stats.aot_dropped++;
        return -1; /* worker behind: drop (the block is still translated on demand as before) */
    }
    m->async_q[m->async_tail] = *job;
    m->async_tail = (m->async_tail + 1) % HV_ASYNC_Q;
    m->async_n++;
    if (m->stats_interval) m->stats.aot_queued++;
    pthread_cond_signal(&m->async_cv);
    pthread_mutex_unlock(&m->async_mu);
    return 0;
}

void hv_page_async_drain(HvMachine *m) {
    if (!m || !m->async_started) return;
    pthread_mutex_lock(&m->async_mu);
    while (m->async_n || m->async_busy) pthread_cond_wait(&m->async_cv, &m->async_mu);
    pthread_mutex_unlock(&m->async_mu);
}

void hv_big_lock(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    uint64_t me = m->big_next++;
    while (m->big_serving != me) pthread_cond_wait(&m->big_cv, &m->big_mu);
    pthread_mutex_unlock(&m->big_mu);
}

void hv_big_unlock(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    m->big_serving++;
    pthread_cond_broadcast(&m->big_cv);
    pthread_mutex_unlock(&m->big_mu);
}

void hv_big_yield(HvMachine *m) {
    if (!m->big_lock_on) return;
    pthread_mutex_lock(&m->big_mu);
    int waiting = m->big_next - m->big_serving > 1;
    pthread_mutex_unlock(&m->big_mu);
    if (!waiting) return;
    hv_big_unlock(m);
    hv_big_lock(m);
}

/* Make cpu leave its block at its next checked exit (and end an in-place WFE wait). */
void hv_cpu_kick(HvCpu *cpu) {
    __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

/* Return tables: nothing to return to. A tag is never 0: salts are not, and no VA has their bits.
   The user half keeps the current process's id (the top 16 bits of ijc_salt[0], or 1 when no
   process id exists yet) with generation 0; the kernel half gets the ordinary counter salt. */
void hv_ret_clear(HvCpu *cpu) {
    memset(cpu->ret_tab, 0, sizeof cpu->ret_tab);
    memset(cpu->ret_gen, 0, sizeof cpu->ret_gen);
    cpu->ret_gen_all = 0;
    uint64_t pid = cpu->ijc_salt[0] & 0xffff000000000000ull;
    cpu->ret_salt[0] = pid ? pid : 1ull << 48;
    cpu->ret_salt[1] = 1ull << 48;
}

/* Most wakes find the CPU running, and exit_req is all it needs: the lock and the signal are only
   for one asleep on wake_cv. The sleeper marks itself before it looks at wake_pending, and this
   sets wake_pending before it looks at the mark (both sequentially consistent), so one of the two
   always sees the other. A CPU waking itself (its own timer's line, raised at its tick) is running,
   and leaves no wake_pending behind to end its next WFI at once. */
void hv_cpu_wake(HvCpu *cpu) {
    __atomic_store_n(&cpu->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
    if (cpu->m->stats_interval) cpu->m->stats.kick_src[1]++;
    if (cpu == hv_self) return;
    HvPerCpu *p = cpu->pc_state;
    __atomic_store_n(&p->wake_pending, 1, __ATOMIC_SEQ_CST);
    int asleep = __atomic_load_n(&p->sleeping, __ATOMIC_SEQ_CST);
    if (!asleep) return;
    if (asleep == HV_SLEEP_ADDRESS) {
        /* Waking before it is in the kernel's wait is fine: the wait only sleeps while wake_pending is still 0. */
        if (__builtin_available(macOS 14.4, iOS 17.4, *))
            os_sync_wake_by_address_any(&p->wake_pending, sizeof p->wake_pending, OS_SYNC_WAKE_BY_ADDRESS_NONE);
        return;
    }
    pthread_mutex_lock(&p->wake_mu);
    pthread_cond_signal(&p->wake_cv);
    pthread_mutex_unlock(&p->wake_mu);
}

int hv_wfi_on_address(void) {
    static int on = -1;
    if (on < 0) {
        int ok = 0;
        if (__builtin_available(macOS 14.4, iOS 17.4, *)) ok = !getenv("HV_WFI_CONDVAR");
        on = ok;
    }
    return on;
}

/* At most ticks (24 MHz) asleep, until hv_cpu_wake sets wake_pending; the caller has set sleeping to HV_SLEEP_ADDRESS
   and seen wake_pending clear. */
void hv_wfi_sleep_on_address(HvPerCpu *p, uint64_t ticks) {
    if (__builtin_available(macOS 14.4, iOS 17.4, *))
        os_sync_wait_on_address_with_timeout(&p->wake_pending, 0, sizeof p->wake_pending, OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                             OS_CLOCK_MACH_ABSOLUTE_TIME, ticks * 125 / 3);
}

void hv_machine_kick_all(HvMachine *m) {
    if (m->stats_interval) m->stats.kick_src[2]++;
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) __atomic_store_n(&m->cpus[i]->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

/* The same exit request one CPU at a time. The 1 ms kicker uses it to keep the
   device-poll floor on CPU 0 while the other CPUs need only a far less frequent
   QoS and accounting visit: a kick a CPU does not need is an exit and a dispatcher
   pass each, and four CPUs a thousand times a second were most of the platform's
   idle wakeups (henge.log: kick all 800-1000/s, idle wakeups 27-31K/s). */
void hv_machine_kick_cpu(HvMachine *m, int i) {
    if (i < 0 || i >= m->ncpus || !m->cpus[i]) return;
    if (m->stats_interval) m->stats.kick_src[2]++;
    __atomic_store_n(&m->cpus[i]->exit_req, 1, __ATOMIC_SEQ_CST);
    __asm__ volatile("sev" ::: "memory");
}

void hv_machine_halt(HvMachine *m, enum HvHaltReason reason) {
    for (int i = 0; i < m->ncpus; i++) if (m->cpus[i]) {
        /* CPU_ON resets a parked CPU under this lock. It must not erase a
           terminal halt while another CPU is shutting the machine down. */
        HvPerCpu *p = m->cpus[i]->pc_state;
        pthread_mutex_lock(&p->wake_mu);
        int running = HV_HALT_NONE;
        atomic_compare_exchange_strong(&m->cpus[i]->halted, &running, reason);
        pthread_mutex_unlock(&p->wake_mu);
    }
    /* CPU_OFF sleeps on wake_cv without a timeout. exit_req/SEV alone only
       interrupts translated code and cannot release that condition wait. */
    for (int i = 0; i < m->ncpus; i++)
        if (m->cpus[i]) hv_cpu_wake(m->cpus[i]);
}

void hv_machine_power_off_asked(HvMachine *m) { atomic_store(&m->power_off_asked, 1); }

/* Device work is for CPU 0, which polls the devices. */
void hv_machine_wake(HvMachine *m) {
    if (m->stats_interval) m->stats.kick_src[3]++;
    if (m->cpu) hv_cpu_wake(m->cpu);
}

void hv_stats_total(const HvMachine *m, HvStats *out) {
    _Static_assert(sizeof(HvStats) % sizeof(uint64_t) == 0, "HvStats is all counters");
    *out = m->stats;
    uint64_t *sum = (uint64_t *)out;
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        const uint64_t *own = (const uint64_t *)&m->percpu[i].stats;
        for (size_t k = 0; k < sizeof(HvStats) / sizeof(uint64_t); k++) sum[k] += __atomic_load_n(&own[k], __ATOMIC_RELAXED);
        /* The code-page store island keeps its writes in the block: it bumps the CPU's own word. */
        if (m->cpus[i]) out->smc_kept += __atomic_load_n(&m->cpus[i]->smc_kept_block, __ATOMIC_RELAXED);
    }
    /* Keyed by address, not counts: only the machine's copy has them. */
    memcpy(out->small_at, m->stats.small_at, sizeof out->small_at);
    memcpy(out->flush_pc, m->stats.flush_pc, sizeof out->flush_pc);
}

uint64_t hv_stats_blocks(const HvMachine *m) {
    uint64_t n = m->stats.blocks;
    for (int i = 0; i < HV_MAX_CPUS; i++) n += __atomic_load_n(&m->percpu[i].stats.blocks, __ATOMIC_RELAXED);
    return n;
}

/* Write the persistent translation cache out now, for callers that save it before the machine ends
   (host/vm.c: a timer, and the app going to the background -- a Mac that is killed rather than shut
   down would otherwise lose everything this boot translated). Safe while the guest runs: the dump
   copies under the cache's lock and writes the copy. Returns 0 when a file was written.

   The line says what the cache has done since the boot as well, so a log without the interval
   stats (HV_STATS=0, the default) still answers whether it pays: what the spill was handed
   directly by the recording gate (spill_written, and of those how much the boot's cold budget
   allowed: spill_cold), what came back from it (spill_hits: of them, promoted = how many went
   back into the arena), and how many plans making room dropped (evicted). A spill_written far
   past spill_hits is the gate writing plans nothing asks for; spill_cold at its budget with a boot
   that went on is the budget having been spent, and everything past it dropped unrecorded. */
int hv_machine_trans_cache_save(HvMachine *m, const char *path, int save_image) {
    if (!m || !path || !*path || !m->trans_cache.recording) return -1;
    HvTransCache *tc = &m->trans_cache;
    /* A save with nothing changed since the last dump (an idle Mac's timer, a stop just after one)
       has the same file on disk already: skip the 1.5 GB rewrite and go straight to the image. */
    int unchanged = tc->dumped_epoch && tc->dumped_epoch == tc->change_epoch;
    if (!unchanged && hv_trans_cache_dump(tc, path) != 0) {
        fprintf(stderr, "hengevm: trans cache: could not write %s\n", path);
        return -1;
    }
    if (unchanged)
        fprintf(stderr, "hengevm: trans cache: %zu plans unchanged since the last save; %s not rewritten\n", tc->count, path);
    else
        fprintf(stderr, "hengevm: trans cache: wrote %zu plans (%.1f MB) to %s; since this boot: spill wrote %llu "
                        "(cold %.1f MB of %.1f MB budget), replayed %llu, promoted %llu, evicted %zu; gate spilled %llu, "
                        "dropped %llu; turn-overs %llu (%.1f ms)\n",
                tc->count, (double)tc->arena_live / (1024.0 * 1024.0), path, (unsigned long long)tc->spill_written,
                (double)tc->spill_cold / (1024.0 * 1024.0), (double)hv_trans_cache_spill_cold_budget(tc) / (1024.0 * 1024.0),
                (unsigned long long)tc->spill_hits, (unsigned long long)tc->promoted, tc->evicted,
                (unsigned long long)tc->gate_spilled, (unsigned long long)tc->gate_dropped,
                (unsigned long long)tc->turn_overs, (double)tc->turn_over_ns / 1e6);
    /* The placed-code image beside it (HV_JIT_IMAGE, core/jit_image.c): what this boot placed, at
       the offsets it placed it, for the next boot to put back at the stop the anchor asks for.
       Saved by the save caller after the cache dump, and before any teardown in hv_machine_free.
       It carries the fingerprint the dump just wrote (c->dump_fingerprint), not a fresh one: a
       knob change landing between the dump and a fresh computation would leave the two files of
       one save under different fingerprints, and the next boot would take the cache and refuse
       the image -- the 2026-12-31 log refused the image at every boot this way while the cache
       beside it loaded warm.

       `save_image` is 0 for a save called while the guest runs (the app going to the background,
       the cache saver's timer): the image walk reads every live block's plan and words under the
       translation lock, which on a 4M-block cache is seconds of the guest frozen -- the
       2026-12-31 log's background save held the machine for 14.4 s, long enough for the session
       watchdog to call it "the guest isn't starting". A save while the machine stops (host/vm.c's
       destroy, hv_machine_free) still writes it. */
    if (save_image && hv_knob[HV_K_IMAGE]) {
        size_t plen = strlen(path);
        char *ipath = malloc(plen + 5);
        if (ipath) {
            memcpy(ipath, path, plen);
            memcpy(ipath + plen, ".jit", 5);
            if (hv_jit_image_save(m, ipath, tc->dump_fingerprint) != 0)
                fprintf(stderr, "hengevm: jit image: not written (%s)\n", ipath);
            free(ipath);
        }
    }
    return 0;
}

void hv_machine_free(HvMachine *m) {
    page_async_stop(m); /* before anything the worker touches is freed: the JIT region, RAM, the cache */
    hv_jit_image_free(m); /* the retained user image, if a boot kept one: its mapping and records */
    /* The persistent translation cache and the placed-code image (HV_JIT_IMAGE) are read out of the
       JIT region, the block table, the translation cache and the guest RAM the image hashes; write
       them before any of those is torn down. Saving after hv_jit_region_close left hv_jit_image_save
       with a zeroed region (no base, no capacity) and every shutdown logged "jit image: not written",
       so no boot ever had an image to restore. host/vm.c saves them before the board unmaps the guest
       RAM (the image would fault on an unmapped page); the cache's own free stays at the end, after
       the write. */
    if (!m->trans_cache_saved) hv_machine_trans_cache_save(m, m->trans_cache_path, 1);
    hv_jit_region_close(&m->jit);
    for (int i = 0; i < m->nram; i++) {
        free(m->ram[i].code_pages);
        free(m->ram[i].page_gen);
        free(m->ram[i].smc);
        free(m->ram[i].code_quiet);
        free(m->ram[i].unit);
        free(m->ram[i].whint);
        free(m->ram[i].ijc_va);
        free(m->ram[i].xhead);
    }
    free(m->blocks);
    free(m->block_cold);
    for (int i = 0; i < HV_JIT_SEG_SLOTS; i++) free(m->slot_inc[i].v);
    free(m->evict_inc_held);
    free(m->chunk_len);
    free(m->chunk_seg);
    free(m->chunk_next);
    for (int i = 0; i < HV_JIT_SEG_SLOTS; i++) free(m->seg_slots[i]);
    for (int i = 0; i < HV_MAX_CPUS; i++) {
        /* hv_run keeps a thread send right for statistics; CPU workers have ended. */
        if (m->percpu[i].thread) mach_port_deallocate(mach_task_self(), m->percpu[i].thread);
        free(m->percpu[i].ijc);
        free(m->percpu[i].ucode);
        free(m->percpu[i].cid_chunks);
        free(m->percpu[i].reg_hist);
        m->percpu[i].reg_hist = NULL;
        free(m->percpu[i].reg_sites);
        m->percpu[i].reg_sites = NULL;
        free(m->percpu[i].procs);
        m->percpu[i].procs = NULL;
        for (int k = 0; k < HV_STASHES; k++) {
            free(m->percpu[i].stash[k].slot);
            free(m->percpu[i].stash[k].ent);
        }
        if (m->locks_initialized) {
            pthread_mutex_destroy(&m->percpu[i].wake_mu);
            pthread_cond_destroy(&m->percpu[i].wake_cv);
            pthread_mutex_destroy(&m->percpu[i].req_mu);
        }
    }
    free(m->slots);
    free(m->slot_target);
    free(m->slot_site);
    free(m->slot_stub);
    free(m->slot_cond);
    free(m->slot_xa);
    free(m->slot_xpa);
    free(m->slot_xnext);
    free(m->slot_xprev);
    free(m->slot_tseg);
    free(m->free_bits);
    if (m->locks_initialized) {
        pthread_mutex_destroy(&m->big_mu);
        pthread_cond_destroy(&m->big_cv);
        pthread_mutex_destroy(&m->dev_mu);
        pthread_mutex_destroy(&m->tr_mu);
        pthread_mutex_destroy(&m->evict_mu);
        pthread_mutex_destroy(&m->stw_mu);
        pthread_cond_destroy(&m->stw_cv);
    }
    /* Persistent translation cache: already written above, while the JIT region and the block
       table the placed-code image reads were still there. */
    free(m->trans_cache_path);
    m->trans_cache_path = NULL;
    hv_trans_cache_free(&m->trans_cache);
    memset(m, 0, sizeof *m);
}

int hv_machine_add_ram(HvMachine *m, uint64_t pa, uint64_t size, void *host, int readonly) {
    if (m->nram == HV_MAX_RAM) return -1;
    if (!m->born_at) m->born_at = mach_absolute_time(); /* milestone lines run from the first RAM region */
    HvRam *r = &m->ram[m->nram++];
    r->pa = pa;
    r->size = size;
    r->host = host;
    r->readonly = readonly;
    size_t pages = (size + (1u << HV_TLB_PAGE_BITS) - 1) >> HV_TLB_PAGE_BITS;
    r->pages_log2 = 0;
    while ((1ull << r->pages_log2) < pages) r->pages_log2++;
    /* A power of two, so translated code bounds-checks a page index with one shift (IC IVAU). */
    r->code_pages = calloc((size_t)1 << r->pages_log2, 1);
    if (!m->main_ram || size > m->main_ram->size) {
        m->main_ram = r;
        for (int i = 0; i < m->ncpus; i++) {
            HvCpu *c = m->cpus[i];
            if (!c) continue;
            c->main_host = (uint64_t)(uintptr_t)r->host;
            c->main_pa = r->pa;
            c->main_size = r->size;
            c->main_codepages = (uint64_t)(uintptr_t)r->code_pages;
        }
    }
    r->page_gen = calloc(pages, sizeof *r->page_gen);
    r->npages = pages;
    r->whint = calloc(pages * HV_MAX_CPUS, sizeof *r->whint);
    r->ijc_va = calloc(pages, sizeof *r->ijc_va);
    r->xhead = calloc(pages, sizeof *r->xhead);
    r->smc = calloc(pages, sizeof *r->smc);
    r->code_quiet = calloc(pages, sizeof *r->code_quiet);
    r->unit = hv_knob[HV_K_UNIT] ? calloc(pages, sizeof *r->unit) : NULL;
    r->code_hash = getenv("HV_CODE_CHECK") ? calloc(pages, sizeof *r->code_hash) : NULL;
    return r->code_pages && r->page_gen && r->smc && r->code_quiet && r->whint && r->ijc_va && r->xhead &&
           (!hv_knob[HV_K_UNIT] || r->unit) ? 0 : -1;
}

int hv_machine_add_mmio(HvMachine *m, uint64_t pa, uint64_t size, void *opaque,
                        uint64_t (*read)(void *, uint64_t, unsigned),
                        void (*write)(void *, uint64_t, uint64_t, unsigned), const char *name) {
    if (m->nmmio == HV_MAX_MMIO) return -1;
    m->mmio[m->nmmio++] = (HvMmio){pa, size, opaque, read, write, name, 0, NULL};
    return 0;
}

/* One-shot milestone lines (the plan's comparable phase labels): each phase of a boot is printed
   once, at ms since the machine's first RAM region was added, so a log's boot-to-login can be
   read the same way across OSes, CPU counts and cache states without lining up interval lines.
   The dispatcher calls this from its fetch/translate path (which every miss passes); the atomic
   bit test keeps it one line per phase per machine. */
void hv_machine_milestone(HvMachine *m, unsigned bit, const char *name) {
    uint32_t mask = 1u << bit;
    if (__atomic_fetch_or(&m->milestones, mask, __ATOMIC_ACQ_REL) & mask) return;
    fprintf(stderr, "hengevm: milestone: %s at %.1f ms\n", name,
            m->born_at ? (double)(mach_absolute_time() - m->born_at) / 24000.0 : 0.0);
}

/* Whether the iBoot image at 0x7006c000 in guest RAM is macOS 27's (mBoot-20457): the one
   whose stages carry the 2 GB usable-RAM assert. Sequoia's iBoot-11881 and the earlier
   releases boot at 2 GB already and must not be patched. The build tag sits in the image's
   first page; 27.3 moved the stage banners ("Microkernel iBootStage1 for vma2"), so it is
   looked for in the image's first 4 KB rather than matched at one fixed offset. */
static int iboot_is_macos27(const uint8_t *ram, uint64_t ram_size, uint64_t ram_base) {
    const uint64_t linked = 0x7006c000ull, win = 0x1000;
    if (!ram || ram_base != 0x70000000ull) return 0;
    uint64_t off = linked - ram_base;
    if (off + win > ram_size) return 0;
    return memmem(ram + off, (size_t)win, "mBoot-20457.", 12) != NULL;
}

int hv_iboot_stage1_patch(uint8_t *ram, uint64_t ram_size, uint64_t ram_base) {
    /* The image's linked base is 0x7006c000: the vector/BSS area below it is the
       firmware's own, and the file's offsets are from that base. The check reads
       VMAppleCfg.ram_size (0x400020), computes ram_size - 0xA00000, and asserts it
       is at least 2 GB, so 2048 MB fails by the 10 MB reserve. The branch sits in
       the block after the call at image+0xedb8; replacing cbz x8 with nop lets the
       function go on with the memory it has. */
    const uint64_t linked = 0x7006c000ull;
    if (!ram || ram_base != 0x70000000ull || ram_size >= 0x80a00000ull || ram_size < 0x7ae00ull) return 0;
    if (!iboot_is_macos27(ram, ram_size, ram_base)) return 0;
    uint8_t *img = ram + (linked - ram_base);
    if (!memmem(img, 0x1000, "iBootStage1 for vma2", 20)) return 0;
    /* The check's bytes below are its signature; any mBoot-20457 build whose check still sits there is patched. */
    uint8_t *at = img + 0xedbc;
    static const uint8_t expect[8] = { 0x08, 0xfc, 0x5f, 0xd3, /* lsr x8, x0, #31 */
                                       0xa8, 0x06, 0x00, 0xb4 }; /* cbz x8, panic 497 */
    if (memcmp(at, expect, sizeof expect) != 0) return 0;
    uint32_t nop = 0xd503201f;
    memcpy(at + 4, &nop, sizeof nop);
    return 1;
}

int hv_iboot_patch_low_ram_page(uint8_t *ram, uint64_t ram_size, uint64_t ram_base, uint64_t page_pa) {
    /* macOS 27's iBoot (mBoot-20457) is sized for more than 2 GB of RAM in three ways.
       iBootStage2 replaces iBootStage1 at 0x7006c000 and repeats the 2 GB usable-RAM check
       (the boot panicked there with the same id, b52410ccdddf740:497, right after Stage1's
       check was patched). Its check may sit anywhere in its image, so the pair `lsr x8, x0,
       #31` and the `cbz x8, ...` (or w8) after it is matched wherever the low-VA EL1 page
       about to be translated has it and its branch is NOPed. The page is patched in place
       before its block is translated, so the translation sees the patch.
       The same stage then panics in its region allocator with iBoot Panic
       12fee2c9d9c358a:703 (out of space) at 2 GB: the free span starts at 0xE8A90000, just
       above the fixed regions' last block (0xE8A8C000), and the kernelcache asks region
       0x1FA for 480 MB (0x1E000000), while 2 GB leaves only 117 MB above the base. Two
       unique instruction sequences fix that for 2 GB: the free-span init's
       `mov w0, #-0x17570000` (the 0xE8A90000 base; `x1` stays the RAM end) becomes
       `mov w0, #0xD1400000`, starting the span in the unused 246 MB hole
       [0xD1400000, 0xE0A00000) below the fixed region at 0xE0A00000 (the allocator's own
       fixed-region scan then stops the top at that region, leaving 245.5 MB after its
       448 KB top-placed regions), and the kernelcache reservation's size drops from
       480 MB to 128 MB (0x08000000), enough for the 78 MB kernelcache and its other
       allocations with room to spare. The 3 GB and 4 GB boots fit 480 MB and are left
       alone, as are earlier releases' iBoot (Sequoia's iBoot-11881 boots at 2 GB without
       the patch); only mBoot-20457 images are matched. */
    if (!ram || ram_base != 0x70000000ull || ram_size >= 0x80a00000ull) return 0;
    if ((page_pa & 0x3fffull) || page_pa < ram_base || page_pa + 0x4000 > ram_base + ram_size) return 0;
    if (!iboot_is_macos27(ram, ram_size, ram_base)) return 0;
    uint8_t *page = ram + (page_pa - ram_base);
    int patched = 0;
    for (size_t i = 0; i + 8 <= 0x4000; i += 4) {
        uint32_t a, b;
        memcpy(&a, page + i, 4);
        if (a != 0xd35ffc08u) continue; /* lsr x8, x0, #31 */
        memcpy(&b, page + i + 4, 4);
        if ((b & 0xff00001fu) != 0xb4000008u && (b & 0xff00001fu) != 0x34000008u) continue; /* cbz x8/w8, ... */
        uint32_t nop = 0xd503201fu;
        memcpy(page + i + 4, &nop, 4);
        patched++;
        i += 4;
    }
    static const uint32_t free_init[3] = {0x52ae1408u, 0x8b080261u, 0x52bd1520u}; /* mov w8,#0x70a00000 ; add x1,x19,x8 ; mov w0,#-0x17570000 */
    const uint32_t free_new = 0x52ba2800u; /* mov w0, #0xd1400000 */
    static const uint32_t kcache_init[3] = {0x52803f40u, 0x52a3c001u, 0xd2800002u}; /* mov w0,#0x1fa ; mov w1,#0x1e000000 ; mov x2,#0 */
    const uint32_t kcache_new = 0x52a10001u; /* mov w1, #0x08000000 */
    for (size_t i = 0; i + 12 <= 0x4000; i += 4) {
        uint32_t w[3];
        memcpy(w, page + i, sizeof w);
        if (w[0] == free_init[0] && w[1] == free_init[1] && w[2] == free_init[2]) {
            memcpy(page + i + 8, &free_new, sizeof free_new);
            patched++;
            i += 8;
        } else if (w[0] == kcache_init[0] && w[1] == kcache_init[1] && w[2] == kcache_init[2]) {
            memcpy(page + i + 4, &kcache_new, sizeof kcache_new);
            patched++;
            i += 8;
        }
    }
    return patched;
}

HvRam *hv_ram_lookup(HvMachine *m, uint64_t pa) {
    /* Almost every lookup is the region of the last one on this thread (the slow-memory helper asks
       for each access's region; an MMIO address misses all of them). Check the last region before
       scanning; the bounds check makes a hit correct whatever the cache holds. */
    static __thread HvMachine *last_m;
    static __thread int last_i = -1;
    if (last_m == m && last_i >= 0 && last_i < m->nram) {
        HvRam *r = &m->ram[last_i];
        if (pa - r->pa < r->size) return r;
    }
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if (pa - r->pa < r->size) {
            last_m = m;
            last_i = i;
            return r;
        }
    }
    return NULL;
}

void hv_reset_block_chunks(HvMachine *m) {
    for (uint32_t c = 0; c < m->nblock_chunks; c++) {
        m->chunk_len[c] = 0;
        m->chunk_seg[c] = 0;
        m->chunk_next[c] = c + 1u < m->nblock_chunks ? c + 1u : ~0u;
    }
    m->free_chunk_head = m->nblock_chunks ? 0u : ~0u;
    for (int i = 0; i < HV_JIT_SEG_SLOTS; i++) m->seg_chunk_head[i] = m->seg_chunk_tail[i] = ~0u;
}

HvBlock *hv_block_at(HvMachine *m, const uint32_t *pc) {
    /* Blocks are placed into fixed chunks per JIT segment: scan only the segment containing pc. */
    if (!m->nblocks || !pc || pc < m->jit.base) return NULL;
    uint32_t seg = hv_jit_seg_of(m, pc);
    HvBlock *best = NULL;
    for (uint32_t c = m->seg_chunk_head[seg]; c != ~0u && c < m->nblock_chunks; c = m->chunk_next[c]) {
        uint32_t len = m->chunk_len[c];
        if (!len) continue;
        if (len > m->block_chunk) len = m->block_chunk;
        HvBlock *arr = &m->blocks[(size_t)c * m->block_chunk];
        if (arr[0].code && arr[0].code > pc && (size_t)(arr[0].code - pc) > (1u << 18)) continue;
        uint32_t lo = 0, hi = len - 1u;
        while (lo < hi) {
            uint32_t mid = (lo + hi + 1u) / 2u;
            if (arr[mid].code && arr[mid].code <= pc) lo = mid;
            else hi = mid - 1u;
        }
        if (arr[lo].code && arr[lo].code <= pc && (!best || arr[lo].code > best->code)) best = &arr[lo];
    }
    return best;
}

uint32_t *hv_smc_counts;
uint64_t *hv_smc_last;
uint64_t hv_smc_pages, hv_smc_cpu, hv_smc_dma;

void hv_invalidate_code(HvMachine *m, uint64_t pa) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r) return;
    uint64_t pg = (pa - r->pa) >> HV_TLB_PAGE_BITS;
    if (!r->code_pages[pg]) return;
    /* Blocks remember the generation they were made under; a stale one is
       retranslated the next time it is looked up. The block running now may
       finish with the old code, as it would with a real instruction pipeline. */
    /* The parts noted as code go first: a block that notes its part after this was made under the new generation
       (it read the generation before its code), or is stale already. */
    __atomic_store_n(&r->smc[pg].mask, 0, __ATOMIC_SEQ_CST);
    r->code_quiet[pg] = 0;
    r->code_pages[pg] = 0;
    __atomic_add_fetch(&r->page_gen[pg], 1, __ATOMIC_SEQ_CST);
    m->stats.flush_smc++;
    if (hv_smc_counts && pg < hv_smc_pages) {
        hv_smc_counts[pg]++;
        uint64_t caller = hv_self ? hv_self->pc : 0;
        hv_smc_last[pg] = caller;
        if (hv_self) hv_smc_cpu++;
        else hv_smc_dma++;
    }
    /* Exits from other pages chained into the stale blocks go back to their stub
       (whose next chain finds the new translation). Under the translation lock,
       as chaining them is: one that saw the old generation is done by now. */
    hv_tr_lock(m, HV_TR_INVALIDATE);
    uint32_t *words[256];
    size_t nwords = 0;
    for (uint32_t k = r->xhead[pg]; k;) {
        uint32_t idx = k - 1;
        k = m->slot_xnext[idx];
        m->slot_xnext[idx] = 0;
        m->slot_xprev[idx] = 0;
        m->slot_xpa[idx] = 0;
        if (m->slot_tseg[idx]) hv_slot_target_remove(m, idx);
        __atomic_store_n(&m->slots[idx], 0, __ATOMIC_RELEASE);
        /* Both ends are checked, as evict's unchain checks them (dispatch.c): a slot on the list whose stub was
           never recorded (slot_stub 0, a slot still being set up) would otherwise write `NULL - site`, taken as a
           26-bit branch offset, into live code at `site`. And the word at `site` must still be a B
           (hv_site_is_branch): a slot that was handed out again after a flush leaves this list entry behind, and
           the ring fills the old site with another block's code. */
        uint32_t *site = hv_slot_dec(m, m->slot_site[idx]), *stub = hv_slot_dec(m, m->slot_stub[idx]);
        if (stub && hv_site_is_branch(site)) {
            uint32_t insn = 0x14000000u | (uint32_t)((stub - site) & 0x3ffffff); /* back to its stub */
            hv_jit_write(&m->jit, site, &insn, 4);
            if (!hv_knob[HV_K_REVIVE]) hv_jit_finish(&m->jit, site, 1);
            else {
                /* HV_REVIVE lists the page's own exits here too (hundreds a page): one instruction-cache pass for them
                   all, and the conditional branch chain() pointed at the block goes back to the exit's B. */
                if (nwords + 2 > sizeof words / sizeof *words) hv_jit_finish_words(&m->jit, words, nwords), nwords = 0;
                words[nwords++] = site;
                uint32_t *cond = m->slot_xa[idx] ? NULL : hv_slot_dec(m, m->slot_cond[idx]);
                if (cond) {
                    insn = *cond;
                    if (hv_branch_retarget(&insn, site - cond)) {
                        hv_jit_write(&m->jit, cond, &insn, 4);
                        words[nwords++] = cond;
                    }
                }
                if (!m->slot_xa[idx]) m->stats.revive_unchained++;
            }
        }
        m->nxchained--;
    }
    if (nwords) hv_jit_finish_words(&m->jit, words, nwords);
    r->xhead[pg] = 0;
    hv_tr_unlock(m);
    /* The indirect-branch cache may lead into the stale blocks: drop those entries (or, without HV_IJC_PAGES, the
       whole cache), here at once and on the other CPUs before they next leave a block (their cache lookups and
       chained exits check exit_req first). Which entries: the page's blocks were cached under one VA page (ijc_va,
       read after the generation went up; a fill notes its page before checking the generation, see
       hv_ijc_fill_checked), so only that page's; under none, only the return predictions go; under several, all. */
    uint64_t v = __atomic_exchange_n(&r->ijc_va[pg], 0, __ATOMIC_SEQ_CST);
    if (!hv_knob[HV_K_IJCPAGES]) v = ~0ull;
    if (m->stats_interval) m->stats.code_ijc[!v ? 0 : v == ~0ull ? 2 : 1]++;
    if (!v) v = 1;
    for (int i = 0; i < m->ncpus; i++) {
        HvCpu *c = m->cpus[i];
        if (!c) continue;
        /* Only a CPU may reset its own cache; from any other thread (a device,
           or no CPU running yet) it is a request, or a running CPU could read a
           half-written entry and jump into the wrong code. */
        if (c == hv_self) {
            if (v == ~0ull) {
                hv_ijc_reset(c, 0);
                hv_ijc_reset(c, 1);
            } else {
                hv_ijc_drop_code_page(c, v);
            }
        } else if (v == ~0ull) {
            hv_cpu_post(c, HV_REQ_IJC_RESET);
        } else {
            hv_cpu_post_ijc_page(c, v);
        }
    }
    m->stats.reset_why[4]++;
    /* Make a running chain leave (chains stay patched: see chain() in dispatch.c). */
    hv_machine_kick_all(m);
}

/* HV_SMC_FINE. A guest write of len bytes at pa, inside one page that has translated code: must the page's blocks
   go? Only when the write lands on instructions a block was made from, or while one is being made from the page.

   A JIT in the guest (JavaScriptCore, V8) keeps writing new functions into pages whose older functions are running,
   and each such write used to drop every block of the 16 KB page, send every CPU out of its chain and take the
   translation lock: on the phone (2026-11-20, macOS 27.2 with a Node program at work) 530 times a second, with
   1.5 million stale blocks in the hash and 40% of a CPU waiting for that lock.

   Each page has a 64-bit mask, one bit per 256 bytes, set where a block's instructions lie (lookup in dispatch.c
   sets it after translating, having counted itself in xlating before it read the code), cleared when the page's
   blocks are dropped. The write is checked here both before it is made and after: a block made from bytes this
   write changed either had its bits set by the second check, or was still counted in xlating then. The same
   check runs inline in translated code for plain stores (the code-page store island in translate.c), whose
   TLB slot names the page's word pair through pc_state->tlb_smc. A page that
   stays protected has its writes take this slow path, so after hv_knob[HV_K_SMCFINE] of them without a drop the
   page is dropped anyway and takes writes inline again until code on it next runs.

   Returns 1 when the blocks were dropped. `after`: the write has been made. */
int hv_code_written(HvMachine *m, HvRam *r, uint64_t pa, uint64_t len, int after) {
    uint64_t off = pa - r->pa, pg = off >> HV_TLB_PAGE_BITS;
    if (!__atomic_load_n(&r->code_pages[pg], __ATOMIC_ACQUIRE)) return 0;
    int budget = hv_knob[HV_K_SMCFINE];
    if (budget > 0) {
        uint64_t bits = hv_code_bits(off & ((1ull << HV_TLB_PAGE_BITS) - 1), len);
        HvPageSmc *s = &r->smc[pg];
        if (!(__atomic_load_n(&s->mask, __ATOMIC_SEQ_CST) & bits) && !__atomic_load_n(&s->xlat, __ATOMIC_SEQ_CST)) {
            if (after) return 0;
            if (++r->code_quiet[pg] < budget) {
                m->stats.smc_kept++;
                return 0;
            }
            m->stats.smc_quiet++;
        }
    }
    hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS));
    return 1;
}

void hv_dma_written(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r || !len || pa + len - r->pa > r->size) return;
    uint64_t first = (pa - r->pa) >> HV_TLB_PAGE_BITS, last = (pa + len - 1 - r->pa) >> HV_TLB_PAGE_BITS;
    for (uint64_t pg = first; pg <= last; pg++)
        if (__atomic_load_n(&r->code_pages[pg], __ATOMIC_ACQUIRE)) hv_invalidate_code(m, r->pa + (pg << HV_TLB_PAGE_BITS));
}

/* Whether a code page is still the bytes its translations were noted from (HV_CODE_CHECK).
   The value is runtime-only -- the code_hash array is never written to a file, and both the note
   and the check call this -- so the shape is free to change. It was one serial multiply chain:
   2048 dependent rounds a 16 KB page, latency-bound at ~2.5 us, paid at every page note (the
   first translation of the page) and by every hv_code_check_all over every code page. The host's
   CRC32 unit takes the same bytes at 8 an instruction, and four interleaved chains hide its
   latency: ~0.50 us a page on the build Mac (build/bench_code_hash), 5.1x, and still compute
   rather than memory bound (~33 GB/s). The four-chain FNV form the change considered first
   measured ~0.65 us (3.9x). crc32cx needs Armv8.1; the CFLAGS floor this project builds for is
   A14/M1, which has it. A word's change is caught by the one chain it feeds; the fold's collisions
   are the detector's false negatives, which the 64-bit chain had too. */
uint64_t hv_code_hash_page(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)page;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    size_t n = (1u << HV_TLB_PAGE_BITS) / 8, i = 0;
    for (; i + 4 <= n; i += 4) {
        a = __crc32cd(a, w[i + 0]);
        b = __crc32cd(b, w[i + 1]);
        c = __crc32cd(c, w[i + 2]);
        d = __crc32cd(d, w[i + 3]);
    }
    for (; i < n; i++) a = __crc32cd(a, w[i]);
    uint64_t h = ((uint64_t)a << 32) ^ b ^ ((uint64_t)c << 16) ^ ((uint64_t)d << 48);
    return h | 1; /* 0: not noted */
}

void hv_code_check_note(HvRam *ram, uint64_t pg) {
    if (ram->code_hash && pg < ram->npages)
        __atomic_store_n(&ram->code_hash[pg], hv_code_hash_page(ram->host + (pg << HV_TLB_PAGE_BITS)), __ATOMIC_RELAXED);
}

/* Re-hash every code page and say which of them changed since they were noted (HV_CODE_CHECK:
   a page whose translations were kept but whose bytes moved under them). Returns the number of
   pages whose hash moved -- the tests assert on it. */
uint64_t hv_code_check_all(HvMachine *m) {
    static int told;
    uint64_t checked = 0, changed = 0;
    for (int i = 0; i < m->nram; i++) {
        HvRam *r = &m->ram[i];
        if (!r->code_hash) continue;
        for (uint64_t pg = 0; pg < r->npages; pg++) {
            if (!r->code_pages[pg] || !r->code_hash[pg]) continue;
            checked++;
            const uint8_t *page = r->host + (pg << HV_TLB_PAGE_BITS);
            uint64_t h = hv_code_hash_page(page);
            if (h == r->code_hash[pg]) continue;
            r->code_hash[pg] = h;
            changed++;
            if (told++ >= 100) continue;
            const uint32_t *w = (const uint32_t *)page;
            uint32_t ff = 0;
            for (uint32_t k = 0; k < (1u << HV_TLB_PAGE_BITS) / 4; k++) ff += w[k] >> 24 == 0xff;
            fprintf(stderr, "hengevm: code check: page pa %llx changed with its translations kept (flush %llu): %u of 4096 words "
                            "start with ff; at +0:", (unsigned long long)(r->pa + (pg << HV_TLB_PAGE_BITS)),
                    (unsigned long long)m->stats.block_flushes, ff);
            for (int k = 0; k < 8; k++) fprintf(stderr, " %08x", w[k]);
            fprintf(stderr, "\n");
        }
    }
    static uint64_t last_report;
    if (m->stats.block_flushes - last_report >= 20) {
        last_report = m->stats.block_flushes;
        fprintf(stderr, "hengevm: code check: %llu code pages checked at flush %llu\n", (unsigned long long)checked,
                (unsigned long long)m->stats.block_flushes);
    }
    return changed;
}

HvMmio *hv_mmio_lookup(HvMachine *m, uint64_t pa) {
    /* Almost every device access is to the same region as the last one on this thread (the xHCI poll
       loop in the 2026-12-26 log: 1-2M accesses/s to one BAR). Check it before scanning the table. */
    static __thread HvMachine *last_m;
    static __thread int last_i = -1;
    if (last_m == m && last_i >= 0 && last_i < m->nmmio && pa - m->mmio[last_i].pa < m->mmio[last_i].size)
        return &m->mmio[last_i];
    for (int i = 0; i < m->nmmio; i++) {
        HvMmio *d = &m->mmio[i];
        if (pa - d->pa < d->size) {
            last_m = m;
            last_i = i;
            return d;
        }
    }
    return NULL;
}

void *hv_phys_ptr(HvMachine *m, uint64_t pa, uint64_t len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (!r || pa + len - r->pa > r->size) return NULL;
    return r->host + (pa - r->pa);
}

/* Note one device access for the stats line: a hashed site, so the hot register shows up by name and offset.
   The top site's guest PC, size and last value are kept beside the count (only while --stats samples), so a
   poll loop can be located from the next log (the xHCI storm of the 2026-12-26 log). */
static inline void mmio_note(HvMachine *m, uint64_t pa, unsigned len, int write, uint64_t val) {
    if (!m->stats_interval) return;
    uint32_t i = (uint32_t)((pa >> 2) ^ (pa >> 13)) & (HV_MMIO_SKETCH - 1);
    HvMmioHit *h = &m->mmio_hits[i];
    uint32_t aux = (uint32_t)(len & 0xffu) | (write ? 0x100u : 0u);
    if (__atomic_load_n(&h->pa, __ATOMIC_RELAXED) == pa) {
        __atomic_add_fetch(&h->n, 1, __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&h->pa, pa, __ATOMIC_RELAXED);
        __atomic_store_n(&h->n, 1, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&h->pc, m->access_pc, __ATOMIC_RELAXED);
    __atomic_store_n(&h->aux, aux, __ATOMIC_RELAXED);
    __atomic_store_n(&h->val, val, __ATOMIC_RELAXED);
}

/* MMIO is accessed in naturally sized pieces of at most 8 bytes. An access that starts in one
   region and crosses its end is split at the boundary, so a device handler never sees an offset
   whose access runs past its region. */
int hv_phys_read(HvMachine *m, uint64_t pa, void *buf, unsigned len) {
    void *p = hv_phys_ptr(m, pa, len);
    if (p) {
        memcpy(buf, p, len);
        return 0;
    }
    if (len > 8) return -1;
    uint8_t *out = buf;
    for (unsigned done = 0; done < len;) {
        uint64_t cur = pa + done;
        unsigned avail = len - done;
        HvRam *r = hv_ram_lookup(m, cur);
        if (r && cur - r->pa < r->size) {
            uint64_t left = r->size - (cur - r->pa);
            unsigned n = left < avail ? (unsigned)left : avail;
            memcpy(out + done, r->host + (cur - r->pa), n);
            done += n;
            continue;
        }
        HvMmio *d = hv_mmio_lookup(m, cur);
        if (!d) return -1;
        uint64_t left = d->size - (cur - d->pa);
        unsigned n = left < avail ? (unsigned)left : avail;
        if (!n) return -1;
        if (!d->self_locked) hv_dev_lock(m);
        uint64_t v = d->read ? d->read(d->opaque, cur - d->pa, n) : 0;
        if (!d->self_locked) hv_dev_unlock(m);
        mmio_note(m, cur, n, 0, v);
        memcpy(out + done, &v, n);
        if (m->log >= 3)
            fprintf(stderr, "mmio read  %s+%llx size %u = %llx pc %llx\n", d->name, (unsigned long long)(cur - d->pa), n,
                    (unsigned long long)v, (unsigned long long)m->access_pc);
        done += n;
    }
    return 0;
}

int hv_phys_write(HvMachine *m, uint64_t pa, const void *buf, unsigned len) {
    HvRam *r = hv_ram_lookup(m, pa);
    if (r && pa + len - r->pa <= r->size) {
        if (r->readonly) return 0; /* ROM: writes are ignored */
        uint64_t off = pa - r->pa;
        uint64_t first = off >> HV_TLB_PAGE_BITS, last = (off + len - 1) >> HV_TLB_PAGE_BITS;
        int code = 0; /* a write to a page with translated code that kept its blocks: see hv_code_written */
        for (uint64_t pg = first; pg <= last; pg++)
            if (r->code_pages[pg]) {
                uint64_t lo = pg == first ? off : pg << HV_TLB_PAGE_BITS, hi = pg == last ? off + len : (pg + 1) << HV_TLB_PAGE_BITS;
                if (!hv_code_written(m, r, r->pa + lo, hi - lo, 0)) code = 1;
            }
        if (m->watch_pa && m->watch_pa - pa < len) {
            uint64_t v = 0;
            memcpy(&v, (const uint8_t *)buf + (m->watch_pa - pa), len - (m->watch_pa - pa) < 8 ? len - (m->watch_pa - pa) : 8);
            fprintf(stderr, "hengevm: watch: write to pa %llx = %llx (%u bytes at pa %llx) by pc %llx\n",
                    (unsigned long long)m->watch_pa, (unsigned long long)v, len, (unsigned long long)pa,
                    (unsigned long long)m->access_pc);
        }
        memcpy(r->host + off, buf, len);
        if (code) /* the blocks were kept: was one made from these bytes meanwhile? */
            for (uint64_t pg = first; pg <= last; pg++) {
                uint64_t lo = pg == first ? off : pg << HV_TLB_PAGE_BITS, hi = pg == last ? off + len : (pg + 1) << HV_TLB_PAGE_BITS;
                hv_code_written(m, r, r->pa + lo, hi - lo, 1);
            }
        return 0;
    }
    if (len > 8) return -1;
    const uint8_t *in = buf;
    for (unsigned done = 0; done < len;) {
        uint64_t cur = pa + done;
        unsigned avail = len - done;
        HvRam *cr = hv_ram_lookup(m, cur);
        if (cr && cur - cr->pa < cr->size) {
            uint64_t left = cr->size - (cur - cr->pa);
            unsigned n = left < avail ? (unsigned)left : avail;
            if (hv_phys_write(m, cur, in + done, n) != 0) return -1;
            done += n;
            continue;
        }
        HvMmio *d = hv_mmio_lookup(m, cur);
        if (!d) return -1;
        uint64_t left = d->size - (cur - d->pa);
        unsigned n = left < avail ? (unsigned)left : avail;
        if (!n) return -1;
        uint64_t v = 0;
        memcpy(&v, in + done, n);
        if (!d->self_locked) hv_dev_lock(m);
        if (d->write) d->write(d->opaque, cur - d->pa, v, n);
        if (!d->self_locked) hv_dev_unlock(m);
        mmio_note(m, cur, n, 1, v);
        if (m->log >= 3)
            fprintf(stderr, "mmio write %s+%llx size %u = %llx pc %llx\n", d->name, (unsigned long long)(cur - d->pa), n,
                    (unsigned long long)v, (unsigned long long)m->access_pc);
        done += n;
    }
    return 0;
}

void hv_cpu_reset(HvCpu *cpu, HvMachine *m) {
    hv_cpu_reset_index(cpu, m, 0);
}

void hv_cpu_reset_index(HvCpu *cpu, HvMachine *m, uint32_t index) {
    /* Everything but m and pc_state: other CPUs' TLBIs read those of a CPU
       being started (PSCI CPU_ON) at any time. */
    _Static_assert(offsetof(HvCpu, m) < offsetof(HvCpu, pc_state), "HvCpu layout");
    uint64_t kept_blocks = cpu->smc_kept_block; /* a count like the stats: it stays across a reset */
    size_t a = offsetof(HvCpu, m), b = offsetof(HvCpu, pc_state);
    memset(cpu, 0, a);
    memset((char *)cpu + a + sizeof cpu->m, 0, b - a - sizeof cpu->m);
    memset((char *)cpu + b + sizeof cpu->pc_state, 0, sizeof *cpu - b - sizeof cpu->pc_state);
    cpu->smc_kept_block = kept_blocks;
    cpu->m = m;
    cpu->slots_base = (uint64_t)(uintptr_t)m->slots;
    cpu->targets_base = (uint64_t)(uintptr_t)m->slot_target;
    cpu->jit_base = (uint64_t)(uintptr_t)m->jit.base;
    cpu->index = index;
    cpu->cntvoff = m->cntvoff;
    cpu->pc_state = &m->percpu[index];
    m->cpus[index] = cpu;
    if (m->ncpus <= (int)index) m->ncpus = (int)index + 1;
    if (index == 0) m->cpu = cpu;
    HvPerCpu *p = cpu->pc_state;
    /* Ids start over, so entries tagged with the old ones must go. */
    for (int t = 0; t < HV_IJC_TABLES; t++)
        if (p->ijc_tables_used >> t & 1) memset(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8), 0, HV_IJC_TABLE_BYTES);
    p->ijc_tables_used = 0;
    memset(p->ijc_keyed, 0, sizeof p->ijc_keyed);
    p->ijc_keyed_count = 0;
    memset(p->ijc_pages, 0, sizeof p->ijc_pages);
    memset(p->ijc_hint, 0, sizeof p->ijc_hint);
    memset(p->jc, 0, sizeof p->jc);
    p->low_el1 = 0;
    p->walk_depth = 0; /* no walk is open across a reset (walk_seq itself is left, as the tests expect) */
    memset(p->dev_tlb, 0, sizeof p->dev_tlb);
    p->dev_tlb_clock = 0;
    cpu->ijc = (uint64_t)(uintptr_t)p->ijc;
    cpu->lines_ptr = (uint64_t)(uintptr_t)&p->irq_line;
    cpu->tlb_attr_base = (uint64_t)(uintptr_t)p->tlb_attr;
    cpu->tlb_smc_base = (uint64_t)(uintptr_t)p->tlb_smc;
    cpu->gic_ptr = p->gic_ptr;
    cpu->gic_cpu_idx = p->gic_cpu_idx;
    cpu->gic_fast_fn = p->gic_fast_fn;
    if (m->main_ram) {
        cpu->main_host = (uint64_t)(uintptr_t)m->main_ram->host;
        cpu->main_pa = m->main_ram->pa;
        cpu->main_size = m->main_ram->size;
        cpu->main_codepages = (uint64_t)(uintptr_t)m->main_ram->code_pages;
    } else {
        cpu->main_host = cpu->main_pa = cpu->main_size = cpu->main_codepages = 0;
    }
    for (int t = 0; t < HV_IJC_TABLES; t++) cpu->ijc_tab[t] = (uint64_t)(uintptr_t)(p->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8));
    hv_ret_clear(cpu);
    cpu->next_cid = 1;
    cpu->kernel_gen = 1;
    cpu->ijc_salt[1] = 1ull << 48; /* tags of an all-zero table never match */
    hv_ijc_switch(cpu);
    cpu->exit_routine = (uint64_t)hv_exit;
    cpu->helper_routine = (uint64_t)hv_helper_entry;
    cpu->helper_thunk = (uint64_t)hv_helper_thunk;
    cpu->memslow_thunk = (uint64_t)hv_memslow_thunk;
    cpu->chain_thunk = (uint64_t)hv_chain_thunk;
    cpu->ijc_thunk = (uint64_t)hv_ijc_thunk;
    cpu->ijc_exit_thunk = (uint64_t)hv_ijc_exit_thunk;
    cpu->ijc_raw_thunk = (uint64_t)hv_ijc_raw_thunk;
    cpu->xjump_thunk = (uint64_t)hv_xjump_thunk;
    cpu->ret_thunk = (uint64_t)hv_ret_thunk;
    cpu->call_thunk = (uint64_t)hv_call_thunk;
    cpu->ijc0_thunk = (uint64_t)hv_ijc0_thunk;
    cpu->exit_pc_thunk = (uint64_t)hv_exit_pc_thunk;
    cpu->el = 1;
    cpu->spsel = 1;
    cpu->daif = HV_PSTATE_DAIF;
    cpu->excl_addr = ~0ull;
    /* Architectural reset value has the MMU and caches off; RES1 bits set. */
    cpu->sctlr_el1 = 0x30d00980; /* RES1 bits, and ITD and SED, which read as 1 without AArch32 at EL0 */
    cpu->nkernel_fills = HV_KERNEL_FILLS + 1; /* nothing is logged yet: make every entry invalid */
    hv_tlb_flush(cpu);
}

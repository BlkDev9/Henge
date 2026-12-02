#include "amx.h"

#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/* Every Apple Silicon SoC has an AMX (Apple Matrix Extensions) coprocessor, reached with instruction words
   Arm's architecture does not define. The encodings come from corsix/amx: 0x00201000 | op << 5 | gpr, with
   the GPR holding the address of the operand block, and op 17 with operand 0/1 enabling and disabling it.
   The same 0x00201xxx block holds SPTM's gexit and genter (0x00201400 and 0x00201420): bit 10 is set there
   and clear in every AMX word, so the mask keeps it fixed. Ops 24..31 are not AMX either (none documented). */
int hv_amx_word(uint32_t insn) {
    return (insn & 0xfffffc00u) == 0x00201000u && ((insn >> 5) & 0x1fu) <= 23;
}

/* Op 17 is AMX_SET (operand 0) and AMX_CLR (operand 1), the only two that name no memory. Everything else in
   the block loads, stores or takes its offsets from the address in the GPR, and a guest address is not a host
   one: see host/enter.S on the guest SP. */
int hv_amx_copyable(uint32_t insn) {
    return hv_amx_word(insn) && ((insn >> 5) & 0x1fu) == 17 && (insn & 0x1fu) <= 1;
}

static int amx_ok, probed;

#if defined(__aarch64__)
static jmp_buf probe_jmp;
static volatile sig_atomic_t probing;

/* An AMX word on a host that has none is an illegal instruction. That must not kill the engine: it means
   "no", and the words stay undefined for the guest. SA_NODEFER leaves the mask alone, so a plain longjmp is
   enough (and needs no POSIX feature macro to be declared). */
static void probe_illegal(int sig) {
    if (probing) longjmp(probe_jmp, 1);
    _exit(128 + sig);
}

/* Runs AMX_SET then AMX_CLR, as Accelerate does (with the three NOPs it puts before each word), and reports
   whether the host executed them. Called once from hv_amx_init, before any CPU thread exists. */
static int host_runs_amx(void) {
    struct sigaction act = {0}, old = {0};
    act.sa_handler = probe_illegal;
    sigemptyset(&act.sa_mask);
    act.sa_flags = SA_NODEFER;
    if (sigaction(SIGILL, &act, &old) != 0) return 0;
    volatile int ok = 0; /* written between setjmp and a possible longjmp */
    probing = 1;
    if (setjmp(probe_jmp) == 0) {
        __asm__ volatile("nop\nnop\nnop\n.word 0x00201220\nnop\nnop\nnop\n.word 0x00201221" ::: "memory");
        ok = 1;
    }
    probing = 0;
    sigaction(SIGILL, &old, NULL);
    return (int)ok;
}
#else
static int host_runs_amx(void) {
    return 0; /* elsewhere the words are data, not instructions: AMX is not Apple's here */
}
#endif

void hv_amx_init(void) {
    if (probed) return;
    probed = 1;
    const char *e = getenv("HV_AMX");
    if (!e || !atoi(e)) return; /* off unless asked: a data word that looks like AMX would then run here */
    if (host_runs_amx()) {
        amx_ok = 1;
        fprintf(stderr, "hengevm: HV_AMX: this host runs Apple's matrix instructions; copying them to it\n");
    } else {
        fprintf(stderr, "hengevm: HV_AMX: this host does not run Apple's matrix instructions; leaving them undefined\n");
    }
}

int hv_amx_passthrough(void) {
    return amx_ok;
}

void hv_amx_set(int on) {
    amx_ok = on ? 1 : 0;
}

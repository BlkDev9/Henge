// tbpoke: does a send to the Touch Bar server's Mach service start it on this macOS? The
// helper (Guest Tools v3) pokes com.apple.touchbarserver.mig while the device asks for the
// strip, so the on-demand launchd job is asked to spawn. This probe does the same send on a
// Mac and watches the process list for TouchBarServer, with DFRSetStatus(2) as the comparison.
//   xcrun clang -arch arm64 -fobjc-arc -o build/tb/tbpoke tools/tbpoke.m
//   build/tb/tbpoke poke        (send the bare MIG header the helper sends)
//   build/tb/tbpoke set         (DFRSetStatus(2) only, the old wake)
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int findProc(const char *needle, pid_t *pid) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return -1;
    struct kinfo_proc *list = malloc(len);
    if (!list) return -1;
    if (sysctl(mib, 4, list, &len, NULL, 0) != 0) { free(list); return -1; }
    int hits = 0;
    for (size_t i = 0; i < len / sizeof(*list); i++) {
        if (!strstr(list[i].kp_proc.p_comm, needle)) continue;
        if (pid && !hits) *pid = list[i].kp_proc.p_pid;
        hits++;
    }
    free(list);
    return hits;
}

static void report(const char *when) {
    pid_t pid = 0;
    int tb = findProc("TouchBarServer", &pid);
    int cs = findProc("ControlStrip", NULL);
    printf("%s: TouchBarServer %d%s%s, ControlStrip %d\n", when, tb,
           tb ? " pid " : "", tb ? [NSString stringWithFormat:@"%d", (int)pid].UTF8String : "", cs);
    fflush(stdout);
}

static mach_port_t servicePort(void) {
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = bootstrap_look_up(bootstrap_port, (char *)"com.apple.touchbarserver.mig", &port);
    if (kr != KERN_SUCCESS) {
        printf("look up com.apple.touchbarserver.mig: %d\n", (int)kr);
        return MACH_PORT_NULL;
    }
    return port;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *how = argc > 1 ? argv[1] : "poke";
        report("before");
        if (!strcmp(how, "set")) {
            void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW);
            void (*setStatus)(int) = dfr ? (void (*)(int))dlsym(dfr, "DFRSetStatus") : NULL;
            if (!setStatus) { printf("no DFRSetStatus\n"); return 1; }
            setStatus(2);
            printf("DFRSetStatus(2) sent\n");
        } else {
            mach_port_t port = servicePort();
            if (port == MACH_PORT_NULL) return 1;
            printf("service port %u\n", (unsigned)port);
            struct { mach_msg_header_t h; } msg;
            memset(&msg, 0, sizeof msg);
            msg.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
            msg.h.msgh_size = (mach_msg_size_t)sizeof(msg);
            msg.h.msgh_remote_port = port;
            msg.h.msgh_local_port = MACH_PORT_NULL;
            msg.h.msgh_id = 0x820;
            kern_return_t kr = mach_msg_send(&msg.h);
            printf("poke send: %d\n", (int)kr);
            mach_port_deallocate(mach_task_self(), port);
        }
        for (int i = 1; i <= 10; i++) {
            sleep(1);
            char when[32];
            snprintf(when, sizeof when, "t+%ds", i);
            report(when);
        }
        void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW);
        int (*status)(void) = dfr ? (int (*)(void))dlsym(dfr, "DFRGetStatus") : NULL;
        printf("DFRGetStatus: %d\n", status ? status() : -1);
    }
    return 0;
}

// tbsim: times each step of the helper's Touch Bar start on this Mac and watches the process
// list for TouchBarServer: the 27.3 guest's helper sat ~170 s between its poke log and its
// first stream log, so one of these calls is where it waited.
//   xcrun clang -arch arm64 -fobjc-arc -framework Foundation -o build/tb/tbsim tools/tbsim.m
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <sys/sysctl.h>

static int findProc(const char *needle) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t len = 0;
    if (sysctl(mib, 4, NULL, &len, NULL, 0) != 0 || !len) return -1;
    struct kinfo_proc *list = malloc(len);
    if (!list) return -1;
    if (sysctl(mib, 4, list, &len, NULL, 0) != 0) { free(list); return -1; }
    int hits = 0;
    for (size_t i = 0; i < len / sizeof(*list); i++)
        if (strstr(list[i].kp_proc.p_comm, needle)) hits++;
    free(list);
    return hits;
}

int main(void) {
    @autoreleasepool {
        void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW);
        if (!dfr) { printf("dlopen failed: %s\n", dlerror()); return 1; }
        void *(*simCreate)(int, id, int) = (void *(*)(int, id, int))dlsym(dfr, "DFRTouchBarSimulatorCreate");
        void *(*simGetBar)(void *) = (void *(*)(void *))dlsym(dfr, "DFRTouchBarSimulatorGetTouchBar");
        void (*setStatus)(int) = (void (*)(int))dlsym(dfr, "DFRSetStatus");
        printf("TouchBarServer before: %d\n", findProc("TouchBarServer"));
        CFAbsoluteTime t = CFAbsoluteTimeGetCurrent();
        void *sim = simCreate ? simCreate(3, nil, 3) : NULL;
        printf("simCreate -> %p, %.2f s, TouchBarServer %d\n", sim, CFAbsoluteTimeGetCurrent() - t, findProc("TouchBarServer"));
        fflush(stdout);
        t = CFAbsoluteTimeGetCurrent();
        void *bar = (sim && simGetBar) ? simGetBar(sim) : NULL;
        printf("getTouchBar -> %p, %.2f s, TouchBarServer %d\n", bar, CFAbsoluteTimeGetCurrent() - t, findProc("TouchBarServer"));
        fflush(stdout);
        if (setStatus) {
            setStatus(2);
            printf("DFRSetStatus(2) sent, TouchBarServer %d\n", findProc("TouchBarServer"));
            fflush(stdout);
            sleep(3);
            printf("after 3 s: TouchBarServer %d\n", findProc("TouchBarServer"));
            t = CFAbsoluteTimeGetCurrent();
            bar = simGetBar ? simGetBar(sim) : NULL;
            printf("getTouchBar again -> %p, %.2f s\n", bar, CFAbsoluteTimeGetCurrent() - t);
            fflush(stdout);
        }
    }
    return 0;
}

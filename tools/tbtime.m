// tbtime: time each step the helper's touchBarStart makes on this macOS: the dlopens of
// SkyLight and DFRFoundation, and the simulator calls. The 27.3 guest's helper printed its
// poke line and then nothing for ~170 s before "streaming (second generation)" — this finds
// which call is slow when there is no Touch Bar server running.
//   xcrun clang -arch arm64 -fobjc-arc -framework Foundation -o build/tb/tbtime tools/tbtime.m
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>

static double since(CFAbsoluteTime t) { return CFAbsoluteTimeGetCurrent() - t; }

int main(void) {
    @autoreleasepool {
        CFAbsoluteTime t = CFAbsoluteTimeGetCurrent();
        void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW) ?:
                   dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight", RTLD_NOW);
        printf("dlopen SkyLight: %s in %.2f s\n", sl ? "ok" : dlerror(), since(t));
        fflush(stdout);
        t = CFAbsoluteTimeGetCurrent();
        void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW) ?:
                    dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/Versions/A/DFRFoundation", RTLD_NOW);
        printf("dlopen DFRFoundation: %s in %.2f s\n", dfr ? "ok" : dlerror(), since(t));
        fflush(stdout);
        if (!dfr) return 1;
        const char *names[] = {"DFRTouchBarSimulatorCreate", "DFRTouchBarSimulatorGetTouchBar",
                               "DFRTouchBarCreateDisplayStream", "DFRTouchBarSimulatorInvalidate",
                               "DFRGetStatus", "DFRSetStatus"};
        void *fns[6];
        for (int i = 0; i < 6; i++) fns[i] = dlsym(dfr, names[i]);
        printf("dlsym: create %s get %s stream %s\n", fns[0] ? "yes" : "no", fns[1] ? "yes" : "no", fns[2] ? "yes" : "no");
        fflush(stdout);
        t = CFAbsoluteTimeGetCurrent();
        void *sim = ((void *(*)(int, id, int))fns[0])(3, nil, 3);
        printf("simCreate -> %p in %.2f s\n", sim, since(t));
        fflush(stdout);
        t = CFAbsoluteTimeGetCurrent();
        void *bar = sim ? ((void *(*)(void *))fns[1])(sim) : NULL;
        printf("getTouchBar -> %p in %.2f s\n", bar, since(t));
        fflush(stdout);
        if (bar && fns[2]) {
            t = CFAbsoluteTimeGetCurrent();
            dispatch_queue_t q = dispatch_queue_create("tb", DISPATCH_QUEUE_SERIAL);
            void *stream = ((void *(*)(void *, int, dispatch_queue_t, id))fns[2])(bar, 0, q, ^(int s, uint64_t tm, void *sf, void *u) {});
            printf("streamCreate -> %p in %.2f s\n", stream, since(t));
            fflush(stdout);
        }
    }
    return 0;
}

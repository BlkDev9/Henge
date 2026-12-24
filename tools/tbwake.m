// tbwake: does DFRSetStatus still wake the Touch Bar subsystem on this macOS? The helper's
// stream path needs the system's Touch Bar machinery running (TouchBarServer, ControlStrip),
// and on the 27 guest it never came up despite the helper calling DFRSetStatus(2) — this
// probe checks the wake alone, without any stream, and reports what the system says back.
//   xcrun clang -arch arm64 -fobjc-arc -o build/tbwake tools/tbwake.m
//   build/tbwake [seconds]
#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <stdio.h>
#import <unistd.h>

typedef CGSize (*HGSizeFn)(void);
typedef void (*HGSetStatusFn)(int);
typedef int (*HGStatusFn)(void);

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 8;
    @autoreleasepool {
        void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW);
        if (!dfr) { printf("dlopen DFRFoundation failed: %s\n", dlerror()); return 1; }
        HGSizeFn size = (HGSizeFn)dlsym(dfr, "DFRGetScreenSize");
        HGStatusFn status = (HGStatusFn)dlsym(dfr, "DFRGetStatus");
        HGSetStatusFn setStatus = (HGSetStatusFn)dlsym(dfr, "DFRSetStatus");
        printf("DFRGetScreenSize %s, DFRGetStatus %s, DFRSetStatus %s\n",
               size ? "yes" : "no", status ? "yes" : "no", setStatus ? "yes" : "no");
        if (size) { CGSize s = size(); printf("size %.0fx%.0f\n", s.width, s.height); }
        if (!status || !setStatus) return 1;

        printf("status before: %d\n", status());
        setStatus(2);
        printf("DFRSetStatus(2) sent\n");
        for (int i = 0; i < seconds; i++) {
            sleep(1);
            printf("t+%ds status: %d\n", i + 1, status());
        }
        printf("done\n");
    }
    return 0;
}

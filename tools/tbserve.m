// tbserve: registers a fake com.apple.touchbarserver.mig in this process's bootstrap and
// times DFRTouchBarSimulatorCreate / GetTouchBar against it, and logs what DFRFoundation
// sends. The 27.3 guest's helper sat ~170 s between its poke line and its first stream
// log; the question is whether DFRFoundation waits on the Touch Bar server's reply.
//   xcrun clang -arch arm64 -fobjc-arc -framework Foundation -o build/tb/tbserve tools/tbserve.m
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <servers/bootstrap.h>
#include <stdio.h>

static mach_port_t servicePort;

static void *server(void *arg) {
    (void)arg;
    for (;;) {
        struct { mach_msg_header_t h; char body[512]; } msg;
        memset(&msg, 0, sizeof msg);
        kern_return_t kr = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                                    sizeof msg, servicePort, 500, MACH_PORT_NULL);
        if (kr == MACH_RCV_TIMED_OUT) continue;
        if (kr != KERN_SUCCESS) { printf("server recv: %d\n", (int)kr); fflush(stdout); continue; }
        printf("server got msgh_id 0x%x size %u bits 0x%x remote_port %u local_port(remote) %u\n",
               (unsigned)msg.h.msgh_id, (unsigned)msg.h.msgh_size, (unsigned)msg.h.msgh_bits,
               (unsigned)msg.h.msgh_remote_port, (unsigned)msg.h.msgh_local_port);
        fflush(stdout);
        if (msg.h.msgh_remote_port) {
            mach_port_deallocate(mach_task_self(), msg.h.msgh_remote_port);
        }
    }
    return NULL;
}

int main(void) {
    @autoreleasepool {
        kern_return_t kr = bootstrap_check_in(bootstrap_port, "com.apple.touchbarserver.mig", &servicePort);
        printf("bootstrap_check_in: %d\n", (int)kr);
        if (kr == KERN_SUCCESS) {
            pthread_t t;
            pthread_create(&t, NULL, server, NULL);
        } else {
            kern_return_t r = bootstrap_register(bootstrap_port, "com.apple.touchbarserver.mig", servicePort);
            printf("bootstrap_register: %d\n", (int)r);
        }
        mach_port_t p = MACH_PORT_NULL;
        kr = bootstrap_look_up(bootstrap_port, "com.apple.touchbarserver.mig", &p);
        printf("look up own service: %d\n", (int)kr);
        fflush(stdout);

        void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW);
        void *(*simCreate)(int, id, int) = dlsym(dfr, "DFRTouchBarSimulatorCreate");
        void *(*simGetBar)(void *) = dlsym(dfr, "DFRTouchBarSimulatorGetTouchBar");
        void *(*streamCreate)(void *, int, dispatch_queue_t, id) = dlsym(dfr, "DFRTouchBarCreateDisplayStream");
        printf("dfr %p simCreate %p\n", dfr, (void *)simCreate);
        fflush(stdout);
        CFAbsoluteTime t = CFAbsoluteTimeGetCurrent();
        void *sim = simCreate ? simCreate(3, nil, 3) : NULL;
        printf("simCreate -> %p in %.2f s\n", sim, CFAbsoluteTimeGetCurrent() - t);
        fflush(stdout);
        t = CFAbsoluteTimeGetCurrent();
        void *bar = (sim && simGetBar) ? simGetBar(sim) : NULL;
        printf("getTouchBar -> %p in %.2f s\n", bar, CFAbsoluteTimeGetCurrent() - t);
        fflush(stdout);
        if (bar && streamCreate) {
            dispatch_queue_t q = dispatch_queue_create("tb", DISPATCH_QUEUE_SERIAL);
            t = CFAbsoluteTimeGetCurrent();
            void *stream = streamCreate(bar, 0, q, ^(int s, uint64_t tm, void *sf, void *u) {});
            printf("streamCreate -> %p in %.2f s\n", stream, CFAbsoluteTimeGetCurrent() - t);
            fflush(stdout);
        }
        sleep(1);
    }
    return 0;
}

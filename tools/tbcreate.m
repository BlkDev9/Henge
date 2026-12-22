// tbcreate: loads DFRDisplay.framework and calls DFRDisplayCreate, so the hook sees the
// matching dictionary Apple's own client builds for a DFR display.
#import <dlfcn.h>
#import <stdio.h>

int main(void) {
    void *h = dlopen("/System/Library/PrivateFrameworks/DFRDisplay.framework/DFRDisplay", RTLD_NOW);
    printf("dlopen DFRDisplay: %p (%s)\n", h, h ? "ok" : dlerror());
    if (!h) return 1;
    void *(*create)(void *) = dlsym(h, "DFRDisplayCreate");
    int (*present)(void) = dlsym(h, "DFRDisplayIsInterfacePresent");
    printf("DFRDisplayCreate=%p DFRDisplayIsInterfacePresent=%p\n", (void *)create, (void *)present);
    fflush(stdout);
    if (create) {
        void *d = create(NULL);
        printf("DFRDisplayCreate(NULL) -> %p\n", d);
        fflush(stdout);
        d = create((void *)1);
        printf("DFRDisplayCreate(1) -> %p\n", d);
        fflush(stdout);
    }
    return 0;
}

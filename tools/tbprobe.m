// tbprobe: loads Touch Bar system pieces from the dyld shared cache and dumps their ObjC
// surface (classes, protocols, methods), so the helper can speak the same language as the
// system's Touch Bar machinery. Runs on a headless Mac: it only reads, never renders.
//   xcrun clang -arch arm64 -fobjc-arc -o build/tbprobe tools/tbprobe.m
//   build/tbprobe <path> [<path> ...]        dlopen each path, dump its ObjC classes
//   build/tbprobe -classes                   dump every loaded ObjC class with its image

#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <dlfcn.h>
#import <stdio.h>

static void dumpClass(Class cls, const char *image) {
    const char *name = class_getName(cls);
    BOOL meta = class_isMetaClass(cls);
    if (meta) return;

    printf("== %s  [%s]\n", name, image ? image : "?");

    // protocols the class (and its metaclass) conforms to
    unsigned int pcount = 0;
    Protocol * __unsafe_unretained *protos = class_copyProtocolList(cls, &pcount);
    for (unsigned int i = 0; i < pcount; i++) {
        printf("  <p> %s\n", protocol_getName(protos[i]));
        // each protocol's required/optional methods: the remote API surface
        for (int req = 0; req < 2; req++) {
            unsigned int mcount = 0;
            struct objc_method_description *ms = protocol_copyMethodDescriptionList(protos[i], req, YES, &mcount);
            for (unsigned int m = 0; m < mcount; m++)
                printf("    <%s> -%s\n", req ? "req" : "opt", sel_getName(ms[m].name));
            free(ms);
        }
    }
    free(protos);

    for (int kind = 0; kind < 2; kind++) {
        Class k = kind ? object_getClass(cls) : cls;
        unsigned int mcount = 0;
        Method *methods = class_copyMethodList(k, &mcount);
        for (unsigned int m = 0; m < mcount; m++)
            printf("  %c %s\n", kind ? '+' : '-', sel_getName(method_getName(methods[m])));
        free(methods);
    }
}

static void dumpImageClasses(const char *path, void *handle) {
    const char *soname = NULL;
    Dl_info info;
    // which classes came with this image: dladdr on the image's own handle pointer
    if (dladdr(handle, &info) && info.dli_fname) soname = info.dli_fname;

    unsigned int count = 0;
    Class *classes = objc_copyClassList(&count);
    unsigned int shown = 0;
    for (unsigned int i = 0; i < count; i++) {
        Class cls = classes[i];
        void *ptr = (__bridge void *)cls;
        Dl_info ci;
        if (!dladdr(ptr, &ci) || !ci.dli_fname) continue;
        if (soname && strcmp(ci.dli_fname, soname) == 0) {
            dumpClass(cls, ci.dli_fname);
            shown++;
        } else if (!soname && strstr(ci.dli_fname, path)) {
            dumpClass(cls, ci.dli_fname);
            shown++;
        }
    }
    free(classes);
    printf("-- %s: %u classes shown (soname %s)\n", path, shown, soname ?: "(none)");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) { fprintf(stderr, "usage: tbprobe [-classes] <path>...\n"); return 2; }
        if (strcmp(argv[1], "-classes") == 0) {
            unsigned int count = 0;
            Class *classes = objc_copyClassList(&count);
            for (unsigned int i = 0; i < count; i++) {
                Dl_info ci;
                if (dladdr((__bridge void *)classes[i], &ci) && ci.dli_fname)
                    printf("%s : %s\n", class_getName(classes[i]), ci.dli_fname);
            }
            free(classes);
            return 0;
        }
        for (int i = 1; i < argc; i++) {
            const char *path = argv[i];
            printf("### %s\n", path);
            void *h = dlopen(path, RTLD_NOW | RTLD_LAZY);
            if (!h) { printf("   dlopen failed: %s\n", dlerror()); continue; }
            Dl_info info;
            if (dladdr(h, &info) && info.dli_fname) printf("   loaded as %s\n", info.dli_fname);
            dumpImageClasses(path, h);
        }
    }
    return 0;
}

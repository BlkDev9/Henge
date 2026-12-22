// tbhook: dyld interposer that logs the matching dictionary DFRDisplay builds, so the
// USB interface class/subclass/protocol Apple matches on are read from the horse's mouth.
//   xcrun clang -dynamiclib -fobjc-arc -o libtbhook.dylib tbhook.m
//   DYLD_INSERT_LIBRARIES=libtbhook.dylib ./tbprobe-run
#import <CoreFoundation/CoreFoundation.h>
#import <IOKit/IOKitLib.h>
#import <stdio.h>
#import <string.h>

static const char *strOf(CFTypeRef v) {
    static char bufs[4][128];
    static int rot = 0;
    char *buf = bufs[rot++ % 4];
    buf[0] = 0;
    if (!v) return "(null)";
    CFTypeID t = CFGetTypeID(v);
    if (t == CFStringGetTypeID()) CFStringGetCString(v, buf, sizeof(buf), kCFStringEncodingUTF8);
    else if (t == CFNumberGetTypeID()) {
        double d = 0; long l = 0; CFNumberType nt = CFNumberGetType(v);
        CFNumberGetValue(v, kCFNumberDoubleType, &d);
        CFNumberGetValue(v, kCFNumberLongType, &l);
        snprintf(buf, sizeof(buf), "%ld (double %g, numType %lu)", l, d, (unsigned long)nt);
    } else if (t == CFDictionaryGetTypeID()) snprintf(buf, sizeof(buf), "<dict>");
    else snprintf(buf, sizeof(buf), "<type %lu>", (unsigned long)t);
    return buf;
}

static void dumpDict(CFMutableDictionaryRef d) {
    if (!d || CFGetTypeID(d) != CFDictionaryGetTypeID()) { fprintf(stderr, "[hook] (not a dict: %s)\n", strOf(d)); return; }
    CFIndex n = CFDictionaryGetCount(d);
    const void **keys = malloc(sizeof(void *) * (n ? n : 1));
    const void **vals = malloc(sizeof(void *) * (n ? n : 1));
    CFDictionaryGetKeysAndValues(d, keys, vals);
    for (CFIndex i = 0; i < n; i++) fprintf(stderr, "[hook]   dict[%s] = %s\n", strOf(keys[i]), strOf(vals[i]));
    free(keys); free(vals);
}

static kern_return_t (*orig_IOServiceGetMatchingService)(mach_port_t, CFDictionaryRef);
static kern_return_t (*orig_IOServiceGetMatchingServices)(mach_port_t, CFDictionaryRef, io_iterator_t *);
static kern_return_t (*orig_IOServiceAddMatchingNotification)(IONotificationPortRef, const io_name_t, io_iterator_t *, IOServiceMatchingCallback, void *, IONotificationPortRef **);

kern_return_t my_IOServiceGetMatchingService(mach_port_t main, CFDictionaryRef d) {
    fprintf(stderr, "[hook] IOServiceGetMatchingService dict:\n"); dumpDict((CFMutableDictionaryRef)d);
    return orig_IOServiceGetMatchingService(main, d);
}
kern_return_t my_IOServiceGetMatchingServices(mach_port_t main, CFDictionaryRef d, io_iterator_t *it) {
    fprintf(stderr, "[hook] IOServiceGetMatchingServices dict:\n"); dumpDict((CFMutableDictionaryRef)d);
    return orig_IOServiceGetMatchingServices(main, d, it);
}
kern_return_t my_IOServiceAddMatchingNotification(IONotificationPortRef port, const io_name_t name, io_iterator_t *it, IOServiceMatchingCallback cb, void *ref, IONotificationPortRef **portOut) {
    fprintf(stderr, "[hook] IOServiceAddMatchingNotification '%s' dict:\n", name); dumpDict((CFMutableDictionaryRef)(void *)name);
    return orig_IOServiceAddMatchingNotification(port, name, it, cb, ref, portOut);
}

static CFNumberRef (*orig_CFNumberCreate)(CFAllocatorRef, CFNumberType, const void *);
static void (*orig_CFDictionarySetValue)(CFMutableDictionaryRef, const void *, const void *);
static void (*orig_CFDictionaryAddValue)(CFMutableDictionaryRef, const void *, const void *);

CFNumberRef my_CFNumberCreate(CFAllocatorRef alloc, CFNumberType type, const void *valuePtr) {
    unsigned char raw[8] = {0};
    if (valuePtr) memcpy(raw, valuePtr, type == 3 || type == 8 ? 4 : 8);
    CFNumberRef n = orig_CFNumberCreate(alloc, type, valuePtr);
    fprintf(stderr, "[hook] CFNumberCreate type %d raw %02x%02x%02x%02x%02x%02x%02x%02x -> %s\n",
            (int)type, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7], strOf(n));
    return n;
}

static void logSet(CFMutableDictionaryRef d, const void *key, const void *value) {
    fprintf(stderr, "[hook] set dict %p [%s] = %s\n", (void *)d, strOf((CFTypeRef)key), strOf(value));
}

void my_CFDictionarySetValue(CFMutableDictionaryRef d, const void *k, const void *v) { logSet(d, k, v); orig_CFDictionarySetValue(d, k, v); }
void my_CFDictionaryAddValue(CFMutableDictionaryRef d, const void *k, const void *v) { logSet(d, k, v); orig_CFDictionaryAddValue(d, k, v); }

__attribute__((used)) static struct { const void *repl; const void *orig; } interposers[]
__attribute__((section("__DATA,__interpose"))) = {
    { (const void *)my_CFNumberCreate,      (const void *)CFNumberCreate },
    { (const void *)my_CFDictionarySetValue, (const void *)CFDictionarySetValue },
    { (const void *)my_CFDictionaryAddValue, (const void *)CFDictionaryAddValue },
    { (const void *)my_IOServiceGetMatchingService, (const void *)IOServiceGetMatchingService },
    { (const void *)my_IOServiceGetMatchingServices, (const void *)IOServiceGetMatchingServices },
    { (const void *)my_IOServiceAddMatchingNotification, (const void *)IOServiceAddMatchingNotification },
};

__attribute__((constructor)) static void init(void) {
    fprintf(stderr, "[hook] installed\n");
}

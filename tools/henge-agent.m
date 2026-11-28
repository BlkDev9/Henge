// Runs inside macOS on a Henge virtual Mac, as a LaunchAgent. It keeps the clipboard in step with the device,
// keeps the shared folder mounted, and tells the device whether macOS is taking the touch screen's contacts
// itself. It talks to host/share.c at 10.0.2.4, which only exists inside Henge.
#import <AppKit/AppKit.h>
#include <dlfcn.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#define HOST "10.0.2.4"

static int send_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w <= 0) return -1;
        c += w, n -= (size_t)w;
    }
    return 0;
}

// One request on its own connection. A plain socket: the server is ours, and URLSession refuses plain HTTP.
static NSData *request(NSString *method, NSString *path, NSData *body, int *status, unsigned long *seq) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct timeval timeout = {.tv_sec = 40};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(80)};
    inet_pton(AF_INET, HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return nil;
    }
    NSString *head = [NSString stringWithFormat:@"%@ %@ HTTP/1.1\r\nHost: " HOST "\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n", method, path,
                                                (unsigned long)body.length];
    const char *text = head.UTF8String;
    if (send_all(fd, text, strlen(text)) != 0 || (body.length && send_all(fd, body.bytes, body.length) != 0)) {
        close(fd);
        return nil;
    }
    NSMutableData *all = [NSMutableData data];
    char piece[16384];
    for (;;) {
        ssize_t got = recv(fd, piece, sizeof piece, 0);
        if (got <= 0) break;
        [all appendBytes:piece length:(NSUInteger)got];
    }
    close(fd);
    NSRange end = [all rangeOfData:[NSData dataWithBytes:"\r\n\r\n" length:4] options:0 range:NSMakeRange(0, all.length)];
    if (end.location == NSNotFound) return nil;
    NSString *headers = [[NSString alloc] initWithData:[all subdataWithRange:NSMakeRange(0, end.location)] encoding:NSUTF8StringEncoding];
    if (sscanf(headers.UTF8String, "HTTP/1.1 %d", status) != 1) return nil;
    NSRange found = [headers rangeOfString:@"X-Henge-Seq: "];
    if (found.location != NSNotFound && seq) *seq = strtoul(headers.UTF8String + NSMaxRange(found), NULL, 10);
    NSUInteger start = NSMaxRange(end);
    return [all subdataWithRange:NSMakeRange(start, all.length - start)];
}

// Whether macOS is delivering a touch screen's contacts itself: WindowServer only associates a
// digitizer with a display when its HID service carries a displayUUID, so that property is the
// answer. With it the system has the touch screen; without it nothing receives the contacts, and
// the device must use the screen's mouse face instead (the engine sends one path or the other).
//
// macOS 27's SDK no longer ships the HID event system's headers, and those functions were never in
// IOKit's public interface anyway, so they are looked up at run time. If the system does not offer
// them, nothing is reading the digitizer as far as this can tell, and the answer is the safe one:
// no native touch, so the engine keeps the screen's mouse face.
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;
typedef IOHIDEventSystemClientRef (*HIDEventSystemCreate)(CFAllocatorRef);
typedef CFArrayRef (*HIDEventSystemCopyServices)(IOHIDEventSystemClientRef);
typedef CFTypeRef (*HIDServiceCopyProperty)(IOHIDServiceClientRef, CFStringRef);

static HIDEventSystemCreate hidEventSystemCreate;
static HIDEventSystemCopyServices hidEventSystemCopyServices;
static HIDServiceCopyProperty hidServiceCopyProperty;

static void loadHIDEventSystem(void) {
    static int loaded;
    if (loaded) return;
    loaded = 1;
    void *iokit = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!iokit) return;
    hidEventSystemCreate = (HIDEventSystemCreate)dlsym(iokit, "IOHIDEventSystemClientCreate");
    hidEventSystemCopyServices = (HIDEventSystemCopyServices)dlsym(iokit, "IOHIDEventSystemClientCopyServices");
    hidServiceCopyProperty = (HIDServiceCopyProperty)dlsym(iokit, "IOHIDServiceClientCopyProperty");
}

static BOOL serviceNumberIs(IOHIDServiceClientRef service, CFStringRef key, long want) {
    CFTypeRef value = hidServiceCopyProperty(service, key);
    if (!value) return NO;
    long n = -1;
    BOOL is = CFGetTypeID(value) == CFNumberGetTypeID() &&
              CFNumberGetValue((CFNumberRef)value, kCFNumberLongType, &n) && n == want;
    CFRelease(value);
    return is;
}

static int nativeTouch(void) {
    loadHIDEventSystem();
    if (!hidEventSystemCreate || !hidEventSystemCopyServices || !hidServiceCopyProperty) return 0;
    int native = 0;
    IOHIDEventSystemClientRef system = hidEventSystemCreate(kCFAllocatorDefault);
    if (!system) return 0;
    CFArrayRef services = hidEventSystemCopyServices(system);
    for (CFIndex i = 0; services && i < CFArrayGetCount(services) && !native; i++) {
        IOHIDServiceClientRef service = (IOHIDServiceClientRef)CFArrayGetValueAtIndex(services, i);
        if (!serviceNumberIs(service, CFSTR("PrimaryUsagePage"), 0x0d) ||
            !serviceNumberIs(service, CFSTR("PrimaryUsage"), 0x04))
            continue;
        CFTypeRef uuid = hidServiceCopyProperty(service, CFSTR("displayUUID"));
        native = uuid != NULL;
        if (uuid) CFRelease(uuid);
    }
    if (services) CFRelease(services);
    CFRelease(system);
    return native;
}

// Which path carries the touch screen, when it changes (/.henge/touch, host/share.c).
static void reportTouch(void) {
    static int told = -1;
    int native = nativeTouch();
    if (native == told) return;
    int status = 0;
    NSString *text = [NSString stringWithFormat:@"%d", native];
    request(@"PUT", @"/.henge/touch", [text dataUsingEncoding:NSUTF8StringEncoding], &status, NULL);
    if (status == 204) told = native;
}

static NSInteger lastChange;

// The device's clipboard, as it changes. The server holds each request until there is something new.
static void followDevice(void) {
    unsigned long seq = 0;
    for (BOOL first = YES;; first = NO) {
        int status = 0;
        unsigned long now = seq;
        NSData *body = request(@"GET", [NSString stringWithFormat:@"/.henge/clipboard?since=%lu", first ? ULONG_MAX >> 1 : seq], nil, &status, &now);
        if (!body) {
            sleep(5);
            continue;
        }
        BOOL news = !first && status == 200 && now != seq;
        seq = now; // what the device had before this helper started isn't news
        if (!news) continue;
        NSString *text = [[NSString alloc] initWithData:body encoding:NSUTF8StringEncoding];
        if (!text) continue;
        dispatch_async(dispatch_get_main_queue(), ^{
            NSPasteboard *board = NSPasteboard.generalPasteboard;
            [board clearContents];
            [board setString:text forType:NSPasteboardTypeString];
            lastChange = board.changeCount;
        });
    }
}

// The Mac's clipboard goes to the device, unless the app that copied it marked it as secret.
static void checkClipboard(void) {
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    if (board.changeCount == lastChange) return;
    lastChange = board.changeCount;
    if ([board.types containsObject:@"org.nspasteboard.ConcealedType"]) return;
    NSString *text = [board stringForType:NSPasteboardTypeString];
    NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding];
    if (!data.length) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        request(@"PUT", @"/.henge/clipboard", data, &status, NULL);
    });
}

static NSString *mountPoint(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Henge"]; }

// The shared folder, at ~/Henge. mount_webdav needs an empty folder it owns, and is a no-op failure if it is mounted.
static void keepMounted(void) {
    NSString *point = mountPoint();
    [NSFileManager.defaultManager createDirectoryAtPath:point withIntermediateDirectories:YES attributes:nil error:NULL];
    struct stat folder, parent;
    if (stat(point.fileSystemRepresentation, &folder) != 0 || stat(NSHomeDirectory().fileSystemRepresentation, &parent) != 0) return;
    if (folder.st_dev != parent.st_dev) return; // already something else's volume: mounted
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/sbin/mount_webdav"];
    task.arguments = @[ @"-S", @"-v", @"Henge", @"http://" HOST "/", point ];
    task.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    [task launchAndReturnError:NULL];
}

int main(void) {
    @autoreleasepool {
        lastChange = NSPasteboard.generalPasteboard.changeCount;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ followDevice(); });
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            for (;;) {
                reportTouch();
                sleep(10);
            }
        });
        keepMounted();
        [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) { (void)timer; checkClipboard(); }];
        [NSTimer scheduledTimerWithTimeInterval:30 repeats:YES block:^(NSTimer *timer) { (void)timer; keepMounted(); }];
        [NSRunLoop.mainRunLoop run];
    }
    return 0;
}

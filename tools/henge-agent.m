// Runs inside macOS on a Henge virtual Mac, as an invisible app (LSUIElement) that opens at
// login from its login item. It keeps the clipboard in step with the device, keeps the shared
// folder mounted, and reports the Mac's keyboard layout to the device. It talks to host/share.c
// at 10.0.2.4, which only exists inside Henge.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <IOSurface/IOSurface.h>
#import <ServiceManagement/ServiceManagement.h>
#include <dlfcn.h>
#if __has_include(<InputMethodKit/InputMethodKit.h>)
#import <InputMethodKit/InputMethodKit.h>
#define HENGE_INPUT 1
#endif
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <signal.h>
#include <stdatomic.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/file.h>
#include <mach/mach.h>
#include <servers/bootstrap.h>
#include <sys/sysctl.h>

#define HOST "10.0.2.4"

// The helper's interface version, sent as X-Henge-Agent on every request, so Henge can tell an
// older Guest Tools from the current one (host/share.c, Sharing.touchBarHelperVersion). 1 was
// the first to report one, and streams the Mac's Touch Bar when the device asks for it; 2 also
// sends every line it logs to Henge (hengeReport), which is where a Touch Bar that does not
// appear says why; 3 starts the Touch Bar server itself, whose DFR wake is dead on macOS 27;
// 4 leaves the DFR simulator alone on macOS 26 and later, where the emulated USB panel is the
// display and the simulator calls can wedge the Touch Bar server for minutes; 5 asks only the
// second generation, woken first, and never the first generation's stream.
#define HENGE_AGENT_VERSION 5

// Lines the set up command can show. NSLog goes to the unified log, which nobody reads first and
// which only keeps the session; the same lines are appended to helper.log in
// ~/Library/Application Support/Henge (cut when it passes 256 KB), and the set up command
// prints its tail when the touch companion is missing. Why a companion never started exists
// nowhere else.
static NSString *helperDirectory;

// macOS opens this at login from its login item, before the desktop is up, and AppKit, the
// pasteboard and mount_webdav all need the session's window server. This used to be a shell's job: the login
// item ran start-helper.sh, which slept until the Dock was there and then started the helper in
// a loop -- and that left the login item listed as "sh" in General > Login Items instead of
// Henge. The helper waits for itself now, so the item can be the helper. The session dictionary
// exists once there is a window server session for this user; login-done says the desktop is up.
#define HENGE_SESSION_WAIT 20
static void hengeLog(NSString *format, ...);
static void hengeReport(NSString *message);
static void waitForSession(void) {
    for (int second = 0; second < HENGE_SESSION_WAIT; second++) {
        CFDictionaryRef copied = CGSessionCopyCurrentDictionary();
        if (copied) {
            NSDictionary *session = CFBridgingRelease(copied);
            BOOL ready = [session[@"kCGSSessionOnConsoleKey"] boolValue] ||
                         [session[@"kCGSessionLoginDoneKey"] boolValue];
            if (ready) return;
        }
        sleep(1);
    }
    hengeLog(@"no desktop session after %d s; going on anyway", HENGE_SESSION_WAIT);
}

static void hengeLog(NSString *format, ...) {
    va_list args;
    va_start(args, format);
    NSString *message = [[NSString alloc] initWithFormat:format arguments:args];
    va_end(args);
    NSLog(@"Henge sharing: %@", message);
    hengeReport(message);
    if (!helperDirectory) return;
    NSFileManager *files = NSFileManager.defaultManager;
    NSString *path = [helperDirectory stringByAppendingPathComponent:@"helper.log"];
    if ([[files attributesOfItemAtPath:path error:NULL][NSFileSize] unsignedLongLongValue] > 256 * 1024)
        [files removeItemAtPath:path error:NULL];
    if (![files fileExistsAtPath:path]) [files createFileAtPath:path contents:nil attributes:nil];
    NSFileHandle *file = [NSFileHandle fileHandleForWritingAtPath:path];
    if (!file) return;
    NSDateFormatter *clock = [NSDateFormatter new];
    clock.dateFormat = @"HH:mm:ss";
    NSString *line = [NSString stringWithFormat:@"%@ %@\n", [clock stringFromDate:NSDate.date], message];
    @try {
        [file seekToEndOfFile];
        [file writeData:[line dataUsingEncoding:NSUTF8StringEncoding]];
    } @catch (NSException *exception) { (void)exception; }
    [file closeFile];
}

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
    static _Atomic int lastConnectionError;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    struct timeval timeout = {.tv_sec = [path hasPrefix:@"/.henge/native-touch"] || [path isEqualToString:@"/.henge/log"] ? 1 : 40};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(80)};
    inet_pton(AF_INET, HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        int error = errno;
        if (atomic_exchange(&lastConnectionError, error) != error)
            NSLog(@"Henge sharing connection failed: %d (%s)", error, strerror(error));
        close(fd);
        return nil;
    }
    atomic_store(&lastConnectionError, 0);
    NSString *head = [NSString stringWithFormat:@"%@ %@ HTTP/1.1\r\nHost: " HOST "\r\nX-Henge-Agent: %d\r\nContent-Length: %lu\r\nConnection: close\r\n\r\n", method, path,
                                                HENGE_AGENT_VERSION, (unsigned long)body.length];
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

// Every line this helper logs goes to Henge too: henge.log on the device is the file that gets
// shared first, and the helper's own helper.log is on the Mac, out of the device's reach. So
// what the helper says about a thing that failed -- the Touch Bar stream it could not make, the
// input method it could not select -- is in the same log as the app's own lines (host/share.c
// PUT /.henge/log). Sent off the caller's thread: a log line must never wait on the host, and
// the main thread writes some of them.
static void hengeReport(NSString *message) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("henge.report", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(queue, ^{
        int status = 0;
        request(@"PUT", @"/.henge/log", [message dataUsingEncoding:NSUTF8StringEncoding], &status, NULL);
    });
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

// The device translates what it types through a layout, and the guest reads the HID codes
// through its own input source: the two have to agree, or every symbol lands wrong. So the
// helper reports the source it finds — at startup, and whenever it changes — and the device
// matches its Automatic layout to it. The current source is the selected keyboard input
// source's id (com.apple.keylayout.US, .German, .AZERTY, …); TISCopyCurrentKeyboardLayoutInputSource
// is the keyboard-only view of the same selection.
static NSString *lastKeyboardSource;

static void reportKeyboardLayout(void) {
    TISInputSourceRef source = TISCopyCurrentKeyboardLayoutInputSource();
    if (!source) return;
    NSString *id = (__bridge_transfer NSString *)TISGetInputSourceProperty(source, kTISPropertyInputSourceID);
    CFRelease(source);
    /* Henge Input, the input method this helper installs, sits in front of the layout: reporting
       it would leave the device with no layout to match, and every symbol would land as US. */
    if (!id.length || [id hasPrefix:@"dev.henge."] || [id isEqualToString:lastKeyboardSource]) return;
    lastKeyboardSource = [id copy];
    hengeLog(@"input source is %@", id);
    NSData *data = [id dataUsingEncoding:NSUTF8StringEncoding];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        request(@"PUT", @"/.henge/keyboard", data, &status, NULL);
    });
}

static void keyboardSourceChanged(CFNotificationCenterRef center, void *observer, CFStringRef name, const void *object, CFDictionaryRef userInfo) {
    (void)center; (void)observer; (void)name; (void)object; (void)userInfo;
    reportKeyboardLayout();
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

// The companion shares this helper's existing private connection. Keep its
// protocol bounded and forward only touch endpoints; it never needs its own
// network access, listening socket, or restricted HID entitlement.
static NSTask *launchTouchCompanion(NSString *companion) {
    NSTask *touch = [NSTask new];
    NSPipe *commands = [NSPipe pipe], *replies = [NSPipe pipe];
    touch.executableURL = [NSURL fileURLWithPath:companion];
    touch.arguments = @[[NSString stringWithFormat:@"%d", getpid()], @"--stdio"];
    touch.standardInput = replies;
    touch.standardOutput = commands;
    NSError *error = nil;
    if (![touch launchAndReturnError:&error]) {
        hengeLog(@"touch companion did not launch: %@", error.localizedDescription ?: @"no error given");
        return nil;
    }
    [commands.fileHandleForWriting closeAndReturnError:NULL];
    [replies.fileHandleForReading closeAndReturnError:NULL];
    NSLock *outputLock = [NSLock new];
    NSFileHandle *input = commands.fileHandleForReading, *output = replies.fileHandleForWriting;
    [NSThread detachNewThreadWithBlock:^{
        NSMutableData *buffer = [NSMutableData data];
        NSData *newline = [NSData dataWithBytes:"\n" length:1];
        for (;;) { @autoreleasepool {
            NSData *chunk = input.availableData;
            if (!chunk.length) break;
            [buffer appendData:chunk];
            if (buffer.length > 16384) { [touch terminate]; break; }
            for (;;) {
                NSRange end = [buffer rangeOfData:newline options:0 range:NSMakeRange(0, buffer.length)];
                if (end.location == NSNotFound) break;
                NSData *line = [buffer subdataWithRange:NSMakeRange(0, end.location)];
                [buffer replaceBytesInRange:NSMakeRange(0, NSMaxRange(end)) withBytes:NULL length:0];
                id decoded = [NSJSONSerialization JSONObjectWithData:line options:0 error:NULL];
                if (![decoded isKindOfClass:NSDictionary.class]) continue;
                NSDictionary *message = decoded;
                NSNumber *identifier = message[@"id"];
                NSString *method = message[@"method"], *path = message[@"path"];
                NSString *encodedBody = message[@"body"];
                if (![identifier isKindOfClass:NSNumber.class]) continue;
                BOOL valid = [message[@"version"] isEqual:@1] &&
                    ([method isEqual:@"GET"] || [method isEqual:@"PUT"]) &&
                    ([path isEqual:@"/.henge/native-touch"] || [path isEqual:@"/.henge/native-touch-usb"] ||
                     [path isEqual:@"/.henge/native-touch-usb/report"]) &&
                    (!encodedBody || ([encodedBody isKindOfClass:NSString.class] && encodedBody.length <= 128));
                NSData *body = valid && encodedBody ? [[NSData alloc] initWithBase64EncodedString:encodedBody options:0] : nil;
                valid = valid && (!encodedBody || body) && body.length <= 64;
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
                    int status = valid ? 0 : 400;
                    NSData *data = valid ? request(method, path, body, &status, NULL) : nil;
                    NSDictionary *response = @{@"version":@1, @"id":identifier, @"status":@(status),
                        @"body":[(data ?: [NSData data]) base64EncodedStringWithOptions:0]};
                    NSMutableData *encoded = [[NSJSONSerialization dataWithJSONObject:response options:0 error:NULL] mutableCopy];
                    [encoded appendData:newline];
                    [outputLock lock];
                    @try { [output writeData:encoded]; } @catch (NSException *exception) { (void)exception; }
                    [outputLock unlock];
                }});
            }
        }}
        [outputLock lock];
        [output closeAndReturnError:NULL];
        [outputLock unlock];
    }];
    return touch;
}

// The companion owns its own connection to Henge, so a companion that exits is the only
// thing this helper has to notice: when it goes away (a guest reboot, a controller reset,
// a crash) the helper starts it again. It also keeps looking for the companion rather than
// only at startup: a helper that was already running when an update installed the bundle
// never launched it, which is why running the set up command again changed nothing and
// loading the job by hand was the only way out. Say so once, instead of giving up.
static void superviseTouchCompanion(NSString *companion, NSString *directory) {
    BOOL saidMissing = NO;
    for (unsigned delay = 1;;) {
        if (![NSFileManager.defaultManager isExecutableFileAtPath:companion]) {
            if (!saidMissing) { hengeLog(@"no touch companion next to %@", directory); saidMissing = YES; }
            sleep(delay);
            if (delay < 30) delay *= 2;
            continue;
        }
        saidMissing = NO;
        NSTimeInterval started = NSDate.date.timeIntervalSinceReferenceDate;
        NSTask *touch = launchTouchCompanion(companion);
        if (touch) {
            [touch waitUntilExit];
            NSTimeInterval ran = NSDate.date.timeIntervalSinceReferenceDate - started;
            /* A companion macOS killed and one that crashed look the same without this: a
               signal is the system refusing or reclaiming it (9), an exit status is the
               companion's own. A companion that "never starts" is almost always a signal. */
            hengeLog(@"touch companion ran %.0f s, %@; starting it again in %u s", ran,
                     touch.terminationReason == NSTaskTerminationReasonUncaughtSignal
                         ? [NSString stringWithFormat:@"killed by signal %d", touch.terminationStatus]
                         : [NSString stringWithFormat:@"exit status %d", touch.terminationStatus],
                     delay);
            if (ran > 60) delay = 1; // it worked for a while: a stop now is not a crash loop
        }
        sleep(delay);
        if (delay < 30) delay *= 2;
    }
}

/* macOS activates an input method for a client app when a window opens or the app comes to the
   front, and that activation is not the same as a text field taking the text: it arrives with no
   text field focused. A view that really takes text answers the client's caret query with a
   line-height rectangle, while views that only type-to-select (Finder's desktop and file lists)
   ask for the floating input window instead. The controller therefore asks the client for its
   caret once activateServer: has returned (the client is blocked while it runs), and reports
   focus only for a real text field; a light check while the app stays active follows focus into
   and out of fields inside one app too. Nothing else on the Mac may learn this without
   Accessibility permission, which a background helper cannot be given by itself. So the same
   binary is installed twice: as the sharing helper above, and as Henge Input, an input method in
   ~/Library/Input Methods. In that bundle it reports the focus changes to Henge, which opens its
   on-screen keyboard, and passes every key on untouched. It only reports while it is the Mac's
   input source, and secure fields never reach it. */
#ifdef HENGE_INPUT
/* The bundle id must contain "inputmethod" or the input-source picker filters it out silently;
   the connection name must be "<bundle id>_Connection" or imklaunchagent refuses to start it. */
#define HENGE_INPUT_BUNDLE @"dev.henge.inputmethod"
#define HENGE_INPUT_MODE @"dev.henge.inputmethod.Latin"
#define HENGE_INPUT_CONNECTION @"dev.henge.inputmethod_Connection"

static _Atomic int focusReported = -1;
static void reportKeyboardFocus(BOOL focused) {
    int now = focused ? 1 : 0;
    if (atomic_exchange(&focusReported, now) == now) return; /* reported once, not every activation */
    NSData *data = [focused ? @"1" : @"0" dataUsingEncoding:NSUTF8StringEncoding];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        request(@"PUT", @"/.henge/focus", data, &status, NULL);
        // The log's line when the report does not arrive, so a keyboard that never comes has a
        // place to look: the report reached Henge (204), or it did not.
        if (status != 204)
            hengeLog(@"input method: the focus report %@ did not reach Henge (status %d)", focused ? @"1" : @"0", status);
    });
}

/* The two client queries that tell a text field from a window that merely opened. The client is
   the app's IMKTextInput proxy; validAttributesForMarkedText is the NSTextInputClient method, and
   attributesForCharacterIndex:lineHeightRectangle: is the IMKTextInput call that answers the
   caret's screen rectangle. Both are declared here so the proxy does not depend on private
   headers. */
@protocol HengeCaretClient <NSObject>
- (NSArray *)validAttributesForMarkedText;
- (NSRange)selectedRange;
- (NSDictionary *)attributesForCharacterIndex:(NSInteger)index lineHeightRectangle:(NSRect *)lineHeightRect;
@end

static BOOL clientHasTextField(id client) {
    if (!client) return NO;
    id<HengeCaretClient> text = (id<HengeCaretClient>)client;
    NSRect caret = NSZeroRect;
    BOOL floating = NO;
    /* Apps are free to misbehave on these calls, and an exception thrown through the client proxy
       must not take the input method down. */
    @try {
        /* Finder's desktop and file lists answer a caret and a selection for type-to-select; they
           ask for the floating input window, which a real text field does not. */
        NSArray *attributes = [text validAttributesForMarkedText];
        floating = [attributes containsObject:@"__NSUsesFloatingInputWindow"];
        if (!floating) {
            NSRange selected = [text selectedRange];
            NSInteger index = selected.location == NSNotFound ? 0 : (NSInteger)selected.location;
            [text attributesForCharacterIndex:index lineHeightRectangle:&caret];
        }
    } @catch (NSException *exception) {
        (void)exception;
        return NO;
    }
    if (floating) return NO;
    /* A view that cannot place a character answers an empty rect at the screen origin. */
    if (caret.size.width == 0 && caret.size.height == 0) return NO;
    if (caret.origin.x == 0 && caret.origin.y == 0) return NO;
    return YES;
}

@interface HengeInputController : IMKInputController {
@public
    BOOL _hengeActive;
    NSUInteger _hengeCheck;
    NSTimer *_hengeTimer;
}
@end
/* The controller whose app currently owns the text input: IMK may activate the next client before
   deactivating the last one when apps switch, and the old client's deactivate must not erase the
   focus the new one just reported. Main thread only, like every IMK callback. */
static __weak HengeInputController *activeInputController;

@implementation HengeInputController
- (void)stopFocusChecks {
    _hengeCheck++;
    [_hengeTimer invalidate];
    _hengeTimer = nil;
}
- (void)checkFocus {
    if (!_hengeActive || activeInputController != self) return;
    reportKeyboardFocus(clientHasTextField([self client]));
}
- (void)activateServer:(id)sender {
    [super activateServer:sender];
    [self stopFocusChecks];
    _hengeActive = YES;
    activeInputController = self;
    NSUInteger check = _hengeCheck;
    __weak HengeInputController *weak = self;
    /* The client cannot be messaged until activateServer: returns, and the window's focus may
       settle a frame later: look once after a short wait, then keep watching while active. */
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(0.15 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
        HengeInputController *strong = weak;
        if (!strong || !strong->_hengeActive || strong->_hengeCheck != check || activeInputController != strong) return;
        [strong checkFocus];
    });
    _hengeTimer = [NSTimer scheduledTimerWithTimeInterval:0.6 repeats:YES block:^(NSTimer *timer) {
        HengeInputController *strong = weak;
        if (!strong || !strong->_hengeActive) { [timer invalidate]; return; }
        if (activeInputController != strong) return;
        [strong checkFocus];
    }];
}
- (void)deactivateServer:(id)sender {
    [super deactivateServer:sender];
    [self stopFocusChecks];
    _hengeActive = NO;
    if (activeInputController == self) {
        activeInputController = nil;
        reportKeyboardFocus(NO);
    }
}
- (void)inputControllerWillClose {
    [self stopFocusChecks];
    _hengeActive = NO;
    if (activeInputController == self) {
        activeInputController = nil;
        reportKeyboardFocus(NO);
    }
    [super inputControllerWillClose];
}
- (void)dealloc {
    [_hengeTimer invalidate];
}
/* Every key goes to the app: this input method watches focus, it does not change what is typed.
   Returning NO leaves the event to the field, as if the input method were not there. */
- (BOOL)handleEvent:(NSEvent *)event client:(id)sender {
    (void)event;
    (void)sender;
    return NO;
}
@end

/* Where macOS keeps the third-party entries of the enabled input source list: com.apple.inputsources
   on macOS 14 and later (AppleEnabledThirdPartyInputSources), and the legacy HIToolbox list on
   earlier systems. An input method that is installed but missing from this list reads as disabled
   and TISSelectInputSource answers paramErr (-50): that was why Henge Input only worked after
   being picked in the input menu by hand. TISEnableInputSource returns noErr on macOS 26/27 but
   does not save the list, so the parent ("Keyboard Input Method") and its mode are written here,
   parent first, keeping every entry already present. */
static BOOL inputSourcesInThirdPartyList(void) {
    if (@available(macOS 14.0, *)) return YES;
    return NO;
}

static NSArray *hengeInputEnabledEntries(void) {
    return @[
        @{@"Bundle ID": HENGE_INPUT_BUNDLE, @"InputSourceKind": @"Keyboard Input Method"},
        @{@"Bundle ID": HENGE_INPUT_BUNDLE, @"Input Mode": HENGE_INPUT_MODE, @"InputSourceKind": @"Input Mode"},
    ];
}

static BOOL rowsContainEntry(NSArray *rows, NSDictionary *want) {
    for (id row in rows) {
        if (![row isKindOfClass:NSDictionary.class]) continue;
        NSDictionary *entry = row;
        BOOL match = YES;
        for (NSString *key in want) {
            if (![entry[key] isEqual:want[key]]) { match = NO; break; }
        }
        if (match) return YES;
    }
    return NO;
}

static BOOL ensureHengeInputRows(void) {
    BOOL thirdParty = inputSourcesInThirdPartyList();
    NSString *domain = thirdParty ? @"com.apple.inputsources" : @"com.apple.HIToolbox";
    NSString *key = thirdParty ? @"AppleEnabledThirdPartyInputSources" : @"AppleEnabledInputSources";
    CFStringRef cfDomain = (__bridge CFStringRef)domain, cfKey = (__bridge CFStringRef)key;
    NSMutableArray *enabled = [NSMutableArray array];
    id stored = CFBridgingRelease(CFPreferencesCopyValue(cfKey, cfDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost));
    if ([stored isKindOfClass:NSArray.class]) [enabled addObjectsFromArray:stored];
    BOOL added = NO;
    for (NSDictionary *entry in hengeInputEnabledEntries()) {
        if (rowsContainEntry(enabled, entry)) continue;
        [enabled addObject:entry];
        added = YES;
    }
    if (!added) return NO;
    CFPreferencesSetValue(cfKey, (__bridge CFPropertyListRef)enabled, cfDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    if (!CFPreferencesSynchronize(cfDomain, kCFPreferencesCurrentUser, kCFPreferencesAnyHost)) {
        static BOOL said;
        if (!said) {
            said = YES;
            hengeLog(@"input method: could not save the enabled input source list");
        }
    }
    return YES;
}

static BOOL hengeInputRowsPresent(void) {
    BOOL thirdParty = inputSourcesInThirdPartyList();
    NSString *domain = thirdParty ? @"com.apple.inputsources" : @"com.apple.HIToolbox";
    NSString *key = thirdParty ? @"AppleEnabledThirdPartyInputSources" : @"AppleEnabledInputSources";
    id stored = CFBridgingRelease(CFPreferencesCopyValue((__bridge CFStringRef)key, (__bridge CFStringRef)domain,
                                                         kCFPreferencesCurrentUser, kCFPreferencesAnyHost));
    if (![stored isKindOfClass:NSArray.class]) return NO;
    NSArray *entries = hengeInputEnabledEntries();
    return rowsContainEntry(stored, entries[1]);
}

static void notifyEnabledInputSourcesChanged(void) {
    CFNotificationCenterPostNotification(CFNotificationCenterGetDistributedCenter(),
                                         kTISNotifyEnabledKeyboardInputSourcesChanged, NULL, NULL, true);
}

/* The input menu draws what TextInputMenuAgent read at its start; a restart makes it read the
   list again after the rows were written, without waiting for the next login. */
static void restartTextInputMenuAgent(void) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/killall"];
    task.arguments = @[ @"TextInputMenuAgent" ];
    task.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    [task launchAndReturnError:NULL];
}

static BOOL inputSourceBool(TISInputSourceRef source, CFStringRef key) {
    CFTypeRef value = (CFTypeRef)TISGetInputSourceProperty(source, key);
    return value && CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)value);
}

static NSString *inputSourceString(TISInputSourceRef source, CFStringRef key) {
    CFTypeRef value = (CFTypeRef)TISGetInputSourceProperty(source, key);
    return value && CFGetTypeID(value) == CFStringGetTypeID() ? (__bridge NSString *)value : nil;
}

typedef struct {
    BOOL found;
    BOOL parentEnabled;
    BOOL modeEnabled;
    BOOL selected;
    BOOL rows;
    OSStatus selectStatus;
} HengeInputProbe;

/* Finds Henge Input among every installed source, optionally enables the parent and mode, and
   optionally selects the mode. The TISInputSourceRefs belong to the array this function holds,
   so everything is done before it returns. Returns selected (or enabled when select is NO). */
static BOOL syncHengeInput(BOOL enable, BOOL select, HengeInputProbe *out) {
    HengeInputProbe probe = {0};
    NSDictionary *wanted = @{(__bridge NSString *)kTISPropertyBundleID: HENGE_INPUT_BUNDLE};
    NSArray *family = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)wanted, true));
    TISInputSourceRef parent = NULL, mode = NULL;
    for (id item in family) {
        TISInputSourceRef source = (__bridge TISInputSourceRef)item;
        NSString *identifier = inputSourceString(source, kTISPropertyInputSourceID);
        if ([identifier isEqualToString:HENGE_INPUT_MODE]) mode = source;
        else if ([identifier isEqualToString:HENGE_INPUT_BUNDLE]) parent = source;
    }
    probe.found = mode != NULL;
    if (mode) {
        probe.parentEnabled = parent && inputSourceBool(parent, kTISPropertyInputSourceIsEnabled);
        probe.modeEnabled = inputSourceBool(mode, kTISPropertyInputSourceIsEnabled);
        if (enable) {
            if (parent && !probe.parentEnabled) TISEnableInputSource(parent);
            if (!probe.modeEnabled) TISEnableInputSource(mode);
            probe.parentEnabled = parent && inputSourceBool(parent, kTISPropertyInputSourceIsEnabled);
            probe.modeEnabled = inputSourceBool(mode, kTISPropertyInputSourceIsEnabled);
        }
        if (select) {
            if (probe.modeEnabled) {
                probe.selectStatus = TISSelectInputSource(mode);
                probe.selected = probe.selectStatus == noErr;
            } else {
                probe.selectStatus = paramErr;
            }
        }
    }
    probe.rows = hengeInputRowsPresent();
    if (out) *out = probe;
    return select ? probe.selected : probe.modeEnabled;
}

static BOOL registerHengeInputBundle(void) {
    NSURL *url = NSBundle.mainBundle.bundleURL;
    return url && (TISRegisterInputSource((__bridge CFURLRef)url) == noErr);
}

static int runInputMethod(void) {
    /* One input method per Mac: the installer runs it from a LaunchAgent so its IMK service is
       there even when imklaunchagent refuses an ad-hoc signed bundle, and a copy the system
       starts on demand has nothing to add. */
    int lock = open([[helperDirectory stringByAppendingPathComponent:@"henge-input.lock"] fileSystemRepresentation],
                    O_CREAT | O_RDWR, 0644);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) return 0;
    static IMKServer *server;
    server = [[IMKServer alloc] initWithName:HENGE_INPUT_CONNECTION bundleIdentifier:NSBundle.mainBundle.bundleIdentifier];
    if (!server) {
        hengeLog(@"input method: could not start the input method server");
        return 1;
    }
    /* The retries sit on a utility thread, but every attempt's TIS work is marshalled onto the
       main one (which NSApp run is serving): from any other thread the calls fail (-50). Each
       attempt first makes sure the enabled list has Henge Input (the list can be dropped when
       the bundle is replaced), notifies the input system and restarts the menu agent once if it
       had to write it, then registers the bundle if the input source list does not show it yet,
       enables parent and mode once and selects the mode. The app's end is logged and stops the
       retries: when NSApp run returns the IMK service is gone, and a dispatch_sync onto a main
       queue nobody serves would hang the loop silently. */
    static _Atomic int selectAttempts;
    static _Atomic BOOL appFinished;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        __block BOOL wrote = NO, enableCalled = NO, refreshed = NO;
        __block HengeInputProbe probe = {0};
        for (int attempt = 0; attempt < 15; attempt++) {
            if (atomic_load(&appFinished)) return;
            atomic_store(&selectAttempts, attempt + 1);
            __block BOOL selected = NO;
            dispatch_sync(dispatch_get_main_queue(), ^{
                if (!probe.found) registerHengeInputBundle();
                if (!wrote || !probe.rows) {
                    if (ensureHengeInputRows()) {
                        wrote = YES;
                        hengeLog(@"input method: Henge Input added to the enabled input sources list");
                        notifyEnabledInputSourcesChanged();
                        if (!refreshed) { refreshed = YES; restartTextInputMenuAgent(); }
                    }
                }
                BOOL enable = !enableCalled;
                selected = syncHengeInput(enable, YES, &probe);
                if (enable && probe.found) enableCalled = YES;
            });
            if (selected) {
                hengeLog(@"input method: Henge Input is the current input source");
                return;
            }
            sleep(2);
        }
        hengeLog(@"input method: could not select Henge Input (%d), found=%d, parent=%d, mode=%d, list=%d",
                 (int)probe.selectStatus, probe.found, probe.parentEnabled, probe.modeEnabled, probe.rows);
    });
    [NSApplication sharedApplication];
    [NSApp run];
    atomic_store(&appFinished, 1);
    hengeLog(@"input method: the input method's app finished after %d attempt(s)", atomic_load(&selectAttempts));
    return 0;
}

/* `Henge Input.app/Contents/MacOS/henge-input --enable`, run by the set up command. macOS only
   offers an input method once it is registered with the input source list, enabled, and selected:
   without the last step the Mac keeps typing through its own layout, and no focus ever arrives.
   The enabled list rows are written here as well as by the login agent, and the bundle is
   registered again until the input source list carries it: replacing the bundle makes macOS
   rebuild that list, and a registration that lands before the rebuild settles is lost. The TIS
   calls run on the main thread directly (the process starts on it), so no app run loop is needed
   and the command cannot hang here. */
static int enableInputMethod(void) {
    CFURLRef url = CFURLCreateWithFileSystemPath(NULL, (__bridge CFStringRef)NSBundle.mainBundle.bundlePath,
                                                 kCFURLPOSIXPathStyle, true);
    if (!url) return 1;
    [NSApplication sharedApplication];
    OSStatus registered = TISRegisterInputSource(url);
    if (ensureHengeInputRows()) {
        hengeLog(@"input method: Henge Input added to the enabled input sources list");
        notifyEnabledInputSourcesChanged();
        restartTextInputMenuAgent();
    }
    HengeInputProbe probe = {0};
    BOOL enableCalled = NO;
    for (int attempt = 0; attempt < 5; attempt++) {
        BOOL enable = !enableCalled;
        BOOL selected = syncHengeInput(enable, YES, &probe);
        if (enable && probe.found) enableCalled = YES;
        if (selected) break;
        if (!probe.found) registered = TISRegisterInputSource(url);
        sleep(1);
    }
    CFRelease(url);
    if (probe.selected) hengeLog(@"input method (enable): Henge Input is the current input source");
    else hengeLog(@"input method (enable): could not select Henge Input (%d), found=%d, parent=%d, mode=%d, list=%d",
                  (int)probe.selectStatus, probe.found, probe.parentEnabled, probe.modeEnabled, probe.rows);
    if (registered != noErr) fprintf(stderr, "Henge Input did not register (%d).\n", (int)registered);
    return registered == noErr ? 0 : 1;
}
#endif

// ---- The Touch Bar ----
//
// While the device's Settings › Keyboard asks for it, the Mac's own Touch Bar is streamed to
// the device: the system keeps a simulated DFR display — the Touch Bar Xcode's window shows,
// drawn with the Control Strip and the focused app's items — that any process can turn on and
// read through two private interfaces. The second generation (DFRFoundation's simulator:
// DFRTouchBarSimulatorCreate, DFRTouchBarSimulatorGetTouchBar and
// DFRTouchBarCreateDisplayStream) is what the system's own Touch Bar window is made of on
// macOS 11 and later (and the one macOS 27's Touch Bar settings belong to). The first
// generation (DFRFoundation's global DFRSetStatus and SkyLight's SLSDFRDisplayStreamCreate) is
// all an older macOS offers. What the system draws is the real Touch Bar, so every Mac model
// has one, hardware or not. Its frames go to the device as JPEG and the device's touches come
// back as the DFR's own mouse events.

typedef CGSize (*HGTouchBarSizeFn)(void);
typedef void (*HGTouchBarSetStatusFn)(int);
typedef int (*HGTouchBarStatusFn)(void);
typedef void (*HGTouchBarPostEventFn)(NSEventType, CGPoint);
typedef CGDisplayStreamRef (*HGTouchBarStreamFn)(int, dispatch_queue_t, CGDisplayStreamFrameAvailableHandler);
typedef void *(*HGTouchBarSimCreateFn)(int, id, int);
typedef void *(*HGTouchBarSimGetTouchBarFn)(void *);
typedef CGDisplayStreamRef (*HGTouchBarSimStreamFn)(void *, int, dispatch_queue_t, CGDisplayStreamFrameAvailableHandler);
typedef void (*HGTouchBarSimPostEventFn)(void *, NSEventType, CGPoint);
typedef void (*HGTouchBarSimInvalidateFn)(void *);

static HGTouchBarSizeFn tbSize;
static HGTouchBarStatusFn tbStatus;
static HGTouchBarSetStatusFn tbSetStatus;
static HGTouchBarPostEventFn tbPostEvent;
static HGTouchBarStreamFn tbStreamCreate;
static HGTouchBarSimCreateFn tbSimCreate;
static HGTouchBarSimGetTouchBarFn tbSimGetTouchBar;
static HGTouchBarSimStreamFn tbSimStreamCreate;
static HGTouchBarSimPostEventFn tbSimPostEvent;
static HGTouchBarSimInvalidateFn tbSimInvalidate;
static int tbLoaded, tbUsable;
static CGDisplayStreamRef tbStream;
static void *tbSimulator; /* the second generation's simulator, or NULL on the first */
static int tbInitialStatus;
static double tbLastFrame;
static unsigned tbStarts; /* counts touchBarStart()s, so an old wait cannot touch a new stream */

/* The Touch Bar server's spawn, declared here for touchBarStart and defined below touchBarStop. */
static dispatch_source_t tbServerTimer;
static int tbServerPoked, tbServerLookedUp, tbServerSeen = -1;
static void startTouchBarServerPoke(void);

/* Looks for both generations' symbols in both private frameworks (the second generation's are
   DFRFoundation's, the first generation's stream SkyLight's), once. Either generation is
   enough: the second is used when all of its calls are there, the first otherwise. */
static int loadTouchBar(void) {
    if (!tbLoaded) {
        tbLoaded = 1;
        void *sl = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_NOW) ?:
                   dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/SkyLight", RTLD_NOW);
        void *dfr = dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/DFRFoundation", RTLD_NOW) ?:
                    dlopen("/System/Library/PrivateFrameworks/DFRFoundation.framework/Versions/A/DFRFoundation", RTLD_NOW);
        void *libs[2] = {sl, dfr};
        for (int i = 0; i < 2; i++) {
            if (!libs[i]) continue;
            if (!tbSize) tbSize = (HGTouchBarSizeFn)dlsym(libs[i], "DFRGetScreenSize");
            if (!tbStatus) tbStatus = (HGTouchBarStatusFn)dlsym(libs[i], "DFRGetStatus");
            if (!tbSetStatus) tbSetStatus = (HGTouchBarSetStatusFn)dlsym(libs[i], "DFRSetStatus");
            if (!tbPostEvent) tbPostEvent = (HGTouchBarPostEventFn)dlsym(libs[i], "DFRFoundationPostEventWithMouseActivity");
            if (!tbStreamCreate) tbStreamCreate = (HGTouchBarStreamFn)dlsym(libs[i], "SLSDFRDisplayStreamCreate");
            if (!tbSimCreate) tbSimCreate = (HGTouchBarSimCreateFn)dlsym(libs[i], "DFRTouchBarSimulatorCreate");
            if (!tbSimGetTouchBar) tbSimGetTouchBar = (HGTouchBarSimGetTouchBarFn)dlsym(libs[i], "DFRTouchBarSimulatorGetTouchBar");
            if (!tbSimStreamCreate) tbSimStreamCreate = (HGTouchBarSimStreamFn)dlsym(libs[i], "DFRTouchBarCreateDisplayStream");
            if (!tbSimPostEvent) tbSimPostEvent = (HGTouchBarSimPostEventFn)dlsym(libs[i], "DFRTouchBarSimulatorPostEventWithMouseActivity");
            if (!tbSimInvalidate) tbSimInvalidate = (HGTouchBarSimInvalidateFn)dlsym(libs[i], "DFRTouchBarSimulatorInvalidate");
        }
        int second = tbSimCreate && tbSimGetTouchBar && tbSimStreamCreate && tbSimPostEvent;
        int first = tbStreamCreate && tbSize && tbStatus && tbSetStatus && tbPostEvent;
        tbUsable = second || first;
        if (!tbUsable)
            hengeLog(@"Touch Bar: this macOS offers no DFR display (SkyLight %@, DFRFoundation %@, second generation %@, first generation %@)",
                      sl ? @"found" : @"missing", dfr ? @"found" : @"missing", second ? @"yes" : @"no", first ? @"yes" : @"no");
        else if (!second)
            hengeLog(@"Touch Bar: no second generation DFR simulator on this macOS (SkyLight %@, DFRFoundation %@); the first generation only",
                      sl ? @"found" : @"missing", dfr ? @"found" : @"missing");
    }
    return tbUsable;
}

static void sendTouchBarFrame(IOSurfaceRef surface) {
    // Ten a second at most: the strip changes rarely, and the device draws it as it comes.
    double now = CFAbsoluteTimeGetCurrent();
    if (now - tbLastFrame < 0.1) return;
    size_t w = IOSurfaceGetWidth(surface), h = IOSurfaceGetHeight(surface);
    if (w < 2 || h < 2 || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) != 0) return;
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef ctx = CGBitmapContextCreate(IOSurfaceGetBaseAddress(surface), w, h, 8, IOSurfaceGetBytesPerRow(surface), space,
                                             kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGImageRef image = ctx ? CGBitmapContextCreateImage(ctx) : NULL;
    if (ctx) CGContextRelease(ctx);
    CGColorSpaceRelease(space);
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    if (!image) return;
    NSMutableData *jpeg = [NSMutableData data];
    CGImageDestinationRef out = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)jpeg, CFSTR("public.jpeg"), 1, NULL);
    if (out) {
        CGImageDestinationAddImage(out, image, (__bridge CFDictionaryRef)@{(id)kCGImageDestinationLossyCompressionQuality: @0.7});
        CGImageDestinationFinalize(out);
        CFRelease(out);
    }
    CGImageRelease(image);
    if (!jpeg.length) return;
    if (tbLastFrame == 0) // the log's one line that says the Mac did draw and send a strip
        hengeLog(@"Touch Bar: first frame %zux%zu, %lu bytes", w, h, (unsigned long)jpeg.length);
    tbLastFrame = now;
    int status = 0;
    request(@"POST", [NSString stringWithFormat:@"/.henge/touchbar/frame?w=%zu&h=%zu", w, h], jpeg, &status, NULL);
}

static int tbPanelOnly;

/* macOS 26 and later: the DFR simulator APIs are deprecated and no longer draw, and calling
   them can wedge the Touch Bar server for minutes (the 27.3 guest sat ~170 s between its poke
   log and its first stream log, the Mac shutting down in between). There the emulated USB
   panel is the display — the guest's own TouchBarServer draws into it over USB — so the helper
   only starts that server and leaves the DFR stream alone. */
static BOOL touchBarSimulatorGone(void) {
    return [[NSProcessInfo processInfo] operatingSystemVersion].majorVersion >= 26;
}

/* The simulator's calls are made on the main thread, as the apps that show the DFR display
   make them, and its display stream belongs to the main run loop. `tbStream` and `tbSimulator`
   are the main thread's alone: touchBarLoop hands the start, the stop and the touches over
   with dispatch_async. */
static void touchBarStart(void) {
    if (touchBarSimulatorGone()) {
        startTouchBarServerPoke();
        if (!tbPanelOnly) {
            tbPanelOnly = 1;
            hengeLog(@"Touch Bar: macOS 26 or later: the panel is the display (no DFR simulator stream)");
        }
        return;
    }
    if (tbStream || !loadTouchBar()) return;
    tbLastFrame = 0;
    tbStarts++;
    unsigned starts = tbStarts;
    dispatch_queue_t queue = dispatch_queue_create("henge.touchbar", DISPATCH_QUEUE_SERIAL);
    CGDisplayStreamFrameAvailableHandler handler = ^(CGDisplayStreamFrameStatus status, uint64_t time,
                                                     IOSurfaceRef surface, CGDisplayStreamUpdateRef update) {
        (void)time; (void)update;
        if (status == kCGDisplayStreamFrameStatusFrameComplete && surface) sendTouchBarFrame(surface);
    };
    /* The second generation only, and the DFR switched on before its stream is asked for: the
       second generation's window is what the system's Touch Bar is made of on macOS 11 and
       later, and it drew nothing on the 15 guest for as long as the wake sat in the
       first-generation fallback. The first generation is not asked at all: its stream is a
       different strip (2008 x 60 against 2170 x 60) and its wake used to double as the
       panel's. If the second generation gives no stream, or draws none, the log says so and
       the strip stays empty -- there is no fallback to reach for. */
    if (!(tbSimCreate && tbSimGetTouchBar && tbSimStreamCreate && tbSimPostEvent)) {
        hengeLog(@"Touch Bar: this macOS offers no second generation to ask");
        return;
    }
    tbInitialStatus = tbStatus ? tbStatus() : 0;
    if ((tbInitialStatus & 0x01) == 0 && tbSetStatus) tbSetStatus(2);
    tbSimulator = tbSimCreate(3, nil, 3);
    void *bar = tbSimulator ? tbSimGetTouchBar(tbSimulator) : NULL;
    if (bar) tbStream = tbSimStreamCreate(bar, 0, queue, handler);
    if (!tbStream)
        hengeLog(@"Touch Bar: the second generation gave no stream (simulator %@, touch bar %@)",
                  tbSimulator ? @"yes" : @"no", bar ? @"yes" : @"no");
    if (!tbStream && tbSimulator) {
        if (tbSimInvalidate) tbSimInvalidate(tbSimulator);
        tbSimulator = NULL;
    }
    CGError started = tbStream ? CGDisplayStreamStart(tbStream) : kCGErrorSuccess;
    hengeLog(@"Touch Bar: %@", tbStream ? @"streaming (second generation)" : @"no stream");
    if (tbStream && started != kCGErrorSuccess) hengeLog(@"Touch Bar: the stream did not start (%d)", (int)started);
    if (tbStream) {
        // A stream can run while the Mac draws nothing into it. There is no first generation
        // to fall back to any more, so a silent stream is only said in the log, once, with
        // the DFR status -- which is what the wake should have changed.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (tbStarts != starts || tbLastFrame != 0 || !tbStream) return;
            hengeLog(@"Touch Bar: the second generation has drawn nothing in 3 s (DFR status %d)", tbStatus ? tbStatus() : -1);
        });
    }
}

static void touchBarStop(void) {
    if (tbServerTimer) {
        dispatch_source_cancel(tbServerTimer);
        tbServerTimer = NULL;
    }
    if (!tbStream) return;
    CGDisplayStreamStop(tbStream);
    CFRelease(tbStream);
    tbStream = NULL;
    if (tbSimulator) {
        if (tbSimInvalidate) tbSimInvalidate(tbSimulator);
        tbSimulator = NULL;
    } else if (tbStatus && tbSetStatus && tbStatus() != tbInitialStatus) {
        tbSetStatus(tbInitialStatus);
    }
    hengeLog(@"Touch Bar: stopped");
}

/* The Touch Bar server's process, if it is running: the process list is readable without
   entitlements, where launchd's system job state is not. -1 when it is not there. */
static pid_t touchBarServerPid(void) {
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0};
    size_t size = 0;
    if (sysctl(mib, 4, NULL, &size, NULL, 0) != 0 || size == 0) return -1;
    struct kinfo_proc *procs = malloc(size);
    if (!procs) return -1;
    pid_t found = -1;
    if (sysctl(mib, 4, procs, &size, NULL, 0) == 0) {
        size_t count = size / sizeof *procs;
        for (size_t i = 0; i < count; i++) {
            if (!strcmp(procs[i].kp_proc.p_comm, "TouchBarServer")) {
                found = procs[i].kp_proc.p_pid;
                break;
            }
        }
    }
    free(procs);
    return found;
}

/* Starting the Touch Bar subsystem on macOS 27: the DFR wake no longer reaches
   TouchBarServer — on the 27.3 guest the server appeared in none of the run's process
   samples despite the helper's DFRSetStatus(2) — and the emulated panel can only be claimed
   once the server runs and loads DFRDisplay. The server is an on-demand launchd service, so
   a send to its Mach service is what spawns it: while it is not running and the device asks
   for the strip, a timer sends a bare MIG header to com.apple.touchbarserver.mig every three
   seconds. A GUI session's lookup of a system service works where a sandboxed shell's is
   refused; the send is only the spawn's trigger — MIG rejects the short message and the
   server ignores it. The first look-up that succeeds is logged once, so the log says the poke
   went out, and the process list says whether the server came up (a server that is already
   running gets no more messages, so the poke cannot keep disturbing it). */
static void pokeTouchBarServer(void) {
    pid_t pid = touchBarServerPid();
    if (pid > 0) {
        if (tbServerSeen != 1) {
            tbServerSeen = 1;
            hengeLog(@"Touch Bar: the Touch Bar server is running (pid %d)", (int)pid);
        }
        return;
    }
    if (tbServerSeen == 1) {
        tbServerSeen = 0;
        hengeLog(@"Touch Bar: the Touch Bar server stopped");
    } else if (tbServerSeen < 0) {
        tbServerSeen = 0;
    }
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t kr = bootstrap_look_up(bootstrap_port, (char *)"com.apple.touchbarserver.mig", &port);
    if (kr != KERN_SUCCESS) {
        if (tbServerLookedUp < 0) return;
        tbServerLookedUp = -1;
        hengeLog(@"Touch Bar: the Touch Bar server's service would not look up (%d); the set up command's kickstart is the way in", kr);
        return;
    }
    tbServerLookedUp = 1;
    if (!tbServerPoked) {
        tbServerPoked = 1;
        hengeLog(@"Touch Bar: the Touch Bar server's service is reachable; asking launchd to start it");
    }
    struct { mach_msg_header_t h; } msg;
    msg.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    msg.h.msgh_size = (mach_msg_size_t)sizeof(msg);
    msg.h.msgh_remote_port = port;
    msg.h.msgh_local_port = MACH_PORT_NULL;
    msg.h.msgh_voucher_port = MACH_PORT_NULL;
    msg.h.msgh_id = 0x820; /* DFRFoundation's client subsystem base */
    kr = mach_msg_send(&msg.h);
    if (kr != MACH_MSG_SUCCESS && tbServerPoked == 1) {
        tbServerPoked = 2;
        hengeLog(@"Touch Bar: the poke did not send (%d)", kr);
    }
}

static void startTouchBarServerPoke(void) {
    if (tbServerTimer) return;
    pokeTouchBarServer();
    tbServerTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                           dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_timer(tbServerTimer, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), 3 * NSEC_PER_SEC, NSEC_PER_SEC);
    dispatch_source_set_event_handler(tbServerTimer, ^{ pokeTouchBarServer(); });
    dispatch_resume(tbServerTimer);
}


/* Main thread: one touch on the strip, as the DFR display's own mouse event. */
static void postTouch(NSEventType type, CGPoint point) {
    if (!tbStream) return;
    if (tbSimulator) {
        if (tbSimPostEvent) tbSimPostEvent(tbSimulator, type, point);
    } else if (tbPostEvent) {
        tbPostEvent(type, point);
    }
}

static void touchBarLoop(void) {
    unsigned long seq = 0;
    for (BOOL first = YES;;) {
        int status = 0;
        unsigned long now = seq;
        // The first ask names a seq the server can never reach, so it answers at once with the
        // switch's state and where its count stands; what came before the helper started is
        // not news.
        NSData *body = request(@"GET", [NSString stringWithFormat:@"/.henge/touchbar?since=%lu", first ? ULONG_MAX >> 1 : seq], nil, &status, &now);
        if (!body || status != 200) {
            // No link to the device (the Mac is early in boot, or Henge is not running): wait and ask again.
            usleep(500000);
            continue;
        }
        first = NO;
        seq = now;
        id message = [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL];
        if (![message isKindOfClass:NSDictionary.class]) continue;
        BOOL on = [message[@"on"] boolValue];
        dispatch_async(dispatch_get_main_queue(), ^{ if (on) touchBarStart(); else touchBarStop(); });
        CGSize size = tbSize ? tbSize() : CGSizeMake(1085, 30);
        for (id item in message[@"touches"]) {
            if (![item isKindOfClass:NSArray.class] || [item count] != 3) continue;
            NSArray *touch = item;
            NSInteger phase = [touch[0] integerValue];
            CGPoint point = CGPointMake([touch[1] doubleValue] * size.width, [touch[2] doubleValue] * size.height);
            NSEventType type = phase <= 0 ? NSEventTypeLeftMouseDown : phase == 1 ? NSEventTypeLeftMouseDragged : NSEventTypeLeftMouseUp;
            dispatch_async(dispatch_get_main_queue(), ^{ postTouch(type, point); });
        }
    }
}

/* Guest Tools is an app that opens at login: ServiceManagement's main app registers its own
   bundle to be opened by macOS at every later login, and General > Login Items lists it under
   Open at Login as an application, Henge Sharing Agent. A LaunchAgent was a background item
   there instead, shown in App Background Activity as an item from an unidentified developer.
   The app is an LSUIElement app, so the system opens it hidden, without a Dock icon; an
   ad-hoc signed bundle is enough for SMAppService. Only the app can register itself, so the
   set up command runs its binary with --login-item-enable. */
#define HENGE_SHARING_BUNDLE @"dev.henge.sharing-agent"

static const char *loginItemName(NSInteger status) {
    switch (status) {
        case SMAppServiceStatusEnabled: return "enabled";
        case SMAppServiceStatusRequiresApproval: return "requires-approval";
        case SMAppServiceStatusNotRegistered: return "not-registered";
        case SMAppServiceStatusNotFound: return "not-found";
    }
    return "unknown";
}

static const char *loginItemState(void) {
    if (![NSBundle.mainBundle.bundleIdentifier isEqualToString:HENGE_SHARING_BUNDLE]) return "no app bundle";
    if (@available(macOS 13.0, *)) return loginItemName([SMAppService mainAppService].status);
    return "unsupported";
}

/* Prints one word for the set up command -- enabled, requires-approval, not-registered,
   not-found, failed or unsupported -- and exits 0 while the app is in Open at Login (or is
   waiting there for approval), 1 otherwise, 2 when this Mac or bundle has no main app
   service. --login-item-status only reads it; --login-item-enable registers the app first
   when it is not registered. macOS opens the main app at the next login after it is
   registered, not when it is registered, so the set up command starts the helper itself
   meanwhile. */
static int loginItemStatus(void) {
    if (![NSBundle.mainBundle.bundleIdentifier isEqualToString:HENGE_SHARING_BUNDLE]) {
        printf("unsupported\n");
        return 2;
    }
    if (@available(macOS 13.0, *)) {
        SMAppServiceStatus status = [SMAppService mainAppService].status;
        printf("%s\n", loginItemName(status));
        return status == SMAppServiceStatusEnabled || status == SMAppServiceStatusRequiresApproval ? 0 : 1;
    }
    printf("unsupported\n");
    return 2;
}

static int loginItemEnable(void) {
    if (![NSBundle.mainBundle.bundleIdentifier isEqualToString:HENGE_SHARING_BUNDLE]) {
        printf("unsupported\n");
        return 2;
    }
    if (@available(macOS 13.0, *)) {
        SMAppService *service = [SMAppService mainAppService];
        SMAppServiceStatus status = service.status;
        if (status == SMAppServiceStatusNotRegistered || status == SMAppServiceStatusNotFound) {
            NSError *error = nil;
            if (![service registerAndReturnError:&error]) {
                hengeLog(@"login item: register failed: %@", error.localizedDescription ?: @"unknown error");
                status = service.status;
                if (status != SMAppServiceStatusEnabled && status != SMAppServiceStatusRequiresApproval) {
                    printf("failed\n");
                    return 1;
                }
            } else {
                status = service.status;
            }
        }
        printf("%s\n", loginItemName(status));
        return status == SMAppServiceStatusEnabled || status == SMAppServiceStatusRequiresApproval ? 0 : 1;
    }
    printf("unsupported\n");
    return 2;
}

/* The open application event tells how the app was started: at login by its login item, or by
   hand. One line in helper.log names which, so a Mac that was set up can be read back without
   watching the login itself. */
@interface HengeAgentDelegate : NSObject <NSApplicationDelegate>
@end
@implementation HengeAgentDelegate
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSAppleEventDescriptor *event = [NSAppleEventManager sharedAppleEventManager].currentAppleEvent;
    BOOL atLogin = event.eventID == kAEOpenApplication &&
                   [event paramDescriptorForKeyword:keyAEPropData].enumCodeValue == keyAELaunchedAsLogInItem;
    hengeLog(@"login item: %s, %s", loginItemState(), atLogin ? "opened at login" : "started by hand");
}
@end

int main(int argc, char *argv[]) {
#ifdef HENGE_INPUT
    /* The same binary runs as Henge Input when it is launched from that bundle. Its log goes to the
       sharing helper's, so a focus report that never arrives has one place to look. */
    if ([NSBundle.mainBundle.bundleIdentifier isEqualToString:HENGE_INPUT_BUNDLE]) {
        @autoreleasepool {
            signal(SIGPIPE, SIG_IGN);
            helperDirectory = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Henge"];
            if (argc > 1 && !strcmp(argv[1], "--enable")) return enableInputMethod();
            return runInputMethod();
        }
    }
#endif
    if (argc > 1 && (!strcmp(argv[1], "--login-item-enable") || !strcmp(argv[1], "--login-item-status"))) {
        @autoreleasepool {
            signal(SIGPIPE, SIG_IGN);
            helperDirectory = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Henge"];
            return !strcmp(argv[1], "--login-item-status") ? loginItemStatus() : loginItemEnable();
        }
    }
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        // The optional companion binds USB touch to the display and encodes contact
        // lifecycles. Old guests keep the original sharing helper. It is started before
        // the session wait below on purpose: AppKit, the pasteboard and the shared
        // folder's mount need a window server session, but the companion only needs
        // IOKit and the display's UUID, and it does its own brief session wait -- so
        // the touch mapping does not trail the helper's AppKit by up to twenty
        // seconds at every login.
        /* The helper's files stay in ~/Library/Application Support/Henge wherever the binary
           runs from: the lock, helper.log and the touch companion live there, and the app
           bundle itself is in ~/Applications so macOS knows it as an app (Open at Login). */
        NSString *directory = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/Henge"];
        helperDirectory = directory;
        /* One helper per Mac. The set up command starts this by hand when the login item has
           none running yet (macOS opens the app at the next login after it is registered),
           and the login item's own copy can be starting at the same time: two helpers would
           each pump the clipboard and each keep a touch companion, and its USB claim, alive.
           The second one leaves and says so. */
        int lock = open([[directory stringByAppendingPathComponent:@"henge-agent.lock"] fileSystemRepresentation],
                        O_CREAT | O_RDWR, 0644);
        if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
            hengeLog(@"another helper is already running; leaving it to do the work");
            return 0;
        }
        NSString *companion = [directory stringByAppendingPathComponent:@"Henge Touch Agent.app/Contents/MacOS/henge-touch-agent"];
        if (@available(macOS 15.0, *)) {
            // On its own thread, and for as long as this helper runs: the companion is not a
            // one-shot, and nothing outside this helper restarts it. Started even when the
            // companion is not installed yet: an update can add it while this helper runs.
            [NSThread detachNewThreadWithBlock:^{ superviseTouchCompanion(companion, directory); }];
        }
        // Before anything that needs a session, and before the log line below says it started.
        waitForSession();
        NSApplication *application = NSApplication.sharedApplication;
        [application setActivationPolicy:NSApplicationActivationPolicyAccessory];
        static HengeAgentDelegate *delegate;
        delegate = [HengeAgentDelegate new];
        application.delegate = delegate;
        [application finishLaunching];
        // The clipboard and the shared folder are this helper's. It is the only one that runs:
        // the menu bar app the fork added was taken out, so nothing else writes back what it just set.
        lastChange = NSPasteboard.generalPasteboard.changeCount;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ followDevice(); });
        reportKeyboardLayout();
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL, keyboardSourceChanged,
                                        kTISNotifySelectedKeyboardInputSourceChanged, NULL,
                                        CFNotificationSuspensionBehaviorDeliverImmediately);
        keepMounted();
        [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) { (void)timer; checkClipboard(); }];
        [NSTimer scheduledTimerWithTimeInterval:30 repeats:YES block:^(NSTimer *timer) { (void)timer; keepMounted(); }];
        // The device's Touch Bar, streamed out of the Mac's own Touch Bar simulator while
        // Settings › Keyboard asks for it (touchBarLoop above).
        [NSThread detachNewThreadWithBlock:^{ touchBarLoop(); }];
        [application run];
    }
    return 0;
}

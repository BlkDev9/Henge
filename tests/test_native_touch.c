#include "native_touch.h"
#include "share.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static char json[1024];
static void next(void) { assert(hv_native_touch_next(json, sizeof json) > 0); }
static void submit(uint32_t e, size_t n, double position) {
    uint8_t ids[] = {1, 2}; double xy[] = {position, position};
    assert(hv_native_touch_submit(e, ids, xy, xy, n));
}
static double monotonic_time(void) {
    struct timespec time;
    assert(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return time.tv_sec + time.tv_nsec / 1e9;
}
static void *idle_sender(void *generation) {
    uint32_t e = *(uint32_t *)generation;
    for (int i = 0; i < 12; i++) {
        usleep(100000);
        assert(hv_native_touch_submit(e, NULL, NULL, NULL, 0));
    }
    return NULL;
}
static void *delayed_contact(void *generation) {
    usleep(30000);
    submit(*(uint32_t *)generation, 1, 0.6);
    return NULL;
}
static void *parked_get(void *unused) { (void)unused; next(); return NULL; }
static void http_bytes(const char *path, const void *body, size_t length, char *result, size_t size, const char *socket_path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0); assert(fd >= 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof address.sun_path, "%s", socket_path);
    assert(connect(fd, (struct sockaddr *)&address, sizeof address) == 0);
    char request[1024];
    int n = snprintf(request, sizeof request,
        "%s %s HTTP/1.1\r\nHost: 10.0.2.4\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",
        body ? "PUT" : "GET", path, length);
    assert(write(fd, request, (size_t)n) == n);
    if (length) assert(write(fd, body, length) == (ssize_t)length);
    size_t at = 0; ssize_t read_count;
    while ((read_count = read(fd, result+at, size-at-1)) > 0) { at += (size_t)read_count; assert(at < size-1); }
    result[at] = 0; close(fd);
}
static void http(const char *path, const char *body, char *result, size_t size, const char *socket_path) {
    http_bytes(path, body, body ? strlen(body) : 0, result, size, socket_path);
}
/* usleep can return early when a caught signal interrupts it -- the Objective-C
   runtime suspends threads with SIGURG -- so an expiry assert waits for its status
   against a deadline instead of trusting one sleep's length. */
static void settle(int wanted) {
    double deadline = monotonic_time() + 4.0;
    while (hv_native_touch_status() != wanted && monotonic_time() < deadline) usleep(100000);
}
typedef struct { int connected, reports, heartbeats; uint8_t last[32]; } USB;
static int usb_connect(void *context, int connected) { ((USB *)context)->connected = connected; return 1; }
static int usb_connected(void *context) { return ((USB *)context)->connected; }
static int usb_report(void *context, const uint8_t report[32]) {
    USB *usb = context;
    if (!usb->connected) return 0;
    memcpy(usb->last, report, 32); usb->reports++; return 1;
}
static void usb_heartbeat(void *context) { ((USB *)context)->heartbeats++; }
static int usb_mapped(void *context) { return ((USB *)context)->connected; }
int main(void) {
    assert(hv_native_touch_status() == HV_TOUCH_OFF);
    uint32_t e = hv_native_touch_enable(1);
    assert(hv_native_touch_status() == HV_TOUCH_WAITING);
    assert(!hv_native_touch_submit(e, NULL, NULL, NULL, 0));
    hv_native_touch_report(e-1, HV_TOUCH_READY);
    assert(hv_native_touch_status() == HV_TOUCH_WAITING);
    hv_native_touch_report(e, HV_TOUCH_READY);
    uint8_t duplicate[] = {1,1}; double xy[] = {0.5,0.5};
    assert(!hv_native_touch_submit(e, duplicate, xy, xy, 2));
    xy[0] = NAN; assert(!hv_native_touch_submit(e, duplicate, xy, xy, 1));
    xy[0] = 1.1; assert(!hv_native_touch_submit(e, duplicate, xy, xy, 1));
    submit(e, 1, 0.2); submit(e, 1, 0.8); submit(e, 0, 0);
    next(); assert(strstr(json, "0.800000000")); assert(strstr(json, "\"id\":1"));
    next(); assert(strstr(json, "\"contacts\":[]"));
    submit(e, 1, 0.3);
    uint32_t fresh = hv_native_touch_reset(); assert(fresh != e);
    assert(!hv_native_touch_submit(e, NULL, NULL, NULL, 0));
    next(); assert(strstr(json, "\"contacts\":[]"));
    hv_native_touch_report(e, HV_TOUCH_READY); assert(hv_native_touch_status() == HV_TOUCH_WAITING);
    hv_native_touch_report(fresh, HV_TOUCH_PERMISSION); assert(hv_native_touch_status() == HV_TOUCH_PERMISSION);
    next(); assert(strstr(json, "\"enabled\":false"));

    // Neutral heartbeats maintain readiness without shortening the idle long poll.
    e = hv_native_touch_enable(1); hv_native_touch_report(e, HV_TOUCH_READY);
    pthread_t sender;
    assert(pthread_create(&sender, NULL, idle_sender, &e) == 0);
    for (int i = 0; i < 3; i++) {
        double started = monotonic_time();
        next();
        assert(monotonic_time() - started >= 0.2);
        assert(strstr(json, "\"contacts\":[]"));
        hv_native_touch_report(e, HV_TOUCH_READY);
    }
    assert(pthread_join(sender, NULL) == 0);
    assert(hv_native_touch_status() == HV_TOUCH_READY);

    // A real contact wakes the long poll, and its lift still reaches the guest.
    hv_native_touch_report(e, HV_TOUCH_READY);
    assert(pthread_create(&sender, NULL, delayed_contact, &e) == 0);
    double started = monotonic_time();
    next();
    assert(monotonic_time() - started < 0.2);
    assert(strstr(json, "\"id\":1"));
    assert(pthread_join(sender, NULL) == 0);
    submit(e, 0, 0);
    next(); assert(strstr(json, "\"contacts\":[]"));

    // The ready window this test settles on: the session default is fifteen seconds now,
    // which a four-second settle cannot reach. The env read is at expire time, so the
    // window is a test's to set.
    setenv("HV_TOUCH_READY_SECONDS", "0.5", 1);
    e = hv_native_touch_enable(1); hv_native_touch_report(e, HV_TOUCH_READY);
    // Alternating membership cannot be coalesced. Overflow releases instead of dropping a lift.
    for (int i=0; i<64; i++) submit(e, (size_t)(i%2 + 1), 0.5);
    assert(!hv_native_touch_submit(e, duplicate, xy, xy, 0));
    assert(hv_native_touch_status() == HV_TOUCH_DEVICE);
    next(); assert(strstr(json, "\"contacts\":[]"));
    e = hv_native_touch_enable(1); hv_native_touch_report(e, HV_TOUCH_READY); submit(e, 1, 0.5);
    settle(HV_TOUCH_TIMEOUT); assert(hv_native_touch_status() == HV_TOUCH_TIMEOUT);
    /* An expired session is disarmed, not torn down: the epoch stands, so the next
       enable re-arms the same session instead of replugging the touchscreen. */
    assert(hv_native_touch_epoch() == e); next(); assert(strstr(json, "\"enabled\":false"));

    // An absent companion must also fall back without ever advertising readiness.
    e = hv_native_touch_enable(1);
    settle(HV_TOUCH_TIMEOUT);
    assert(hv_native_touch_status() == HV_TOUCH_TIMEOUT);
    assert(hv_native_touch_epoch() == e);

    // A companion that took the command is setting up, not absent: the guest's four
    // USB phases may each take seconds, and a window that only covers the first one
    // expired healthy setups halfway. The epoch then moved, the READY report was
    // stale, and the app enabled a new session for ever. With the setup window
    // shortened for the test, the wait runs from the command being taken.
    setenv("HV_TOUCH_SETUP_SECONDS", "2", 1);
    e = hv_native_touch_enable(1);
    next(); /* the companion takes the command */
    usleep(400000);
    assert(hv_native_touch_status() == HV_TOUCH_WAITING);
    assert(hv_native_touch_epoch() == e);
    settle(HV_TOUCH_TIMEOUT);
    assert(hv_native_touch_status() == HV_TOUCH_TIMEOUT);
    assert(hv_native_touch_epoch() == e);
    unsetenv("HV_TOUCH_SETUP_SECONDS");

    // A GET parked in the long poll is woken by the enable itself and serves the new
    // epoch with enabled true. The taking is marked when that command is served: marked
    // at the request's arrival instead, the session kept the absent window and the host
    // timed the setup out while the companion was still configuring.
    pthread_t parked;
    assert(pthread_create(&parked, NULL, parked_get, NULL) == 0);
    usleep(50000);
    e = hv_native_touch_enable(1);
    assert(pthread_join(parked, NULL) == 0);
    assert(strstr(json, "\"enabled\":true"));
    usleep(400000); /* the absent window (0.3 s here) has passed */
    assert(hv_native_touch_status() == HV_TOUCH_WAITING);
    assert(hv_native_touch_epoch() == e);
    settle(HV_TOUCH_TIMEOUT);
    assert(hv_native_touch_epoch() == e);

    // Exercise the real guest HTTP endpoints and their status validation. The fixture
    // goes where TMPDIR says: a sandboxed build machine has no writable /tmp.
    const char *root = getenv("TMPDIR");
    if (!root || !*root) root = "/tmp";
    char directory[280];
    snprintf(directory, sizeof directory, "%s%s/henge-touch-test-XXXXXX",
             root, root[strlen(root)-1] == '/' ? "" : "/");
    assert(mkdtemp(directory));
    char socket_path[108];
    snprintf(socket_path, sizeof socket_path, "%s/s", directory);
    /* A deep sandbox has no room for the absolute path in sockaddr_un's 108 bytes: bind
       and connect resolve a relative path against the fixture directory itself. */
    if (strlen(socket_path) >= sizeof ((struct sockaddr_un *)0)->sun_path) {
        assert(chdir(directory) == 0);
        snprintf(socket_path, sizeof socket_path, "s");
    }
    char agent_path[256], touch_path[256];
    snprintf(agent_path, sizeof agent_path, "%s/henge-agent.gz", directory);
    snprintf(touch_path, sizeof touch_path, "%s/henge-touch-agent.tar.gz", directory);
    FILE *archive = fopen(touch_path, "wb"); assert(archive);
    fputs("touch archive fixture", archive); assert(fclose(archive) == 0);
    assert(hv_share_start(directory, socket_path, agent_path, NULL) == 0);
    char response[65536], body[256]; /* the install script is several pages of shell */
    http("/.henge/touch-agent", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "200 OK") && strstr(response, "touch archive fixture"));
    http("/.henge/install", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "tar -xzf") && strstr(response, "codesign --verify --strict"));
    assert(strstr(response, "Henge Touch Agent.app"));
    e = hv_native_touch_enable(1);
    http("/.henge/native-touch", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "200 OK") && strstr(response, "\"version\":1"));
    snprintf(body, sizeof body, "%u 2", e);
    http("/.henge/native-touch", body, response, sizeof response, socket_path);
    assert(strstr(response, "204 No Content") && hv_native_touch_status() == HV_TOUCH_READY);
    http("/.henge/native-touch", "1 99", response, sizeof response, socket_path);
    assert(strstr(response, "400 Bad Request"));
    submit(e, 1, 0.25);
    http("/.henge/native-touch", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "0.250000000"));
    hv_native_touch_enable(0);
    http("/.henge/native-touch", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "\"enabled\":false") && strstr(response, "\"contacts\":[]"));
    USB usb = {0};
    HvNativeTouchUSB transport = {&usb, usb_connect, usb_connected, usb_report, usb_heartbeat, usb_mapped};
    hv_native_touch_set_usb(&transport);
    e = hv_native_touch_enable(1);
    http("/.henge/native-touch", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "\"usb\":true"));
    http("/.henge/native-touch-usb", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "\"available\":true") && strstr(response, "\"connected\":false"));
    assert(!hv_native_touch_usb_connect(e - 1, 1));
    assert(!hv_native_touch_usb_mapped(e - 1));
    assert(!hv_native_touch_usb_connect(e, 2));
    snprintf(body, sizeof body, "%u 1", e);
    http("/.henge/native-touch-usb", body, response, sizeof response, socket_path);
    assert(strstr(response, "204 No Content") && usb.connected);
    snprintf(body, sizeof body, "%u 2", e);
    http("/.henge/native-touch-usb", body, response, sizeof response, socket_path);
    assert(strstr(response, "204 No Content"));
    uint8_t report[32] = {1, 3, 1}; report[31] = 1;
    assert(!hv_native_touch_usb_report(e, report));
    uint8_t neutral[32] = {1};
    assert(hv_native_touch_usb_report(e, neutral));
    hv_native_touch_report(e, HV_TOUCH_READY);
    assert(usb.heartbeats == 1);
    uint8_t packet[36] = {e & 255, (e >> 8) & 255, (e >> 16) & 255, (e >> 24) & 255};
    memcpy(packet + 4, report, 32);
    http_bytes("/.henge/native-touch-usb/report", packet, sizeof packet, response, sizeof response, socket_path);
    assert(strstr(response, "204 No Content") && usb.last[31] == 1);
    int reports = usb.reports;
    packet[0] ^= 0x80;
    http_bytes("/.henge/native-touch-usb/report", packet, sizeof packet, response, sizeof response, socket_path);
    assert(strstr(response, "409 Conflict") && usb.reports == reports);
    http_bytes("/.henge/native-touch-usb/report", packet, 35, response, sizeof response, socket_path);
    assert(strstr(response, "400 Bad Request"));
    settle(HV_TOUCH_TIMEOUT);
    assert(hv_native_touch_status() == HV_TOUCH_TIMEOUT && usb.connected);
    assert(!hv_native_touch_usb_report(e, report));
    /* An expired session is re-armed, not re-plugged: the touchscreen is still attached
       and the epoch stands, so re-enabling agrees in one round trip — the seconds-long
       enumeration a replug costs is what hung the pointer after every kill. */
    assert(hv_native_touch_epoch() == e);
    e = hv_native_touch_enable(1);
    assert(hv_native_touch_status() == HV_TOUCH_WAITING && hv_native_touch_epoch() == e);
    hv_native_touch_report(e, HV_TOUCH_READY);
    assert(hv_native_touch_status() == HV_TOUCH_READY);
    hv_native_touch_set_usb(NULL);
    /* The guest's own words about a failure reach the engine's log and status: the
       phase it gave up on is the one thing a status number cannot say. */
    unsigned failed = hv_native_touch_enable(1);
    snprintf(body, sizeof body, "%u 5 timed out waiting for the display to associate the touchscreen", failed);
    http("/.henge/native-touch", body, response, sizeof response, socket_path);
    assert(strstr(response, "204 No Content") && hv_native_touch_status() == HV_TOUCH_DEVICE);
    assert(!strcmp(hv_native_touch_last_reason(), "timed out waiting for the display to associate the touchscreen"));
    http("/.henge/native-touch", NULL, response, sizeof response, socket_path);
    assert(strstr(response, "\"reason\":\"timed out waiting for the display"));
    hv_native_touch_report(hv_native_touch_enable(1), HV_TOUCH_READY);
    assert(!hv_native_touch_last_reason()[0]);
    /* A retry with an epoch that has moved on must not put the note back. */
    snprintf(body, sizeof body, "%u 5 timed out waiting again", failed);
    http("/.henge/native-touch", body, response, sizeof response, socket_path);
    assert(strstr(response, "204 No Content") && !hv_native_touch_last_reason()[0]);
    unlink(touch_path); unlink(socket_path); rmdir(directory);
    puts("native touch: idle polling, immediate wake, transitions, validation, generations, fallback, timeout and HTTP passed");
}

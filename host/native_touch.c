#include "native_touch.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define QUEUE_SIZE 64
#define MAX_CONTACTS 5
typedef struct { size_t count; uint8_t ids[5]; double x[5], y[5]; } Frame;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static Frame queue[QUEUE_SIZE], current;
static size_t queued;
static uint32_t epoch = 1;
static int enabled, status;
static double last_sender, last_helper, started, picked;
static HvNativeTouchUSB usb;
/* The guest's account of why a setup failed. A status number says native touch is off;
   this says which of the helper's four phases gave up, which is the one thing the
   engine's log otherwise cannot tell apart (an unassociated touchscreen and a desktop
   that never adopted it both end as the same device error). */
static char reason[HV_TOUCH_REASON_MAX];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void reset_locked(void) {
    if (usb.connect) usb.connect(usb.context, 0);
    if (++epoch == 0) epoch = 1;
    queued = 0; memset(&current, 0, sizeof current);
    started = last_sender = now(); last_helper = 0; picked = 0;
    status = enabled ? HV_TOUCH_WAITING : HV_TOUCH_OFF;
    pthread_cond_broadcast(&changed);
}
/* How long an enabled session may wait for the helper's first status report,
   counted from when the companion took the command (or from the enable, while it
   has not taken one). The guest's setup runs four phases one after another - the
   previous touchscreen detaching, the new one attaching, the display associating
   it, and the desktop adopting it - and each may take four seconds on an emulated
   Mac. A single five-second window therefore ended healthy negotiations halfway:
   the epoch moved on under a helper that was still configuring, its READY report
   was stale, and the app re-enabled on the timeout for ever, unplugging and
   replugging the touchscreen with every attempt. A companion that never takes the
   command is absent rather than slow, and still says so promptly. The window must
   also outlast the helper's own four 20-second phase limits: the helper reports once,
   at the end, so a shorter window cut off a slow setup and dropped the one sentence
   that says which phase gave up. */
#ifndef HV_TOUCH_ABSENT_SECONDS
/* A guest at 1-2 frames a second can take longer than five seconds to poll for the command;
   the helper is slow, not absent. A helper that never takes it is still found absent, 20 s
   later, and the trackpad face stays until then. */
#define HV_TOUCH_ABSENT_SECONDS 20.0
#endif
#ifndef HV_TOUCH_SETUP_SECONDS
#define HV_TOUCH_SETUP_SECONDS 90.0
#endif
static void expire_locked(void) {
    double t = now();
    int settingUp = picked > started;
    double waiting = settingUp ? HV_TOUCH_SETUP_SECONDS : HV_TOUCH_ABSENT_SECONDS;
    /* Only the helper's own reports keep a ready session alive: the host's touch
       frames are input, not liveness, and requiring them made the connection
       depend on the user keeping a finger on the screen. */
    if (enabled && ((status == HV_TOUCH_READY && t-last_helper > 0.7) ||
                    (status == HV_TOUCH_WAITING && t-(settingUp ? picked : started) > waiting))) {
        enabled = 0; reset_locked(); status = HV_TOUCH_TIMEOUT;
    }
}
uint32_t hv_native_touch_enable(int on) {
    pthread_mutex_lock(&mutex);
    if (enabled != !!on || (!on && status != HV_TOUCH_OFF)) { enabled = !!on; reset_locked(); }
    uint32_t value = epoch; pthread_mutex_unlock(&mutex); return value;
}
uint32_t hv_native_touch_reset(void) {
    pthread_mutex_lock(&mutex);
    /* A geometry change releases contacts. While the companion is setting up it must not
       move the epoch: its connect, its mapping acknowledgement and its READY report all
       carry that epoch, and a geometry change during setup threw a healthy setup away.
       henge.log showed it as "mapping accepted" at one epoch, then "the Mac's touch helper
       did not answer" at the next, over and over, with the touchscreen attached the whole
       time. The device in flight is not unplugged either. */
    if (enabled && status == HV_TOUCH_WAITING) {
        queued = 0; memset(&current, 0, sizeof current);
        uint32_t value = epoch; pthread_mutex_unlock(&mutex); return value;
    }
    reset_locked(); uint32_t value = epoch;
    pthread_mutex_unlock(&mutex); return value;
}
uint32_t hv_native_touch_epoch(void) {
    pthread_mutex_lock(&mutex); uint32_t value = epoch; pthread_mutex_unlock(&mutex); return value;
}
int hv_native_touch_status(void) {
    pthread_mutex_lock(&mutex); expire_locked(); int value = status; pthread_mutex_unlock(&mutex); return value;
}
int hv_native_touch_submit(uint32_t generation, const uint8_t *ids, const double *x, const double *y, size_t count) {
    if (count > MAX_CONTACTS || (count && (!ids || !x || !y))) return 0;
    Frame frame = {.count = count};
    for (size_t i = 0; i < count; i++) {
        if (!ids[i] || ids[i] > 127 || !isfinite(x[i]) || !isfinite(y[i]) || x[i] < 0 || x[i] > 1 || y[i] < 0 || y[i] > 1) return 0;
        for (size_t j = 0; j < i; j++) if (ids[j] == ids[i]) return 0;
        frame.ids[i] = ids[i]; frame.x[i] = x[i]; frame.y[i] = y[i];
    }
    pthread_mutex_lock(&mutex); expire_locked();
    if (!enabled || status != HV_TOUCH_READY || generation != epoch) { pthread_mutex_unlock(&mutex); return 0; }
    last_sender = now();
    // Keep the sender watchdog alive without waking the helper for an unchanged idle frame.
    if (!count && !queued && !current.count) {
        pthread_mutex_unlock(&mutex);
        return 1;
    }
    /* Only coalesce motion: preserve every change in contact membership, including short taps. */
    if (queued && queue[queued-1].count == count && !memcmp(queue[queued-1].ids, frame.ids, count)) queue[queued-1] = frame;
    else if (queued < QUEUE_SIZE) queue[queued++] = frame;
    else { enabled = 0; reset_locked(); status = HV_TOUCH_DEVICE; pthread_mutex_unlock(&mutex); return 0; }
    pthread_cond_signal(&changed); pthread_mutex_unlock(&mutex); return 1;
}
void hv_native_touch_report(uint32_t generation, int value) {
    pthread_mutex_lock(&mutex); expire_locked();
    if (enabled && generation == epoch && value >= HV_TOUCH_READY && value <= HV_TOUCH_DEVICE) {
        last_helper = now(); if (status == HV_TOUCH_WAITING) last_sender = last_helper; status = value;
        if (value == HV_TOUCH_READY) reason[0] = 0; /* it worked: last time's words are stale */
        if (value != HV_TOUCH_READY) {
            enabled = 0; queued = 0; memset(&current, 0, sizeof current);
            if (usb.connect) usb.connect(usb.context, 0);
        } else if (usb.keepalive) usb.keepalive(usb.context);
    }
    pthread_mutex_unlock(&mutex);
}
size_t hv_native_touch_next(char *json, size_t capacity) {
    if (capacity < 1024) return 0;
    pthread_mutex_lock(&mutex); expire_locked();
    /* The companion taking the command is what tells a slow setup from an absent
       one: from here the wait covers the guest's four USB phases. */
    if (enabled && status == HV_TOUCH_WAITING && picked < started) {
        picked = now();
        /* One line, so the engine's log says the companion reached the host at all. */
        fprintf(stderr, "hengevm: native touch: the Mac's companion took the command (epoch %u)\n", epoch);
    }
    /* The other half: a companion that asks while touch is off is there and waiting
       for the app to enable it. Said once per epoch, not once a second. */
    static uint32_t said_off;
    if (!enabled && epoch != said_off) {
        said_off = epoch;
        fprintf(stderr, "hengevm: native touch: the Mac's companion is asking while touch is off (epoch %u)\n", epoch);
    }
    if (!queued) {
        struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 250000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&changed, &mutex, &until); expire_locked();
    }
    if (queued) { current = queue[0]; memmove(queue, queue+1, (--queued)*sizeof(Frame)); }
    size_t n = (size_t)snprintf(json, capacity, "{\"version\":1,\"epoch\":%u,\"enabled\":%s,\"usb\":%s,\"contacts\":[", epoch, enabled ? "true" : "false", usb.connect ? "true" : "false");
    for (size_t i = 0; i < current.count; i++) n += (size_t)snprintf(json+n, capacity-n,
        "%s{\"id\":%u,\"x\":%.9f,\"y\":%.9f}", i ? "," : "", current.ids[i], current.x[i], current.y[i]);
    n += (size_t)snprintf(json+n, capacity-n, "]");
    if (reason[0] && n + 12 < capacity) {
        char quoted[HV_TOUCH_REASON_MAX * 2]; size_t q = 0;
        for (size_t i = 0; reason[i] && q + 3 < sizeof quoted; i++) {
            if (reason[i] == '"' || reason[i] == '\\') quoted[q++] = '\\';
            quoted[q++] = reason[i];
        }
        quoted[q] = 0;
        n += (size_t)snprintf(json+n, capacity-n, ",\"reason\":\"%s\"", quoted);
    }
    n += (size_t)snprintf(json+n, capacity-n, "}");
    pthread_mutex_unlock(&mutex); return n;
}

void hv_native_touch_reason(const char *text) {
    pthread_mutex_lock(&mutex);
    size_t n = 0;
    /* One log line, so control bytes (a newline, a terminal escape) are dropped rather
       than pasted into the engine's output. */
    for (; text && *text && n + 1 < sizeof reason; text++) {
        unsigned char ch = (unsigned char)*text;
        if (ch < 0x20 || ch > 0x7e) continue;
        reason[n++] = (char)ch;
    }
    reason[n] = 0;
    pthread_mutex_unlock(&mutex);
}

const char *hv_native_touch_last_reason(void) {
    static char copy[HV_TOUCH_REASON_MAX];
    pthread_mutex_lock(&mutex);
    memcpy(copy, reason, sizeof copy);
    pthread_mutex_unlock(&mutex);
    return copy;
}

void hv_native_touch_set_usb(const HvNativeTouchUSB *transport) {
    pthread_mutex_lock(&mutex);
    enabled = 0; reset_locked();
    usb = transport ? *transport : (HvNativeTouchUSB){0};
    pthread_mutex_unlock(&mutex);
}

size_t hv_native_touch_usb_state(char *json, size_t capacity) {
    pthread_mutex_lock(&mutex); expire_locked();
    int connected = usb.connected && usb.connected(usb.context);
    int n = snprintf(json, capacity, "{\"version\":1,\"epoch\":%u,\"available\":%s,\"connected\":%s}",
                     epoch, usb.connect ? "true" : "false", connected ? "true" : "false");
    pthread_mutex_unlock(&mutex);
    return n >= 0 && (size_t)n < capacity ? (size_t)n : 0;
}

int hv_native_touch_usb_connect(uint32_t generation, int connected) {
    if (connected != 0 && connected != 1) return 0;
    pthread_mutex_lock(&mutex); expire_locked();
    int accepted;
    if (connected == 0) {
        accepted = enabled && generation == epoch && usb.connect && usb.connect(usb.context, 0);
    } else {
        accepted = enabled && generation == epoch && usb.connect && usb.connect(usb.context, connected);
    }
    pthread_mutex_unlock(&mutex); return accepted;
}

int hv_native_touch_usb_report(uint32_t generation, const uint8_t report[32]) {
    if (!report) return 0;
    pthread_mutex_lock(&mutex); expire_locked();
    /* The startup dispatch is neutral. Contacts cannot precede readiness. */
    int accepted = enabled && generation == epoch && usb.report &&
                   (status == HV_TOUCH_READY || (status == HV_TOUCH_WAITING && report[31] == 0)) &&
                   usb.report(usb.context, report);
    pthread_mutex_unlock(&mutex); return accepted;
}

int hv_native_touch_usb_mapped(uint32_t generation) {
    pthread_mutex_lock(&mutex); expire_locked();
    int accepted = enabled && generation == epoch && usb.mapped && usb.mapped(usb.context);
    pthread_mutex_unlock(&mutex); return accepted;
}

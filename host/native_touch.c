#include "native_touch.h"
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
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
static double last_helper, started, picked;
static int taken; /* the companion has taken the command: the setup window, not the absent one */
static HvNativeTouchUSB usb;
/* The guest's account of why a setup failed. A status number says native touch is off;
   this says which of the helper's four phases gave up, which is the one thing the
   engine's log otherwise cannot tell apart (an unassociated touchscreen and a desktop
   that never adopted it both end as the same device error). */
static char reason[HV_TOUCH_REASON_MAX];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
/* The windows may be set at build time (the timeout tests do) or at run time. */
#ifndef HV_TOUCH_ABSENT_SECONDS
#define HV_TOUCH_ABSENT_SECONDS 5.0
#endif
#ifndef HV_TOUCH_SETUP_SECONDS
#define HV_TOUCH_SETUP_SECONDS 90.0
#endif
#ifndef HV_TOUCH_READY_SECONDS
#define HV_TOUCH_READY_SECONDS 15.0
#endif
static double env_seconds(const char *name, double fallback) {
    const char *v = getenv(name);
    return v && atof(v) > 0 ? atof(v) : fallback;
}
static void reset_locked(void) {
    if (usb.connect) usb.connect(usb.context, 0);
    if (++epoch == 0) epoch = 1;
    queued = 0; memset(&current, 0, sizeof current);
    started = now(); last_helper = 0; picked = 0; taken = 0;
    status = enabled ? HV_TOUCH_WAITING : HV_TOUCH_OFF;
    pthread_cond_broadcast(&changed);
}
/* An expired session is disarmed, not torn down: the touchscreen stays attached and the
   epoch stands, so re-enarming agrees with the companion in one round trip instead of the
   seconds-long USB enumeration a replug costs the pointer. Only a stop, a failure, or a
   transport swap means the detach and the new epoch of a full reset. */
static void disarm_locked(int with) {
    enabled = 0;
    queued = 0; memset(&current, 0, sizeof current);
    started = now(); last_helper = 0; picked = 0; taken = 0;
    status = with;
    pthread_cond_broadcast(&changed);
}
static void expire_locked(void) {
    double t = now();
    /* The guest's own setup runs four phases one after another -- the previous touchscreen
       detaching, the new one attaching, the display associating it, and the desktop adopting
       it -- and the companion reports once, at the end. A single short window therefore ended
       healthy negotiations halfway: the epoch moved on under a helper that was still
       configuring, its READY report was stale, and the app re-enabled on the timeout for ever,
       unplugging and replugging the touchscreen with every attempt (helper.log 2026-12-10:
       command epoch 2..10, each setup dead at the four-second window). The window for a
       companion that has taken the command is long enough for its whole run; one that never
       takes it is absent rather than slow, and still says so promptly. Only the helper's own
       reports keep a ready session alive. Which window applies is a flag, not a picked>started
       comparison: the companion parked in the long poll is woken by the enable itself, and its
       taking can land in the same clock tick as the enable -- the comparison then read false,
       the session kept the five-second absent window, timed out under a helper that was still
       configuring, and the epoch moved on for ever. */
    /* A ready session lives on the companion's reports alone, and its window is
       three seconds: a live companion reports every poll cycle, a dead one is
       still caught promptly, and a momentary stall no longer tears the
       touchscreen out. The sender's old 0.7-second heartbeat here ended healthy
       sessions: it sat behind the app's UI thread, whose gaps are ordinary
       jitter for this transport, so a busy moment ended the session, and the
       reconnect -- a full USB re-setup -- was the "disconnect at a random time".
       A held finger whose sender stopped is the USB device's watchdog's case
       (xhci.c): it lifts the contact; silence with nothing held needs nothing. */
    if (enabled && status == HV_TOUCH_READY &&
        t - last_helper > env_seconds("HV_TOUCH_READY_SECONDS", HV_TOUCH_READY_SECONDS)) {
        fprintf(stderr, "hengevm: native touch: the ready session ended; the Mac's companion went silent %.1f s (epoch %u)\n",
                t - last_helper, epoch);
        disarm_locked(HV_TOUCH_TIMEOUT);
        return;
    }
    /* The guest's own setup runs four phases one after another -- the previous touchscreen
        detaching, the new one attaching, the display associating it, and the desktop adopting
        it -- and the companion reports once, at the end. A single short window therefore ended
        healthy negotiations halfway: the epoch moved on under a helper that was still
        configuring, its READY report was stale, and the app re-enabled on the timeout for ever,
        unplugging and replugging the touchscreen with every attempt (helper.log 2026-12-10:
        command epoch 2..10, each setup dead at the four-second window). The window for a
        companion that has taken the command is long enough for its whole run; one that never
        takes it is absent rather than slow, and still says so promptly. Only the helper's own
        reports keep a ready session alive. Which window applies is a flag, not a picked>started
        comparison: the companion parked in the long poll is woken by the enable itself, and its
        taking can land in the same clock tick as the enable -- the comparison then read false,
        the session kept the five-second absent window, timed out under a helper that was still
        configuring, and the epoch moved on for ever. */
    if (enabled && status == HV_TOUCH_WAITING && t - (taken ? picked : started) >
                        (taken ? env_seconds("HV_TOUCH_SETUP_SECONDS", HV_TOUCH_SETUP_SECONDS)
                               : env_seconds("HV_TOUCH_ABSENT_SECONDS", HV_TOUCH_ABSENT_SECONDS))) {
        disarm_locked(HV_TOUCH_TIMEOUT);
    }
}
uint32_t hv_native_touch_enable(int on) {
    pthread_mutex_lock(&mutex);
    if (on) {
        if (!enabled) {
            if (usb.connected && usb.connected(usb.context)) {
                /* Re-armed, not re-plugged: the touchscreen the last session left
                   attached is still there, and with the epoch standing the companion's
                   next round trip agrees at once — its report-rate and association
                   waits answer on their first look. The replug and its seconds-long
                   enumeration are for a device that is no longer there. */
                queued = 0; memset(&current, 0, sizeof current);
                started = now(); last_helper = 0; picked = 0; taken = 0;
                enabled = 1; status = HV_TOUCH_WAITING;
                pthread_cond_broadcast(&changed);
            } else {
                enabled = 1; reset_locked();
            }
        }
    } else {
        if (enabled || status != HV_TOUCH_OFF) { enabled = 0; reset_locked(); }
    }
    uint32_t value = epoch; pthread_mutex_unlock(&mutex); return value;
}
uint32_t hv_native_touch_reset(void) {
    pthread_mutex_lock(&mutex); reset_locked(); uint32_t value = epoch;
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
    // An unchanged idle frame wakes no one: the companion's long poll holds it.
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
        last_helper = now(); status = value;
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
    if (!queued) {
        struct timespec until; clock_gettime(CLOCK_REALTIME, &until);
        until.tv_nsec += 250000000;
        if (until.tv_nsec >= 1000000000) { until.tv_sec++; until.tv_nsec -= 1000000000; }
        pthread_cond_timedwait(&changed, &mutex, &until); expire_locked();
    }
    if (queued) { current = queue[0]; memmove(queue, queue+1, (--queued)*sizeof(Frame)); }
    /* The companion taking the command is what tells a slow setup from an absent one: from
       here the wait covers the guest's whole four-phase run. Said once per epoch, so the
       engine's log says the companion reached the host at all. The taking is marked when the
       command is SERVED, not when the request arrived: the long poll above wakes on the
       enable itself, so a GET that arrived while touch was off is the one that carries the
       new epoch with enabled true -- marking it at arrival left the session on the absent
       window, and the host timed it out at five seconds under a helper that was still
       configuring, moving the epoch and replugging the touchscreen with every attempt. */
    if (enabled && status == HV_TOUCH_WAITING && !taken) {
        picked = now(); taken = 1;
        fprintf(stderr, "hengevm: native touch: the Mac's companion took the command (epoch %u)\n", epoch);
    }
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
    int accepted = enabled && generation == epoch && usb.connect && usb.connect(usb.context, connected);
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

/* The folder and clipboard a virtual Mac shares with the device it runs on.

   The folder is a small WebDAV server, because macOS has a WebDAV client built in, so it mounts like any
   network drive with nothing to install for that part. The network hands each connection the guest makes to
   10.0.2.4:80 to a Unix socket in the app's own storage: no TCP port is open, so other apps can't reach this.

   /.henge/ is not part of the folder. It has the clipboard, where the helper inside macOS (tools/henge-agent.m)
   waits for the device's clipboard and sends the guest's; the device's status and the requests a helper's menu
   makes; what it takes to install and update the helper; and the optional native-touch companion's input/status
   exchange.

   Locks are accepted but not enforced: macOS only writes to a server that offers them, and there is one client. */
#include "share.h"
#include "native_touch.h"

#include <copyfile.h>
#include <dirent.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <removefile.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define HEAD_MAX (32 * 1024)
#define SMALL_BODY_MAX (16 * 1024 * 1024) /* a clipboard, or a request's XML */
#define TEMP_PREFIX ".henge-put-"

static char root[PATH_MAX];
static char agent_path[PATH_MAX];
static char touch_agent_path[PATH_MAX];
static char audio_tool_path[PATH_MAX];

/* ---- the clipboard ---- */

/* A clipboard is a list of items (HV_CLIP_ITEMS): each a type name, a NUL, its length in decimal, a NUL, then that many
   bytes. Types: "text" (UTF-8), "rtf", "png", "url". The first helper (tools/henge-agent.m) sends and takes plain
   text, which is one "text" item here. */
static pthread_mutex_t clip_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t clip_cond = PTHREAD_COND_INITIALIZER;
static char *device_clip; /* the device's items, for the guest */
static size_t device_clip_len;
static unsigned long device_seq;
static char *guest_clip; /* the guest's items, until the device takes them */
static size_t guest_clip_len;
static time_t agent_seen;
static time_t helper_seen;
static char *status_json; /* the device's status for the helper's menu */
static unsigned long status_seq;
static unsigned requests; /* from the helper: HV_SHARE_PAUSE */
static char *keyboard_source; /* the Mac's input source id, as the helper reports it */
static int keyboard_focus = -1; /* 1: a text field in the Mac has the text, 0: none has, -1: nothing new */
/* The sharing helper's interface version, as its X-Henge-Agent header reports it (0 until a
   helper from before that header, or none yet). Version 1 streams the Mac's Touch Bar. */
static int agent_version;
/* The Touch Bar: the device's switch, the newest strip the helper sent (JPEG), and the touches
   the device made, waiting for the helper's poll. tb_seq moves on every change the poll should
   wake for — the switch, a touch — and each queued touch carries the seq it was given, so a
   poll since N gets just what is new. */
#define TB_TOUCHES 64
static int touchbar_wanted;
/* The Mac's helper has answered the touch bar ask since it was last turned on: the guest's
   Touch Bar simulator is running from that point, so a bar that is not drawn is the guest's
   choice, not a Mac still booting. */
static int tb_answered;
static unsigned long tb_seq;
static struct { unsigned long seq; int phase; double x, y; } tb_touches[TB_TOUCHES];
static int tb_touch_count;
static void *tb_frame;
static size_t tb_frame_len, tb_frame_cap;
static int tb_frame_w, tb_frame_h;
static int tb_frame_fmt; /* 0 the helper's JPEG, 1 the panel's BGR888 rows */
static unsigned long tb_frame_seq, tb_frame_taken;
static unsigned tb_frames_logged; /* reset when the device asks for the bar: a boot's own first lines */
static void (*tb_touch_sink)(void *ctx, int phase, double x, double y);
static void *tb_touch_sink_ctx;
/* Told when a new frame is stored, so the app takes it at once instead of at its next poll.
   A serial queue carries the sink calls, and at most one is queued at a time: the frames
   can come far faster than the app draws them, and the one queued call takes the newest. */
static void (*tb_frame_sink)(void *ctx);
static void *tb_frame_sink_ctx;
static dispatch_queue_t tb_frame_sink_queue;
static dispatch_once_t tb_frame_sink_once;
static int tb_frame_sink_scheduled;

/* The next item at *at, or 0 at the end; -1 if the list is malformed. */
static int clip_next(const char *items, size_t n, size_t *at, const char **type, const char **data, size_t *len) {
    if (*at >= n) return 0;
    const char *t = items + *at, *end = items + n;
    const char *nul = memchr(t, 0, (size_t)(end - t));
    if (!nul || nul == t || nul - t > 32) return -1;
    const char *num = nul + 1, *nul2 = num < end ? memchr(num, 0, (size_t)(end - num)) : NULL;
    if (!nul2 || nul2 == num || nul2 - num > 10) return -1;
    char *stop;
    unsigned long long l = strtoull(num, &stop, 10);
    if (stop != nul2 || l > (unsigned long long)(end - (nul2 + 1))) return -1;
    *type = t, *data = nul2 + 1, *len = (size_t)l;
    *at = (size_t)(nul2 + 1 - items) + (size_t)l;
    return 1;
}

int hv_clip_valid(const void *items, size_t n) {
    size_t at = 0, len;
    const char *type, *data;
    int r, count = 0;
    while ((r = clip_next(items, n, &at, &type, &data, &len)) > 0) count++;
    return r == 0 && count > 0;
}

int hv_clip_find(const void *items, size_t n, const char *want, const char **data, size_t *len) {
    size_t at = 0;
    const char *type;
    while (clip_next(items, n, &at, &type, data, len) > 0)
        if (!strcmp(type, want)) return 1;
    return 0;
}

char *hv_clip_add(char *items, size_t *n, const char *type, const void *data, size_t len) {
    char head[48];
    int h = snprintf(head, sizeof head, "%s%c%zu%c", type, 0, len, 0);
    char *grown = realloc(items, *n + (size_t)h + len + 1);
    if (!grown) return items;
    memcpy(grown + *n, head, (size_t)h);
    memcpy(grown + *n + (size_t)h, data, len);
    *n += (size_t)h + len;
    grown[*n] = 0; /* so a text item alone also reads as a C string after it */
    return grown;
}

void hv_share_set_clipboard_items(const void *items, size_t n) {
    if (!hv_clip_valid(items, n)) return;
    char *copy = malloc(n + 1);
    if (!copy) return;
    memcpy(copy, items, n);
    copy[n] = 0;
    pthread_mutex_lock(&clip_mu);
    free(device_clip);
    device_clip = copy, device_clip_len = n;
    device_seq++;
    pthread_cond_broadcast(&clip_cond);
    pthread_mutex_unlock(&clip_mu);
}

void hv_share_set_clipboard(const char *text) {
    size_t n = 0;
    char *items = hv_clip_add(NULL, &n, "text", text, strlen(text));
    if (items) hv_share_set_clipboard_items(items, n);
    free(items);
}

void *hv_share_take_clipboard_items(size_t *n) {
    pthread_mutex_lock(&clip_mu);
    char *items = guest_clip;
    *n = guest_clip_len;
    guest_clip = NULL, guest_clip_len = 0;
    pthread_mutex_unlock(&clip_mu);
    return items;
}

char *hv_share_take_clipboard(void) {
    size_t n, len;
    char *items = hv_share_take_clipboard_items(&n);
    const char *data;
    char *text = items && hv_clip_find(items, n, "text", &data, &len) ? strndup(data, len) : NULL;
    free(items);
    return text;
}

long hv_share_agent_seen(void) {
    pthread_mutex_lock(&clip_mu);
    time_t last = agent_seen > helper_seen ? agent_seen : helper_seen;
    long ago = last ? (long)(time(NULL) - last) : -1;
    pthread_mutex_unlock(&clip_mu);
    return ago;
}

int hv_share_agent_version(void) {
    pthread_mutex_lock(&clip_mu);
    int version = agent_version;
    pthread_mutex_unlock(&clip_mu);
    return version;
}

void hv_share_set_status(const char *json) {
    pthread_mutex_lock(&clip_mu);
    if (!status_json || strcmp(status_json, json)) {
        free(status_json);
        status_json = strdup(json);
        status_seq++;
        pthread_cond_broadcast(&clip_cond);
    }
    pthread_mutex_unlock(&clip_mu);
}

unsigned hv_share_take_requests(void) {
    pthread_mutex_lock(&clip_mu);
    unsigned r = requests;
    requests = 0;
    pthread_mutex_unlock(&clip_mu);
    return r;
}

void hv_share_set_keyboard_layout(const char *source_id) {
    pthread_mutex_lock(&clip_mu);
    free(keyboard_source);
    keyboard_source = source_id && *source_id ? strdup(source_id) : NULL;
    pthread_mutex_unlock(&clip_mu);
}

char *hv_share_take_keyboard_layout(void) {
    pthread_mutex_lock(&clip_mu);
    char *source = keyboard_source;
    keyboard_source = NULL;
    pthread_mutex_unlock(&clip_mu);
    return source;
}

/* The input method Henge installs in the Mac reports when a text field takes the text and when it
   lets go. The device opens its on-screen keyboard on the first and hides it on the second, so a
   click on a Mac text field brings the keyboard up without pressing the button. */
void hv_share_set_keyboard_focus(int focused) {
    pthread_mutex_lock(&clip_mu);
    keyboard_focus = focused ? 1 : 0;
    pthread_mutex_unlock(&clip_mu);
}

int hv_share_take_keyboard_focus(void) {
    pthread_mutex_lock(&clip_mu);
    int focused = keyboard_focus;
    keyboard_focus = -1;
    pthread_mutex_unlock(&clip_mu);
    return focused;
}

void hv_share_set_touchbar(int on) {
    pthread_mutex_lock(&clip_mu);
    if (!!on != touchbar_wanted) {
        touchbar_wanted = on ? 1 : 0;
        int asked = touchbar_wanted;
        tb_answered = 0;
        tb_seq++;
        tb_touch_count = 0;
        if (touchbar_wanted) tb_frames_logged = 0; /* each ask is a boot: its first frames get their lines */
        if (!touchbar_wanted) {
            /* Off: no strip is left for the next time it is asked for, and the device drops
               the picture it has. */
            free(tb_frame);
            tb_frame = NULL, tb_frame_len = tb_frame_cap = 0, tb_frame_w = tb_frame_h = 0;
            tb_frame_seq++;
        }
        pthread_cond_broadcast(&clip_cond);
        pthread_mutex_unlock(&clip_mu);
        /* The chain's first step, so the log says where a strip that never came stopped. */
        fprintf(stderr, "hengevm: touch bar: the device %s\n", asked ? "asked for the strip" : "stopped asking for the strip");
        return;
    }
    pthread_mutex_unlock(&clip_mu);
}

int hv_share_touchbar_on(void) {
    pthread_mutex_lock(&clip_mu);
    int on = touchbar_wanted;
    pthread_mutex_unlock(&clip_mu);
    return on;
}

int hv_share_touchbar_ready(void) {
    pthread_mutex_lock(&clip_mu);
    int ready = touchbar_wanted && tb_answered;
    pthread_mutex_unlock(&clip_mu);
    return ready;
}
void hv_share_touchbar_touch(int phase, double x, double y) {
    if (phase < 0 || phase > 2) return;
    x = x < 0 ? 0 : x > 1 ? 1 : x;
    y = y < 0 ? 0 : y > 1 ? 1 : y;
    pthread_mutex_lock(&clip_mu);
    if (touchbar_wanted) {
        if (tb_touch_count == TB_TOUCHES) {
            memmove(tb_touches, tb_touches + 1, sizeof tb_touches[0] * (TB_TOUCHES - 1));
            tb_touch_count--;
        }
        tb_touches[tb_touch_count].seq = ++tb_seq;
        tb_touches[tb_touch_count].phase = phase;
        tb_touches[tb_touch_count].x = x;
        tb_touches[tb_touch_count].y = y;
        tb_touch_count++;
        pthread_cond_broadcast(&clip_cond);
    }
    void (*sink)(void *, int, double, double) = tb_touch_sink;
    void *sink_ctx = tb_touch_sink_ctx;
    int wanted = touchbar_wanted;
    pthread_mutex_unlock(&clip_mu);
    /* The emulated panel takes the touch on the spot, so a tap reaches the guest's
       Touch Bar without waiting for a helper poll. The sink must not take the lock. */
    if (wanted && sink) sink(sink_ctx, phase, x, y);
}

void *hv_share_take_touchbar_frame(size_t *n, int *w, int *h, int *fmt) {
    pthread_mutex_lock(&clip_mu);
    void *copy = NULL;
    if (tb_frame && tb_frame_len && tb_frame_seq != tb_frame_taken) {
        copy = malloc(tb_frame_len);
        if (copy) {
            memcpy(copy, tb_frame, tb_frame_len);
            if (n) *n = tb_frame_len;
            if (w) *w = tb_frame_w;
            if (h) *h = tb_frame_h;
            if (fmt) *fmt = tb_frame_fmt;
            tb_frame_taken = tb_frame_seq;
        }
    }
    pthread_mutex_unlock(&clip_mu);
    return copy;
}

/* The newest frame, into the one buffer kept across frames: a frame no different from
   the one already there changes nothing, so a panel that repeats itself does not wake the
   app to decode the same pixels again. Returns 1 when the store changed. */
static int tb_store_frame(const void *p, size_t n, int w, int h, int fmt, int require_on) {
    pthread_mutex_lock(&clip_mu);
    if (require_on && !touchbar_wanted) {
        pthread_mutex_unlock(&clip_mu);
        return 0;
    }
    int changed = 0;
    if (tb_frame && tb_frame_len == n && tb_frame_w == w && tb_frame_h == h && tb_frame_fmt == fmt &&
        memcmp(tb_frame, p, n) == 0) {
        pthread_mutex_unlock(&clip_mu);
        return 0;
    }
    if (tb_frame_cap < n) {
        void *grown = realloc(tb_frame, n);
        if (!grown) {
            pthread_mutex_unlock(&clip_mu);
            return 0;
        }
        tb_frame = grown, tb_frame_cap = n;
    }
    memcpy(tb_frame, p, n);
    tb_frame_len = n, tb_frame_w = w, tb_frame_h = h, tb_frame_fmt = fmt;
    tb_frame_seq++;
    changed = 1;
    pthread_mutex_unlock(&clip_mu);
    return changed;
}

/* Tell the device at once that the store moved on, at most one sink call queued: the
   app's take reads the newest frame, so a burst of guest frames needs only one wake. */
static void tb_notify_sink(void) {
    void (*sink)(void *) = NULL;
    void *ctx = NULL;
    pthread_mutex_lock(&clip_mu);
    sink = tb_frame_sink;
    ctx = tb_frame_sink_ctx;
    pthread_mutex_unlock(&clip_mu);
    if (!sink) return;
    if (__atomic_exchange_n(&tb_frame_sink_scheduled, 1, __ATOMIC_ACQ_REL)) return;
    dispatch_once(&tb_frame_sink_once, ^{
        tb_frame_sink_queue = dispatch_queue_create("henge.tbframe", DISPATCH_QUEUE_SERIAL);
    });
    dispatch_async(tb_frame_sink_queue, ^{
        __atomic_store_n(&tb_frame_sink_scheduled, 0, __ATOMIC_RELEASE);
        sink(ctx);
    });
}

/* The emulated panel's finished strip, from host/vm.c: raw BGR888 rows. The
   device's own store, so the app's polls see it like a helper frame. */
void hv_share_touchbar_panel_frame(int w, int h, const void *bgr, unsigned long n) {
    if (w < 1 || h < 1 || w > 8192 || h > 8192 || !bgr || !n || n > (8u << 20)) return;
    if (!tb_store_frame(bgr, n, w, h, 1, 1)) return;
    if (tb_frames_logged < 2) {
        tb_frames_logged++;
        fprintf(stderr, "hengevm: touch bar: frame %d x %d, %lu bytes (from the panel)\n", w, h, n);
    }
    /* Off the caller's thread (the CPU thread's): the sink is the app's hop to its main
       queue, and a frame must never wait behind the device's work. */
    tb_notify_sink();
}

void hv_share_touchbar_touch_sink(void (*fn)(void *ctx, int phase, double x, double y), void *ctx) {
    pthread_mutex_lock(&clip_mu);
    tb_touch_sink = fn;
    tb_touch_sink_ctx = ctx;
    pthread_mutex_unlock(&clip_mu);
}

void hv_share_touchbar_frame_sink(void (*fn)(void *ctx), void *ctx) {
    pthread_mutex_lock(&clip_mu);
    tb_frame_sink = fn;
    tb_frame_sink_ctx = ctx;
    pthread_mutex_unlock(&clip_mu);
}

/* ---- connections ---- */

typedef struct Conn {
    int fd;
    char buf[64 * 1024]; /* read ahead */
    size_t at, have;
} Conn;

typedef struct Request {
    char method[16];
    char target[HEAD_MAX]; /* as sent, without the query */
    char path[PATH_MAX];   /* decoded */
    char query[128];
    char destination[PATH_MAX]; /* decoded path */
    char if_header[256];
    char content_type[64];
    char helper[32];   /* X-Henge-Helper: the menu bar helper's version, on its requests */
    char agent[16];    /* X-Henge-Agent: the sharing helper's interface version, on its requests */
    long long length;
    int chunked, expect_continue, close, overwrite, depth;
    long long range_from, range_to; /* -1: none */
    long chunk_left;
    int body_done;
} Request;

/* A growing string for XML. */
typedef struct Text {
    char *s;
    size_t len, cap;
} Text;

static void add(Text *t, const char *s, size_t n) {
    if (n > SIZE_MAX - t->len - 1) return;
    size_t need = t->len + n + 1;
    if (need > t->cap) {
        size_t cap = t->cap ? t->cap : 64;
        while (cap < need) {
            if (cap > SIZE_MAX / 2) { cap = need; break; }
            cap *= 2;
        }
        char *grown = realloc(t->s, cap);
        if (!grown) return; /* keep the text built so far */
        t->s = grown;
        t->cap = cap;
    }
    memcpy(t->s + t->len, s, n);
    t->len += n;
    t->s[t->len] = 0;
}

static void adds(Text *t, const char *s) { add(t, s, strlen(s)); }

static void addf(Text *t, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void addf(Text *t, const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    if (n > 0) add(t, line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
}

static void add_xml(Text *t, const char *s) {
    for (; *s; s++) {
        switch (*s) {
        case '&': adds(t, "&amp;"); break;
        case '<': adds(t, "&lt;"); break;
        case '>': adds(t, "&gt;"); break;
        case '"': adds(t, "&quot;"); break;
        default: add(t, s, 1);
        }
    }
}

static void add_url(Text *t, const char *s) {
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-._~/", c)) add(t, s, 1);
        else addf(t, "%%%02X", c);
    }
}

static int send_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        c += w, n -= (size_t)w;
    }
    return 0;
}

static ssize_t conn_read(Conn *c, void *out, size_t n) {
    if (c->at < c->have) {
        size_t take = c->have - c->at < n ? c->have - c->at : n;
        memcpy(out, c->buf + c->at, take);
        c->at += take;
        return (ssize_t)take;
    }
    for (;;) {
        ssize_t r = recv(c->fd, out, n, 0);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

/* A line of a chunked body's framing. */
static int conn_line(Conn *c, char *line, size_t cap) {
    size_t n = 0;
    while (n + 1 < cap) {
        char ch;
        if (conn_read(c, &ch, 1) != 1) return -1;
        if (ch == '\n') {
            if (n && line[n - 1] == '\r') n--;
            line[n] = 0;
            return 0;
        }
        line[n++] = ch;
    }
    return -1;
}

/* The next piece of the request's body: >0 bytes, 0 at its end, <0 if the connection broke. */
static ssize_t body_read(Conn *c, Request *r, void *out, size_t n) {
    if (r->body_done) return 0;
    if (r->chunked) {
        if (r->chunk_left == 0) {
            char line[64];
            if (conn_line(c, line, sizeof line) != 0) return -1;
            if (!line[0] && conn_line(c, line, sizeof line) != 0) return -1; /* the CRLF ending the last chunk */
            r->chunk_left = strtol(line, NULL, 16);
            if (r->chunk_left < 0) return -1;
            if (r->chunk_left == 0) {
                while (conn_line(c, line, sizeof line) == 0 && line[0]) {} /* trailers */
                r->body_done = 1;
                return 0;
            }
        }
        size_t take = (size_t)r->chunk_left < n ? (size_t)r->chunk_left : n;
        ssize_t got = conn_read(c, out, take);
        if (got <= 0) return -1;
        r->chunk_left -= got;
        return got;
    }
    if (r->length <= 0) {
        r->body_done = 1;
        return 0;
    }
    size_t take = (unsigned long long)r->length < n ? (size_t)r->length : n;
    ssize_t got = conn_read(c, out, take);
    if (got <= 0) return -1;
    r->length -= got;
    return got;
}

static void body_ready(Conn *c, Request *r) {
    if (r->expect_continue) {
        r->expect_continue = 0;
        static const char go[] = "HTTP/1.1 100 Continue\r\n\r\n";
        send_all(c->fd, go, sizeof go - 1);
    }
}

/* Reads what is left of a body, so the connection can carry on. Returns -1 if it can't. */
static int body_discard(Conn *c, Request *r) {
    char junk[8192];
    body_ready(c, r);
    for (;;) {
        ssize_t got = body_read(c, r, junk, sizeof junk);
        if (got == 0) return 0;
        if (got < 0) return -1;
    }
}

static char *body_small(Conn *c, Request *r, size_t *len) {
    Text t = {0};
    char piece[16384];
    body_ready(c, r);
    for (;;) {
        ssize_t got = body_read(c, r, piece, sizeof piece);
        if (got < 0 || t.len + (size_t)got > SMALL_BODY_MAX) {
            free(t.s);
            return NULL;
        }
        if (got == 0) break;
        add(&t, piece, (size_t)got);
    }
    add(&t, "", 0);
    *len = t.len;
    return t.s;
}

static int respond(Conn *c, Request *r, int status, const char *reason, const char *headers, const char *body, size_t len) {
    char head[2048];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nServer: Henge\r\nContent-Length: %zu\r\n%s%s\r\n", status, reason, len,
                     headers ? headers : "", r->close ? "Connection: close\r\n" : "");
    if (send_all(c->fd, head, (size_t)n) != 0) return -1;
    return (body && len && strcmp(r->method, "HEAD") != 0) ? send_all(c->fd, body, len) : 0;
}

static int respond_empty(Conn *c, Request *r, int status, const char *reason) {
    return respond(c, r, status, reason, NULL, NULL, 0);
}

/* ---- paths ---- */

static int hex(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* Percent-decodes a URL path, and refuses any that could leave the folder. The result is
   normalized: leading slash, single slashes, no `.` segments, and `/` for the root itself. */
static int decode_path(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (const char *p = in; *p; p++) {
        int c = (unsigned char)*p;
        if (c == '%') {
            if (!p[1] || !p[2]) return -1;
            int a = hex(p[1]), b = hex(p[2]);
            if (a < 0 || b < 0) return -1;
            c = a * 16 + b;
            p += 2;
            if (c == 0) return -1;
        }
        if (n + 1 >= cap) return -1;
        out[n++] = (char)c;
    }
    out[n] = 0;
    if (out[0] != '/') return -1;
    size_t w = 0;
    const char *p = out;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *part = p;
        while (*p && *p != '/') p++;
        size_t len = (size_t)(p - part);
        if (len == 1 && part[0] == '.') continue;
        if (len == 2 && part[0] == '.' && part[1] == '.') return -1;
        out[w++] = '/';
        memmove(out + w, part, len);
        w += len;
    }
    if (!w) out[w++] = '/';
    out[w] = 0;
    return 0;
}

static int local_path(const char *path, char *out, size_t cap) {
    int n = snprintf(out, cap, "%s%s", root, path);
    if (n < 0 || (size_t)n >= cap) return -1;
    while (n > 1 && out[n - 1] == '/') out[--n] = 0;
    return 0;
}

/* Whether a directory component below the share root (the final component excluded) is a
   symbolic link: any such link would let a path leave the folder, as O_NOFOLLOW only guards the
   final component. 1 if one is, 0 if not (or an intermediate is missing), -1 on a bad path. */
static int intermediate_symlink(const char *local) {
    size_t rl = strlen(root);
    if (strncmp(local, root, rl) != 0) return -1;
    const char *p = local + rl;
    while (*p == '/') p++;
    while (*p) {
        while (*p && *p != '/') p++;
        const char *next = p;
        while (*next == '/') next++;
        if (!*next) break; /* the last component itself */
        if ((size_t)(p - local) >= PATH_MAX) return -1;
        char prefix[PATH_MAX];
        memcpy(prefix, local, (size_t)(p - local));
        prefix[p - local] = 0;
        struct stat st;
        if (lstat(prefix, &st) != 0) return errno == ENOENT || errno == ENOTDIR ? 0 : -1;
        if (S_ISLNK(st.st_mode)) return 1;
        p = next;
    }
    return 0;
}

/* ---- the folder ---- */

static void add_entry(Text *t, const char *url_path, const char *name, const struct stat *st, int is_root) {
    int dir = S_ISDIR(st->st_mode);
    char modified[64], created[64];
    struct tm tm;
    gmtime_r(&st->st_mtimespec.tv_sec, &tm);
    strftime(modified, sizeof modified, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    gmtime_r(&st->st_birthtimespec.tv_sec, &tm);
    strftime(created, sizeof created, "%Y-%m-%dT%H:%M:%SZ", &tm);
    adds(t, "<D:response><D:href>");
    add_url(t, url_path);
    if (dir && url_path[strlen(url_path) - 1] != '/') adds(t, "/");
    adds(t, "</D:href><D:propstat><D:prop><D:displayname>");
    add_xml(t, name);
    addf(t, "</D:displayname><D:getlastmodified>%s</D:getlastmodified><D:creationdate>%s</D:creationdate>", modified, created);
    if (dir) {
        adds(t, "<D:resourcetype><D:collection/></D:resourcetype>");
    } else {
        addf(t, "<D:resourcetype/><D:getcontentlength>%lld</D:getcontentlength><D:getcontenttype>application/octet-stream</D:getcontenttype>"
                "<D:getetag>\"%llx-%llx\"</D:getetag>",
             (long long)st->st_size, (unsigned long long)st->st_size, (unsigned long long)st->st_mtimespec.tv_sec);
    }
    adds(t, "<D:supportedlock><D:lockentry><D:lockscope><D:exclusive/></D:lockscope><D:locktype><D:write/></D:locktype></D:lockentry></D:supportedlock>"
            "<D:lockdiscovery/>");
    if (is_root) {
        struct statfs fs;
        if (statfs(root, &fs) == 0) {
            addf(t, "<D:quota-available-bytes>%llu</D:quota-available-bytes><D:quota-used-bytes>%llu</D:quota-used-bytes>",
                 (unsigned long long)fs.f_bavail * fs.f_bsize, (unsigned long long)(fs.f_blocks - fs.f_bfree) * fs.f_bsize);
        }
    }
    adds(t, "</D:prop><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response>");
}

static int do_propfind(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0 || intermediate_symlink(local) != 0)
        return respond_empty(c, r, 404, "Not Found");
    if (lstat(local, &st) != 0 || S_ISLNK(st.st_mode)) return respond_empty(c, r, 404, "Not Found");
    Text t = {0};
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\">");
    const char *slash = strrchr(r->path, '/');
    int is_root = strcmp(r->path, "/") == 0;
    add_entry(&t, r->path, is_root ? "Henge" : (slash && slash[1] ? slash + 1 : r->path), &st, is_root);
    if (S_ISDIR(st.st_mode) && r->depth != 0) {
        DIR *d = opendir(local);
        struct dirent *e;
        while (d && (e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strncmp(e->d_name, TEMP_PREFIX, strlen(TEMP_PREFIX))) continue;
            char child[PATH_MAX], url[PATH_MAX];
            struct stat cs;
            if (snprintf(child, sizeof child, "%s/%s", local, e->d_name) >= (int)sizeof child) continue;
            if (snprintf(url, sizeof url, "%s%s%s", r->path, r->path[strlen(r->path) - 1] == '/' ? "" : "/", e->d_name) >= (int)sizeof url) continue;
            if (lstat(child, &cs) != 0 || !(S_ISREG(cs.st_mode) || S_ISDIR(cs.st_mode))) continue; /* no links out of the folder */
            add_entry(&t, url, e->d_name, &cs, 0);
        }
        if (d) closedir(d);
    }
    adds(&t, "</D:multistatus>");
    int rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    free(t.s);
    return rc;
}

static int do_proppatch(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    Text t = {0};
    adds(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:multistatus xmlns:D=\"DAV:\"><D:response><D:href>");
    add_url(&t, r->path);
    adds(&t, "</D:href><D:propstat><D:prop/><D:status>HTTP/1.1 200 OK</D:status></D:propstat></D:response></D:multistatus>");
    int rc = respond(c, r, 207, "Multi-Status", "Content-Type: application/xml; charset=utf-8\r\n", t.s, t.len);
    free(t.s);
    return rc;
}

static int do_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0 || intermediate_symlink(local) != 0) return respond_empty(c, r, 404, "Not Found");
    int fd = open(local, O_RDONLY | O_NOFOLLOW);
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    if (S_ISDIR(st.st_mode)) {
        close(fd);
        return respond_empty(c, r, 405, "Method Not Allowed");
    }
    long long from = 0, to = st.st_size - 1;
    int partial = 0;
    if (r->range_from >= 0 || r->range_to >= 0) {
        if (r->range_from < 0) { /* the last N bytes */
            from = st.st_size > r->range_to ? st.st_size - r->range_to : 0;
        } else {
            from = r->range_from;
            if (r->range_to >= 0 && r->range_to < to) to = r->range_to;
        }
        if (from >= st.st_size && st.st_size > 0) {
            close(fd);
            char h[80];
            snprintf(h, sizeof h, "Content-Range: bytes */%lld\r\n", (long long)st.st_size);
            return respond(c, r, 416, "Range Not Satisfiable", h, NULL, 0);
        }
        partial = 1;
    }
    long long len = st.st_size ? to - from + 1 : 0;
    char modified[64];
    struct tm tm;
    gmtime_r(&st.st_mtimespec.tv_sec, &tm);
    strftime(modified, sizeof modified, "%a, %d %b %Y %H:%M:%S GMT", &tm);
    char head[1024];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nServer: Henge\r\nContent-Length: %lld\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\n"
                     "Last-Modified: %s\r\nETag: \"%llx-%llx\"\r\n",
                     partial ? "206 Partial Content" : "200 OK", len, modified, (unsigned long long)st.st_size,
                     (unsigned long long)st.st_mtimespec.tv_sec);
    if (partial) n += snprintf(head + n, sizeof head - (size_t)n, "Content-Range: bytes %lld-%lld/%lld\r\n", from, to, (long long)st.st_size);
    n += snprintf(head + n, sizeof head - (size_t)n, "%s\r\n", r->close ? "Connection: close\r\n" : "");
    int rc = send_all(c->fd, head, (size_t)n);
    if (rc == 0 && strcmp(r->method, "HEAD") != 0) {
        static const size_t piece = 256 * 1024;
        char *buf = malloc(piece);
        long long at = from, left = len;
        while (rc == 0 && left > 0) {
            ssize_t got = pread(fd, buf, (size_t)left < piece ? (size_t)left : piece, at);
            if (got <= 0) rc = -1;
            else {
                rc = send_all(c->fd, buf, (size_t)got);
                at += got, left -= got;
            }
        }
        free(buf);
    }
    close(fd);
    return rc;
}

/* Into a temporary file beside it, then renamed, so a transfer cut short leaves the old file alone. */
static int do_put(Conn *c, Request *r) {
    char local[PATH_MAX], temp[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0 || intermediate_symlink(local) != 0) {
        body_discard(c, r);
        return respond_empty(c, r, 403, "Forbidden");
    }
    int existed = stat(local, &st) == 0;
    if (existed && S_ISDIR(st.st_mode)) {
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 405, "Method Not Allowed");
    }
    char *slash = strrchr(local, '/');
    size_t dir_len = (size_t)(slash - local);
    if (snprintf(temp, sizeof temp, "%.*s/" TEMP_PREFIX "XXXXXX", (int)dir_len, local) >= (int)sizeof temp) {
        body_discard(c, r);
        return respond_empty(c, r, 414, "URI Too Long");
    }
    int fd = mkstemp(temp);
    if (fd < 0) {
        int gone = errno == ENOENT;
        if (body_discard(c, r) != 0) return -1;
        return gone ? respond_empty(c, r, 409, "Conflict") : respond_empty(c, r, 507, "Insufficient Storage");
    }
    fchmod(fd, 0644);
    body_ready(c, r);
    static const size_t piece = 256 * 1024;
    char *buf = malloc(piece);
    int full = 0;
    for (;;) {
        ssize_t got = body_read(c, r, buf, piece);
        if (got < 0) { /* the client went away: no response to give */
            close(fd);
            unlink(temp);
            free(buf);
            return -1;
        }
        if (got == 0) break;
        if (!full) {
            for (ssize_t done = 0; done < got;) {
                ssize_t w = write(fd, buf + done, (size_t)(got - done));
                if (w < 0 && errno == EINTR) continue;
                if (w <= 0) {
                    full = 1;
                    break;
                }
                done += w;
            }
        }
    }
    free(buf);
    close(fd);
    if (full || rename(temp, local) != 0) {
        unlink(temp);
        return respond_empty(c, r, 507, "Insufficient Storage");
    }
    return existed ? respond_empty(c, r, 204, "No Content") : respond_empty(c, r, 201, "Created");
}

static int remove_path(const char *local) {
    struct stat st;
    if (lstat(local, &st) != 0) return -1;
    if (S_ISDIR(st.st_mode)) return removefile(local, NULL, REMOVEFILE_RECURSIVE);
    return unlink(local);
}

static int do_delete(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    if (strcmp(r->path, "/") == 0 || local_path(r->path, local, sizeof local) != 0 || intermediate_symlink(local) != 0)
        return respond_empty(c, r, 403, "Forbidden");
    if (remove_path(local) != 0) return errno == ENOENT ? respond_empty(c, r, 404, "Not Found") : respond_empty(c, r, 403, "Forbidden");
    return respond_empty(c, r, 204, "No Content");
}

static int do_mkcol(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    char local[PATH_MAX];
    if (local_path(r->path, local, sizeof local) != 0 || intermediate_symlink(local) != 0)
        return respond_empty(c, r, 403, "Forbidden");
    if (mkdir(local, 0755) == 0) return respond_empty(c, r, 201, "Created");
    if (errno == EEXIST) return respond_empty(c, r, 405, "Method Not Allowed");
    if (errno == ENOENT) return respond_empty(c, r, 409, "Conflict");
    return respond_empty(c, r, 403, "Forbidden");
}

static int do_move_copy(Conn *c, Request *r, int move) {
    if (body_discard(c, r) != 0) return -1;
    char from[PATH_MAX], to[PATH_MAX];
    struct stat st;
    if (!r->destination[0] || strcmp(r->path, "/") == 0 || strcmp(r->destination, "/") == 0 ||
        local_path(r->path, from, sizeof from) != 0 || local_path(r->destination, to, sizeof to) != 0 ||
        intermediate_symlink(from) != 0 || intermediate_symlink(to) != 0)
        return respond_empty(c, r, 400, "Bad Request");
    if (stat(from, &st) != 0) return respond_empty(c, r, 404, "Not Found");
    int existed = stat(to, &st) == 0;
    if (existed && !r->overwrite) return respond_empty(c, r, 412, "Precondition Failed");
    if (existed && strcmp(from, to) != 0 && remove_path(to) != 0) return respond_empty(c, r, 403, "Forbidden");
    int rc = move ? rename(from, to) : copyfile(from, to, NULL, COPYFILE_ALL | COPYFILE_RECURSIVE);
    if (rc != 0) return errno == ENOENT ? respond_empty(c, r, 409, "Conflict") : respond_empty(c, r, 403, "Forbidden");
    return existed ? respond_empty(c, r, 204, "No Content") : respond_empty(c, r, 201, "Created");
}

static int do_lock(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    static unsigned long counter;
    char token[128];
    const char *open_ = strchr(r->if_header, '<'), *end = open_ ? strchr(open_, '>') : NULL;
    if (open_ && end && (size_t)(end - open_) < sizeof token) { /* a refresh keeps its token */
        snprintf(token, sizeof token, "%.*s", (int)(end - open_ - 1), open_ + 1);
    } else {
        snprintf(token, sizeof token, "opaquelocktoken:henge-%lx-%lx", (unsigned long)time(NULL), __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED));
    }
    int status = 200;
    char local[PATH_MAX];
    struct stat st;
    if (local_path(r->path, local, sizeof local) != 0 || intermediate_symlink(local) != 0) return respond_empty(c, r, 403, "Forbidden");
    if (lstat(local, &st) != 0) { /* locking a name that isn't there makes an empty file */
        int fd = open(local, O_CREAT | O_WRONLY | O_NOFOLLOW, 0644);
        if (fd < 0) return respond_empty(c, r, 409, "Conflict");
        close(fd);
        status = 201;
    }
    Text t = {0};
    addf(&t, "<?xml version=\"1.0\" encoding=\"utf-8\"?><D:prop xmlns:D=\"DAV:\"><D:lockdiscovery><D:activelock>"
             "<D:locktype><D:write/></D:locktype><D:lockscope><D:exclusive/></D:lockscope><D:depth>0</D:depth>"
             "<D:timeout>Second-3600</D:timeout><D:locktoken><D:href>%s</D:href></D:locktoken></D:activelock></D:lockdiscovery></D:prop>",
         token);
    char headers[256];
    snprintf(headers, sizeof headers, "Content-Type: application/xml; charset=utf-8\r\nLock-Token: <%s>\r\n", token);
    int rc = respond(c, r, status, status == 201 ? "Created" : "OK", headers, t.s, t.len);
    free(t.s);
    return rc;
}

/* ---- /.henge/ ---- */

/* What "curl -s http://10.0.2.4/.henge/install | sh" runs in macOS: Guest Tools (tools/henge-agent.m), an
   invisible app in ~/Applications that opens at login from its login item (SMAppService, main app, so
   General > Login Items lists it under Open at Login). It mounts the shared folder, follows the
   clipboard and supervises the optional native-touch companion. The command also removes Henge Helper,
   the menu bar app an earlier build installed, and its login item, and the LaunchAgent the sharing
   helper used to run from: the sharing helper has to be the only thing pumping the clipboard, and
   either job would keep a second one alive. */
static const char install_script[] =
    "#!/bin/sh\n"
    "D=\"$HOME/Library/Application Support/Henge\"\n"
    "P=\"$HOME/Library/LaunchAgents/com.henge.agent.plist\"\n"
    "W=\"$D/start-helper.sh\"\n"
    "mkdir -p \"$D\" \"$HOME/Applications\" \"$HOME/Library/LaunchAgents\"\n"
    /* Henge Helper, from a build that still had it: bootout ends its login item, the plist stops launchd
       starting it again, and the app is removed. A helper of that build started by hand is ended below. */
    "launchctl bootout \"gui/$(id -u)/com.henge.helper\" 2>/dev/null\n"
    "rm -f \"$HOME/Library/LaunchAgents/com.henge.helper.plist\"\n"
    "rm -rf \"$HOME/Applications/Henge Helper.app\"\n"
    /* The sharing helper ran from a LaunchAgent: General > Login Items listed it in App Background
       Activity as a background item, not as an app that opens at login, and the job's plist named
       its program. The app is its own login item now (SMAppService, main app), so the job is booted
       out and its plist removed. A helper started by hand (the set up command's) is not the
       job's process, so bootout leaves it: one left over would keep
       the touch companion (and its USB claim) alive beside the one this run starts, and the guest
       would then have two. Henge Helper, the menu bar app an earlier build started, is ended the
       same way: it and this helper would each pump the clipboard. Ended by path, before the
       update. */
    "launchctl bootout \"gui/$(id -u)/com.henge.agent\" 2>/dev/null\n"
    "rm -f \"$P\"\n"
    "for p in 'Henge Helper.app/Contents/MacOS/Henge Helper' 'Henge Touch Agent.app/Contents/MacOS/henge-touch-agent' 'Henge Sharing Agent.app/Contents/MacOS/henge-agent' \"$D/henge-agent\"; do\n"
    "  pkill -f \"$p\" 2>/dev/null || true\n"
    "done\n"
    "curl -fsS http://" HV_SHARE_ADDR "/.henge/agent | gunzip > \"$D/henge-agent\" || { echo 'Could not reach Henge.'; exit 1; }\n"
    "chmod 755 \"$D/henge-agent\"\n"
    "T=$(mktemp -d \"$D/touch-update.XXXXXX\") || exit 1\n"
    "if curl -fsS http://" HV_SHARE_ADDR "/.henge/touch-agent -o \"$T/helper.tar.gz\" && tar -xzf \"$T/helper.tar.gz\" -C \"$T\" && codesign --verify --strict \"$T/Henge Touch Agent.app\" && { [ ! -d \"$T/Henge Sharing Agent.app\" ] || codesign --verify --strict \"$T/Henge Sharing Agent.app\"; }; then\n"
    "  rm -rf \"$D/Henge Touch Agent.app\"\n"
    "  mv \"$T/Henge Touch Agent.app\" \"$D/Henge Touch Agent.app\"\n"
    "  rm -f \"$D/henge-touch-agent\"\n"
    "  if [ -d \"$T/Henge Sharing Agent.app\" ] && codesign --verify --strict \"$T/Henge Sharing Agent.app\"; then\n"
    "    rm -rf \"$HOME/Applications/Henge Sharing Agent.app\" \"$D/Henge Sharing Agent.app\"\n"
    "    mv \"$T/Henge Sharing Agent.app\" \"$HOME/Applications/Henge Sharing Agent.app\"\n"
    "  fi\n"
    "  if [ -d \"$T/Henge Input.app\" ] && codesign --verify --strict \"$T/Henge Input.app\"; then\n"
    "    rm -rf \"$D/Henge Input.app\"\n"
    "    mv \"$T/Henge Input.app\" \"$D/Henge Input.app\"\n"
    "  fi\n"
    "else echo \"Touch helper update failed; keeping the previous helper.\"; fi\n"
    "rm -rf \"$T\"\n"
    /* An input method opens the device's keyboard when a Mac text field takes the text. macOS
       lists a third-party input method only when its bundle id contains "inputmethod", its
       connection name is "<bundle id>_Connection", and its entries are in the enabled list in
       com.apple.inputsources -- TISEnableInputSource returns noErr on macOS 15 and later without
       saving that list. The input method writes those entries itself (--enable and the login
       agent); replacing the bundle makes macOS rebuild its input source list, so the cache is
       cleared and the menu agent stopped before registering, and the LaunchAgent keeps the input
       method running because imklaunchagent may refuse an ad-hoc signed bundle. It publishes the
       IMK service itself and enables and selects Henge Input once after login, retrying while
       the input system settles. Nothing else depends on it: if the Mac refuses it, the keyboard
       button still does the same. */
    "IM=\"$HOME/Library/Input Methods\"\n"
    "if [ -d \"$D/Henge Input.app\" ] && codesign --verify --strict \"$D/Henge Input.app\" 2>/dev/null; then\n"
    "  launchctl bootout \"gui/$(id -u)/dev.henge.inputmethod\" 2>/dev/null || true\n"
    "  pkill -f \"$IM/Henge Input.app/Contents/MacOS/henge-input\" 2>/dev/null || true\n"
    "  mkdir -p \"$IM\"\n"
    "  rm -rf \"$IM/Henge Input.app\"\n"
    "  cp -R \"$D/Henge Input.app\" \"$IM/Henge Input.app\"\n"
    "  CACHE=$(getconf DARWIN_USER_CACHE_DIR 2>/dev/null)\n"
    "  if [ -n \"$CACHE\" ]; then\n"
    "    rm -f \"$CACHE\"com.apple.IntlDataCache.le* \"$CACHE\"com.apple.Keyboard-Settings.extension/com.apple.IntlDataCache.le* 2>/dev/null\n"
    "  fi\n"
    "  killall TextInputMenuAgent 2>/dev/null || true\n"
    "  pkill -KILL -x CursorUIViewService 2>/dev/null || true\n"
    "  pkill -KILL -x TextInputSwitcher 2>/dev/null || true\n"
    "  sleep 2\n"
    "  RC=0\n"
    "  \"$IM/Henge Input.app/Contents/MacOS/henge-input\" --enable || RC=$?\n"
    "  killall TextInputMenuAgent 2>/dev/null || true\n"
    "  IL=\"$HOME/Library/LaunchAgents/dev.henge.inputmethod.plist\"\n"
    "  cat > \"$IL\" <<EOF\n"
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>\n"
    "<key>Label</key><string>dev.henge.inputmethod</string>\n"
    "<key>ProgramArguments</key><array><string>$IM/Henge Input.app/Contents/MacOS/henge-input</string></array>\n"
    "<key>RunAtLoad</key><true/>\n"
    "<key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>\n"
    "<key>LimitLoadToSessionType</key><string>Aqua</string>\n"
    "<key>ProcessType</key><string>Interactive</string>\n"
    "</dict></plist>\n"
    "EOF\n"
    "  launchctl bootstrap \"gui/$(id -u)\" \"$IL\" 2>/dev/null || launchctl load -w \"$IL\" 2>/dev/null || true\n"
    "  if [ \"$RC\" = 0 ]; then\n"
    "    echo \"Henge Input is installed. If the Mac asks to allow it, choose Allow; if the keyboard does not open by itself, log out and back in once.\"\n"
    "  else\n"
    "    echo \"Henge Input is installed but not registered: the keyboard button still works.\"\n"
    "  fi\n"
    "fi\n"
    "rm -f \"$W\"\n"
    /* Guest Tools is an app that opens at login as one, not a background item: the app bundle
       in ~/Applications registers itself with ServiceManagement (SMAppService, main app), and
       macOS opens it, hidden (LSUIElement in its Info.plist), at every later login; General >
       Login Items lists it under Open at Login as Henge Sharing Agent. Only the main app can
       register itself, so the binary of that bundle is the one that asks. An ad-hoc signed
       bundle is enough for SMAppService; it is registered with LaunchServices first, so the
       app is known by its name. */
    "APP=\"$HOME/Applications/Henge Sharing Agent.app\"\n"
    "AG=\"$D/henge-agent\"\n"
    "if [ -x \"$APP/Contents/MacOS/henge-agent\" ] && codesign --verify --strict \"$APP\" 2>/dev/null; then\n"
    "  AG=\"$APP/Contents/MacOS/henge-agent\"\n"
    "  /System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/Versions/A/Support/lsregister -f \"$APP\" 2>/dev/null || true\n"
    "fi\n"
    /* One word back from the binary is the login item's state: enabled (it opens at later logins),
       requires-approval (registered, the user has not allowed it in Login Items), not-registered
       or not-found (registering did not take), failed, or unsupported (no app bundle, or no
       SMAppService). */
    "LI=\"\"\n"
    "if [ \"$AG\" = \"$APP/Contents/MacOS/henge-agent\" ]; then LI=$(\"$AG\" --login-item-enable 2>/dev/null); fi\n"
    "if [ \"$LI\" = 'enabled' ]; then\n"
    "  echo 'Guest Tools is in Open at Login (System Settings, General, Login Items): it starts with the Mac, hidden, as Henge Sharing Agent.'\n"
    "elif [ \"$LI\" = 'requires-approval' ]; then\n"
    "  echo 'Guest Tools is waiting in System Settings, General, Login Items: turn Henge Sharing Agent on under Open at Login, then it starts with the Mac.'\n"
    "elif [ \"$LI\" = 'unsupported' ] || [ -z \"$LI\" ]; then\n"
    "  echo 'Guest Tools could not become a login item here: the Henge Sharing Agent app did not install, or this Mac has no Open at Login. It runs in this session only.'\n"
    "else\n"
    "  echo \"Guest Tools is not in Open at Login ($LI): System Settings, General, Login Items, allow Henge Sharing Agent, then run this command again.\"\n"
    "fi\n"
    /* macOS opens a main app at the next login, not when it is registered, so the helper is
       started here for this session. One already running (the login item's own, or a helper of
       an earlier install) is left alone. The helper takes a lock, so a second copy that starts
       at the same time leaves instead of pumping the clipboard twice. */
    "if ! pgrep -f 'Henge Sharing Agent.app/Contents/MacOS/henge-agent' >/dev/null 2>&1 && ! pgrep -f \"$D/henge-agent\" >/dev/null 2>&1; then\n"
    "  echo 'Starting Guest Tools in this session.'\n"
    "  nohup \"$AG\" >/dev/null 2>&1 &\n"
    "  n=0\n"
    "  while [ $n -lt 5 ]; do\n"
    "    pgrep -f 'Henge Sharing Agent.app/Contents/MacOS/henge-agent' >/dev/null 2>&1 && break\n"
    "    pgrep -f \"$D/henge-agent\" >/dev/null 2>&1 && break\n"
    "    n=$((n + 1))\n"
    "    sleep 1\n"
    "  done\n"
    "fi\n"
    "if [ ! -x \"$D/Henge Touch Agent.app/Contents/MacOS/henge-touch-agent\" ]; then\n"
    "  echo 'The touch helper did not install: this build carries no signed Henge Touch Agent.app.'\n"
    "else\n"
    /* The helper launches the companion from its own thread once AppKit is up, and on an
       emulated Mac that can take longer than a few seconds. One fixed sleep then called a
       helper that was still starting "not running", and running the command again only
       restarted it into the same race. Wait for it, and name the half that is missing. */
    "  n=0\n"
    "  while [ \"$n\" -lt 30 ]; do\n"
    "    pgrep -f 'Henge Touch Agent.app/Contents/MacOS/henge-touch-agent' >/dev/null 2>&1 && break\n"
    "    n=$((n + 1))\n"
    "    sleep 1\n"
    "  done\n"
    "  if pgrep -f 'Henge Touch Agent.app/Contents/MacOS/henge-touch-agent' >/dev/null 2>&1; then\n"
    "    echo 'Native touch helper is running.'\n"
    "  elif pgrep -f 'Henge Sharing Agent.app/Contents/MacOS/henge-agent' >/dev/null 2>&1 || pgrep -f \"$D/henge-agent\" >/dev/null 2>&1; then\n"
    "    echo 'Guest Tools is running but did not start the touch companion: log out and back in, then run this command again.'\n"
    "    tail -n 8 \"$D/helper.log\" 2>/dev/null | sed 's/^/  /'\n"
    "  else\n"
    "    echo 'Guest Tools is not running: allow Henge Sharing Agent in System Settings, General, Login Items, then run this command again.'\n"
    "    tail -n 8 \"$D/helper.log\" 2>/dev/null | sed 's/^/  /'\n"
    "  fi\n"
    "fi\n"
    /* The Touch Bar on macOS 27: the guest's own TouchBarServer never starts by itself — the
       DFR wake the helper sends is a no-op there, and the emulated panel can only be claimed
       once the server runs. It is an on-demand launchd service; the helper pokes its Mach
       service from the session, and this kickstart is the root-privileged way in for the set
       up session (one password prompt, which the lighten command already asks for). If the
       kickstart is refused, the helper's poke carries on and says so in the log. */
    "echo \"Starting the Touch Bar server (asks for the Mac's password)...\"\n"
    "sudo launchctl kickstart system/com.apple.touchbarserver 2>/dev/null || "
    "echo '  The Touch Bar server could not be started here; Guest Tools tries on its own while the strip is asked for.'\n"
    "echo 'Henge is set up. You can close this window.'\n";

/* What "curl -s http://10.0.2.4/.henge/lighten | sh" runs in macOS: less background work and drawing, for a Mac
   whose CPUs are emulated: less animation and drawing, and no automatic downloads of macOS updates (the Mac's
   password once; what it was is kept in net.henge.lighten for the undo; checks and security files stay on). Apple's own background agents can't be turned off with System Integrity Protection on
   (launchctl disable of gui/ agents did not survive a log out on the Mac bench, 2026-11-08), so it doesn't try.
   Reduce Motion and Reduce Transparency need System Settings (a script can't write com.apple.universalaccess).
   Nothing reads the script's own stdin (sh is reading the script from it). */
static const char lighten_script[] =
    "#!/bin/sh\n"
    "echo 'Making macOS lighter for Henge...'\n"
    "defaults write com.apple.universalaccess reduceMotion -bool true 2>/dev/null </dev/null || "
    "echo '  Reduce Motion: turn it on in System Settings, Accessibility, Motion.'\n"
    "defaults write com.apple.universalaccess reduceTransparency -bool true 2>/dev/null </dev/null || "
    "echo '  Reduce Transparency: turn it on in System Settings, Accessibility, Display.'\n"
    "defaults write -g NSAutomaticWindowAnimationsEnabled -bool false </dev/null\n"
    "defaults write -g NSWindowResizeTime -float 0.001 </dev/null\n"
    "defaults write com.apple.dock launchanim -bool false </dev/null\n"
    "defaults -currentHost write com.apple.screensaver idleTime -int 0 </dev/null\n"
    "defaults write com.apple.WindowManager StandardHideWidgets -int 1 </dev/null\n"
    "defaults write com.apple.WindowManager StageManagerHideWidgets -int 1 </dev/null\n"
    "W=\"/System/Library/Desktop Pictures/Solid Colors/Black.png\"\n"
    "[ -f \"$W\" ] || W=$(ls \"/System/Library/Desktop Pictures/Solid Colors/\"*.png 2>/dev/null | head -1)\n"
    "if [ -n \"$W\" ]; then\n"
    "  osascript -l JavaScript - \"$W\" >/dev/null 2>&1 <<'JS'\n"
    "ObjC.import('AppKit');\n"
    "function run(argv) {\n"
    "  var url = $.NSURL.fileURLWithPath(argv[0]), screens = $.NSScreen.screens;\n"
    "  for (var i = 0; i < screens.count; i++)\n"
    "    $.NSWorkspace.sharedWorkspace.setDesktopImageURLForScreenOptionsError(url, screens.objectAtIndex(i), $({}), null);\n"
    "}\n"
    "JS\n"
    "fi\n"
    "killall Dock 2>/dev/null\n"
    "echo 'Done: window and Dock animations, desktop widgets, the screen saver and a moving wallpaper are off.'\n"
    "echo 'Also turn on Reduce Motion and Reduce Transparency: System Settings, Accessibility.'\n"
    "F=/Library/Preferences/com.apple.SoftwareUpdate\n"
    "echo 'Last: turning off automatic downloads of macOS updates, which needs the password of this Mac.'\n"
    "echo 'Nothing shows as you type it. To leave updates as they are, press Control-C.'\n"
    "OLD=$(defaults read $F AutomaticDownload 2>/dev/null </dev/null) || OLD=none\n"
    "trap : INT\n"
    "if sudo sh -c \"defaults write $F AutomaticDownload -bool false && { killall softwareupdated 2>/dev/null; :; }\" </dev/null; then\n"
    "  defaults read net.henge.lighten AutomaticDownload >/dev/null 2>&1 </dev/null || "
    "defaults write net.henge.lighten AutomaticDownload -string \"$OLD\" </dev/null\n"
    "  echo 'Done: macOS does not download updates by itself. Look for them in System Settings, General, Software Update.'\n"
    "else\n"
    "  echo 'Automatic downloads of updates are as they were.'\n"
    "fi\n"
    "trap - INT\n"
    "echo 'Log out and back in for all of it to take effect. To undo: curl -s http://" HV_SHARE_ADDR "/.henge/unlighten | sh'\n";

/* And back. The wallpaper stays as it is: pick one in System Settings. */
static const char unlighten_script[] =
    "#!/bin/sh\n"
    "defaults write com.apple.universalaccess reduceMotion -bool false 2>/dev/null </dev/null\n"
    "defaults write com.apple.universalaccess reduceTransparency -bool false 2>/dev/null </dev/null\n"
    "defaults delete -g NSAutomaticWindowAnimationsEnabled 2>/dev/null </dev/null\n"
    "defaults delete -g NSWindowResizeTime 2>/dev/null </dev/null\n"
    "defaults delete com.apple.dock launchanim 2>/dev/null </dev/null\n"
    "defaults -currentHost delete com.apple.screensaver idleTime 2>/dev/null </dev/null\n"
    "defaults write com.apple.WindowManager StandardHideWidgets -int 0 </dev/null\n"
    "defaults write com.apple.WindowManager StageManagerHideWidgets -int 0 </dev/null\n"
    "killall Dock 2>/dev/null\n"
    "F=/Library/Preferences/com.apple.SoftwareUpdate\n"
    "if OLD=$(defaults read net.henge.lighten AutomaticDownload 2>/dev/null </dev/null); then\n"
    "  case $OLD in none) C=\"defaults delete $F AutomaticDownload\";; 0) C=:;; *) C=\"defaults write $F AutomaticDownload -bool true\";; esac\n"
    "  echo 'Automatic downloads of updates go back too, which needs the password of this Mac.'\n"
    "  trap : INT\n"
    "  if sudo sh -c \"$C; killall softwareupdated 2>/dev/null; :\" </dev/null; then\n"
    "    defaults delete net.henge.lighten AutomaticDownload </dev/null\n"
    "  else\n"
    "    echo 'Not changed: automatic downloads of updates are still off.'\n"
    "  fi\n"
    "  trap - INT\n"
    "fi\n"
    "echo 'Back as it was, apart from the wallpaper (System Settings, Wallpaper).'\n"
    "echo 'Log out and back in (or restart) for all of it to take effect.'\n";

static int serve_resource(Conn *c, Request *r, const char *path) {
    if (body_discard(c, r) != 0) return -1;
    int fd = path[0] ? open(path, O_RDONLY) : -1;
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0) close(fd);
        return respond_empty(c, r, 404, "Not Found");
    }
    char *data = malloc((size_t)st.st_size);
    ssize_t got = data ? pread(fd, data, (size_t)st.st_size, 0) : -1;
    close(fd);
    int rc = got == st.st_size ? respond(c, r, 200, "OK", "Content-Type: application/octet-stream\r\n", data, (size_t)got)
                               : respond_empty(c, r, 500, "Internal Server Error");
    free(data);
    return rc;
}

/* Called with clip_mu held, by any request from a helper. */
static void heard_from(const Request *r) {
    if (r->helper[0]) helper_seen = time(NULL);
    else {
        agent_seen = time(NULL);
        /* The version of the helper that is answering: a helper from before the Touch Bar
           streams sends no X-Henge-Agent header, so its requests read as version 0 even
           beside a newer one that reported 1 on another Mac before. */
        agent_version = r->agent[0] ? atoi(r->agent) : 0;
    }
}

/* Waits (clip_mu held) until *seq is past since, at most 25 s. */
static void wait_past(const unsigned long *seq, unsigned long since) {
    struct timespec until;
    struct timeval now;
    gettimeofday(&now, NULL);
    until.tv_sec = now.tv_sec + 25;
    until.tv_nsec = now.tv_usec * 1000;
    while (*seq <= since && pthread_cond_timedwait(&clip_cond, &clip_mu, &until) != ETIMEDOUT) {}
}

static unsigned long since_of(const Request *r) {
    const char *q = strstr(r->query, "since=");
    return q ? strtoul(q + 6, NULL, 10) : 0;
}

/* GET ?since=N waits up to 25 s for a newer clipboard than N; with items=1 it is the list of items
   (HV_CLIP_ITEMS), else its text alone, for the first helper. */
static int clipboard_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    unsigned long since = since_of(r);
    int items = strstr(r->query, "items=1") != NULL;
    pthread_mutex_lock(&clip_mu);
    heard_from(r);
    wait_past(&device_seq, since);
    heard_from(r);
    unsigned long seq = device_seq;
    char *body = NULL;
    size_t len = 0;
    if (seq > since && device_clip) {
        const char *data;
        if (items) {
            body = malloc(device_clip_len);
            if (body) memcpy(body, device_clip, device_clip_len), len = device_clip_len;
        } else if (hv_clip_find(device_clip, device_clip_len, "text", &data, &len)) {
            body = strndup(data, len);
        }
    }
    pthread_mutex_unlock(&clip_mu);
    char headers[128];
    snprintf(headers, sizeof headers, "X-Henge-Seq: %lu\r\n%s", seq, items ? "Content-Type: " HV_CLIP_ITEMS "\r\n" : "");
    int rc = body ? respond(c, r, 200, "OK", headers, body, len) : respond(c, r, 204, "No Content", headers, NULL, 0);
    free(body);
    return rc;
}

/* PUT: items (Content-Type HV_CLIP_ITEMS) or plain text. */
static int clipboard_put(Conn *c, Request *r) {
    size_t len = 0;
    char *body = body_small(c, r, &len);
    if (!body) return -1;
    char *items = NULL;
    size_t n = 0;
    if (!strncasecmp(r->content_type, HV_CLIP_ITEMS, strlen(HV_CLIP_ITEMS))) {
        if (!hv_clip_valid(body, len)) {
            free(body);
            return respond_empty(c, r, 400, "Bad Request");
        }
        items = body, n = len;
    } else {
        items = hv_clip_add(NULL, &n, "text", body, len);
        free(body);
    }
    pthread_mutex_lock(&clip_mu);
    free(guest_clip);
    guest_clip = items, guest_clip_len = n;
    heard_from(r);
    pthread_mutex_unlock(&clip_mu);
    return respond_empty(c, r, 204, "No Content");
}

/* GET ?since=N: the device's status (JSON) once it is newer than N, waiting up to 25 s. */
static int status_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    unsigned long since = since_of(r);
    pthread_mutex_lock(&clip_mu);
    heard_from(r);
    wait_past(&status_seq, since);
    heard_from(r);
    unsigned long seq = status_seq;
    char *json = seq > since && status_json ? strdup(status_json) : NULL;
    pthread_mutex_unlock(&clip_mu);
    char headers[96];
    snprintf(headers, sizeof headers, "X-Henge-Seq: %lu\r\nContent-Type: application/json\r\n", seq);
    int rc = json ? respond(c, r, 200, "OK", headers, json, strlen(json)) : respond(c, r, 204, "No Content", headers, NULL, 0);
    free(json);
    return rc;
}

/* GET ?since=N: waits up to 25 s for the Touch Bar switch to change or a touch to come in,
   then the switch's state and every touch newer than N. A `since` past anything the server
   could have reached (the helper's first ask) is answered at once with the state alone, for
   its seq to start from. */
static int touchbar_get(Conn *c, Request *r) {
    if (body_discard(c, r) != 0) return -1;
    unsigned long since = since_of(r);
    pthread_mutex_lock(&clip_mu);
    heard_from(r);
    int asked = touchbar_wanted && !tb_answered;
    if (touchbar_wanted) tb_answered = 1;
    if (since < (1ul << 60)) wait_past(&tb_seq, since);
    heard_from(r);
    unsigned long seq = tb_seq;
    Text t = {0};
    addf(&t, "{\"on\":%d,\"touches\":[", touchbar_wanted);
    if (seq > since) {
        int first = 1;
        for (int i = 0; i < tb_touch_count; i++) {
            if (tb_touches[i].seq <= since) continue;
            addf(&t, "%s[%d,%.4f,%.4f]", first ? "" : ",", tb_touches[i].phase, tb_touches[i].x, tb_touches[i].y);
            first = 0;
        }
    }
    addf(&t, "]}");
    pthread_mutex_unlock(&clip_mu);
    if (asked) fprintf(stderr, "hengevm: touch bar: the Mac's helper asked for the strip\n");
    char headers[80];
    snprintf(headers, sizeof headers, "X-Henge-Seq: %lu\r\nContent-Type: application/json\r\n", seq);
    int rc = respond(c, r, 200, "OK", headers, t.s, t.len);
    free(t.s);
    return rc;
}

/* PUT or POST ?w=W&h=H: the strip the Mac's system drew, as JPEG; the newest wins. */
static int touchbar_frame_put(Conn *c, Request *r) {
    int w = 0, h = 0;
    const char *q = strstr(r->query, "w=");
    if (q) w = atoi(q + 2);
    q = strstr(r->query, "h=");
    if (q) h = atoi(q + 2);
    size_t n = 0;
    char *body = body_small(c, r, &n);
    if (!body) return respond_empty(c, r, 400, "Bad Request");
    if (n == 0 || n > (4u << 20) || w < 1 || h < 1 || w > 8192 || h > 8192) {
        free(body);
        return respond_empty(c, r, 400, "Bad Request");
    }
    int changed = tb_store_frame(body, n, w, h, 0, 0);
    free(body);
    pthread_mutex_lock(&clip_mu);
    heard_from(r);
    pthread_mutex_unlock(&clip_mu);
    if (changed && tb_frames_logged < 2) { /* the first frames only: at ten a second the rest would fill the log */
        tb_frames_logged++;
        fprintf(stderr, "hengevm: touch bar: frame %d x %d, %zu bytes\n", w, h, n);
    }
    if (changed) tb_notify_sink();
    return respond_empty(c, r, 204, "No Content");
}

/* POST: the helper asks for something the device does (HV_SHARE_*); the latest of two opposites wins. */
static int request_post(Conn *c, Request *r, unsigned what) {
    if (body_discard(c, r) != 0) return -1;
    if (!what) return respond_empty(c, r, 400, "Bad Request");
    static const unsigned pairs[][2] = {{HV_SHARE_SHOW_CONTROLS, HV_SHARE_HIDE_CONTROLS}, {HV_SHARE_AUTOHIDE_ON, HV_SHARE_AUTOHIDE_OFF}};
    pthread_mutex_lock(&clip_mu);
    for (int k = 0; k < 2; k++) {
        if (what & pairs[k][0]) requests &= ~pairs[k][1];
        if (what & pairs[k][1]) requests &= ~pairs[k][0];
    }
    requests |= what;
    heard_from(r);
    pthread_mutex_unlock(&clip_mu);
    return respond_empty(c, r, 204, "No Content");
}

static int serve_henge(Conn *c, Request *r) {
    const char *what = r->path + strlen("/.henge/");
    if (!strcmp(what, "install") && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", install_script, sizeof install_script - 1);
    }
    if ((!strcmp(what, "lighten") || !strcmp(what, "unlighten")) && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        const char *s = what[0] == 'l' ? lighten_script : unlighten_script;
        return respond(c, r, 200, "OK", "Content-Type: text/plain\r\n", s, strlen(s));
    }
    if (!strcmp(what, "agent") && !strcmp(r->method, "GET")) return serve_resource(c, r, agent_path);
    if (!strcmp(what, "touch-agent") && !strcmp(r->method, "GET")) return serve_resource(c, r, touch_agent_path);
    if (!strcmp(what, "status") && !strcmp(r->method, "GET")) return status_get(c, r);
    if (!strcmp(what, "pause") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) return request_post(c, r, HV_SHARE_PAUSE);
    if (!strcmp(what, "controls") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) { /* ?do=show|hide|autohide-on|autohide-off */
        const char *d = strstr(r->query, "do=");
        d = d ? d + 3 : "";
        unsigned bit = !strncmp(d, "show", 4) ? HV_SHARE_SHOW_CONTROLS : !strncmp(d, "hide", 4) ? HV_SHARE_HIDE_CONTROLS
                     : !strncmp(d, "autohide-on", 11) ? HV_SHARE_AUTOHIDE_ON : !strncmp(d, "autohide-off", 12) ? HV_SHARE_AUTOHIDE_OFF : 0;
        return request_post(c, r, bit);
    }
    if (!strcmp(what, "keyboard") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) { /* the Mac's input source id, as plain text */
        size_t n = 0;
        char *body = body_small(c, r, &n);
        if (!body) return respond_empty(c, r, 400, "Bad Request");
        if (n == 0 || n > 127 || memchr(body, 0, n)) { free(body); return respond_empty(c, r, 400, "Bad Request"); }
        hv_share_set_keyboard_layout(body);
        free(body);
        pthread_mutex_lock(&clip_mu);
        heard_from(r);
        pthread_mutex_unlock(&clip_mu);
        return respond_empty(c, r, 204, "No Content");
    }
    if (!strcmp(what, "focus") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) { /* "1" or "0", from the input method in the Mac */
        size_t n = 0;
        char *body = body_small(c, r, &n);
        if (!body) return respond_empty(c, r, 400, "Bad Request");
        if (n != 1 || (body[0] != '0' && body[0] != '1')) { free(body); return respond_empty(c, r, 400, "Bad Request"); }
        hv_share_set_keyboard_focus(body[0] == '1');
        free(body);
        pthread_mutex_lock(&clip_mu);
        heard_from(r);
        pthread_mutex_unlock(&clip_mu);
        return respond_empty(c, r, 204, "No Content");
    }
    if (!strcmp(what, "audio-routing") && !strcmp(r->method, "GET")) return serve_resource(c, r, audio_tool_path);
    if (!strcmp(what, "native-touch-usb") && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        char json[160]; size_t n = hv_native_touch_usb_state(json, sizeof json);
        return respond(c, r, 200, "OK", "Content-Type: application/json\r\n", json, n);
    }
    if (!strcmp(what, "native-touch-usb") && !strcmp(r->method, "PUT")) {
        if (r->chunked || r->length < 0 || r->length > 64) { r->close = 1; return respond_empty(c, r, 400, "Bad Request"); }
        size_t length; char *body = body_small(c, r, &length);
        unsigned generation; int action; char extra;
        if (!body) return -1;
        int valid = sscanf(body, "%u %d %c", &generation, &action, &extra) == 2 && action >= 0 && action <= 2;
        free(body);
        if (!valid) return respond_empty(c, r, 400, "Bad Request");
        int accepted = action == 2 ? hv_native_touch_usb_mapped(generation) : hv_native_touch_usb_connect(generation, action);
        /* A reset moves the epoch and unplugs the device itself; the helper's disconnect for the
           session it was setting up then arrives for an epoch the host has left. There is nothing
           left to undo, so accept it: refusing it left the helper retrying a dead handshake and
           never taking the next command (henge.log, 2026-12-09). */
        if (!accepted && action == 0 && generation != hv_native_touch_epoch()) accepted = 1;
        /* The helper's half of the negotiation, in the same log as the engine's: a refusal
           here (an expired epoch, or touch just turned off) is why nothing follows. */
        fprintf(stderr, "hengevm: native touch: %s %s (gen %u, epoch %u, status %d)\n",
                action == 2 ? "mapping" : action ? "connect" : "disconnect", accepted ? "accepted" : "refused",
                generation, hv_native_touch_epoch(), hv_native_touch_status());
        if (!accepted) return respond_empty(c, r, 409, "Conflict");
        return respond_empty(c, r, 204, "No Content");
    }
    if (!strcmp(what, "native-touch-usb/report") && !strcmp(r->method, "PUT")) {
        if (r->chunked || r->length != 36) { r->close = 1; return respond_empty(c, r, 400, "Bad Request"); }
        size_t length; uint8_t *body = (uint8_t *)body_small(c, r, &length);
        if (!body) return -1;
        if (length != 36) { free(body); return respond_empty(c, r, 400, "Bad Request"); }
        uint32_t generation = (uint32_t)body[0] | (uint32_t)body[1] << 8 | (uint32_t)body[2] << 16 | (uint32_t)body[3] << 24;
        uint8_t contacts = body[4 + 31];
        int accepted = hv_native_touch_usb_report(generation, body + 4);
        free(body);
        static int reports_logged;
        if (reports_logged < 4) { /* then at 60-120 a second it would fill the log */
            reports_logged++;
            fprintf(stderr, "hengevm: native touch: report %s, %d contacts (gen %u)\n",
                    accepted ? "accepted" : "refused", (int)contacts, generation);
        }
        return accepted ? respond_empty(c, r, 204, "No Content") : respond_empty(c, r, 409, "Conflict");
    }
    if (!strcmp(what, "native-touch") && !strcmp(r->method, "GET")) {
        if (body_discard(c, r) != 0) return -1;
        char json[1024]; size_t n = hv_native_touch_next(json, sizeof json);
        return respond(c, r, 200, "OK", "Content-Type: application/json\r\n", json, n);
    }
    if (!strcmp(what, "native-touch") && !strcmp(r->method, "PUT")) {
        if (r->chunked || r->length < 0 || r->length > 224) { r->close = 1; return respond_empty(c, r, 400, "Bad Request"); }
        size_t length; char *body = body_small(c, r, &length);
        unsigned generation; int state; char extra;
        if (!body) return -1;
        int valid = sscanf(body, "%u %d %c", &generation, &state, &extra) >= 2 &&
                    state >= HV_TOUCH_READY && state <= HV_TOUCH_DEVICE;
        /* A failure may carry the helper's own sentence about the phase that gave up,
           after the two numbers. It is the only account of what happened inside the
           guest, so it goes to the log rather than being dropped with the body. */
        const char *said = NULL;
        if (valid) {
            const char *at = body;
            for (int field = 0; field < 2 && *at; field++) {
                if (field) while (*at == ' ') at++;
                while (*at && *at != ' ') at++;
            }
            while (*at == ' ' || *at == '\t' || *at == '\r' || *at == '\n') at++;
            if (*at >= ' ' && *at <= '~') said = at;
        }
        char note[HV_TOUCH_REASON_MAX]; size_t note_length = 0;
        for (; said && *said && note_length + 1 < sizeof note; said++) {
            if (*said == '\r' || *said == '\n') break;
            note[note_length++] = *said;
        }
        note[note_length] = 0;
        free(body);
        if (!valid) return respond_empty(c, r, 400, "Bad Request");
        /* A failure ends the session, so the helper's retries carry an epoch that has moved
           on. Only the report that applies is worth a line: the rest would repeat it. */
        int applies = generation == hv_native_touch_epoch();
        hv_native_touch_report(generation, state);
        if (note_length && applies) {
            hv_native_touch_reason(note);
            fprintf(stderr, "hengevm: native touch: the Mac says: %s (gen %u)\n", note, generation);
        }
        return respond_empty(c, r, 204, "No Content");
    }
    if (!strcmp(what, "clipboard") && !strcmp(r->method, "GET")) return clipboard_get(c, r);
    if (!strcmp(what, "clipboard") && !strcmp(r->method, "PUT")) return clipboard_put(c, r);
    if (!strcmp(what, "touchbar") && !strcmp(r->method, "GET")) return touchbar_get(c, r);
    if (!strcmp(what, "touchbar/frame") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) return touchbar_frame_put(c, r);
    if (!strcmp(what, "log") && (!strcmp(r->method, "POST") || !strcmp(r->method, "PUT"))) { /* one line of the Mac's helper.log, for henge.log */
        size_t n = 0;
        char *body = body_small(c, r, &n);
        if (!body) return respond_empty(c, r, 400, "Bad Request");
        if (n > 512) n = 512;
        for (size_t i = 0; i < n; i++) if ((unsigned char)body[i] < ' ' || body[i] == 127) body[i] = ' ';
        if (n) fprintf(stderr, "hengevm: helper: %.*s\n", (int)n, body);
        free(body);
        pthread_mutex_lock(&clip_mu);
        heard_from(r);
        pthread_mutex_unlock(&clip_mu);
        return respond_empty(c, r, 204, "No Content");
    }
    if (body_discard(c, r) != 0) return -1;
    return respond_empty(c, r, 404, "Not Found");
}

/* ---- requests ---- */

static int header_is(const char *line, const char *name, const char **value) {
    size_t n = strlen(name);
    if (strncasecmp(line, name, n) != 0 || line[n] != ':') return 0;
    const char *v = line + n + 1;
    while (*v == ' ' || *v == '\t') v++;
    *value = v;
    return 1;
}

/* 1 with a request, 0 when the client is done, -1 on a malformed one. */
static int read_request(Conn *c, Request *r) {
    static __thread char head[HEAD_MAX];
    size_t n = 0;
    for (;;) {
        char ch;
        ssize_t got = conn_read(c, &ch, 1);
        if (got <= 0) return n ? -1 : 0;
        if (n + 1 >= sizeof head) return -1;
        head[n++] = ch;
        if (n >= 4 && !memcmp(head + n - 4, "\r\n\r\n", 4)) break;
        if (n == 2 && !memcmp(head, "\r\n", 2)) n = 0; /* blank lines between requests */
    }
    head[n] = 0;
    memset(r, 0, sizeof *r);
    r->range_from = r->range_to = -1;
    r->overwrite = 1;
    r->depth = 1;
    char *line = head, *eol = strstr(line, "\r\n");
    *eol = 0;
    char version[16];
    if (sscanf(line, "%15s %32767s %15s", r->method, r->target, version) != 3) return -1;
    char *query = strchr(r->target, '?');
    if (query) {
        *query++ = 0;
        snprintf(r->query, sizeof r->query, "%s", query);
    }
    /* A client may send the whole URL. */
    if (!strncasecmp(r->target, "http://", 7)) {
        char *p = strchr(r->target + 7, '/');
        memmove(r->target, p ? p : "/", strlen(p ? p : "/") + 1);
    }
    if (decode_path(r->target, r->path, sizeof r->path) != 0) return -1;
    if (!strcmp(version, "HTTP/1.0")) r->close = 1;
    for (line = eol + 2; *line; line = eol + 2) {
        eol = strstr(line, "\r\n");
        if (!eol) break;
        *eol = 0;
        const char *v;
        if (header_is(line, "Content-Length", &v)) r->length = strtoll(v, NULL, 10);
        else if (header_is(line, "Transfer-Encoding", &v)) r->chunked = strcasestr(v, "chunked") != NULL;
        else if (header_is(line, "Expect", &v)) r->expect_continue = strcasestr(v, "100-continue") != NULL;
        else if (header_is(line, "Connection", &v)) r->close = strcasestr(v, "close") != NULL || r->close;
        else if (header_is(line, "Depth", &v)) r->depth = v[0] == '0' ? 0 : 1;
        else if (header_is(line, "Overwrite", &v)) r->overwrite = v[0] != 'F' && v[0] != 'f';
        else if (header_is(line, "If", &v)) snprintf(r->if_header, sizeof r->if_header, "%s", v);
        else if (header_is(line, "Content-Type", &v)) snprintf(r->content_type, sizeof r->content_type, "%s", v);
        else if (header_is(line, "X-Henge-Helper", &v)) snprintf(r->helper, sizeof r->helper, "%s", v);
        else if (header_is(line, "X-Henge-Agent", &v)) snprintf(r->agent, sizeof r->agent, "%s", v);
        else if (header_is(line, "Destination", &v)) {
            const char *p = v;
            if (!strncasecmp(p, "http://", 7) || !strncasecmp(p, "https://", 8)) {
                p = strchr(strstr(p, "//") + 2, '/');
                if (!p) p = "/";
            }
            if (decode_path(p, r->destination, sizeof r->destination) != 0) r->destination[0] = 0;
        } else if (header_is(line, "Range", &v) && !strncasecmp(v, "bytes=", 6)) {
            long long a = -1, b = -1;
            const char *s = v + 6;
            if (*s == '-') b = strtoll(s + 1, NULL, 10);
            else {
                char *end;
                a = strtoll(s, &end, 10);
                if (*end == '-' && end[1]) b = strtoll(end + 1, NULL, 10);
            }
            r->range_from = a, r->range_to = b;
        }
    }
    return 1;
}

static int handle(Conn *c, Request *r) {
    if (!strncmp(r->path, "/.henge/", 8)) return serve_henge(c, r);
    const char *m = r->method;
    if (!strcmp(m, "OPTIONS")) {
        if (body_discard(c, r) != 0) return -1;
        return respond(c, r, 200, "OK",
                       "DAV: 1, 2\r\nMS-Author-Via: DAV\r\nAllow: OPTIONS, GET, HEAD, PUT, DELETE, MKCOL, PROPFIND, PROPPATCH, MOVE, COPY, LOCK, UNLOCK\r\n", NULL, 0);
    }
    if (!strcmp(m, "PROPFIND")) return do_propfind(c, r);
    if (!strcmp(m, "PROPPATCH")) return do_proppatch(c, r);
    if (!strcmp(m, "GET") || !strcmp(m, "HEAD")) return do_get(c, r);
    if (!strcmp(m, "PUT")) return do_put(c, r);
    if (!strcmp(m, "DELETE")) return do_delete(c, r);
    if (!strcmp(m, "MKCOL")) return do_mkcol(c, r);
    if (!strcmp(m, "MOVE")) return do_move_copy(c, r, 1);
    if (!strcmp(m, "COPY")) return do_move_copy(c, r, 0);
    if (!strcmp(m, "LOCK")) return do_lock(c, r);
    if (!strcmp(m, "UNLOCK")) {
        if (body_discard(c, r) != 0) return -1;
        return respond_empty(c, r, 204, "No Content");
    }
    if (body_discard(c, r) != 0) return -1;
    return respond_empty(c, r, 405, "Method Not Allowed");
}

static void *connection(void *arg) {
    Conn *c = arg;
    Request *r = malloc(sizeof *r);
    for (;;) {
        int got = read_request(c, r);
        if (got <= 0) {
            if (got < 0) {
                memset(r, 0, sizeof *r);
                strcpy(r->method, "GET");
                r->close = 1;
                respond_empty(c, r, 400, "Bad Request");
            }
            break;
        }
        if (getenv("HV_SHARE_LOG")) fprintf(stderr, "share: %s %s\n", r->method, r->path);
        if (handle(c, r) != 0 || r->close) break;
    }
    close(c->fd);
    free(r);
    free(c);
    return NULL;
}

static void *listener(void *arg) {
    int server = (int)(intptr_t)arg;
    for (;;) {
        int fd = accept(server, NULL, NULL);
        if (fd < 0) {
            if (errno == EINTR || errno == ECONNABORTED) continue;
            usleep(100000);
            continue;
        }
        int on = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
        Conn *c = calloc(1, sizeof *c);
        c->fd = fd;
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &a, connection, c) != 0) {
            close(fd);
            free(c);
        }
        pthread_attr_destroy(&a);
    }
    return NULL;
}

int hv_share_start(const char *folder, const char *socket_path, const char *agent, const char *audio_tool) {
    static int started;
    if (started) return 0;
    if (!realpath(folder, root)) return -1;
    snprintf(agent_path, sizeof agent_path, "%s", agent ? agent : "");
    /* The touch companion travels next to the sharing agent in the app bundle. */
    snprintf(touch_agent_path, sizeof touch_agent_path, "%s", agent_path);
    const char *slash = strrchr(agent_path, '/');
    if (slash)
        snprintf(touch_agent_path, sizeof touch_agent_path, "%.*s%s", (int)(slash - agent_path + 1), agent_path,
                 "henge-touch-agent.tar.gz");
    snprintf(audio_tool_path, sizeof audio_tool_path, "%s", audio_tool ? audio_tool : "");
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (strlen(socket_path) >= sizeof addr.sun_path) {
        fprintf(stderr, "hengevm: share: socket path too long: %s\n", socket_path);
        return -1;
    }
    strcpy(addr.sun_path, socket_path);
    unlink(socket_path);
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    if (server < 0 || bind(server, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(server, 16) != 0) {
        fprintf(stderr, "hengevm: share: %s: %s\n", socket_path, strerror(errno));
        if (server >= 0) close(server);
        return -1;
    }
    chmod(socket_path, 0600);
    pthread_t t;
    pthread_create(&t, NULL, listener, (void *)(intptr_t)server);
    pthread_detach(t);
    started = 1;
    return 0;
}

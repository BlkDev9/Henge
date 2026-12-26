/* host/share.c's /.henge/ endpoints as the helper in macOS uses them, over its Unix socket: the clipboard as typed
   items and as plain text, the status a helper's menu shows, its pause request, and the install script. */
#include "../host/share.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int failures, checks;
static void check(const char *what, int ok) {
    checks++;
    if (!ok) {
        failures++;
        printf("  FAIL %s\n", what);
    }
}

static char sock_path[200];

/* One request; the response's status, headers and body (malloc'd). */
static int http(const char *method, const char *path, const char *headers, const void *body, size_t len, char *head_out,
                size_t head_n, char **body_out, size_t *body_len) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    char req[1024];
    int n = snprintf(req, sizeof req, "%s %s HTTP/1.1\r\nHost: 10.0.2.4\r\n%sContent-Length: %zu\r\nConnection: close\r\n\r\n", method, path,
                     headers ? headers : "", len);
    write(fd, req, (size_t)n);
    if (len) write(fd, body, len);
    size_t cap = 1 << 20, got = 0;
    char *all = malloc(cap);
    for (;;) {
        if (got == cap) all = realloc(all, cap *= 2);
        ssize_t r = read(fd, all + got, cap - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    char *end = memmem(all, got, "\r\n\r\n", 4);
    int status = 0;
    if (!end || sscanf(all, "HTTP/1.1 %d", &status) != 1) {
        free(all);
        return -1;
    }
    if (head_out) snprintf(head_out, head_n, "%.*s", (int)(end - all), all);
    size_t off = (size_t)(end + 4 - all);
    if (body_out) {
        *body_out = malloc(got - off + 1);
        memcpy(*body_out, all + off, got - off);
        (*body_out)[got - off] = 0;
        *body_len = got - off;
    }
    free(all);
    return status;
}

int main(void) {
    /* A short path relative to here: a Unix socket's address is bounded (104 bytes), and a
       build machine's build directory, let alone /tmp under a sandbox, is not reachable. */
    char dir[64] = "./hvs-XXXXXX";
    if (!mkdtemp(dir)) return 1;
    char folder[256];
    snprintf(folder, sizeof folder, "%s/Shared", dir);
    mkdir(folder, 0755);
    snprintf(sock_path, sizeof sock_path, "%s/s.sock", dir);
    check("server starts", hv_share_start(folder, sock_path, NULL, NULL) == 0);

    /* Items: building, finding, validating. */
    size_t n = 0, len;
    const char *data;
    char *items = hv_clip_add(NULL, &n, "text", "hello", 5);
    items = hv_clip_add(items, &n, "png", "\x89PNG\0\1\2", 7);
    check("items valid", hv_clip_valid(items, n));
    check("text item", hv_clip_find(items, n, "text", &data, &len) && len == 5 && !memcmp(data, "hello", 5));
    check("png item with a NUL in it", hv_clip_find(items, n, "png", &data, &len) && len == 7 && data[4] == 0);
    check("no rtf item", !hv_clip_find(items, n, "rtf", &data, &len));
    check("truncated items invalid", !hv_clip_valid(items, n - 1));
    check("empty items invalid", !hv_clip_valid("", 0));
    check("bad length invalid", !hv_clip_valid("text\0" "99\0abc", 11));

    /* The guest's clipboard: items from the helper, which says it is one. */
    int s = http("PUT", "/.henge/clipboard", "Content-Type: " HV_CLIP_ITEMS "\r\nX-Henge-Helper: 1.test\r\n", items, n, NULL, 0, NULL, NULL);
    check("items put", s == 204);
    size_t tn = 0;
    char *taken = hv_share_take_clipboard_items(&tn);
    check("items taken as sent", taken && tn == n && !memcmp(taken, items, n));
    free(taken);
    check("taken once", hv_share_take_clipboard_items(&tn) == NULL);
    check("helper heard from", hv_share_agent_seen() >= 0);

    /* Plain text, and its text read back as such. */
    s = http("PUT", "/.henge/clipboard", NULL, "plain words", 11, NULL, 0, NULL, NULL);
    check("text put", s == 204);
    char *text = hv_share_take_clipboard();
    check("text taken", text && !strcmp(text, "plain words"));
    free(text);
    check("malformed items refused", http("PUT", "/.henge/clipboard", "Content-Type: " HV_CLIP_ITEMS "\r\n", "text\0" "9\0ab", 9, NULL, 0, NULL, NULL) == 400);

    /* The device's clipboard: as items with items=1, as text without. */
    hv_share_set_clipboard_items(items, n);
    char head[1024], *body = NULL;
    size_t blen = 0;
    s = http("GET", "/.henge/clipboard?items=1&since=0", NULL, NULL, 0, head, sizeof head, &body, &blen);
    check("items got", s == 200 && blen == n && !memcmp(body, items, n) && strstr(head, HV_CLIP_ITEMS) && strstr(head, "X-Henge-Seq: "));
    free(body);
    s = http("GET", "/.henge/clipboard?since=0", NULL, NULL, 0, head, sizeof head, &body, &blen);
    check("text got by the first helper", s == 200 && blen == 5 && !memcmp(body, "hello", 5));
    free(body);

    /* Status and requests. */
    hv_share_set_status("{\"battery\":50}");
    s = http("GET", "/.henge/status?since=0", "X-Henge-Helper: 1.test\r\n", NULL, 0, head, sizeof head, &body, &blen);
    check("status got", s == 200 && !strcmp(body, "{\"battery\":50}") && strstr(head, "application/json"));
    free(body);
    check("no request yet", hv_share_take_requests() == 0);
    check("pause posted", http("POST", "/.henge/pause", "X-Henge-Helper: 1.test\r\n", NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("pause taken", hv_share_take_requests() == HV_SHARE_PAUSE);
    check("pause taken once", hv_share_take_requests() == 0);
    check("hide controls posted", http("POST", "/.henge/controls?do=hide", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("then show: the latest wins", http("POST", "/.henge/controls?do=show", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("auto-hide on posted", http("POST", "/.henge/controls?do=autohide-on", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("controls requests taken", hv_share_take_requests() == (HV_SHARE_SHOW_CONTROLS | HV_SHARE_AUTOHIDE_ON));
    check("unknown controls request refused", http("POST", "/.henge/controls?do=dance", NULL, NULL, 0, NULL, 0, NULL, NULL) == 400);

    /* The keyboard layout the helper reports: stored, taken once, latest wins. */
    check("no keyboard layout yet", hv_share_take_keyboard_layout() == NULL);
    check("keyboard posted", http("PUT", "/.henge/keyboard", "X-Henge-Helper: 1.test\r\n", "com.apple.keylayout.German", 26, NULL, 0, NULL, NULL) == 204);
    char *layout = hv_share_take_keyboard_layout();
    check("layout taken as sent", layout && !strcmp(layout, "com.apple.keylayout.German"));
    free(layout);
    check("layout taken once", hv_share_take_keyboard_layout() == NULL);
    check("overlong layout refused", http("PUT", "/.henge/keyboard", NULL, "com.apple.keylayout.US\0x", 24, NULL, 0, NULL, NULL) == 400);

    /* The focus Henge's input method in the Mac reports: stored, taken once, and only 1 or 0. */
    check("no focus yet", hv_share_take_keyboard_focus() == -1);
    check("focus posted", http("PUT", "/.henge/focus", "X-Henge-Helper: 1.test\r\n", "1", 1, NULL, 0, NULL, NULL) == 204);
    check("focus taken", hv_share_take_keyboard_focus() == 1);
    check("focus taken once", hv_share_take_keyboard_focus() == -1);
    check("focus let go posted", http("POST", "/.henge/focus", NULL, "0", 1, NULL, 0, NULL, NULL) == 204);
    check("focus let go taken", hv_share_take_keyboard_focus() == 0);
    check("bad focus refused", http("PUT", "/.henge/focus", NULL, "2", 1, NULL, 0, NULL, NULL) == 400);

    /* One line of the Mac's helper's log: taken, and put in henge.log beside the app's lines. */
    check("helper log line accepted", http("PUT", "/.henge/log", "X-Henge-Agent: 2\r\n", "Touch Bar: streaming (second generation)", 40, NULL, 0, NULL, NULL) == 204);
    check("the helper that logs reads as version 2", hv_share_agent_version() == 2);
    check("empty log line accepted", http("POST", "/.henge/log", NULL, NULL, 0, NULL, 0, NULL, NULL) == 204);
    check("log is written, not read", http("GET", "/.henge/log", NULL, NULL, 0, NULL, 0, NULL, NULL) == 404);

    /* The Touch Bar: the device's switch, the strip the helper sends, and the touches the
       device makes, handed over by the poll. */
    {
        size_t fn = 0;
        int fw = 0, fh = 0, ff = 0;
        char hd[512], *bb = NULL;
        size_t bn = 0;
        check("touch bar off to start", hv_share_touchbar_on() == 0 && hv_share_take_touchbar_frame(&fn, &fw, &fh, &ff) == NULL);
        hv_share_set_touchbar(1);
        check("touch bar on", hv_share_touchbar_on() == 1);
        check("not ready before the helper answers", hv_share_touchbar_ready() == 0);
        check("poll answers the switch", http("GET", "/.henge/touchbar?since=0", NULL, NULL, 0, hd, sizeof hd, &bb, &bn) == 200 &&
                                             strstr(bb, "\"on\":1") && strstr(hd, "X-Henge-Seq: "));
        check("ready once the helper answered", hv_share_touchbar_ready() == 1);
        free(bb);
        bb = NULL;
        /* The helper's version: a current one sends X-Henge-Agent, an older one sends no
           such header and reads as version 0 beside it. */
        check("an old helper reads as version 0", hv_share_agent_version() == 0);
        check("the helper's version is reported",
              http("PUT", "/.henge/focus", "X-Henge-Agent: 1\r\n", "1", 1, NULL, 0, NULL, NULL) == 204 &&
                  hv_share_take_keyboard_focus() == 1 && hv_share_agent_version() == 1);
        check("an old helper after a current one reads as version 0",
              http("GET", "/.henge/touchbar?since=0", NULL, NULL, 0, hd, sizeof hd, &bb, &bn) == 200 &&
                  hv_share_agent_version() == 0);
        free(bb);
        bb = NULL;
        hv_share_touchbar_touch(0, 0.25, 0.5);
        check("poll brings the touch", http("GET", "/.henge/touchbar?since=0", NULL, NULL, 0, hd, sizeof hd, &bb, &bn) == 200 &&
                                            strstr(bb, "[0,0.2500,0.5000]"));
        free(bb);
        bb = NULL;
        check("frame posted", http("POST", "/.henge/touchbar/frame?w=2170&h=60", NULL, "jpegdata", 8, NULL, 0, NULL, NULL) == 204);
        void *f = hv_share_take_touchbar_frame(&fn, &fw, &fh, &ff);
        check("frame taken as sent", f && fn == 8 && fw == 2170 && fh == 60 && ff == 0 && !memcmp(f, "jpegdata", 8));
        free(f);
        check("frame taken once", hv_share_take_touchbar_frame(&fn, &fw, &fh, &ff) == NULL);
        check("bad frame refused", http("POST", "/.henge/touchbar/frame?w=0&h=60", NULL, "jpeg", 4, NULL, 0, NULL, NULL) == 400);
        /* The emulated panel's strip: raw BGR888 rows, dropped when the device is off. */
        uint8_t px[9] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
        hv_share_touchbar_panel_frame(3, 1, px, sizeof px);
        f = hv_share_take_touchbar_frame(&fn, &fw, &fh, &ff);
        check("panel frame taken as rows", f && fn == 9 && fw == 3 && fh == 1 && ff == 1 && !memcmp(f, px, 9));
        free(f);
        hv_share_touchbar_panel_frame(3, 1, px, sizeof px);
        check("an identical panel frame stores nothing new", hv_share_take_touchbar_frame(&fn, &fw, &fh, &ff) == NULL);
        hv_share_set_touchbar(0);
        check("touch bar off", hv_share_touchbar_on() == 0 && hv_share_touchbar_ready() == 0);
        check("frame dropped when off", hv_share_take_touchbar_frame(&fn, &fw, &fh, &ff) == NULL);
        hv_share_touchbar_touch(0, 0.5, 0.5);
        check("touch ignored while off", http("GET", "/.henge/touchbar?since=0", NULL, NULL, 0, hd, sizeof hd, &bb, &bn) == 200 &&
                                              strstr(bb, "\"on\":0") && strstr(bb, "\"touches\":[]"));
        free(bb);
    }

    /* The install script: Guest Tools is an app that opens at login from its own login item --
       the app in ~/Applications registers itself with SMAppService -- and the LaunchAgent it
       used to be is booted out and its plist removed rather than written, so General > Login
       Items lists it under Open at Login and not as a background item. The old shell wrapper
       is removed too (macOS names a background item under the program it runs, so a shell
       there was an item called "sh"). */
    s = http("GET", "/.henge/install", NULL, NULL, 0, NULL, 0, &body, &blen);
    check("install script makes the sharing app a login item", s == 200 && strstr(body, "/.henge/agent") &&
                                                               strstr(body, "--login-item-enable") &&
                                                               strstr(body, "APP=\"$HOME/Applications/Henge Sharing Agent.app\"") &&
                                                               strstr(body, "launchctl bootout \"gui/$(id -u)/com.henge.agent\"") &&
                                                               !strstr(body, "<key>Label</key><string>com.henge.agent</string>") &&
                                                               !strstr(body, "<string>/bin/sh</string>") &&
                                                               strstr(body, "rm -f \"$W\""));
    check("install script removes the menu bar app", s == 200 && strstr(body, "com.henge.helper") &&
                                                             strstr(body, "rm -rf \"$HOME/Applications/Henge Helper.app\"") &&
                                                             !strstr(body, "<string>com.henge.helper</string>"));
    free(body);
    free(items);
    printf("%d checks, %d failures\n", checks, failures);
    unlink(sock_path);
    rmdir(folder);
    rmdir(dir);
    return failures != 0;
}

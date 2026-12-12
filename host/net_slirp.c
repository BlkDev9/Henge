/* The guest's network: user-mode NAT through libslirp (as QEMU's -netdev user),
   so it needs no root and no entitlement. 10.0.2.0/24: the host is 10.0.2.2,
   DNS 10.0.2.3, the guest gets 10.0.2.15 by DHCP. DNS over UDP is answered through the
   host's own resolver (dns_proxy.c), not libslirp's choice of name server.

   libslirp is not thread-safe, so it lives on one thread with its sockets and
   timers. Frames the guest sends are queued to it (and the thread woken through
   a pipe); frames for the guest are queued the other way and handed to the
   virtio-net device on the CPU thread (hv_net_poll), which may only take them
   when the guest has posted receive buffers. */
#include "net_slirp.h"
#include "net_wait.h"
#include "dns_proxy.h"
#include "share.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <libslirp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define QUEUE 512
#define MAX_FRAME 65550
#define MAX_TIMERS 64

typedef struct Frame {
    uint32_t len;
    uint8_t *data;
} Frame;

typedef struct Queue {
    Frame f[QUEUE];
    uint32_t head, tail;
    pthread_mutex_t mu;
} Queue;

typedef struct Timer {
    int used;
    SlirpTimerId id;
    void *cb_opaque;
    int64_t expire_ms; /* -1: not armed */
} Timer;

static Slirp *slirp;
static HvVirtioNet *net;
static HvMachine *machine;
static Queue to_guest, to_host;
static int rx_wake_pending; /* under to_guest.mu */
static int wake_pipe[2] = {-1, -1};
static pthread_t network_thread;
static int thread_started, queues_initialized;
static _Atomic int stopping;
static Timer timers[MAX_TIMERS];
static struct pollfd pfds[HV_NET_MAX_POLL];
static int npfd;
static HvNetWaitStats wait_stats;
uint64_t hv_net_tx_frames, hv_net_rx_frames;

static char share_socket[256];

void hv_net_set_share_socket(const char *path) {
    snprintf(share_socket, sizeof share_socket, "%s", path ? path : "");
}

enum PushResult { PUSH_DROPPED, PUSH_APPENDED, PUSH_FIRST };

static enum PushResult push_locked(Queue *q, const uint8_t *data, uint32_t len) {
    uint32_t depth = q->tail - q->head;
    enum PushResult result = PUSH_DROPPED;
    if (depth < QUEUE) {
        Frame *f = &q->f[q->tail % QUEUE];
        f->data = malloc(len);
        if (f->data) {
            memcpy(f->data, data, len);
            f->len = len;
            q->tail++;
            result = depth ? PUSH_APPENDED : PUSH_FIRST;
        }
    }
    return result;
}

/* HV_NET_LOG: one line per frame (ethertype, IP protocol, ports). */
static void log_frame(const char *dir, const uint8_t *p, uint32_t len) {
    static int on = -1;
    if (on < 0) on = getenv("HV_NET_LOG") != NULL;
    if (!on || len < 14) return;
    unsigned et = p[12] << 8 | p[13];
    if (et == 0x0800 && len >= 34) {
        unsigned ihl = (p[14] & 15) * 4, proto = p[23];
        unsigned sp = 0, dp = 0;
        if ((proto == 6 || proto == 17) && len >= 14 + ihl + 4) {
            sp = p[14 + ihl] << 8 | p[15 + ihl];
            dp = p[16 + ihl] << 8 | p[17 + ihl];
        }
        fprintf(stderr, "net %s ipv4 %u.%u.%u.%u:%u -> %u.%u.%u.%u:%u proto %u len %u\n", dir, p[26], p[27], p[28],
                p[29], sp, p[30], p[31], p[32], p[33], dp, proto, len);
    } else {
        fprintf(stderr, "net %s ethertype %#06x len %u\n", dir, et, len);
    }
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* The network thread wakes CPU 0 once its round is over rather than at its first frame for the guest. Woken at
   once, CPU 0 took the first few of a burst libslirp was still writing (3 to 10 frames a wake in a 73 MB/s download
   on the iPad), and each batch became a receive buffer of its own: an interrupt and a pass through the guest's
   driver and TCP. HV_NET_RX_NOW=1: wake at the first frame, as before. */
static __thread int on_net_thread;
static int rx_wake_deferred; /* network thread only */

static int rx_wake_now(void) {
    static int now = -1;
    if (now < 0) now = getenv("HV_NET_RX_NOW") != NULL;
    return now;
}

/* One outstanding wake is enough to get CPU 0 to poll the receive queue. */
static void enqueue_to_guest(const uint8_t *data, uint32_t len) {
    pthread_mutex_lock(&to_guest.mu);
    int wake = push_locked(&to_guest, data, len) && !rx_wake_pending;
    if (wake) rx_wake_pending = 1;
    pthread_mutex_unlock(&to_guest.mu);
    if (!wake) return;
    if (on_net_thread && !rx_wake_now()) rx_wake_deferred = 1;
    else hv_machine_wake(machine);
}

static void wake_for_round(void) {
    if (!rx_wake_deferred) return;
    rx_wake_deferred = 0;
    hv_machine_wake(machine);
}

/* ---- slirp callbacks (all on the network thread) ---- */

static slirp_ssize_t send_packet(const void *buf, size_t len, void *opaque) {
    (void)opaque;
    if (len > MAX_FRAME) return (slirp_ssize_t)len;
    log_frame("rx", buf, (uint32_t)len);
    enqueue_to_guest(buf, (uint32_t)len);
    return (slirp_ssize_t)len;
}

static void guest_error(const char *msg, void *opaque) {
    (void)opaque;
    fprintf(stderr, "hengevm: net: %s\n", msg);
}

static int64_t clock_get_ns(void *opaque) {
    (void)opaque;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static void *timer_new_opaque(SlirpTimerId id, void *cb_opaque, void *opaque) {
    (void)opaque;
    for (int i = 0; i < MAX_TIMERS; i++)
        if (!timers[i].used) {
            timers[i] = (Timer){1, id, cb_opaque, -1};
            return &timers[i];
        }
    return NULL;
}

static void timer_free(void *timer, void *opaque) {
    (void)opaque;
    if (timer) ((Timer *)timer)->used = 0;
}

static void timer_mod(void *timer, int64_t expire_ms, void *opaque) {
    (void)opaque;
    if (timer) ((Timer *)timer)->expire_ms = expire_ms;
}

static void register_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)opaque;
    hv_net_wait_reset(); /* a new socket can reuse an old descriptor number */
    int buf = 1 << 20;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
}

static void unregister_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)fd, (void)opaque;
    hv_net_wait_reset();
}

static void notify(void *opaque) {
    (void)opaque;
    char c = 0;
    while (write(wake_pipe[1], &c, 1) < 0 && errno == EINTR) {}
}

/* The worker drains to_host until empty. Its first frame wakes poll(). */
static void enqueue_to_host(const uint8_t *frame, uint32_t len) {
    pthread_mutex_lock(&to_host.mu);
    enum PushResult result = push_locked(&to_host, frame, len);
    pthread_mutex_unlock(&to_host.mu);
    if (result == PUSH_FIRST) notify(NULL);
}

static int add_poll(slirp_os_socket fd, int events, void *opaque) {
    (void)opaque;
    if (npfd == HV_NET_MAX_POLL) return -1;
    short ev = 0;
    if (events & SLIRP_POLL_IN) ev |= POLLIN;
    if (events & SLIRP_POLL_OUT) ev |= POLLOUT;
    if (events & SLIRP_POLL_PRI) ev |= POLLPRI;
    pfds[npfd] = (struct pollfd){fd, ev, 0};
    return npfd++;
}

static int get_revents(int idx, void *opaque) {
    (void)opaque;
    short r = pfds[idx].revents;
    int ev = 0;
    if (r & POLLIN) ev |= SLIRP_POLL_IN;
    if (r & POLLOUT) ev |= SLIRP_POLL_OUT;
    if (r & POLLPRI) ev |= SLIRP_POLL_PRI;
    if (r & POLLERR) ev |= SLIRP_POLL_ERR;
    if (r & POLLHUP) ev |= SLIRP_POLL_HUP;
    return ev;
}

static const SlirpCb callbacks = {
    .send_packet = send_packet,
    .guest_error = guest_error,
    .clock_get_ns = clock_get_ns,
    .timer_free = timer_free,
    .timer_mod = timer_mod,
    .notify = notify,
    .timer_new_opaque = timer_new_opaque,
    .register_poll_socket = register_poll_socket,
    .unregister_poll_socket = unregister_poll_socket,
};

/* ---- the network thread ---- */

static void *net_thread(void *unused) {
    (void)unused;
    on_net_thread = 1;
    while (!atomic_load(&stopping)) {
        uint32_t timeout = 1000;
        int64_t now = now_ms();
        for (int i = 0; i < MAX_TIMERS; i++)
            if (timers[i].used && timers[i].expire_ms >= 0) {
                int64_t left = timers[i].expire_ms - now;
                if (left < 0) left = 0;
                if ((uint64_t)left < timeout) timeout = (uint32_t)left;
            }
        npfd = 0;
        pfds[npfd++] = (struct pollfd){wake_pipe[0], POLLIN, 0};
        slirp_pollfds_fill_socket(slirp, &timeout, add_poll, NULL);
        int r = hv_net_wait(pfds, npfd, (int)timeout, &wait_stats);
        if (pfds[0].revents & POLLIN) {
            char buf[64];
            /* A short read drains the pending wakes. A later write wakes poll again. */
            ssize_t n;
            do {
                n = read(wake_pipe[0], buf, sizeof buf);
            } while (n == sizeof buf || (n < 0 && errno == EINTR));
        }
        slirp_pollfds_poll(slirp, r < 0, get_revents, NULL);
        now = now_ms();
        for (int i = 0; i < MAX_TIMERS; i++)
            if (timers[i].used && timers[i].expire_ms >= 0 && timers[i].expire_ms <= now) {
                timers[i].expire_ms = -1;
                slirp_handle_timer(slirp, timers[i].id, timers[i].cb_opaque);
            }
        /* What the guest sent since. */
        for (;;) {
            pthread_mutex_lock(&to_host.mu);
            Frame f = {0, NULL};
            if (to_host.head != to_host.tail) f = to_host.f[to_host.head++ % QUEUE];
            pthread_mutex_unlock(&to_host.mu);
            if (!f.data) break;
            slirp_input(slirp, f.data, (int)f.len);
            free(f.data);
        }
        wake_for_round();
    }
    return NULL;
}

/* A DNS lookup's thread (dns_proxy.c): its answer for the guest, or the query back for libslirp. */
static void dns_send(const uint8_t *frame, uint32_t len, int guest) {
    if (guest) {
        log_frame("rx dns", frame, len);
        enqueue_to_guest(frame, len);
    } else enqueue_to_host(frame, len);
}

/* ---- mDNS / Bonjour multicast bridge ---- */

static _Atomic(hv_net_mdns_tx_cb) mdns_tx_handler;
static uint16_t mdns_ip_id = 1;

void hv_net_set_mdns_handler(hv_net_mdns_tx_cb cb) {
    atomic_store(&mdns_tx_handler, cb);
}

static uint16_t inet_csum(const void *data, size_t len, uint32_t sum) {
    const uint8_t *p = data;
    while (len > 1) {
        sum += ((uint32_t)p[0] << 8) | p[1];
        p += 2;
        len -= 2;
    }
    if (len == 1) sum += (uint32_t)p[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

/* The guest's Bonjour announcements and lookups go to the handler instead of libslirp,
   which has no way to send a multicast on the device's network. 1 if the frame was taken. */
static int mdns_intercept_tx(const uint8_t *frame, uint32_t len) {
    if (len < 42) return 0;
    uint16_t ethertype = ((uint16_t)frame[12] << 8) | frame[13];
    if (ethertype == 0x0800) {
        if ((frame[14] >> 4) != 4) return 0;
        uint32_t ihl = (uint32_t)(frame[14] & 0x0F) * 4;
        if (ihl < 20 || len < 14 + ihl + 8) return 0;
        if (frame[23] != 17) return 0;
        if (frame[30] != 224 || frame[31] != 0 || frame[32] != 0 || frame[33] != 251) return 0;
        const uint8_t *udp = frame + 14 + ihl;
        uint16_t dport = ((uint16_t)udp[2] << 8) | udp[3];
        if (dport != 5353) return 0;
        uint16_t ulen = ((uint16_t)udp[4] << 8) | udp[5];
        if (ulen < 8 || 14 + ihl + ulen > len) return 0;
        hv_net_mdns_tx_cb cb = atomic_load(&mdns_tx_handler);
        if (cb && ulen > 8) cb(udp + 8, (uint32_t)(ulen - 8));
        return 1;
    }
    if (ethertype == 0x86DD && len >= 62) {
        if (frame[20] != 17) return 0;
        static const uint8_t v6_mdns[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
        if (memcmp(frame + 38, v6_mdns, 16) != 0) return 0;
        uint16_t dport = ((uint16_t)frame[56] << 8) | frame[57];
        if (dport == 5353) return 1;
    }
    return 0;
}

/* A mDNS packet the device's network received, for the guest to see. From MdnsBridge. */
void hv_net_inject_mdns_ipv4(const uint8_t *payload, uint32_t len, uint32_t src_ip_be, uint16_t src_port) {
    if (!machine || !net || !payload || len == 0 || len > 1450) return;
    uint32_t ip_total = 20 + 8 + len;
    uint32_t frame_len = 14 + ip_total;
    uint8_t frame[1514];
    /* Ethernet: the mDNS multicast's MAC, and our own source address. */
    frame[0] = 0x01; frame[1] = 0x00; frame[2] = 0x5e;
    frame[3] = 0x00; frame[4] = 0x00; frame[5] = 0xfb;
    frame[6] = 0x02; frame[7] = 0x48; frame[8] = 0x45;
    frame[9] = 0x4e; frame[10] = 0x47; frame[11] = 0xfb;
    frame[12] = 0x08; frame[13] = 0x00;
    uint8_t *ip = frame + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    ip[2] = (uint8_t)(ip_total >> 8);
    ip[3] = (uint8_t)(ip_total & 0xFF);
    uint16_t id = mdns_ip_id++;
    ip[4] = (uint8_t)(id >> 8);
    ip[5] = (uint8_t)(id & 0xFF);
    ip[8] = 255; /* TTL */
    ip[9] = 17;  /* UDP */
    memcpy(ip + 12, &src_ip_be, 4);
    ip[16] = 224; ip[17] = 0; ip[18] = 0; ip[19] = 251;
    uint16_t ip_csum = inet_csum(ip, 20, 0);
    ip[10] = (uint8_t)(ip_csum >> 8);
    ip[11] = (uint8_t)(ip_csum & 0xFF);
    uint8_t *udp = ip + 20;
    uint16_t udp_len = (uint16_t)(8 + len);
    udp[0] = (uint8_t)(src_port >> 8);
    udp[1] = (uint8_t)(src_port & 0xFF);
    udp[2] = (uint8_t)(5353 >> 8);
    udp[3] = (uint8_t)(5353 & 0xFF);
    udp[4] = (uint8_t)(udp_len >> 8);
    udp[5] = (uint8_t)(udp_len & 0xFF);
    udp[6] = 0; udp[7] = 0;
    memcpy(udp + 8, payload, len);
    uint32_t pseudo = 0;
    pseudo += ((uint32_t)ip[12] << 8) | ip[13];
    pseudo += ((uint32_t)ip[14] << 8) | ip[15];
    pseudo += ((uint32_t)ip[16] << 8) | ip[17];
    pseudo += ((uint32_t)ip[18] << 8) | ip[19];
    pseudo += 17u + udp_len;
    uint16_t ucsum = inet_csum(udp, udp_len, pseudo);
    if (ucsum == 0) ucsum = 0xFFFF;
    udp[6] = (uint8_t)(ucsum >> 8);
    udp[7] = (uint8_t)(ucsum & 0xFF);
    log_frame("rx mdns", frame, frame_len);
    enqueue_to_guest(frame, frame_len);
}

/* CPU thread: the guest sent a frame. */
static void transmit(void *opaque, const uint8_t *frame, uint32_t len) {
    (void)opaque;
    hv_net_tx_frames++;
    log_frame("tx", frame, len);
    if (mdns_intercept_tx(frame, len)) return;
    if (hv_dns_proxy_take(frame, len, dns_send)) return;
    enqueue_to_host(frame, len);
}

void hv_net_poll(void) {
    if (!net) return;
    enum { BATCH = 64 }; /* more than a 64 KB receive buffer's worth of full segments, so a burst fills one */
    for (;;) {
        const uint8_t *frames[BATCH];
        uint8_t *ptrs[BATCH];
        uint32_t lens[BATCH];
        int n = 0;
        pthread_mutex_lock(&to_guest.mu);
        /* Rearm even if the guest is out of buffers. The next arrival can wake it again. */
        rx_wake_pending = 0;
        uint32_t h = to_guest.head, t = to_guest.tail;
        while (h != t && n < BATCH) {
            Frame f = to_guest.f[h % QUEUE];
            frames[n] = f.data;
            ptrs[n] = f.data;
            lens[n] = f.len;
            n++;
            h++;
        }
        pthread_mutex_unlock(&to_guest.mu);
        if (!n) return;
        int sent = hv_virtio_net_receive_batch(net, frames, lens, n);
        if (sent <= 0) return; /* no buffer posted yet: try again later */
        hv_net_rx_frames += (uint32_t)sent;
        pthread_mutex_lock(&to_guest.mu);
        to_guest.head += (uint32_t)sent;
        pthread_mutex_unlock(&to_guest.mu);
        for (int i = 0; i < sent; i++) free(ptrs[i]);
        if (sent < n) return;
    }
}

int hv_net_attach(HvMachine *m, HvVirtioNet *n) {
    if (machine) return -1;
    machine = m;
    atomic_store(&stopping, 0);
    hv_dns_proxy_start();
    hv_net_tx_frames = hv_net_rx_frames = 0;
    wait_stats = (HvNetWaitStats){0};
    rx_wake_pending = 0;
    pthread_mutex_init(&to_guest.mu, NULL);
    pthread_mutex_init(&to_host.mu, NULL);
    queues_initialized = 1;
    if (pipe(wake_pipe) != 0) { hv_net_detach(); return -1; }
    fcntl(wake_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(wake_pipe[1], F_SETFL, O_NONBLOCK);
    SlirpConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.version = 6; /* below 6 it calls the old register_poll_fd, which we leave unset */
    cfg.in_enabled = true;
    inet_pton(AF_INET, "10.0.2.0", &cfg.vnetwork);
    inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
    inet_pton(AF_INET, "10.0.2.2", &cfg.vhost);
    inet_pton(AF_INET, "10.0.2.15", &cfg.vdhcp_start);
    inet_pton(AF_INET, "10.0.2.3", &cfg.vnameserver);
    cfg.vhostname = "hengevm";
    cfg.if_mtu = 1500;
    cfg.if_mru = 1500;
    slirp = slirp_new(&cfg, &callbacks, NULL);
    if (!slirp) { hv_net_detach(); return -1; }
    if (getenv("HV_NET_FWD")) { /* debugging: "hostport:guestport", from this Mac's loopback into the guest */
        int hp, gp;
        struct in_addr h, g;
        if (sscanf(getenv("HV_NET_FWD"), "%d:%d", &hp, &gp) == 2) {
            inet_pton(AF_INET, "127.0.0.1", &h);
            inet_pton(AF_INET, "10.0.2.15", &g);
            if (slirp_add_hostfwd(slirp, 0, h, hp, g, gp) != 0) fprintf(stderr, "hengevm: no forward for port %d\n", hp);
        }
    }
    if (share_socket[0]) { /* 10.0.2.4:80 is the shared folder and clipboard: see share.c */
        struct in_addr addr;
        inet_pton(AF_INET, HV_SHARE_ADDR, &addr);
        if (slirp_add_unix(slirp, share_socket, &addr, 80) != 0) fprintf(stderr, "hengevm: net: no route to the shared folder\n");
    }
    net = n;
    n->transmit = transmit;
    if (pthread_create(&network_thread, NULL, net_thread, NULL) != 0) { hv_net_detach(); return -1; }
    thread_started = 1;
    return 0;
}

void hv_net_detach(void) {
    atomic_store(&stopping, 1);
    hv_dns_proxy_stop();
    if (thread_started) {
        char byte = 0;
        (void)!write(wake_pipe[1], &byte, 1);
        pthread_join(network_thread, NULL);
        thread_started = 0;
    }
    if (net) {
        net->transmit = NULL;
        if (machine->stats_interval && net->rx_frames)
            fprintf(stderr, "hengevm: network delivered %llu Ethernet frames in %llu guest receive buffers, "
                    "peak %d host sockets, reused subscriptions for %llu of %llu waits; sent %llu frames, "
                    "%llu checksummed here, %llu of many segments\n",
                    (unsigned long long)net->rx_frames, (unsigned long long)net->rx_buffers, wait_stats.peak_sockets,
                    (unsigned long long)wait_stats.reused, (unsigned long long)wait_stats.waits,
                    (unsigned long long)net->tx_frames, (unsigned long long)net->tx_checksums,
                    (unsigned long long)net->tx_joined);
    }
    if (slirp) slirp_cleanup(slirp);
    slirp = NULL;
    hv_net_wait_reset();
    if (queues_initialized) {
        Queue *queues[] = {&to_guest, &to_host};
        for (int i = 0; i < 2; i++) {
            Queue *q = queues[i];
            while (q->head != q->tail) free(q->f[q->head++ % QUEUE].data);
            pthread_mutex_destroy(&q->mu);
            memset(q, 0, sizeof *q);
        }
        queues_initialized = 0;
    }
    for (int i = 0; i < 2; i++) {
        if (wake_pipe[i] >= 0) close(wake_pipe[i]);
        wake_pipe[i] = -1;
    }
    memset(timers, 0, sizeof timers);
    net = NULL;
    machine = NULL;
}

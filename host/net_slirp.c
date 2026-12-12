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
#include "dns_proxy.h"
#include "share.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <libslirp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TO_GUEST_CAP 1024 /* power of two */
#define TO_GUEST_HWM 768  /* pause reading host sockets before dropping guest RX frames */
#define TO_GUEST_LWM 256  /* resume reading host sockets once guest drains below this */
#define TO_HOST_CAP 512   /* power of two */
#define INLINE_FRAME 1600 /* covers standard MTU=1500 Ethernet frames without malloc/free */
#define MAX_FRAME 65550
#define MAX_TIMERS 64
#define MAX_POLL 1024

typedef struct Frame {
    uint32_t len;
    uint8_t *heap; /* non-NULL only when len > INLINE_FRAME */
    uint8_t buf[INLINE_FRAME];
} Frame;

typedef struct Queue {
    Frame *f;
    uint32_t cap;
    uint32_t head, tail;
    _Atomic uint32_t count;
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
static int wake_pipe[2] = {-1, -1};
static pthread_t network_thread;
static int thread_started, queues_initialized;
static _Atomic int stopping;
static _Atomic int wake_armed;
static _Atomic int rx_backpressured;
static int cur_backpressured; /* net_thread-only snapshot for add_poll */
static int in_net_batch, net_rx_queued; /* net_thread-only coalescing for hv_machine_wake */
static Timer timers[MAX_TIMERS];
static struct pollfd pfds[MAX_POLL];
static int npfd;
uint64_t hv_net_tx_frames, hv_net_rx_frames;

static char share_socket[256];

void hv_net_set_share_socket(const char *path) {
    snprintf(share_socket, sizeof share_socket, "%s", path ? path : "");
}

static void wake_net_thread(void) {
    if (wake_pipe[1] >= 0 && !atomic_exchange_explicit(&wake_armed, 1, memory_order_seq_cst)) {
        char c = 0;
        (void)!write(wake_pipe[1], &c, 1);
    }
}

static int push(Queue *q, const uint8_t *data, uint32_t len) {
    if (!q->f) return 0;
    pthread_mutex_lock(&q->mu);
    int ok = (q->tail - q->head) < q->cap;
    if (ok) {
        Frame *f = &q->f[q->tail & (q->cap - 1)];
        if (len <= INLINE_FRAME) {
            memcpy(f->buf, data, len);
            f->heap = NULL;
        } else {
            f->heap = malloc(len);
            if (!f->heap) ok = 0;
            else memcpy(f->heap, data, len);
        }
        if (ok) {
            f->len = len;
            q->tail++;
            atomic_store_explicit(&q->count, q->tail - q->head, memory_order_seq_cst);
        }
    }
    pthread_mutex_unlock(&q->mu);
    return ok;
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

/* ---- slirp callbacks (all on the network thread) ---- */

static slirp_ssize_t send_packet(const void *buf, size_t len, void *opaque) {
    (void)opaque;
    if (len > MAX_FRAME) return (slirp_ssize_t)len;
    log_frame("rx", buf, (uint32_t)len);
    if (push(&to_guest, buf, (uint32_t)len)) {
        if (in_net_batch) net_rx_queued = 1;
        else hv_machine_wake(machine);
    }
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
    /* Disable Nagle on host TCP sockets (no-op on UDP/Unix sockets); keep SO_RCVBUF/SO_SNDBUF
       untouched so Darwin's SB_AUTOSIZE automatic TCP buffer scaling stays active. */
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

static void unregister_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)fd, (void)opaque;
}

static void notify(void *opaque) {
    (void)opaque;
    wake_net_thread();
}

static int add_poll(slirp_os_socket fd, int events, void *opaque) {
    (void)opaque;
    if (npfd == MAX_POLL) return -1;
    short ev = 0;
    if ((events & SLIRP_POLL_IN) && !cur_backpressured) ev |= POLLIN;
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

static void drain_to_host(void) {
    if (!to_host.f) return;
    while (atomic_load_explicit(&to_host.count, memory_order_acquire) > 0) {
        pthread_mutex_lock(&to_host.mu);
        uint32_t head = to_host.head;
        uint32_t avail = to_host.tail - head;
        pthread_mutex_unlock(&to_host.mu);
        if (!avail) break;
        uint32_t batch = avail > 64 ? 64 : avail;
        for (uint32_t i = 0; i < batch; i++) {
            Frame *f = &to_host.f[(head + i) & (to_host.cap - 1)];
            const uint8_t *data = f->heap ? f->heap : f->buf;
            slirp_input(slirp, data, (int)f->len);
            if (f->heap) {
                free(f->heap);
                f->heap = NULL;
            }
        }
        pthread_mutex_lock(&to_host.mu);
        to_host.head += batch;
        atomic_store_explicit(&to_host.count, to_host.tail - to_host.head, memory_order_seq_cst);
        pthread_mutex_unlock(&to_host.mu);
    }
}

static void *net_thread(void *unused) {
    (void)unused;
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    while (!atomic_load(&stopping)) {
        /* Feed any pending guest TX frames (including TCP ACKs) before blocking in poll(). */
        in_net_batch = 1;
        net_rx_queued = 0;
        drain_to_host();
        in_net_batch = 0;
        if (net_rx_queued) {
            net_rx_queued = 0;
            hv_machine_wake(machine);
        }

        /* Backpressure: if to_guest is near full, stop polling host sockets for POLLIN so
           the OS TCP receive window naturally paces downloads instead of dropping frames.
           Hysteresis: on at the high mark, off only once the guest has drained to the low mark
           (hv_net_poll wakes this thread then). */
        uint32_t queued = atomic_load_explicit(&to_guest.count, memory_order_acquire);
        int bp = cur_backpressured ? queued > TO_GUEST_LWM : queued >= TO_GUEST_HWM;
        atomic_store_explicit(&rx_backpressured, bp, memory_order_seq_cst);
        cur_backpressured = bp;

        uint32_t timeout = 1000;
        int64_t now = now_ms();
        for (int i = 0; i < MAX_TIMERS; i++)
            if (timers[i].used && timers[i].expire_ms >= 0) {
                int64_t left = timers[i].expire_ms - now;
                if (left < 0) left = 0;
                if ((uint64_t)left < timeout) timeout = (uint32_t)left;
            }
        if (atomic_load_explicit(&to_host.count, memory_order_acquire) > 0) timeout = 0;
        npfd = 0;
        pfds[npfd++] = (struct pollfd){wake_pipe[0], POLLIN, 0};
        slirp_pollfds_fill_socket(slirp, &timeout, add_poll, NULL);
        int r = poll(pfds, (nfds_t)npfd, (int)timeout);
        if (pfds[0].revents & POLLIN) {
            char buf[64];
            while (read(wake_pipe[0], buf, sizeof buf) > 0) {}
        }
        atomic_store_explicit(&wake_armed, 0, memory_order_seq_cst);

        in_net_batch = 1;
        net_rx_queued = 0;
        slirp_pollfds_poll(slirp, r < 0, get_revents, NULL);
        now = now_ms();
        for (int i = 0; i < MAX_TIMERS; i++)
            if (timers[i].used && timers[i].expire_ms >= 0 && timers[i].expire_ms <= now) {
                timers[i].expire_ms = -1;
                slirp_handle_timer(slirp, timers[i].id, timers[i].cb_opaque);
            }
        drain_to_host();
        in_net_batch = 0;
        if (net_rx_queued) {
            net_rx_queued = 0;
            hv_machine_wake(machine);
        }
    }
    return NULL;
}

/* A DNS lookup's thread (dns_proxy.c): its answer for the guest, or the query back for libslirp. */
static void dns_send(const uint8_t *frame, uint32_t len, int guest) {
    if (guest) {
        log_frame("rx dns", frame, len);
        if (push(&to_guest, frame, len)) hv_machine_wake(machine);
    } else if (push(&to_host, frame, len)) {
        wake_net_thread();
    }
}

/* CPU thread: the guest sent a frame. The network thread is woken at once (wake_net_thread coalesces: one pipe
   write until that thread runs), so it drains to_host while a long burst of the transmit queue (up to 1024
   descriptors) is still being read, instead of only at the end, when to_host (512) has overflowed. */
static void transmit(void *opaque, const uint8_t *frame, uint32_t len) {
    (void)opaque;
    hv_net_tx_frames++;
    log_frame("tx", frame, len);
    if (hv_dns_proxy_take(frame, len, dns_send)) return;
    if (push(&to_host, frame, len)) wake_net_thread();
}

static void on_tx_done(void *opaque) {
    (void)opaque;
    if (atomic_load_explicit(&to_host.count, memory_order_acquire) > 0) wake_net_thread();
    if (atomic_load_explicit(&to_guest.count, memory_order_acquire) > 0) hv_net_poll();
}

static void on_rx_ready(void *opaque) {
    (void)opaque;
    hv_net_poll();
}

/* hv_net_poll runs on CPU 0 (board_poll) and on whichever CPU notifies the device (on_tx_done, on_rx_ready).
   The receive virtqueue and to_guest's head have one consumer only: a CPU that finds another one delivering
   leaves a note, and the one delivering goes round again for it. */
static _Atomic int net_poll_busy, net_poll_again;
static void net_poll_one(void);

void hv_net_poll(void) {
    if (!net || !to_guest.f || atomic_load_explicit(&to_guest.count, memory_order_acquire) == 0) return;
    atomic_store_explicit(&net_poll_again, 1, memory_order_seq_cst);
    for (;;) {
        if (atomic_exchange_explicit(&net_poll_busy, 1, memory_order_seq_cst)) return; /* the one delivering sees the note */
        while (atomic_exchange_explicit(&net_poll_again, 0, memory_order_seq_cst)) net_poll_one();
        atomic_store_explicit(&net_poll_busy, 0, memory_order_seq_cst);
        /* A note left between the last check and the release: nobody else saw it busy-free yet, so take it. */
        if (!atomic_load_explicit(&net_poll_again, memory_order_seq_cst)) return;
    }
}

static void net_poll_one(void) {
    if (!net || !to_guest.f || atomic_load_explicit(&to_guest.count, memory_order_acquire) == 0) return;
    pthread_mutex_lock(&to_guest.mu);
    uint32_t head = to_guest.head;
    uint32_t avail = to_guest.tail - head;
    pthread_mutex_unlock(&to_guest.mu);
    if (!avail) return;
    uint32_t limit = avail > 256 ? 256 : avail;
    uint32_t consumed = 0;
    for (; consumed < limit; consumed++) {
        Frame *f = &to_guest.f[(head + consumed) & (to_guest.cap - 1)];
        const uint8_t *data = f->heap ? f->heap : f->buf;
        if (!hv_virtio_net_receive_noirq(net, data, f->len)) break;
        if (f->heap) {
            free(f->heap);
            f->heap = NULL;
        }
    }
    if (!consumed) return;
    hv_net_rx_frames += consumed;
    pthread_mutex_lock(&to_guest.mu);
    to_guest.head += consumed;
    uint32_t remaining = to_guest.tail - to_guest.head;
    atomic_store_explicit(&to_guest.count, remaining, memory_order_seq_cst);
    pthread_mutex_unlock(&to_guest.mu);
    hv_virtio_net_irq(net);
    if (remaining <= TO_GUEST_LWM && atomic_load_explicit(&rx_backpressured, memory_order_seq_cst)) {
        atomic_store_explicit(&rx_backpressured, 0, memory_order_release);
        wake_net_thread();
    }
}

int hv_net_attach(HvMachine *m, HvVirtioNet *n) {
    if (machine) return -1;
    machine = m;
    atomic_store(&stopping, 0);
    atomic_store(&wake_armed, 0);
    atomic_store(&rx_backpressured, 0);
    atomic_store(&net_poll_busy, 0);
    atomic_store(&net_poll_again, 0);
    hv_dns_proxy_start();
    hv_net_tx_frames = hv_net_rx_frames = 0;
    memset(&to_guest, 0, sizeof to_guest);
    memset(&to_host, 0, sizeof to_host);
    to_guest.cap = TO_GUEST_CAP;
    to_host.cap = TO_HOST_CAP;
    to_guest.f = calloc(TO_GUEST_CAP, sizeof *to_guest.f);
    to_host.f = calloc(TO_HOST_CAP, sizeof *to_host.f);
    pthread_mutex_init(&to_guest.mu, NULL);
    pthread_mutex_init(&to_host.mu, NULL);
    queues_initialized = 1;
    if (!to_guest.f || !to_host.f) { hv_net_detach(); return -1; }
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
    n->tx_done = on_tx_done;
    n->rx_ready = on_rx_ready;
    if (pthread_create(&network_thread, NULL, net_thread, NULL) != 0) { hv_net_detach(); return -1; }
    thread_started = 1;
    return 0;
}

void hv_net_detach(void) {
    atomic_store(&stopping, 1);
    hv_dns_proxy_stop();
    if (thread_started) {
        if (wake_pipe[1] >= 0) {
            char byte = 0;
            (void)!write(wake_pipe[1], &byte, 1);
        }
        pthread_join(network_thread, NULL);
        thread_started = 0;
    }
    if (net) {
        net->transmit = NULL;
        net->tx_done = NULL;
        net->rx_ready = NULL;
    }
    if (slirp) slirp_cleanup(slirp);
    slirp = NULL;
    if (queues_initialized) {
        Queue *queues[] = {&to_guest, &to_host};
        for (int i = 0; i < 2; i++) {
            Queue *q = queues[i];
            if (q->f) {
                while (q->head != q->tail) {
                    free(q->f[q->head & (q->cap - 1)].heap);
                    q->head++;
                }
                free(q->f);
            }
            pthread_mutex_destroy(&q->mu);
            memset(q, 0, sizeof *q);
        }
        queues_initialized = 0;
    }
    for (int i = 0; i < 2; i++) {
        if (wake_pipe[i] >= 0) close(wake_pipe[i]);
        wake_pipe[i] = -1;
    }
    atomic_store(&wake_armed, 0);
    atomic_store(&rx_backpressured, 0);
    memset(timers, 0, sizeof timers);
    net = NULL;
    machine = NULL;
}

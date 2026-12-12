// SPDX-License-Identifier: GPL-2.0-or-later
// xm2v-relay: on the Linux that hosts the macOS, in xnudrmd's place. The hosted system's libxnu_m2v reaches it through
// kexts/XnuDrm (the only door a sandboxed process has: no sockets there), and it carries each client's bytes to and from
// xm2v-server on the machine with the GPU.
//
// usage: xm2v-relay HOST PORT [-v]   |   xm2v-relay unix:PATH [-v]   (as root: /dev/xnu-hostcall is 0600)
//
// The bridge's messages (xnudrm_proto.h): XNUDRM_OPEN connects, XNUDRM_CLOSE closes, XNUDRM_IOCTL with arg0 = 1 sends
// the payload, and arg0 = 2 answers with what has arrived (non-blocking, at most arg1 bytes), arming POLLIN readiness
// notifications via /dev/fki-bus (FKI_BUS_GPU_READY) when empty.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "fki_bus_uapi.h"
#include "xnudrm_proto.h"
#define MAX_CLIENTS 1024
_Static_assert(MAX_CLIENTS <= FKI_BUS_UAPI_GPU_CLIENTS, "MAX_CLIENTS exceeds FKI_BUS_UAPI_GPU_CLIENTS");
enum { CONNECT_MS = 1000, RETRY_MS = 3000 };
enum { MAX_TX_QUEUE = 256 << 20, TX_PACE_BYTES = 16 << 20, TX_PACE_MS = 2, TX_SHRINK_CAP = 4 << 20 };

struct client {
    int fd;
    bool active;
    bool closing;
    bool dead;
    bool rx_armed;
    uint8_t *q;
    size_t q_head;
    size_t q_len;
    size_t q_cap;
};

static struct client clients[MAX_CLIENTS];
static pthread_mutex_t tx_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t tx_cv;
static int tx_wake[2] = { -1, -1 };
static int bus_fd = -1;
static const char *host, *port, *unix_path;
static char target_desc[256];
static int verbose;
// A connection to the renderer, or -errno. The hosted CPU that opens a Metal device waits in its host call for this, and
// every other host call behind it: at most CONNECT_MS, and after a failure the next tries within RETRY_MS fail at once.
static struct addrinfo *renderer;
static struct sockaddr_un unix_addr;

static void wake_tx(void) {
    uint8_t b = 1;
    ssize_t r = write(tx_wake[1], &b, 1);
    (void)r;
}

static void client_reap_locked(struct client *c) {
    if (c->fd >= 0) close(c->fd);
    free(c->q);
    c->fd = -1;
    c->q = NULL;
    c->q_head = c->q_len = c->q_cap = 0;
    c->active = false;
    c->closing = false;
    c->dead = false;
    c->rx_armed = false;
}

/*
 * Drain queued outbound bytes and monitor armed client sockets for POLLIN
 * asynchronously so /dev/xnu-hostcall never blocks an XNU CPU (which would
 * starve XNU IPIs and trigger a pmap TLB flush timeout panic). Only this
 * thread closes reaped client fds, so the hostcall thread can safely recv()
 * on active non-closing fds without races.
 */
static void *tx_pump(void *unused) {
    (void)unused;
    struct pollfd pfds[1 + MAX_CLIENTS];
    int slot_map[1 + MAX_CLIENTS];
    uint32_t ready_cids[MAX_CLIENTS];
    for (;;) {
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){ .fd = tx_wake[0], .events = POLLIN };
        pthread_mutex_lock(&tx_mu);
        for (int i = 1; i < MAX_CLIENTS; i++) {
            struct client *c = &clients[i];
            if (!c->active) continue;
            if (c->closing) {
                client_reap_locked(c);
                continue;
            }
            short ev = 0;
            if (c->q_len > 0 && !c->dead && c->fd >= 0) ev |= POLLOUT;
            if (c->rx_armed && c->fd >= 0) ev |= POLLIN;
            if (ev != 0) {
                slot_map[nfds] = i;
                pfds[nfds++] = (struct pollfd){ .fd = c->fd, .events = ev };
            }
        }
        pthread_mutex_unlock(&tx_mu);

        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & POLLIN) {
            uint8_t drain[64];
            while (read(tx_wake[0], drain, sizeof drain) > 0) {}
        }
        pthread_mutex_lock(&tx_mu);
        bool drained_any = false;
        size_t n_ready = 0;
        for (nfds_t k = 1; k < nfds; k++) {
            if (!pfds[k].revents) continue;
            int cid = slot_map[k];
            struct client *c = &clients[cid];
            if (!c->active) continue;
            if (c->closing) {
                client_reap_locked(c);
                continue;
            }
            if (c->rx_armed && (pfds[k].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
                c->rx_armed = false;
                ready_cids[n_ready++] = (uint32_t)cid;
            }
            if (pfds[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                c->dead = true;
                free(c->q); c->q = NULL; c->q_head = c->q_len = c->q_cap = 0;
                drained_any = true;
                continue;
            }
            if (c->q_len > 0 && (pfds[k].revents & POLLOUT)) {
                while (c->q_len > 0) {
                    ssize_t w = send(c->fd, c->q + c->q_head, c->q_len, MSG_DONTWAIT | MSG_NOSIGNAL);
                    if (w > 0) {
                        c->q_head += (size_t)w;
                        c->q_len -= (size_t)w;
                        drained_any = true;
                    } else if (w < 0 && errno == EINTR) {
                        continue;
                    } else if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        break;
                    } else {
                        c->dead = true;
                        free(c->q); c->q = NULL; c->q_head = c->q_len = c->q_cap = 0;
                        drained_any = true;
                        break;
                    }
                }
                if (c->q_len == 0) {
                    c->q_head = 0;
                    if (c->q_cap > TX_SHRINK_CAP) {
                        free(c->q); c->q = NULL; c->q_cap = 0;
                    }
                }
            }
        }
        if (drained_any) pthread_cond_broadcast(&tx_cv);
        pthread_mutex_unlock(&tx_mu);

        for (size_t i = 0; i < n_ready; i++) {
            __u32 u = ready_cids[i];
            if (ioctl(bus_fd, FKI_BUS_GPU_READY, &u) < 0)
                perror("FKI_BUS_GPU_READY");
        }
    }
    return NULL;
}

static int client_send(uint32_t cid, const uint8_t *p, size_t left, bool arm_rx) {
    int st = 0;
    bool need_wake = false;
    pthread_mutex_lock(&tx_mu);
    struct client *c = (cid > 0 && cid < MAX_CLIENTS) ? &clients[cid] : NULL;
    if (!c || !c->active || c->closing || c->fd < 0) {
        st = -EBADF;
    } else if (c->dead) {
        st = -EPIPE;
    } else {
        if (c->q_len == 0) {
            while (left > 0) {
                ssize_t w = send(c->fd, p, left, MSG_DONTWAIT | MSG_NOSIGNAL);
                if (w > 0) { p += w; left -= (size_t)w; continue; }
                if (w < 0 && errno == EINTR) continue;
                if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                c->dead = true;
                st = -EPIPE;
                break;
            }
        }
        if (!st && left > 0) {
            /* Gentle bounded backpressure (at most TX_PACE_MS = 20 ms, ~800x below
             * XNU's TLB flush IPI timeout) so a fast producer on a slow link paces
             * itself without ever stalling the calling XNU CPU. */
            if (c->q_len >= TX_PACE_BYTES) {
                struct timespec dl;
                clock_gettime(CLOCK_MONOTONIC, &dl);
                dl.tv_nsec += (long)TX_PACE_MS * 1000000L;
                if (dl.tv_nsec >= 1000000000L) { dl.tv_sec++; dl.tv_nsec -= 1000000000L; }
                while (c->active && !c->closing && !c->dead && c->q_len >= TX_PACE_BYTES) {
                    if (pthread_cond_timedwait(&tx_cv, &tx_mu, &dl) == ETIMEDOUT) break;
                }
            }
            if (!c->active || c->closing) {
                st = -EBADF;
            } else if (c->dead) {
                st = -EPIPE;
            } else if (left > MAX_TX_QUEUE || c->q_len > MAX_TX_QUEUE - left) {
                fprintf(stderr, "xm2v-relay: client %u outbound queue exceeded %u MiB; disconnecting\n",
                        cid, (unsigned)(MAX_TX_QUEUE >> 20));
                c->dead = true;
                free(c->q); c->q = NULL; c->q_head = c->q_len = c->q_cap = 0;
                st = -EPIPE;
            } else {
                if (c->q_head > 0 && c->q_head + c->q_len + left > c->q_cap) {
                    if (c->q_len > 0) memmove(c->q, c->q + c->q_head, c->q_len);
                    c->q_head = 0;
                }
                if (c->q_head + c->q_len + left > c->q_cap) {
                    size_t ncap = c->q_cap ? c->q_cap : (256 << 10);
                    while (ncap < c->q_head + c->q_len + left) ncap *= 2;
                    uint8_t *nq = realloc(c->q, ncap);
                    if (!nq) {
                        c->dead = true;
                        st = -ENOMEM;
                    } else {
                        c->q = nq;
                        c->q_cap = ncap;
                    }
                }
                if (!st) {
                    memcpy(c->q + c->q_head + c->q_len, p, left);
                    c->q_len += left;
                    need_wake = true;
                }
            }
        }
    }
    if (!st && arm_rx && c && c->active && !c->closing && !c->dead && !c->rx_armed) {
        c->rx_armed = true;
        need_wake = true;
    }
    pthread_mutex_unlock(&tx_mu);
    if (need_wake) wake_tx();
    return st;
}

static int dial(void) {
    static struct timespec failed; static int failure;
    struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
    if (failure && (now.tv_sec - failed.tv_sec) * 1000 + (now.tv_nsec - failed.tv_nsec) / 1000000 < RETRY_MS) return failure;
    int family = unix_path ? AF_UNIX : renderer->ai_family;
    int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), one = 1, sz = 8 << 20, e = 0;
    if (fd < 0) return -errno;
    const struct sockaddr *sa = unix_path ? (const struct sockaddr *)&unix_addr : renderer->ai_addr;
    socklen_t salen = unix_path ? (socklen_t)sizeof(unix_addr) : renderer->ai_addrlen;
    if (connect(fd, sa, salen)) {
        struct pollfd p = { .fd = fd, .events = POLLOUT }; socklen_t el = sizeof e;
        if (errno != EINPROGRESS && errno != EAGAIN) e = errno;
        else if (poll(&p, 1, CONNECT_MS) != 1) e = ETIMEDOUT;
        else getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
    }
    if (e) { close(fd); failure = -e; failed = now; return -e; }
    failure = 0;
    if (!unix_path) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz); setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
    return fd;
}
int main(int argc, char **argv) {
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;
    if (argc >= 2 && strncmp(argv[1], "unix:", 5) == 0) {
        unix_path = argv[1] + 5;
        verbose = argc > 2 && strcmp(argv[2], "-v") == 0;
        if (!unix_path[0] || strlen(unix_path) >= sizeof unix_addr.sun_path) {
            fprintf(stderr, "xm2v-relay: invalid unix path: %s\n", argv[1]);
            return 2;
        }
        memset(&unix_addr, 0, sizeof unix_addr);
        unix_addr.sun_family = AF_UNIX;
        strncpy(unix_addr.sun_path, unix_path, sizeof unix_addr.sun_path - 1);
        snprintf(target_desc, sizeof target_desc, "unix:%s", unix_path);
    } else if (argc >= 3) {
        host = argv[1]; port = argv[2]; verbose = argc > 3;
        struct addrinfo hints = { .ai_socktype = SOCK_STREAM };
        if (getaddrinfo(host, port, &hints, &renderer) || !renderer) { fprintf(stderr, "xm2v-relay: %s:%s: no such address\n", host, port); return 1; }
        snprintf(target_desc, sizeof target_desc, "%s:%s", host, port);
    } else {
        fprintf(stderr, "usage: %s HOST PORT [-v] | %s unix:PATH [-v]\n", argv[0], argv[0]);
        return 2;
    }
    int probe = dial();	// before any hosted system waits on it
    if (probe < 0) { fprintf(stderr, "xm2v-relay: renderer %s: %s\n", target_desc, strerror(-probe)); return 1; }
    close(probe);
    bus_fd = open(FKI_BUS_DEV_PATH, O_RDWR | O_CLOEXEC);
    if (bus_fd < 0) { perror(FKI_BUS_DEV_PATH); return 1; }
    if (pipe2(tx_wake, O_NONBLOCK | O_CLOEXEC) < 0) { perror("pipe2"); return 1; }
    pthread_condattr_t cva;
    pthread_condattr_init(&cva);
    pthread_condattr_setclock(&cva, CLOCK_MONOTONIC);
    pthread_cond_init(&tx_cv, &cva);
    pthread_condattr_destroy(&cva);
    pthread_t tx_thr;
    if (pthread_create(&tx_thr, NULL, tx_pump, NULL) != 0) { perror("pthread_create"); return 1; }
    pthread_detach(tx_thr);
    int hc = open("/dev/xnu-hostcall", O_RDWR | O_CLOEXEC);
    if (hc < 0) { perror("/dev/xnu-hostcall"); return 1; }
    size_t cap = 8 + XNUDRM_MAX_MSG + sizeof(struct xnudrm_hdr);
    uint8_t *msg = malloc(cap), *rep = malloc(cap);
    fprintf(stderr, "xm2v-relay: serving, renderer %s\n", target_desc);
    unsigned long calls = 0, sent = 0, got = 0, empty = 0;
    for (;;) {
        ssize_t n = read(hc, msg, cap);
        if (n < 0) { if (errno == EINTR || errno == EAGAIN) continue; perror("read"); return 1; }
        struct xnudrm_hdr *h = (void *)(msg + 8), *rh = (void *)(rep + 8);
        uint8_t *payload = (uint8_t *)(h + 1), *rpayload = (uint8_t *)(rh + 1);
        uint32_t rlen = 0; int st = 0;
        memcpy(rep, msg, 8);
        if ((size_t)n < 8 + sizeof *h || h->magic != XNUDRM_MAGIC || h->payload_len > (size_t)n - 8 - sizeof *h) {
            *rh = (struct xnudrm_hdr){ .magic = XNUDRM_MAGIC, .status = -EINVAL };
            if (write(hc, rep, 8 + sizeof *rh) < 0) perror("write");
            continue;
        }
        *rh = *h; rh->payload_len = 0;
        switch (h->op) {
        case XNUDRM_OPEN: {
            if (h->arg0 != XNUDRM_VERSION) { st = -EPROTO; break; }
            int s = dial();
            if (s < 0) { st = s; fprintf(stderr, "xm2v-relay: renderer %s: %s\n", target_desc, strerror(-s)); break; }
            int c;
            pthread_mutex_lock(&tx_mu);
            for (c = 1; c < MAX_CLIENTS && clients[c].active; c++) ;
            if (c == MAX_CLIENTS) {
                pthread_mutex_unlock(&tx_mu);
                close(s);
                st = -EMFILE;
                break;
            }
            clients[c] = (struct client){ .fd = s, .active = true };
            pthread_mutex_unlock(&tx_mu);
            rh->client = c;
            if (verbose) fprintf(stderr, "open: client %d\n", c);
            break; }
        case XNUDRM_CLOSE: {
            bool wake = false;
            pthread_mutex_lock(&tx_mu);
            struct client *c = (h->client > 0 && h->client < MAX_CLIENTS) ? &clients[h->client] : NULL;
            if (!c || !c->active || c->closing) {
                st = -EBADF;
            } else {
                c->closing = true;
                c->rx_armed = false;
                free(c->q); c->q = NULL; c->q_head = c->q_len = c->q_cap = 0;
                if (c->fd >= 0) shutdown(c->fd, SHUT_RDWR);
                wake = true;
            }
            pthread_mutex_unlock(&tx_mu);
            if (wake) wake_tx();
            if (verbose && !st) fprintf(stderr, "close: client %u\n", h->client);
            break; }
        case XNUDRM_IOCTL:
            if (h->arg0 == 1) {
                st = client_send(h->client, payload, h->payload_len, h->arg1 != 0);
                if (!st) sent += h->payload_len;
            } else if (h->arg0 == 2) {
                int fd = -1;
                bool was_dead = false;
                pthread_mutex_lock(&tx_mu);
                struct client *c = (h->client > 0 && h->client < MAX_CLIENTS) ? &clients[h->client] : NULL;
                if (c && c->active && !c->closing) { fd = c->fd; was_dead = c->dead; }
                pthread_mutex_unlock(&tx_mu);
                if (fd < 0) { st = -EBADF; break; }
                size_t max = h->arg1 < XNUDRM_MAX_MSG - 4096 ? (size_t)h->arg1 : XNUDRM_MAX_MSG - 4096;
                ssize_t r = recv(fd, rpayload, max, MSG_DONTWAIT);
                if (r > 0) { rlen = (uint32_t)r; got += (unsigned long)r; }
                else if (r == 0) st = -EPIPE;
                else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) st = -EPIPE;
                else if (was_dead) st = -EPIPE;
                else {
                    bool need_wake = false;
                    pthread_mutex_lock(&tx_mu);
                    c = &clients[h->client];
                    if (c->active && !c->closing && c->fd == fd && !c->rx_armed) {
                        c->rx_armed = true;
                        need_wake = true;
                    }
                    pthread_mutex_unlock(&tx_mu);
                    if (need_wake) wake_tx();
                    empty++;
                }
            } else st = -ENOSYS;
            break;
        default: st = -ENOSYS;
        }
        rh->status = st; rh->payload_len = rlen;
        if (write(hc, rep, 8 + sizeof *rh + rlen) < 0 && errno != ESTALE) perror("write");
        if (verbose && !(++calls % 100000)) fprintf(stderr, "%lu calls, %lu bytes sent, %lu received, %lu receives with nothing\n", calls, sent, got, empty);
    }
}

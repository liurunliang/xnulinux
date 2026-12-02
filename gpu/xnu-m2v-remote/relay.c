// SPDX-License-Identifier: GPL-2.0-or-later
// xm2v-relay: on the Linux that hosts the macOS, in xnudrmd's place. The hosted system's libxnu_m2v reaches it through
// kexts/XnuDrm (the only door a sandboxed process has: no sockets there), and it carries each client's bytes to and from
// xm2v-server on the machine with the GPU.
//
// usage: xm2v-relay HOST PORT [-v]   |   xm2v-relay unix:PATH [-v]   (as root: /dev/xnu-hostcall is 0600)
//
// The bridge's messages (xnudrm_proto.h): XNUDRM_OPEN connects, XNUDRM_CLOSE closes, XNUDRM_IOCTL with arg0 = 1 sends
// the payload, arg0 = 2 answers with what has arrived (non-blocking, at most arg1 bytes), and arg0 = 3 waits briefly
// (high 32 bits of arg1 in us, capped at 250 us) when empty before answering so local RPCs return in a single hostcall.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "xnudrm_proto.h"
#define MAX_CLIENTS 1024
static int clients[MAX_CLIENTS];	// socket + 1
static const char *host, *port, *unix_path;
static char target_desc[256];
static int verbose;
// A connection to the renderer, or -errno. The hosted CPU that opens a Metal device waits in its host call for this, and
// every other host call behind it: at most CONNECT_MS, and after a failure the next tries within RETRY_MS fail at once.
enum { CONNECT_MS = 1000, RETRY_MS = 3000, MAX_WAIT_US = 250 };
static struct addrinfo *renderer;
static struct sockaddr_un unix_addr;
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
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK);
    if (!unix_path) setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof sz); setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof sz);
    return fd;
}
int main(int argc, char **argv) {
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
        int fd = h->client && h->client < MAX_CLIENTS ? clients[h->client] - 1 : -1;
        switch (h->op) {
        case XNUDRM_OPEN: {
            int c;
            if (h->arg0 != XNUDRM_VERSION) { st = -EPROTO; break; }
            for (c = 1; c < MAX_CLIENTS && clients[c]; c++) ;
            if (c == MAX_CLIENTS) { st = -EMFILE; break; }
            int s = dial();
            if (s < 0) { st = s; fprintf(stderr, "xm2v-relay: renderer %s: %s\n", target_desc, strerror(-s)); break; }
            clients[c] = s + 1; rh->client = c;
            if (verbose) fprintf(stderr, "open: client %d\n", c);
            break; }
        case XNUDRM_CLOSE:
            if (fd < 0) { st = -EBADF; break; }
            close(fd); clients[h->client] = 0;
            if (verbose) fprintf(stderr, "close: client %u\n", h->client);
            break;
        case XNUDRM_IOCTL:
            if (fd < 0) { st = -EBADF; break; }
            if (h->arg0 == 1) {
                const uint8_t *p = payload; size_t left = h->payload_len;
                while (left) { ssize_t w = send(fd, p, left, MSG_NOSIGNAL); if (w < 0 && errno == EINTR) continue; if (w <= 0) { st = -EPIPE; break; } p += w; left -= w; }
                sent += h->payload_len;
            } else if (h->arg0 == 2 || h->arg0 == 3) {
                uint64_t raw_max = h->arg0 == 3 ? (h->arg1 & 0xffffffffull) : h->arg1;
                size_t max = raw_max < XNUDRM_MAX_MSG - 4096 ? (size_t)raw_max : XNUDRM_MAX_MSG - 4096;
                ssize_t r = recv(fd, rpayload, max, MSG_DONTWAIT);
                if (h->arg0 == 3 && r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    uint32_t wait_us = (uint32_t)(h->arg1 >> 32);
                    if (!wait_us) wait_us = 150;
                    if (wait_us > MAX_WAIT_US) wait_us = MAX_WAIT_US;
                    struct pollfd pfd = { .fd = fd, .events = POLLIN };
                    struct timespec ts = { .tv_sec = 0, .tv_nsec = (long)wait_us * 1000L };
                    if (ppoll(&pfd, 1, &ts, NULL) > 0)
                        r = recv(fd, rpayload, max, MSG_DONTWAIT);
                }
                if (r > 0) { rlen = (uint32_t)r; got += (unsigned long)r; }
                else if (r == 0) st = -EPIPE;
                else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) st = -EPIPE;
                else empty++;
            } else st = -ENOSYS;
            break;
        default: st = -ENOSYS;
        }
        rh->status = st; rh->payload_len = rlen;
        if (write(hc, rep, 8 + sizeof *rh + rlen) < 0 && errno != ESTALE) perror("write");
        if (verbose && !(++calls % 100000)) fprintf(stderr, "%lu calls, %lu bytes sent, %lu received, %lu receives with nothing\n", calls, sent, got, empty);
    }
}

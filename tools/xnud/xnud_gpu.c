// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_gpu.c: Non-blocking /dev/xnu-hostcall Metal-to-Vulkan relay and isolated
 * xm2v-server child process supervisor for xnud.
 *
 * Uses non-blocking sockets with per-client outbound queues, an async poll()
 * TX/RX pump with bounded backpressure pacing (preventing XNU pmap TLB flush
 * IPI timeouts during slow Vulkan shader compiles), and event-driven RX
 * readiness notifications via FKI_BUS_GPU_READY (no polling sleeps), while
 * supervising xm2v-server in its own process group with automatic crash
 * restart and clean teardown.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "../../gpu/xnu-drm/xnudrm_proto.h"
#include "xnud.h"

#define MAX_GPU_CLIENTS 1024
_Static_assert(MAX_GPU_CLIENTS == FKI_BUS_UAPI_GPU_CLIENTS,
	       "MAX_GPU_CLIENTS must match FKI_BUS_UAPI_GPU_CLIENTS");

enum {
	CONNECT_MS    = 1000,
	RETRY_MS      = 3000,
	MAX_TX_QUEUE  = 256 << 20,
	TX_PACE_BYTES = 16 << 20,
	TX_PACE_MS    = 2,
	TX_SHRINK_CAP = 4 << 20,
};

struct gpu_client {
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

struct xnud_relay {
	struct gpu_client clients[MAX_GPU_CLIENTS];
	void (*ready)(void *ctx, uint32_t cid);
	void *ready_ctx;
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int wake[2];
	int stopping;
	pthread_t tx_tid;
	bool tx_started;
};

struct xnud_gpu {
	enum xnud_gpu_mode mode;
	char server_bin[256];
	char lib_dir[256];
	char icd_path[256];
	char cache_dir[256];
	char log_path[256];
	char dmabuf_sock[256];
	char hc_path[128];
	char target_desc[256];

	bool is_unix;
	char unix_path[108];
	struct sockaddr_un unix_addr;
	char host[128];
	char port[32];
	struct addrinfo *renderer;

	struct xnud_relay *relay;
	int hc_fd;
	int bus_fd;
	int stopping;
	int hc_done;
	pthread_t hc_tid;
	bool hc_started;
	bool verbose;

	/* Dial backoff state (protected by dial_mu) */
	pthread_mutex_t dial_mu;
	struct timespec fail_ts;
	int last_fail_err;

	/* Supervised xm2v-server process state */
	pid_t server_pid;
	pid_t server_pgid;
	uint64_t server_start_ms;
	uint64_t respawn_at_ms;
	uint64_t backoff_ms;
	uint64_t server_restarts;
	uint64_t total_calls;
};

static void wake_relay(struct xnud_relay *r)
{
	if (r->wake[1] >= 0) {
		uint8_t b = 1;
		ssize_t w = write(r->wake[1], &b, 1);
		(void)w;
	}
}

static void client_reap_locked(struct gpu_client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	free(c->q);
	c->fd = -1;
	c->q = NULL;
	c->q_head = c->q_len = c->q_cap = 0;
	c->active = false;
	c->closing = false;
	c->dead = false;
	c->rx_armed = false;
}

static void *tx_pump_thread(void *arg)
{
	struct xnud_relay *r = arg;
	struct pollfd pfds[1 + MAX_GPU_CLIENTS];
	int slot_map[1 + MAX_GPU_CLIENTS];
	uint32_t ready_cids[MAX_GPU_CLIENTS];

	for (;;) {
		nfds_t nfds = 0;
		pfds[nfds++] = (struct pollfd){ .fd = r->wake[0], .events = POLLIN };

		pthread_mutex_lock(&r->mu);
		bool stop = (r->stopping != 0);
		for (int i = 1; i < MAX_GPU_CLIENTS; i++) {
			struct gpu_client *c = &r->clients[i];
			if (!c->active)
				continue;
			if (c->closing || stop) {
				client_reap_locked(c);
				continue;
			}
			short ev = 0;
			if (c->q_len > 0 && !c->dead && c->fd >= 0)
				ev |= POLLOUT;
			if (c->rx_armed && c->fd >= 0)
				ev |= POLLIN;
			if (ev != 0) {
				slot_map[nfds] = i;
				pfds[nfds++] = (struct pollfd){ .fd = c->fd, .events = ev };
			}
		}
		pthread_mutex_unlock(&r->mu);
		if (stop)
			break;

		int pr = poll(pfds, nfds, -1);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfds[0].revents & POLLIN) {
			uint8_t drain[64];
			while (read(r->wake[0], drain, sizeof(drain)) > 0)
				;
		}

		pthread_mutex_lock(&r->mu);
		bool drained_any = false;
		size_t n_ready = 0;
		for (nfds_t k = 1; k < nfds; k++) {
			if (!pfds[k].revents)
				continue;
			int cid = slot_map[k];
			struct gpu_client *c = &r->clients[cid];
			if (!c->active)
				continue;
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
				free(c->q);
				c->q = NULL;
				c->q_head = c->q_len = c->q_cap = 0;
				drained_any = true;
				continue;
			}
			if (c->q_len > 0 && (pfds[k].revents & POLLOUT)) {
				while (c->q_len > 0) {
					ssize_t w = send(c->fd, c->q + c->q_head, c->q_len,
							 MSG_DONTWAIT | MSG_NOSIGNAL);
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
						free(c->q);
						c->q = NULL;
						c->q_head = c->q_len = c->q_cap = 0;
						drained_any = true;
						break;
					}
				}
				if (c->q_len == 0) {
					c->q_head = 0;
					if (c->q_cap > TX_SHRINK_CAP) {
						free(c->q);
						c->q = NULL;
						c->q_cap = 0;
					}
				}
			}
		}
		if (drained_any)
			pthread_cond_broadcast(&r->cv);
		pthread_mutex_unlock(&r->mu);

		if (r->ready) {
			for (size_t i = 0; i < n_ready; i++)
				r->ready(r->ready_ctx, ready_cids[i]);
		}
	}
	return NULL;
}

struct xnud_relay *xnud_relay_create(void (*ready)(void *ctx, uint32_t cid), void *ctx)
{
	struct xnud_relay *r = calloc(1, sizeof(*r));
	if (!r)
		return NULL;
	r->ready = ready;
	r->ready_ctx = ctx;
	for (int i = 0; i < MAX_GPU_CLIENTS; i++)
		r->clients[i].fd = -1;
	r->wake[0] = r->wake[1] = -1;
	pthread_mutex_init(&r->mu, NULL);

	pthread_condattr_t cva;
	pthread_condattr_init(&cva);
	pthread_condattr_setclock(&cva, CLOCK_MONOTONIC);
	pthread_cond_init(&r->cv, &cva);
	pthread_condattr_destroy(&cva);

	if (pipe2(r->wake, O_NONBLOCK | O_CLOEXEC) < 0) {
		xnud_relay_destroy(r);
		return NULL;
	}
	if (pthread_create(&r->tx_tid, NULL, tx_pump_thread, r) != 0) {
		xnud_relay_destroy(r);
		return NULL;
	}
	r->tx_started = true;
	return r;
}

void xnud_relay_destroy(struct xnud_relay *r)
{
	if (!r)
		return;
	pthread_mutex_lock(&r->mu);
	r->stopping = 1;
	pthread_cond_broadcast(&r->cv);
	pthread_mutex_unlock(&r->mu);
	wake_relay(r);

	if (r->tx_started) {
		pthread_join(r->tx_tid, NULL);
		r->tx_started = false;
	}
	pthread_mutex_lock(&r->mu);
	for (int i = 1; i < MAX_GPU_CLIENTS; i++) {
		if (r->clients[i].active)
			client_reap_locked(&r->clients[i]);
	}
	pthread_mutex_unlock(&r->mu);

	if (r->wake[0] >= 0) close(r->wake[0]);
	if (r->wake[1] >= 0) close(r->wake[1]);
	pthread_cond_destroy(&r->cv);
	pthread_mutex_destroy(&r->mu);
	free(r);
}

int xnud_relay_add_client(struct xnud_relay *r, int fd)
{
	int c;
	pthread_mutex_lock(&r->mu);
	for (c = 1; c < MAX_GPU_CLIENTS && r->clients[c].active; c++)
		;
	if (c == MAX_GPU_CLIENTS) {
		pthread_mutex_unlock(&r->mu);
		return -EMFILE;
	}
	r->clients[c] = (struct gpu_client){ .fd = fd, .active = true };
	pthread_mutex_unlock(&r->mu);
	return c;
}

int xnud_relay_send(struct xnud_relay *r, uint32_t cid, const uint8_t *p, size_t left)
{
	int st = 0;
	bool need_wake = false;

	pthread_mutex_lock(&r->mu);
	struct gpu_client *c = (cid > 0 && cid < MAX_GPU_CLIENTS) ? &r->clients[cid] : NULL;
	if (!c || !c->active || c->closing || c->fd < 0) {
		st = -EBADF;
	} else if (c->dead) {
		st = -EPIPE;
	} else {
		if (c->q_len == 0) {
			while (left > 0) {
				ssize_t w = send(c->fd, p, left, MSG_DONTWAIT | MSG_NOSIGNAL);
				if (w > 0) {
					p += w;
					left -= (size_t)w;
					continue;
				}
				if (w < 0 && errno == EINTR)
					continue;
				if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
					break;
				c->dead = true;
				st = -EPIPE;
				break;
			}
		}
		if (!st && left > 0) {
			if (c->q_len >= TX_PACE_BYTES) {
				struct timespec dl;
				clock_gettime(CLOCK_MONOTONIC, &dl);
				dl.tv_nsec += (long)TX_PACE_MS * 1000000L;
				if (dl.tv_nsec >= 1000000000L) {
					dl.tv_sec++;
					dl.tv_nsec -= 1000000000L;
				}
				while (c->active && !c->closing && !c->dead &&
				       !r->stopping && c->q_len >= TX_PACE_BYTES) {
					if (pthread_cond_timedwait(&r->cv, &r->mu, &dl) == ETIMEDOUT)
						break;
				}
			}
			if (!c->active || c->closing) {
				st = -EBADF;
			} else if (c->dead) {
				st = -EPIPE;
			} else if (left > MAX_TX_QUEUE || c->q_len > MAX_TX_QUEUE - left) {
				xnud_err("gpu", "client %u outbound queue exceeded %u MiB; disconnecting",
					 cid, (unsigned)(MAX_TX_QUEUE >> 20));
				c->dead = true;
				free(c->q);
				c->q = NULL;
				c->q_head = c->q_len = c->q_cap = 0;
				st = -EPIPE;
			} else {
				if (c->q_head > 0 && c->q_head + c->q_len + left > c->q_cap) {
					if (c->q_len > 0)
						memmove(c->q, c->q + c->q_head, c->q_len);
					c->q_head = 0;
				}
				if (c->q_head + c->q_len + left > c->q_cap) {
					size_t ncap = c->q_cap ? c->q_cap : (256 << 10);
					while (ncap < c->q_head + c->q_len + left)
						ncap *= 2;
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
	pthread_mutex_unlock(&r->mu);
	if (need_wake)
		wake_relay(r);
	return st;
}

int xnud_relay_recv(struct xnud_relay *r, uint32_t cid, uint8_t *buf, size_t max, size_t *out_len)
{
	if (out_len)
		*out_len = 0;
	int fd = -1;
	bool was_dead = false;
	pthread_mutex_lock(&r->mu);
	struct gpu_client *c = (cid > 0 && cid < MAX_GPU_CLIENTS) ? &r->clients[cid] : NULL;
	if (c && c->active && !c->closing) {
		fd = c->fd;
		was_dead = c->dead;
	}
	pthread_mutex_unlock(&r->mu);
	if (fd < 0)
		return -EBADF;

	ssize_t n = recv(fd, buf, max, MSG_DONTWAIT);
	if (n > 0) {
		if (out_len)
			*out_len = (size_t)n;
		return 0;
	}
	if (n == 0)
		return -EPIPE;
	int err = errno;
	if (err != EAGAIN && err != EWOULDBLOCK && err != EINTR)
		return -EPIPE;
	if (was_dead)
		return -EPIPE;

	bool need_wake = false;
	pthread_mutex_lock(&r->mu);
	c = &r->clients[cid];
	if (c->active && !c->closing && c->fd == fd && !c->rx_armed) {
		c->rx_armed = true;
		need_wake = true;
	}
	pthread_mutex_unlock(&r->mu);
	if (need_wake)
		wake_relay(r);
	return 0;
}

int xnud_relay_close_client(struct xnud_relay *r, uint32_t cid)
{
	int st = 0;
	bool wake = false;
	pthread_mutex_lock(&r->mu);
	struct gpu_client *c = (cid > 0 && cid < MAX_GPU_CLIENTS) ? &r->clients[cid] : NULL;
	if (!c || !c->active || c->closing) {
		st = -EBADF;
	} else {
		c->closing = true;
		c->rx_armed = false;
		free(c->q);
		c->q = NULL;
		c->q_head = c->q_len = c->q_cap = 0;
		if (c->fd >= 0)
			shutdown(c->fd, SHUT_RDWR);
		wake = true;
	}
	pthread_mutex_unlock(&r->mu);
	if (wake)
		wake_relay(r);
	return st;
}

size_t xnud_relay_client_qlen(struct xnud_relay *r, uint32_t cid)
{
	size_t qlen = 0;
	pthread_mutex_lock(&r->mu);
	if (cid > 0 && cid < MAX_GPU_CLIENTS && r->clients[cid].active)
		qlen = r->clients[cid].q_len;
	pthread_mutex_unlock(&r->mu);
	return qlen;
}

static int gpu_dial(struct xnud_gpu *gpu, bool honor_backoff)
{
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	if (honor_backoff) {
		pthread_mutex_lock(&gpu->dial_mu);
		int prev = gpu->last_fail_err;
		long elapsed = (now.tv_sec - gpu->fail_ts.tv_sec) * 1000L +
			       (now.tv_nsec - gpu->fail_ts.tv_nsec) / 1000000L;
		pthread_mutex_unlock(&gpu->dial_mu);
		if (prev && elapsed < RETRY_MS)
			return prev;
	}

	int family = gpu->is_unix ? AF_UNIX : gpu->renderer->ai_family;
	int fd = socket(family, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -errno;

	const struct sockaddr *sa = gpu->is_unix ? (const struct sockaddr *)&gpu->unix_addr
						 : gpu->renderer->ai_addr;
	socklen_t salen = gpu->is_unix ? (socklen_t)sizeof(gpu->unix_addr)
				       : gpu->renderer->ai_addrlen;
	int e = 0;
	if (connect(fd, sa, salen) < 0) {
		struct pollfd p = { .fd = fd, .events = POLLOUT };
		socklen_t el = sizeof(e);
		if (errno != EINPROGRESS && errno != EAGAIN)
			e = errno;
		else if (poll(&p, 1, CONNECT_MS) != 1)
			e = ETIMEDOUT;
		else
			getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
	}
	if (e) {
		close(fd);
		if (honor_backoff) {
			pthread_mutex_lock(&gpu->dial_mu);
			gpu->last_fail_err = -e;
			gpu->fail_ts = now;
			pthread_mutex_unlock(&gpu->dial_mu);
		}
		return -e;
	}

	pthread_mutex_lock(&gpu->dial_mu);
	gpu->last_fail_err = 0;
	pthread_mutex_unlock(&gpu->dial_mu);

	int one = 1, sz = 8 << 20;
	if (!gpu->is_unix)
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
	return fd;
}

static void reset_dial_backoff(struct xnud_gpu *gpu)
{
	pthread_mutex_lock(&gpu->dial_mu);
	gpu->last_fail_err = 0;
	pthread_mutex_unlock(&gpu->dial_mu);
}

static bool spawn_xm2v_server(struct xnud_gpu *gpu)
{
	if (gpu->is_unix)
		unlink(gpu->unix_path);
	if (gpu->cache_dir[0])
		(void)mkdir(gpu->cache_dir, 0755);

	pid_t pid = fork();
	if (pid < 0) {
		xnud_err("gpu", "fork(xm2v-server) failed: %s", strerror(errno));
		return false;
	}
	if (pid == 0) {
		/* Reset signal mask inherited from signalfd parent. */
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, NULL);

		/* Place xm2v-server in its own process group for clean teardown. */
		(void)setpgid(0, 0);
		(void)prctl(PR_SET_PDEATHSIG, SIGTERM);

		if (gpu->lib_dir[0]) {
			const char *cur = getenv("LD_LIBRARY_PATH");
			char lbuf[512];
			if (cur && cur[0])
				snprintf(lbuf, sizeof(lbuf), "%s:%s", gpu->lib_dir, cur);
			else
				snprintf(lbuf, sizeof(lbuf), "%s", gpu->lib_dir);
			setenv("LD_LIBRARY_PATH", lbuf, 1);
		}
		if (gpu->dmabuf_sock[0])
			setenv("XNUD_DMABUF_SOCK", gpu->dmabuf_sock, 1);
		else
			unsetenv("XNUD_DMABUF_SOCK");

		int null_fd = open("/dev/null", O_RDONLY);
		if (null_fd >= 0) {
			dup2(null_fd, STDIN_FILENO);
			if (null_fd > STDERR_FILENO)
				close(null_fd);
		}
		if (gpu->log_path[0]) {
			int lfd = open(gpu->log_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
			if (lfd >= 0) {
				dup2(lfd, STDOUT_FILENO);
				dup2(lfd, STDERR_FILENO);
				if (lfd > STDERR_FILENO)
					close(lfd);
			}
		}

		char *argv[6];
		argv[0] = gpu->server_bin;
		argv[1] = gpu->target_desc;
		argv[2] = "libvulkan.so.1";
		argv[3] = gpu->icd_path;
		argv[4] = gpu->cache_dir[0] ? gpu->cache_dir : "/var/cache/xnulinux/m2v-cache";
		argv[5] = NULL;
		execv(gpu->server_bin, argv);
		_exit(127);
	}

	(void)setpgid(pid, pid);
	gpu->server_pid = pid;
	gpu->server_pgid = pid;
	gpu->server_start_ms = xnud_now_ms();

	/* Wait up to 5s for xm2v-server to bind & accept connections. */
	for (int i = 0; i < 100; i++) {
		int status = 0;
		pid_t w = waitpid(pid, &status, WNOHANG);
		if (w == pid) {
			gpu->server_pid = -1;
			gpu->server_pgid = -1;
			xnud_err("gpu", "xm2v-server exited early (status=%d)", status);
			return false;
		}
		int probe = gpu_dial(gpu, false);
		if (probe >= 0) {
			close(probe);
			reset_dial_backoff(gpu);
			xnud_log("gpu", "supervised xm2v-server pid=%d listening on %s",
				 (int)pid, gpu->target_desc);
			return true;
		}
		usleep(50000);
	}

	xnud_err("gpu", "timed out waiting for xm2v-server on %s", gpu->target_desc);
	kill(-pid, SIGTERM);
	usleep(100000);
	kill(-pid, SIGKILL);
	while (waitpid(-pid, NULL, WNOHANG) > 0)
		;
	gpu->server_pid = -1;
	gpu->server_pgid = -1;
	return false;
}

static void kill_xm2v_server_group(struct xnud_gpu *gpu)
{
	if (gpu->server_pgid <= 0)
		return;
	pid_t pgid = gpu->server_pgid;
	(void)kill(-pgid, SIGTERM);
	for (int i = 0; i < 20; i++) {
		while (waitpid(-pgid, NULL, WNOHANG) > 0)
			;
		if (kill(-pgid, 0) < 0 && errno == ESRCH)
			break;
		usleep(100000);
	}
	if (kill(-pgid, 0) == 0) {
		(void)kill(-pgid, SIGKILL);
		usleep(50000);
	}
	while (waitpid(-pgid, NULL, WNOHANG) > 0)
		;
	gpu->server_pid = -1;
	gpu->server_pgid = -1;
	if (gpu->is_unix)
		unlink(gpu->unix_path);
}

static void *hostcall_thread(void *arg)
{
	struct xnud_gpu *gpu = arg;
	size_t cap = 8 + XNUDRM_MAX_MSG + sizeof(struct xnudrm_hdr);
	uint8_t *msg = malloc(cap);
	uint8_t *rep = malloc(cap);
	if (!msg || !rep) {
		free(msg);
		free(rep);
		__atomic_store_n(&gpu->hc_done, 1, __ATOMIC_RELEASE);
		return NULL;
	}

	xnud_log("gpu", "serving %s -> renderer %s", gpu->hc_path, gpu->target_desc);

	while (!__atomic_load_n(&gpu->stopping, __ATOMIC_ACQUIRE)) {
		ssize_t n = read(gpu->hc_fd, msg, cap);
		if (n < 0) {
			if (errno == EINTR) {
				if (__atomic_load_n(&gpu->stopping, __ATOMIC_ACQUIRE))
					break;
				continue;
			}
			if (errno == EAGAIN)
				continue;
			xnud_err("gpu", "read(%s) failed: %s", gpu->hc_path, strerror(errno));
			break;
		}
		if ((size_t)n < 8 + sizeof(struct xnudrm_hdr))
			continue;

		struct xnudrm_hdr *h = (void *)(msg + 8);
		struct xnudrm_hdr *rh = (void *)(rep + 8);
		uint8_t *payload = (uint8_t *)(h + 1);
		uint8_t *rpayload = (uint8_t *)(rh + 1);
		uint32_t rlen = 0;
		int st = 0;

		memcpy(rep, msg, 8);
		if (h->magic != XNUDRM_MAGIC || h->payload_len > (size_t)n - 8 - sizeof(*h)) {
			*rh = (struct xnudrm_hdr){ .magic = XNUDRM_MAGIC, .status = -EINVAL };
			ssize_t w = write(gpu->hc_fd, rep, 8 + sizeof(*rh));
			(void)w;
			continue;
		}

		*rh = *h;
		rh->payload_len = 0;

		switch (h->op) {
		case XNUDRM_OPEN: {
			if (h->arg0 != XNUDRM_VERSION) {
				st = -EPROTO;
				break;
			}
			int s = gpu_dial(gpu, true);
			if (s < 0) {
				st = s;
				xnud_err("gpu", "renderer %s: %s", gpu->target_desc, strerror(-s));
				break;
			}
			int cid = xnud_relay_add_client(gpu->relay, s);
			if (cid < 0) {
				close(s);
				st = cid;
				break;
			}
			rh->client = (uint32_t)cid;
			break;
		}
		case XNUDRM_CLOSE:
			st = xnud_relay_close_client(gpu->relay, h->client);
			break;
		case XNUDRM_IOCTL:
			if (h->arg0 == 1) {
				st = xnud_relay_send(gpu->relay, h->client, payload, h->payload_len);
			} else if (h->arg0 == 2) {
				size_t max = (h->arg1 < XNUDRM_MAX_MSG - 4096)
						 ? (size_t)h->arg1 : (XNUDRM_MAX_MSG - 4096);
				size_t got = 0;
				st = xnud_relay_recv(gpu->relay, h->client, rpayload, max, &got);
				rlen = (uint32_t)got;
			} else {
				st = -ENOSYS;
			}
			break;
		default:
			st = -ENOSYS;
			break;
		}

		rh->status = st;
		rh->payload_len = rlen;
		ssize_t w = write(gpu->hc_fd, rep, 8 + sizeof(*rh) + rlen);
		if (w < 0 && errno != ESTALE && !__atomic_load_n(&gpu->stopping, __ATOMIC_ACQUIRE))
			xnud_err("gpu", "write(%s) failed: %s", gpu->hc_path, strerror(errno));
		__atomic_add_fetch(&gpu->total_calls, 1ULL, __ATOMIC_RELAXED);
	}

	free(msg);
	free(rep);
	__atomic_store_n(&gpu->hc_done, 1, __ATOMIC_RELEASE);
	return NULL;
}

static bool parse_gpu_target(struct xnud_gpu *gpu, const char *target)
{
	if (!target || !target[0])
		return false;
	if (strncmp(target, "unix:", 5) == 0) {
		const char *p = target + 5;
		if (!p[0] || strlen(p) >= sizeof(gpu->unix_addr.sun_path))
			return false;
		gpu->is_unix = true;
		snprintf(gpu->unix_path, sizeof(gpu->unix_path), "%s", p);
		memset(&gpu->unix_addr, 0, sizeof(gpu->unix_addr));
		gpu->unix_addr.sun_family = AF_UNIX;
		strncpy(gpu->unix_addr.sun_path, p, sizeof(gpu->unix_addr.sun_path) - 1);
		snprintf(gpu->target_desc, sizeof(gpu->target_desc), "unix:%s", p);
		return true;
	}
	const char *colon = strrchr(target, ':');
	if (!colon || colon == target || !colon[1])
		return false;
	size_t hlen = (size_t)(colon - target);
	if (hlen >= sizeof(gpu->host) || strlen(colon + 1) >= sizeof(gpu->port))
		return false;
	memcpy(gpu->host, target, hlen);
	gpu->host[hlen] = '\0';
	snprintf(gpu->port, sizeof(gpu->port), "%s", colon + 1);
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(gpu->host, gpu->port, &hints, &gpu->renderer) != 0 || !gpu->renderer)
		return false;
	snprintf(gpu->target_desc, sizeof(gpu->target_desc), "%s:%s", gpu->host, gpu->port);
	return true;
}

static void gpu_ready_cb(void *ctx, uint32_t cid)
{
	struct xnud_gpu *gpu = ctx;
	if (!gpu || gpu->bus_fd < 0)
		return;
	__u32 u = cid;
	if (ioctl(gpu->bus_fd, FKI_BUS_GPU_READY, &u) < 0 &&
	    !__atomic_load_n(&gpu->stopping, __ATOMIC_ACQUIRE))
		xnud_err("gpu", "FKI_BUS_GPU_READY(%u) failed: %s", cid, strerror(errno));
}

struct xnud_gpu *xnud_gpu_start(const struct xnud_config *cfg)
{
	if (!cfg || cfg->gpu_mode == XNUD_GPU_OFF)
		return NULL;

	struct xnud_gpu *gpu = calloc(1, sizeof(*gpu));
	if (!gpu)
		return NULL;
	gpu->mode = cfg->gpu_mode;
	gpu->hc_fd = -1;
	gpu->bus_fd = -1;
	gpu->server_pid = -1;
	gpu->server_pgid = -1;
	gpu->backoff_ms = 200;
	gpu->verbose = cfg->verbose;
	pthread_mutex_init(&gpu->dial_mu, NULL);

	snprintf(gpu->hc_path, sizeof(gpu->hc_path), "%s",
		 cfg->hostcall_dev ? cfg->hostcall_dev : "/dev/xnu-hostcall");
	if (cfg->gpu_server_bin)
		snprintf(gpu->server_bin, sizeof(gpu->server_bin), "%s", cfg->gpu_server_bin);
	if (cfg->gpu_lib_dir)
		snprintf(gpu->lib_dir, sizeof(gpu->lib_dir), "%s", cfg->gpu_lib_dir);
	if (cfg->gpu_icd)
		snprintf(gpu->icd_path, sizeof(gpu->icd_path), "%s", cfg->gpu_icd);
	if (cfg->gpu_cache_dir)
		snprintf(gpu->cache_dir, sizeof(gpu->cache_dir), "%s", cfg->gpu_cache_dir);
	if (cfg->gpu_log_path)
		snprintf(gpu->log_path, sizeof(gpu->log_path), "%s", cfg->gpu_log_path);
	if (cfg->dmabuf_sock_path && cfg->dmabuf_sock_path[0] &&
	    strcmp(cfg->dmabuf_sock_path, "none") != 0)
		snprintf(gpu->dmabuf_sock, sizeof(gpu->dmabuf_sock), "%s", cfg->dmabuf_sock_path);

	if (!parse_gpu_target(gpu, cfg->gpu_target)) {
		xnud_err("gpu", "invalid --gpu-target '%s'", cfg->gpu_target ? cfg->gpu_target : "");
		xnud_gpu_stop(gpu);
		return NULL;
	}

	if (gpu->mode == XNUD_GPU_LOCAL_VK) {
		if (!gpu->server_bin[0] || !gpu->icd_path[0]) {
			xnud_err("gpu", "local-vk mode requires --gpu-server-bin and --gpu-icd");
			xnud_gpu_stop(gpu);
			return NULL;
		}
		if (!spawn_xm2v_server(gpu)) {
			xnud_gpu_stop(gpu);
			return NULL;
		}
	} else {
		int probe = gpu_dial(gpu, false);
		if (probe < 0) {
			xnud_err("gpu", "remote renderer %s unreachable: %s",
				 gpu->target_desc, strerror(-probe));
			xnud_gpu_stop(gpu);
			return NULL;
		}
		close(probe);
	}

	const char *bus_path = (cfg->bus_dev_path && cfg->bus_dev_path[0])
				   ? cfg->bus_dev_path : FKI_BUS_DEV_PATH;
	gpu->bus_fd = open(bus_path, O_RDWR | O_CLOEXEC);
	if (gpu->bus_fd < 0) {
		xnud_err("gpu", "cannot open %s: %s", bus_path, strerror(errno));
		xnud_gpu_stop(gpu);
		return NULL;
	}

	gpu->relay = xnud_relay_create(gpu_ready_cb, gpu);
	if (!gpu->relay) {
		xnud_err("gpu", "failed to start async TX/RX relay");
		xnud_gpu_stop(gpu);
		return NULL;
	}

	gpu->hc_fd = open(gpu->hc_path, O_RDWR | O_CLOEXEC);
	if (gpu->hc_fd < 0) {
		xnud_err("gpu", "cannot open %s: %s", gpu->hc_path, strerror(errno));
		xnud_gpu_stop(gpu);
		return NULL;
	}

	if (pthread_create(&gpu->hc_tid, NULL, hostcall_thread, gpu) != 0) {
		xnud_err("gpu", "pthread_create(hostcall) failed: %s", strerror(errno));
		xnud_gpu_stop(gpu);
		return NULL;
	}
	gpu->hc_started = true;
	return gpu;
}

void xnud_gpu_stop(struct xnud_gpu *gpu)
{
	if (!gpu)
		return;
	__atomic_store_n(&gpu->stopping, 1, __ATOMIC_RELEASE);

	if (gpu->hc_started) {
		/* Interrupt blocking read(/dev/xnu-hostcall) cleanly with SIGUSR2. */
		for (int i = 0; i < 200; i++) {
			if (__atomic_load_n(&gpu->hc_done, __ATOMIC_ACQUIRE))
				break;
			(void)pthread_kill(gpu->hc_tid, SIGUSR2);
			usleep(10000);
		}
		pthread_join(gpu->hc_tid, NULL);
		gpu->hc_started = false;
	}
	if (gpu->hc_fd >= 0) {
		close(gpu->hc_fd);
		gpu->hc_fd = -1;
	}
	if (gpu->relay) {
		xnud_relay_destroy(gpu->relay);
		gpu->relay = NULL;
	}
	if (gpu->bus_fd >= 0) {
		close(gpu->bus_fd);
		gpu->bus_fd = -1;
	}
	if (gpu->mode == XNUD_GPU_LOCAL_VK)
		kill_xm2v_server_group(gpu);
	if (gpu->renderer) {
		freeaddrinfo(gpu->renderer);
		gpu->renderer = NULL;
	}
	pthread_mutex_destroy(&gpu->dial_mu);
	free(gpu);
}

void xnud_gpu_on_sigchld(struct xnud_gpu *gpu)
{
	if (!gpu || gpu->mode != XNUD_GPU_LOCAL_VK || gpu->server_pid <= 0)
		return;
	int status = 0;
	pid_t pid = waitpid(gpu->server_pid, &status, WNOHANG);
	if (pid == gpu->server_pid) {
		uint64_t uptime = xnud_now_ms() - gpu->server_start_ms;
		if (uptime >= 10000ULL)
			gpu->backoff_ms = 200;
		xnud_err("gpu", "xm2v-server pid=%d exited (%s=%d) after %llums; restarting in %llums",
			 (int)pid,
			 WIFSIGNALED(status) ? "signal" : "code",
			 WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status),
			 (unsigned long long)uptime,
			 (unsigned long long)gpu->backoff_ms);
		kill_xm2v_server_group(gpu);
		gpu->respawn_at_ms = xnud_now_ms() + gpu->backoff_ms;
		if (gpu->backoff_ms < 5000ULL)
			gpu->backoff_ms *= 2;
	}
}

void xnud_gpu_on_timer(struct xnud_gpu *gpu, uint64_t now)
{
	if (!gpu || gpu->mode != XNUD_GPU_LOCAL_VK || !gpu->respawn_at_ms)
		return;
	if (now < gpu->respawn_at_ms)
		return;
	gpu->respawn_at_ms = 0;
	if (spawn_xm2v_server(gpu)) {
		gpu->server_restarts++;
		xnud_log("gpu", "xm2v-server recovered (pid=%d, restarts=%llu)",
			 (int)gpu->server_pid, (unsigned long long)gpu->server_restarts);
	} else {
		gpu->respawn_at_ms = xnud_now_ms() + gpu->backoff_ms;
		if (gpu->backoff_ms < 5000ULL)
			gpu->backoff_ms *= 2;
	}
}

bool xnud_gpu_needs_timer(const struct xnud_gpu *gpu)
{
	return gpu && gpu->respawn_at_ms != 0;
}

void xnud_gpu_format_status(const struct xnud_gpu *gpu, char *buf, size_t cap)
{
	if (!gpu) {
		snprintf(buf, cap, "disabled");
		return;
	}
	uint64_t calls = __atomic_load_n(&gpu->total_calls, __ATOMIC_RELAXED);
	snprintf(buf, cap, "mode=%s target=%s server_pid=%d restarts=%llu calls=%llu",
		 gpu->mode == XNUD_GPU_LOCAL_VK ? "local-vk" : "remote",
		 gpu->target_desc, (int)gpu->server_pid,
		 (unsigned long long)gpu->server_restarts,
		 (unsigned long long)calls);
}

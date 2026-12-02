// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-clipd: Zero-copy Linux <-> macOS bidirectional clipboard daemon.
 *
 * Maps /dev/xnu-clip read-write and bridges UTF-8 text between macOS
 * xnu-clip-agent and the Linux Wayland (wl-copy/wl-paste) or X11 (xclip/xsel)
 * clipboard.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "xnu_clip_shm.h"

struct xnu_clip_info {
	uint64_t size;
	uint64_t seq;
	uint32_t flags;
	uint32_t reserved;
};

#define XNU_CLIP_FLAG_ACTIVE	(1U << 0)
#define XNU_CLIP_GET_INFO	_IOR('C', 1, struct xnu_clip_info)

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool has_cmd(const char *name)
{
	char cmd[128];
	snprintf(cmd, sizeof(cmd), "command -v %s >/dev/null 2>&1", name);
	return system(cmd) == 0;
}

enum clip_backend {
	CLIP_NONE = 0,
	CLIP_WAYLAND,
	CLIP_XCLIP,
	CLIP_XSEL,
};

static enum clip_backend detect_backend(void)
{
	if (getenv("WAYLAND_DISPLAY") && has_cmd("wl-copy") && has_cmd("wl-paste"))
		return CLIP_WAYLAND;
	if (getenv("DISPLAY") && has_cmd("xclip"))
		return CLIP_XCLIP;
	if (getenv("DISPLAY") && has_cmd("xsel"))
		return CLIP_XSEL;
	return CLIP_NONE;
}

static ssize_t read_linux_clip(enum clip_backend bk, uint8_t *buf, size_t cap)
{
	const char *cmd = NULL;
	if (bk == CLIP_WAYLAND) cmd = "wl-paste --no-newline --type text/plain 2>/dev/null";
	else if (bk == CLIP_XCLIP) cmd = "xclip -o -selection clipboard 2>/dev/null";
	else if (bk == CLIP_XSEL) cmd = "xsel -ob 2>/dev/null";
	else return -1;

	FILE *fp = popen(cmd, "r");
	if (!fp)
		return -1;
	size_t total = 0;
	while (total < cap) {
		size_t n = fread(buf + total, 1, cap - total, fp);
		if (n == 0)
			break;
		total += n;
	}
	int st = pclose(fp);
	if (st != 0)
		return -1;
	return (ssize_t)total;
}

static void write_linux_clip(enum clip_backend bk, const uint8_t *buf, size_t len)
{
	const char *cmd = NULL;
	if (bk == CLIP_WAYLAND) cmd = "wl-copy --type text/plain 2>/dev/null";
	else if (bk == CLIP_XCLIP) cmd = "xclip -i -selection clipboard 2>/dev/null";
	else if (bk == CLIP_XSEL) cmd = "xsel -ib 2>/dev/null";
	else return;

	FILE *fp = popen(cmd, "w");
	if (!fp)
		return;
	size_t off = 0;
	while (off < len) {
		size_t n = fwrite(buf + off, 1, len - off, fp);
		if (n == 0)
			break;
		off += n;
	}
	pclose(fp);
}

static void push_host_clip(struct xnu_clip_shm_hdr *shm, const uint8_t *buf, size_t len)
{
	if (!len || len > XNU_CLIP_MAX_DATA)
		return;
	uint64_t seq = __atomic_load_n(&shm->host_seq, __ATOMIC_RELAXED);
	seq = (seq & ~1ULL) + 1ULL;
	__atomic_store_n(&shm->host_seq, seq, __ATOMIC_RELEASE);
	memcpy(xnu_clip_host_buf(shm), buf, len);
	shm->host_len = (uint32_t)len;
	shm->host_mime = 0;
	__atomic_store_n(&shm->host_seq, seq + 1ULL, __ATOMIC_RELEASE);
}

int main(int argc, char **argv)
{
	const char *dev_path = "/dev/xnu-clip";
	int wait_sec = 30;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) {
			dev_path = argv[++i];
		} else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
			wait_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			fprintf(stderr, "Usage: %s [--dev /dev/xnu-clip] [--wait SEC]\n", argv[0]);
			return 0;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	enum clip_backend bk = detect_backend();
	if (bk == CLIP_NONE) {
		fprintf(stderr, "xnu-clipd: no Wayland/X11 clipboard helper (wl-clipboard/xclip/xsel) active; exiting\n");
		return 0;
	}

	int fd = -1;
	struct xnu_clip_info info = {0};
	struct xnu_clip_shm_hdr *shm = NULL;
	uint64_t deadline = now_ms() + (uint64_t)(wait_sec > 0 ? wait_sec : 0) * 1000ULL;

	while (!g_stop) {
		fd = open(dev_path, O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			if (ioctl(fd, XNU_CLIP_GET_INFO, &info) == 0 &&
			    (info.flags & XNU_CLIP_FLAG_ACTIVE) && info.size >= XNU_CLIP_SHM_SIZE) {
				void *p = mmap(NULL, (size_t)info.size, PROT_READ | PROT_WRITE,
					       MAP_SHARED, fd, 0);
				if (p != MAP_FAILED) {
					shm = p;
					break;
				}
			}
			close(fd);
			fd = -1;
		}
		if (now_ms() >= deadline)
			break;
		usleep(100000);
	}

	if (!shm) {
		fprintf(stderr, "xnu-clipd: timed out waiting for %s\n", dev_path);
		return 1;
	}

	if (__atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE) != XNU_CLIP_SHM_MAGIC) {
		shm->version = XNU_CLIP_SHM_VERSION;
		__atomic_store_n(&shm->magic, XNU_CLIP_SHM_MAGIC, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&shm->host_ready, 1U, __ATOMIC_RELEASE);
	fprintf(stderr, "xnu-clipd: serving %s (backend=%s)\n", dev_path,
		bk == CLIP_WAYLAND ? "wayland" : bk == CLIP_XCLIP ? "xclip" : "xsel");

	uint8_t *cur = malloc(XNU_CLIP_MAX_DATA);
	uint8_t *last = malloc(XNU_CLIP_MAX_DATA);
	size_t last_len = 0;
	uint64_t last_guest_seq = __atomic_load_n(&shm->guest_seq, __ATOMIC_ACQUIRE) & ~1ULL;
	uint64_t last_poll = 0;

	if (!cur || !last)
		goto out;

	while (!g_stop) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 300);
		if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR)))
			break;

		/* Pull macOS -> Linux */
		for (int attempt = 0; attempt < 4; attempt++) {
			uint64_t s1 = __atomic_load_n(&shm->guest_seq, __ATOMIC_ACQUIRE);
			if ((s1 & 1ULL) || s1 == last_guest_seq)
				break;
			uint32_t glen = shm->guest_len;
			if (glen == 0 || glen > XNU_CLIP_MAX_DATA) {
				last_guest_seq = s1;
				break;
			}
			memcpy(cur, xnu_clip_guest_buf(shm), glen);
			uint64_t s2 = __atomic_load_n(&shm->guest_seq, __ATOMIC_ACQUIRE);
			if (s1 != s2)
				continue;
			last_guest_seq = s2;
			if (glen != last_len || memcmp(cur, last, glen) != 0) {
				memcpy(last, cur, glen);
				last_len = glen;
				write_linux_clip(bk, last, last_len);
			}
			break;
		}

		/* Poll Linux -> macOS every ~400ms */
		uint64_t now = now_ms();
		if (now - last_poll >= 400ULL) {
			last_poll = now;
			ssize_t n = read_linux_clip(bk, cur, XNU_CLIP_MAX_DATA);
			if (n > 0 && ((size_t)n != last_len || memcmp(cur, last, (size_t)n) != 0)) {
				memcpy(last, cur, (size_t)n);
				last_len = (size_t)n;
				push_host_clip(shm, last, last_len);
			}
		}
	}

out:
	free(cur);
	free(last);
	__atomic_store_n(&shm->host_ready, 0U, __ATOMIC_RELEASE);
	munmap(shm, (size_t)info.size);
	close(fd);
	return 0;
}

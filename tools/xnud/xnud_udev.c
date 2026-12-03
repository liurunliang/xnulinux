// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_udev.c: Native Linux AF_NETLINK (NETLINK_KOBJECT_UEVENT) hotplug monitor
 * and common logging/clock utilities.
 *
 * Uses the stable kernel kobject uevent netlink broadcast group directly with
 * zero libudev-dev build dependency. Parses NUL-delimited KEY=VALUE messages
 * for drm, input, sound, block, power_supply, backlight, and acpi subsystems.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/netlink.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "xnud.h"

uint64_t xnud_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

void xnud_log(const char *subsys, const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "xnud[%s]: ", subsys);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

void xnud_err(const char *subsys, const char *fmt, ...)
{
	va_list ap;
	fprintf(stderr, "xnud[%s]: ERROR: ", subsys);
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static void copy_field(char *dst, size_t cap, const char *src, size_t n)
{
	if (!cap)
		return;
	if (n >= cap)
		n = cap - 1;
	memcpy(dst, src, n);
	dst[n] = '\0';
}

bool xnud_uevent_parse(const char *buf, size_t len, struct xnud_uevent *ev)
{
	if (!buf || !len || !ev)
		return false;
	memset(ev, 0, sizeof(*ev));

	/*
	 * Skip libudev group-2 binary header ("libudev\0" + 32-byte header with
	 * payload offset at bytes 16..19) if ever delivered, otherwise parse
	 * kernel group-1 NUL-delimited lines starting with "<action>@<devpath>\0".
	 */
	size_t off = 0;
	if (len >= 40 && memcmp(buf, "libudev", 8) == 0) {
		uint32_t prop_off = 0;
		memcpy(&prop_off, buf + 16, sizeof(prop_off));
		if (prop_off >= 40 && prop_off < len)
			off = prop_off;
		else
			return false;
	}

	while (off < len) {
		const char *s = buf + off;
		size_t rem = len - off;
		const char *nul = memchr(s, '\0', rem);
		size_t slen = nul ? (size_t)(nul - s) : rem;
		off += slen + (nul ? 1 : 0);

		if (!slen)
			continue;
		const char *eq = memchr(s, '=', slen);
		if (!eq)
			continue;
		size_t klen = (size_t)(eq - s);
		const char *v = eq + 1;
		size_t vlen = slen - klen - 1;

		if (klen == 6 && memcmp(s, "ACTION", 6) == 0) {
			copy_field(ev->action, sizeof(ev->action), v, vlen);
		} else if (klen == 9 && memcmp(s, "SUBSYSTEM", 9) == 0) {
			copy_field(ev->subsystem, sizeof(ev->subsystem), v, vlen);
		} else if (klen == 7 && memcmp(s, "DEVTYPE", 7) == 0) {
			copy_field(ev->devtype, sizeof(ev->devtype), v, vlen);
		} else if (klen == 7 && memcmp(s, "DEVNAME", 7) == 0) {
			copy_field(ev->devname, sizeof(ev->devname), v, vlen);
		} else if (klen == 7 && memcmp(s, "DEVPATH", 7) == 0) {
			copy_field(ev->devpath, sizeof(ev->devpath), v, vlen);
		} else if (klen == 7 && memcmp(s, "HOTPLUG", 7) == 0) {
			ev->hotplug = (vlen == 1 && v[0] == '1');
		}
	}

	return ev->action[0] != '\0' && ev->subsystem[0] != '\0';
}

int xnud_udev_open(void)
{
	int fd = socket(AF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC,
			NETLINK_KOBJECT_UEVENT);
	if (fd < 0) {
		xnud_err("udev", "socket(NETLINK_KOBJECT_UEVENT) failed: %s", strerror(errno));
		return -1;
	}

	int rcvbuf = 256 * 1024;
	setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

	struct sockaddr_nl sa;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_pid = 0;
	sa.nl_groups = 1U; /* kernel kobject uevent multicast group */

	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		xnud_err("udev", "bind(NETLINK_KOBJECT_UEVENT) failed: %s", strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

int xnud_udev_read(int nl_fd, struct xnud_uevent *ev)
{
	char buf[8192];
	struct sockaddr_nl peer;
	socklen_t peerlen = sizeof(peer);
	ssize_t n = recvfrom(nl_fd, buf, sizeof(buf), MSG_DONTWAIT,
			     (struct sockaddr *)&peer, &peerlen);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
		return -errno;
	}
	/* Reject spoofed unicast/userspace netlink messages: kernel broadcasts have nl_pid == 0. */
	if (peer.nl_pid != 0)
		return 0;
	if (!xnud_uevent_parse(buf, (size_t)n, ev))
		return 0;
	return 1;
}

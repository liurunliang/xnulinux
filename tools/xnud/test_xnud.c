// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_xnud.c: Deterministic unit tests for xnud subsystems (ASan/UBSan).
 *
 * Tests:
 *   1. Native NETLINK_KOBJECT_UEVENT parser (kernel group-1 & libudev group-2)
 *   2. Safe USB disk filter (transport, size, mounts, swaps, root/boot/rootfs exclusions)
 *   3. ALSA card selection & USB headset/DAC hotplug prioritization
 *   4. Non-blocking GPU async TX relay queue & peer disconnect detection
 *   5. Power supply, panel backlight, and ACPI lid telemetry scanner
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <drm/drm_mode.h>
#include "../../fki-ko/fki_bus_uapi.h"
#include "../hosted/xnu_audio_shm.h"
#include "../hosted/xnu_cursor_shm.h"
#include "dmabuf_proto.h"
#include "shm_proto.h"
#include "xnudrm_proto.h"
#include "xnud.h"

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(desc, cond) do { \
	if (cond) { \
		printf("  [PASS] %s\n", (desc)); \
		g_pass++; \
	} else { \
		printf("  [FAIL] %s (line %d)\n", (desc), __LINE__); \
		g_fail++; \
	} \
} while (0)

static void write_file(const char *path, const char *content)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	assert(fd >= 0);
	size_t len = strlen(content);
	assert(write(fd, content, len) == (ssize_t)len);
	close(fd);
}

static void mkdir_p(const char *path)
{
	char tmp[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s", path);
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	mkdir(tmp, 0755);
}

static void rm_rf(const char *path)
{
	char cmd[PATH_MAX + 32];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
	int r = system(cmd);
	(void)r;
}

/* ---- 1. Uevent parser ---- */
static void test_uevent_parser(void)
{
	printf("=== 1. NETLINK_KOBJECT_UEVENT parser ===\n");
	struct xnud_uevent ev;

	const char usb_add[] =
		"add@/devices/pci0000:00/0000:00:14.0/usb2/2-1/2-1:1.0/host2/target2:0:0/2:0:0:0/block/sdc\0"
		"ACTION=add\0"
		"DEVPATH=/devices/pci0000:00/0000:00:14.0/usb2/2-1/block/sdc\0"
		"SUBSYSTEM=block\0"
		"DEVNAME=sdc\0"
		"DEVTYPE=disk\0";
	CHECK("parses USB block disk add uevent",
	      xnud_uevent_parse(usb_add, sizeof(usb_add), &ev) &&
	      strcmp(ev.action, "add") == 0 &&
	      strcmp(ev.subsystem, "block") == 0 &&
	      strcmp(ev.devtype, "disk") == 0 &&
	      strcmp(ev.devname, "sdc") == 0 &&
	      !ev.hotplug);

	const char drm_hp[] =
		"change@/devices/pci0000:00/0000:00:02.0/drm/card0\0"
		"ACTION=change\0"
		"SUBSYSTEM=drm\0"
		"DEVNAME=dri/card0\0"
		"HOTPLUG=1\0";
	CHECK("parses DRM HOTPLUG=1 change uevent",
	      xnud_uevent_parse(drm_hp, sizeof(drm_hp), &ev) &&
	      strcmp(ev.action, "change") == 0 &&
	      strcmp(ev.subsystem, "drm") == 0 &&
	      strcmp(ev.devname, "dri/card0") == 0 &&
	      ev.hotplug);

	const char in_add[] =
		"add@/devices/pci0000:00/usb1/input/input12/event7\0"
		"ACTION=add\0"
		"SUBSYSTEM=input\0"
		"DEVNAME=input/event7\0";
	CHECK("parses input evdev add uevent",
	      xnud_uevent_parse(in_add, sizeof(in_add), &ev) &&
	      strcmp(ev.action, "add") == 0 &&
	      strcmp(ev.subsystem, "input") == 0 &&
	      strcmp(ev.devname, "input/event7") == 0);

	const char snd_rm[] =
		"remove@/devices/pci0000:00/usb1/sound/card1/pcmC1D0p\0"
		"ACTION=remove\0"
		"SUBSYSTEM=sound\0"
		"DEVNAME=snd/pcmC1D0p\0";
	CHECK("parses sound PCM remove uevent",
	      xnud_uevent_parse(snd_rm, sizeof(snd_rm), &ev) &&
	      strcmp(ev.action, "remove") == 0 &&
	      strcmp(ev.subsystem, "sound") == 0 &&
	      strcmp(ev.devname, "snd/pcmC1D0p") == 0);

	/* Group-2 libudev binary header prefix (40 bytes, properties offset at byte 16) */
	char udev_msg[256];
	memset(udev_msg, 0, sizeof(udev_msg));
	memcpy(udev_msg, "libudev", 8);
	uint32_t prop_off = 40;
	memcpy(udev_msg + 16, &prop_off, sizeof(prop_off));
	const char props[] = "ACTION=change\0SUBSYSTEM=power_supply\0DEVPATH=/devices/LNXSYSTM/BAT0\0";
	memcpy(udev_msg + 40, props, sizeof(props));
	CHECK("parses libudev group-2 prefixed uevent",
	      xnud_uevent_parse(udev_msg, 40 + sizeof(props), &ev) &&
	      strcmp(ev.action, "change") == 0 &&
	      strcmp(ev.subsystem, "power_supply") == 0 &&
	      strcmp(ev.devpath, "/devices/LNXSYSTM/BAT0") == 0);

	/* Missing SUBSYSTEM or empty buffer must fail cleanly */
	const char bad_msg[] = "ACTION=add\0DEVNAME=foo\0";
	CHECK("rejects incomplete uevent without SUBSYSTEM",
	      !xnud_uevent_parse(bad_msg, sizeof(bad_msg), &ev));
	CHECK("rejects empty uevent buffer",
	      !xnud_uevent_parse("", 0, &ev));
}

static void fmt_path(char *out, size_t cap, const char *a, const char *b)
{
	int n = snprintf(out, cap, "%s/%s", a, b);
	assert(n > 0 && (size_t)n < cap);
}

/* ---- 2. Safe USB storage filter ---- */
static void make_fake_disk(const char *root, const char *bus_subpath, const char *devname,
			   const char *sectors, const char *majmin,
			   const char *part_name, const char *part_majmin)
{
	char real_dir[1024], link_path[1024], p[1536];
	int n = snprintf(real_dir, sizeof(real_dir), "%s/devices/%s/block/%s", root, bus_subpath, devname);
	assert(n > 0 && (size_t)n < sizeof(real_dir));
	mkdir_p(real_dir);

	fmt_path(p, sizeof(p), real_dir, "size");
	write_file(p, sectors);
	fmt_path(p, sizeof(p), real_dir, "dev");
	write_file(p, majmin);

	if (part_name && part_majmin) {
		fmt_path(p, sizeof(p), real_dir, part_name);
		mkdir_p(p);
		n = snprintf(p, sizeof(p), "%s/%s/dev", real_dir, part_name);
		assert(n > 0 && (size_t)n < sizeof(p));
		write_file(p, part_majmin);
	}

	n = snprintf(link_path, sizeof(link_path), "%s/sys_block/%s", root, devname);
	assert(n > 0 && (size_t)n < sizeof(link_path));
	assert(symlink(real_dir, link_path) == 0);
}

static void test_usb_storage_filter(const char *tmp)
{
	printf("=== 2. Safe USB disk filter ===\n");
	char root[512], sys_block[768], mounts[768], swaps[768];
	fmt_path(root, sizeof(root), tmp, "storage");
	fmt_path(sys_block, sizeof(sys_block), root, "sys_block");
	fmt_path(mounts, sizeof(mounts), root, "mounts");
	fmt_path(swaps, sizeof(swaps), root, "swaps");
	mkdir_p(sys_block);

	/* Internal SATA & NVMe */
	make_fake_disk(root, "pci0000:00/ata1", "sda", "100000000\n", "8:0\n", "sda1", "8:1\n");
	make_fake_disk(root, "pci0000:00/nvme0", "nvme0n1", "200000000\n", "259:0\n", "nvme0n1p1", "259:1\n");
	/* Virtual loop even if under a usb path */
	make_fake_disk(root, "pci0000:00/usb1/1-1", "loop0", "100000\n", "7:0\n", NULL, NULL);
	/* Good USB flash drive & USB external SSD */
	make_fake_disk(root, "pci0000:00/usb2/2-1", "sdc", "31250000\n", "8:32\n", "sdc1", "8:33\n");
	make_fake_disk(root, "pci0000:00/usb3/3-2", "sdd", "500000000\n", "8:48\n", "sdd1", "8:49\n");
	/* Empty USB card reader (0 sectors) */
	make_fake_disk(root, "pci0000:00/usb2/2-2", "sde", "0\n", "8:64\n", NULL, NULL);
	/* USB disk with mounted partition in /proc/mounts */
	make_fake_disk(root, "pci0000:00/usb2/2-3", "sdf", "31250000\n", "8:80\n", "sdf1", "8:81\n");
	/* USB disk with active swap partition in /proc/swaps */
	make_fake_disk(root, "pci0000:00/usb2/2-4", "sdg", "31250000\n", "8:96\n", "sdg2", "8:98\n");
	/* USB disk whose partition backs Linux / */
	make_fake_disk(root, "pci0000:00/usb2/2-5", "sdh", "31250000\n", "8:112\n", "sdh2", "8:114\n");
	/* USB disk whose partition backs macOS ROOTFS */
	make_fake_disk(root, "pci0000:00/usb2/2-6", "sdi", "31250000\n", "8:128\n", "sdi1", "8:129\n");

	write_file(mounts,
		   "/dev/sda1 / ext4 rw,relatime 0 0\n"
		   "/dev/sdf1 /media/user/USB vfat rw 0 0\n");
	write_file(swaps,
		   "Filename\t\tType\t\tSize\tUsed\tPriority\n"
		   "/dev/sdg2\t\tpartition\t4194300\t0\t-2\n");

	dev_t excl_root = makedev(8, 114);
	dev_t excl_boot = makedev(8, 1);
	dev_t excl_rootfs = makedev(8, 129);

	CHECK("rejects internal SATA disk (sda)",
	      !xnud_storage_is_safe_usb_disk_paths("sda", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects internal NVMe disk (nvme0n1)",
	      !xnud_storage_is_safe_usb_disk_paths("nvme0n1", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects loop virtual device (loop0)",
	      !xnud_storage_is_safe_usb_disk_paths("loop0", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("accepts unmounted USB flash drive (sdc)",
	      xnud_storage_is_safe_usb_disk_paths("sdc", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("accepts unmounted external USB SSD (sdd)",
	      xnud_storage_is_safe_usb_disk_paths("sdd", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects empty USB card reader (0 sectors)",
	      !xnud_storage_is_safe_usb_disk_paths("sde", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects USB disk with mounted partition (sdf)",
	      !xnud_storage_is_safe_usb_disk_paths("sdf", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects USB disk with active swap (sdg)",
	      !xnud_storage_is_safe_usb_disk_paths("sdg", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects USB disk backing host root / (sdh)",
	      !xnud_storage_is_safe_usb_disk_paths("sdh", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects USB disk backing macOS ROOTFS (sdi)",
	      !xnud_storage_is_safe_usb_disk_paths("sdi", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
	CHECK("rejects path traversal devname",
	      !xnud_storage_is_safe_usb_disk_paths("../sdc", sys_block, mounts, swaps, excl_root, excl_boot, excl_rootfs));
}

/* ---- 3. ALSA card hotplug selection ---- */
static void make_fake_sound_card(const char *root, const char *bus_subpath, int card_num,
				 bool has_play, bool has_cap)
{
	char real_dir[1024], card_link[1024], p[1024];
	int n = snprintf(real_dir, sizeof(real_dir), "%s/devices/%s/sound/card%d", root, bus_subpath, card_num);
	assert(n > 0 && (size_t)n < sizeof(real_dir));
	mkdir_p(real_dir);
	n = snprintf(card_link, sizeof(card_link), "%s/sys_sound/card%d", root, card_num);
	assert(n > 0 && (size_t)n < sizeof(card_link));
	assert(symlink(real_dir, card_link) == 0);

	if (has_play) {
		n = snprintf(p, sizeof(p), "%s/dev_snd/pcmC%dD0p", root, card_num);
		assert(n > 0 && (size_t)n < sizeof(p));
		write_file(p, "");
	}
	if (has_cap) {
		n = snprintf(p, sizeof(p), "%s/dev_snd/pcmC%dD0c", root, card_num);
		assert(n > 0 && (size_t)n < sizeof(p));
		write_file(p, "");
	}
}

static void test_alsa_hotplug_selection(const char *tmp)
{
	printf("=== 3. ALSA card hotplug selection ===\n");
	char root[512], sys_snd[768], dev_snd[768], out[64];
	fmt_path(root, sizeof(root), tmp, "audio");
	fmt_path(sys_snd, sizeof(sys_snd), root, "sys_sound");
	fmt_path(dev_snd, sizeof(dev_snd), root, "dev_snd");
	mkdir_p(sys_snd);
	mkdir_p(dev_snd);

	make_fake_sound_card(root, "pci0000:00/0000:00:1f.3", 0, true, true);
	CHECK("selects internal card0 playback when no USB audio",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, false, out, sizeof(out)) &&
	      strcmp(out, "plughw:0,0") == 0);
	CHECK("selects internal card0 capture when no USB audio",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, true, out, sizeof(out)) &&
	      strcmp(out, "plughw:0,0") == 0);

	make_fake_sound_card(root, "pci0000:00/usb1/1-2", 1, true, true);
	CHECK("hotplugged USB headset card1 overrides internal playback",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, false, out, sizeof(out)) &&
	      strcmp(out, "plughw:1,0") == 0);
	CHECK("hotplugged USB headset card1 overrides internal capture",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, true, out, sizeof(out)) &&
	      strcmp(out, "plughw:1,0") == 0);

	/* Playback-only USB DAC on card2 */
	make_fake_sound_card(root, "pci0000:00/usb1/1-3", 2, true, false);
	CHECK("newer USB DAC card2 wins playback",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, false, out, sizeof(out)) &&
	      strcmp(out, "plughw:2,0") == 0);
	CHECK("USB headset card1 stays capture when card2 is playback-only",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, true, out, sizeof(out)) &&
	      strcmp(out, "plughw:1,0") == 0);

	/* Unplug USB cards 1 & 2 */
	char p[1024];
	fmt_path(p, sizeof(p), sys_snd, "card1"); unlink(p);
	fmt_path(p, sizeof(p), sys_snd, "card2"); unlink(p);
	CHECK("unplugging USB audio falls back to internal card0",
	      xnud_audio_select_alsa_from_paths(sys_snd, dev_snd, false, out, sizeof(out)) &&
	      strcmp(out, "plughw:0,0") == 0);
}

/* ---- 4. Non-blocking GPU async TX/RX relay ---- */
static void test_gpu_ready_cb(void *ctx, uint32_t cid)
{
	int fd = *(int *)ctx;
	ssize_t w = write(fd, &cid, sizeof(cid));
	(void)w;
}

static bool test_wait_ready_cid(int rfd, uint32_t *out_cid)
{
	struct pollfd pfd = { .fd = rfd, .events = POLLIN };
	if (poll(&pfd, 1, 5000) != 1 || !(pfd.revents & POLLIN))
		return false;
	return read(rfd, out_cid, sizeof(*out_cid)) == (ssize_t)sizeof(*out_cid);
}

static void test_gpu_async_tx_relay(void)
{
	printf("=== 4. Non-blocking GPU async TX/RX relay ===\n");
	int sv[2], rpipe[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
	assert(pipe2(rpipe, O_NONBLOCK | O_CLOEXEC) == 0);
	int small = 8192;
	setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
	setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

	struct xnud_relay *r = xnud_relay_create(test_gpu_ready_cb, &rpipe[1]);
	CHECK("creates async TX/RX relay", r != NULL);
	int cid = xnud_relay_add_client(r, sv[0]);
	CHECK("registers client socket", cid > 0);

	const size_t total = 2U << 20; /* 2 MiB >> 8 KiB socket buffer */
	const size_t chunk = 64U << 10;
	uint8_t *tx = malloc(total);
	uint8_t *rx = malloc(total);
	assert(tx && rx);
	for (size_t i = 0; i < total; i++)
		tx[i] = (uint8_t)((i * 131U + 17U) & 0xffU);

	/* Send 2 MiB while peer is completely stalled (never blocks!). */
	int send_rc = 0;
	uint64_t t0 = xnud_now_ms();
	for (size_t off = 0; off < total; off += chunk) {
		send_rc = xnud_relay_send(r, (uint32_t)cid, tx + off, chunk);
		if (send_rc != 0)
			break;
	}
	uint64_t dt = xnud_now_ms() - t0;
	CHECK("2 MiB blast to stalled peer returns 0 without blocking", send_rc == 0 && dt < 500ULL);
	CHECK("bytes queued asynchronously in user-space TX buffer",
	      xnud_relay_client_qlen(r, (uint32_t)cid) > 0);

	/* Drain all 2 MiB from peer and check exact byte-for-byte integrity. */
	size_t got = 0;
	while (got < total) {
		struct pollfd pfd = { .fd = sv[1], .events = POLLIN };
		int pr = poll(&pfd, 1, 2000);
		assert(pr > 0);
		ssize_t n = recv(sv[1], rx + got, total - got, MSG_DONTWAIT);
		if (n > 0)
			got += (size_t)n;
	}
	CHECK("received full 2 MiB byte-for-byte intact", got == total && memcmp(tx, rx, total) == 0);
	CHECK("TX queue drained to 0", xnud_relay_client_qlen(r, (uint32_t)cid) == 0);

	/* Event-driven RX arming: empty recv arms, peer write fires ready once, re-arms cleanly. */
	uint8_t rbuf[64];
	size_t rlen = 99;
	CHECK("empty recv returns 0 len and arms readiness",
	      xnud_relay_recv(r, (uint32_t)cid, rbuf, sizeof(rbuf), &rlen) == 0 && rlen == 0);
	const char msg1[] = "gpu-reply-1";
	assert(send(sv[1], msg1, sizeof(msg1), 0) == (ssize_t)sizeof(msg1));
	uint32_t ready_cid = 0;
	CHECK("peer write fires ready callback with client id",
	      test_wait_ready_cid(rpipe[0], &ready_cid) && ready_cid == (uint32_t)cid);
	/* Armed bit must be one-shot: no duplicate notification pending. */
	uint32_t dup_cid = 0;
	CHECK("ready notification is one-shot (no duplicate before re-arm)",
	      read(rpipe[0], &dup_cid, sizeof(dup_cid)) < 0 && errno == EAGAIN);
	memset(rbuf, 0, sizeof(rbuf));
	CHECK("recv after ready returns exact reply bytes",
	      xnud_relay_recv(r, (uint32_t)cid, rbuf, sizeof(rbuf), &rlen) == 0 &&
	      rlen == sizeof(msg1) && memcmp(rbuf, msg1, sizeof(msg1)) == 0);
	/* Next empty recv re-arms and delivers again on a second peer write. */
	CHECK("next empty recv re-arms readiness",
	      xnud_relay_recv(r, (uint32_t)cid, rbuf, sizeof(rbuf), &rlen) == 0 && rlen == 0);
	const char msg2[] = "gpu-reply-2";
	assert(send(sv[1], msg2, sizeof(msg2), 0) == (ssize_t)sizeof(msg2));
	ready_cid = 0;
	CHECK("second peer write fires ready callback again",
	      test_wait_ready_cid(rpipe[0], &ready_cid) && ready_cid == (uint32_t)cid);
	memset(rbuf, 0, sizeof(rbuf));
	CHECK("second recv returns exact reply bytes",
	      xnud_relay_recv(r, (uint32_t)cid, rbuf, sizeof(rbuf), &rlen) == 0 &&
	      rlen == sizeof(msg2) && memcmp(rbuf, msg2, sizeof(msg2)) == 0);

	/* Peer disconnect must yield -EPIPE cleanly. */
	close(sv[1]);
	int epipe_rc = 0;
	for (int k = 0; k < 8 && epipe_rc == 0; k++)
		epipe_rc = xnud_relay_send(r, (uint32_t)cid, tx, 4096);
	CHECK("closed peer detected with -EPIPE", epipe_rc == -EPIPE);

	CHECK("closes client cleanly", xnud_relay_close_client(r, (uint32_t)cid) == 0);
	xnud_relay_destroy(r);
	close(rpipe[0]);
	close(rpipe[1]);
	free(tx);
	free(rx);
}

struct mock_pin_ctx {
	int pin_count;
	void *last_va;
	size_t last_size;
};

static int mock_pin_and_xlate(void *ctx, void *va, size_t size,
			      struct xnudrm_range **out_ranges, uint32_t *out_nranges)
{
	struct mock_pin_ctx *mc = ctx;
	struct xnudrm_range *rg = calloc(2, sizeof(*rg));
	assert(rg != NULL);
	rg[0] = (struct xnudrm_range){ .pa = 0x100000ULL, .len = 8192ULL };
	rg[1] = (struct xnudrm_range){ .pa = 0x200000ULL, .len = size > 8192ULL ? (size - 8192ULL) : 4096ULL };
	mc->pin_count++;
	mc->last_va = va;
	mc->last_size = size;
	*out_ranges = rg;
	*out_nranges = 2;
	return 0;
}

static void mock_unpin(void *ctx, void *va, size_t size)
{
	struct mock_pin_ctx *mc = ctx;
	(void)va;
	(void)size;
	mc->pin_count--;
}

static void shm_send_req(int fd, const struct xm2v_shm_req *req, int send_fd, struct xm2v_shm_resp *resp)
{
	struct iovec iov = { .iov_base = (void *)req, .iov_len = sizeof(*req) };
	struct msghdr mh;
	memset(&mh, 0, sizeof(mh));
	mh.msg_iov = &iov;
	mh.msg_iovlen = 1;
	union {
		char buf[CMSG_SPACE(sizeof(int))];
		struct cmsghdr align;
	} cbuf;
	if (send_fd >= 0) {
		memset(&cbuf, 0, sizeof(cbuf));
		mh.msg_control = cbuf.buf;
		mh.msg_controllen = sizeof(cbuf.buf);
		struct cmsghdr *cm = CMSG_FIRSTHDR(&mh);
		cm->cmsg_level = SOL_SOCKET;
		cm->cmsg_type = SCM_RIGHTS;
		cm->cmsg_len = CMSG_LEN(sizeof(int));
		memcpy(CMSG_DATA(cm), &send_fd, sizeof(int));
	}
	assert(sendmsg(fd, &mh, 0) == (ssize_t)sizeof(*req));
	(void)resp;
}

static void test_gpu_shm_table(void)
{
	printf("=== 4b. GPU memfd SHM mapping table ===\n");
	struct mock_pin_ctx mc = { 0 };
	struct xnud_pin_ops ops = {
		.pin_and_xlate = mock_pin_and_xlate,
		.unpin = mock_unpin,
	};
	struct xnud_shm_table *tbl = xnud_shm_table_create(&ops, &mc);
	CHECK("creates xnud_shm_table", tbl != NULL);

	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);

	size_t sz = 3 * 4096;
	int mfd = memfd_create("test-xm2v-shm", MFD_CLOEXEC);
	assert(mfd >= 0 && ftruncate(mfd, (off_t)sz) == 0);
	uint8_t *mptr = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
	assert(mptr != MAP_FAILED);
	mptr[0] = 0x5a;
	mptr[2 * 4096] = 0xa5;

	/* 1. Register via SCM_RIGHTS memfd */
	struct xm2v_shm_req req = {
		.magic = XM2V_SHM_MAGIC,
		.version = XM2V_SHM_VERSION,
		.op = XM2V_SHM_OP_REGISTER,
		.handle = 0x1001ULL,
		.size = sz,
	};
	struct xm2v_shm_resp resp = { 0 };
	shm_send_req(sv[0], &req, mfd, &resp);
	CHECK("on_seqpacket processes REGISTER", xnud_shm_on_seqpacket(tbl, sv[1]) == 1);
	assert(recv(sv[0], &resp, sizeof(resp), 0) == (ssize_t)sizeof(resp));
	CHECK("REGISTER succeeds with 2 ranges and active pin",
	      resp.status == 0 && resp.nranges == 2 && resp.handle == 0x1001ULL && mc.pin_count == 1);
	CHECK("registered va mirrors initial memfd bytes directly",
	      ((uint8_t *)mc.last_va)[0] == 0x5a && ((uint8_t *)mc.last_va)[2 * 4096] == 0xa5);

	/* 2. Guest XNUDRM_MAP + bidirectional write visibility */
	uint64_t map_sz = 0;
	const struct xnudrm_range *rg = NULL;
	uint32_t nr = 0;
	CHECK("handle_map returns coalesced physical ranges",
	      xnud_shm_handle_map(tbl, 7, 0x1001ULL, &map_sz, &rg, &nr) == 0 &&
	      map_sz == sz && nr == 2 && rg[0].pa == 0x100000ULL && rg[0].len == 8192ULL);
	CHECK("duplicate handle_map is rejected with -EBUSY",
	      xnud_shm_handle_map(tbl, 8, 0x1001ULL, &map_sz, &rg, &nr) == -EBUSY);
	mptr[4096] = 0x3c;
	CHECK("subsequent CPU writes stay visible in mapped memfd",
	      ((uint8_t *)mc.last_va)[4096] == 0x3c);

	/* 3. Two-sided release: server UNREGISTER first keeps pin alive until guest UNMAP */
	req.op = XM2V_SHM_OP_UNREGISTER;
	req.size = 0;
	shm_send_req(sv[0], &req, -1, &resp);
	assert(xnud_shm_on_seqpacket(tbl, sv[1]) == 1);
	assert(recv(sv[0], &resp, sizeof(resp), 0) == (ssize_t)sizeof(resp));
	CHECK("UNREGISTER while guest mapped preserves pin", resp.status == 0 && mc.pin_count == 1);
	CHECK("guest UNMAP drops last reference and unpins",
	      xnud_shm_handle_unmap(tbl, 7, 0x1001ULL) == 0 && mc.pin_count == 0);

	/* 4. Reverse release order: client close first, then disconnect cleanup */
	req.op = XM2V_SHM_OP_REGISTER;
	req.handle = 0x1002ULL;
	req.size = sz;
	shm_send_req(sv[0], &req, mfd, &resp);
	assert(xnud_shm_on_seqpacket(tbl, sv[1]) == 1);
	assert(recv(sv[0], &resp, sizeof(resp), 0) == (ssize_t)sizeof(resp));
	assert(resp.status == 0 && mc.pin_count == 1);
	assert(xnud_shm_handle_map(tbl, 9, 0x1002ULL, &map_sz, &rg, &nr) == 0);
	xnud_shm_handle_close_cid(tbl, 9);
	CHECK("client close while server held preserves pin", mc.pin_count == 1);
	close(sv[0]);
	CHECK("EOF on seqpacket detected cleanly", xnud_shm_on_seqpacket(tbl, sv[1]) == 0);
	xnud_shm_on_disconnect(tbl, sv[1]);
	CHECK("disconnect unpins server-held orphaned buffer", mc.pin_count == 0);

	/* 5. Invalid requests rejected cleanly */
	close(sv[1]);
	assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
	req = (struct xm2v_shm_req){ .magic = 0xdeadbeefU, .version = XM2V_SHM_VERSION, .op = XM2V_SHM_OP_REGISTER, .handle = 1, .size = 4096 };
	shm_send_req(sv[0], &req, mfd, &resp);
	assert(xnud_shm_on_seqpacket(tbl, sv[1]) == 1);
	assert(recv(sv[0], &resp, sizeof(resp), 0) == (ssize_t)sizeof(resp));
	CHECK("rejects invalid magic with -EINVAL", resp.status == -EINVAL);

	req = (struct xm2v_shm_req){ .magic = XM2V_SHM_MAGIC, .version = XM2V_SHM_VERSION, .op = XM2V_SHM_OP_REGISTER, .handle = 2, .size = 5000 };
	shm_send_req(sv[0], &req, mfd, &resp);
	assert(xnud_shm_on_seqpacket(tbl, sv[1]) == 1);
	assert(recv(sv[0], &resp, sizeof(resp), 0) == (ssize_t)sizeof(resp));
	CHECK("rejects non-page-aligned size with -EINVAL", resp.status == -EINVAL);

	close(sv[0]);
	close(sv[1]);
	munmap(mptr, sz);
	close(mfd);
	xnud_shm_table_destroy(tbl);
}

/* ---- 5. Power / Backlight / ACPI Lid telemetry ---- */
static void test_power_scanner(const char *tmp)
{
	printf("=== 5. Power / Backlight / Lid telemetry ===\n");
	char root[512], ps[768], bl[768], lid[768], p[1024];
	fmt_path(root, sizeof(root), tmp, "power");
	fmt_path(ps, sizeof(ps), root, "ps");
	fmt_path(bl, sizeof(bl), root, "bl");
	fmt_path(lid, sizeof(lid), root, "lid");

	struct xnud_power *pw = xnud_power_create(NULL);
	assert(pw != NULL);

	/* Empty desktop directories */
	mkdir_p(ps); mkdir_p(bl); mkdir_p(lid);
	xnud_power_scan_paths(pw, ps, bl, lid);
	char status[256];
	xnud_power_format_status(pw, status, sizeof(status));
	CHECK("desktop without battery/backlight reports AC-only",
	      strcmp(status, "ac=1 battery=none backlight=none lid=none") == 0);

	/* Laptop with battery, backlight, and closed lid */
	fmt_path(p, sizeof(p), ps, "AC0"); mkdir_p(p);
	fmt_path(p, sizeof(p), ps, "AC0/type"); write_file(p, "Mains\n");
	fmt_path(p, sizeof(p), ps, "AC0/online"); write_file(p, "0\n");

	fmt_path(p, sizeof(p), ps, "BAT0"); mkdir_p(p);
	fmt_path(p, sizeof(p), ps, "BAT0/type"); write_file(p, "Battery\n");
	fmt_path(p, sizeof(p), ps, "BAT0/capacity"); write_file(p, "68\n");
	fmt_path(p, sizeof(p), ps, "BAT0/status"); write_file(p, "Discharging\n");
	fmt_path(p, sizeof(p), ps, "BAT0/charge_now"); write_file(p, "3400000\n");
	fmt_path(p, sizeof(p), ps, "BAT0/charge_full"); write_file(p, "5000000\n");
	fmt_path(p, sizeof(p), ps, "BAT0/voltage_now"); write_file(p, "11400000\n");
	fmt_path(p, sizeof(p), ps, "BAT0/current_now"); write_file(p, "850000\n");
	fmt_path(p, sizeof(p), ps, "BAT0/cycle_count"); write_file(p, "37\n");

	fmt_path(p, sizeof(p), bl, "intel_backlight"); mkdir_p(p);
	fmt_path(p, sizeof(p), bl, "intel_backlight/brightness"); write_file(p, "450\n");
	fmt_path(p, sizeof(p), bl, "intel_backlight/max_brightness"); write_file(p, "1000\n");

	fmt_path(p, sizeof(p), lid, "LID0"); mkdir_p(p);
	fmt_path(p, sizeof(p), lid, "LID0/state"); write_file(p, "state:      closed\n");

	xnud_power_scan_paths(pw, ps, bl, lid);
	xnud_power_format_status(pw, status, sizeof(status));
	CHECK("laptop telemetry reports battery, backlight, and closed lid",
	      strcmp(status, "ac=0 battery=68%(Discharging) backlight=intel_backlight(450/1000) lid=closed") == 0);

	/* Guest backlight adjustment writes scaled brightness directly to userspace sysfs */
	CHECK("guest backlight request scales and writes sysfs brightness",
	      xnud_power_apply_backlight_req_path(pw, bl, 512, 1024));
	char bl_val[32] = {0};
	fmt_path(p, sizeof(p), bl, "intel_backlight/brightness");
	int bfd = open(p, O_RDONLY);
	assert(bfd >= 0);
	ssize_t bn = read(bfd, bl_val, sizeof(bl_val) - 1);
	close(bfd);
	CHECK("backlight sysfs file reflects 50% (500)", bn > 0 && atoi(bl_val) == 500);

	xnud_power_destroy(pw);
}

/* ---- 6. Multi-display priority & DMA-BUF lifecycle / SCM_RIGHTS protocol ---- */
static void test_drm_dmabuf_and_multidisplay(void)
{
	printf("=== 6. Multi-display priority & DMA-BUF protocol ===\n");
	CHECK("eDP/LVDS/DSI outrank external DP/HDMI",
	      xnud_drm_connector_priority(DRM_MODE_CONNECTOR_eDP) <
	      xnud_drm_connector_priority(DRM_MODE_CONNECTOR_DisplayPort) &&
	      xnud_drm_connector_priority(DRM_MODE_CONNECTOR_DisplayPort) <
	      xnud_drm_connector_priority(DRM_MODE_CONNECTOR_HDMIA) &&
	      xnud_drm_connector_priority(DRM_MODE_CONNECTOR_HDMIA) <
	      xnud_drm_connector_priority(DRM_MODE_CONNECTOR_VGA));

	uint32_t active[4]  = { 101, 102, 0, 0 };
	uint32_t pending[4] = { 0, 103, 0, 0 };
	CHECK("active scanout FB on output 0 cannot be reaped",
	      !xnud_drm_dmabuf_can_reap(101, active, pending, 4));
	CHECK("pending flip FB on output 1 cannot be reaped",
	      !xnud_drm_dmabuf_can_reap(103, active, pending, 4));
	CHECK("idle retired FB can be reaped immediately",
	      xnud_drm_dmabuf_can_reap(104, active, pending, 4));

	/* Verify SOCK_SEQPACKET + SCM_RIGHTS framing of xm2v_dmabuf_msg/reply. */
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) == 0);
	int pfd[2];
	assert(pipe(pfd) == 0);

	struct xm2v_dmabuf_msg tx = {
		.magic = XM2V_DMABUF_MAGIC,
		.version = XM2V_DMABUF_VERSION,
		.op = XM2V_DMABUF_OP_REGISTER,
		.surface_id = 0x42,
		.generation = 1,
		.width = 1920,
		.height = 1080,
		.stride = 7680,
		.drm_format = XM2V_DRM_FORMAT_XRGB8888,
		.flags = XM2V_DMABUF_FLAG_DEDICATED,
		.offset = 0,
		.alloc_size = 8294400,
		.modifier = XM2V_DRM_FORMAT_MOD_LINEAR,
	};
	struct iovec siov = { .iov_base = &tx, .iov_len = sizeof(tx) };
	char scbuf[CMSG_SPACE(sizeof(int))];
	memset(scbuf, 0, sizeof(scbuf));
	struct msghdr smh;
	memset(&smh, 0, sizeof(smh));
	smh.msg_iov = &siov;
	smh.msg_iovlen = 1;
	smh.msg_control = scbuf;
	smh.msg_controllen = sizeof(scbuf);
	struct cmsghdr *scm = CMSG_FIRSTHDR(&smh);
	scm->cmsg_level = SOL_SOCKET;
	scm->cmsg_type = SCM_RIGHTS;
	scm->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(scm), &pfd[0], sizeof(int));
	CHECK("SOCK_SEQPACKET sendmsg with SCM_RIGHTS succeeds",
	      sendmsg(sv[0], &smh, 0) == (ssize_t)sizeof(tx));

	struct xm2v_dmabuf_msg rx;
	memset(&rx, 0, sizeof(rx));
	struct iovec riov = { .iov_base = &rx, .iov_len = sizeof(rx) };
	char rcbuf[CMSG_SPACE(sizeof(int))];
	struct msghdr rmh;
	memset(&rmh, 0, sizeof(rmh));
	rmh.msg_iov = &riov;
	rmh.msg_iovlen = 1;
	rmh.msg_control = rcbuf;
	rmh.msg_controllen = sizeof(rcbuf);
	ssize_t rn = recvmsg(sv[1], &rmh, MSG_CMSG_CLOEXEC);
	int got_fd = -1;
	for (struct cmsghdr *cm = CMSG_FIRSTHDR(&rmh); cm; cm = CMSG_NXTHDR(&rmh, cm)) {
		if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
			memcpy(&got_fd, CMSG_DATA(cm), sizeof(int));
	}
	CHECK("SOCK_SEQPACKET recvmsg restores exact message + SCM_RIGHTS fd",
	      rn == (ssize_t)sizeof(rx) &&
	      rx.magic == XM2V_DMABUF_MAGIC &&
	      rx.version == XM2V_DMABUF_VERSION &&
	      rx.surface_id == 0x42 &&
	      rx.width == 1920 && rx.height == 1080 &&
	      got_fd >= 0);

	/* Verify v3 reply + async OP_RELEASED event framing over SOCK_SEQPACKET. */
	struct xm2v_dmabuf_reply rep_tx = {
		.magic = XM2V_DMABUF_MAGIC,
		.status = 0,
		.active_gen = 7,
		.pending_gen = 8,
	};
	struct xm2v_dmabuf_reply rep_rx;
	memset(&rep_rx, 0, sizeof(rep_rx));
	CHECK("SOCK_SEQPACKET v3 reply carries active_gen and pending_gen",
	      send(sv[1], &rep_tx, sizeof(rep_tx), 0) == (ssize_t)sizeof(rep_tx) &&
	      recv(sv[0], &rep_rx, sizeof(rep_rx), 0) == (ssize_t)sizeof(rep_rx) &&
	      rep_rx.magic == XM2V_DMABUF_MAGIC &&
	      rep_rx.status == 0 &&
	      rep_rx.active_gen == 7 &&
	      rep_rx.pending_gen == 8);

	struct xm2v_dmabuf_event ev_tx = {
		.magic = XM2V_DMABUF_EV_MAGIC,
		.op = XM2V_DMABUF_OP_RELEASED,
		.surface_id = 0x42,
		.generation = 7,
	};
	struct xm2v_dmabuf_event ev_rx;
	memset(&ev_rx, 0, sizeof(ev_rx));
	CHECK("SOCK_SEQPACKET v3 OP_RELEASED event matches reply packet size and restores fields",
	      sizeof(ev_tx) == sizeof(rep_tx) &&
	      send(sv[1], &ev_tx, sizeof(ev_tx), 0) == (ssize_t)sizeof(ev_tx) &&
	      recv(sv[0], &ev_rx, sizeof(ev_rx), 0) == (ssize_t)sizeof(ev_rx) &&
	      ev_rx.magic == XM2V_DMABUF_EV_MAGIC &&
	      ev_rx.op == XM2V_DMABUF_OP_RELEASED &&
	      ev_rx.surface_id == 0x42 &&
	      ev_rx.generation == 7);

	if (got_fd >= 0) close(got_fd);
	close(pfd[0]);
	close(pfd[1]);
	close(sv[0]);
	close(sv[1]);

	/* Verify hardware cursor SHM header parse, negative hotspot scaling, and premul blend. */
	size_t cshm_sz = XNU_CURSOR_HEADER_SIZE +
			 (size_t)FKI_BUS_UAPI_DISPLAYS * XNU_CURSOR_PLANE_BYTES;
	uint8_t *cshm = calloc(1, cshm_sz);
	assert(cshm != NULL);
	struct xnu_cursor_unit_hdr *uh = (struct xnu_cursor_unit_hdr *)cshm;
	uh->magic = XNU_CURSOR_SHM_MAGIC;
	uh->version = XNU_CURSOR_SHM_VERSION;
	uh->pos_seq = 5;
	uh->img_seq = 2;
	uh->x = -4;
	uh->y = 100;
	uh->visible = 1;
	uh->width = 32;
	uh->height = 32;
	uh->fb_width = 1920;
	uh->fb_height = 1080;

	struct xnu_cursor_unit_hdr parsed;
	int px = 0, py = 0;
	CHECK("read_cursor_hdr parses unit 0 and preserves negative top-left coords",
	      xnud_drm_read_cursor_hdr(cshm, cshm_sz, 0, 1920, 1080, &parsed, &px, &py) &&
	      px == -4 && py == 100 && parsed.visible == 1 && parsed.img_seq == 2);
	CHECK("read_cursor_hdr scales coordinates when fb_width differs from output",
	      xnud_drm_read_cursor_hdr(cshm, cshm_sz, 0, 3840, 2160, &parsed, &px, &py) &&
	      px == -8 && py == 200);
	uh->magic = 0;
	CHECK("read_cursor_hdr rejects invalid magic",
	      !xnud_drm_read_cursor_hdr(cshm, cshm_sz, 0, 1920, 1080, &parsed, &px, &py));
	free(cshm);

	uint32_t *cur_plane = calloc((size_t)XNU_CURSOR_MAX_DIM * 2U, sizeof(uint32_t));
	assert(cur_plane != NULL);
	/* Premultiplied cursor pixels: opaque white at x=0, 50% semi-red at x=1, transparent at x=2 */
	cur_plane[0] = 0xffffffffU;
	cur_plane[1] = 0x80800000U;
	cur_plane[2] = 0x00000000U;
	uint8_t row[8 * 3];
	memset(row, 100, sizeof(row));
	/* Place cursor at x=-1, y=10 so col 0 is clipped offscreen, col 1 lands at x=0, col 2 at x=1 */
	xnud_drm_blend_cursor_row(row, 8, 10, cur_plane, 3, 1, -1, 10);
	CHECK("blend_cursor_row clips negative x and blends premultiplied alpha",
	      row[0 * 3 + 0] > 160 && row[0 * 3 + 1] < 60 && row[0 * 3 + 2] < 60 &&
	      row[1 * 3 + 0] == 100 && row[1 * 3 + 1] == 100 && row[1 * 3 + 2] == 100);
	free(cur_plane);
}

/* ---- 7. Host Control Bridge (Wi-Fi parsers, ALSA list, telemetry, NDJSON RPC) ---- */
static void test_hostctl_bridge(const char *root)
{
	printf("=== 7. Host Control Bridge (Phase 3.1) ===\n");

	/* 7a. nmcli terse parser: escaped colons, deduplication, connected-first sorting */
	const char *nmcli_out =
		" :HiddenEmpty:90:WPA2\n"
		" ::95:WPA2\n"
		" :OfficeWiFi:62:WPA2\n"
		"*:Home\\:5G:78:WPA2 WPA3\n"
		" :OfficeWiFi:88:WPA2\n"
		" :CafeFree:45:--\n";
	struct xnud_wifi_net nets[8];
	size_t n = xnud_hostctl_parse_nmcli_wifi(nmcli_out, nets, 8);
	CHECK("nmcli parses 4 unique non-empty SSIDs", n == 4);
	CHECK("nmcli sorts connected network first and unescapes colon",
	      n >= 1 && nets[0].connected && strcmp(nets[0].ssid, "Home:5G") == 0 && nets[0].signal == 78);
	CHECK("nmcli deduplicates OfficeWiFi keeping highest signal (88)",
	      n >= 3 && strcmp(nets[2].ssid, "OfficeWiFi") == 0 && nets[2].signal == 88);
	CHECK("nmcli maps '--' security to Open",
	      n >= 4 && strcmp(nets[3].ssid, "CafeFree") == 0 && strcmp(nets[3].security, "Open") == 0);

	/* 7b. iwctl parser: ANSI strip, connected '>' marker, multi-word SSID, star bars */
	const char *iwctl_out =
		"\x1b[0m                               Available networks\n"
		"--------------------------------------------------------------------------------\n"
		"  Network name                      Security          Signal\n"
		"--------------------------------------------------------------------------------\n"
		"  \x1b[1;90m>\x1b[0m  My Studio Net                  psk               ****\n"
		"     Guest Hotspot                  open              **\n"
		"     Corp EAP                       8021x             ***\n";
	n = xnud_hostctl_parse_iwctl_wifi(iwctl_out, nets, 8);
	CHECK("iwctl parses 3 networks with ANSI codes stripped", n == 3);
	CHECK("iwctl detects connected multi-word SSID with 4-star signal",
	      n >= 1 && nets[0].connected && strcmp(nets[0].ssid, "My Studio Net") == 0 &&
	      strcmp(nets[0].security, "WPA2") == 0 && nets[0].signal == 95);
	CHECK("iwctl sorts remaining networks by descending signal",
	      n == 3 && strcmp(nets[1].ssid, "Corp EAP") == 0 && nets[1].signal == 75 &&
	      strcmp(nets[2].ssid, "Guest Hotspot") == 0 && strcmp(nets[2].security, "Open") == 0);

	/* 7c. Multi-PCM ALSA playback enumeration from synthetic /proc/asound/pcm */
	char pcm_file[1024], sys_snd[1024], p[1024];
	fmt_path(pcm_file, sizeof(pcm_file), root, "asound_pcm");
	fmt_path(sys_snd, sizeof(sys_snd), root, "hc_sys_sound");
	mkdir_p(sys_snd);
	fmt_path(p, sizeof(p), sys_snd, "card0"); mkdir_p(p);
	fmt_path(p, sizeof(p), sys_snd, "card0/id"); write_file(p, "PCH\n");
	write_file(pcm_file,
		   "00-00: ALC233 Analog : ALC233 Analog : playback 1 : capture 1\n"
		   "00-02: Mic Only : Mic Only : capture 1\n"
		   "00-03: HDMI 0 : HDMI 0 : playback 1\n");
	struct xnud_audio_device adevs[8];
	int na = xnud_audio_list_outputs_from_paths(pcm_file, sys_snd, adevs, 8);
	CHECK("enumerates playback-only PCMs (skips capture-only)",
	      na == 2 && strcmp(adevs[0].id, "plughw:0,0") == 0 &&
	      strcmp(adevs[1].id, "plughw:0,3") == 0 &&
	      strstr(adevs[0].name, "PCH") != NULL && strstr(adevs[1].name, "HDMI 0") != NULL);

	/* 7d. Host hardware telemetry collector on synthetic procfs/hwmon */
	char f_load[1024], f_mem[1024], f_up[1024], d_hw[1024];
	fmt_path(f_load, sizeof(f_load), root, "loadavg");
	fmt_path(f_mem, sizeof(f_mem), root, "meminfo");
	fmt_path(f_up, sizeof(f_up), root, "uptime");
	fmt_path(d_hw, sizeof(d_hw), root, "hwmon");
	write_file(f_load, "0.75 0.50 0.25 1/200 1234\n");
	write_file(f_mem, "MemTotal:        4096000 kB\nMemFree:         1024000 kB\nMemAvailable:    2048000 kB\n");
	write_file(f_up, "3661.42 7000.00\n");
	mkdir_p(d_hw);
	fmt_path(p, sizeof(p), d_hw, "hwmon0"); mkdir_p(p);
	fmt_path(p, sizeof(p), d_hw, "hwmon0/name"); write_file(p, "acpitz\n");
	fmt_path(p, sizeof(p), d_hw, "hwmon0/temp1_input"); write_file(p, "39000\n");
	fmt_path(p, sizeof(p), d_hw, "hwmon1"); mkdir_p(p);
	fmt_path(p, sizeof(p), d_hw, "hwmon1/name"); write_file(p, "coretemp\n");
	fmt_path(p, sizeof(p), d_hw, "hwmon1/temp1_input"); write_file(p, "52500\n");
	fmt_path(p, sizeof(p), d_hw, "hwmon2"); mkdir_p(p);
	fmt_path(p, sizeof(p), d_hw, "hwmon2/name"); write_file(p, "amdgpu\n");
	fmt_path(p, sizeof(p), d_hw, "hwmon2/temp1_input"); write_file(p, "47000\n");
	fmt_path(p, sizeof(p), d_hw, "hwmon2/fan1_input"); write_file(p, "1850\n");
	struct xnud_telemetry tel;
	xnud_hostctl_collect_telemetry_paths(f_load, f_mem, f_up, d_hw, &tel);
	CHECK("telemetry parses load, memory, uptime, coretemp over acpitz, GPU temp, and fan RPM",
	      tel.load1 > 0.7 && tel.load1 < 0.8 &&
	      tel.mem_total_mb == 4000 && tel.mem_used_mb == 2000 &&
	      tel.uptime_s == 3661 &&
	      tel.cpu_temp_mc == 52500 && tel.gpu_temp_mc == 47000 && tel.fan_rpm == 1850);

	/* 7e. NDJSON RPC handler checks (ping, status, input validation, unknown op) */
	char resp[4096];
	xnud_hostctl_handle_line(NULL, "{\"id\":7,\"op\":\"ping\"}", resp, sizeof(resp));
	CHECK("RPC ping returns ok + version 1",
	      strcmp(resp, "{\"id\":7,\"ok\":true,\"version\":1}\n") == 0);

	xnud_hostctl_handle_line(NULL, "{\"id\":8,\"op\":\"bogus\"}", resp, sizeof(resp));
	CHECK("RPC unknown op returns structured JSON error",
	      strstr(resp, "\"id\":8") != NULL && strstr(resp, "\"ok\":false") != NULL);

	xnud_hostctl_handle_line(NULL, "{\"id\":9,\"op\":\"wifi_connect\",\"ssid\":\"bad\\nssid\"}",
				 resp, sizeof(resp));
	CHECK("RPC rejects control characters in Wi-Fi SSID",
	      strstr(resp, "\"ok\":false") != NULL && strstr(resp, "invalid SSID") != NULL);

	xnud_hostctl_handle_line(NULL, "{\"id\":10,\"op\":\"status\"}", resp, sizeof(resp));
	CHECK("RPC status returns complete structured JSON snapshot",
	      strstr(resp, "\"id\":10,\"ok\":true") != NULL &&
	      strstr(resp, "\"host\":{") != NULL &&
	      strstr(resp, "\"net\":{") != NULL &&
	      strstr(resp, "\"audio\":{") != NULL &&
	      strstr(resp, "\"disks\":[") != NULL);
}

static void test_system_integration(const char *tmp)
{
	printf("=== [8] Phase 3.1B Native System Integration (CoreAudio Catalog / SMC / Disk Names) ===\n");
	char root[1024], p[1024];
	fmt_path(root, sizeof(root), tmp, "sysint");
	mkdir_p(root);

	/* 8a. Multi-device CoreAudio catalog builder (Built-in + HDMI + USB headset + inputs) */
	char pcm[1024], snd[1024], usb_target[1024], usb_link[1024];
	fmt_path(pcm, sizeof(pcm), root, "asound_pcm");
	fmt_path(snd, sizeof(snd), root, "sys_sound");
	fmt_path(usb_target, sizeof(usb_target), root, "devices/pci0/usb1/1-2");
	mkdir_p(usb_target);
	fmt_path(p, sizeof(p), snd, "card0"); mkdir_p(p);
	fmt_path(p, sizeof(p), snd, "card0/id"); write_file(p, "PCH\n");
	fmt_path(p, sizeof(p), snd, "card2"); mkdir_p(p);
	fmt_path(p, sizeof(p), snd, "card2/id"); write_file(p, "Headset\n");
	fmt_path(usb_link, sizeof(usb_link), snd, "card2/device");
	assert(symlink(usb_target, usb_link) == 0);

	write_file(pcm,
		   "00-00: ALC233 Analog : ALC233 Analog : playback 1 : capture 1\n"
		   "00-03: HDMI 0 : HDMI 0 : playback 1\n"
		   "00-07: DisplayPort 1 : DisplayPort 1 : playback 1\n"
		   "02-00: USB Audio : USB Audio : playback 1 : capture 1\n");

	struct xnu_audio_dev_entry outs[XNU_AUDIO_MAX_OUT_DEVS];
	struct xnu_audio_dev_entry ins[XNU_AUDIO_MAX_IN_DEVS];
	uint32_t nout = 0, nin = 0;
	xnud_audio_build_catalog_from_paths(pcm, snd, XNUD_AUDIO_ALSA, "",
					    outs, XNU_AUDIO_MAX_OUT_DEVS,
					    ins, XNU_AUDIO_MAX_IN_DEVS,
					    &nout, &nin);
	CHECK("catalog enumerates 4 playback outputs and 2 capture inputs",
	      nout == 4 && nin == 2);
	CHECK("catalog classifies Built-in, HDMI, DisplayPort, and USB transports",
	      outs[0].transport == XNU_AUDIO_TRANSPORT_BUILTIN &&
	      outs[1].transport == XNU_AUDIO_TRANSPORT_HDMI &&
	      outs[2].transport == XNU_AUDIO_TRANSPORT_DP &&
	      outs[3].transport == XNU_AUDIO_TRANSPORT_USB);
	CHECK("catalog marks USB headset as default output and default input",
	      (outs[3].flags & XNU_AUDIO_DEV_FLAG_DEFAULT) != 0 &&
	      (outs[0].flags & XNU_AUDIO_DEV_FLAG_DEFAULT) == 0 &&
	      (ins[1].flags & XNU_AUDIO_DEV_FLAG_DEFAULT) != 0);
	CHECK("catalog builds clean native display names",
	      strcmp(outs[0].name, "ALC233 Analog") == 0 &&
	      strcmp(outs[1].name, "HDMI 0") == 0 &&
	      strstr(outs[3].name, "Headset") != NULL);

	/* Explicit fixed_dev override moves DEFAULT flag to HDMI 0 */
	xnud_audio_build_catalog_from_paths(pcm, snd, XNUD_AUDIO_ALSA, "plughw:0,3",
					    outs, XNU_AUDIO_MAX_OUT_DEVS,
					    ins, XNU_AUDIO_MAX_IN_DEVS,
					    &nout, &nin);
	CHECK("catalog honors explicit fixed_dev as default output",
	      (outs[1].flags & XNU_AUDIO_DEV_FLAG_DEFAULT) != 0 &&
	      (outs[3].flags & XNU_AUDIO_DEV_FLAG_DEFAULT) == 0);

	/* Pulse backend exposes single output + input pair */
	xnud_audio_build_catalog_from_paths(pcm, snd, XNUD_AUDIO_PULSE, "",
					    outs, XNU_AUDIO_MAX_OUT_DEVS,
					    ins, XNU_AUDIO_MAX_IN_DEVS,
					    &nout, &nin);
	CHECK("pulse backend catalog publishes 1 output + 1 input",
	      nout == 1 && nin == 1 && strcmp(outs[0].id, "pulse") == 0 &&
	      strcmp(ins[0].id, "pulse") == 0);

	/* 8b. AppleSMC hwmon telemetry scanner */
	char hw[1024];
	fmt_path(hw, sizeof(hw), root, "hwmon");
	mkdir_p(hw);
	fmt_path(p, sizeof(p), hw, "hwmon0"); mkdir_p(p);
	fmt_path(p, sizeof(p), hw, "hwmon0/name"); write_file(p, "acpitz\n");
	fmt_path(p, sizeof(p), hw, "hwmon0/temp1_input"); write_file(p, "37000\n");
	fmt_path(p, sizeof(p), hw, "hwmon1"); mkdir_p(p);
	fmt_path(p, sizeof(p), hw, "hwmon1/name"); write_file(p, "pch_cannonlake\n");
	fmt_path(p, sizeof(p), hw, "hwmon1/temp1_input"); write_file(p, "44500\n");
	fmt_path(p, sizeof(p), hw, "hwmon2"); mkdir_p(p);
	fmt_path(p, sizeof(p), hw, "hwmon2/name"); write_file(p, "coretemp\n");
	fmt_path(p, sizeof(p), hw, "hwmon2/temp1_input"); write_file(p, "63250\n");
	fmt_path(p, sizeof(p), hw, "hwmon3"); mkdir_p(p);
	fmt_path(p, sizeof(p), hw, "hwmon3/name"); write_file(p, "amdgpu\n");
	fmt_path(p, sizeof(p), hw, "hwmon3/temp1_input"); write_file(p, "55000\n");
	fmt_path(p, sizeof(p), hw, "hwmon3/fan1_input"); write_file(p, "2300\n");
	fmt_path(p, sizeof(p), hw, "hwmon3/fan1_min"); write_file(p, "900\n");
	fmt_path(p, sizeof(p), hw, "hwmon3/fan1_max"); write_file(p, "4800\n");

	struct fki_bus_uapi_telemetry smc_t;
	xnud_power_scan_telemetry_path(hw, &smc_t);
	CHECK("SMC telemetry picks coretemp CPU, pch ambient, amdgpu GPU, and fan RPM/range",
	      (smc_t.valid_mask & (FKI_BUS_TELEM_VALID_CPU_TEMP | FKI_BUS_TELEM_VALID_GPU_TEMP |
				   FKI_BUS_TELEM_VALID_AMB_TEMP | FKI_BUS_TELEM_VALID_FAN0)) ==
	      (FKI_BUS_TELEM_VALID_CPU_TEMP | FKI_BUS_TELEM_VALID_GPU_TEMP |
	       FKI_BUS_TELEM_VALID_AMB_TEMP | FKI_BUS_TELEM_VALID_FAN0) &&
	      smc_t.cpu_temp_mc == 63250 && smc_t.gpu_temp_mc == 55000 &&
	      smc_t.amb_temp_mc == 44500 && smc_t.fan_count == 1 &&
	      smc_t.fan0_rpm == 2300 && smc_t.fan0_min_rpm == 900 && smc_t.fan0_max_rpm == 4800);

	/* 8c. External USB disk sysfs vendor/model probe */
	char blk[1024];
	fmt_path(blk, sizeof(blk), root, "sys_block");
	fmt_path(p, sizeof(p), blk, "sdc/device"); mkdir_p(p);
	fmt_path(p, sizeof(p), blk, "sdc/device/vendor"); write_file(p, "  SanDisk   \n");
	fmt_path(p, sizeof(p), blk, "sdc/device/model"); write_file(p, " Extreme   Pro  SSD \n");
	char dv[16], dm[32];
	xnud_storage_probe_name_paths(blk, "sdc", dv, sizeof(dv), dm, sizeof(dm));
	CHECK("disk probe trims and collapses vendor/model whitespace",
	      strcmp(dv, "SanDisk") == 0 && strcmp(dm, "Extreme Pro SSD") == 0);
	xnud_storage_probe_name_paths(blk, "../etc", dv, sizeof(dv), dm, sizeof(dm));
	CHECK("disk probe rejects path traversal devnames",
	      dv[0] == '\0' && dm[0] == '\0');
}

struct bt_pkt_log {
	size_t count;
	uint8_t pkts[8][32];
	size_t lens[8];
};

static void record_bt_pkt(const uint8_t *pkt, size_t len, void *ctx)
{
	struct bt_pkt_log *log = (struct bt_pkt_log *)ctx;
	if (log->count < 8) {
		size_t n = len < 32 ? len : 32;
		memcpy(log->pkts[log->count], pkt, n);
		log->lens[log->count] = len;
	}
	log->count++;
}

static void test_bt_h4_bridge(const char *tmp)
{
	printf("=== test_bt_h4_bridge ===\n");

	/* 1. H4 parser handles fragmented + coalesced CMD/ACL/SCO + stray resync bytes */
	uint8_t h4buf[1024];
	struct xnud_bt_h4_parser p;
	xnud_bt_h4_init(&p, h4buf, sizeof(h4buf));
	struct bt_pkt_log log;
	memset(&log, 0, sizeof(log));

	/* Leading stray 0x00, 0xFF + HCI Reset (4B) + split ACL (9B) + SCO (6B) */
	const uint8_t part1[] = { 0x00, 0xff, 0x01, 0x03, 0x0c, 0x00, 0x02, 0x01, 0x20 };
	const uint8_t part2[] = { 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef, 0x03, 0x02, 0x00, 0x02, 0xaa, 0xbb };
	size_t n1 = xnud_bt_h4_feed(&p, part1, sizeof(part1), record_bt_pkt, &log);
	size_t n2 = xnud_bt_h4_feed(&p, part2, sizeof(part2), record_bt_pkt, &log);
	CHECK("H4 parser splits coalesced + fragmented CMD/ACL/SCO and skips stray bytes",
	      n1 == 1 && n2 == 2 && log.count == 3);
	CHECK("H4 CMD Reset decoded intact",
	      log.lens[0] == 4 && log.pkts[0][0] == 0x01 && log.pkts[0][1] == 0x03);
	CHECK("H4 ACL packet reassembled across read boundary",
	      log.lens[1] == 9 && log.pkts[1][0] == 0x02 && log.pkts[1][5] == 0xde && log.pkts[1][8] == 0xef);
	CHECK("H4 SCO packet decoded intact",
	      log.lens[2] == 6 && log.pkts[2][0] == 0x03 && log.pkts[2][5] == 0xbb);

	/* 2. sysfs HCI discovery picks lowest hciN and ignores non-hci files */
	char btdir[512];
	snprintf(btdir, sizeof(btdir), "%s/bt_class", tmp);
	mkdir_p(btdir);
	char sub[640];
	snprintf(sub, sizeof(sub), "%s/hci2", btdir); mkdir_p(sub);
	snprintf(sub, sizeof(sub), "%s/hci0", btdir); mkdir_p(sub);
	snprintf(sub, sizeof(sub), "%s/hci0:1", btdir); mkdir_p(sub);
	snprintf(sub, sizeof(sub), "%s/rfkill", btdir); mkdir_p(sub);
	CHECK("find_hci_dev picks lowest valid hci0", xnud_bt_find_hci_dev_path(btdir) == 0);
	CHECK("find_hci_dev returns -1 on missing dir", xnud_bt_find_hci_dev_path("/nonexistent/bt_dir") == -1);

	/* 3. Vendor-specific command filter protects Intel/Realtek, passes Broadcom/standard SIG */
	const uint8_t cmd_reset[] = { 0x01, 0x03, 0x0c, 0x00 };
	const uint8_t cmd_bcm_baud[] = { 0x01, 0x18, 0xfc, 0x06, 0, 0, 0x00, 0xc2, 0x01, 0x00 };
	const uint8_t cmd_apple_vsc[] = { 0x01, 0x45, 0xfe, 0x02, 0x01, 0x01 };
	uint8_t rep[16];
	size_t rlen = sizeof(rep);
	CHECK("standard SIG HCI command passes straight to Intel controller",
	      !xnud_bt_synth_vsc_reply(0x0002, cmd_reset, sizeof(cmd_reset), rep, &rlen));
	rlen = sizeof(rep);
	CHECK("BCM baud VSC on Intel returns synthetic Command Complete Success",
	      xnud_bt_synth_vsc_reply(0x0002, cmd_bcm_baud, sizeof(cmd_bcm_baud), rep, &rlen) &&
	      rlen == 7 && rep[0] == 0x04 && rep[1] == 0x0e && rep[4] == 0x18 && rep[5] == 0xfc && rep[6] == 0x00);
	rlen = sizeof(rep);
	CHECK("unknown Apple VSC on Intel returns synthetic Unknown HCI Command (0x01)",
	      xnud_bt_synth_vsc_reply(0x0002, cmd_apple_vsc, sizeof(cmd_apple_vsc), rep, &rlen) &&
	      rlen == 7 && rep[4] == 0x45 && rep[5] == 0xfe && rep[6] == 0x01);
	const uint8_t cmd_bcm_vcfg[] = { 0x01, 0x79, 0xfc, 0x00 };
	rlen = sizeof(rep);
	CHECK("BCM Read_Verbose_Config_Version_Info (0xfc79) on Intel returns 13B baseline reply",
	      xnud_bt_synth_vsc_reply(0x0002, cmd_bcm_vcfg, sizeof(cmd_bcm_vcfg), rep, &rlen) &&
	      rlen == 13 && rep[2] == 0x0a && rep[4] == 0x79 && rep[5] == 0xfc && rep[6] == 0x00 && rep[7] == 0x3f);
	const uint8_t cmd_bcm_uhe[] = { 0x01, 0xfe, 0xfc, 0x01, 0x04 };
	rlen = sizeof(rep);
	CHECK("BCM Read_FW_Info UHE mode (0xfcfe) on Intel reports normal mode (0x02)",
	      xnud_bt_synth_vsc_reply(0x0002, cmd_bcm_uhe, sizeof(cmd_bcm_uhe), rep, &rlen) &&
	      rlen == 10 && rep[6] == 0x00 && rep[7] == 0x04 && rep[8] == 0x01 && rep[9] == 0x02);
	rlen = sizeof(rep);
	CHECK("native Broadcom controller receives BCM VSC directly",
	      !xnud_bt_synth_vsc_reply(0x000f, cmd_bcm_baud, sizeof(cmd_bcm_baud), rep, &rlen));

	/* 4. LE random own-address detection for strict BT 5.x controllers */
	const uint8_t le_scan_rand[] = { 0x01, 0x0b, 0x20, 0x07, 0x00, 0xe0, 0x01, 0x30, 0x00, 0x01, 0x00 };
	const uint8_t le_scan_pub[]  = { 0x01, 0x0b, 0x20, 0x07, 0x00, 0xe0, 0x01, 0x30, 0x00, 0x00, 0x00 };
	const uint8_t le_ext_rand[]  = { 0x01, 0x41, 0x20, 0x08, 0x03, 0x00, 0x01, 0x00, 0xe0, 0x01, 0x30, 0x00 };
	CHECK("LE_Set_Scan_Parameters with Random own addr requires seeding",
	      xnud_bt_cmd_uses_random_own_addr(le_scan_rand, sizeof(le_scan_rand)));
	CHECK("LE_Set_Scan_Parameters with Public own addr does not require seeding",
	      !xnud_bt_cmd_uses_random_own_addr(le_scan_pub, sizeof(le_scan_pub)));
	CHECK("LE_Set_Extended_Scan_Parameters with RPA/Random own addr requires seeding",
	      xnud_bt_cmd_uses_random_own_addr(le_ext_rand, sizeof(le_ext_rand)));
	CHECK("non-LE HCI command does not require LE random addr seeding",
	      !xnud_bt_cmd_uses_random_own_addr(cmd_reset, sizeof(cmd_reset)));
}

struct wifi_frame_log {
	size_t count;
	uint16_t types[8];
	uint16_t lens[8];
	uint8_t payloads[8][16];
};

static void record_wifi_frame(uint16_t type, const uint8_t *payload, uint16_t len, void *ctx)
{
	struct wifi_frame_log *log = (struct wifi_frame_log *)ctx;
	if (log->count < 8) {
		log->types[log->count] = type;
		log->lens[log->count] = len;
		size_t n = len < 16 ? len : 16;
		if (n > 0)
			memcpy(log->payloads[log->count], payload, n);
	}
	log->count++;
}

struct wifi_burst_state {
	size_t count;
	bool ok;
};

static void verify_wifi_burst_frame(uint16_t type, const uint8_t *payload, uint16_t len, void *ctx)
{
	struct wifi_burst_state *st = (struct wifi_burst_state *)ctx;
	uint8_t idx = (uint8_t)st->count;
	uint16_t exp_len = (uint16_t)(64U + (idx % 7U) * 19U);
	if (type != 0x0006 || len != exp_len) {
		st->ok = false;
	} else {
		for (uint16_t j = 0; j < len; j++) {
			if (payload[j] != (uint8_t)((idx * 17U + j) & 0xffU)) {
				st->ok = false;
				break;
			}
		}
	}
	st->count++;
}

static void test_wifi_bridge(const char *tmp)
{
	printf("=== test_wifi_bridge ===\n");

	/* 1. Streaming binary frame parser: fragmented + coalesced frames */
	uint8_t fbuf[2200];
	struct xnud_wifi_frame_parser fp;
	xnud_wifi_frame_init(&fp, fbuf, sizeof(fbuf));
	struct wifi_frame_log flog;
	memset(&flog, 0, sizeof(flog));

	const uint8_t chunk1[] = { 0x01, 0x00, 0x00, 0x00, 0x02, 0x00 };
	const uint8_t chunk2[] = { 0x01, 0x00, 0x01, 0x06, 0x00, 0x04, 0x00, 0xde, 0xad, 0xbe, 0xef };
	size_t e1 = xnud_wifi_frame_feed(&fp, chunk1, sizeof(chunk1), record_wifi_frame, &flog);
	size_t e2 = xnud_wifi_frame_feed(&fp, chunk2, sizeof(chunk2), record_wifi_frame, &flog);
	CHECK("Wi-Fi frame parser reassembles fragmented + coalesced frames",
	      e1 == 1 && e2 == 2 && flog.count == 3);
	CHECK("Wi-Fi INIT_REQ (0B) and SET_POWER (1B) decoded",
	      flog.types[0] == 1 && flog.lens[0] == 0 &&
	      flog.types[1] == 2 && flog.lens[1] == 1 && flog.payloads[1][0] == 1);
	CHECK("Wi-Fi ETH_TX payload decoded intact",
	      flog.types[2] == 6 && flog.lens[2] == 4 &&
	      flog.payloads[2][0] == 0xde && flog.payloads[2][3] == 0xef);

	/* 1b. Cursor-based parser under 32-frame coalesced burst + arbitrary chunk splits */
	uint8_t burst_wire[8192];
	size_t bw_len = 0;
	for (uint8_t i = 0; i < 32; i++) {
		uint16_t flen = (uint16_t)(64U + (i % 7U) * 19U);
		uint16_t type = 0x0006;
		memcpy(burst_wire + bw_len, &type, 2);
		memcpy(burst_wire + bw_len + 2, &flen, 2);
		bw_len += 4;
		for (uint16_t j = 0; j < flen; j++)
			burst_wire[bw_len + j] = (uint8_t)((i * 17U + j) & 0xffU);
		bw_len += flen;
	}
	uint8_t big_fbuf[32768];
	xnud_wifi_frame_init(&fp, big_fbuf, sizeof(big_fbuf));
	struct wifi_burst_state bst = { .count = 0, .ok = true };
	size_t total_emitted = 0;
	size_t cut = bw_len / 3U + 3U; /* split mid-frame across two feeds */
	total_emitted += xnud_wifi_frame_feed(&fp, burst_wire, cut, verify_wifi_burst_frame, &bst);
	total_emitted += xnud_wifi_frame_feed(&fp, burst_wire + cut, bw_len - cut, verify_wifi_burst_frame, &bst);
	CHECK("Wi-Fi cursor parser decodes 32-frame burst intact across unaligned split",
	      total_emitted == 32 && bst.count == 32 && bst.ok && fp.len == 0);

	/* 2. Rich nmcli scan parser (escaped BSSID colons, deduplication, open/WPA2/WPA3) */
	const char *scan =
		" :10\\:3C\\:59\\:EB\\:28\\:F1:Office-5G:149:100:WPA2 WPA3\n"
		" :10\\:3C\\:59\\:EB\\:28\\:F2:Office-5G:36:60:WPA2\n"
		"*:20\\:A6\\:CD\\:79\\:C1\\:30:Cafe\\:Guest:6:75:--\n"
		" :20\\:A6\\:CD\\:79\\:C1\\:31:Cafe\\:Guest:11:95:\n"
		" :30\\:11\\:22\\:33\\:44\\:55:Corp-WPA3:44:80:WPA3\n"
		" :AA\\:BB\\:CC\\:DD\\:EE\\:FF::1:50:WPA2\n";
	struct xnud_wifi_ap aps[8];
	size_t naps = xnud_wifi_parse_nmcli_scan(scan, aps, 8);
	CHECK("nmcli scan parser deduplicates SSIDs and skips hidden empty SSID", naps == 3);
	CHECK("Office-5G keeps strongest RSSI BSSID/ch and marks WPA2/WPA3 transitional",
	      strcmp(aps[0].ssid, "Office-5G") == 0 && aps[0].channel == 149 &&
	      aps[0].bssid[0] == 0x10 && aps[0].bssid[5] == 0xf1 &&
	      aps[0].rssi == -35 && aps[0].sec_flags == (0x01 | 0x04) && !aps[0].connected);
	CHECK("Cafe:Guest unescapes colon, prefers connected AP, and marks open",
	      strcmp(aps[1].ssid, "Cafe:Guest") == 0 && aps[1].connected &&
	      aps[1].channel == 6 && aps[1].bssid[5] == 0x30 && aps[1].sec_flags == 0);
	CHECK("Corp-WPA3 sets secured + WPA3 + WPA3-only flags",
	      strcmp(aps[2].ssid, "Corp-WPA3") == 0 && aps[2].channel == 44 &&
	      aps[2].sec_flags == (0x01 | 0x04 | 0x08));

	/* 3. Signal-to-RSSI clamping & PMK hex encoding */
	CHECK("signal_to_rssi clamps bounds",
	      xnud_wifi_signal_to_rssi(-10) == -95 && xnud_wifi_signal_to_rssi(150) == -35 &&
	      xnud_wifi_signal_to_rssi(50) == -65);
	uint8_t pmk[32];
	for (int i = 0; i < 32; i++)
		pmk[i] = (uint8_t)i;
	char hex[65];
	xnud_wifi_encode_pmk_hex(pmk, hex);
	CHECK("encode_pmk_hex formats 64 lowercase hex digits",
	      strlen(hex) == 64 && strncmp(hex, "0001020304050607", 16) == 0 &&
	      strcmp(hex + 56, "1c1d1e1f") == 0);

	/* 4. Sysfs wireless device + MAC discovery */
	char netdir[512], p1[640], p2[640], p3[640];
	snprintf(netdir, sizeof(netdir), "%s/sys_net", tmp);
	snprintf(p1, sizeof(p1), "%s/eno1", netdir); mkdir_p(p1);
	snprintf(p2, sizeof(p2), "%s/wlp0s20f3/wireless", netdir); mkdir_p(p2);
	snprintf(p3, sizeof(p3), "%s/wlp0s20f3/address", netdir);
	write_file(p3, "a4:b1:c2:d3:e4:f5\n");
	char dev[64];
	uint8_t mac[6];
	CHECK("find_dev_path discovers wireless netdev and hardware MAC",
	      xnud_wifi_find_dev_path(netdir, dev, sizeof(dev), mac) &&
	      strcmp(dev, "wlp0s20f3") == 0 &&
	      mac[0] == 0xa4 && mac[1] == 0xb1 && mac[5] == 0xf5);
}

static void test_bt_controller_evt_filter_and_mtu_clamp(void)
{
	printf("=== test_bt_controller_evt_filter_and_mtu_clamp ===\n");

	/* Intel (0x0002) 0xff vendor event dropped; Broadcom (0x000f) and Apple (0x004c) preserved */
	uint8_t vse_intel[] = { 0x04, 0xff, 0x03, 0x19, 0x00, 0x01 };
	uint8_t vse_bcm[]   = { 0x04, 0xff, 0x03, 0x19, 0x00, 0x01 };
	uint8_t vse_apple[] = { 0x04, 0xff, 0x03, 0x19, 0x00, 0x01 };
	CHECK("drops non-Broadcom/Apple 0xff vendor event on Intel controller",
	      !xnud_bt_filter_controller_evt(0x0002, vse_intel, sizeof(vse_intel)));
	CHECK("passes 0xff vendor event on Broadcom controller",
	      xnud_bt_filter_controller_evt(0x000f, vse_bcm, sizeof(vse_bcm)));
	CHECK("passes 0xff vendor event on Apple controller",
	      xnud_bt_filter_controller_evt(0x004c, vse_apple, sizeof(vse_apple)));

	/* Command_Complete Read_Buffer_Size (0x1005): ACL MTU 1024 -> clamped to 1023, <= 1023 preserved */
	uint8_t rbs_1024[14] = {
		0x04, 0x0e, 0x0b, 0x01, 0x05, 0x10, 0x00,
		0x00, 0x04, /* HC_ACL_Data_Packet_Length = 1024 */
		0x40,       /* HC_SCO_Data_Packet_Length = 64 */
		0x08, 0x00, /* Total_Num_ACL_Data_Packets = 8 */
		0x04, 0x00  /* Total_Num_SCO_Data_Packets = 4 */
	};
	CHECK("clamps Read_Buffer_Size ACL MTU 1024 -> 1023 (leaves Linux 1028B H4 margin)",
	      xnud_bt_filter_controller_evt(0x0002, rbs_1024, sizeof(rbs_1024)) &&
	      ((uint16_t)rbs_1024[7] | ((uint16_t)rbs_1024[8] << 8)) == XNUD_BT_USER_MAX_PAYLOAD &&
	      rbs_1024[9] == 0x40 && rbs_1024[10] == 0x08 && rbs_1024[12] == 0x04);

	uint8_t rbs_512[14] = {
		0x04, 0x0e, 0x0b, 0x01, 0x05, 0x10, 0x00,
		0x00, 0x02, 0x40, 0x08, 0x00, 0x04, 0x00
	};
	CHECK("leaves Read_Buffer_Size ACL MTU 512 unchanged",
	      xnud_bt_filter_controller_evt(0x0002, rbs_512, sizeof(rbs_512)) &&
	      ((uint16_t)rbs_512[7] | ((uint16_t)rbs_512[8] << 8)) == 512U);

	/* Command_Complete LE_Read_Buffer_Size (0x2002): 1024 -> 1023; 0 (shared) -> 0 */
	uint8_t le_1024[10] = { 0x04, 0x0e, 0x07, 0x01, 0x02, 0x20, 0x00, 0x00, 0x04, 0x08 };
	uint8_t le_zero[10] = { 0x04, 0x0e, 0x07, 0x01, 0x02, 0x20, 0x00, 0x00, 0x00, 0x00 };
	CHECK("clamps LE_Read_Buffer_Size MTU 1024 -> 1023 and preserves 0",
	      xnud_bt_filter_controller_evt(0x0002, le_1024, sizeof(le_1024)) &&
	      ((uint16_t)le_1024[7] | ((uint16_t)le_1024[8] << 8)) == XNUD_BT_USER_MAX_PAYLOAD &&
	      xnud_bt_filter_controller_evt(0x0002, le_zero, sizeof(le_zero)) &&
	      ((uint16_t)le_zero[7] | ((uint16_t)le_zero[8] << 8)) == 0U);

	/* Command_Complete LE_Read_Buffer_Size_v2 (0x2060): clamps both LE ACL and ISO MTU */
	uint8_t le_v2[13] = {
		0x04, 0x0e, 0x0a, 0x01, 0x60, 0x20, 0x00,
		0x00, 0x08, /* LE ACL = 2048 */
		0x04,
		0xdc, 0x05, /* ISO = 1500 */
		0x06
	};
	CHECK("clamps LE_Read_Buffer_Size_v2 LE ACL and ISO MTUs to 1023",
	      xnud_bt_filter_controller_evt(0x0002, le_v2, sizeof(le_v2)) &&
	      ((uint16_t)le_v2[7] | ((uint16_t)le_v2[8] << 8)) == XNUD_BT_USER_MAX_PAYLOAD &&
	      ((uint16_t)le_v2[10] | ((uint16_t)le_v2[11] << 8)) == XNUD_BT_USER_MAX_PAYLOAD);
}

static void test_bt_conn_tracker_and_teardown(void)
{
	printf("=== test_bt_conn_tracker_and_teardown ===\n");

	struct xnud_bt_conn_tracker t;
	xnud_bt_tracker_init(&t);

	/* Classic Connection_Complete (0x03): handle 0x000b, status 0x00 -> tracked */
	const uint8_t conn_ok[] = {
		0x04, 0x03, 0x0b, 0x00, 0x0b, 0x00,
		0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x01, 0x00
	};
	/* Failed Classic Connection_Complete: status 0x04 -> ignored */
	const uint8_t conn_fail[] = {
		0x04, 0x03, 0x0b, 0x04, 0x0c, 0x00,
		0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x01, 0x00
	};
	/* LE Enhanced Connection Complete (0x3e sub 0x0a): handle 0x0041 -> tracked */
	const uint8_t le_enh[34] = {
		0x04, 0x3e, 0x1f, 0x0a, 0x00, 0x41, 0x00
	};
	/* Synchronous_Connection_Complete (0x2c): handle 0x0102 -> tracked */
	const uint8_t sco_ok[20] = {
		0x04, 0x2c, 0x11, 0x00, 0x02, 0x01
	};
	/* Disconnection_Complete (0x05): handle 0x000b -> removed */
	const uint8_t disc_b[] = { 0x04, 0x05, 0x04, 0x00, 0x0b, 0x00, 0x13 };

	xnud_bt_tracker_on_host_evt(&t, conn_ok, sizeof(conn_ok));
	xnud_bt_tracker_on_host_evt(&t, conn_fail, sizeof(conn_fail));
	xnud_bt_tracker_on_host_evt(&t, le_enh, sizeof(le_enh));
	xnud_bt_tracker_on_host_evt(&t, sco_ok, sizeof(sco_ok));
	CHECK("tracker records 3 successful Classic/LE/SCO handles and ignores failed handle",
	      t.count == 3 && t.handles[0] == 0x000b && t.handles[1] == 0x0041 && t.handles[2] == 0x0102);

	xnud_bt_tracker_on_host_evt(&t, disc_b, sizeof(disc_b));
	CHECK("Disconnection_Complete removes 0x000b while retaining 0x0041 and 0x0102",
	      t.count == 2 && t.handles[0] == 0x0041 && t.handles[1] == 0x0102);

	uint8_t td[64];
	size_t td_len = xnud_bt_tracker_build_teardown(&t, td, sizeof(td));
	const uint8_t exp[18] = {
		0x04, 0x05, 0x04, 0x00, 0x41, 0x00, 0x08,
		0x04, 0x05, 0x04, 0x00, 0x02, 0x01, 0x08,
		0x04, 0x10, 0x01, 0x01
	};
	CHECK("teardown emits Disconnection_Complete for active handles + Hardware_Error",
	      td_len == sizeof(exp) && memcmp(td, exp, sizeof(exp)) == 0);

	const uint8_t cmd_reset[] = { 0x01, 0x03, 0x0c, 0x00 };
	xnud_bt_tracker_on_guest_cmd(&t, cmd_reset, sizeof(cmd_reset));
	td_len = xnud_bt_tracker_build_teardown(&t, td, sizeof(td));
	const uint8_t exp_rst[4] = { 0x04, 0x10, 0x01, 0x01 };
	CHECK("guest HCI_Reset clears tracked handles and teardown emits only Hardware_Error",
	      t.count == 0 && td_len == sizeof(exp_rst) && memcmp(td, exp_rst, sizeof(exp_rst)) == 0);
}

static void test_wifi_multi_adapter_active_selection_and_rfkill(const char *tmp)
{
	printf("=== test_wifi_multi_adapter_active_selection_and_rfkill ===\n");

	char netdir[512], rfdir[512], p[768];
	fmt_path(netdir, sizeof(netdir), tmp, "wifi_dual_net");
	fmt_path(p, sizeof(p), netdir, "wlo1/wireless"); mkdir_p(p);
	fmt_path(p, sizeof(p), netdir, "wlo1/operstate"); write_file(p, "down\n");
	fmt_path(p, sizeof(p), netdir, "wlo1/carrier"); write_file(p, "0\n");
	fmt_path(p, sizeof(p), netdir, "wlp5s0/wireless"); mkdir_p(p);
	fmt_path(p, sizeof(p), netdir, "wlp5s0/operstate"); write_file(p, "up\n");
	fmt_path(p, sizeof(p), netdir, "wlp5s0/carrier"); write_file(p, "1\n");

	char dev[64] = "";
	bool found = xnud_wifi_find_dev_path(netdir, dev, sizeof(dev), NULL);
	char act_dev[64] = "";
	bool car = xnud_wifi_has_active_carrier_path(netdir, act_dev, sizeof(act_dev));
	CHECK("prefers active wlp5s0 over disconnected wlo1 on multi-Wi-Fi host",
	      found && strcmp(dev, "wlp5s0") == 0 && car && strcmp(act_dev, "wlp5s0") == 0);

	fmt_path(p, sizeof(p), netdir, "wlp5s0/operstate"); write_file(p, "down\n");
	fmt_path(p, sizeof(p), netdir, "wlp5s0/carrier"); write_file(p, "0\n");
	car = xnud_wifi_has_active_carrier_path(netdir, act_dev, sizeof(act_dev));
	found = xnud_wifi_find_dev_path(netdir, dev, sizeof(dev), NULL);
	CHECK("drops active carrier when wlp5s0 disconnects and falls back to wlo1",
	      !car && act_dev[0] == '\0' && found && strcmp(dev, "wlo1") == 0);

	fmt_path(rfdir, sizeof(rfdir), tmp, "wifi_rfkill");
	fmt_path(p, sizeof(p), rfdir, "rfkill0"); mkdir_p(p);
	fmt_path(p, sizeof(p), rfdir, "rfkill0/type"); write_file(p, "bluetooth\n");
	fmt_path(p, sizeof(p), rfdir, "rfkill0/state"); write_file(p, "0\n");
	fmt_path(p, sizeof(p), rfdir, "rfkill1"); mkdir_p(p);
	fmt_path(p, sizeof(p), rfdir, "rfkill1/type"); write_file(p, "wlan\n");
	fmt_path(p, sizeof(p), rfdir, "rfkill1/state"); write_file(p, "0\n");
	CHECK("rfkill check detects blocked wlan radio despite bluetooth rfkill",
	      !xnud_wifi_rfkill_unblocked_path(rfdir));

	fmt_path(p, sizeof(p), rfdir, "rfkill1/state"); write_file(p, "1\n");
	CHECK("rfkill check reports unblocked when wlan state is 1",
	      xnud_wifi_rfkill_unblocked_path(rfdir));
}

static void test_wifi_parse_nmcli_dev_status(void)
{
	printf("=== test_wifi_parse_nmcli_dev_status ===\n");

	const char *disc_out =
		"enp4s0:ethernet:connected:Wired connection 1\n"
		"wlo1:wifi:disconnecting:OldNet\n"
		"p2p-dev-wlo1:wifi-p2p:disconnected:\n"
		"Meta:tun:connected (externally):Meta\n"
		"wlp5s0:wifi:disconnected:\n";
	char adev[64], aconn[128], devs[4][64];
	size_t nact = 99, ntot = 99;
	bool conn = xnud_wifi_parse_nmcli_dev_status(disc_out, adev, sizeof(adev),
						     aconn, sizeof(aconn),
						     devs, &nact, 4, &ntot);
	CHECK("ignores ethernet/tun/wifi-p2p and disconnecting wifi is not connected",
	      !conn && adev[0] == '\0' && aconn[0] == '\0' &&
	      nact == 1 && strcmp(devs[0], "wlo1") == 0 && ntot == 2);

	const char *conn_out =
		"wlo1:wifi:disconnected:\n"
		"wlp5s0:wifi:connected:My\\:Cafe\\:5G\n";
	conn = xnud_wifi_parse_nmcli_dev_status(conn_out, adev, sizeof(adev),
						aconn, sizeof(aconn),
						devs, &nact, 4, &ntot);
	CHECK("extracts connected dual-card wifi dev and unescapes connection name",
	      conn && strcmp(adev, "wlp5s0") == 0 && strcmp(aconn, "My:Cafe:5G") == 0 &&
	      nact == 1 && strcmp(devs[0], "wlp5s0") == 0 && ntot == 2);
}

static void test_hostctl_nmcli_wifi_preserves_connected_at_capacity(void)
{
	printf("=== test_hostctl_nmcli_wifi_preserves_connected_at_capacity ===\n");

	const char *many =
		" :Strong1:95:WPA2\n"
		" :Strong2:90:WPA2\n"
		" :Strong3:85:WPA2\n"
		" :Strong4:80:WPA2\n"
		"*:WeakConnected:25:WPA2\n";
	struct xnud_wifi_net nets[3];
	size_t n = xnud_hostctl_parse_nmcli_wifi(many, nets, 3);
	CHECK("retains connected network at index 0 even when capacity was full",
	      n == 3 && nets[0].connected && strcmp(nets[0].ssid, "WeakConnected") == 0);
}

static void arm_ready_cb(void *ctx, uint32_t cid)
{
	int *hits = ctx;
	if (cid == 1)
		__atomic_add_fetch(hits, 1, __ATOMIC_SEQ_CST);
}

static void test_gpu_relay_send_arm(void)
{
	printf("=== test_gpu_relay_send_arm ===\n");
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
	int hits = 0;
	struct xnud_relay *r = xnud_relay_create(arm_ready_cb, &hits);
	assert(r != NULL);
	int cid = xnud_relay_add_client(r, sv[0]);
	CHECK("adds relay client", cid == 1);

	const uint8_t req[4] = { 1, 2, 3, 4 };
	CHECK("send_arm(arm_rx=true) succeeds", xnud_relay_send_arm(r, (uint32_t)cid, req, sizeof(req), true) == 0);
	uint8_t got[4] = {};
	ssize_t n = recv(sv[1], got, sizeof(got), 0);
	CHECK("peer receives request bytes", n == (ssize_t)sizeof(req) && memcmp(got, req, sizeof(req)) == 0);

	const uint8_t rep[4] = { 9, 8, 7, 6 };
	assert(send(sv[1], rep, sizeof(rep), 0) == (ssize_t)sizeof(rep));
	for (int i = 0; i < 200 && __atomic_load_n(&hits, __ATOMIC_SEQ_CST) == 0; i++)
		usleep(1000);
	CHECK("pre-armed send triggers ready_cb on reply without empty recv",
	      __atomic_load_n(&hits, __ATOMIC_SEQ_CST) == 1);

	uint8_t rbuf[8] = {};
	size_t rlen = 0;
	CHECK("recv reads pre-armed reply immediately",
	      xnud_relay_recv(r, (uint32_t)cid, rbuf, sizeof(rbuf), &rlen) == 0 &&
	      rlen == sizeof(rep) && memcmp(rbuf, rep, sizeof(rep)) == 0);

	assert(xnud_relay_close_client(r, (uint32_t)cid) == 0);
	xnud_relay_destroy(r);
	close(sv[1]);
}

static void test_drm_dmabuf_circuit_breaker(void)
{
	printf("=== test_drm_dmabuf_circuit_breaker ===\n");
	uint32_t fails = 0;
	bool disabled = false;

	CHECK("fails 1 and 2 keep circuit closed",
	      !xnud_drm_dmabuf_note_failure(&fails, &disabled, 3U) && fails == 1U && !disabled &&
	      !xnud_drm_dmabuf_note_failure(&fails, &disabled, 3U) && fails == 2U && !disabled);
	CHECK("3rd consecutive failure trips DMA-BUF circuit breaker once",
	      xnud_drm_dmabuf_note_failure(&fails, &disabled, 3U) && fails == 3U && disabled);
	CHECK("subsequent failures keep circuit open without re-tripping",
	      !xnud_drm_dmabuf_note_failure(&fails, &disabled, 3U) && fails == 4U && disabled);
	xnud_drm_dmabuf_reset(&fails, &disabled);
	CHECK("reset clears failure count and re-enables DMA-BUF import",
	      fails == 0U && !disabled);
}

static void test_drm_present_decide(void)
{
	printf("=== test_drm_present_decide ===\n");
	/* 1. force_modeset commits immediately if any BO exists, else waits */
	CHECK("force_modeset commits when any BO is ready",
	      xnud_present_decide(5, true, false, true, 0, 0, 1000, 48) == XNUD_PRES_COMMIT);
	CHECK("force_modeset waits when no BO exists yet",
	      xnud_present_decide(5, true, false, false, 0, 0, 1000, 48) == XNUD_PRES_WAIT);

	/* 2. W == 0 (untracked / no GPU write) commits latest BO immediately */
	CHECK("W==0 commits latest BO without waiting for write_seq",
	      xnud_present_decide(0, false, false, true, 0, 1000, 1000, 48) == XNUD_PRES_COMMIT &&
	      xnud_present_decide(0, false, false, false, 0, 1000, 1000, 48) == XNUD_PRES_WAIT);

	/* 3. PRESENT arrived before TAKE (exact match immediately) */
	CHECK("PRESENT before TAKE commits immediately on exact W match",
	      xnud_present_decide(7, false, true, true, 7, 1000, 1000, 48) == XNUD_PRES_COMMIT);

	/* 4. TAKE arrived before PRESENT (max_ready_seq < want_seq): waits until exact W arrives */
	CHECK("TAKE before PRESENT waits while max_ready_seq < want_seq and within 3 refreshes",
	      xnud_present_decide(7, false, false, true, 6, 0, 1000, 48) == XNUD_PRES_WAIT &&
	      xnud_present_decide(7, false, false, true, 6, 1000, 1000, 48) == XNUD_PRES_WAIT &&
	      xnud_present_decide(7, false, false, true, 6, 1000, 1047, 48) == XNUD_PRES_WAIT);

	/* 5. PRESENT never arrived after 3 refresh periods -> UNMATCHED_DROP (never stale flip) */
	CHECK("missing PRESENT after 3 refreshes drops cleanly instead of stale flip",
	      xnud_present_decide(7, false, false, true, 6, 1000, 1048, 48) == XNUD_PRES_UNMATCHED_DROP &&
	      xnud_present_decide(7, false, false, true, 0, 1000, 1200, 48) == XNUD_PRES_UNMATCHED_DROP);

	/* 6. Sequence regression: ready W > want W without exact match -> REGRESSION */
	CHECK("max_ready_seq > want_seq without exact match reports regression",
	      xnud_present_decide(7, false, false, true, 8, 1000, 1000, 48) == XNUD_PRES_REGRESSION);

	/* 7. Exact match still commits even if a newer BO also exists in the 3-BO ring */
	CHECK("exact match in ring commits even if max_ready_seq > want_seq",
	      xnud_present_decide(7, false, true, true, 8, 1000, 1000, 48) == XNUD_PRES_COMMIT);
}

int main(void)
{
	char tmpl[] = "/tmp/test-xnud-XXXXXX";
	char *tmp = mkdtemp(tmpl);
	assert(tmp != NULL);

	test_uevent_parser();
	test_usb_storage_filter(tmp);
	test_alsa_hotplug_selection(tmp);
	test_gpu_async_tx_relay();
	test_gpu_shm_table();
	test_power_scanner(tmp);
	test_drm_dmabuf_and_multidisplay();
	test_hostctl_bridge(tmp);
	test_system_integration(tmp);
	test_bt_h4_bridge(tmp);
	test_wifi_bridge(tmp);
	test_bt_controller_evt_filter_and_mtu_clamp();
	test_bt_conn_tracker_and_teardown();
	test_wifi_multi_adapter_active_selection_and_rfkill(tmp);
	test_wifi_parse_nmcli_dev_status();
	test_hostctl_nmcli_wifi_preserves_connected_at_capacity();
	test_gpu_relay_send_arm();
	test_drm_dmabuf_circuit_breaker();
	test_drm_present_decide();

	rm_rf(tmp);

	printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}

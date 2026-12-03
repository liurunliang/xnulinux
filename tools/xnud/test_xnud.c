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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <drm/drm_mode.h>
#include "dmabuf_proto.h"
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

/* ---- 4. Non-blocking GPU async TX relay ---- */
static void test_gpu_async_tx_relay(void)
{
	printf("=== 4. Non-blocking GPU async TX relay ===\n");
	int sv[2];
	assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv) == 0);
	int small = 8192;
	setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
	setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));

	struct xnud_relay *r = xnud_relay_create();
	CHECK("creates async TX relay", r != NULL);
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

	/* Peer disconnect must yield -EPIPE cleanly. */
	close(sv[1]);
	int epipe_rc = 0;
	for (int k = 0; k < 8 && epipe_rc == 0; k++)
		epipe_rc = xnud_relay_send(r, (uint32_t)cid, tx, 4096);
	CHECK("closed peer detected with -EPIPE", epipe_rc == -EPIPE);

	CHECK("closes client cleanly", xnud_relay_close_client(r, (uint32_t)cid) == 0);
	xnud_relay_destroy(r);
	free(tx);
	free(rx);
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
	      rx.surface_id == 0x42 &&
	      rx.width == 1920 && rx.height == 1080 &&
	      got_fd >= 0);

	if (got_fd >= 0) close(got_fd);
	close(pfd[0]);
	close(pfd[1]);
	close(sv[0]);
	close(sv[1]);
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
	test_power_scanner(tmp);
	test_drm_dmabuf_and_multidisplay();

	rm_rf(tmp);

	printf("\nSummary: %d passed, %d failed\n", g_pass, g_fail);
	return g_fail ? 1 : 0;
}

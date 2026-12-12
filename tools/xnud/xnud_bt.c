// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_bt.c: Native Bluetooth HCI H4 bridge for xnulinux.
 *
 * Claims the host's primary Linux Bluetooth controller (hci0, or hotplugged USB
 * dongle) exclusively via AF_BLUETOOTH / BTPROTO_HCI / HCI_CHANNEL_USER (zero
 * external libbluetooth dependency) and bridges raw Bluetooth HCI H4 packets
 * over FKI byte channel 2 (/dev/xnu-chan2 <-> macOS /dev/cu.BLTH).
 *
 * Apple's unmodified /usr/sbin/bluetoothd (with bt-transport-override=1) opens
 * /dev/cu.BLTH via its built-in bm3_uart H4 transport and runs the full macOS
 * Bluetooth stack (System Settings -> Bluetooth, Control Center, HID, A2DP,
 * CoreBluetooth) directly against the host's real Bluetooth radio.
 *
 * Non-Broadcom/non-Apple radios (Intel, Realtek, MediaTek, Qualcomm) are
 * protected from Apple/Broadcom vendor-specific HCI commands (OGF 0x3F) by a
 * lightweight H4 command filter while 100% of standard Bluetooth SIG HCI
 * commands, events, ACL, SCO, and ISO traffic pass through verbatim.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "xnud.h"

#define DEFAULT_BT_CHAN_DEV "/dev/xnu-chan2"

/* Linux kernel Bluetooth HCI ABI (net/bluetooth/hci.h, net/bluetooth/hci_sock.h) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI       1
#define HCI_CHANNEL_USER  1
#define HCIDEVUP          _IOW('H', 201, int)
#define HCIDEVDOWN        _IOW('H', 202, int)
#ifndef ERFKILL
#define ERFKILL           132
#endif

/* Bluetooth H4 packet indicators */
#define H4_CMD 0x01
#define H4_ACL 0x02
#define H4_SCO 0x03
#define H4_EVT 0x04
#define H4_ISO 0x05

/* Bluetooth SIG manufacturer IDs */
#define BT_MFR_BROADCOM 0x000f
#define BT_MFR_APPLE    0x004c
#define BT_MFR_UNKNOWN  0xffff

#define H4_MAX_PKT (5 + 65535)

struct xnud_sockaddr_hci {
	sa_family_t hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct xnud_bt {
	char chan_path[256];
	pthread_t tid;
	bool started;
	int stop_flag;
	int wake[2];

	pthread_mutex_t mu;
	int hci_dev;            /* -1 when no controller attached */
	bool hci_open;
	bool chan_open;
	bool peer_active;
	uint16_t hw_mfr;
	uint8_t hci_ver;
	uint8_t bdaddr[6];
	uint64_t tx_pkts;       /* guest -> host */
	uint64_t rx_pkts;       /* host -> guest */
	uint64_t vsc_intercepted;
};

static void drain_pipe(int fd)
{
	uint8_t buf[64];
	while (read(fd, buf, sizeof(buf)) > 0)
		;
}

static void wake_worker(struct xnud_bt *bt)
{
	if (!bt || bt->wake[1] < 0)
		return;
	uint8_t b = 1;
	ssize_t w = write(bt->wake[1], &b, 1);
	(void)w;
}

/* ---- Pure/testable H4 stream parser ---- */

void xnud_bt_h4_init(struct xnud_bt_h4_parser *p, uint8_t *buf, size_t cap)
{
	if (!p)
		return;
	p->buf = buf;
	p->cap = cap;
	p->len = 0;
	p->expected = 0;
}

void xnud_bt_h4_reset(struct xnud_bt_h4_parser *p)
{
	if (!p)
		return;
	p->len = 0;
	p->expected = 0;
}

static size_t h4_hdr_len(uint8_t type)
{
	switch (type) {
	case H4_CMD: return 4; /* type(1) + opcode(2) + plen(1) */
	case H4_ACL: return 5; /* type(1) + handle(2) + dlen(2) */
	case H4_SCO: return 4; /* type(1) + handle(2) + dlen(1) */
	case H4_EVT: return 3; /* type(1) + evt(1)    + plen(1) */
	case H4_ISO: return 5; /* type(1) + handle(2) + dlen(2, 14-bit) */
	default:     return 0;
	}
}

static size_t h4_payload_len(const uint8_t *hdr)
{
	switch (hdr[0]) {
	case H4_CMD: return hdr[3];
	case H4_ACL: return (size_t)hdr[3] | ((size_t)hdr[4] << 8);
	case H4_SCO: return hdr[3];
	case H4_EVT: return hdr[2];
	case H4_ISO: return (size_t)hdr[3] | (((size_t)hdr[4] & 0x3fU) << 8);
	default:     return 0;
	}
}

size_t xnud_bt_h4_feed(struct xnud_bt_h4_parser *p, const uint8_t *data, size_t len,
		       xnud_bt_h4_cb cb, void *ctx)
{
	if (!p || !p->buf || p->cap < 5 || !data || len == 0)
		return 0;

	size_t emitted = 0;
	size_t off = 0;

	while (off < len) {
		if (p->len == 0) {
			uint8_t type = data[off++];
			size_t hlen = h4_hdr_len(type);
			if (hlen == 0)
				continue; /* resync on stray byte */
			p->buf[0] = type;
			p->len = 1;
			p->expected = hlen;
			continue;
		}

		size_t hdr_len = h4_hdr_len(p->buf[0]);
		if (p->len < hdr_len) {
			size_t need = hdr_len - p->len;
			size_t take = (len - off < need) ? (len - off) : need;
			memcpy(p->buf + p->len, data + off, take);
			p->len += take;
			off += take;
			if (p->len < hdr_len)
				break;
			size_t plen = h4_payload_len(p->buf);
			size_t total = hdr_len + plen;
			if (total > p->cap) {
				/* Oversized corrupt frame: drop and resync. */
				p->len = 0;
				p->expected = 0;
				continue;
			}
			p->expected = total;
			if (p->len == p->expected) {
				if (cb)
					cb(p->buf, p->len, ctx);
				emitted++;
				p->len = 0;
				p->expected = 0;
			}
			continue;
		}

		size_t need = p->expected - p->len;
		size_t take = (len - off < need) ? (len - off) : need;
		memcpy(p->buf + p->len, data + off, take);
		p->len += take;
		off += take;
		if (p->len == p->expected) {
			if (cb)
				cb(p->buf, p->len, ctx);
			emitted++;
			p->len = 0;
			p->expected = 0;
		}
	}
	return emitted;
}

/* ---- Pure/testable sysfs HCI discovery ---- */

int xnud_bt_find_hci_dev_path(const char *sys_bt_dir)
{
	if (!sys_bt_dir || !sys_bt_dir[0])
		return -1;
	DIR *d = opendir(sys_bt_dir);
	if (!d)
		return -1;

	int best = -1;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "hci", 3) != 0)
			continue;
		const char *p = de->d_name + 3;
		if (!isdigit((unsigned char)*p))
			continue;
		char *end = NULL;
		long id = strtol(p, &end, 10);
		if (!end || *end != '\0' || id < 0 || id > 65535)
			continue;
		if (best < 0 || (int)id < best)
			best = (int)id;
	}
	closedir(d);
	return best;
}

/* ---- Pure/testable controller event filter & connection handle tracker ---- */

static inline uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffU);
	p[1] = (uint8_t)((v >> 8) & 0xffU);
}

bool xnud_bt_filter_controller_evt(uint16_t hw_manufacturer, uint8_t *pkt, size_t len)
{
	if (!pkt || len < 3)
		return false;
	if (pkt[0] != H4_EVT)
		return true;

	uint8_t evt = pkt[1];
	size_t plen = pkt[2];
	if (plen + 3 > len)
		return true;

	if (evt == 0xff) {
		/* Non-Broadcom/non-Apple radios emit vendor telemetry (e.g. Intel 0xff)
		 * on connect/disconnect that macOS bluetoothd misreads as Broadcom VSEs. */
		if (hw_manufacturer != BT_MFR_BROADCOM &&
		    hw_manufacturer != BT_MFR_APPLE &&
		    hw_manufacturer != BT_MFR_UNKNOWN)
			return false;
		return true;
	}

	if (evt == 0x0e && len >= 7 && pkt[6] == 0x00) {
		uint16_t oc = get_le16(pkt + 4);
		if (oc == 0x1005 && len >= 14) {
			/* HCI_Read_Buffer_Size: clamp HC_ACL_Data_Packet_Length so
			 * H4_ACL (1 + 4 + N) never exceeds Linux HCI_CHANNEL_USER 1028B MTU. */
			if (get_le16(pkt + 7) > XNUD_BT_USER_MAX_PAYLOAD)
				put_le16(pkt + 7, XNUD_BT_USER_MAX_PAYLOAD);
		} else if (oc == 0x2002 && len >= 10) {
			/* HCI_LE_Read_Buffer_Size: 0 means shared classic ACL buffer. */
			uint16_t le_mtu = get_le16(pkt + 7);
			if (le_mtu > XNUD_BT_USER_MAX_PAYLOAD)
				put_le16(pkt + 7, XNUD_BT_USER_MAX_PAYLOAD);
		} else if (oc == 0x2060 && len >= 13) {
			/* HCI_LE_Read_Buffer_Size_v2: clamp both LE ACL and ISO MTU. */
			if (get_le16(pkt + 7) > XNUD_BT_USER_MAX_PAYLOAD)
				put_le16(pkt + 7, XNUD_BT_USER_MAX_PAYLOAD);
			if (get_le16(pkt + 10) > XNUD_BT_USER_MAX_PAYLOAD)
				put_le16(pkt + 10, XNUD_BT_USER_MAX_PAYLOAD);
		}
	}

	return true;
}

void xnud_bt_tracker_init(struct xnud_bt_conn_tracker *t)
{
	if (t)
		memset(t, 0, sizeof(*t));
}

static void tracker_add_handle(struct xnud_bt_conn_tracker *t, uint16_t handle)
{
	handle &= 0x0fffU;
	for (size_t i = 0; i < t->count; i++) {
		if (t->handles[i] == handle)
			return;
	}
	if (t->count < XNUD_BT_MAX_TRACKED_CONNS)
		t->handles[t->count++] = handle;
}

static void tracker_remove_handle(struct xnud_bt_conn_tracker *t, uint16_t handle)
{
	handle &= 0x0fffU;
	for (size_t i = 0; i < t->count; i++) {
		if (t->handles[i] == handle) {
			for (size_t j = i + 1; j < t->count; j++)
				t->handles[j - 1] = t->handles[j];
			t->count--;
			return;
		}
	}
}

void xnud_bt_tracker_on_guest_cmd(struct xnud_bt_conn_tracker *t, const uint8_t *pkt, size_t len)
{
	if (!t || !pkt || len < 4 || pkt[0] != H4_CMD)
		return;
	if (get_le16(pkt + 1) == 0x0c03)
		t->count = 0;
}

void xnud_bt_tracker_on_host_evt(struct xnud_bt_conn_tracker *t, const uint8_t *pkt, size_t len)
{
	if (!t || !pkt || len < 3 || pkt[0] != H4_EVT)
		return;
	if ((size_t)pkt[2] + 3 > len)
		return;

	uint8_t evt = pkt[1];
	switch (evt) {
	case 0x03: /* Connection_Complete */
	case 0x2c: /* Synchronous_Connection_Complete */
		if (len >= 6 && pkt[3] == 0x00)
			tracker_add_handle(t, get_le16(pkt + 4));
		break;
	case 0x3e: /* LE_Meta_Event */
		if (len >= 7 && pkt[4] == 0x00) {
			uint8_t sub = pkt[3];
			if (sub == 0x01 || sub == 0x0a || sub == 0x19 || sub == 0x29)
				tracker_add_handle(t, get_le16(pkt + 5));
		}
		break;
	case 0x05: /* Disconnection_Complete */
		if (len >= 7 && pkt[3] == 0x00)
			tracker_remove_handle(t, get_le16(pkt + 4));
		break;
	case 0x0e: /* Command_Complete */
		if (len >= 7 && pkt[6] == 0x00 && get_le16(pkt + 4) == 0x0c03)
			t->count = 0;
		break;
	default:
		break;
	}
}

size_t xnud_bt_tracker_build_teardown(const struct xnud_bt_conn_tracker *t, uint8_t *out, size_t cap)
{
	if (!out)
		return 0;
	size_t pos = 0;
	if (t) {
		for (size_t i = 0; i < t->count && pos + 7 <= cap; i++) {
			uint16_t h = t->handles[i] & 0x0fffU;
			out[pos++] = H4_EVT;
			out[pos++] = 0x05; /* Disconnection_Complete */
			out[pos++] = 0x04;
			out[pos++] = 0x00; /* Status: Success */
			out[pos++] = (uint8_t)(h & 0xffU);
			out[pos++] = (uint8_t)((h >> 8) & 0x0fU);
			out[pos++] = 0x08; /* Reason: Connection Timeout */
		}
	}
	if (pos + 4 <= cap) {
		/* HCI_Hardware_Error prompts bluetoothd to close /dev/cu.BLTH and restart cleanly
		 * rather than getting stuck in bm3_uart:RxLoop EOF without tearing down links. */
		out[pos++] = H4_EVT;
		out[pos++] = 0x10;
		out[pos++] = 0x01;
		out[pos++] = 0x01;
	}
	return pos;
}

/* ---- Pure/testable Apple/Broadcom VSC filter ---- */

bool xnud_bt_synth_vsc_reply(uint16_t hw_manufacturer, const uint8_t *cmd, size_t cmd_len,
			     uint8_t *reply, size_t *reply_len)
{
	if (!cmd || cmd_len < 4 || cmd[0] != H4_CMD)
		return false;

	uint16_t opcode = (uint16_t)cmd[1] | ((uint16_t)cmd[2] << 8);
	uint16_t ogf = opcode >> 10;

	/* Standard Bluetooth SIG commands (OGF 0x01..0x08) always pass through. */
	if (ogf != 0x3f)
		return false;

	/* Native Broadcom / Apple controllers receive vendor commands directly. */
	if (hw_manufacturer == BT_MFR_BROADCOM || hw_manufacturer == BT_MFR_APPLE)
		return false;

	/*
	 * Non-Broadcom radios (Intel/Realtek/MediaTek/Qualcomm):
	 * - Emulate Broadcom Read_Verbose_Config_Version_Info (0xfc79) with
	 *   status=0x00 and chip_id=0x3f (baseline macOS chipset ID 2, accepted
	 *   by bluetoothd without Broadcom-only quirks).
	 * - Emulate Read_FW_Info (0xfcfe) and UART housekeeping VSCs as Success
	 *   (0x00) so bm3_uart init proceeds.
	 * - Return Unknown HCI Command (0x01) for other Apple/BCM VSCs so bluetoothd
	 *   cleanly skips Broadcom-only optional features without confusing the chip.
	 */
	if (opcode == 0xfc79) {
		if (reply && reply_len && *reply_len >= 13) {
			memset(reply, 0, 13);
			reply[0] = H4_EVT;
			reply[1] = 0x0e; /* Command Complete */
			reply[2] = 0x0a; /* num_pkts(1) + opcode(2) + status(1) + 6B version */
			reply[3] = 0x01;
			reply[4] = cmd[1];
			reply[5] = cmd[2];
			reply[6] = 0x00; /* Success */
			reply[7] = 0x3f; /* Baseline chip_id -> chipset ID 2 (accepted by bluetoothd, no BCM-only quirks) */
			*reply_len = 13;
		}
		return true;
	}

	if (opcode == 0xfcfe && cmd_len >= 5) {
		/*
		 * BCM Read_FW_Info (0xfcfe): reply is status(1) + infoType(1) +
		 * infoLen(1) + data[]. For infoType=0x04 (current UHE mode),
		 * data[0]=0x02 reports normal (non-UHE) controller operation.
		 */
		if (reply && reply_len && *reply_len >= 10) {
			uint8_t info_type = cmd[4];
			reply[0] = H4_EVT;
			reply[1] = 0x0e;
			reply[2] = 0x07; /* num_pkts(1) + opcode(2) + status(1) + 3B */
			reply[3] = 0x01;
			reply[4] = cmd[1];
			reply[5] = cmd[2];
			reply[6] = 0x00;
			reply[7] = info_type;
			reply[8] = 0x01;
			reply[9] = (info_type == 0x04) ? 0x02 : 0x00;
			*reply_len = 10;
		}
		return true;
	}

	uint8_t status = 0x01; /* Unknown HCI Command */
	switch (opcode) {
	case 0xfc18: /* BCM Update_UART_Baud_Rate */
	case 0xfc27: /* BCM Write_Sleep_Mode */
	case 0xfc01: /* BCM Write_BD_ADDR */
	case 0xfdd3: /* BCM LighthouseControl */
	case 0xfdd4: /* BCM SetLighthouseParameters */
		status = 0x00;
		break;
	default:
		break;
	}

	if (reply && reply_len && *reply_len >= 7) {
		reply[0] = H4_EVT;
		reply[1] = 0x0e; /* Command Complete */
		reply[2] = 0x04; /* param len */
		reply[3] = 0x01; /* num HCI cmd packets */
		reply[4] = cmd[1];
		reply[5] = cmd[2];
		reply[6] = status;
		*reply_len = 7;
	}
	return true;
}

/* ---- Host HCI_CHANNEL_USER management ---- */

static bool write_all_chan(int chan_fd, int wake_fd, const int *stop_flag,
			   const uint8_t *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		if (__atomic_load_n(stop_flag, __ATOMIC_ACQUIRE))
			return false;
		ssize_t w = write(chan_fd, buf + off, len - off);
		if (w > 0) {
			off += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfds[2] = {
				{ .fd = chan_fd, .events = POLLOUT },
				{ .fd = wake_fd, .events = POLLIN },
			};
			int pr = poll(pfds, 2, 1000);
			if (pr < 0 && errno != EINTR)
				return false;
			if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
				return false;
			continue;
		}
		return false;
	}
	return true;
}

/* Send a short HCI command directly on HCI_CHANNEL_USER and wait for its Command Complete. */
static ssize_t hci_sync_cmd(int hci_fd, const uint8_t *cmd, size_t cmd_len,
			    uint8_t *resp, size_t resp_cap, int timeout_ms)
{
	if (cmd_len < 4 || cmd[0] != H4_CMD)
		return -1;
	uint16_t want_oc = (uint16_t)cmd[1] | ((uint16_t)cmd[2] << 8);

	ssize_t w = write(hci_fd, cmd, cmd_len);
	if (w != (ssize_t)cmd_len)
		return -1;

	uint64_t deadline = xnud_now_ms() + (uint64_t)timeout_ms;
	for (;;) {
		uint64_t now = xnud_now_ms();
		if (now >= deadline)
			return -1;
		struct pollfd pfd = { .fd = hci_fd, .events = POLLIN };
		int pr = poll(&pfd, 1, (int)(deadline - now));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (pr == 0)
			return -1;
		ssize_t r = read(hci_fd, resp, resp_cap);
		if (r <= 0) {
			if (r < 0 && (errno == EINTR || errno == EAGAIN))
				continue;
			return -1;
		}
		if (r >= 7 && resp[0] == H4_EVT && resp[1] == 0x0e) {
			uint16_t oc = (uint16_t)resp[4] | ((uint16_t)resp[5] << 8);
			if (oc == want_oc)
				return r;
		}
	}
}

static void hci_probe_controller(int hci_fd, uint16_t *mfr_out, uint8_t *ver_out, uint8_t bdaddr_out[6])
{
	uint8_t resp[264];
	*mfr_out = BT_MFR_UNKNOWN;
	*ver_out = 0;
	memset(bdaddr_out, 0, 6);

	static const uint8_t cmd_reset[4] = { H4_CMD, 0x03, 0x0c, 0x00 };
	static const uint8_t cmd_ver[4]   = { H4_CMD, 0x01, 0x10, 0x00 };
	static const uint8_t cmd_bd[4]    = { H4_CMD, 0x09, 0x10, 0x00 };

	(void)hci_sync_cmd(hci_fd, cmd_reset, sizeof(cmd_reset), resp, sizeof(resp), 1500);

	ssize_t r = hci_sync_cmd(hci_fd, cmd_ver, sizeof(cmd_ver), resp, sizeof(resp), 1500);
	if (r >= 15 && resp[6] == 0x00) {
		*ver_out = resp[7];
		*mfr_out = (uint16_t)resp[11] | ((uint16_t)resp[12] << 8);
	}

	r = hci_sync_cmd(hci_fd, cmd_bd, sizeof(cmd_bd), resp, sizeof(resp), 1500);
	if (r >= 13 && resp[6] == 0x00)
		memcpy(bdaddr_out, resp + 7, 6);
}

static int hci_claim_user_channel(int dev_id, bool *was_up_out)
{
	*was_up_out = false;

	int ctrl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
	if (ctrl < 0) {
		xnud_err("bt", "socket(AF_BLUETOOTH) failed: %s", strerror(errno));
		return -1;
	}
	if (ioctl(ctrl, HCIDEVDOWN, dev_id) == 0) {
		*was_up_out = true;
	} else if (errno == EALREADY) {
		*was_up_out = false;
	} else {
		xnud_err("bt", "HCIDEVDOWN(hci%d) failed: %s", dev_id, strerror(errno));
		close(ctrl);
		return -1;
	}
	close(ctrl);

	int fd = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, BTPROTO_HCI);
	if (fd < 0) {
		xnud_err("bt", "socket(HCI_CHANNEL_USER) failed: %s", strerror(errno));
		return -1;
	}

	struct xnud_sockaddr_hci sa;
	memset(&sa, 0, sizeof(sa));
	sa.hci_family = AF_BLUETOOTH;
	sa.hci_dev = (unsigned short)dev_id;
	sa.hci_channel = HCI_CHANNEL_USER;

	/* Kernel clears HCI_UP asynchronously; retry briefly on EBUSY/EAGAIN. */
	int rc = -1;
	for (int attempt = 0; attempt < 40; attempt++) {
		rc = bind(fd, (struct sockaddr *)&sa, sizeof(sa));
		if (rc == 0)
			break;
		if (errno != EBUSY && errno != EAGAIN)
			break;
		usleep(25000);
	}
	if (rc < 0) {
		xnud_err("bt", "bind(hci%d, HCI_CHANNEL_USER) failed: %s", dev_id, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void hci_release_user_channel(int *hci_fd, int dev_id, bool restore_up)
{
	if (*hci_fd >= 0) {
		close(*hci_fd);
		*hci_fd = -1;
	}
	if (restore_up && dev_id >= 0) {
		int ctrl = socket(AF_BLUETOOTH, SOCK_RAW | SOCK_CLOEXEC, BTPROTO_HCI);
		if (ctrl >= 0) {
			(void)ioctl(ctrl, HCIDEVUP, dev_id);
			close(ctrl);
		}
	}
}

struct guest_tx_ctx {
	struct xnud_bt *bt;
	int hci_fd;
	int chan_fd;
	uint16_t hw_mfr;
	const uint8_t *hw_bdaddr;
	bool *le_rand_addr_set;
	struct xnud_bt_conn_tracker *tracker;
	bool hci_dead;
	bool chan_dead;
};

/*
 * Check whether a standard HCI LE command selects a Random own address
 * (Own_Address_Type 0x01 or 0x03). Strict BT 5.x controllers (such as Intel)
 * reject LE_Set_Scan_Enable / LE_Set_Advertising_Enable with 0x12 (Invalid HCI
 * Command Parameters) if no LE_Set_Random_Address (0x2005) was sent since the
 * last HCI_Reset (0x0c03), whereas Broadcom firmware retains a default random
 * address across reset.
 */
bool xnud_bt_cmd_uses_random_own_addr(const uint8_t *pkt, size_t len)
{
	if (!pkt || len < 4 || pkt[0] != H4_CMD)
		return false;
	uint16_t oc = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
	uint8_t own_type = 0;
	switch (oc) {
	case 0x200b: /* LE_Set_Scan_Parameters: [9] = Own_Address_Type */
		if (len < 11)
			return false;
		own_type = pkt[9];
		break;
	case 0x2041: /* LE_Set_Extended_Scan_Parameters: [4] = Own_Address_Type */
		if (len < 7)
			return false;
		own_type = pkt[4];
		break;
	case 0x2006: /* LE_Set_Advertising_Parameters: [9] = Own_Address_Type */
		if (len < 19)
			return false;
		own_type = pkt[9];
		break;
	case 0x200d: /* LE_Create_Connection: [17] = Own_Address_Type */
		if (len < 29)
			return false;
		own_type = pkt[17];
		break;
	case 0x2043: /* LE_Extended_Create_Connection: [5] = Own_Address_Type */
		if (len < 10)
			return false;
		own_type = pkt[5];
		break;
	default:
		return false;
	}
	return own_type == 0x01 || own_type == 0x03;
}

/*
 * Inject a Bluetooth Core Spec compliant static random device address (top two
 * MSBs = 11, Vol 6 Part B §1.3.2.1) into the controller before forwarding a
 * random-address LE command, consuming only our own Command Complete (0x2005)
 * and forwarding any concurrent HCI events intact to the guest channel.
 */
static void hci_ensure_le_random_addr(struct guest_tx_ctx *ctx)
{
	uint8_t cmd[10];
	cmd[0] = H4_CMD;
	cmd[1] = 0x05;
	cmd[2] = 0x20; /* HCI_LE_Set_Random_Address (0x2005) */
	cmd[3] = 0x06;
	for (int i = 0; i < 6; i++)
		cmd[4 + i] = ctx->hw_bdaddr ? (uint8_t)(ctx->hw_bdaddr[i] ^ 0x5a) : (uint8_t)(0x11 + i);
	/* Static random address: two MSBs must be 11, remaining 46 bits neither all 0 nor all 1. */
	cmd[9] |= 0xc0;
	cmd[4] = (cmd[4] == 0x00 || cmd[4] == 0xff) ? 0x42 : cmd[4];

	ssize_t w = write(ctx->hci_fd, cmd, sizeof(cmd));
	if (w != (ssize_t)sizeof(cmd))
		return;

	uint64_t deadline = xnud_now_ms() + 500;
	uint8_t ev[H4_MAX_PKT];
	for (;;) {
		uint64_t now = xnud_now_ms();
		if (now >= deadline)
			break;
		struct pollfd pfd = { .fd = ctx->hci_fd, .events = POLLIN };
		int pr = poll(&pfd, 1, (int)(deadline - now));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pr == 0)
			break;
		ssize_t r = read(ctx->hci_fd, ev, sizeof(ev));
		if (r <= 0)
			break;
		if (r >= 7 && ev[0] == H4_EVT && ev[1] == 0x0e &&
		    ev[4] == 0x05 && ev[5] == 0x20) {
			if (ev[6] == 0x00 && ctx->le_rand_addr_set)
				*ctx->le_rand_addr_set = true;
			xnud_log("bt", "seeded LE static random address (status=0x%02x)", ev[6]);
			break;
		}
		/* Forward any unrelated concurrent HCI event to guest without loss. */
		xnud_bt_tracker_on_host_evt(ctx->tracker, ev, (size_t)r);
		if (!xnud_bt_filter_controller_evt(ctx->hw_mfr, ev, (size_t)r))
			continue;
		if (!write_all_chan(ctx->chan_fd, ctx->bt->wake[0], &ctx->bt->stop_flag, ev, (size_t)r)) {
			ctx->chan_dead = true;
			break;
		}
	}
}

static bool hci_write_err_is_fatal(int err)
{
	return err == ENODEV || err == ENETDOWN || err == EIO ||
	       err == ESHUTDOWN || err == EBADF || err == ENXIO ||
	       err == EPIPE || err == ERFKILL;
}

static void on_guest_h4_pkt(const uint8_t *pkt, size_t len, void *arg)
{
	struct guest_tx_ctx *ctx = (struct guest_tx_ctx *)arg;
	if (ctx->hci_dead || ctx->chan_dead)
		return;

	xnud_bt_tracker_on_guest_cmd(ctx->tracker, pkt, len);

	uint8_t reply[64];
	size_t rlen = sizeof(reply);
	if (xnud_bt_synth_vsc_reply(ctx->hw_mfr, pkt, len, reply, &rlen)) {
		uint16_t oc = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
		xnud_log("bt", "vsc 0x%04x (len=%zu, mfr=0x%04x) -> status=0x%02x",
			 oc, len - 4, ctx->hw_mfr, reply[6]);
		pthread_mutex_lock(&ctx->bt->mu);
		ctx->bt->vsc_intercepted++;
		pthread_mutex_unlock(&ctx->bt->mu);
		if (!write_all_chan(ctx->chan_fd, ctx->bt->wake[0], &ctx->bt->stop_flag, reply, rlen))
			ctx->chan_dead = true;
		return;
	}

	if (pkt[0] == H4_CMD && len >= 4 && ctx->le_rand_addr_set) {
		uint16_t oc = (uint16_t)pkt[1] | ((uint16_t)pkt[2] << 8);
		if (oc == 0x0c03) {
			*ctx->le_rand_addr_set = false;
		} else if (oc == 0x2005) {
			*ctx->le_rand_addr_set = true;
		} else if (!*ctx->le_rand_addr_set && xnud_bt_cmd_uses_random_own_addr(pkt, len)) {
			hci_ensure_le_random_addr(ctx);
			if (ctx->chan_dead)
				return;
		}
	}

	/* Forward complete H4 packet atomically to Linux HCI_CHANNEL_USER. */
	for (;;) {
		ssize_t w = write(ctx->hci_fd, pkt, len);
		if (w == (ssize_t)len) {
			pthread_mutex_lock(&ctx->bt->mu);
			ctx->bt->tx_pkts++;
			pthread_mutex_unlock(&ctx->bt->mu);
			return;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfd = { .fd = ctx->hci_fd, .events = POLLOUT };
			int pr = poll(&pfd, 1, 500);
			if (pr > 0 && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
				continue;
		}
		int err = errno;
		if (hci_write_err_is_fatal(err)) {
			xnud_err("bt", "HCI write failed (type=0x%02x len=%zu): %s",
				 pkt[0], len, strerror(err));
			ctx->hci_dead = true;
		} else {
			/* Packet-level rejection (e.g. EINVAL/EMSGSIZE/ENOBUFS) must not
			 * tear down hci_fd + chan_fd and freeze bluetoothd's bm3_uart loop. */
			xnud_log("bt", "dropping rejected H4 packet (type=0x%02x len=%zu): %s",
				 pkt[0], len, strerror(err));
		}
		return;
	}
}

static void *bt_thread(void *arg)
{
	struct xnud_bt *bt = (struct xnud_bt *)arg;
	uint8_t *h4_buf = malloc(H4_MAX_PKT);
	uint8_t *rx_buf = malloc(H4_MAX_PKT);
	if (!h4_buf || !rx_buf) {
		xnud_err("bt", "out of memory");
		free(h4_buf);
		free(rx_buf);
		return NULL;
	}

	struct xnud_bt_h4_parser parser;
	xnud_bt_h4_init(&parser, h4_buf, H4_MAX_PKT);
	struct xnud_bt_conn_tracker tracker;
	xnud_bt_tracker_init(&tracker);

	int hci_fd = -1;
	int hci_dev = -1;
	bool hci_was_up = false;
	int chan_fd = -1;
	uint16_t hw_mfr = BT_MFR_UNKNOWN;
	uint8_t hw_bdaddr[6] = { 0 };
	bool le_rand_addr_set = false;

	while (!__atomic_load_n(&bt->stop_flag, __ATOMIC_ACQUIRE)) {
		/* Step 1: Acquire a Linux HCI controller if none is currently claimed. */
		if (hci_fd < 0) {
			int dev_id = xnud_bt_find_hci_dev_path("/sys/class/bluetooth");
			if (dev_id >= 0) {
				hci_fd = hci_claim_user_channel(dev_id, &hci_was_up);
				if (hci_fd >= 0) {
					hci_dev = dev_id;
					uint8_t ver = 0, bd[6];
					hci_probe_controller(hci_fd, &hw_mfr, &ver, bd);
					memcpy(hw_bdaddr, bd, 6);
					le_rand_addr_set = false;
					pthread_mutex_lock(&bt->mu);
					bt->hci_dev = dev_id;
					bt->hci_open = true;
					bt->hw_mfr = hw_mfr;
					bt->hci_ver = ver;
					memcpy(bt->bdaddr, bd, 6);
					pthread_mutex_unlock(&bt->mu);
					xnud_log("bt", "claimed hci%d (mfr=0x%04x hci_ver=0x%02x bd=%02x:%02x:%02x:%02x:%02x:%02x)",
						 dev_id, hw_mfr, ver,
						 bd[5], bd[4], bd[3], bd[2], bd[1], bd[0]);
				}
			}
			if (hci_fd < 0) {
				/* Sleep until Bluetooth uevent or shutdown (zero idle polling). */
				struct pollfd pfd = { .fd = bt->wake[0], .events = POLLIN };
				(void)poll(&pfd, 1, -1);
				if (pfd.revents & POLLIN)
					drain_pipe(bt->wake[0]);
				continue;
			}
		}

		/* Step 2: Open /dev/xnu-chan2 once we own an HCI controller. */
		if (chan_fd < 0) {
			chan_fd = open(bt->chan_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (chan_fd < 0) {
				if (errno == ENOENT || errno == EBUSY) {
					struct pollfd pfd = { .fd = bt->wake[0], .events = POLLIN };
					(void)poll(&pfd, 1, 500);
					if (pfd.revents & POLLIN)
						drain_pipe(bt->wake[0]);
					continue;
				}
				xnud_err("bt", "open(%s) failed: %s", bt->chan_path, strerror(errno));
				break;
			}
			xnud_bt_h4_reset(&parser);
			pthread_mutex_lock(&bt->mu);
			bt->chan_open = true;
			bt->peer_active = false;
			pthread_mutex_unlock(&bt->mu);
			xnud_log("bt", "bridging hci%d <-> %s", hci_dev, bt->chan_path);
		}

		struct pollfd pfds[3] = {
			{ .fd = chan_fd,     .events = POLLIN },
			{ .fd = hci_fd,      .events = POLLIN },
			{ .fd = bt->wake[0], .events = POLLIN },
		};
		int pr = poll(pfds, 3, -1);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfds[2].revents & POLLIN)
			drain_pipe(bt->wake[0]);
		if (__atomic_load_n(&bt->stop_flag, __ATOMIC_ACQUIRE))
			break;

		bool chan_reopen = false;
		bool hci_lost = false;

		/* Guest (/dev/cu.BLTH) -> Host (HCI_CHANNEL_USER) */
		if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			uint8_t chunk[4096];
			struct guest_tx_ctx gctx = {
				.bt = bt,
				.hci_fd = hci_fd,
				.chan_fd = chan_fd,
				.hw_mfr = hw_mfr,
				.hw_bdaddr = hw_bdaddr,
				.le_rand_addr_set = &le_rand_addr_set,
				.tracker = &tracker,
				.hci_dead = false,
				.chan_dead = false,
			};
			for (;;) {
				ssize_t r = read(chan_fd, chunk, sizeof(chunk));
				if (r > 0) {
					pthread_mutex_lock(&bt->mu);
					bt->peer_active = true;
					pthread_mutex_unlock(&bt->mu);
					xnud_bt_h4_feed(&parser, chunk, (size_t)r, on_guest_h4_pkt, &gctx);
					if (gctx.hci_dead) {
						hci_lost = true;
						break;
					}
					if (gctx.chan_dead) {
						chan_reopen = true;
						break;
					}
				} else if (r == 0) {
					chan_reopen = true;
					break;
				} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
					break;
				} else if (errno == EINTR) {
					continue;
				} else {
					chan_reopen = true;
					break;
				}
			}
			if (pfds[0].revents & (POLLERR | POLLNVAL))
				chan_reopen = true;
		}

		/* Host (HCI_CHANNEL_USER) -> Guest (/dev/cu.BLTH) */
		if (!hci_lost && !chan_reopen && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
			for (;;) {
				ssize_t r = read(hci_fd, rx_buf, H4_MAX_PKT);
				if (r > 0) {
					if (r >= 15 && rx_buf[0] == H4_EVT && rx_buf[1] == 0x0e &&
					    rx_buf[4] == 0x01 && rx_buf[5] == 0x10 && rx_buf[6] == 0x00) {
						hw_mfr = (uint16_t)rx_buf[11] | ((uint16_t)rx_buf[12] << 8);
					}
					xnud_bt_tracker_on_host_evt(&tracker, rx_buf, (size_t)r);
					if (!xnud_bt_filter_controller_evt(hw_mfr, rx_buf, (size_t)r))
						continue;
					if (!write_all_chan(chan_fd, bt->wake[0], &bt->stop_flag, rx_buf, (size_t)r)) {
						chan_reopen = true;
						break;
					}
					pthread_mutex_lock(&bt->mu);
					bt->rx_pkts++;
					pthread_mutex_unlock(&bt->mu);
				} else if (r == 0) {
					hci_lost = true;
					break;
				} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
					break;
				} else if (errno == EINTR) {
					continue;
				} else {
					xnud_err("bt", "HCI read failed on hci%d: %s", hci_dev, strerror(errno));
					hci_lost = true;
					break;
				}
			}
			if (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL))
				hci_lost = true;
		}

		if (hci_lost) {
			bool was_active;
			pthread_mutex_lock(&bt->mu);
			was_active = bt->peer_active;
			pthread_mutex_unlock(&bt->mu);

			xnud_log("bt", "hci%d disconnected", hci_dev);
			hci_release_user_channel(&hci_fd, hci_dev, false);
			hci_dev = -1;
			hw_mfr = BT_MFR_UNKNOWN;
			if (chan_fd >= 0) {
				if (was_active) {
					uint8_t td[XNUD_BT_MAX_TRACKED_CONNS * 7 + 8];
					size_t td_len = xnud_bt_tracker_build_teardown(&tracker, td, sizeof(td));
					if (td_len > 0)
						(void)write_all_chan(chan_fd, bt->wake[0], &bt->stop_flag, td, td_len);
				}
				close(chan_fd);
				chan_fd = -1;
			}
			xnud_bt_tracker_init(&tracker);
			xnud_bt_h4_reset(&parser);
			pthread_mutex_lock(&bt->mu);
			bt->hci_dev = -1;
			bt->hci_open = false;
			bt->chan_open = false;
			bt->peer_active = false;
			pthread_mutex_unlock(&bt->mu);
		} else if (chan_reopen) {
			close(chan_fd);
			chan_fd = -1;
			xnud_bt_tracker_init(&tracker);
			xnud_bt_h4_reset(&parser);
			pthread_mutex_lock(&bt->mu);
			bt->chan_open = false;
			bt->peer_active = false;
			pthread_mutex_unlock(&bt->mu);
			/* Reset radio cleanly before next bluetoothd session. */
			if (hci_fd >= 0) {
				static const uint8_t cmd_reset[4] = { H4_CMD, 0x03, 0x0c, 0x00 };
				uint8_t dummy[64];
				(void)hci_sync_cmd(hci_fd, cmd_reset, sizeof(cmd_reset),
						   dummy, sizeof(dummy), 1000);
			}
		}
	}

	if (chan_fd >= 0)
		close(chan_fd);
	hci_release_user_channel(&hci_fd, hci_dev, hci_was_up);

	pthread_mutex_lock(&bt->mu);
	bt->hci_open = false;
	bt->chan_open = false;
	bt->peer_active = false;
	pthread_mutex_unlock(&bt->mu);

	free(h4_buf);
	free(rx_buf);
	return NULL;
}

struct xnud_bt *xnud_bt_start(const struct xnud_config *cfg)
{
	const char *path = (cfg && cfg->bt_chan_path) ? cfg->bt_chan_path : DEFAULT_BT_CHAN_DEV;
	if (!path[0] || strcmp(path, "none") == 0)
		return NULL;

	struct xnud_bt *bt = calloc(1, sizeof(*bt));
	if (!bt)
		return NULL;
	snprintf(bt->chan_path, sizeof(bt->chan_path), "%s", path);
	bt->hci_dev = -1;
	bt->hw_mfr = BT_MFR_UNKNOWN;
	bt->wake[0] = bt->wake[1] = -1;
	pthread_mutex_init(&bt->mu, NULL);

	if (pipe2(bt->wake, O_NONBLOCK | O_CLOEXEC) < 0) {
		xnud_bt_stop(bt);
		return NULL;
	}
	if (pthread_create(&bt->tid, NULL, bt_thread, bt) != 0) {
		xnud_bt_stop(bt);
		return NULL;
	}
	bt->started = true;
	return bt;
}

void xnud_bt_stop(struct xnud_bt *bt)
{
	if (!bt)
		return;
	__atomic_store_n(&bt->stop_flag, 1, __ATOMIC_RELEASE);
	wake_worker(bt);
	if (bt->started) {
		pthread_join(bt->tid, NULL);
		bt->started = false;
	}
	if (bt->wake[0] >= 0) close(bt->wake[0]);
	if (bt->wake[1] >= 0) close(bt->wake[1]);
	pthread_mutex_destroy(&bt->mu);
	free(bt);
}

void xnud_bt_on_uevent(struct xnud_bt *bt, const struct xnud_uevent *ev)
{
	if (!bt || !ev)
		return;
	if (strcmp(ev->subsystem, "bluetooth") == 0 || strcmp(ev->subsystem, "rfkill") == 0)
		wake_worker(bt);
}

void xnud_bt_notify_guest_ready(struct xnud_bt *bt)
{
	wake_worker(bt);
}

void xnud_bt_format_status(const struct xnud_bt *bt, char *buf, size_t cap)
{
	if (!bt) {
		snprintf(buf, cap, "disabled");
		return;
	}
	struct xnud_bt *m = (struct xnud_bt *)bt;
	pthread_mutex_lock(&m->mu);
	if (m->hci_open) {
		snprintf(buf, cap,
			 "hci=hci%d mfr=0x%04x bd=%02x:%02x:%02x:%02x:%02x:%02x chan=%s open=%d active=%d tx=%llu rx=%llu vsc=%llu",
			 m->hci_dev, m->hw_mfr,
			 m->bdaddr[5], m->bdaddr[4], m->bdaddr[3],
			 m->bdaddr[2], m->bdaddr[1], m->bdaddr[0],
			 m->chan_path,
			 m->chan_open ? 1 : 0,
			 m->peer_active ? 1 : 0,
			 (unsigned long long)m->tx_pkts,
			 (unsigned long long)m->rx_pkts,
			 (unsigned long long)m->vsc_intercepted);
	} else {
		snprintf(buf, cap, "none (waiting for bluetooth adapter)");
	}
	pthread_mutex_unlock(&m->mu);
}

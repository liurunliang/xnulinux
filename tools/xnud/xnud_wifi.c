// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_wifi.c: Native macOS Wi-Fi bridge (XnuWifi.kext <-> host Linux Wi-Fi)
 * over FKI byte channel 3 (/dev/xnu-chan3).
 *
 * Translates XnuWifi.kext binary control/data frames into host Linux Wi-Fi
 * operations (NetworkManager nmcli via fork/execvp, zero shell injection) and
 * bridges L2 Ethernet frames between macOS Skywalk en1 and a dedicated Linux
 * TAP interface (xnu-wifi0, 192.168.78.1/24 + NAT + dnsmasq) so macOS System
 * Settings -> Wi-Fi obtains a real DHCP lease and full internet connectivity.
 *
 * Runs on a dedicated zero-polling poll() worker thread so slow scans or
 * associations never stall xnud's DRM/input epoll loop.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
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
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xnud.h"

#define DEFAULT_WIFI_CHAN_DEV "/dev/xnu-chan3"
#define WIFI_TAP_NAME         "xnu-wifi0"
#define WIFI_DNSMASQ_PIDFILE  "/run/dnsmasq-xnu-wifi0.pid"
#define WIFI_MAX_PAYLOAD      2048
#define WIFI_MAX_SCAN_APS     64
#define WIFI_PARSE_BUF_CAP    32768U
#define WIFI_TAP_COALESCE_MAX 16U
#define WIFI_TAP_FRAME_MAX    1518U

/* Binary wire protocol types matching XnuWifi.kext on FKI byte channel 3 */
#define WIFI_MSG_INIT_REQ     0x0001
#define WIFI_MSG_SET_POWER    0x0002
#define WIFI_MSG_SCAN_REQ     0x0003
#define WIFI_MSG_JOIN_REQ     0x0004
#define WIFI_MSG_LEAVE_REQ    0x0005
#define WIFI_MSG_ETH_TX       0x0006

#define WIFI_MSG_INIT_RSP     0x0081
#define WIFI_MSG_POWER_RSP    0x0082
#define WIFI_MSG_SCAN_AP      0x0083
#define WIFI_MSG_SCAN_DONE    0x0084
#define WIFI_MSG_JOIN_RSP     0x0085
#define WIFI_MSG_LINK_IND     0x0086
#define WIFI_MSG_ETH_RX       0x0087

#define WIFI_SEC_SECURED      0x01
#define WIFI_SEC_HAS_PMK      0x02
#define WIFI_SEC_WPA3         0x04
#define WIFI_SEC_WPA3_ONLY    0x08

struct __attribute__((packed)) wifi_wire_hdr {
	uint16_t type;
	uint16_t len;
};

struct __attribute__((packed)) wifi_wire_join_req {
	uint8_t  ssid_len;
	uint8_t  sec_flags;
	uint8_t  key_len;
	uint8_t  reserved;
	uint8_t  bssid[6];
	uint16_t channel;
	uint8_t  ssid[32];
	uint8_t  key[64];
};

struct __attribute__((packed)) wifi_wire_init_rsp {
	uint8_t  mac[6];
	uint8_t  power;
	uint8_t  connected;
	char     cc[2];
	uint8_t  ssid_len;
	uint8_t  sec_flags;
	uint8_t  bssid[6];
	uint16_t channel;
	int16_t  rssi;
	uint16_t rate_mbps;
	uint8_t  ssid[32];
};

struct __attribute__((packed)) wifi_wire_scan_ap {
	uint8_t  bssid[6];
	uint8_t  ssid_len;
	uint8_t  sec_flags;
	uint16_t channel;
	int16_t  rssi;
	uint16_t rate_mbps;
	uint8_t  reserved[2];
	uint8_t  ssid[32];
};

struct __attribute__((packed)) wifi_wire_join_rsp {
	uint32_t status;
	uint8_t  bssid[6];
	uint8_t  ssid_len;
	uint8_t  sec_flags;
	uint16_t channel;
	int16_t  rssi;
	uint16_t rate_mbps;
	uint8_t  reserved[2];
	uint8_t  ssid[32];
};

struct __attribute__((packed)) wifi_wire_link_ind {
	uint8_t  up;
	uint8_t  ssid_len;
	uint8_t  sec_flags;
	uint8_t  reserved;
	uint8_t  bssid[6];
	uint16_t channel;
	int16_t  rssi;
	uint16_t rate_mbps;
	uint8_t  ssid[32];
};

struct xnud_wifi {
	char chan_path[256];
	pthread_t tid;
	bool started;
	int stop_flag;
	int force_sync;
	int wake[2];
	pid_t dnsmasq_pid;

	pthread_mutex_t mu;
	char wifi_dev[64];
	uint8_t mac[6];
	bool chan_open;
	bool peer_active;
	bool tap_open;
	bool power;
	bool connected;
	char cur_ssid[33];
	uint8_t cur_bssid[6];
	uint16_t cur_channel;
	int16_t cur_rssi;
	uint64_t scan_count;
	uint64_t tx_frames;
	uint64_t rx_frames;

	struct xnud_wifi_ap cached_aps[WIFI_MAX_SCAN_APS];
	size_t cached_ap_count;
	uint64_t last_scan_ms;
	uint64_t last_join_ms;
};

static void drain_pipe(int fd)
{
	uint8_t buf[64];
	while (read(fd, buf, sizeof(buf)) > 0)
		;
}

static void wake_worker(struct xnud_wifi *wf)
{
	if (!wf || wf->wake[1] < 0)
		return;
	uint8_t b = 1;
	ssize_t w = write(wf->wake[1], &b, 1);
	(void)w;
}

/* ---- Pure / testable framing & parsing helpers ---- */

void xnud_wifi_frame_init(struct xnud_wifi_frame_parser *p, uint8_t *buf, size_t cap)
{
	if (!p)
		return;
	p->buf = buf;
	p->cap = cap;
	p->len = 0;
}

void xnud_wifi_frame_reset(struct xnud_wifi_frame_parser *p)
{
	if (!p)
		return;
	p->len = 0;
}

size_t xnud_wifi_frame_feed(struct xnud_wifi_frame_parser *p, const uint8_t *data, size_t len,
			    xnud_wifi_frame_cb cb, void *ctx)
{
	if (!p || !p->buf || p->cap < sizeof(struct wifi_wire_hdr) || !data || len == 0)
		return 0;

	size_t emitted = 0;
	size_t off = 0;
	while (off < len) {
		size_t room = p->cap - p->len;
		if (room == 0) {
			p->len = 0;
			room = p->cap;
		}
		size_t take = (len - off < room) ? (len - off) : room;
		memcpy(p->buf + p->len, data + off, take);
		p->len += take;
		off += take;

		size_t pos = 0;
		while (p->len - pos >= sizeof(struct wifi_wire_hdr)) {
			struct wifi_wire_hdr hdr;
			memcpy(&hdr, p->buf + pos, sizeof(hdr));
			size_t total = sizeof(hdr) + hdr.len;
			if (hdr.len > WIFI_MAX_PAYLOAD || total > p->cap) {
				pos = p->len;
				break;
			}
			if (p->len - pos < total)
				break;
			if (cb)
				cb(hdr.type, p->buf + pos + sizeof(hdr), hdr.len, ctx);
			emitted++;
			pos += total;
		}
		if (pos > 0) {
			size_t rem = p->len - pos;
			if (rem > 0)
				memmove(p->buf, p->buf + pos, rem);
			p->len = rem;
		}
	}
	return emitted;
}

static bool parse_mac_str(const char *s, uint8_t out[6])
{
	if (!s || !out)
		return false;
	unsigned int b[6];
	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x",
		   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6)
		return false;
	for (int i = 0; i < 6; i++)
		out[i] = (uint8_t)b[i];
	return true;
}

static bool mac_is_zero(const uint8_t mac[6])
{
	return (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) == 0;
}

static void synth_bssid_for_ssid(const char *ssid, uint8_t out[6])
{
	uint64_t h = 1469598103934665603ULL;
	for (const unsigned char *p = (const unsigned char *)ssid; *p; p++) {
		h ^= *p;
		h *= 1099511628211ULL;
	}
	out[0] = (uint8_t)((h & 0xfeU) | 0x02U); /* locally administered unicast */
	out[1] = (uint8_t)((h >> 8) & 0xffU);
	out[2] = (uint8_t)((h >> 16) & 0xffU);
	out[3] = (uint8_t)((h >> 24) & 0xffU);
	out[4] = (uint8_t)((h >> 32) & 0xffU);
	out[5] = (uint8_t)((h >> 40) & 0xffU);
}

int xnud_wifi_signal_to_rssi(int signal_pct)
{
	if (signal_pct < 0)
		signal_pct = 0;
	if (signal_pct > 100)
		signal_pct = 100;
	return -95 + (signal_pct * 60) / 100;
}

void xnud_wifi_encode_pmk_hex(const uint8_t pmk[32], char hex_out[65])
{
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < 32; i++) {
		hex_out[i * 2]     = hex[(pmk[i] >> 4) & 0x0f];
		hex_out[i * 2 + 1] = hex[pmk[i] & 0x0f];
	}
	hex_out[64] = '\0';
}

/* Split an nmcli -t line (where literal ':' and '\' are backslash-escaped). */
static size_t split_nmcli_fields(const char *line, char fields[][128], size_t max_fields)
{
	size_t nf = 0;
	const char *p = line;
	while (nf < max_fields) {
		size_t out_len = 0;
		while (*p && *p != '\n' && *p != '\r') {
			if (*p == '\\' && p[1] && p[1] != '\n' && p[1] != '\r') {
				if (out_len + 1 < 128)
					fields[nf][out_len++] = p[1];
				p += 2;
				continue;
			}
			if (*p == ':') {
				p++;
				break;
			}
			if (out_len + 1 < 128)
				fields[nf][out_len++] = *p;
			p++;
		}
		fields[nf][out_len] = '\0';
		nf++;
		if (!*p || *p == '\n' || *p == '\r')
			break;
	}
	return nf;
}

size_t xnud_wifi_parse_nmcli_scan(const char *text, struct xnud_wifi_ap *out, size_t max_out)
{
	if (!text || !out || max_out == 0)
		return 0;

	size_t count = 0;
	const char *p = text;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t llen = nl ? (size_t)(nl - p) : strlen(p);
		if (llen > 0 && llen < 512) {
			char line[512];
			memcpy(line, p, llen);
			line[llen] = '\0';

			char f[6][128];
			memset(f, 0, sizeof(f));
			size_t nf = split_nmcli_fields(line, f, 6);
			if (nf >= 5) {
				/* IN-USE : BSSID : SSID : CHAN : SIGNAL : SECURITY */
				const char *in_use_s = f[0];
				const char *bssid_s  = f[1];
				const char *ssid_s   = f[2];
				const char *chan_s   = f[3];
				const char *sig_s    = f[4];
				const char *sec_s    = (nf >= 6) ? f[5] : "";

				if (ssid_s[0] != '\0') {
					bool conn = (strchr(in_use_s, '*') != NULL);
					uint8_t bssid[6] = { 0 };
					if (!parse_mac_str(bssid_s, bssid) || mac_is_zero(bssid))
						synth_bssid_for_ssid(ssid_s, bssid);

					int ch = atoi(chan_s);
					if (ch <= 0 || ch > 200)
						ch = 36;
					int sig = atoi(sig_s);
					int rssi = xnud_wifi_signal_to_rssi(sig);
					uint8_t sec_flags = 0;
					if (sec_s[0] != '\0' && strcmp(sec_s, "--") != 0) {
						sec_flags |= WIFI_SEC_SECURED;
						if (strstr(sec_s, "WPA3") != NULL) {
							sec_flags |= WIFI_SEC_WPA3;
							if (strstr(sec_s, "WPA2") == NULL &&
							    strstr(sec_s, "WPA1") == NULL)
								sec_flags |= WIFI_SEC_WPA3_ONLY;
						}
					}

					/* Deduplicate by SSID: keep connected AP, else strongest RSSI. */
					ssize_t dup = -1;
					for (size_t i = 0; i < count; i++) {
						if (strcmp(out[i].ssid, ssid_s) == 0) {
							dup = (ssize_t)i;
							break;
						}
					}
					if (dup >= 0) {
						bool replace = false;
						if (conn && !out[dup].connected)
							replace = true;
						else if (conn == out[dup].connected && rssi > out[dup].rssi)
							replace = true;
						if (replace) {
							memcpy(out[dup].bssid, bssid, 6);
							out[dup].channel = (uint16_t)ch;
							out[dup].rssi = (int16_t)rssi;
							out[dup].rate_mbps = (ch > 14) ? 433 : 144;
							out[dup].sec_flags = sec_flags;
							out[dup].connected = conn;
						}
					} else if (count < max_out) {
						struct xnud_wifi_ap *ap = &out[count++];
						memset(ap, 0, sizeof(*ap));
						snprintf(ap->ssid, sizeof(ap->ssid), "%.32s", ssid_s);
						memcpy(ap->bssid, bssid, 6);
						ap->channel = (uint16_t)ch;
						ap->rssi = (int16_t)rssi;
						ap->rate_mbps = (ch > 14) ? 433 : 144;
						ap->sec_flags = sec_flags;
						ap->connected = conn;
					}
				}
			}
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return count;
}

static bool read_small_sysfs_file(const char *path, char *buf, size_t cap)
{
	if (!path || !buf || cap == 0)
		return false;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t r = read(fd, buf, cap - 1);
	close(fd);
	if (r <= 0) {
		buf[0] = '\0';
		return false;
	}
	buf[r] = '\0';
	while (r > 0 && (buf[r - 1] == '\n' || buf[r - 1] == '\r' ||
			 buf[r - 1] == ' ' || buf[r - 1] == '\t'))
		buf[--r] = '\0';
	return true;
}

static bool netdev_is_wireless(const char *sys_net_dir, const char *name)
{
	if (!name || !name[0] || name[0] == '.' || strcmp(name, "lo") == 0)
		return false;
	char wpath[512], ppath[512];
	struct stat st;
	snprintf(wpath, sizeof(wpath), "%s/%s/wireless", sys_net_dir, name);
	snprintf(ppath, sizeof(ppath), "%s/%s/phy80211", sys_net_dir, name);
	return (stat(wpath, &st) == 0 || stat(ppath, &st) == 0);
}

static bool netdev_has_carrier(const char *sys_net_dir, const char *name)
{
	char path[512], op[32] = "", car[16] = "";
	snprintf(path, sizeof(path), "%s/%s/operstate", sys_net_dir, name);
	bool have_op = read_small_sysfs_file(path, op, sizeof(op));
	snprintf(path, sizeof(path), "%s/%s/carrier", sys_net_dir, name);
	bool have_car = read_small_sysfs_file(path, car, sizeof(car));

	if (have_car && car[0] != '1')
		return false;
	if (have_op)
		return strcmp(op, "up") == 0 || strcmp(op, "dormant") == 0;
	return have_car && car[0] == '1';
}

static bool find_wireless_dev_ranked(const char *sys_net_dir, bool require_carrier,
				     char *out_name, size_t out_cap)
{
	if (out_name && out_cap > 0)
		out_name[0] = '\0';
	if (!sys_net_dir || !sys_net_dir[0])
		return false;
	DIR *d = opendir(sys_net_dir);
	if (!d)
		return false;

	char best[64] = "";
	bool best_up = false;
	bool best_wl = false;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (!netdev_is_wireless(sys_net_dir, de->d_name))
			continue;
		bool cand_up = netdev_has_carrier(sys_net_dir, de->d_name);
		if (require_carrier && !cand_up)
			continue;
		bool cand_wl = (strncmp(de->d_name, "wl", 2) == 0);
		if (best[0] == '\0' ||
		    (cand_up && !best_up) ||
		    (cand_up == best_up && cand_wl && !best_wl) ||
		    (cand_up == best_up && cand_wl == best_wl && strcmp(de->d_name, best) < 0)) {
			snprintf(best, sizeof(best), "%.63s", de->d_name);
			best_up = cand_up;
			best_wl = cand_wl;
		}
	}
	closedir(d);

	if (best[0] == '\0')
		return false;
	if (out_name && out_cap > 0)
		snprintf(out_name, out_cap, "%s", best);
	return true;
}

bool xnud_wifi_find_dev_path(const char *sys_net_dir, char *dev_out, size_t dev_cap, uint8_t mac_out[6])
{
	if (!sys_net_dir || !dev_out || dev_cap == 0)
		return false;
	dev_out[0] = '\0';
	if (mac_out)
		memset(mac_out, 0, 6);

	if (!find_wireless_dev_ranked(sys_net_dir, false, dev_out, dev_cap))
		return false;

	if (mac_out) {
		char apath[512];
		snprintf(apath, sizeof(apath), "%s/%s/address", sys_net_dir, dev_out);
		int fd = open(apath, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			char abuf[32];
			ssize_t r = read(fd, abuf, sizeof(abuf) - 1);
			close(fd);
			if (r > 0) {
				abuf[r] = '\0';
				(void)parse_mac_str(abuf, mac_out);
			}
		}
	}
	return true;
}

bool xnud_wifi_has_active_carrier_path(const char *sys_net_dir, char *active_dev, size_t dev_cap)
{
	return find_wireless_dev_ranked(sys_net_dir, true, active_dev, dev_cap);
}

bool xnud_wifi_rfkill_unblocked_path(const char *sys_rfkill_dir)
{
	if (!sys_rfkill_dir || !sys_rfkill_dir[0])
		return true;
	DIR *d = opendir(sys_rfkill_dir);
	if (!d)
		return true;

	size_t wlan_seen = 0;
	bool any_unblocked = false;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		char path[512], rtype[32] = "", rstate[16] = "";
		snprintf(path, sizeof(path), "%s/%s/type", sys_rfkill_dir, de->d_name);
		if (!read_small_sysfs_file(path, rtype, sizeof(rtype)) ||
		    strcmp(rtype, "wlan") != 0)
			continue;
		wlan_seen++;
		snprintf(path, sizeof(path), "%s/%s/state", sys_rfkill_dir, de->d_name);
		if (read_small_sysfs_file(path, rstate, sizeof(rstate)) && rstate[0] == '1')
			any_unblocked = true;
	}
	closedir(d);
	return (wlan_seen == 0) ? true : any_unblocked;
}

bool xnud_wifi_parse_nmcli_dev_status(const char *text,
				      char *active_dev, size_t dev_cap,
				      char *active_conn, size_t conn_cap,
				      char active_wifi_devs[][64], size_t *active_wifi_count,
				      size_t max_devs, size_t *total_wifi_devs)
{
	if (active_dev && dev_cap > 0)
		active_dev[0] = '\0';
	if (active_conn && conn_cap > 0)
		active_conn[0] = '\0';
	if (active_wifi_count)
		*active_wifi_count = 0;
	if (total_wifi_devs)
		*total_wifi_devs = 0;
	if (!text)
		return false;

	bool any_connected = false;
	size_t n_active = 0;
	size_t n_total = 0;
	const char *p = text;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t llen = nl ? (size_t)(nl - p) : strlen(p);
		if (llen > 0 && llen < 512) {
			char line[512];
			memcpy(line, p, llen);
			line[llen] = '\0';

			char f[4][128];
			memset(f, 0, sizeof(f));
			size_t nf = split_nmcli_fields(line, f, 4);
			if (nf >= 3 && f[0][0] != '\0' && strcmp(f[1], "wifi") == 0) {
				n_total++;
				const char *dev = f[0];
				const char *state = f[2];
				const char *conn = (nf >= 4) ? f[3] : "";

				bool is_inactive = (state[0] == '\0' ||
						    strncmp(state, "disconnected", 12) == 0 ||
						    strncmp(state, "unavailable", 11) == 0 ||
						    strncmp(state, "unmanaged", 9) == 0);
				if (!is_inactive && active_wifi_devs && n_active < max_devs) {
					bool dup = false;
					for (size_t i = 0; i < n_active; i++) {
						if (strcmp(active_wifi_devs[i], dev) == 0) {
							dup = true;
							break;
						}
					}
					if (!dup) {
						snprintf(active_wifi_devs[n_active], 64, "%s", dev);
						n_active++;
					}
				}

				if (strcmp(state, "connected") == 0 ||
				    strncmp(state, "connected ", 10) == 0) {
					if (!any_connected) {
						if (active_dev && dev_cap > 0)
							snprintf(active_dev, dev_cap, "%s", dev);
						if (active_conn && conn_cap > 0)
							snprintf(active_conn, conn_cap, "%s", conn);
					}
					any_connected = true;
				}
			}
		}
		if (!nl)
			break;
		p = nl + 1;
	}

	if (active_wifi_count)
		*active_wifi_count = n_active;
	if (total_wifi_devs)
		*total_wifi_devs = n_total;
	return any_connected;
}

/* ---- Safe subprocess runner (fork/execvp, zero shell) ---- */

static int run_cmd_capture_ex(char *const argv[], char *out, size_t out_cap,
			      int timeout_ms, bool merge_stderr)
{
	if (out && out_cap > 0)
		out[0] = '\0';

	int pfd[2] = { -1, -1 };
	if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) < 0)
		return -1;

	pid_t pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		return -1;
	}
	if (pid == 0) {
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, NULL);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			if (!merge_stderr)
				dup2(devnull, STDERR_FILENO);
			if (devnull > 2)
				close(devnull);
		}
		dup2(pfd[1], STDOUT_FILENO);
		if (merge_stderr)
			dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pfd[1]);

	size_t off = 0;
	uint64_t deadline = xnud_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 5000);
	bool eof = false;
	while (!eof) {
		uint64_t now = xnud_now_ms();
		if (now >= deadline) {
			kill(pid, SIGKILL);
			break;
		}
		struct pollfd fds = { .fd = pfd[0], .events = POLLIN };
		int pr = poll(&fds, 1, (int)(deadline - now));
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pr == 0) {
			kill(pid, SIGKILL);
			break;
		}
		for (;;) {
			char tmp[512];
			ssize_t r = read(pfd[0], tmp, sizeof(tmp));
			if (r > 0) {
				if (out && out_cap > 1 && off < out_cap - 1) {
					size_t copy = (size_t)r;
					if (copy > out_cap - 1 - off)
						copy = out_cap - 1 - off;
					memcpy(out + off, tmp, copy);
					off += copy;
					out[off] = '\0';
				}
			} else if (r == 0) {
				eof = true;
				break;
			} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
				break;
			} else {
				eof = true;
				break;
			}
		}
	}
	close(pfd[0]);

	int status = -1;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -1;
}

static int run_cmd_capture(char *const argv[], char *out, size_t out_cap, int timeout_ms)
{
	return run_cmd_capture_ex(argv, out, out_cap, timeout_ms, false);
}

static void run_cmd_quiet(char *const argv[], int timeout_ms)
{
	(void)run_cmd_capture(argv, NULL, 0, timeout_ms);
}

/* ---- Host TAP xnu-wifi0 + NAT + dnsmasq for macOS en1 L2/L3 connectivity ---- */

static void terminate_pid_wait(pid_t pid)
{
	if (pid <= 1 || pid == getpid())
		return;
	if (kill(pid, SIGTERM) != 0)
		return;
	for (int i = 0; i < 10; i++) {
		if (kill(pid, 0) != 0 && errno == ESRCH)
			return;
		usleep(25000);
	}
	(void)kill(pid, SIGKILL);
	for (int i = 0; i < 10; i++) {
		if (kill(pid, 0) != 0 && errno == ESRCH)
			return;
		usleep(10000);
	}
}

static void kill_orphaned_wifi_dnsmasq(void)
{
	DIR *dir = opendir("/proc");
	if (!dir)
		return;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (!isdigit((unsigned char)de->d_name[0]))
			continue;
		char *end = NULL;
		long pid = strtol(de->d_name, &end, 10);
		if (!end || *end != '\0' || pid <= 1 || (pid_t)pid == getpid())
			continue;
		char path[64];
		snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		char buf[512];
		ssize_t r = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (r <= 0)
			continue;
		buf[r] = '\0';
		bool has_dnsmasq = false, has_iface = false;
		size_t pos = 0;
		while (pos < (size_t)r) {
			size_t len = strnlen(buf + pos, (size_t)r - pos);
			const char *arg = buf + pos;
			if (pos == 0) {
				const char *base = strrchr(arg, '/');
				base = base ? base + 1 : arg;
				if (strcmp(base, "dnsmasq") == 0)
					has_dnsmasq = true;
			} else if (strcmp(arg, "--interface=" WIFI_TAP_NAME) == 0) {
				has_iface = true;
			}
			pos += len + 1;
		}
		if (has_dnsmasq && has_iface)
			terminate_pid_wait((pid_t)pid);
	}
	closedir(dir);
}

static void stop_wifi_dnsmasq(struct xnud_wifi *wf)
{
	if (wf && wf->dnsmasq_pid > 1) {
		(void)kill(wf->dnsmasq_pid, SIGTERM);
		for (int i = 0; i < 40; i++) {
			int st = 0;
			pid_t r = waitpid(wf->dnsmasq_pid, &st, WNOHANG);
			if (r == wf->dnsmasq_pid || (r < 0 && errno == ECHILD))
				break;
			usleep(25000);
		}
		if (kill(wf->dnsmasq_pid, 0) == 0) {
			(void)kill(wf->dnsmasq_pid, SIGKILL);
			(void)waitpid(wf->dnsmasq_pid, NULL, 0);
		}
		wf->dnsmasq_pid = 0;
	}
	/* Also clean up any stale dnsmasq left over from a prior abnormal exit. */
	int fd = open(WIFI_DNSMASQ_PIDFILE, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		char buf[32];
		ssize_t r = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (r > 0) {
			buf[r] = '\0';
			long pid = strtol(buf, NULL, 10);
			if (pid > 1)
				terminate_pid_wait((pid_t)pid);
		}
		unlink(WIFI_DNSMASQ_PIDFILE);
	}
	kill_orphaned_wifi_dnsmasq();
}

static void refresh_tap_nat_uplink(void)
{
	/* Masquerade any non-TAP egress so guest traffic routes through whichever
	 * host uplink (Wi-Fi or Ethernet) holds the active route. */
	char *chk_any[] = {
		"iptables", "-t", "nat", "-C", "POSTROUTING",
		"-s", "192.168.78.0/24", "!", "-o", WIFI_TAP_NAME, "-j", "MASQUERADE", NULL
	};
	if (run_cmd_capture(chk_any, NULL, 0, 2000) != 0) {
		char *add_any[] = {
			"iptables", "-t", "nat", "-A", "POSTROUTING",
			"-s", "192.168.78.0/24", "!", "-o", WIFI_TAP_NAME, "-j", "MASQUERADE", NULL
		};
		run_cmd_quiet(add_any, 2000);
	}
}

static int setup_wifi_tap(struct xnud_wifi *wf)
{
	int fd = open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0)
		return -1;

	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
	snprintf(ifr.ifr_name, IFNAMSIZ, "%s", WIFI_TAP_NAME);
	if (ioctl(fd, TUNSETIFF, &ifr) < 0) {
		close(fd);
		return -1;
	}

	char *ip_addr[] = { "ip", "addr", "replace", "192.168.78.1/24", "dev", WIFI_TAP_NAME, NULL };
	char *ip_up[]   = { "ip", "link", "set", WIFI_TAP_NAME, "up", NULL };
	run_cmd_quiet(ip_addr, 2000);
	run_cmd_quiet(ip_up, 2000);

	int ffd = open("/proc/sys/net/ipv4/ip_forward", O_WRONLY | O_CLOEXEC);
	if (ffd >= 0) {
		ssize_t w = write(ffd, "1\n", 2);
		(void)w;
		close(ffd);
	}

	refresh_tap_nat_uplink();

	char *chk_fwd1[] = { "iptables", "-C", "FORWARD", "-i", WIFI_TAP_NAME, "-j", "ACCEPT", NULL };
	if (run_cmd_capture(chk_fwd1, NULL, 0, 2000) != 0) {
		char *add_fwd1[] = { "iptables", "-I", "FORWARD", "-i", WIFI_TAP_NAME, "-j", "ACCEPT", NULL };
		run_cmd_quiet(add_fwd1, 2000);
	}
	char *chk_fwd2[] = {
		"iptables", "-C", "FORWARD", "-o", WIFI_TAP_NAME,
		"-m", "state", "--state", "RELATED,ESTABLISHED", "-j", "ACCEPT", NULL
	};
	if (run_cmd_capture(chk_fwd2, NULL, 0, 2000) != 0) {
		char *add_fwd2[] = {
			"iptables", "-I", "FORWARD", "-o", WIFI_TAP_NAME,
			"-m", "state", "--state", "RELATED,ESTABLISHED", "-j", "ACCEPT", NULL
		};
		run_cmd_quiet(add_fwd2, 2000);
	}

	stop_wifi_dnsmasq(wf);
	pid_t dpid = fork();
	if (dpid == 0) {
		/* Reset signal mask inherited from signalfd parent so SIGTERM stops dnsmasq immediately. */
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, NULL);
		(void)prctl(PR_SET_PDEATHSIG, SIGTERM);
		int devnull = open("/dev/null", O_RDWR);
		if (devnull >= 0) {
			dup2(devnull, STDIN_FILENO);
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
			if (devnull > 2)
				close(devnull);
		}
		char *dm[] = {
			"dnsmasq",
			"--keep-in-foreground",
			"--interface=" WIFI_TAP_NAME,
			"--bind-interfaces",
			"--except-interface=lo",
			"--dhcp-range=192.168.78.2,192.168.78.50,12h",
			"--dhcp-option=3,192.168.78.1",
			"--dhcp-option=6,192.168.78.1",
			"--pid-file=" WIFI_DNSMASQ_PIDFILE,
			NULL
		};
		execvp(dm[0], dm);
		_exit(127);
	}
	if (dpid > 0)
		wf->dnsmasq_pid = dpid;
	return fd;
}

/* ---- Channel write helpers ---- */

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

static bool send_wire_msg(struct xnud_wifi *wf, int chan_fd,
			  uint16_t type, const void *payload, uint16_t len)
{
	if (chan_fd < 0 || len > WIFI_MAX_PAYLOAD)
		return false;
	uint8_t frame[sizeof(struct wifi_wire_hdr) + WIFI_MAX_PAYLOAD];
	struct wifi_wire_hdr hdr = { .type = type, .len = len };
	memcpy(frame, &hdr, sizeof(hdr));
	if (len > 0 && payload)
		memcpy(frame + sizeof(hdr), payload, len);
	return write_all_chan(chan_fd, wf->wake[0], &wf->stop_flag, frame, sizeof(hdr) + len);
}

/* ---- Host nmcli backend helpers ---- */

static bool query_wifi_power(void)
{
	char out[64];
	char *argv[] = { "nmcli", "-t", "-f", "WIFI", "g", NULL };
	if (run_cmd_capture(argv, out, sizeof(out), 3000) == 0)
		return strncmp(out, "enabled", 7) == 0;
	return true;
}

static bool query_nmcli_wifi_status(char *active_dev, size_t dev_cap,
				    char *active_conn, size_t conn_cap,
				    char active_devs[][64], size_t *active_count,
				    size_t max_devs, size_t *total_wifi_devs,
				    bool *cmd_ok)
{
	char buf[2048];
	char *argv[] = {
		"nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION",
		"device", "status", NULL
	};
	int rc = run_cmd_capture(argv, buf, sizeof(buf), 3000);
	if (cmd_ok)
		*cmd_ok = (rc == 0);
	if (rc != 0) {
		if (active_dev && dev_cap > 0)
			active_dev[0] = '\0';
		if (active_conn && conn_cap > 0)
			active_conn[0] = '\0';
		if (active_count)
			*active_count = 0;
		if (total_wifi_devs)
			*total_wifi_devs = 0;
		return false;
	}
	return xnud_wifi_parse_nmcli_dev_status(buf, active_dev, dev_cap,
						active_conn, conn_cap,
						active_devs, active_count,
						max_devs, total_wifi_devs);
}

static void disconnect_all_host_wifi(const char *fallback_dev)
{
	char devs[8][64];
	size_t ndev = 0, total_wifi = 0;
	bool ok = false;
	(void)query_nmcli_wifi_status(NULL, 0, NULL, 0, devs, &ndev, 8, &total_wifi, &ok);
	if (!ok) {
		if (fallback_dev && fallback_dev[0]) {
			char *argv[] = { "nmcli", "dev", "disconnect", (char *)fallback_dev, NULL };
			run_cmd_quiet(argv, 5000);
			xnud_log("wifi", "disconnected %s", fallback_dev);
		}
		return;
	}
	for (size_t i = 0; i < ndev; i++) {
		char *argv[] = { "nmcli", "dev", "disconnect", devs[i], NULL };
		run_cmd_quiet(argv, 5000);
		xnud_log("wifi", "disconnected %s", devs[i]);
	}
	/* On dual-Wi-Fi hosts, disconnecting one adapter can make NetworkManager
	 * auto-activate a saved profile on a second adapter; drain once more. */
	if (total_wifi >= 2 && ndev > 0) {
		size_t ndev2 = 0;
		(void)query_nmcli_wifi_status(NULL, 0, NULL, 0, devs, &ndev2, 8, NULL, &ok);
		for (size_t i = 0; ok && i < ndev2; i++) {
			char *argv[] = { "nmcli", "dev", "disconnect", devs[i], NULL };
			run_cmd_quiet(argv, 5000);
			xnud_log("wifi", "disconnected failover adapter %s", devs[i]);
		}
	}
}

static size_t query_wifi_scan(bool rescan, struct xnud_wifi_ap *aps, size_t max_aps)
{
	char *buf = malloc(65536);
	if (!buf)
		return 0;

	char *argv_scan[] = {
		"nmcli", "-t", "-f", "IN-USE,BSSID,SSID,CHAN,SIGNAL,SECURITY",
		"dev", "wifi", "list", "--rescan", rescan ? "yes" : "no", NULL
	};
	int rc = run_cmd_capture(argv_scan, buf, 65536, rescan ? 10000 : 4000);
	if (rc != 0 && rescan) {
		char *argv_cached[] = {
			"nmcli", "-t", "-f", "IN-USE,BSSID,SSID,CHAN,SIGNAL,SECURITY",
			"dev", "wifi", "list", "--rescan", "no", NULL
		};
		rc = run_cmd_capture(argv_cached, buf, 65536, 4000);
	}
	size_t n = 0;
	if (rc == 0)
		n = xnud_wifi_parse_nmcli_scan(buf, aps, max_aps);
	free(buf);
	return n;
}

static bool has_saved_wifi_profile(const char *ssid)
{
	if (!ssid || !ssid[0])
		return false;
	char *buf = malloc(16384);
	if (!buf)
		return false;
	char *argv[] = { "nmcli", "-t", "-f", "NAME,TYPE", "con", "show", NULL };
	bool found = false;
	if (run_cmd_capture(argv, buf, 16384, 3000) == 0) {
		const char *p = buf;
		while (*p) {
			const char *nl = strchr(p, '\n');
			size_t len = nl ? (size_t)(nl - p) : strlen(p);
			if (len > 0 && len < 256) {
				char line[256];
				memcpy(line, p, len);
				line[len] = '\0';
				char f[2][128];
				memset(f, 0, sizeof(f));
				if (split_nmcli_fields(line, f, 2) == 2 &&
				    strcmp(f[1], "802-11-wireless") == 0 &&
				    strcmp(f[0], ssid) == 0) {
					found = true;
					break;
				}
			}
			if (!nl)
				break;
			p = nl + 1;
		}
	}
	free(buf);
	return found;
}

static bool find_connected_ap(const struct xnud_wifi_ap *aps, size_t n, struct xnud_wifi_ap *out)
{
	for (size_t i = 0; i < n; i++) {
		if (aps[i].connected) {
			*out = aps[i];
			return true;
		}
	}
	return false;
}

/* ---- Guest request dispatch ---- */

struct wifi_dispatch_ctx {
	struct xnud_wifi *wf;
	int chan_fd;
	int tap_fd;
	bool chan_dead;
};

static void refresh_host_dev(struct xnud_wifi *wf)
{
	char dev[64] = "";
	uint8_t mac[6] = { 0 };
	bool found = xnud_wifi_find_dev_path("/sys/class/net", dev, sizeof(dev), mac);
	pthread_mutex_lock(&wf->mu);
	if (found) {
		snprintf(wf->wifi_dev, sizeof(wf->wifi_dev), "%s", dev);
		if (!mac_is_zero(mac))
			memcpy(wf->mac, mac, 6);
	}
	pthread_mutex_unlock(&wf->mu);
}

static void handle_init_req(struct wifi_dispatch_ctx *ctx)
{
	struct xnud_wifi *wf = ctx->wf;
	refresh_host_dev(wf);
	__atomic_store_n(&wf->force_sync, 0, __ATOMIC_RELEASE);

	bool pwr = query_wifi_power();
	struct xnud_wifi_ap aps[WIFI_MAX_SCAN_APS];
	size_t n = pwr ? query_wifi_scan(false, aps, WIFI_MAX_SCAN_APS) : 0;

	bool nm_ok = false;
	char active_conn[128] = "";
	bool nm_conn = pwr && query_nmcli_wifi_status(NULL, 0, active_conn, sizeof(active_conn),
						       NULL, NULL, 0, NULL, &nm_ok);
	struct xnud_wifi_ap cur;
	bool conn = pwr && (!nm_ok || nm_conn) && find_connected_ap(aps, n, &cur);
	if (!conn && pwr && nm_ok && nm_conn && active_conn[0]) {
		memset(&cur, 0, sizeof(cur));
		snprintf(cur.ssid, sizeof(cur.ssid), "%s", active_conn);
		synth_bssid_for_ssid(cur.ssid, cur.bssid);
		cur.channel = 36;
		cur.rssi = -50;
		cur.rate_mbps = 433;
		conn = true;
	}

	struct wifi_wire_init_rsp rsp;
	memset(&rsp, 0, sizeof(rsp));

	pthread_mutex_lock(&wf->mu);
	if (mac_is_zero(wf->mac)) {
		static const uint8_t fallback_mac[6] = { 0x02, 0x58, 0x4e, 0x55, 0x00, 0x02 };
		memcpy(wf->mac, fallback_mac, 6);
	}
	memcpy(rsp.mac, wf->mac, 6);
	wf->power = pwr;
	/* Keep xnud's associated flag synced with XnuWifi.kext: both start in S0(LINK_DOWN)
	 * at boot and transition to connected only once airportd completes kWireJoinRsp. */
	wf->connected = false;
	wf->cur_ssid[0] = '\0';
	if (n > 0) {
		memcpy(wf->cached_aps, aps, n * sizeof(aps[0]));
		wf->cached_ap_count = n;
		wf->last_scan_ms = xnud_now_ms();
	}
	pthread_mutex_unlock(&wf->mu);

	rsp.power = pwr ? 1 : 0;
	rsp.connected = conn ? 1 : 0;
	rsp.cc[0] = 'U';
	rsp.cc[1] = 'S';
	if (conn) {
		size_t slen = strlen(cur.ssid);
		if (slen > 32)
			slen = 32;
		rsp.ssid_len = (uint8_t)slen;
		rsp.sec_flags = cur.sec_flags;
		memcpy(rsp.bssid, cur.bssid, 6);
		rsp.channel = cur.channel;
		rsp.rssi = cur.rssi;
		rsp.rate_mbps = cur.rate_mbps;
		memcpy(rsp.ssid, cur.ssid, slen);
	}

	xnud_log("wifi", "init: dev=%s mac=%02x:%02x:%02x:%02x:%02x:%02x power=%d connected=%d%s%s",
		 wf->wifi_dev[0] ? wf->wifi_dev : "none",
		 rsp.mac[0], rsp.mac[1], rsp.mac[2], rsp.mac[3], rsp.mac[4], rsp.mac[5],
		 rsp.power, rsp.connected,
		 conn ? " ssid=" : "", conn ? cur.ssid : "");

	if (!send_wire_msg(wf, ctx->chan_fd, WIFI_MSG_INIT_RSP, &rsp, sizeof(rsp)))
		ctx->chan_dead = true;
}

static void handle_set_power(struct wifi_dispatch_ctx *ctx, const uint8_t *payload, uint16_t len)
{
	if (len < 1)
		return;
	struct xnud_wifi *wf = ctx->wf;
	bool on = (payload[0] != 0);
	char *argv[] = { "nmcli", "radio", "wifi", on ? "on" : "off", NULL };
	(void)run_cmd_capture(argv, NULL, 0, 5000);
	bool actual = query_wifi_power();

	pthread_mutex_lock(&wf->mu);
	wf->power = actual;
	if (!actual) {
		wf->connected = false;
		wf->cur_ssid[0] = '\0';
	}
	pthread_mutex_unlock(&wf->mu);

	xnud_log("wifi", "set power -> %s (actual=%s)", on ? "on" : "off", actual ? "on" : "off");
	uint8_t p = actual ? 1 : 0;
	if (!send_wire_msg(wf, ctx->chan_fd, WIFI_MSG_POWER_RSP, &p, sizeof(p)))
		ctx->chan_dead = true;
}

static void handle_scan_req(struct wifi_dispatch_ctx *ctx)
{
	struct xnud_wifi *wf = ctx->wf;
	bool pwr = query_wifi_power();
	struct xnud_wifi_ap aps[WIFI_MAX_SCAN_APS];
	size_t n = 0;

	if (pwr) {
		uint64_t now = xnud_now_ms();
		bool is_conn;
		pthread_mutex_lock(&wf->mu);
		is_conn = wf->connected;
		pthread_mutex_unlock(&wf->mu);
		bool avoid_rescan = is_conn ||
				    (wf->last_join_ms != 0 && (now - wf->last_join_ms) < 12000);
		bool do_rescan = !avoid_rescan &&
				 (wf->last_scan_ms == 0 || (now - wf->last_scan_ms) >= 6000);
		n = query_wifi_scan(do_rescan, aps, WIFI_MAX_SCAN_APS);
		if (n == 0 && !do_rescan)
			n = query_wifi_scan(true, aps, WIFI_MAX_SCAN_APS);
		pthread_mutex_lock(&wf->mu);
		wf->scan_count++;
		if (n > 0) {
			memcpy(wf->cached_aps, aps, n * sizeof(aps[0]));
			wf->cached_ap_count = n;
			wf->last_scan_ms = xnud_now_ms();
		}
		pthread_mutex_unlock(&wf->mu);
	}

	for (size_t i = 0; i < n; i++) {
		struct wifi_wire_scan_ap msg;
		memset(&msg, 0, sizeof(msg));
		memcpy(msg.bssid, aps[i].bssid, 6);
		size_t slen = strlen(aps[i].ssid);
		if (slen > 32)
			slen = 32;
		msg.ssid_len = (uint8_t)slen;
		msg.sec_flags = aps[i].sec_flags;
		msg.channel = aps[i].channel;
		msg.rssi = aps[i].rssi;
		msg.rate_mbps = aps[i].rate_mbps;
		memcpy(msg.ssid, aps[i].ssid, slen);
		if (!send_wire_msg(wf, ctx->chan_fd, WIFI_MSG_SCAN_AP, &msg, sizeof(msg))) {
			ctx->chan_dead = true;
			return;
		}
	}

	uint32_t status = 0;
	if (!send_wire_msg(wf, ctx->chan_fd, WIFI_MSG_SCAN_DONE, &status, sizeof(status)))
		ctx->chan_dead = true;
	else
		xnud_log("wifi", "scan: sent %zu AP(s)", n);
}

static void handle_join_req(struct wifi_dispatch_ctx *ctx, const uint8_t *payload, uint16_t len)
{
	if (len < sizeof(struct wifi_wire_join_req))
		return;
	struct xnud_wifi *wf = ctx->wf;
	struct wifi_wire_join_req req;
	memcpy(&req, payload, sizeof(req));

	char ssid[33];
	size_t slen = req.ssid_len <= 32 ? req.ssid_len : 32;
	memcpy(ssid, req.ssid, slen);
	ssid[slen] = '\0';

	refresh_host_dev(wf);
	char dev[64];
	pthread_mutex_lock(&wf->mu);
	snprintf(dev, sizeof(dev), "%s", wf->wifi_dev);
	pthread_mutex_unlock(&wf->mu);

	struct wifi_wire_join_rsp rsp;
	memset(&rsp, 0, sizeof(rsp));
	rsp.status = 1;
	rsp.ssid_len = (uint8_t)slen;
	memcpy(rsp.ssid, ssid, slen);
	memcpy(rsp.bssid, req.bssid, 6);
	rsp.sec_flags = req.sec_flags & WIFI_SEC_SECURED;
	rsp.channel = req.channel ? req.channel : 36;
	rsp.rssi = -50;
	rsp.rate_mbps = (rsp.channel > 14) ? 433 : 144;

	if (slen == 0) {
		if (!send_wire_msg(wf, ctx->chan_fd, WIFI_MSG_JOIN_RSP, &rsp, sizeof(rsp)))
			ctx->chan_dead = true;
		return;
	}

	/* Check whether host is genuinely associated with this exact SSID (using live
	 * nmcli device status, not cached IN-USE scan flags alone), and look up the
	 * real AP security mode (e.g. WPA3-only vs WPA2/WPA3 transitional). */
	struct xnud_wifi_ap aps[WIFI_MAX_SCAN_APS];
	size_t n = query_wifi_scan(false, aps, WIFI_MAX_SCAN_APS);
	bool nm_ok = false;
	char active_conn[128] = "";
	bool nm_conn = query_nmcli_wifi_status(NULL, 0, active_conn, sizeof(active_conn),
					       NULL, NULL, 0, NULL, &nm_ok);
	struct xnud_wifi_ap cur;
	bool already_conn = (!nm_ok || nm_conn) &&
			    ((find_connected_ap(aps, n, &cur) && strcmp(cur.ssid, ssid) == 0) ||
			     (nm_conn && strcmp(active_conn, ssid) == 0));
	bool wpa3_only = false;
	for (size_t i = 0; i < n; i++) {
		if (strcmp(aps[i].ssid, ssid) == 0) {
			if (aps[i].sec_flags & WIFI_SEC_WPA3_ONLY)
				wpa3_only = true;
			break;
		}
	}

	wf->last_join_ms = xnud_now_ms();
	char err_msg[256] = "";
	int rc = 0;
	if (!already_conn) {
		if (req.key_len == 0 && has_saved_wifi_profile(ssid)) {
			char *up_cmd[] = { "nmcli", "con", "up", ssid, NULL };
			rc = run_cmd_capture_ex(up_cmd, err_msg, sizeof(err_msg), 14000, true);
		} else if ((req.sec_flags & WIFI_SEC_HAS_PMK) && req.key_len == 32 && dev[0]) {
			char pmk_hex[65];
			xnud_wifi_encode_pmk_hex(req.key, pmk_hex);
			char *del_cmd[] = { "nmcli", "con", "delete", ssid, NULL };
			run_cmd_quiet(del_cmd, 3000);
			char *add_cmd[] = {
				"nmcli", "con", "add",
				"type", "wifi",
				"ifname", dev,
				"con-name", ssid,
				"ssid", ssid,
				"wifi-sec.key-mgmt", "wpa-psk",
				"wifi-sec.pmf", "1",
				"wifi-sec.psk", pmk_hex,
				NULL
			};
			rc = run_cmd_capture(add_cmd, NULL, 0, 5000);
			if (rc == 0) {
				char *up_cmd[] = { "nmcli", "con", "up", ssid, NULL };
				rc = run_cmd_capture_ex(up_cmd, err_msg, sizeof(err_msg), 14000, true);
				if (rc != 0)
					run_cmd_quiet(del_cmd, 3000);
			}
		} else if (req.key_len > 0 && req.key_len < 64 &&
			   !(req.sec_flags & WIFI_SEC_HAS_PMK) && dev[0]) {
			char pw[65];
			memcpy(pw, req.key, req.key_len);
			pw[req.key_len] = '\0';
			char *del_cmd[] = { "nmcli", "con", "delete", ssid, NULL };
			run_cmd_quiet(del_cmd, 3000);
			char *add_cmd[] = {
				"nmcli", "con", "add",
				"type", "wifi",
				"ifname", dev,
				"con-name", ssid,
				"ssid", ssid,
				"wifi-sec.key-mgmt", wpa3_only ? "sae" : "wpa-psk",
				"wifi-sec.psk", pw,
				NULL
			};
			rc = run_cmd_capture(add_cmd, NULL, 0, 5000);
			memset(pw, 0, sizeof(pw));
			if (rc == 0) {
				char *up_cmd[] = { "nmcli", "con", "up", ssid, NULL };
				rc = run_cmd_capture_ex(up_cmd, err_msg, sizeof(err_msg), 14000, true);
				if (rc != 0)
					run_cmd_quiet(del_cmd, 3000);
			}
		} else {
			char *conn_cmd[] = {
				"nmcli", "dev", "wifi", "connect", ssid,
				dev[0] ? "ifname" : NULL,
				dev[0] ? dev : NULL,
				NULL
			};
			rc = run_cmd_capture_ex(conn_cmd, err_msg, sizeof(err_msg), 14000, true);
		}
		if (rc == 0)
			n = query_wifi_scan(false, aps, WIFI_MAX_SCAN_APS);
	}
	wf->last_join_ms = xnud_now_ms();

	if (already_conn || rc == 0) {
		rsp.status = 0;
		if (find_connected_ap(aps, n, &cur) && strcmp(cur.ssid, ssid) == 0) {
			if (mac_is_zero(rsp.bssid))
				memcpy(rsp.bssid, cur.bssid, 6);
			rsp.channel = cur.channel;
			rsp.rssi = cur.rssi;
			rsp.rate_mbps = cur.rate_mbps;
			rsp.sec_flags = cur.sec_flags;
		} else if (mac_is_zero(rsp.bssid)) {
			synth_bssid_for_ssid(ssid, rsp.bssid);
		}
		if (ctx->tap_fd >= 0)
			refresh_tap_nat_uplink();

		pthread_mutex_lock(&wf->mu);
		wf->connected = true;
		snprintf(wf->cur_ssid, sizeof(wf->cur_ssid), "%s", ssid);
		memcpy(wf->cur_bssid, rsp.bssid, 6);
		wf->cur_channel = rsp.channel;
		wf->cur_rssi = rsp.rssi;
		pthread_mutex_unlock(&wf->mu);

		xnud_log("wifi", "joined '%s' (ch=%u rssi=%d sec=0x%02x %s)",
			 ssid, rsp.channel, rsp.rssi, rsp.sec_flags,
			 already_conn ? "already-connected" : "nmcli");
	} else {
		/* Trim to single line for clean diagnostics (up_cmd never contains secrets). */
		char *nl = strpbrk(err_msg, "\r\n");
		if (nl)
			*nl = '\0';
		xnud_log("wifi", "join '%s' failed (nmcli rc=%d%s%s)",
			 ssid, rc, err_msg[0] ? ": " : "", err_msg);
	}

	if (!send_wire_msg(wf, ctx->chan_fd, WIFI_MSG_JOIN_RSP, &rsp, sizeof(rsp)))
		ctx->chan_dead = true;
}

static void handle_leave_req(struct wifi_dispatch_ctx *ctx)
{
	struct xnud_wifi *wf = ctx->wf;
	char dev[64];
	pthread_mutex_lock(&wf->mu);
	snprintf(dev, sizeof(dev), "%s", wf->wifi_dev);
	wf->connected = false;
	wf->cur_ssid[0] = '\0';
	pthread_mutex_unlock(&wf->mu);

	disconnect_all_host_wifi(dev);
}

static void on_guest_wifi_frame(uint16_t type, const uint8_t *payload, uint16_t len, void *arg)
{
	struct wifi_dispatch_ctx *ctx = (struct wifi_dispatch_ctx *)arg;
	if (ctx->chan_dead)
		return;

	switch (type) {
	case WIFI_MSG_INIT_REQ:
		handle_init_req(ctx);
		break;
	case WIFI_MSG_SET_POWER:
		handle_set_power(ctx, payload, len);
		break;
	case WIFI_MSG_SCAN_REQ:
		handle_scan_req(ctx);
		break;
	case WIFI_MSG_JOIN_REQ:
		handle_join_req(ctx, payload, len);
		break;
	case WIFI_MSG_LEAVE_REQ:
		handle_leave_req(ctx);
		break;
	case WIFI_MSG_ETH_TX:
		if (ctx->tap_fd >= 0 && len >= 14 && len <= WIFI_TAP_FRAME_MAX) {
			bool is_conn;
			pthread_mutex_lock(&ctx->wf->mu);
			is_conn = ctx->wf->connected;
			pthread_mutex_unlock(&ctx->wf->mu);
			if (is_conn) {
				ssize_t w = write(ctx->tap_fd, payload, len);
				if (w > 0)
					__atomic_fetch_add(&ctx->wf->tx_frames, 1, __ATOMIC_RELAXED);
			}
		}
		break;
	default:
		break;
	}
}

/* ---- Event-driven host link/radio monitor ---- */

static int open_netlink_route_mon(void)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_ROUTE);
	if (fd < 0)
		return -1;
	struct sockaddr_nl sa;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static void drain_netlink(int fd)
{
	uint8_t buf[4096];
	for (;;) {
		ssize_t r = recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
		if (r > 0)
			continue;
		if (r < 0 && (errno == EINTR || errno == ENOBUFS))
			continue;
		break;
	}
}

static void sync_host_wifi_state(struct xnud_wifi *wf, int chan_fd, bool *chan_reopen)
{
	bool forced = (__atomic_exchange_n(&wf->force_sync, 0, __ATOMIC_ACQ_REL) != 0);
	refresh_host_dev(wf);

	bool peer_active, was_conn, was_pwr;
	uint8_t prev_bssid[6];
	pthread_mutex_lock(&wf->mu);
	peer_active = wf->peer_active;
	was_conn = wf->connected;
	was_pwr = wf->power;
	memcpy(prev_bssid, wf->cur_bssid, 6);
	pthread_mutex_unlock(&wf->mu);

	if (chan_fd < 0 || !peer_active)
		return;

	bool carrier_up = xnud_wifi_has_active_carrier_path("/sys/class/net", NULL, 0);
	bool rfkill_on = xnud_wifi_rfkill_unblocked_path("/sys/class/rfkill");
	if (!forced && rfkill_on == was_pwr && (!was_conn || carrier_up))
		return;

	bool actual_pwr = rfkill_on && query_wifi_power();
	if (actual_pwr != was_pwr) {
		pthread_mutex_lock(&wf->mu);
		wf->power = actual_pwr;
		if (!actual_pwr) {
			wf->connected = false;
			wf->cur_ssid[0] = '\0';
		}
		pthread_mutex_unlock(&wf->mu);
		xnud_log("wifi", "host radio power changed -> %s", actual_pwr ? "on" : "off");
		uint8_t p = actual_pwr ? 1 : 0;
		if (!send_wire_msg(wf, chan_fd, WIFI_MSG_POWER_RSP, &p, sizeof(p)))
			*chan_reopen = true;
		if (!actual_pwr)
			return;
	}

	if (was_conn) {
		bool nm_ok = false;
		bool nm_conn = query_nmcli_wifi_status(NULL, 0, NULL, 0, NULL, NULL, 0, NULL, &nm_ok);
		bool still_conn = nm_ok ? nm_conn : carrier_up;
		if (!still_conn) {
			pthread_mutex_lock(&wf->mu);
			wf->connected = false;
			wf->cur_ssid[0] = '\0';
			pthread_mutex_unlock(&wf->mu);

			struct wifi_wire_link_ind ind;
			memset(&ind, 0, sizeof(ind));
			ind.up = 0;
			memcpy(ind.bssid, prev_bssid, 6);
			xnud_log("wifi", "host Wi-Fi link down -> notifying guest");
			if (!send_wire_msg(wf, chan_fd, WIFI_MSG_LINK_IND, &ind, sizeof(ind)))
				*chan_reopen = true;
		}
	}
}

/* ---- Main zero-polling worker thread ---- */

static void *wifi_thread(void *arg)
{
	struct xnud_wifi *wf = (struct xnud_wifi *)arg;
	const size_t cob_cap = WIFI_TAP_COALESCE_MAX * (sizeof(struct wifi_wire_hdr) + WIFI_TAP_FRAME_MAX);
	uint8_t *parse_buf = malloc(WIFI_PARSE_BUF_CAP);
	uint8_t *tx_coalesce_buf = malloc(cob_cap);
	if (!parse_buf || !tx_coalesce_buf) {
		free(parse_buf);
		free(tx_coalesce_buf);
		xnud_err("wifi", "out of memory");
		return NULL;
	}

	struct xnud_wifi_frame_parser parser;
	xnud_wifi_frame_init(&parser, parse_buf, WIFI_PARSE_BUF_CAP);

	refresh_host_dev(wf);
	int nl_fd = open_netlink_route_mon();
	if (nl_fd < 0)
		xnud_log("wifi", "NETLINK_ROUTE link monitor unavailable (%s); using uevent/hostctl sync",
			 strerror(errno));
	int tap_fd = setup_wifi_tap(wf);
	pthread_mutex_lock(&wf->mu);
	wf->tap_open = (tap_fd >= 0);
	pthread_mutex_unlock(&wf->mu);
	if (tap_fd >= 0)
		xnud_log("wifi", "TAP %s up (192.168.78.1/24 + NAT + DHCP)", WIFI_TAP_NAME);

	int chan_fd = -1;
	while (!__atomic_load_n(&wf->stop_flag, __ATOMIC_ACQUIRE)) {
		if (chan_fd < 0) {
			chan_fd = open(wf->chan_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (chan_fd < 0) {
				if (errno == ENOENT || errno == EBUSY) {
					struct pollfd pfd = { .fd = wf->wake[0], .events = POLLIN };
					(void)poll(&pfd, 1, 500);
					if (pfd.revents & POLLIN)
						drain_pipe(wf->wake[0]);
					continue;
				}
				xnud_err("wifi", "open(%s) failed: %s", wf->chan_path, strerror(errno));
				break;
			}
			xnud_wifi_frame_reset(&parser);
			pthread_mutex_lock(&wf->mu);
			wf->chan_open = true;
			wf->peer_active = false;
			pthread_mutex_unlock(&wf->mu);
			xnud_log("wifi", "bridging %s <-> %s",
				 wf->wifi_dev[0] ? wf->wifi_dev : "nmcli", wf->chan_path);
		}

		struct pollfd pfds[4];
		nfds_t nfds = 0;
		pfds[nfds++] = (struct pollfd){ .fd = chan_fd,     .events = POLLIN };
		pfds[nfds++] = (struct pollfd){ .fd = wf->wake[0], .events = POLLIN };
		int tap_idx = -1, nl_idx = -1;
		if (tap_fd >= 0) {
			tap_idx = (int)nfds;
			pfds[nfds++] = (struct pollfd){ .fd = tap_fd, .events = POLLIN };
		}
		if (nl_fd >= 0) {
			nl_idx = (int)nfds;
			pfds[nfds++] = (struct pollfd){ .fd = nl_fd, .events = POLLIN };
		}

		int pr = poll(pfds, nfds, -1);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		bool wake_fired = (pfds[1].revents & POLLIN) != 0;
		if (wake_fired)
			drain_pipe(wf->wake[0]);
		bool nl_fired = (nl_idx >= 0 && (pfds[nl_idx].revents & (POLLIN | POLLERR)));
		if (nl_fired)
			drain_netlink(nl_fd);
		if (__atomic_load_n(&wf->stop_flag, __ATOMIC_ACQUIRE))
			break;

		bool chan_reopen = false;

		if (wake_fired || nl_fired)
			sync_host_wifi_state(wf, chan_fd, &chan_reopen);

		/* Guest (XnuWifi.kext) -> Host */
		if (!chan_reopen && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
			uint8_t chunk[16384];
			struct wifi_dispatch_ctx dctx = {
				.wf = wf,
				.chan_fd = chan_fd,
				.tap_fd = tap_fd,
				.chan_dead = false,
			};
			for (;;) {
				ssize_t r = read(chan_fd, chunk, sizeof(chunk));
				if (r > 0) {
					pthread_mutex_lock(&wf->mu);
					wf->peer_active = true;
					pthread_mutex_unlock(&wf->mu);
					xnud_wifi_frame_feed(&parser, chunk, (size_t)r,
							     on_guest_wifi_frame, &dctx);
					if (dctx.chan_dead) {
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
			if ((pfds[0].revents & (POLLERR | POLLNVAL)) && !chan_reopen)
				chan_reopen = true;
		}

		/* Host TAP (xnu-wifi0) -> Guest (XnuWifi.kext en1), coalescing up to 16 frames per write */
		if (!chan_reopen && tap_idx >= 0 && (pfds[tap_idx].revents & POLLIN)) {
			uint8_t frame[2048];
			bool active;
			size_t cob_bytes = 0, cob_frames = 0;

			pthread_mutex_lock(&wf->mu);
			active = wf->peer_active && wf->connected;
			pthread_mutex_unlock(&wf->mu);
			for (int burst = 0; burst < 64; burst++) {
				ssize_t r = read(tap_fd, frame, sizeof(frame));
				if (r < 14) {
					if (r < 0 && errno == EINTR)
						continue;
					break;
				}
				if (!active || r > (ssize_t)WIFI_TAP_FRAME_MAX)
					continue;
				struct wifi_wire_hdr hdr = {
					.type = WIFI_MSG_ETH_RX,
					.len = (uint16_t)r,
				};
				memcpy(tx_coalesce_buf + cob_bytes, &hdr, sizeof(hdr));
				memcpy(tx_coalesce_buf + cob_bytes + sizeof(hdr), frame, (size_t)r);
				cob_bytes += sizeof(hdr) + (size_t)r;
				cob_frames++;
				if (cob_frames >= WIFI_TAP_COALESCE_MAX) {
					if (!write_all_chan(chan_fd, wf->wake[0], &wf->stop_flag,
							    tx_coalesce_buf, cob_bytes)) {
						chan_reopen = true;
						break;
					}
					__atomic_fetch_add(&wf->rx_frames, cob_frames, __ATOMIC_RELAXED);
					cob_bytes = 0;
					cob_frames = 0;
				}
			}
			if (!chan_reopen && cob_bytes > 0) {
				if (!write_all_chan(chan_fd, wf->wake[0], &wf->stop_flag,
						    tx_coalesce_buf, cob_bytes))
					chan_reopen = true;
				else
					__atomic_fetch_add(&wf->rx_frames, cob_frames, __ATOMIC_RELAXED);
			}
		}

		if (chan_reopen) {
			close(chan_fd);
			chan_fd = -1;
			xnud_wifi_frame_reset(&parser);
			pthread_mutex_lock(&wf->mu);
			wf->chan_open = false;
			wf->peer_active = false;
			wf->connected = false;
			wf->cur_ssid[0] = '\0';
			pthread_mutex_unlock(&wf->mu);
		}
	}

	if (chan_fd >= 0)
		close(chan_fd);
	if (nl_fd >= 0)
		close(nl_fd);
	if (tap_fd >= 0) {
		close(tap_fd);
		stop_wifi_dnsmasq(wf);
	}
	free(tx_coalesce_buf);
	free(parse_buf);
	return NULL;
}

/* ---- Public lifecycle & status API ---- */

struct xnud_wifi *xnud_wifi_start(const struct xnud_config *cfg)
{
	const char *path = (cfg && cfg->wifi_chan_path) ? cfg->wifi_chan_path : DEFAULT_WIFI_CHAN_DEV;
	if (!path[0] || strcmp(path, "none") == 0)
		return NULL;

	struct xnud_wifi *wf = calloc(1, sizeof(*wf));
	if (!wf)
		return NULL;
	snprintf(wf->chan_path, sizeof(wf->chan_path), "%s", path);
	wf->wake[0] = -1;
	wf->wake[1] = -1;
	pthread_mutex_init(&wf->mu, NULL);

	if (pipe2(wf->wake, O_NONBLOCK | O_CLOEXEC) < 0) {
		pthread_mutex_destroy(&wf->mu);
		free(wf);
		return NULL;
	}

	if (pthread_create(&wf->tid, NULL, wifi_thread, wf) != 0) {
		close(wf->wake[0]);
		close(wf->wake[1]);
		pthread_mutex_destroy(&wf->mu);
		free(wf);
		return NULL;
	}
	wf->started = true;
	return wf;
}

void xnud_wifi_stop(struct xnud_wifi *wf)
{
	if (!wf)
		return;
	__atomic_store_n(&wf->stop_flag, 1, __ATOMIC_RELEASE);
	wake_worker(wf);
	if (wf->started)
		pthread_join(wf->tid, NULL);
	if (wf->wake[0] >= 0)
		close(wf->wake[0]);
	if (wf->wake[1] >= 0)
		close(wf->wake[1]);
	pthread_mutex_destroy(&wf->mu);
	free(wf);
}

void xnud_wifi_on_uevent(struct xnud_wifi *wf, const struct xnud_uevent *ev)
{
	if (!wf || !ev)
		return;
	if (strcmp(ev->subsystem, "rfkill") == 0) {
		__atomic_store_n(&wf->force_sync, 1, __ATOMIC_RELEASE);
		wake_worker(wf);
	} else if (strcmp(ev->subsystem, "net") == 0 || strcmp(ev->subsystem, "ieee80211") == 0) {
		wake_worker(wf);
	}
}

void xnud_wifi_notify_guest_ready(struct xnud_wifi *wf)
{
	if (wf)
		wake_worker(wf);
}

void xnud_wifi_notify_link_change(struct xnud_wifi *wf)
{
	if (!wf)
		return;
	__atomic_store_n(&wf->force_sync, 1, __ATOMIC_RELEASE);
	wake_worker(wf);
}

void xnud_wifi_format_status(const struct xnud_wifi *wf, char *buf, size_t cap)
{
	if (!buf || cap == 0)
		return;
	if (!wf) {
		snprintf(buf, cap, "off");
		return;
	}
	struct xnud_wifi *m = (struct xnud_wifi *)wf;
	pthread_mutex_lock(&m->mu);
	snprintf(buf, cap,
		 "dev=%s chan=%s(%s%s) tap=%s power=%s %s%s scans=%llu tx=%llu rx=%llu",
		 wf->wifi_dev[0] ? wf->wifi_dev : "none",
		 wf->chan_path,
		 wf->chan_open ? "open" : "wait",
		 wf->peer_active ? ",active" : "",
		 wf->tap_open ? WIFI_TAP_NAME : "off",
		 wf->power ? "on" : "off",
		 wf->connected ? "ssid=" : "disconnected",
		 wf->connected ? wf->cur_ssid : "",
		 (unsigned long long)wf->scan_count,
		 (unsigned long long)__atomic_load_n(&wf->tx_frames, __ATOMIC_RELAXED),
		 (unsigned long long)__atomic_load_n(&wf->rx_frames, __ATOMIC_RELAXED));
	pthread_mutex_unlock(&m->mu);
}

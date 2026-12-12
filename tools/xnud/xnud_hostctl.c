// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_hostctl.c: macOS Host Control Bridge (Phase 3.1) over XnuChan channel 1
 * (/dev/xnu-chan1 <-> /dev/xnuchan1).
 *
 * Serves line-delimited JSON (NDJSON) RPCs from the macOS menu bar app
 * (XnuHostBar.app, uid 501) on a dedicated zero-polling worker thread so slow
 * Wi-Fi scans/associations never block xnud's DRM/input epoll loop:
 *   - Wi-Fi scan / connect / disconnect / forget / radio (auto-detects nmcli & iwd)
 *   - Live ALSA/Pulse audio output listing & switching
 *   - Attached external USB disk listing & ejection
 *   - Host CPU / memory / temperature / fan / power telemetry
 *   - Switch to TTY1 rescue console or arm GRUB next-boot back to Linux
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "../hosted/xnu_hostctl_proto.h"
#include "xnud.h"

enum wifi_backend {
	WIFI_BE_NONE = 0,
	WIFI_BE_NMCLI,
	WIFI_BE_IWD,
};

struct xnud_hostctl {
	char chan_path[128];
	struct xnud_audio *audio;
	struct xnud_storage *storage;
	struct xnud_power *power;
	struct xnud_wifi *wifi;
	bool can_rescue;

	int wake[2];
	int act_pipe[2];
	int stop_flag;
	pthread_t tid;
	bool started;

	pthread_mutex_t mu;
	bool chan_open;
	bool peer_seen;
	enum wifi_backend wifi_be;
	char wifi_dev[64];
	uint64_t req_count;
	uint64_t prev_cpu_total;
	uint64_t prev_cpu_idle;
	enum xnud_hostctl_action pending_action;
};

/* ---- Safe bounded JSON builder ---- */

struct jbuf {
	char *buf;
	size_t cap;
	size_t len;
};

static void jb_init(struct jbuf *jb, char *buf, size_t cap)
{
	jb->buf = buf;
	jb->cap = cap;
	jb->len = 0;
	if (cap > 0)
		buf[0] = '\0';
}

static void jb_ch(struct jbuf *jb, char c)
{
	if (jb->len + 1 < jb->cap) {
		jb->buf[jb->len++] = c;
		jb->buf[jb->len] = '\0';
	}
}

static void jb_raw(struct jbuf *jb, const char *s)
{
	if (!s)
		return;
	while (*s && jb->len + 1 < jb->cap)
		jb->buf[jb->len++] = *s++;
	if (jb->cap > 0)
		jb->buf[jb->len] = '\0';
}

static void jb_fmt(struct jbuf *jb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void jb_fmt(struct jbuf *jb, const char *fmt, ...)
{
	if (jb->len + 1 >= jb->cap)
		return;
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(jb->buf + jb->len, jb->cap - jb->len, fmt, ap);
	va_end(ap);
	if (n > 0) {
		size_t add = (size_t)n;
		if (add >= jb->cap - jb->len)
			jb->len = jb->cap - 1;
		else
			jb->len += add;
	}
}

static void jb_str(struct jbuf *jb, const char *s)
{
	jb_ch(jb, '"');
	if (s) {
		for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
			switch (*p) {
			case '"':  jb_raw(jb, "\\\""); break;
			case '\\': jb_raw(jb, "\\\\"); break;
			case '\b': jb_raw(jb, "\\b"); break;
			case '\f': jb_raw(jb, "\\f"); break;
			case '\n': jb_raw(jb, "\\n"); break;
			case '\r': jb_raw(jb, "\\r"); break;
			case '\t': jb_raw(jb, "\\t"); break;
			default:
				if (*p < 0x20)
					jb_fmt(jb, "\\u%04x", (unsigned)*p);
				else
					jb_ch(jb, (char)*p);
				break;
			}
		}
	}
	jb_ch(jb, '"');
}

/* ---- Minimal flat-object JSON field extractors ---- */

static const char *json_find_value(const char *json, const char *key)
{
	if (!json || !key)
		return NULL;
	size_t klen = strlen(key);
	const char *p = json;
	while (*p) {
		if (*p != '"') {
			p++;
			continue;
		}
		p++;
		const char *kstart = p;
		while (*p && *p != '"') {
			if (*p == '\\' && p[1])
				p += 2;
			else
				p++;
		}
		size_t tok_len = (size_t)(p - kstart);
		if (*p == '"')
			p++;
		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			p++;
		if (*p == ':') {
			p++;
			while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
				p++;
			if (tok_len == klen && memcmp(kstart, key, klen) == 0)
				return p;
			/* Skip value if string so we don't match keys inside string values. */
			if (*p == '"') {
				p++;
				while (*p && *p != '"') {
					if (*p == '\\' && p[1])
						p += 2;
					else
						p++;
				}
				if (*p == '"')
					p++;
			}
		}
	}
	return NULL;
}

static bool json_get_string(const char *json, const char *key, char *out, size_t cap)
{
	if (!out || !cap)
		return false;
	out[0] = '\0';
	const char *p = json_find_value(json, key);
	if (!p || *p != '"')
		return false;
	p++;
	size_t len = 0;
	while (*p && *p != '"') {
		unsigned char c = (unsigned char)*p++;
		if (c == '\\') {
			if (!*p)
				break;
			char esc = *p++;
			switch (esc) {
			case '"':  c = '"'; break;
			case '\\': c = '\\'; break;
			case '/':  c = '/'; break;
			case 'b':  c = '\b'; break;
			case 'f':  c = '\f'; break;
			case 'n':  c = '\n'; break;
			case 'r':  c = '\r'; break;
			case 't':  c = '\t'; break;
			case 'u': {
				unsigned int cp = 0;
				if (isxdigit((unsigned char)p[0]) && isxdigit((unsigned char)p[1]) &&
				    isxdigit((unsigned char)p[2]) && isxdigit((unsigned char)p[3])) {
					char hex[5] = { p[0], p[1], p[2], p[3], '\0' };
					cp = (unsigned int)strtoul(hex, NULL, 16);
					p += 4;
				}
				if (cp < 0x80) {
					c = (unsigned char)cp;
				} else if (cp < 0x800 && len + 2 < cap) {
					out[len++] = (char)(0xc0 | (cp >> 6));
					out[len++] = (char)(0x80 | (cp & 0x3f));
					continue;
				} else if (len + 3 < cap) {
					out[len++] = (char)(0xe0 | (cp >> 12));
					out[len++] = (char)(0x80 | ((cp >> 6) & 0x3f));
					out[len++] = (char)(0x80 | (cp & 0x3f));
					continue;
				} else {
					continue;
				}
				break;
			}
			default:
				c = (unsigned char)esc;
				break;
			}
		}
		if (len + 1 < cap)
			out[len++] = (char)c;
	}
	out[len] = '\0';
	return *p == '"';
}

static bool json_get_int(const char *json, const char *key, long long *out)
{
	const char *p = json_find_value(json, key);
	if (!p)
		return false;
	char *end = NULL;
	long long v = strtoll(p, &end, 10);
	if (end == p)
		return false;
	*out = v;
	return true;
}

static bool json_get_bool(const char *json, const char *key, bool *out)
{
	const char *p = json_find_value(json, key);
	if (!p)
		return false;
	if (strncmp(p, "true", 4) == 0) {
		*out = true;
		return true;
	}
	if (strncmp(p, "false", 5) == 0) {
		*out = false;
		return true;
	}
	return false;
}

/* ---- Safe bounded subprocess execution (no shell) ---- */

static int run_cmd_capture(char *const argv[], int timeout_ms, char *out, size_t out_cap)
{
	if (out && out_cap)
		out[0] = '\0';
	int pfd[2];
	if (pipe2(pfd, O_CLOEXEC) < 0)
		return -errno;

	pid_t pid = fork();
	if (pid < 0) {
		int e = errno;
		close(pfd[0]);
		close(pfd[1]);
		return -e;
	}
	if (pid == 0) {
		sigset_t empty;
		sigemptyset(&empty);
		sigprocmask(SIG_SETMASK, &empty, NULL);
		int null_fd = open("/dev/null", O_RDONLY);
		if (null_fd >= 0) {
			dup2(null_fd, STDIN_FILENO);
			if (null_fd > STDERR_FILENO)
				close(null_fd);
		}
		dup2(pfd[1], STDOUT_FILENO);
		dup2(pfd[1], STDERR_FILENO);
		close(pfd[0]);
		close(pfd[1]);
		setenv("LC_ALL", "C", 1);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pfd[1]);

	int flags = fcntl(pfd[0], F_GETFL, 0);
	if (flags >= 0)
		fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);

	size_t total = 0;
	uint64_t deadline = xnud_now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 5000);
	bool timed_out = false;

	for (;;) {
		uint64_t now = xnud_now_ms();
		if (now >= deadline) {
			timed_out = true;
			break;
		}
		int rem = (int)(deadline - now);
		if (rem > 250)
			rem = 250;
		struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
		int pr = poll(&pf, 1, rem);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pr == 0)
			continue;
		if (pf.revents & (POLLIN | POLLHUP | POLLERR)) {
			char tmp[1024];
			ssize_t r = read(pfd[0], tmp, sizeof(tmp));
			if (r > 0) {
				if (out && out_cap > 1 && total + 1 < out_cap) {
					size_t copy = (size_t)r;
					if (total + copy >= out_cap)
						copy = out_cap - 1 - total;
					memcpy(out + total, tmp, copy);
					total += copy;
					out[total] = '\0';
				}
			} else if (r == 0) {
				break;
			} else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
				break;
			}
		}
	}
	close(pfd[0]);

	if (timed_out) {
		kill(pid, SIGKILL);
		(void)waitpid(pid, NULL, 0);
		return -ETIMEDOUT;
	}
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -errno;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	return -EIO;
}

static bool valid_wifi_str(const char *s, bool allow_empty)
{
	if (!s)
		return allow_empty;
	if (!s[0])
		return allow_empty;
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p < 0x20 || *p == 0x7f)
			return false;
	}
	return true;
}

/* ---- Wi-Fi output parsers (pure, unit-tested) ---- */

static void trim_tail(char *s)
{
	size_t n = strlen(s);
	while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
			 s[n - 1] == ' ' || s[n - 1] == '\t'))
		s[--n] = '\0';
}

static int cmp_wifi_net(const void *a, const void *b)
{
	const struct xnud_wifi_net *na = a;
	const struct xnud_wifi_net *nb = b;
	if (na->connected != nb->connected)
		return na->connected ? -1 : 1;
	if (na->signal != nb->signal)
		return nb->signal - na->signal;
	return strcmp(na->ssid, nb->ssid);
}

static void add_or_merge_wifi(struct xnud_wifi_net *out, size_t *count, size_t max_out,
			      const char *ssid, int signal, const char *sec, bool connected)
{
	if (!ssid || !ssid[0])
		return;
	if (signal < 0)
		signal = 0;
	if (signal > 100)
		signal = 100;
	const char *clean_sec = (sec && sec[0] && strcmp(sec, "--") != 0 &&
				 strcasecmp(sec, "open") != 0)
				? sec : "Open";

	for (size_t i = 0; i < *count; i++) {
		if (strcmp(out[i].ssid, ssid) == 0) {
			if (connected)
				out[i].connected = true;
			if (signal > out[i].signal) {
				out[i].signal = signal;
				snprintf(out[i].security, sizeof(out[i].security), "%s", clean_sec);
			}
			return;
		}
	}
	if (*count >= max_out) {
		if (!connected)
			return;
		size_t victim = max_out;
		for (size_t i = 0; i < *count; i++) {
			if (out[i].connected)
				continue;
			if (victim == max_out || out[i].signal <= out[victim].signal)
				victim = i;
		}
		if (victim == max_out)
			return;
		struct xnud_wifi_net *v = &out[victim];
		memset(v, 0, sizeof(*v));
		snprintf(v->ssid, sizeof(v->ssid), "%s", ssid);
		snprintf(v->security, sizeof(v->security), "%s", clean_sec);
		v->signal = signal;
		v->connected = true;
		return;
	}
	struct xnud_wifi_net *e = &out[(*count)++];
	memset(e, 0, sizeof(*e));
	snprintf(e->ssid, sizeof(e->ssid), "%s", ssid);
	snprintf(e->security, sizeof(e->security), "%s", clean_sec);
	e->signal = signal;
	e->connected = connected;
}

size_t xnud_hostctl_parse_nmcli_wifi(const char *text, struct xnud_wifi_net *out, size_t max_out)
{
	if (!text || !out || !max_out)
		return 0;
	size_t count = 0;
	const char *p = text;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t llen = nl ? (size_t)(nl - p) : strlen(p);
		if (llen > 0) {
			char cols[4][160];
			memset(cols, 0, sizeof(cols));
			int col = 0;
			size_t clen = 0;
			for (size_t i = 0; i < llen; i++) {
				char c = p[i];
				if (c == '\r')
					continue;
				if (c == '\\' && i + 1 < llen && (p[i + 1] == ':' || p[i + 1] == '\\')) {
					c = p[++i];
				} else if (c == ':' && col < 3) {
					cols[col][clen] = '\0';
					col++;
					clen = 0;
					continue;
				}
				if (clen + 1 < sizeof(cols[col]))
					cols[col][clen++] = c;
			}
			cols[col][clen] = '\0';
			if (col >= 2) {
				bool conn = (strchr(cols[0], '*') != NULL);
				int sig = atoi(cols[2]);
				const char *sec = (col >= 3) ? cols[3] : "";
				add_or_merge_wifi(out, &count, max_out, cols[1], sig, sec, conn);
			}
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	if (count > 1)
		qsort(out, count, sizeof(*out), cmp_wifi_net);
	return count;
}

static void strip_ansi(const char *in, size_t len, char *out, size_t cap)
{
	size_t j = 0;
	for (size_t i = 0; i < len && j + 1 < cap; i++) {
		if (in[i] == '\x1b' && i + 1 < len && in[i + 1] == '[') {
			i += 2;
			while (i < len && !((in[i] >= 'A' && in[i] <= 'Z') ||
					    (in[i] >= 'a' && in[i] <= 'z')))
				i++;
			continue;
		}
		if (in[i] != '\r')
			out[j++] = in[i];
	}
	out[j] = '\0';
}

size_t xnud_hostctl_parse_iwctl_wifi(const char *text, struct xnud_wifi_net *out, size_t max_out)
{
	if (!text || !out || !max_out)
		return 0;
	size_t count = 0;
	const char *p = text;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t llen = nl ? (size_t)(nl - p) : strlen(p);
		char line[256];
		strip_ansi(p, llen, line, sizeof(line));
		trim_tail(line);

		const char *s = line;
		while (*s == ' ' || *s == '\t')
			s++;
		if (!*s || strstr(s, "Available networks") || strstr(s, "Network name") ||
		    strncmp(s, "---", 3) == 0)
			goto next;

		bool conn = false;
		if (*s == '>') {
			conn = true;
			s++;
			while (*s == ' ' || *s == '\t')
				s++;
		}
		/* Split tokens from right: last token is signal (**** or -dBm), previous is security. */
		char copy[256];
		snprintf(copy, sizeof(copy), "%s", s);
		trim_tail(copy);
		size_t len = strlen(copy);
		if (len < 3)
			goto next;

		char *sig_tok = copy + len;
		while (sig_tok > copy && sig_tok[-1] != ' ' && sig_tok[-1] != '\t')
			sig_tok--;
		char sig_str[32];
		snprintf(sig_str, sizeof(sig_str), "%.*s", (int)(sizeof(sig_str) - 1), sig_tok);
		while (sig_tok > copy && (sig_tok[-1] == ' ' || sig_tok[-1] == '\t'))
			sig_tok--;
		*sig_tok = '\0';

		char *sec_tok = sig_tok;
		while (sec_tok > copy && sec_tok[-1] != ' ' && sec_tok[-1] != '\t')
			sec_tok--;
		char sec_str[32];
		snprintf(sec_str, sizeof(sec_str), "%.*s", (int)(sizeof(sec_str) - 1), sec_tok);
		while (sec_tok > copy && (sec_tok[-1] == ' ' || sec_tok[-1] == '\t'))
			sec_tok--;
		*sec_tok = '\0';

		if (!copy[0])
			goto next;

		int sig = 50;
		int stars = 0;
		for (const char *q = sig_str; *q; q++) {
			if (*q == '*')
				stars++;
		}
		if (stars > 0) {
			static const int star_map[5] = { 0, 25, 50, 75, 95 };
			sig = star_map[stars > 4 ? 4 : stars];
		} else if (sig_str[0] == '-' || isdigit((unsigned char)sig_str[0])) {
			int dbm = atoi(sig_str);
			if (dbm < 0) {
				sig = (dbm + 100) * 2;
				if (sig < 0) sig = 0;
				if (sig > 100) sig = 100;
			} else {
				sig = dbm;
			}
		}

		const char *sec = "Open";
		if (strcasecmp(sec_str, "psk") == 0)
			sec = "WPA2";
		else if (strcasecmp(sec_str, "8021x") == 0)
			sec = "802.1X";
		else if (strcasecmp(sec_str, "wep") == 0)
			sec = "WEP";
		else if (strcasecmp(sec_str, "open") != 0 && sec_str[0])
			sec = sec_str;

		add_or_merge_wifi(out, &count, max_out, copy, sig, sec, conn);

next:
		if (!nl)
			break;
		p = nl + 1;
	}
	if (count > 1)
		qsort(out, count, sizeof(*out), cmp_wifi_net);
	return count;
}

/* ---- Host Telemetry & Network Discovery ---- */

static bool read_small_file(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	return true;
}

void xnud_hostctl_collect_telemetry_paths(const char *proc_loadavg, const char *proc_meminfo,
					  const char *proc_uptime, const char *sys_hwmon_dir,
					  struct xnud_telemetry *out)
{
	memset(out, 0, sizeof(*out));
	out->cpu_pct = -1;
	out->cpu_temp_mc = -1;
	out->gpu_temp_mc = -1;
	out->fan_rpm = -1;

	char buf[4096];
	if (proc_loadavg && read_small_file(proc_loadavg, buf, sizeof(buf))) {
		double l1 = 0.0;
		if (sscanf(buf, "%lf", &l1) == 1)
			out->load1 = l1;
	}
	if (proc_uptime && read_small_file(proc_uptime, buf, sizeof(buf))) {
		double up = 0.0;
		if (sscanf(buf, "%lf", &up) == 1 && up >= 0.0)
			out->uptime_s = (uint64_t)up;
	}
	if (proc_meminfo && read_small_file(proc_meminfo, buf, sizeof(buf))) {
		uint64_t total_kb = 0, avail_kb = 0, free_kb = 0;
		const char *p = buf;
		while (*p) {
			unsigned long long v = 0;
			if (sscanf(p, "MemTotal: %llu kB", &v) == 1)
				total_kb = v;
			else if (sscanf(p, "MemAvailable: %llu kB", &v) == 1)
				avail_kb = v;
			else if (sscanf(p, "MemFree: %llu kB", &v) == 1)
				free_kb = v;
			const char *nl = strchr(p, '\n');
			if (!nl)
				break;
			p = nl + 1;
		}
		if (total_kb > 0) {
			uint64_t av = avail_kb ? avail_kb : free_kb;
			uint64_t used = (total_kb > av) ? (total_kb - av) : 0;
			out->mem_total_mb = total_kb / 1024ULL;
			out->mem_used_mb = used / 1024ULL;
		}
	}

	if (!sys_hwmon_dir)
		return;
	DIR *d = opendir(sys_hwmon_dir);
	if (!d)
		return;
	int cpu_temp_prio = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "hwmon", 5) != 0)
			continue;
		char p[PATH_MAX], name[64], val[64];
		int n = snprintf(p, sizeof(p), "%s/%s/name", sys_hwmon_dir, de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(p))
			continue;
		if (!read_small_file(p, name, sizeof(name)))
			continue;
		trim_tail(name);

		n = snprintf(p, sizeof(p), "%s/%s/temp1_input", sys_hwmon_dir, de->d_name);
		if (n > 0 && (size_t)n < sizeof(p) && read_small_file(p, val, sizeof(val))) {
			int mc = atoi(val);
			if (mc > 0 && mc < 150000) {
				if (strcmp(name, "coretemp") == 0 || strcmp(name, "k10temp") == 0 ||
				    strcmp(name, "zenpower") == 0 || strcmp(name, "cpu_thermal") == 0) {
					if (cpu_temp_prio < 2) {
						out->cpu_temp_mc = mc;
						cpu_temp_prio = 2;
					}
				} else if (strcmp(name, "acpitz") == 0) {
					if (cpu_temp_prio < 1) {
						out->cpu_temp_mc = mc;
						cpu_temp_prio = 1;
					}
				} else if (strcmp(name, "amdgpu") == 0 || strcmp(name, "nouveau") == 0 ||
					   strcmp(name, "i915") == 0 || strcmp(name, "xe") == 0 ||
					   strcmp(name, "nvidia") == 0) {
					if (out->gpu_temp_mc < 0)
						out->gpu_temp_mc = mc;
				}
			}
		}

		if (out->fan_rpm < 0) {
			n = snprintf(p, sizeof(p), "%s/%s/fan1_input", sys_hwmon_dir, de->d_name);
			if (n > 0 && (size_t)n < sizeof(p) && read_small_file(p, val, sizeof(val))) {
				int rpm = atoi(val);
				if (rpm >= 0 && rpm < 30000)
					out->fan_rpm = rpm;
			}
		}
	}
	closedir(d);
}

static int sample_cpu_pct(struct xnud_hostctl *hc)
{
	char buf[512];
	if (!read_small_file("/proc/stat", buf, sizeof(buf)))
		return -1;
	unsigned long long user = 0, nice = 0, sys = 0, idle = 0, iow = 0, irq = 0, sirq = 0, steal = 0;
	int n = sscanf(buf, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
		       &user, &nice, &sys, &idle, &iow, &irq, &sirq, &steal);
	if (n < 4)
		return -1;
	uint64_t id = idle + iow;
	uint64_t tot = user + nice + sys + idle + iow + irq + sirq + steal;
	int pct = -1;
	if (hc) {
		pthread_mutex_lock(&hc->mu);
		if (hc->prev_cpu_total > 0 && tot > hc->prev_cpu_total) {
			uint64_t dt = tot - hc->prev_cpu_total;
			uint64_t di = (id >= hc->prev_cpu_idle) ? (id - hc->prev_cpu_idle) : 0;
			pct = (int)(((dt > di ? (dt - di) : 0) * 100ULL + dt / 2ULL) / dt);
			if (pct > 100)
				pct = 100;
		}
		hc->prev_cpu_total = tot;
		hc->prev_cpu_idle = id;
		pthread_mutex_unlock(&hc->mu);
	}
	return pct;
}

static bool has_executable(const char *name)
{
	char p[128];
	static const char *dirs[] = { "/usr/bin", "/bin", "/usr/sbin", "/sbin" };
	for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
		snprintf(p, sizeof(p), "%s/%s", dirs[i], name);
		if (access(p, X_OK) == 0)
			return true;
	}
	return false;
}

static bool find_wifi_iface(char *out, size_t cap)
{
	return xnud_wifi_find_dev_path("/sys/class/net", out, cap, NULL);
}

static void probe_ipv4_for_ifaces(const char *wifi_dev, char *wifi_ip, size_t wifi_ip_cap,
				  char *eth_dev, size_t eth_dev_cap,
				  char *eth_ip, size_t eth_ip_cap, bool *eth_up)
{
	wifi_ip[0] = '\0';
	eth_dev[0] = '\0';
	eth_ip[0] = '\0';
	*eth_up = false;

	struct ifaddrs *ifas = NULL;
	if (getifaddrs(&ifas) != 0 || !ifas)
		return;
	for (struct ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
		if (!ifa->ifa_name || !ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
			continue;
		if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK))
			continue;
		if (strcmp(ifa->ifa_name, "xnu0") == 0)
			continue;
		char addr[INET_ADDRSTRLEN];
		const struct sockaddr_in *sin = (const struct sockaddr_in *)ifa->ifa_addr;
		if (!inet_ntop(AF_INET, &sin->sin_addr, addr, sizeof(addr)))
			continue;
		if (wifi_dev && wifi_dev[0] && strcmp(ifa->ifa_name, wifi_dev) == 0) {
			snprintf(wifi_ip, wifi_ip_cap, "%s", addr);
		} else if (!*eth_up) {
			/* Exclude virtual bridges/docker unless no physical NIC exists. */
			char wpath[PATH_MAX];
			snprintf(wpath, sizeof(wpath), "/sys/class/net/%s/wireless", ifa->ifa_name);
			if (access(wpath, F_OK) == 0)
				continue;
			snprintf(eth_dev, eth_dev_cap, "%s", ifa->ifa_name);
			snprintf(eth_ip, eth_ip_cap, "%s", addr);
			*eth_up = true;
		}
	}
	freeifaddrs(ifas);
}

static enum wifi_backend detect_wifi_backend(struct xnud_hostctl *hc)
{
	enum wifi_backend be = WIFI_BE_NONE;
	char wdev[64] = { 0 };
	find_wifi_iface(wdev, sizeof(wdev));

	if (has_executable("nmcli")) {
		char out[128];
		char *argv[] = { "nmcli", "-t", "-f", "RUNNING", "general", NULL };
		if (run_cmd_capture(argv, 2000, out, sizeof(out)) == 0 &&
		    strstr(out, "running") != NULL) {
			be = WIFI_BE_NMCLI;
		}
	}
	if (be == WIFI_BE_NONE && has_executable("iwctl")) {
		char out[256];
		char *argv[] = { "iwctl", "device", "list", NULL };
		if (run_cmd_capture(argv, 2000, out, sizeof(out)) == 0)
			be = WIFI_BE_IWD;
	}

	if (hc) {
		pthread_mutex_lock(&hc->mu);
		hc->wifi_be = be;
		snprintf(hc->wifi_dev, sizeof(hc->wifi_dev), "%s", wdev);
		pthread_mutex_unlock(&hc->mu);
	}
	return be;
}

static const char *wifi_be_name(enum wifi_backend be)
{
	switch (be) {
	case WIFI_BE_NMCLI: return "nmcli";
	case WIFI_BE_IWD:   return "iwd";
	default:            return "none";
	}
}

static bool nmcli_has_saved_ssid(const char *ssid)
{
	char out[8192];
	char *argv[] = { "nmcli", "-t", "-f", "NAME,TYPE", "connection", "show", NULL };
	if (run_cmd_capture(argv, 3000, out, sizeof(out)) != 0)
		return false;
	const char *p = out;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		char line[256];
		if (len >= sizeof(line))
			len = sizeof(line) - 1;
		memcpy(line, p, len);
		line[len] = '\0';
		char *sep = strrchr(line, ':');
		if (sep && strcmp(sep + 1, "802-11-wireless") == 0) {
			*sep = '\0';
			if (strcmp(line, ssid) == 0)
				return true;
		}
		if (!nl)
			break;
		p = nl + 1;
	}
	return false;
}

static void mark_nmcli_saved_networks(struct xnud_wifi_net *nets, size_t n)
{
	if (!n)
		return;
	char out[8192];
	char *argv[] = { "nmcli", "-t", "-f", "NAME,TYPE", "connection", "show", NULL };
	if (run_cmd_capture(argv, 3000, out, sizeof(out)) != 0)
		return;
	const char *p = out;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		char line[256];
		if (len >= sizeof(line))
			len = sizeof(line) - 1;
		memcpy(line, p, len);
		line[len] = '\0';
		char *sep = strrchr(line, ':');
		if (sep && strcmp(sep + 1, "802-11-wireless") == 0) {
			*sep = '\0';
			for (size_t i = 0; i < n; i++) {
				if (strcmp(nets[i].ssid, line) == 0)
					nets[i].saved = true;
			}
		}
		if (!nl)
			break;
		p = nl + 1;
	}
}

static bool nmcli_query_dev_status(bool *cmd_ok,
				   char *active_dev, size_t dev_cap,
				   char *active_conn, size_t conn_cap,
				   char active_devs[][64], size_t *active_count,
				   size_t max_devs, size_t *total_wifi_devs)
{
	char buf[2048];
	char *argv[] = {
		"nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION",
		"device", "status", NULL
	};
	int rc = run_cmd_capture(argv, 3000, buf, sizeof(buf));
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

static bool query_wifi_summary(enum wifi_backend be, const char *wdev,
			       bool *radio_on, bool *connected,
			       char *ssid, size_t ssid_cap, int *signal)
{
	*radio_on = false;
	*connected = false;
	ssid[0] = '\0';
	*signal = 0;

	if (be == WIFI_BE_NMCLI) {
		char out[8192];
		char *rargv[] = { "nmcli", "radio", "wifi", NULL };
		if (run_cmd_capture(rargv, 2000, out, sizeof(out)) == 0) {
			trim_tail(out);
			*radio_on = (strcmp(out, "enabled") == 0);
		}
		if (*radio_on) {
			bool status_ok = false;
			char active_conn[128] = "";
			bool dev_conn = nmcli_query_dev_status(&status_ok, NULL, 0,
							       active_conn, sizeof(active_conn),
							       NULL, NULL, 0, NULL);
			if (!status_ok || dev_conn) {
				char *sargv[] = { "nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY",
						  "device", "wifi", "list", "--rescan", "no", NULL };
				if (run_cmd_capture(sargv, 3000, out, sizeof(out)) == 0) {
					struct xnud_wifi_net nets[64];
					size_t n = xnud_hostctl_parse_nmcli_wifi(out, nets, 64);
					if (n > 0 && nets[0].connected) {
						*connected = true;
						snprintf(ssid, ssid_cap, "%s", nets[0].ssid);
						*signal = nets[0].signal;
					} else if (dev_conn && active_conn[0]) {
						for (size_t i = 0; i < n; i++) {
							if (strcmp(nets[i].ssid, active_conn) == 0) {
								*signal = nets[i].signal;
								break;
							}
						}
						*connected = true;
						snprintf(ssid, ssid_cap, "%s", active_conn);
						if (*signal <= 0)
							*signal = 70;
					}
				} else if (dev_conn && active_conn[0]) {
					*connected = true;
					snprintf(ssid, ssid_cap, "%s", active_conn);
					*signal = 70;
				}
			}
		}
		return true;
	}
	if (be == WIFI_BE_IWD && wdev && wdev[0]) {
		char out[2048];
		char *argv[] = { "iwctl", "station", (char *)wdev, "show", NULL };
		if (run_cmd_capture(argv, 2000, out, sizeof(out)) == 0) {
			*radio_on = true;
			const char *p = strstr(out, "Connected network");
			if (p) {
				p += strlen("Connected network");
				while (*p == ' ' || *p == '\t')
					p++;
				const char *nl = strchr(p, '\n');
				size_t len = nl ? (size_t)(nl - p) : strlen(p);
				if (len >= ssid_cap)
					len = ssid_cap - 1;
				memcpy(ssid, p, len);
				ssid[len] = '\0';
				trim_tail(ssid);
				if (ssid[0]) {
					*connected = true;
					*signal = 80;
				}
			}
		}
		return true;
	}
	return false;
}

static bool find_default_linux_grub_entry(char *entry_out, size_t cap)
{
	entry_out[0] = '\0';
	FILE *fp = fopen("/boot/grub/grub.cfg", "r");
	if (!fp)
		return false;
	char line[1024];
	while (fgets(line, sizeof(line), fp)) {
		if (strncmp(line, "menuentry ", 10) != 0)
			continue;
		if (strstr(line, "xnulinux") != NULL)
			continue;
		const char *id = strstr(line, "$menuentry_id_option '");
		if (id) {
			id += strlen("$menuentry_id_option '");
			const char *end = strchr(id, '\'');
			if (end && end > id) {
				size_t len = (size_t)(end - id);
				if (len >= cap)
					len = cap - 1;
				memcpy(entry_out, id, len);
				entry_out[len] = '\0';
				fclose(fp);
				return true;
			}
		}
		const char *q1 = strchr(line, '\'');
		const char *q2 = q1 ? strchr(q1 + 1, '\'') : NULL;
		if (q1 && q2 && q2 > q1 + 1) {
			size_t len = (size_t)(q2 - (q1 + 1));
			if (len >= cap)
				len = cap - 1;
			memcpy(entry_out, q1 + 1, len);
			entry_out[len] = '\0';
			fclose(fp);
			return true;
		}
	}
	fclose(fp);
	return false;
}

/* ---- RPC Dispatcher ---- */

static void send_err(struct jbuf *jb, long long id, const char *err)
{
	jb_fmt(jb, "{\"id\":%lld,\"ok\":false,\"err\":", id);
	jb_str(jb, err && err[0] ? err : "request failed");
	jb_raw(jb, "}\n");
}

void xnud_hostctl_handle_line(struct xnud_hostctl *hc, const char *req_line,
			      char *resp_buf, size_t resp_cap)
{
	struct jbuf jb;
	jb_init(&jb, resp_buf, resp_cap);

	long long id = 0;
	(void)json_get_int(req_line, "id", &id);

	char op[64];
	if (!json_get_string(req_line, "op", op, sizeof(op)) || !op[0]) {
		send_err(&jb, id, "missing op");
		return;
	}

	if (hc) {
		pthread_mutex_lock(&hc->mu);
		hc->req_count++;
		pthread_mutex_unlock(&hc->mu);
	}

	if (strcmp(op, "ping") == 0) {
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"version\":%u}\n", id, XNU_HOSTCTL_VERSION);
		return;
	}

	if (strcmp(op, "status") == 0) {
		struct xnud_telemetry tel;
		xnud_hostctl_collect_telemetry_paths("/proc/loadavg", "/proc/meminfo",
						     "/proc/uptime", "/sys/class/hwmon", &tel);
		tel.cpu_pct = sample_cpu_pct(hc);

		enum wifi_backend be = WIFI_BE_NONE;
		char wdev[64] = { 0 };
		if (hc) {
			pthread_mutex_lock(&hc->mu);
			be = hc->wifi_be;
			snprintf(wdev, sizeof(wdev), "%s", hc->wifi_dev);
			pthread_mutex_unlock(&hc->mu);
		}
		if (be == WIFI_BE_NONE)
			be = detect_wifi_backend(hc);
		find_wifi_iface(wdev, sizeof(wdev));

		char wifi_ip[64] = { 0 }, eth_dev[64] = { 0 }, eth_ip[64] = { 0 };
		bool eth_up = false;
		probe_ipv4_for_ifaces(wdev, wifi_ip, sizeof(wifi_ip),
				      eth_dev, sizeof(eth_dev), eth_ip, sizeof(eth_ip), &eth_up);

		bool radio_on = false, wifi_conn = false;
		char wifi_ssid[128] = { 0 };
		int wifi_sig = 0;
		if (wdev[0] && be != WIFI_BE_NONE)
			query_wifi_summary(be, wdev, &radio_on, &wifi_conn,
					   wifi_ssid, sizeof(wifi_ssid), &wifi_sig);

		char aud_sel[64] = "auto", aud_act[64] = "disabled";
		struct xnud_audio_device aud_devs[16];
		int naud = 0;
		if (hc && hc->audio) {
			xnud_audio_get_state(hc->audio, aud_sel, sizeof(aud_sel),
					     aud_act, sizeof(aud_act));
			naud = xnud_audio_list_outputs(hc->audio, aud_devs, 16);
		}

		struct xnud_disk_info disks[FKI_BUS_UAPI_EXTDISKS];
		int ndisks = (hc && hc->storage)
			     ? xnud_storage_list_attached(hc->storage, disks, FKI_BUS_UAPI_EXTDISKS)
			     : 0;

		struct xnud_power_snapshot pwr;
		xnud_power_get_snapshot(hc ? hc->power : NULL, &pwr);
		if (hc && hc->power)
			xnud_power_push_telemetry(hc->power);

		bool can_grub = has_executable("grub-reboot");
		bool can_rescue = hc ? hc->can_rescue : false;

		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"host\":{\"cpu_pct\":%d,\"load1\":%.2f,"
			    "\"mem_used_mb\":%llu,\"mem_total_mb\":%llu,"
			    "\"cpu_temp_c\":%.1f,\"gpu_temp_c\":%.1f,"
			    "\"fan_rpm\":%d,\"uptime_s\":%llu},\"net\":{\"backend\":",
		       id, tel.cpu_pct, tel.load1,
		       (unsigned long long)tel.mem_used_mb,
		       (unsigned long long)tel.mem_total_mb,
		       tel.cpu_temp_mc >= 0 ? (double)tel.cpu_temp_mc / 1000.0 : -1.0,
		       tel.gpu_temp_mc >= 0 ? (double)tel.gpu_temp_mc / 1000.0 : -1.0,
		       tel.fan_rpm, (unsigned long long)tel.uptime_s);
		jb_str(&jb, wifi_be_name(be));
		jb_raw(&jb, ",\"wifi_dev\":");
		jb_str(&jb, wdev);
		jb_fmt(&jb, ",\"wifi_enabled\":%s,\"wifi_connected\":%s,\"wifi_ssid\":",
		       radio_on ? "true" : "false", wifi_conn ? "true" : "false");
		jb_str(&jb, wifi_ssid);
		jb_fmt(&jb, ",\"wifi_signal\":%d,\"wifi_ip\":", wifi_sig);
		jb_str(&jb, wifi_ip);
		jb_fmt(&jb, ",\"eth_connected\":%s,\"eth_dev\":", eth_up ? "true" : "false");
		jb_str(&jb, eth_dev);
		jb_raw(&jb, ",\"eth_ip\":");
		jb_str(&jb, eth_ip);
		jb_raw(&jb, "},\"audio\":{\"selected\":");
		jb_str(&jb, aud_sel);
		jb_raw(&jb, ",\"active\":");
		jb_str(&jb, aud_act);
		jb_raw(&jb, ",\"devices\":[{\"id\":\"auto\",\"name\":\"Automatic (USB Priority)\",\"usb\":false}");
		for (int i = 0; i < naud; i++) {
			jb_raw(&jb, ",{\"id\":");
			jb_str(&jb, aud_devs[i].id);
			jb_raw(&jb, ",\"name\":");
			jb_str(&jb, aud_devs[i].name);
			jb_fmt(&jb, ",\"usb\":%s}", aud_devs[i].is_usb ? "true" : "false");
		}
		jb_raw(&jb, "]},\"disks\":[");
		for (int i = 0; i < ndisks; i++) {
			jb_fmt(&jb, "%s{\"slot\":%u,\"size_mb\":%llu,\"ro\":%s,\"path\":",
			       i ? "," : "", disks[i].slot,
			       (unsigned long long)disks[i].size_mb,
			       disks[i].readonly ? "true" : "false");
			jb_str(&jb, disks[i].path);
			jb_raw(&jb, ",\"vendor\":");
			jb_str(&jb, disks[i].vendor);
			jb_raw(&jb, ",\"model\":");
			jb_str(&jb, disks[i].model);
			jb_ch(&jb, '}');
		}
		jb_fmt(&jb, "],\"power\":{\"ac\":%s,\"battery\":%s,\"pct\":%d,\"charging\":%s},"
			    "\"can_rescue\":%s,\"can_reboot_linux\":%s}\n",
		       pwr.ac_online ? "true" : "false",
		       pwr.has_battery ? "true" : "false",
		       pwr.bat_capacity,
		       pwr.charging ? "true" : "false",
		       can_rescue ? "true" : "false",
		       can_grub ? "true" : "false");
		return;
	}

	if (strcmp(op, "wifi_scan") == 0) {
		bool rescan = true;
		(void)json_get_bool(req_line, "rescan", &rescan);

		enum wifi_backend be = detect_wifi_backend(hc);
		char wdev[64] = { 0 };
		find_wifi_iface(wdev, sizeof(wdev));
		if (be == WIFI_BE_NONE || !wdev[0]) {
			send_err(&jb, id, "no host Wi-Fi adapter or manager available");
			return;
		}

		struct xnud_wifi_net nets[48];
		size_t nnets = 0;
		bool radio_on = true;
		char cmd_out[16384];

		if (be == WIFI_BE_NMCLI) {
			char rbuf[64];
			char *rargv[] = { "nmcli", "radio", "wifi", NULL };
			if (run_cmd_capture(rargv, 2000, rbuf, sizeof(rbuf)) == 0) {
				trim_tail(rbuf);
				radio_on = (strcmp(rbuf, "enabled") == 0);
			}
			if (radio_on) {
				char *argv[] = { "nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY",
						 "device", "wifi", "list", "--rescan",
						 rescan ? "yes" : "no", NULL };
				int rc = run_cmd_capture(argv, 10000, cmd_out, sizeof(cmd_out));
				if (rc != 0 && rescan) {
					/* Fallback to cached scan results if device is busy scanning. */
					argv[8] = "no";
					rc = run_cmd_capture(argv, 4000, cmd_out, sizeof(cmd_out));
				}
				if (rc != 0) {
					trim_tail(cmd_out);
					send_err(&jb, id, cmd_out[0] ? cmd_out : "nmcli scan failed");
					return;
				}
				nnets = xnud_hostctl_parse_nmcli_wifi(cmd_out, nets, 48);
				mark_nmcli_saved_networks(nets, nnets);
				bool st_ok = false;
				if (!nmcli_query_dev_status(&st_ok, NULL, 0, NULL, 0, NULL, NULL, 0, NULL) && st_ok) {
					for (size_t i = 0; i < nnets; i++)
						nets[i].connected = false;
				}
			}
		} else if (be == WIFI_BE_IWD) {
			if (rescan) {
				char *sargv[] = { "iwctl", "station", wdev, "scan", NULL };
				(void)run_cmd_capture(sargv, 5000, cmd_out, sizeof(cmd_out));
			}
			char *largv[] = { "iwctl", "station", wdev, "get-networks", NULL };
			int rc = run_cmd_capture(largv, 5000, cmd_out, sizeof(cmd_out));
			if (rc != 0) {
				trim_tail(cmd_out);
				send_err(&jb, id, cmd_out[0] ? cmd_out : "iwctl get-networks failed");
				return;
			}
			nnets = xnud_hostctl_parse_iwctl_wifi(cmd_out, nets, 48);
		}

		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"backend\":", id);
		jb_str(&jb, wifi_be_name(be));
		jb_raw(&jb, ",\"wifi_dev\":");
		jb_str(&jb, wdev);
		jb_fmt(&jb, ",\"wifi_enabled\":%s,\"networks\":[", radio_on ? "true" : "false");
		for (size_t i = 0; i < nnets; i++) {
			jb_fmt(&jb, "%s{\"ssid\":", i ? "," : "");
			jb_str(&jb, nets[i].ssid);
			jb_fmt(&jb, ",\"signal\":%d,\"security\":", nets[i].signal);
			jb_str(&jb, nets[i].security);
			jb_fmt(&jb, ",\"connected\":%s,\"saved\":%s}",
			       nets[i].connected ? "true" : "false",
			       nets[i].saved ? "true" : "false");
		}
		jb_raw(&jb, "]}\n");
		return;
	}

	if (strcmp(op, "wifi_connect") == 0) {
		char ssid[128] = { 0 }, pass[128] = { 0 };
		if (!json_get_string(req_line, "ssid", ssid, sizeof(ssid)) || !valid_wifi_str(ssid, false)) {
			send_err(&jb, id, "invalid SSID");
			return;
		}
		(void)json_get_string(req_line, "password", pass, sizeof(pass));
		if (!valid_wifi_str(pass, true)) {
			send_err(&jb, id, "invalid password");
			return;
		}

		enum wifi_backend be = detect_wifi_backend(hc);
		char wdev[64] = { 0 };
		find_wifi_iface(wdev, sizeof(wdev));
		if (be == WIFI_BE_NONE || !wdev[0]) {
			send_err(&jb, id, "no host Wi-Fi adapter or manager available");
			return;
		}

		char cmd_out[1024];
		int rc = -1;
		if (be == WIFI_BE_NMCLI) {
			if (!pass[0] && nmcli_has_saved_ssid(ssid)) {
				char *argv[] = { "nmcli", "connection", "up", "id", ssid, NULL };
				rc = run_cmd_capture(argv, 15000, cmd_out, sizeof(cmd_out));
			} else if (pass[0]) {
				char *argv[] = { "nmcli", "device", "wifi", "connect", ssid,
						 "password", pass, "ifname", wdev, NULL };
				rc = run_cmd_capture(argv, 15000, cmd_out, sizeof(cmd_out));
			} else {
				char *argv[] = { "nmcli", "device", "wifi", "connect", ssid,
						 "ifname", wdev, NULL };
				rc = run_cmd_capture(argv, 15000, cmd_out, sizeof(cmd_out));
			}
		} else if (be == WIFI_BE_IWD) {
			if (pass[0]) {
				char *argv[] = { "iwctl", "--passphrase", pass,
						 "station", wdev, "connect", ssid, NULL };
				rc = run_cmd_capture(argv, 15000, cmd_out, sizeof(cmd_out));
			} else {
				char *argv[] = { "iwctl", "station", wdev, "connect", ssid, NULL };
				rc = run_cmd_capture(argv, 15000, cmd_out, sizeof(cmd_out));
			}
		}
		memset(pass, 0, sizeof(pass));
		if (rc != 0) {
			trim_tail(cmd_out);
			send_err(&jb, id, cmd_out[0] ? cmd_out : "Wi-Fi connection failed");
			return;
		}
		char wifi_ip[64] = { 0 }, eth_dev[64] = { 0 }, eth_ip[64] = { 0 };
		bool eth_up = false;
		probe_ipv4_for_ifaces(wdev, wifi_ip, sizeof(wifi_ip),
				      eth_dev, sizeof(eth_dev), eth_ip, sizeof(eth_ip), &eth_up);
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"ssid\":", id);
		jb_str(&jb, ssid);
		jb_raw(&jb, ",\"ip\":");
		jb_str(&jb, wifi_ip);
		jb_raw(&jb, "}\n");
		xnud_log("hostctl", "Wi-Fi connected to '%s' on %s (ip=%s)",
			 ssid, wdev, wifi_ip[0] ? wifi_ip : "pending");
		if (hc)
			xnud_wifi_notify_link_change(hc->wifi);
		return;
	}

	if (strcmp(op, "wifi_disconnect") == 0) {
		enum wifi_backend be = detect_wifi_backend(hc);
		char wdev[64] = { 0 };
		find_wifi_iface(wdev, sizeof(wdev));
		if (be == WIFI_BE_NONE || !wdev[0]) {
			send_err(&jb, id, "no host Wi-Fi adapter available");
			return;
		}
		char cmd_out[512];
		int rc = -1;
		if (be == WIFI_BE_NMCLI) {
			bool status_ok = false;
			char devs[8][64];
			size_t ndev = 0, total_wifi = 0;
			(void)nmcli_query_dev_status(&status_ok, NULL, 0, NULL, 0,
						     devs, &ndev, 8, &total_wifi);
			if (status_ok) {
				rc = 0;
				for (size_t i = 0; i < ndev; i++) {
					char *argv[] = { "nmcli", "device", "disconnect", devs[i], NULL };
					int drc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
					if (drc != 0)
						rc = drc;
				}
				if (rc == 0 && total_wifi >= 2 && ndev > 0) {
					size_t ndev2 = 0;
					(void)nmcli_query_dev_status(&status_ok, NULL, 0, NULL, 0,
								     devs, &ndev2, 8, NULL);
					for (size_t i = 0; status_ok && i < ndev2; i++) {
						char *argv[] = { "nmcli", "device", "disconnect", devs[i], NULL };
						(void)run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
					}
				}
			} else {
				char *argv[] = { "nmcli", "device", "disconnect", wdev, NULL };
				rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
			}
		} else {
			char *argv[] = { "iwctl", "station", wdev, "disconnect", NULL };
			rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
		}
		if (rc != 0) {
			trim_tail(cmd_out);
			send_err(&jb, id, cmd_out[0] ? cmd_out : "disconnect failed");
			return;
		}
		if (hc)
			xnud_wifi_notify_link_change(hc->wifi);
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true}\n", id);
		return;
	}

	if (strcmp(op, "wifi_forget") == 0) {
		char ssid[128] = { 0 };
		if (!json_get_string(req_line, "ssid", ssid, sizeof(ssid)) || !valid_wifi_str(ssid, false)) {
			send_err(&jb, id, "invalid SSID");
			return;
		}
		enum wifi_backend be = detect_wifi_backend(hc);
		char cmd_out[512];
		int rc = -1;
		if (be == WIFI_BE_NMCLI) {
			char *argv[] = { "nmcli", "connection", "delete", "id", ssid, NULL };
			rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
		} else if (be == WIFI_BE_IWD) {
			char *argv[] = { "iwctl", "known-networks", ssid, "forget", NULL };
			rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
		} else {
			send_err(&jb, id, "no Wi-Fi manager available");
			return;
		}
		if (rc != 0) {
			trim_tail(cmd_out);
			send_err(&jb, id, cmd_out[0] ? cmd_out : "forget failed");
			return;
		}
		if (hc)
			xnud_wifi_notify_link_change(hc->wifi);
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true}\n", id);
		return;
	}

	if (strcmp(op, "wifi_radio") == 0) {
		bool enabled = true;
		if (!json_get_bool(req_line, "enabled", &enabled)) {
			send_err(&jb, id, "missing enabled boolean");
			return;
		}
		enum wifi_backend be = detect_wifi_backend(hc);
		char wdev[64] = { 0 };
		find_wifi_iface(wdev, sizeof(wdev));
		char cmd_out[512];
		int rc = -1;
		if (be == WIFI_BE_NMCLI) {
			char *argv[] = { "nmcli", "radio", "wifi", enabled ? "on" : "off", NULL };
			rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
		} else if (be == WIFI_BE_IWD && wdev[0]) {
			char *argv[] = { "iwctl", "device", wdev, "set-property", "Powered",
					 enabled ? "on" : "off", NULL };
			rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
		} else {
			send_err(&jb, id, "no Wi-Fi manager available");
			return;
		}
		if (rc != 0) {
			trim_tail(cmd_out);
			send_err(&jb, id, cmd_out[0] ? cmd_out : "radio toggle failed");
			return;
		}
		if (hc)
			xnud_wifi_notify_link_change(hc->wifi);
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"enabled\":%s}\n", id, enabled ? "true" : "false");
		return;
	}

	if (strcmp(op, "audio_set") == 0) {
		char dev[64] = { 0 };
		if (!json_get_string(req_line, "device", dev, sizeof(dev))) {
			send_err(&jb, id, "missing device");
			return;
		}
		char ebuf[128] = { 0 };
		if (!hc || !hc->audio) {
			send_err(&jb, id, "audio bridge disabled");
			return;
		}
		if (xnud_audio_set_output(hc->audio, dev, ebuf, sizeof(ebuf)) != 0) {
			send_err(&jb, id, ebuf);
			return;
		}
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"device\":", id);
		jb_str(&jb, dev[0] ? dev : "auto");
		jb_raw(&jb, "}\n");
		return;
	}

	if (strcmp(op, "disk_eject") == 0) {
		long long slot = -1;
		if (!json_get_int(req_line, "slot", &slot) || slot < 0 || slot >= FKI_BUS_UAPI_EXTDISKS) {
			send_err(&jb, id, "invalid slot");
			return;
		}
		char ebuf[128] = { 0 };
		if (!hc || !hc->storage) {
			send_err(&jb, id, "storage bridge disabled");
			return;
		}
		if (xnud_storage_detach_manual(hc->storage, (int)slot, ebuf, sizeof(ebuf)) != 0) {
			send_err(&jb, id, ebuf);
			return;
		}
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"slot\":%lld}\n", id, slot);
		return;
	}

	if (strcmp(op, "rescue_console") == 0) {
		if (!hc || !hc->can_rescue) {
			send_err(&jb, id, "rescue console switch not configured");
			return;
		}
		pthread_mutex_lock(&hc->mu);
		hc->pending_action = XNUD_HOSTCTL_ACT_RESCUE_CONSOLE;
		pthread_mutex_unlock(&hc->mu);
		uint8_t b = 1;
		ssize_t w = write(hc->act_pipe[1], &b, 1);
		(void)w;
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true}\n", id);
		return;
	}

	if (strcmp(op, "reboot_linux") == 0) {
		if (!has_executable("grub-reboot")) {
			send_err(&jb, id, "grub-reboot not available on host");
			return;
		}
		char entry[256] = { 0 };
		if (!find_default_linux_grub_entry(entry, sizeof(entry)))
			snprintf(entry, sizeof(entry), "0");
		char cmd_out[512];
		char *argv[] = { "grub-reboot", entry, NULL };
		int rc = run_cmd_capture(argv, 5000, cmd_out, sizeof(cmd_out));
		if (rc != 0) {
			trim_tail(cmd_out);
			send_err(&jb, id, cmd_out[0] ? cmd_out : "grub-reboot failed");
			return;
		}
		xnud_log("hostctl", "armed grub-reboot next boot -> %s", entry);
		jb_fmt(&jb, "{\"id\":%lld,\"ok\":true,\"entry\":", id);
		jb_str(&jb, entry);
		jb_raw(&jb, "}\n");
		return;
	}

	send_err(&jb, id, "unknown op");
}

/* ---- /dev/xnu-chan1 Worker Thread ---- */

static bool write_all_chan(int fd, int wake_rfd, int *stop_flag, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len && !__atomic_load_n(stop_flag, __ATOMIC_ACQUIRE)) {
		ssize_t w = write(fd, buf + off, len - off);
		if (w > 0) {
			off += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			struct pollfd pfds[2] = {
				{ .fd = fd, .events = POLLOUT },
				{ .fd = wake_rfd, .events = POLLIN },
			};
			int pr = poll(pfds, 2, 2000);
			if (pr <= 0)
				return false;
			if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))
				return false;
			continue;
		}
		return false;
	}
	return off == len;
}

static void drain_pipe(int fd)
{
	uint8_t tmp[64];
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
}

static void *hostctl_thread(void *arg)
{
	struct xnud_hostctl *hc = arg;
	(void)detect_wifi_backend(hc);
	(void)sample_cpu_pct(hc);

	char *in_buf = malloc(XNU_HOSTCTL_MAX_LINE);
	char *out_buf = malloc(XNU_HOSTCTL_MAX_LINE);
	if (!in_buf || !out_buf) {
		free(in_buf);
		free(out_buf);
		return NULL;
	}

	int chan_fd = -1;
	size_t in_len = 0;

	while (!__atomic_load_n(&hc->stop_flag, __ATOMIC_ACQUIRE)) {
		if (chan_fd < 0) {
			chan_fd = open(hc->chan_path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
			if (chan_fd < 0) {
				struct pollfd pfd = { .fd = hc->wake[0], .events = POLLIN };
				if (poll(&pfd, 1, 500) > 0)
					drain_pipe(hc->wake[0]);
				continue;
			}
			in_len = 0;
			pthread_mutex_lock(&hc->mu);
			hc->chan_open = true;
			pthread_mutex_unlock(&hc->mu);
			xnud_log("hostctl", "listening on %s (backend=%s)",
				 hc->chan_path, wifi_be_name(hc->wifi_be));
		}

		struct pollfd pfds[2] = {
			{ .fd = chan_fd, .events = POLLIN },
			{ .fd = hc->wake[0], .events = POLLIN },
		};
		int pr = poll(pfds, 2, -1);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (pfds[1].revents & POLLIN)
			drain_pipe(hc->wake[0]);
		if (__atomic_load_n(&hc->stop_flag, __ATOMIC_ACQUIRE))
			break;

		if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			bool need_reopen = false;
			for (;;) {
				if (in_len + 1 >= XNU_HOSTCTL_MAX_LINE) {
					/* Drop oversized malformed line cleanly. */
					in_len = 0;
				}
				ssize_t r = read(chan_fd, in_buf + in_len,
						 XNU_HOSTCTL_MAX_LINE - 1 - in_len);
				if (r > 0) {
					in_len += (size_t)r;
					in_buf[in_len] = '\0';
					pthread_mutex_lock(&hc->mu);
					hc->peer_seen = true;
					pthread_mutex_unlock(&hc->mu);

					char *nl;
					while ((nl = memchr(in_buf, '\n', in_len)) != NULL) {
						*nl = '\0';
						if (nl > in_buf && nl[-1] == '\r')
							nl[-1] = '\0';
						if (in_buf[0] != '\0') {
							xnud_hostctl_handle_line(hc, in_buf, out_buf,
										 XNU_HOSTCTL_MAX_LINE);
							if (!write_all_chan(chan_fd, hc->wake[0],
									    &hc->stop_flag, out_buf,
									    strlen(out_buf))) {
								need_reopen = true;
								break;
							}
						}
						size_t consumed = (size_t)(nl - in_buf) + 1;
						in_len -= consumed;
						if (in_len > 0)
							memmove(in_buf, nl + 1, in_len);
						in_buf[in_len] = '\0';
					}
					if (need_reopen)
						break;
				} else if (r == 0) {
					need_reopen = true;
					break;
				} else if (errno == EAGAIN || errno == EWOULDBLOCK) {
					break;
				} else if (errno == EINTR) {
					continue;
				} else {
					need_reopen = true;
					break;
				}
			}
			if (need_reopen || (pfds[0].revents & (POLLERR | POLLNVAL))) {
				close(chan_fd);
				chan_fd = -1;
				in_len = 0;
				pthread_mutex_lock(&hc->mu);
				hc->chan_open = false;
				hc->peer_seen = false;
				pthread_mutex_unlock(&hc->mu);
			}
		}
	}

	if (chan_fd >= 0) {
		close(chan_fd);
		pthread_mutex_lock(&hc->mu);
		hc->chan_open = false;
		pthread_mutex_unlock(&hc->mu);
	}
	free(in_buf);
	free(out_buf);
	return NULL;
}

struct xnud_hostctl *xnud_hostctl_start(const struct xnud_config *cfg,
					struct xnud_audio *audio,
					struct xnud_storage *storage,
					struct xnud_power *power,
					struct xnud_wifi *wifi)
{
	const char *path = (cfg && cfg->hostctl_chan_path) ? cfg->hostctl_chan_path : XNU_HOSTCTL_HOST_DEV;
	if (!path[0] || strcmp(path, "none") == 0)
		return NULL;

	struct xnud_hostctl *hc = calloc(1, sizeof(*hc));
	if (!hc)
		return NULL;
	snprintf(hc->chan_path, sizeof(hc->chan_path), "%s", path);
	hc->audio = audio;
	hc->storage = storage;
	hc->power = power;
	hc->wifi = wifi;
	hc->can_rescue = (cfg && cfg->hotkey_pid > 0);
	hc->wake[0] = hc->wake[1] = -1;
	hc->act_pipe[0] = hc->act_pipe[1] = -1;
	pthread_mutex_init(&hc->mu, NULL);

	if (pipe2(hc->wake, O_NONBLOCK | O_CLOEXEC) < 0 ||
	    pipe2(hc->act_pipe, O_NONBLOCK | O_CLOEXEC) < 0) {
		xnud_hostctl_stop(hc);
		return NULL;
	}
	if (pthread_create(&hc->tid, NULL, hostctl_thread, hc) != 0) {
		xnud_hostctl_stop(hc);
		return NULL;
	}
	hc->started = true;
	return hc;
}

void xnud_hostctl_stop(struct xnud_hostctl *hc)
{
	if (!hc)
		return;
	__atomic_store_n(&hc->stop_flag, 1, __ATOMIC_RELEASE);
	if (hc->wake[1] >= 0) {
		uint8_t b = 1;
		ssize_t w = write(hc->wake[1], &b, 1);
		(void)w;
	}
	if (hc->started) {
		pthread_join(hc->tid, NULL);
		hc->started = false;
	}
	if (hc->wake[0] >= 0) close(hc->wake[0]);
	if (hc->wake[1] >= 0) close(hc->wake[1]);
	if (hc->act_pipe[0] >= 0) close(hc->act_pipe[0]);
	if (hc->act_pipe[1] >= 0) close(hc->act_pipe[1]);
	pthread_mutex_destroy(&hc->mu);
	free(hc);
}

void xnud_hostctl_notify_guest_ready(struct xnud_hostctl *hc)
{
	if (!hc || hc->wake[1] < 0)
		return;
	uint8_t b = 1;
	ssize_t w = write(hc->wake[1], &b, 1);
	(void)w;
}

int xnud_hostctl_action_fd(const struct xnud_hostctl *hc)
{
	return hc ? hc->act_pipe[0] : -1;
}

enum xnud_hostctl_action xnud_hostctl_take_action(struct xnud_hostctl *hc)
{
	if (!hc)
		return XNUD_HOSTCTL_ACT_NONE;
	drain_pipe(hc->act_pipe[0]);
	pthread_mutex_lock(&hc->mu);
	enum xnud_hostctl_action act = hc->pending_action;
	hc->pending_action = XNUD_HOSTCTL_ACT_NONE;
	pthread_mutex_unlock(&hc->mu);
	return act;
}

void xnud_hostctl_format_status(const struct xnud_hostctl *hc, char *buf, size_t cap)
{
	if (!hc) {
		snprintf(buf, cap, "disabled");
		return;
	}
	struct xnud_hostctl *m = (struct xnud_hostctl *)hc;
	pthread_mutex_lock(&m->mu);
	snprintf(buf, cap, "chan=%s open=%d connected=%d wifi=%s(%s) reqs=%llu",
		 m->chan_path,
		 m->chan_open ? 1 : 0,
		 m->peer_seen ? 1 : 0,
		 wifi_be_name(m->wifi_be),
		 m->wifi_dev[0] ? m->wifi_dev : "none",
		 (unsigned long long)m->req_count);
	pthread_mutex_unlock(&m->mu);
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_input.c: Event-driven Linux evdev keyboard/mouse/touchpad capture
 * with live USB/Bluetooth hotplug and multi-touch macOS gesture translation.
 *
 * Forwards 8-byte Linux evdev tuples via /dev/fki-bus (FKI_BUS_INPUT_WRITE,
 * fki-ko/fki_bus.c), falling back to /dev/xnu-input.
 * Integrates directly into xnud's main epoll loop and reacts immediately to
 * NETLINK_KOBJECT_UEVENT input add/remove events without periodic /dev/input
 * polling.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "xnud.h"

/* Matches kexts/XnuInput/XnuInput.cpp 8-byte record */
struct xnu_ev {
	uint16_t type;
	uint16_t code;
	int32_t value;
};

#define MAX_EVDEVS   32
#define MAX_MT_SLOTS 5
#define MAX_PENDING  16
#define BIT_TEST(arr, bit) ((arr[(bit) / 8] >> ((bit) % 8)) & 1)

struct mt_slot {
	bool active;
	bool has_prev;
	int32_t x, y;
	int32_t prev_x, prev_y;
};

struct evdev_node {
	int fd;
	char path[64];
	char name[64];
	bool is_abs;
	bool is_touchpad;
	bool is_mt;
	int32_t abs_min_x, abs_max_x;
	int32_t abs_min_y, abs_max_y;
	int cur_slot;
	struct mt_slot slots[MAX_MT_SLOTS];
	int prev_fingers;
	uint64_t touch_down_ms;
	double tap_travel;
	int max_tap_fingers;
	double scroll_acc_x, scroll_acc_y;
	double pinch_base_dist;
	double swipe_acc_x, swipe_acc_y;
	bool swipe_fired;
	bool phys_right_active;
};

struct pending_evdev {
	char path[64];
	int retries_left;
};

struct xnud_input {
	int epfd;
	int out_fd;
	char sink_path[128];
	struct evdev_node devs[MAX_EVDEVS];
	int ndevs;
	struct pending_evdev pending[MAX_PENDING];
	int npending;
	double ptr_x, ptr_y;
	uint32_t scr_w, scr_h;
	bool lctrl, rctrl, lalt, ralt;
	bool grab;
	bool rel_mouse;
	bool cfg_rel_mouse;
	bool natural_scroll;
	bool suspended;
	bool use_bus_ioctl;
};

static uint64_t isqrt64(uint64_t v)
{
	uint64_t r = 0, bit = 1ULL << 62;
	while (bit > v)
		bit >>= 2;
	while (bit) {
		if (v >= r + bit) {
			v -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

static bool is_usable_evdev(int fd, struct evdev_node *out)
{
	uint8_t ev_bits[(EV_MAX + 7) / 8] = {0};
	uint8_t key_bits[(KEY_MAX + 7) / 8] = {0};
	uint8_t rel_bits[(REL_MAX + 7) / 8] = {0};
	uint8_t abs_bits[(ABS_MAX + 7) / 8] = {0};
	uint8_t prop_bits[(INPUT_PROP_MAX + 7) / 8] = {0};

	if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0)
		return false;
	(void)ioctl(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits);
	if (ioctl(fd, EVIOCGNAME(sizeof(out->name) - 1), out->name) < 0)
		snprintf(out->name, sizeof(out->name), "evdev");
	out->name[sizeof(out->name) - 1] = '\0';

	bool has_kbd = false, has_rel = false, has_abs = false, has_media = false;
	if (BIT_TEST(ev_bits, EV_KEY) &&
	    ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0) {
		if (BIT_TEST(key_bits, KEY_A) && BIT_TEST(key_bits, KEY_ENTER))
			has_kbd = true;
		if (BIT_TEST(key_bits, KEY_VOLUMEUP) || BIT_TEST(key_bits, KEY_MUTE) ||
		    BIT_TEST(key_bits, KEY_PLAYPAUSE) || BIT_TEST(key_bits, KEY_BRIGHTNESSUP))
			has_media = true;
	}
	if (BIT_TEST(ev_bits, EV_REL) &&
	    ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel_bits)), rel_bits) >= 0) {
		if (BIT_TEST(rel_bits, REL_X) && BIT_TEST(rel_bits, REL_Y))
			has_rel = true;
	}
	if (BIT_TEST(ev_bits, EV_ABS) &&
	    ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
		bool mt = BIT_TEST(abs_bits, ABS_MT_POSITION_X) &&
			  BIT_TEST(abs_bits, ABS_MT_POSITION_Y) &&
			  BIT_TEST(abs_bits, ABS_MT_TRACKING_ID);
		bool tp = BIT_TEST(prop_bits, INPUT_PROP_POINTER) ||
			  BIT_TEST(key_bits, BTN_TOOL_FINGER) ||
			  BIT_TEST(key_bits, BTN_TOOL_DOUBLETAP);
		if (mt && tp) {
			struct input_absinfo ax, ay;
			if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) >= 0 &&
			    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) >= 0 &&
			    ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
				out->is_touchpad = true;
				out->is_mt = true;
				out->abs_min_x = ax.minimum;
				out->abs_max_x = ax.maximum;
				out->abs_min_y = ay.minimum;
				out->abs_max_y = ay.maximum;
				has_abs = true;
			}
		} else if (BIT_TEST(abs_bits, ABS_X) && BIT_TEST(abs_bits, ABS_Y) &&
			   BIT_TEST(key_bits, BTN_LEFT)) {
			struct input_absinfo ax, ay;
			if (ioctl(fd, EVIOCGABS(ABS_X), &ax) >= 0 &&
			    ioctl(fd, EVIOCGABS(ABS_Y), &ay) >= 0 &&
			    ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
				out->is_abs = true;
				out->abs_min_x = ax.minimum;
				out->abs_max_x = ax.maximum;
				out->abs_min_y = ay.minimum;
				out->abs_max_y = ay.maximum;
				has_abs = true;
			}
		}
	}
	return has_kbd || has_media || has_rel || has_abs;
}

static void remove_dev_at(struct xnud_input *in, int idx)
{
	struct evdev_node *n = &in->devs[idx];
	if (in->epfd >= 0)
		xnud_ep_del(in->epfd, n->fd);
	if (in->grab)
		(void)ioctl(n->fd, EVIOCGRAB, (void *)0);
	close(n->fd);
	in->devs[idx] = in->devs[in->ndevs - 1];
	in->ndevs--;
	/* Clear modifier latch so unplugging a keyboard while holding Ctrl/Alt cannot stick. */
	in->lctrl = in->rctrl = in->lalt = in->ralt = false;
}

/* Returns: 1 = opened/already open, 0 = unusable/ignored, -1 = transient open failure (ENOENT/EACCES) */
static int try_add_evdev(struct xnud_input *in, const char *path, bool log_hotplug)
{
	if (in->suspended || in->ndevs >= MAX_EVDEVS)
		return 0;
	for (int i = 0; i < in->ndevs; i++) {
		if (strcmp(in->devs[i].path, path) == 0)
			return 1;
	}
	int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		if (errno == ENOENT || errno == EACCES)
			return -1;
		return 0;
	}
	struct evdev_node node;
	memset(&node, 0, sizeof(node));
	node.fd = fd;
	snprintf(node.path, sizeof(node.path), "%s", path);
	if (!is_usable_evdev(fd, &node)) {
		close(fd);
		return 0;
	}
	if (in->grab)
		(void)ioctl(fd, EVIOCGRAB, (void *)1);
	if (in->epfd >= 0 && xnud_ep_add(in->epfd, fd, EPOLLIN, XNUD_EP_EVDEV) < 0) {
		if (in->grab)
			(void)ioctl(fd, EVIOCGRAB, (void *)0);
		close(fd);
		return 0;
	}
	in->devs[in->ndevs++] = node;
	if (log_hotplug)
		xnud_log("input", "hotplug attached %s (%s)%s", node.path, node.name,
			 node.is_touchpad ? " [touchpad]" : "");
	return 1;
}

static void queue_pending(struct xnud_input *in, const char *path)
{
	for (int i = 0; i < in->npending; i++) {
		if (strcmp(in->pending[i].path, path) == 0) {
			in->pending[i].retries_left = 10;
			return;
		}
	}
	if (in->npending >= MAX_PENDING)
		return;
	snprintf(in->pending[in->npending].path, sizeof(in->pending[0].path), "%s", path);
	in->pending[in->npending].retries_left = 10;
	in->npending++;
}

static void drop_pending(struct xnud_input *in, const char *path)
{
	for (int i = 0; i < in->npending; i++) {
		if (strcmp(in->pending[i].path, path) == 0) {
			in->pending[i] = in->pending[in->npending - 1];
			in->npending--;
			return;
		}
	}
}

struct xnud_input *xnud_input_create(int epfd, uint32_t scr_w, uint32_t scr_h,
				     bool grab, bool rel_mouse, bool natural_scroll)
{
	struct xnud_input *in = calloc(1, sizeof(*in));
	if (!in)
		return NULL;
	in->epfd = epfd;
	in->out_fd = -1;
	in->scr_w = scr_w ? scr_w : 1920;
	in->scr_h = scr_h ? scr_h : 1080;
	in->ptr_x = (double)in->scr_w / 2.0;
	in->ptr_y = (double)in->scr_h / 2.0;
	in->grab = grab;
	in->rel_mouse = rel_mouse;
	in->cfg_rel_mouse = rel_mouse;
	in->natural_scroll = natural_scroll;
	return in;
}

void xnud_input_open_sink(struct xnud_input *in, const char *input_path)
{
	if (!in)
		return;
	if (in->out_fd >= 0) {
		close(in->out_fd);
		in->out_fd = -1;
	}
	in->use_bus_ioctl = false;
	const char *p = input_path;
	if (!p || !p[0] || strcmp(p, FKI_BUS_DEV_PATH) == 0) {
		if (access(FKI_BUS_DEV_PATH, R_OK | W_OK) == 0) {
			in->out_fd = open(FKI_BUS_DEV_PATH, O_RDWR | O_CLOEXEC);
			if (in->out_fd >= 0) {
				in->use_bus_ioctl = true;
				snprintf(in->sink_path, sizeof(in->sink_path), "%s", FKI_BUS_DEV_PATH);
				return;
			}
		}
	}
	if (!p || !p[0])
		p = (access("/dev/xnu-input", W_OK) == 0) ? "/dev/xnu-input" : "/var/tmp/xnu-x86-input";
	snprintf(in->sink_path, sizeof(in->sink_path), "%s", p);
	struct stat st;
	if (stat(p, &st) == 0 && S_ISCHR(st.st_mode))
		in->out_fd = open(p, O_WRONLY | O_CLOEXEC);
	else
		in->out_fd = open(p, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
	if (in->out_fd < 0)
		xnud_err("input", "cannot open %s: %s", p, strerror(errno));
}

void xnud_input_set_screen_size(struct xnud_input *in, uint32_t w, uint32_t h)
{
	if (!in || !w || !h)
		return;
	in->scr_w = w;
	in->scr_h = h;
	if (in->ptr_x >= (double)w)
		in->ptr_x = (double)(w - 1);
	if (in->ptr_y >= (double)h)
		in->ptr_y = (double)(h - 1);
}

void xnud_input_set_multi_display(struct xnud_input *in, bool multi)
{
	if (!in)
		return;
	/* Relative pointer motion lets macOS span the cursor across arbitrary multi-monitor layouts. */
	bool want_rel = multi ? true : in->cfg_rel_mouse;
	if (in->rel_mouse != want_rel) {
		in->rel_mouse = want_rel;
		xnud_log("input", "pointer mode -> %s (multi_display=%d)",
			 in->rel_mouse ? "relative" : "absolute", multi ? 1 : 0);
	}
}

void xnud_input_scan(struct xnud_input *in)
{
	if (!in || in->suspended)
		return;
	DIR *dir = opendir("/dev/input");
	if (!dir)
		return;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL && in->ndevs < MAX_EVDEVS) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		char path[64];
		int pn = snprintf(path, sizeof(path), "/dev/input/%.40s", de->d_name);
		if (pn < 0 || (size_t)pn >= sizeof(path))
			continue;
		(void)try_add_evdev(in, path, false);
	}
	closedir(dir);
	xnud_log("input", "monitoring %d HID device(s) -> %s", in->ndevs,
		 in->sink_path[0] ? in->sink_path : "(pending)");
}

void xnud_input_suspend(struct xnud_input *in)
{
	if (!in)
		return;
	in->suspended = true;
	in->npending = 0;
	while (in->ndevs > 0)
		remove_dev_at(in, in->ndevs - 1);
}

void xnud_input_resume(struct xnud_input *in)
{
	if (!in)
		return;
	in->suspended = false;
	xnud_input_scan(in);
}

void xnud_input_destroy(struct xnud_input *in)
{
	if (!in)
		return;
	xnud_input_suspend(in);
	if (in->out_fd >= 0) {
		close(in->out_fd);
		in->out_fd = -1;
	}
	free(in);
}

void xnud_input_on_uevent(struct xnud_input *in, const struct xnud_uevent *ev)
{
	if (!in || !ev || strcmp(ev->subsystem, "input") != 0)
		return;
	if (strncmp(ev->devname, "input/event", 11) != 0)
		return;

	char path[64];
	int pn = snprintf(path, sizeof(path), "/dev/%.50s", ev->devname);
	if (pn < 0 || (size_t)pn >= sizeof(path))
		return;

	if (strcmp(ev->action, "add") == 0) {
		if (in->suspended)
			return;
		int r = try_add_evdev(in, path, true);
		if (r < 0)
			queue_pending(in, path);
	} else if (strcmp(ev->action, "remove") == 0) {
		drop_pending(in, path);
		for (int i = 0; i < in->ndevs; i++) {
			if (strcmp(in->devs[i].path, path) == 0) {
				xnud_log("input", "hotplug detached %s (%s)",
					 in->devs[i].path, in->devs[i].name);
				remove_dev_at(in, i);
				break;
			}
		}
	}
}

void xnud_input_on_timer(struct xnud_input *in)
{
	if (!in || in->suspended || in->npending == 0)
		return;
	for (int i = in->npending - 1; i >= 0; i--) {
		int r = try_add_evdev(in, in->pending[i].path, true);
		if (r >= 0 || --in->pending[i].retries_left <= 0) {
			in->pending[i] = in->pending[in->npending - 1];
			in->npending--;
		}
	}
}

bool xnud_input_has_pending_retries(const struct xnud_input *in)
{
	return in && in->npending > 0;
}

static void emit_events(struct xnud_input *in, const struct xnu_ev *evs, size_t n)
{
	if (in->out_fd < 0 || !n)
		return;
	struct xnu_ev buf[16];
	if (n > 15)
		n = 15;
	memcpy(buf, evs, n * sizeof(*evs));
	buf[n] = (struct xnu_ev){ .type = EV_SYN, .code = SYN_REPORT, .value = 0 };
	if (in->use_bus_ioctl) {
		struct fki_bus_uapi_input req;
		memset(&req, 0, sizeof(req));
		req.events_ptr = (uint64_t)(uintptr_t)buf;
		req.count = (uint32_t)(n + 1);
		(void)ioctl(in->out_fd, FKI_BUS_INPUT_WRITE, &req);
	} else {
		ssize_t unused = write(in->out_fd, buf, (n + 1) * sizeof(*evs));
		(void)unused;
	}
}

static int32_t scale_abs(double v, double maxv)
{
	if (v < 0.0) v = 0.0;
	if (v > maxv) v = maxv;
	int32_t r = (int32_t)((v / maxv) * 32767.0 + 0.5);
	if (r < 0) r = 0;
	if (r > 32767) r = 32767;
	return r;
}

static void emit_key_chord(struct xnud_input *in, uint16_t mod, uint16_t key)
{
	struct xnu_ev press[2] = {
		{ EV_KEY, mod, 1 },
		{ EV_KEY, key, 1 },
	};
	struct xnu_ev release[2] = {
		{ EV_KEY, key, 0 },
		{ EV_KEY, mod, 0 },
	};
	emit_events(in, press, 2);
	emit_events(in, release, 2);
}

static void emit_click(struct xnud_input *in, uint16_t btn)
{
	struct xnu_ev down = { EV_KEY, btn, 1 };
	struct xnu_ev up = { EV_KEY, btn, 0 };
	emit_events(in, &down, 1);
	emit_events(in, &up, 1);
}

static void touchpad_frame(struct xnud_input *in, struct evdev_node *n,
			   struct xnu_ev *out, size_t *nout)
{
	int active_idx[MAX_MT_SLOTS];
	int nf = 0;
	for (int s = 0; s < MAX_MT_SLOTS; s++) {
		if (n->slots[s].active)
			active_idx[nf++] = s;
	}

	double span_x = (double)(n->abs_max_x - n->abs_min_x);
	double span_y = (double)(n->abs_max_y - n->abs_min_y);
	if (span_x < 1.0) span_x = 1.0;
	if (span_y < 1.0) span_y = 1.0;

	if (nf > 0 && n->prev_fingers == 0) {
		n->touch_down_ms = xnud_now_ms();
		n->tap_travel = 0.0;
		n->max_tap_fingers = nf;
		n->scroll_acc_x = n->scroll_acc_y = 0.0;
		n->pinch_base_dist = 0.0;
		n->swipe_acc_x = n->swipe_acc_y = 0.0;
		n->swipe_fired = false;
	}
	if (nf > n->max_tap_fingers)
		n->max_tap_fingers = nf;

	if (nf == 0 && n->prev_fingers > 0) {
		uint64_t dt = xnud_now_ms() - n->touch_down_ms;
		if (dt < 220 && n->tap_travel < 0.025) {
			if (n->max_tap_fingers == 1)
				emit_click(in, BTN_LEFT);
			else if (n->max_tap_fingers == 2)
				emit_click(in, BTN_RIGHT);
		}
		n->prev_fingers = 0;
		n->max_tap_fingers = 0;
		n->pinch_base_dist = 0.0;
		n->swipe_fired = false;
		return;
	}

	if (nf == 1) {
		struct mt_slot *s = &n->slots[active_idx[0]];
		if (s->has_prev && n->prev_fingers == 1) {
			double ndx = (double)(s->x - s->prev_x) / span_x;
			double ndy = (double)(s->y - s->prev_y) / span_y;
			n->tap_travel += (ndx < 0 ? -ndx : ndx) + (ndy < 0 ? -ndy : ndy);
			int32_t rx = (int32_t)(ndx * 1400.0);
			int32_t ry = (int32_t)(ndy * 900.0);
			if (rx != 0 && *nout < 13)
				out[(*nout)++] = (struct xnu_ev){ EV_REL, REL_X, rx };
			if (ry != 0 && *nout < 13)
				out[(*nout)++] = (struct xnu_ev){ EV_REL, REL_Y, ry };
		}
		s->prev_x = s->x;
		s->prev_y = s->y;
		s->has_prev = true;
	} else if (nf == 2) {
		struct mt_slot *s0 = &n->slots[active_idx[0]];
		struct mt_slot *s1 = &n->slots[active_idx[1]];
		int64_t gx = (int64_t)s1->x - (int64_t)s0->x;
		int64_t gy = (int64_t)s1->y - (int64_t)s0->y;
		double dist = (double)isqrt64((uint64_t)(gx * gx + gy * gy)) / span_x;
		if (s0->has_prev && s1->has_prev && n->prev_fingers == 2) {
			double dx0 = (double)(s0->x - s0->prev_x) / span_x;
			double dy0 = (double)(s0->y - s0->prev_y) / span_y;
			double dx1 = (double)(s1->x - s1->prev_x) / span_x;
			double dy1 = (double)(s1->y - s1->prev_y) / span_y;
			double adx = 0.5 * (dx0 + dx1);
			double ady = 0.5 * (dy0 + dy1);
			n->tap_travel += (adx < 0 ? -adx : adx) + (ady < 0 ? -ady : ady);

			if (n->pinch_base_dist <= 0.0)
				n->pinch_base_dist = dist;
			double ddist = dist - n->pinch_base_dist;
			bool opposing = (dx0 * dx1 + dy0 * dy1) < 0.0;
			if (opposing && (ddist > 0.09 || ddist < -0.09)) {
				emit_key_chord(in, KEY_LEFTMETA, ddist > 0.0 ? KEY_EQUAL : KEY_MINUS);
				n->pinch_base_dist = dist;
				n->scroll_acc_x = n->scroll_acc_y = 0.0;
			} else {
				double sign = in->natural_scroll ? -1.0 : 1.0;
				n->scroll_acc_y += ady * 60.0 * sign;
				n->scroll_acc_x += adx * 60.0 * (-sign);
				int32_t sy = (int32_t)n->scroll_acc_y;
				int32_t sx = (int32_t)n->scroll_acc_x;
				if (sy != 0 && *nout < 13) {
					out[(*nout)++] = (struct xnu_ev){ EV_REL, REL_WHEEL, sy };
					n->scroll_acc_y -= (double)sy;
				}
				if (sx != 0 && *nout < 13) {
					out[(*nout)++] = (struct xnu_ev){ EV_REL, REL_HWHEEL, sx };
					n->scroll_acc_x -= (double)sx;
				}
			}
		} else {
			n->pinch_base_dist = dist;
		}
		s0->prev_x = s0->x; s0->prev_y = s0->y; s0->has_prev = true;
		s1->prev_x = s1->x; s1->prev_y = s1->y; s1->has_prev = true;
	} else if (nf >= 3) {
		double sum_dx = 0.0, sum_dy = 0.0;
		int moved = 0;
		for (int i = 0; i < nf; i++) {
			struct mt_slot *s = &n->slots[active_idx[i]];
			if (s->has_prev && n->prev_fingers >= 3) {
				sum_dx += (double)(s->x - s->prev_x) / span_x;
				sum_dy += (double)(s->y - s->prev_y) / span_y;
				moved++;
			}
			s->prev_x = s->x; s->prev_y = s->y; s->has_prev = true;
		}
		if (moved > 0 && !n->swipe_fired) {
			n->swipe_acc_x += sum_dx / (double)moved;
			n->swipe_acc_y += sum_dy / (double)moved;
			double ax = n->swipe_acc_x < 0 ? -n->swipe_acc_x : n->swipe_acc_x;
			double ay = n->swipe_acc_y < 0 ? -n->swipe_acc_y : n->swipe_acc_y;
			if (ay > 0.14 && ay > ax * 1.3) {
				emit_key_chord(in, KEY_LEFTCTRL, n->swipe_acc_y < 0 ? KEY_UP : KEY_DOWN);
				n->swipe_fired = true;
			} else if (ax > 0.14 && ax > ay * 1.3) {
				emit_key_chord(in, KEY_LEFTCTRL, n->swipe_acc_x < 0 ? KEY_RIGHT : KEY_LEFT);
				n->swipe_fired = true;
			}
		}
	}

	n->prev_fingers = nf;
}

bool xnud_input_on_fd(struct xnud_input *in, int fd)
{
	if (!in)
		return false;
	int idx = -1;
	for (int i = 0; i < in->ndevs; i++) {
		if (in->devs[i].fd == fd) {
			idx = i;
			break;
		}
	}
	if (idx < 0)
		return false;

	struct evdev_node *n = &in->devs[idx];
	struct input_event evs[64];
	ssize_t r = read(n->fd, evs, sizeof(evs));
	if (r < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return false;
		xnud_log("input", "device vanished: %s (%s)", n->path, n->name);
		remove_dev_at(in, idx);
		return false;
	}
	if (r == 0) {
		remove_dev_at(in, idx);
		return false;
	}

	size_t cnt = (size_t)r / sizeof(struct input_event);
	struct xnu_ev out[15];
	size_t nout = 0;
	bool ptr_dirty = false;

	for (size_t i = 0; i < cnt; i++) {
		struct input_event *e = &evs[i];
		if (e->type == EV_KEY) {
			if (e->code == KEY_LEFTCTRL) in->lctrl = (e->value != 0);
			if (e->code == KEY_RIGHTCTRL) in->rctrl = (e->value != 0);
			if (e->code == KEY_LEFTALT) in->lalt = (e->value != 0);
			if (e->code == KEY_RIGHTALT) in->ralt = (e->value != 0);
			/* Escape hotkey: Ctrl+Alt+Backspace or Ctrl+Alt+F12 */
			if (e->value == 1 && (in->lctrl || in->rctrl) && (in->lalt || in->ralt) &&
			    (e->code == KEY_BACKSPACE || e->code == KEY_F12)) {
				xnud_log("input", "escape hotkey pressed");
				return true;
			}
			/* Live relative/absolute mouse toggle: Ctrl+Alt+M */
			if (e->value == 1 && (in->lctrl || in->rctrl) && (in->lalt || in->ralt) &&
			    e->code == KEY_M) {
				in->rel_mouse = !in->rel_mouse;
				xnud_log("input", "pointer mode -> %s",
					 in->rel_mouse ? "relative mouse" : "absolute tablet");
				continue;
			}
			/* Clickpad 2-finger click -> Right-Click */
			if (n->is_touchpad && e->code == BTN_LEFT) {
				if (e->value && n->prev_fingers >= 2) {
					n->phys_right_active = true;
					if (nout < 13)
						out[nout++] = (struct xnu_ev){ EV_KEY, BTN_RIGHT, 1 };
					continue;
				} else if (!e->value && n->phys_right_active) {
					n->phys_right_active = false;
					if (nout < 13)
						out[nout++] = (struct xnu_ev){ EV_KEY, BTN_RIGHT, 0 };
					continue;
				}
			}
			if (e->code < 0x100 || e->code == BTN_LEFT ||
			    e->code == BTN_RIGHT || e->code == BTN_MIDDLE ||
			    e->code == BTN_SIDE || e->code == BTN_EXTRA) {
				if (nout < 13)
					out[nout++] = (struct xnu_ev){ EV_KEY, e->code, e->value };
			}
		} else if (e->type == EV_REL) {
			if (in->rel_mouse && (e->code == REL_X || e->code == REL_Y)) {
				if (nout < 13)
					out[nout++] = (struct xnu_ev){ EV_REL, e->code, e->value };
			} else if (e->code == REL_X) {
				in->ptr_x += (double)e->value;
				if (in->ptr_x < 0) in->ptr_x = 0;
				if (in->ptr_x >= in->scr_w) in->ptr_x = in->scr_w - 1;
				ptr_dirty = true;
			} else if (e->code == REL_Y) {
				in->ptr_y += (double)e->value;
				if (in->ptr_y < 0) in->ptr_y = 0;
				if (in->ptr_y >= in->scr_h) in->ptr_y = in->scr_h - 1;
				ptr_dirty = true;
			} else if (e->code == REL_WHEEL || e->code == REL_HWHEEL) {
				if (nout < 13)
					out[nout++] = (struct xnu_ev){ EV_REL, e->code, e->value * 3 };
			}
		} else if (e->type == EV_ABS && n->is_touchpad && n->is_mt) {
			if (e->code == ABS_MT_SLOT) {
				n->cur_slot = e->value;
			} else if (n->cur_slot >= 0 && n->cur_slot < MAX_MT_SLOTS) {
				struct mt_slot *s = &n->slots[n->cur_slot];
				if (e->code == ABS_MT_TRACKING_ID) {
					if (e->value < 0) {
						s->active = false;
						s->has_prev = false;
					} else {
						s->active = true;
						s->has_prev = false;
					}
				} else if (e->code == ABS_MT_POSITION_X) {
					s->x = e->value;
				} else if (e->code == ABS_MT_POSITION_Y) {
					s->y = e->value;
				}
			}
		} else if (e->type == EV_ABS && n->is_abs) {
			if (e->code == ABS_X) {
				double f = (double)(e->value - n->abs_min_x) /
					   (double)(n->abs_max_x - n->abs_min_x);
				in->ptr_x = f * (double)(in->scr_w - 1);
				ptr_dirty = true;
			} else if (e->code == ABS_Y) {
				double f = (double)(e->value - n->abs_min_y) /
					   (double)(n->abs_max_y - n->abs_min_y);
				in->ptr_y = f * (double)(in->scr_h - 1);
				ptr_dirty = true;
			}
		} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
			if (n->is_touchpad && n->is_mt)
				touchpad_frame(in, n, out, &nout);
			if (ptr_dirty && nout <= 13) {
				out[nout++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_abs(in->ptr_x, (double)(in->scr_w - 1)) };
				out[nout++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_abs(in->ptr_y, (double)(in->scr_h - 1)) };
				ptr_dirty = false;
			}
			if (nout > 0) {
				emit_events(in, out, nout);
				nout = 0;
			}
		}
	}
	if (ptr_dirty && nout <= 13) {
		out[nout++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_abs(in->ptr_x, (double)(in->scr_w - 1)) };
		out[nout++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_abs(in->ptr_y, (double)(in->scr_h - 1)) };
	}
	if (nout > 0)
		emit_events(in, out, nout);
	return false;
}

void xnud_input_format_status(const struct xnud_input *in, char *buf, size_t cap)
{
	if (!in) {
		snprintf(buf, cap, "disabled");
		return;
	}
	snprintf(buf, cap, "devices=%d suspended=%d mode=%s sink=%s",
		 in->ndevs, in->suspended ? 1 : 0,
		 in->rel_mouse ? "relative" : "tablet",
		 in->sink_path[0] ? in->sink_path : "none");
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-drm-kiosk: Direct fullscreen Linux DRM/KMS scanout + evdev HID capture
 * for hosted macOS (xnulinux).
 *
 * Maps /dev/xnu-fb directly onto XNU's physical framebuffer pages (zero
 * intermediate /dev/shm copy), wakes immediately on XnuFramebuffer frame
 * commits via poll(), and presents tear-free via double-buffered DRM/KMS
 * page-flip (VSync) at the physical monitor's native resolution & refresh rate
 * (including 4K/5K HiDPI Retina modes).
 *
 * Physical keyboards, mice, and touchpads from /dev/input/event* are grabbed
 * (EVIOCGRAB) and forwarded to XnuInput (input_in) while active.
 * Press Ctrl+Alt+Backspace or Ctrl+Alt+F12 (or send SIGTERM/SIGINT) to exit
 * cleanly and restore the Linux console/display.
 *
 * Build:
 *   cc -O2 -Wall -Wextra -Werror -I/usr/include/libdrm \
 *      tools/hosted/xnu-drm-kiosk.c -ldrm -o build/tools/xnu-drm-kiosk
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

/* Matches fki-ko/fki_shm.c /dev/xnu-fb compatibility ABI */
struct xnu_fb_info {
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t refresh_hz;
	uint32_t native_width;
	uint32_t native_height;
	uint32_t scale_hint;
	uint32_t flags;
	uint64_t size;
	uint64_t seq;
};

#define XNU_FB_FLAG_ACTIVE	(1U << 0)
#define XNU_FB_FLAG_PIPE	(1U << 1)
#define XNU_FB_GET_INFO		_IOR('F', 1, struct xnu_fb_info)
#define XNU_FB_WAIT_FRAME	_IOWR('F', 2, uint64_t)

/* Matches kexts/XnuInput/XnuInput.cpp 8-byte record */
struct xnu_ev {
	uint16_t type;
	uint16_t code;
	int32_t value;
};

struct drm_buf {
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint64_t size;
	uint8_t *map;
};

#define MAX_MT_SLOTS 5

struct mt_slot {
	bool active;
	bool has_prev;
	int32_t x, y;
	int32_t prev_x, prev_y;
};

struct evdev_node {
	int fd;
	char path[64];
	bool is_abs;
	bool is_touchpad;
	bool is_mt;
	int32_t abs_min_x, abs_max_x;
	int32_t abs_min_y, abs_max_y;
	/* Multi-touch touchpad state (MT-B slots + gestures) */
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

#define MAX_EVDEVS 32

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_hotkey = 0;

#define XNU_KIOSK_EXIT_HOTKEY 42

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

static const char *conn_type_name(uint32_t type)
{
	switch (type) {
	case DRM_MODE_CONNECTOR_VGA: return "VGA";
	case DRM_MODE_CONNECTOR_DVII: return "DVI-I";
	case DRM_MODE_CONNECTOR_DVID: return "DVI-D";
	case DRM_MODE_CONNECTOR_DVIA: return "DVI-A";
	case DRM_MODE_CONNECTOR_HDMIA: return "HDMI-A";
	case DRM_MODE_CONNECTOR_HDMIB: return "HDMI-B";
	case DRM_MODE_CONNECTOR_LVDS: return "LVDS";
	case DRM_MODE_CONNECTOR_DisplayPort: return "DP";
	case DRM_MODE_CONNECTOR_eDP: return "eDP";
	case DRM_MODE_CONNECTOR_DSI: return "DSI";
	case DRM_MODE_CONNECTOR_VIRTUAL: return "Virtual";
	default: return "Unknown";
	}
}

static uint32_t mode_hz(const drmModeModeInfo *m)
{
	if (m->vrefresh >= 24 && m->vrefresh <= 240)
		return m->vrefresh;
	if (m->htotal && m->vtotal) {
		uint64_t hz = ((uint64_t)m->clock * 1000ULL + (uint64_t)m->htotal * m->vtotal / 2ULL) /
			      ((uint64_t)m->htotal * m->vtotal);
		if (hz >= 24 && hz <= 240)
			return (uint32_t)hz;
	}
	return 60;
}

struct drm_pick {
	char card_path[64];
	char conn_name[64];
	int fd;
	uint32_t conn_id;
	uint32_t crtc_id;
	uint32_t mm_width;
	uint32_t mm_height;
	drmModeModeInfo mode;
	drmModeCrtc *saved_crtc;
};

static bool parse_mode_str(const char *s, uint32_t *w, uint32_t *h, uint32_t *hz)
{
	unsigned int pw = 0, ph = 0, phz = 0;
	if (!s || !s[0])
		return false;
	int n = sscanf(s, "%ux%u@%u", &pw, &ph, &phz);
	if (n < 2 || !pw || !ph)
		return false;
	*w = pw;
	*h = ph;
	*hz = (n >= 3) ? phz : 0;
	return true;
}

static bool pick_mode(const drmModeConnector *conn, const char *want_mode, drmModeModeInfo *out)
{
	uint32_t mw = 0, mh = 0, mhz = 0;
	bool has_want = parse_mode_str(want_mode, &mw, &mh, &mhz);

	if (conn->count_modes <= 0)
		return false;
	if (has_want) {
		int best = -1;
		for (int i = 0; i < conn->count_modes; i++) {
			const drmModeModeInfo *m = &conn->modes[i];
			if (m->hdisplay != mw || m->vdisplay != mh)
				continue;
			if (mhz && mode_hz(m) != mhz)
				continue;
			if (best < 0 || mode_hz(m) > mode_hz(&conn->modes[best]))
				best = i;
		}
		if (best >= 0) {
			*out = conn->modes[best];
			return true;
		}
	}
	for (int i = 0; i < conn->count_modes; i++) {
		if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
			*out = conn->modes[i];
			return true;
		}
	}
	int best = 0;
	for (int i = 1; i < conn->count_modes; i++) {
		uint64_t a = (uint64_t)conn->modes[i].hdisplay * conn->modes[i].vdisplay;
		uint64_t b = (uint64_t)conn->modes[best].hdisplay * conn->modes[best].vdisplay;
		if (a > b || (a == b && mode_hz(&conn->modes[i]) > mode_hz(&conn->modes[best])))
			best = i;
	}
	*out = conn->modes[best];
	return true;
}

static uint32_t find_crtc_for_connector(int fd, const drmModeRes *res, const drmModeConnector *conn)
{
	if (conn->encoder_id) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
		if (enc) {
			uint32_t cid = enc->crtc_id;
			drmModeFreeEncoder(enc);
			if (cid)
				return cid;
		}
	}
	for (int i = 0; i < conn->count_encoders; i++) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[i]);
		if (!enc)
			continue;
		for (int j = 0; j < res->count_crtcs; j++) {
			if (enc->possible_crtcs & (1U << j)) {
				uint32_t cid = res->crtcs[j];
				drmModeFreeEncoder(enc);
				return cid;
			}
		}
		drmModeFreeEncoder(enc);
	}
	return 0;
}

static bool probe_drm(const char *want_card, const char *want_conn, const char *want_mode,
		      struct drm_pick *pick)
{
	memset(pick, 0, sizeof(*pick));
	pick->fd = -1;

	for (int idx = 0; idx < 8; idx++) {
		char path[64];
		if (want_card && want_card[0]) {
			if (idx > 0)
				break;
			snprintf(path, sizeof(path), "%s", want_card);
		} else {
			snprintf(path, sizeof(path), "/dev/dri/card%d", idx);
		}
		int fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;

		uint64_t has_dumb = 0;
		if (drmGetCap(fd, DRM_CAP_DUMB_BUFFER, &has_dumb) < 0 || !has_dumb) {
			close(fd);
			continue;
		}
		drmModeRes *res = drmModeGetResources(fd);
		if (!res) {
			close(fd);
			continue;
		}

		bool found = false;
		for (int c = 0; c < res->count_connectors; c++) {
			drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[c]);
			if (!conn)
				continue;
			char cname[64];
			snprintf(cname, sizeof(cname), "%s-%u",
				 conn_type_name(conn->connector_type), conn->connector_type_id);
			if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0 &&
			    (!want_conn || !want_conn[0] || strcmp(cname, want_conn) == 0)) {
				drmModeModeInfo mode;
				uint32_t crtc_id = find_crtc_for_connector(fd, res, conn);
				if (crtc_id && pick_mode(conn, want_mode, &mode)) {
					snprintf(pick->card_path, sizeof(pick->card_path), "%s", path);
					snprintf(pick->conn_name, sizeof(pick->conn_name), "%s", cname);
					pick->fd = fd;
					pick->conn_id = conn->connector_id;
					pick->crtc_id = crtc_id;
					pick->mm_width = conn->mmWidth;
					pick->mm_height = conn->mmHeight;
					pick->mode = mode;
					found = true;
					drmModeFreeConnector(conn);
					break;
				}
			}
			drmModeFreeConnector(conn);
		}
		drmModeFreeResources(res);
		if (found)
			return true;
		close(fd);
	}
	return false;
}

static bool create_dumb_buf(int fd, uint32_t w, uint32_t h, struct drm_buf *b)
{
	memset(b, 0, sizeof(*b));
	struct drm_mode_create_dumb creq = {
		.width = w,
		.height = h,
		.bpp = 32,
	};
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		return false;
	b->handle = creq.handle;
	b->pitch = creq.pitch;
	b->size = creq.size;

	uint32_t handles[4] = { b->handle, 0, 0, 0 };
	uint32_t pitches[4] = { b->pitch, 0, 0, 0 };
	uint32_t offsets[4] = { 0, 0, 0, 0 };
	if (drmModeAddFB2(fd, w, h, DRM_FORMAT_XRGB8888, handles, pitches, offsets, &b->fb_id, 0) < 0) {
		if (drmModeAddFB(fd, w, h, 24, 32, b->pitch, b->handle, &b->fb_id) < 0)
			goto err_destroy;
	}

	struct drm_mode_map_dumb mreq = { .handle = b->handle };
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
		goto err_rmfb;
	b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mreq.offset);
	if (b->map == MAP_FAILED) {
		b->map = NULL;
		goto err_rmfb;
	}
	memset(b->map, 0, b->size);
	return true;

err_rmfb:
	drmModeRmFB(fd, b->fb_id);
err_destroy:
	{
		struct drm_mode_destroy_dumb dreq = { .handle = b->handle };
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
	memset(b, 0, sizeof(*b));
	return false;
}

static void destroy_dumb_buf(int fd, struct drm_buf *b)
{
	if (b->map)
		munmap(b->map, b->size);
	if (b->fb_id)
		drmModeRmFB(fd, b->fb_id);
	if (b->handle) {
		struct drm_mode_destroy_dumb dreq = { .handle = b->handle };
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
	memset(b, 0, sizeof(*b));
}

/* Fast BGRA32/XRGB8888 blit from guest FB to DRM dumb buffer */
static void blit_to_drm(const uint8_t *src, uint32_t sw, uint32_t sh, uint32_t spitch,
			uint8_t *dst, uint32_t dw, uint32_t dh, uint32_t dpitch)
{
	if (!sw || !sh || !dw || !dh)
		return;
	if (sw == dw && sh == dh) {
		if (spitch == dpitch) {
			memcpy(dst, src, (size_t)dpitch * dh);
		} else {
			size_t row = (size_t)dw * 4;
			for (uint32_t y = 0; y < dh; y++)
				memcpy(dst + (size_t)y * dpitch, src + (size_t)y * spitch, row);
		}
		return;
	}
	if (sw == dw * 2 && sh == dh * 2) {
		/* Crisp 2x2 HiDPI supersample downscale */
		for (uint32_t y = 0; y < dh; y++) {
			const uint32_t *s0 = (const uint32_t *)(src + (size_t)(y * 2) * spitch);
			const uint32_t *s1 = (const uint32_t *)(src + (size_t)(y * 2 + 1) * spitch);
			uint32_t *d = (uint32_t *)(dst + (size_t)y * dpitch);
			for (uint32_t x = 0; x < dw; x++) {
				uint32_t p00 = s0[x * 2];
				uint32_t p01 = s0[x * 2 + 1];
				uint32_t p10 = s1[x * 2];
				uint32_t p11 = s1[x * 2 + 1];
				uint32_t rb = (p00 & 0x00ff00ffU) + (p01 & 0x00ff00ffU) +
					      (p10 & 0x00ff00ffU) + (p11 & 0x00ff00ffU) + 0x00020002U;
				uint32_t g  = (p00 & 0x0000ff00U) + (p01 & 0x0000ff00U) +
					      (p10 & 0x0000ff00U) + (p11 & 0x0000ff00U) + 0x00000200U;
				d[x] = 0xff000000U | ((rb >> 2) & 0x00ff00ffU) | ((g >> 2) & 0x0000ff00U);
			}
		}
		return;
	}
	/* Aspect-preserving fullscreen scale (letterboxed if aspect differs) */
	uint32_t out_w = dw, out_h = dh, off_x = 0, off_y = 0;
	if ((uint64_t)sw * dh > (uint64_t)dw * sh) {
		out_h = (uint32_t)(((uint64_t)dw * sh) / sw);
		if (!out_h) out_h = 1;
		off_y = (dh - out_h) / 2;
	} else if ((uint64_t)sw * dh < (uint64_t)dw * sh) {
		out_w = (uint32_t)(((uint64_t)dh * sw) / sh);
		if (!out_w) out_w = 1;
		off_x = (dw - out_w) / 2;
	}
	if (off_y > 0) {
		memset(dst, 0, (size_t)off_y * dpitch);
		memset(dst + (size_t)(off_y + out_h) * dpitch, 0,
		       (size_t)(dh - (off_y + out_h)) * dpitch);
	}
	uint64_t step_x = ((uint64_t)sw << 16) / out_w;
	uint64_t step_y = ((uint64_t)sh << 16) / out_h;
	uint32_t max_sx = sw - 1, max_sy = sh - 1;
	for (uint32_t y = 0; y < out_h; y++) {
		uint64_t fy = (uint64_t)y * step_y;
		uint32_t sy0 = (uint32_t)(fy >> 16);
		uint32_t sy1 = (sy0 < max_sy) ? (sy0 + 1) : max_sy;
		uint32_t wy = (uint32_t)((fy >> 8) & 0xffU);
		uint32_t iwy = 256U - wy;
		const uint32_t *s0 = (const uint32_t *)(src + (size_t)sy0 * spitch);
		const uint32_t *s1 = (const uint32_t *)(src + (size_t)sy1 * spitch);
		uint32_t *row = (uint32_t *)(dst + (size_t)(y + off_y) * dpitch);
		if (off_x > 0) {
			memset(row, 0, (size_t)off_x * 4);
			memset(row + off_x + out_w, 0, (size_t)(dw - (off_x + out_w)) * 4);
		}
		uint32_t *d = row + off_x;
		uint64_t fx = 0;
		for (uint32_t x = 0; x < out_w; x++, fx += step_x) {
			uint32_t sx0 = (uint32_t)(fx >> 16);
			uint32_t sx1 = (sx0 < max_sx) ? (sx0 + 1) : max_sx;
			uint32_t wx = (uint32_t)((fx >> 8) & 0xffU);
			uint32_t iwx = 256U - wx;
			uint32_t p00 = s0[sx0], p01 = s0[sx1];
			uint32_t p10 = s1[sx0], p11 = s1[sx1];
			uint32_t rb0 = (((p00 & 0x00ff00ffU) * iwx + (p01 & 0x00ff00ffU) * wx) >> 8) & 0x00ff00ffU;
			uint32_t rb1 = (((p10 & 0x00ff00ffU) * iwx + (p11 & 0x00ff00ffU) * wx) >> 8) & 0x00ff00ffU;
			uint32_t g0  = (((p00 & 0x0000ff00U) * iwx + (p01 & 0x0000ff00U) * wx) >> 8) & 0x0000ff00U;
			uint32_t g1  = (((p10 & 0x0000ff00U) * iwx + (p11 & 0x0000ff00U) * wx) >> 8) & 0x0000ff00U;
			uint32_t rb  = ((rb0 * iwy + rb1 * wy) >> 8) & 0x00ff00ffU;
			uint32_t g   = ((g0  * iwy + g1  * wy) >> 8) & 0x0000ff00U;
			d[x] = 0xff000000U | rb | g;
		}
	}
}

/* ---- Direct Linux evdev keyboard/mouse/touchpad capture ---- */

#define BIT_TEST(arr, bit) ((arr[(bit) / 8] >> ((bit) % 8)) & 1)

struct input_state {
	int out_fd;
	struct evdev_node devs[MAX_EVDEVS];
	int ndevs;
	double ptr_x, ptr_y;
	uint32_t scr_w, scr_h;
	bool lctrl, rctrl, lalt, ralt;
	bool grab;
	bool rel_mouse;
	bool natural_scroll;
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

static void scan_evdevs(struct input_state *is)
{
	DIR *dir = opendir("/dev/input");
	if (!dir)
		return;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL && is->ndevs < MAX_EVDEVS) {
		if (strncmp(de->d_name, "event", 5) != 0)
			continue;
		char path[64];
		int pn = snprintf(path, sizeof(path), "/dev/input/%.40s", de->d_name);
		if (pn < 0 || (size_t)pn >= sizeof(path))
			continue;
		bool already = false;
		for (int i = 0; i < is->ndevs; i++) {
			if (strcmp(is->devs[i].path, path) == 0) {
				already = true;
				break;
			}
		}
		if (already)
			continue;
		int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		struct evdev_node node = { .fd = fd };
		snprintf(node.path, sizeof(node.path), "%s", path);
		if (!is_usable_evdev(fd, &node)) {
			close(fd);
			continue;
		}
		if (is->grab) {
			if (ioctl(fd, EVIOCGRAB, (void *)1) < 0) {
				/* Non-fatal: still read events if grab not supported */
			}
		}
		is->devs[is->ndevs++] = node;
	}
	closedir(dir);
}

static void close_evdevs(struct input_state *is)
{
	for (int i = 0; i < is->ndevs; i++) {
		if (is->grab)
			ioctl(is->devs[i].fd, EVIOCGRAB, (void *)0);
		close(is->devs[i].fd);
	}
	is->ndevs = 0;
}

static void emit_events(struct input_state *is, const struct xnu_ev *evs, size_t n)
{
	if (is->out_fd < 0 || !n)
		return;
	struct xnu_ev buf[16];
	if (n > 15) n = 15;
	memcpy(buf, evs, n * sizeof(*evs));
	buf[n] = (struct xnu_ev){ .type = EV_SYN, .code = SYN_REPORT, .value = 0 };
	ssize_t unused = write(is->out_fd, buf, (n + 1) * sizeof(*evs));
	(void)unused;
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

static void emit_key_chord(struct input_state *is, uint16_t mod, uint16_t key)
{
	struct xnu_ev press[2] = {
		{ EV_KEY, mod, 1 },
		{ EV_KEY, key, 1 },
	};
	struct xnu_ev release[2] = {
		{ EV_KEY, key, 0 },
		{ EV_KEY, mod, 0 },
	};
	emit_events(is, press, 2);
	emit_events(is, release, 2);
}

static void emit_click(struct input_state *is, uint16_t btn)
{
	struct xnu_ev down = { EV_KEY, btn, 1 };
	struct xnu_ev up = { EV_KEY, btn, 0 };
	emit_events(is, &down, 1);
	emit_events(is, &up, 1);
}

static void touchpad_frame(struct input_state *is, struct evdev_node *n,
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
		n->touch_down_ms = now_ms();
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
		uint64_t dt = now_ms() - n->touch_down_ms;
		if (dt < 220 && n->tap_travel < 0.025) {
			if (n->max_tap_fingers == 1)
				emit_click(is, BTN_LEFT);
			else if (n->max_tap_fingers == 2)
				emit_click(is, BTN_RIGHT);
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

			/* Detect pinch-to-zoom vs two-finger scroll */
			if (n->pinch_base_dist <= 0.0)
				n->pinch_base_dist = dist;
			double ddist = dist - n->pinch_base_dist;
			bool opposing = (dx0 * dx1 + dy0 * dy1) < 0.0;
			if (opposing && (ddist > 0.09 || ddist < -0.09)) {
				emit_key_chord(is, KEY_LEFTMETA, ddist > 0.0 ? KEY_EQUAL : KEY_MINUS);
				n->pinch_base_dist = dist;
				n->scroll_acc_x = n->scroll_acc_y = 0.0;
			} else {
				double sign = is->natural_scroll ? -1.0 : 1.0;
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
				/* 3-finger swipe up = Mission Control (Ctrl+Up), down = App Expose (Ctrl+Down) */
				emit_key_chord(is, KEY_LEFTCTRL, n->swipe_acc_y < 0 ? KEY_UP : KEY_DOWN);
				n->swipe_fired = true;
			} else if (ax > 0.14 && ax > ay * 1.3) {
				/* 3-finger horizontal swipe = switch macOS Spaces (Ctrl+Left/Right) */
				emit_key_chord(is, KEY_LEFTCTRL, n->swipe_acc_x < 0 ? KEY_RIGHT : KEY_LEFT);
				n->swipe_fired = true;
			}
		}
	}

	n->prev_fingers = nf;
}

static void handle_evdev_read(struct input_state *is, int idx)
{
	struct evdev_node *n = &is->devs[idx];
	struct input_event evs[64];
	ssize_t r = read(n->fd, evs, sizeof(evs));
	if (r < 0) {
		if (errno == EAGAIN || errno == EINTR)
			return;
		if (is->grab)
			ioctl(n->fd, EVIOCGRAB, (void *)0);
		close(n->fd);
		is->devs[idx] = is->devs[is->ndevs - 1];
		is->ndevs--;
		return;
	}
	size_t cnt = (size_t)r / sizeof(struct input_event);
	struct xnu_ev out[15];
	size_t nout = 0;
	bool ptr_dirty = false;

	for (size_t i = 0; i < cnt; i++) {
		struct input_event *e = &evs[i];
		if (e->type == EV_KEY) {
			if (e->code == KEY_LEFTCTRL) is->lctrl = (e->value != 0);
			if (e->code == KEY_RIGHTCTRL) is->rctrl = (e->value != 0);
			if (e->code == KEY_LEFTALT) is->lalt = (e->value != 0);
			if (e->code == KEY_RIGHTALT) is->ralt = (e->value != 0);
			/* Escape hotkey: Ctrl+Alt+Backspace or Ctrl+Alt+F12 */
			if (e->value == 1 && (is->lctrl || is->rctrl) && (is->lalt || is->ralt) &&
			    (e->code == KEY_BACKSPACE || e->code == KEY_F12)) {
				fprintf(stderr, "xnu-drm-kiosk: escape hotkey pressed, restoring Linux console\n");
				g_hotkey = 1;
				g_stop = 1;
				return;
			}
			/* Live relative/absolute mouse toggle: Ctrl+Alt+M */
			if (e->value == 1 && (is->lctrl || is->rctrl) && (is->lalt || is->ralt) &&
			    e->code == KEY_M) {
				is->rel_mouse = !is->rel_mouse;
				fprintf(stderr, "xnu-drm-kiosk: pointer mode -> %s\n",
					is->rel_mouse ? "relative mouse" : "absolute tablet");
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
			if (is->rel_mouse && (e->code == REL_X || e->code == REL_Y)) {
				if (nout < 13)
					out[nout++] = (struct xnu_ev){ EV_REL, e->code, e->value };
			} else if (e->code == REL_X) {
				is->ptr_x += (double)e->value;
				if (is->ptr_x < 0) is->ptr_x = 0;
				if (is->ptr_x >= is->scr_w) is->ptr_x = is->scr_w - 1;
				ptr_dirty = true;
			} else if (e->code == REL_Y) {
				is->ptr_y += (double)e->value;
				if (is->ptr_y < 0) is->ptr_y = 0;
				if (is->ptr_y >= is->scr_h) is->ptr_y = is->scr_h - 1;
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
				is->ptr_x = f * (double)(is->scr_w - 1);
				ptr_dirty = true;
			} else if (e->code == ABS_Y) {
				double f = (double)(e->value - n->abs_min_y) /
					   (double)(n->abs_max_y - n->abs_min_y);
				is->ptr_y = f * (double)(is->scr_h - 1);
				ptr_dirty = true;
			}
		} else if (e->type == EV_SYN && e->code == SYN_REPORT) {
			if (n->is_touchpad && n->is_mt)
				touchpad_frame(is, n, out, &nout);
			if (ptr_dirty && nout <= 13) {
				out[nout++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_abs(is->ptr_x, (double)(is->scr_w - 1)) };
				out[nout++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_abs(is->ptr_y, (double)(is->scr_h - 1)) };
				ptr_dirty = false;
			}
			if (nout > 0) {
				emit_events(is, out, nout);
				nout = 0;
			}
		}
	}
	if (ptr_dirty && nout <= 13) {
		out[nout++] = (struct xnu_ev){ EV_ABS, ABS_X, scale_abs(is->ptr_x, (double)(is->scr_w - 1)) };
		out[nout++] = (struct xnu_ev){ EV_ABS, ABS_Y, scale_abs(is->ptr_y, (double)(is->scr_h - 1)) };
	}
	if (nout > 0)
		emit_events(is, out, nout);
}

/* ---- DRM page flip completion ---- */

struct flip_ctx {
	bool pending;
};

static void on_page_flip(int fd, unsigned int frame, unsigned int sec,
			 unsigned int usec, void *data)
{
	(void)fd; (void)frame; (void)sec; (void)usec;
	struct flip_ctx *fc = data;
	fc->pending = false;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --probe                  Print detected DRM monitor geometry and exit\n"
		"  --card /dev/dri/cardN    DRM KMS device (default: auto-detect)\n"
		"  --connector NAME         DRM connector name (e.g. HDMI-A-1, DP-1, eDP-1)\n"
		"  --mode WxH[@HZ]          Force DRM mode (default: monitor preferred native mode)\n"
		"  --fb-dev /dev/xnu-fb     Zero-copy FKI framebuffer device (default: /dev/xnu-fb)\n"
		"  --fb-file PATH           Fallback raw seqlock framebuffer file\n"
		"  --fb-width W             Fallback raw framebuffer width\n"
		"  --fb-height H            Fallback raw framebuffer height\n"
		"  --input PATH             Host input device/file (default: /dev/xnu-input or /var/tmp/xnu-x86-input)\n"
		"  --relative-mouse         Use raw relative mouse mode (toggle live with Ctrl+Alt+M)\n"
		"  --no-natural-scroll      Invert 2-finger touchpad scrolling direction\n"
		"  --no-input               Disable /dev/input/event* capture\n"
		"  --no-grab                Read /dev/input/event* without EVIOCGRAB\n"
		"  --early-black            Take DRM master and scan out black immediately while waiting for /dev/xnu-fb\n"
		"  --tty PATH               Console TTY path for KD_GRAPHICS (default: stdin if tty, else /dev/tty0)\n"
		"  --wait SEC               Wait up to SEC seconds for /dev/xnu-fb (default: 30)\n"
		"\nExit codes: 0 = normal/guest halted/signal, 1 = error/timeout, 42 = escape hotkey\n",
		prog);
}

int main(int argc, char **argv)
{
	bool do_probe = false;
	bool early_black = false;
	const char *tty_path = NULL;
	const char *want_card = NULL;
	const char *want_conn = NULL;
	const char *want_mode = NULL;
	const char *fb_dev_path = "/dev/xnu-fb";
	const char *fb_file_path = NULL;
	uint32_t raw_w = 0, raw_h = 0;
	const char *input_path = NULL;
	bool enable_input = true;
	bool grab_input = true;
	bool rel_mouse = false;
	bool natural_scroll = true;
	int wait_sec = 30;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--probe") == 0) {
			do_probe = true;
		} else if (strcmp(argv[i], "--early-black") == 0) {
			early_black = true;
		} else if (strcmp(argv[i], "--tty") == 0 && i + 1 < argc) {
			tty_path = argv[++i];
		} else if (strcmp(argv[i], "--card") == 0 && i + 1 < argc) {
			want_card = argv[++i];
		} else if (strcmp(argv[i], "--connector") == 0 && i + 1 < argc) {
			want_conn = argv[++i];
		} else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			want_mode = argv[++i];
		} else if (strcmp(argv[i], "--fb-dev") == 0 && i + 1 < argc) {
			fb_dev_path = argv[++i];
		} else if (strcmp(argv[i], "--fb-file") == 0 && i + 1 < argc) {
			fb_file_path = argv[++i];
		} else if (strcmp(argv[i], "--fb-width") == 0 && i + 1 < argc) {
			raw_w = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--fb-height") == 0 && i + 1 < argc) {
			raw_h = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
			input_path = argv[++i];
		} else if (strcmp(argv[i], "--relative-mouse") == 0) {
			rel_mouse = true;
		} else if (strcmp(argv[i], "--no-natural-scroll") == 0) {
			natural_scroll = false;
		} else if (strcmp(argv[i], "--no-input") == 0) {
			enable_input = false;
		} else if (strcmp(argv[i], "--no-grab") == 0) {
			grab_input = false;
		} else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
			wait_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			fprintf(stderr, "xnu-drm-kiosk: unknown option '%s'\n", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	struct drm_pick drm;
	bool found_drm = false;
	int max_tries = do_probe ? 1 : 15; /* up to 3s for DP link retraining after restart */
	for (int t = 0; t < max_tries && !g_stop; t++) {
		if (probe_drm(want_card, want_conn, want_mode, &drm)) {
			found_drm = true;
			break;
		}
		if (t + 1 < max_tries)
			usleep(200000);
	}
	if (!found_drm) {
		fprintf(stderr, "xnu-drm-kiosk: no connected DRM KMS display found\n");
		return 1;
	}
	uint32_t hz = mode_hz(&drm.mode);
	int hidpi_sug = (drm.mode.hdisplay >= 2560) ? 1 : 0;
	if (drm.mm_width >= 100 && drm.mm_height >= 100) {
		uint64_t ppi = ((uint64_t)drm.mode.hdisplay * 254ULL) / ((uint64_t)drm.mm_width * 10ULL);
		if (ppi >= 140)
			hidpi_sug = 1;
	}

	if (do_probe) {
		printf("DRM_CARD=%s\n", drm.card_path);
		printf("DRM_CONNECTOR=%s\n", drm.conn_name);
		printf("DRM_WIDTH=%u\n", (unsigned)drm.mode.hdisplay);
		printf("DRM_HEIGHT=%u\n", (unsigned)drm.mode.vdisplay);
		printf("DRM_HZ=%u\n", (unsigned)hz);
		printf("DRM_MM_WIDTH=%u\n", (unsigned)drm.mm_width);
		printf("DRM_MM_HEIGHT=%u\n", (unsigned)drm.mm_height);
		printf("DRM_HIDPI=%d\n", hidpi_sug);
		close(drm.fd);
		return 0;
	}

	int exit_code = 0;
	bool use_dev = false;
	int fb_fd = -1;
	uint8_t *fb_map = NULL;
	size_t fb_map_size = 0;
	struct xnu_fb_info fb_info = {0};
	int tty_fd = -1;
	bool tty_gfx = false;
	bool drm_master = false;
	struct drm_buf bufs[2] = {{0}, {0}};
	uint32_t dw = drm.mode.hdisplay, dh = drm.mode.vdisplay;
	struct input_state is = {
		.out_fd = -1,
		.ptr_x = (double)dw / 2.0,
		.ptr_y = (double)dh / 2.0,
		.scr_w = dw,
		.scr_h = dh,
		.grab = grab_input,
		.rel_mouse = rel_mouse,
		.natural_scroll = natural_scroll,
	};

	/* Helper state: acquire DRM master, switch TTY to graphics, allocate double buffers. */
	bool display_ready = false;
	if (early_black) {
		if (drmSetMaster(drm.fd) < 0 && errno != EACCES) {
			fprintf(stderr, "xnu-drm-kiosk: warning: drmSetMaster(%s) failed: %s\n",
				drm.card_path, strerror(errno));
		}
		drm_master = true;
		if (tty_path && tty_path[0])
			tty_fd = open(tty_path, O_RDWR | O_CLOEXEC);
		else if (isatty(STDIN_FILENO))
			tty_fd = STDIN_FILENO;
		else
			tty_fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
		if (tty_fd >= 0 && ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) == 0)
			tty_gfx = true;
		drm.saved_crtc = drmModeGetCrtc(drm.fd, drm.crtc_id);
		if (!create_dumb_buf(drm.fd, dw, dh, &bufs[0]) ||
		    !create_dumb_buf(drm.fd, dw, dh, &bufs[1])) {
			fprintf(stderr, "xnu-drm-kiosk: failed to allocate DRM dumb buffers (%ux%u)\n", dw, dh);
			exit_code = 1;
			goto cleanup;
		}
		memset(bufs[0].map, 0, bufs[0].size);
		if (drmModeSetCrtc(drm.fd, drm.crtc_id, bufs[0].fb_id, 0, 0,
				   &drm.conn_id, 1, &drm.mode) < 0) {
			fprintf(stderr, "xnu-drm-kiosk: drmModeSetCrtc(%s %s %ux%u@%uHz) failed: %s\n",
				drm.card_path, drm.conn_name, dw, dh, hz, strerror(errno));
			exit_code = 1;
			goto cleanup;
		}
		display_ready = true;
		if (enable_input)
			scan_evdevs(&is);
	}

	/* Open framebuffer source: prefer zero-copy /dev/xnu-fb */
	uint64_t deadline = now_ms() + (uint64_t)(wait_sec > 0 ? wait_sec : 0) * 1000ULL;
	uint64_t last_wait_rescan = now_ms();
	while (!g_stop) {
		fb_fd = open(fb_dev_path, O_RDONLY | O_CLOEXEC);
		if (fb_fd >= 0) {
			if (ioctl(fb_fd, XNU_FB_GET_INFO, &fb_info) == 0 &&
			    (fb_info.flags & XNU_FB_FLAG_ACTIVE) && fb_info.size > 0) {
				fb_map = mmap(NULL, (size_t)fb_info.size, PROT_READ, MAP_SHARED, fb_fd, 0);
				if (fb_map != MAP_FAILED) {
					fb_map_size = (size_t)fb_info.size;
					use_dev = true;
					break;
				}
				fb_map = NULL;
			}
			close(fb_fd);
			fb_fd = -1;
		}
		if (fb_file_path && raw_w && raw_h) {
			struct stat st;
			if (stat(fb_file_path, &st) == 0 && (size_t)st.st_size >= (size_t)raw_w * raw_h * 4) {
				fb_fd = open(fb_file_path, O_RDONLY | O_CLOEXEC);
				if (fb_fd >= 0) {
					fb_map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fb_fd, 0);
					if (fb_map != MAP_FAILED) {
						fb_map_size = (size_t)st.st_size;
						fb_info.width = raw_w;
						fb_info.height = raw_h;
						fb_info.stride = raw_w * 4;
						fb_info.refresh_hz = hz;
						fb_info.size = (uint64_t)st.st_size;
						use_dev = false;
						break;
					}
					fb_map = NULL;
					close(fb_fd);
					fb_fd = -1;
				}
			}
		}
		if (now_ms() >= deadline)
			break;
		if (is.ndevs > 0) {
			struct pollfd epfds[MAX_EVDEVS];
			for (int i = 0; i < is.ndevs; i++)
				epfds[i] = (struct pollfd){ .fd = is.devs[i].fd, .events = POLLIN };
			int pr = poll(epfds, (nfds_t)is.ndevs, 100);
			if (pr > 0) {
				for (int i = is.ndevs - 1; i >= 0; i--) {
					if (epfds[i].revents & (POLLIN | POLLHUP | POLLERR))
						handle_evdev_read(&is, i);
				}
			}
			if (now_ms() - last_wait_rescan >= 2000ULL) {
				scan_evdevs(&is);
				last_wait_rescan = now_ms();
			}
		} else {
			usleep(100000);
			if (early_black && enable_input && now_ms() - last_wait_rescan >= 1000ULL) {
				scan_evdevs(&is);
				last_wait_rescan = now_ms();
			}
		}
	}

	if (!fb_map) {
		if (!g_stop) {
			fprintf(stderr, "xnu-drm-kiosk: timed out waiting for %s\n", fb_dev_path);
			exit_code = 1;
		}
		goto cleanup;
	}

	if (!display_ready) {
		/* Acquire DRM master and switch console TTY to graphics mode if attached */
		if (drmSetMaster(drm.fd) < 0 && errno != EACCES) {
			fprintf(stderr, "xnu-drm-kiosk: warning: drmSetMaster(%s) failed: %s\n",
				drm.card_path, strerror(errno));
		}
		drm_master = true;
		if (tty_path && tty_path[0])
			tty_fd = open(tty_path, O_RDWR | O_CLOEXEC);
		else if (isatty(STDIN_FILENO))
			tty_fd = STDIN_FILENO;
		else
			tty_fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
		if (tty_fd >= 0 && ioctl(tty_fd, KDSETMODE, KD_GRAPHICS) == 0)
			tty_gfx = true;

		drm.saved_crtc = drmModeGetCrtc(drm.fd, drm.crtc_id);

		if (!create_dumb_buf(drm.fd, dw, dh, &bufs[0]) ||
		    !create_dumb_buf(drm.fd, dw, dh, &bufs[1])) {
			fprintf(stderr, "xnu-drm-kiosk: failed to allocate DRM dumb buffers (%ux%u)\n", dw, dh);
			exit_code = 1;
			goto cleanup;
		}
	}

	int back = 1;
	if (display_ready) {
		blit_to_drm(fb_map, fb_info.width, fb_info.height, fb_info.stride,
			    bufs[1].map, dw, dh, bufs[1].pitch);
		if (drmModeSetCrtc(drm.fd, drm.crtc_id, bufs[1].fb_id, 0, 0,
				   &drm.conn_id, 1, &drm.mode) < 0) {
			fprintf(stderr, "xnu-drm-kiosk: drmModeSetCrtc(%s %s %ux%u@%uHz) failed: %s\n",
				drm.card_path, drm.conn_name, dw, dh, hz, strerror(errno));
			exit_code = 1;
			goto cleanup;
		}
		back = 0;
	} else {
		blit_to_drm(fb_map, fb_info.width, fb_info.height, fb_info.stride,
			    bufs[0].map, dw, dh, bufs[0].pitch);
		if (drmModeSetCrtc(drm.fd, drm.crtc_id, bufs[0].fb_id, 0, 0,
				   &drm.conn_id, 1, &drm.mode) < 0) {
			fprintf(stderr, "xnu-drm-kiosk: drmModeSetCrtc(%s %s %ux%u@%uHz) failed: %s\n",
				drm.card_path, drm.conn_name, dw, dh, hz, strerror(errno));
			exit_code = 1;
			goto cleanup;
		}
		back = 1;
	}

	fprintf(stderr,
		"xnu-drm-kiosk: scanning out %s (%ux%u) -> %s %s (%ux%u@%uHz, zero-copy=%s). "
		"Press Ctrl+Alt+Backspace or Ctrl+Alt+F12 to exit.\n",
		use_dev ? fb_dev_path : fb_file_path, fb_info.width, fb_info.height,
		drm.card_path, drm.conn_name, dw, dh, hz, use_dev ? "yes" : "no");

	if (enable_input) {
		if (!input_path)
			input_path = (access("/dev/xnu-input", W_OK) == 0)
			    ? "/dev/xnu-input" : "/var/tmp/xnu-x86-input";
		if (input_path[0]) {
			struct stat st;
			if (stat(input_path, &st) == 0 && S_ISCHR(st.st_mode))
				is.out_fd = open(input_path, O_WRONLY | O_CLOEXEC);
			else
				is.out_fd = open(input_path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0666);
			if (is.out_fd >= 0)
				scan_evdevs(&is);
			else
				fprintf(stderr, "xnu-drm-kiosk: warning: cannot open %s: %s\n",
					input_path, strerror(errno));
		}
	}

	bool can_flip = true;
	struct flip_ctx fctx = { .pending = false };
	drmEventContext evctx = {
		.version = DRM_EVENT_CONTEXT_VERSION,
		.page_flip_handler = on_page_flip,
	};
	uint64_t last_rescan = now_ms();
	uint64_t last_present = now_ms();
	uint64_t last_seq = fb_info.seq;
	uint32_t prev_w = fb_info.width;
	uint32_t prev_h = fb_info.height;
	uint64_t frame_interval_ms = (hz >= 24) ? (1000ULL / hz) : 16ULL;
	bool need_present = false;
	bool pipe_driven = use_dev && ((fb_info.flags & XNU_FB_FLAG_PIPE) != 0);

	while (!g_stop) {
		struct pollfd pfds[2 + MAX_EVDEVS];
		int nfds = 0;
		int drm_pfd = -1, fb_pfd = -1;

		if (fctx.pending) {
			drm_pfd = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = drm.fd, .events = POLLIN };
		}
		if (use_dev) {
			fb_pfd = nfds;
			pfds[nfds++] = (struct pollfd){ .fd = fb_fd, .events = POLLIN };
		}
		int ev_base = nfds;
		for (int i = 0; i < is.ndevs; i++)
			pfds[nfds++] = (struct pollfd){ .fd = is.devs[i].fd, .events = POLLIN };

		int timeout;
		if (need_present && !fctx.pending)
			timeout = 0;
		else if (pipe_driven && !fctx.pending)
			timeout = 500;
		else
			timeout = (int)frame_interval_ms;
		int pr = poll(pfds, (nfds_t)nfds, timeout);
		if (pr < 0 && errno == EINTR)
			continue;

		if (drm_pfd >= 0 && (pfds[drm_pfd].revents & POLLIN))
			drmHandleEvent(drm.fd, &evctx);

		if (fb_pfd >= 0) {
			if (pfds[fb_pfd].revents & (POLLHUP | POLLERR)) {
				fprintf(stderr, "xnu-drm-kiosk: /dev/xnu-fb closed (guest halted)\n");
				break;
			}
			if (pfds[fb_pfd].revents & POLLIN)
				need_present = true;
		}

		for (int i = is.ndevs - 1; i >= 0; i--) {
			if (pfds[ev_base + i].revents & (POLLIN | POLLHUP | POLLERR))
				handle_evdev_read(&is, i);
		}

		uint64_t now = now_ms();
		if (enable_input && is.out_fd >= 0 && now - last_rescan >= 2000ULL) {
			scan_evdevs(&is);
			last_rescan = now;
		}

		/* Periodic refresh only when DisplayPipe notifications are not active
		 * (early boot console, CompositorSW / GPU=off, or legacy raw file mode). */
		if (!pipe_driven && now - last_present >= frame_interval_ms)
			need_present = true;

		if (need_present && !fctx.pending) {
			bool skip_blit = false;
			if (use_dev) {
				struct xnu_fb_info cur = {0};
				if (ioctl(fb_fd, XNU_FB_GET_INFO, &cur) == 0) {
					if (!(cur.flags & XNU_FB_FLAG_ACTIVE))
						break;
					bool now_pipe = (cur.flags & XNU_FB_FLAG_PIPE) != 0;
					if (now_pipe && !pipe_driven)
						fprintf(stderr, "xnu-drm-kiosk: DisplayPipe active, switching to event-driven zero-idle scanout\n");
					pipe_driven = now_pipe;
					if (cur.width != prev_w || cur.height != prev_h) {
						fprintf(stderr, "xnu-drm-kiosk: guest mode changed %ux%u -> %ux%u\n",
							prev_w, prev_h, cur.width, cur.height);
						prev_w = cur.width;
						prev_h = cur.height;
					} else if (pipe_driven && cur.seq == last_seq) {
						skip_blit = true;
					}
					fb_info = cur;
					last_seq = cur.seq;
				}
			}
			if (!skip_blit) {
				blit_to_drm(fb_map, fb_info.width, fb_info.height, fb_info.stride,
					    bufs[back].map, dw, dh, bufs[back].pitch);
				if (can_flip) {
					int err = drmModePageFlip(drm.fd, drm.crtc_id, bufs[back].fb_id,
								  DRM_MODE_PAGE_FLIP_EVENT, &fctx);
					if (err == 0) {
						fctx.pending = true;
						back ^= 1;
					} else if (errno == EINVAL || errno == EOPNOTSUPP) {
						can_flip = false;
						drmModeSetCrtc(drm.fd, drm.crtc_id, bufs[back].fb_id, 0, 0,
							       &drm.conn_id, 1, &drm.mode);
						back ^= 1;
					}
				} else {
					drmModeSetCrtc(drm.fd, drm.crtc_id, bufs[back].fb_id, 0, 0,
						       &drm.conn_id, 1, &drm.mode);
					back ^= 1;
				}
			}
			last_present = now;
			need_present = false;
		}
	}

cleanup:
	close_evdevs(&is);
	if (is.out_fd >= 0)
		close(is.out_fd);
	if (drm.saved_crtc) {
		drmModeSetCrtc(drm.fd, drm.saved_crtc->crtc_id, drm.saved_crtc->buffer_id,
			       drm.saved_crtc->x, drm.saved_crtc->y, &drm.conn_id, 1,
			       &drm.saved_crtc->mode);
		drmModeFreeCrtc(drm.saved_crtc);
	}
	destroy_dumb_buf(drm.fd, &bufs[0]);
	destroy_dumb_buf(drm.fd, &bufs[1]);
	if (tty_gfx)
		ioctl(tty_fd, KDSETMODE, KD_TEXT);
	if (tty_fd >= 0 && tty_fd != STDIN_FILENO)
		close(tty_fd);
	if (drm_master)
		drmDropMaster(drm.fd);
	if (fb_map)
		munmap(fb_map, fb_map_size);
	if (fb_fd >= 0)
		close(fb_fd);
	close(drm.fd);
	if (g_hotkey)
		return XNU_KIOSK_EXIT_HOTKEY;
	return exit_code;
}

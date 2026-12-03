// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_drm.c: Direct fullscreen Linux DRM/KMS scanout for xnud with zero-copy
 * /dev/xnu-fb mmap, event-driven DisplayPipe VSync page flips, live display
 * hotplug (NETLINK_KOBJECT_UEVENT SUBSYSTEM=drm change), and VT suspend/resume.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/kd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "xnud.h"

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

#define XNU_FB_FLAG_ACTIVE (1U << 0)
#define XNU_FB_FLAG_PIPE   (1U << 1)
#define XNU_FB_GET_INFO    _IOR('F', 1, struct xnu_fb_info)

struct drm_buf {
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint64_t size;
	uint8_t *map;
};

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

struct xnud_drm {
	int epfd;
	struct xnud_input *input;

	const char *want_card;
	const char *want_conn;
	const char *want_mode;
	const char *tty_path;
	const char *bus_dev_path;
	const char *fb_dev_path;
	const char *fb_file_path;
	uint32_t raw_w;
	uint32_t raw_h;
	bool early_black;
	uint64_t fb_deadline_ms;

	struct drm_pick pick;
	struct drm_buf bufs[2];
	uint32_t dw, dh, hz;
	int back;
	int tty_fd;
	bool tty_gfx;
	bool drm_master;
	bool display_ready;
	bool output_connected;
	bool suspended;

	bool use_dev;
	bool use_bus;
	int fb_fd;
	uint8_t *fb_map;
	size_t fb_map_size;
	struct xnu_fb_info fb_info;
	uint64_t last_seq;
	uint32_t prev_w, prev_h;
	uint64_t last_present_ms;
	uint64_t frame_interval_ms;
	bool pipe_driven;
	bool need_present;
	bool can_flip;
	bool flip_pending;
	uint64_t hotplug_count;
};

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

static bool probe_connector_on_fd(int fd, const char *card_path,
				  const char *want_conn, const char *want_mode,
				  struct drm_pick *pick)
{
	drmModeRes *res = drmModeGetResources(fd);
	if (!res)
		return false;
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
				snprintf(pick->card_path, sizeof(pick->card_path), "%s", card_path);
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
	return found;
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
		if (probe_connector_on_fd(fd, path, want_conn, want_mode, pick))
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
	if (b->fb_id && fd >= 0)
		drmModeRmFB(fd, b->fb_id);
	if (b->handle && fd >= 0) {
		struct drm_mode_destroy_dumb dreq = { .handle = b->handle };
		drmIoctl(fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
	}
	memset(b, 0, sizeof(*b));
}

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

int xnud_drm_run_probe(const char *want_card, const char *want_conn, const char *want_mode)
{
	struct drm_pick pick;
	if (!probe_drm(want_card, want_conn, want_mode, &pick)) {
		xnud_err("drm", "no connected DRM KMS display found");
		return 1;
	}
	uint32_t hz = mode_hz(&pick.mode);
	int hidpi_sug = (pick.mode.hdisplay >= 2560) ? 1 : 0;
	if (pick.mm_width >= 100 && pick.mm_height >= 100) {
		uint64_t ppi = ((uint64_t)pick.mode.hdisplay * 254ULL) / ((uint64_t)pick.mm_width * 10ULL);
		if (ppi >= 140)
			hidpi_sug = 1;
	}
	printf("DRM_CARD=%s\n", pick.card_path);
	printf("DRM_CONNECTOR=%s\n", pick.conn_name);
	printf("DRM_WIDTH=%u\n", (unsigned)pick.mode.hdisplay);
	printf("DRM_HEIGHT=%u\n", (unsigned)pick.mode.vdisplay);
	printf("DRM_HZ=%u\n", (unsigned)hz);
	printf("DRM_MM_WIDTH=%u\n", (unsigned)pick.mm_width);
	printf("DRM_MM_HEIGHT=%u\n", (unsigned)pick.mm_height);
	printf("DRM_HIDPI=%d\n", hidpi_sug);
	close(pick.fd);
	return 0;
}

static bool acquire_display_resources(struct xnud_drm *drm, bool scanout_black)
{
	if (drmSetMaster(drm->pick.fd) < 0 && errno != EACCES)
		xnud_log("drm", "warning: drmSetMaster(%s) failed: %s",
			 drm->pick.card_path, strerror(errno));
	drm->drm_master = true;

	if (drm->tty_fd < 0) {
		if (drm->tty_path && drm->tty_path[0])
			drm->tty_fd = open(drm->tty_path, O_RDWR | O_CLOEXEC);
		else if (isatty(STDIN_FILENO))
			drm->tty_fd = STDIN_FILENO;
		else
			drm->tty_fd = open("/dev/tty0", O_RDWR | O_CLOEXEC);
	}
	if (drm->tty_fd >= 0 && ioctl(drm->tty_fd, KDSETMODE, KD_GRAPHICS) == 0)
		drm->tty_gfx = true;

	if (!drm->pick.saved_crtc)
		drm->pick.saved_crtc = drmModeGetCrtc(drm->pick.fd, drm->pick.crtc_id);

	if (!create_dumb_buf(drm->pick.fd, drm->dw, drm->dh, &drm->bufs[0]) ||
	    !create_dumb_buf(drm->pick.fd, drm->dw, drm->dh, &drm->bufs[1])) {
		xnud_err("drm", "failed to allocate DRM dumb buffers (%ux%u)", drm->dw, drm->dh);
		return false;
	}
	drm->can_flip = true;
	drm->flip_pending = false;
	drm->back = 1;

	if (scanout_black) {
		memset(drm->bufs[0].map, 0, drm->bufs[0].size);
		if (drmModeSetCrtc(drm->pick.fd, drm->pick.crtc_id, drm->bufs[0].fb_id, 0, 0,
				   &drm->pick.conn_id, 1, &drm->pick.mode) < 0) {
			xnud_err("drm", "drmModeSetCrtc(%s %s %ux%u@%uHz) failed: %s",
				 drm->pick.card_path, drm->pick.conn_name,
				 drm->dw, drm->dh, drm->hz, strerror(errno));
			return false;
		}
	}
	drm->display_ready = true;
	drm->output_connected = true;
	return true;
}

static void release_display_resources(struct xnud_drm *drm)
{
	if (drm->pick.saved_crtc && drm->pick.fd >= 0) {
		drmModeSetCrtc(drm->pick.fd, drm->pick.saved_crtc->crtc_id,
			       drm->pick.saved_crtc->buffer_id,
			       drm->pick.saved_crtc->x, drm->pick.saved_crtc->y,
			       &drm->pick.conn_id, 1, &drm->pick.saved_crtc->mode);
		drmModeFreeCrtc(drm->pick.saved_crtc);
		drm->pick.saved_crtc = NULL;
	}
	destroy_dumb_buf(drm->pick.fd, &drm->bufs[0]);
	destroy_dumb_buf(drm->pick.fd, &drm->bufs[1]);
	if (drm->tty_gfx && drm->tty_fd >= 0) {
		(void)ioctl(drm->tty_fd, KDSETMODE, KD_TEXT);
		drm->tty_gfx = false;
	}
	if (drm->tty_fd >= 0 && drm->tty_fd != STDIN_FILENO) {
		close(drm->tty_fd);
		drm->tty_fd = -1;
	}
	if (drm->drm_master && drm->pick.fd >= 0) {
		drmDropMaster(drm->pick.fd);
		drm->drm_master = false;
	}
	drm->display_ready = false;
	drm->flip_pending = false;
}

static void on_page_flip(int fd, unsigned int frame, unsigned int sec,
			 unsigned int usec, void *data)
{
	(void)fd; (void)frame; (void)sec; (void)usec;
	struct xnud_drm *drm = data;
	drm->flip_pending = false;
}

static bool read_fb_info_fd(int fd, bool use_bus, struct xnu_fb_info *out)
{
	memset(out, 0, sizeof(*out));
	if (use_bus) {
		struct fki_bus_uapi_shm_info sh;
		memset(&sh, 0, sizeof(sh));
		sh.slot = FKI_BUS_SHM_FB;
		if (ioctl(fd, FKI_BUS_SHM_INFO, &sh) < 0)
			return false;
		out->width = (uint32_t)(sh.meta0 >> 32);
		out->height = (uint32_t)(sh.meta0 & 0xffffffffU);
		out->stride = (uint32_t)(sh.meta1 >> 32);
		out->scale_hint = (uint32_t)((sh.meta1 >> 16) & 0xffffU);
		out->refresh_hz = (uint32_t)(sh.meta1 & 0xffffU);
		out->native_width = (uint32_t)(sh.init_meta0 >> 32);
		out->native_height = (uint32_t)(sh.init_meta0 & 0xffffffffU);
		out->flags = sh.flags;
		out->size = sh.size;
		out->seq = sh.seq;
		return true;
	}
	return ioctl(fd, XNU_FB_GET_INFO, out) == 0;
}

static bool present_now(struct xnud_drm *drm, uint64_t now, bool force_setcrtc)
{
	if (!drm->fb_map || !drm->display_ready || !drm->output_connected || drm->suspended)
		return false;
	if (!force_setcrtc && drm->flip_pending)
		return false;

	bool skip_blit = false;
	if (drm->use_dev && !force_setcrtc) {
		struct xnu_fb_info cur;
		if (read_fb_info_fd(drm->fb_fd, drm->use_bus, &cur)) {
			if (!(cur.flags & XNU_FB_FLAG_ACTIVE))
				return true; /* guest halted */
			bool now_pipe = (cur.flags & XNU_FB_FLAG_PIPE) != 0;
			if (now_pipe && !drm->pipe_driven)
				xnud_log("drm", "DisplayPipe active, switching to event-driven zero-idle scanout");
			drm->pipe_driven = now_pipe;
			if (cur.width != drm->prev_w || cur.height != drm->prev_h) {
				xnud_log("drm", "guest mode changed %ux%u -> %ux%u",
					 drm->prev_w, drm->prev_h, cur.width, cur.height);
				drm->prev_w = cur.width;
				drm->prev_h = cur.height;
			} else if (drm->pipe_driven && cur.seq == drm->last_seq) {
				skip_blit = true;
			}
			drm->fb_info = cur;
			drm->last_seq = cur.seq;
		}
	}

	if (!skip_blit) {
		int idx = drm->back;
		blit_to_drm(drm->fb_map, drm->fb_info.width, drm->fb_info.height,
			    drm->fb_info.stride, drm->bufs[idx].map,
			    drm->dw, drm->dh, drm->bufs[idx].pitch);
		if (!force_setcrtc && drm->can_flip) {
			int err = drmModePageFlip(drm->pick.fd, drm->pick.crtc_id,
						  drm->bufs[idx].fb_id,
						  DRM_MODE_PAGE_FLIP_EVENT, drm);
			if (err == 0) {
				drm->flip_pending = true;
				drm->back ^= 1;
			} else if (errno == EINVAL || errno == EOPNOTSUPP) {
				drm->can_flip = false;
				(void)drmModeSetCrtc(drm->pick.fd, drm->pick.crtc_id,
						     drm->bufs[idx].fb_id, 0, 0,
						     &drm->pick.conn_id, 1, &drm->pick.mode);
				drm->back ^= 1;
			}
		} else {
			(void)drmModeSetCrtc(drm->pick.fd, drm->pick.crtc_id,
					     drm->bufs[idx].fb_id, 0, 0,
					     &drm->pick.conn_id, 1, &drm->pick.mode);
			drm->flip_pending = false;
			drm->back ^= 1;
		}
	}
	drm->last_present_ms = now;
	drm->need_present = false;
	return false;
}

struct xnud_drm *xnud_drm_create(int epfd, const struct xnud_config *cfg,
				 struct xnud_input *input)
{
	struct xnud_drm *drm = calloc(1, sizeof(*drm));
	if (!drm)
		return NULL;
	drm->epfd = epfd;
	drm->input = input;
	drm->want_card = cfg->want_card;
	drm->want_conn = cfg->want_conn;
	drm->want_mode = cfg->want_mode;
	drm->tty_path = cfg->tty_path;
	drm->bus_dev_path = cfg->bus_dev_path ? cfg->bus_dev_path : FKI_BUS_DEV_PATH;
	drm->fb_dev_path = cfg->fb_dev_path ? cfg->fb_dev_path : "/dev/xnu-fb";
	drm->fb_file_path = cfg->fb_file_path;
	drm->raw_w = cfg->raw_w;
	drm->raw_h = cfg->raw_h;
	drm->early_black = cfg->early_black;
	drm->pick.fd = -1;
	drm->tty_fd = -1;
	drm->fb_fd = -1;
	drm->can_flip = true;

	/* Retry up to 3s for DP link retraining after rapid service restarts. */
	bool found = false;
	for (int t = 0; t < 15; t++) {
		if (probe_drm(drm->want_card, drm->want_conn, drm->want_mode, &drm->pick)) {
			found = true;
			break;
		}
		if (t + 1 < 15)
			usleep(200000);
	}
	if (!found) {
		xnud_err("drm", "no connected DRM KMS display found");
		free(drm);
		return NULL;
	}

	drm->dw = drm->pick.mode.hdisplay;
	drm->dh = drm->pick.mode.vdisplay;
	drm->hz = mode_hz(&drm->pick.mode);
	drm->frame_interval_ms = (drm->hz >= 24) ? (1000ULL / drm->hz) : 16ULL;
	drm->fb_deadline_ms = xnud_now_ms() + (uint64_t)(cfg->wait_sec > 0 ? cfg->wait_sec : 0) * 1000ULL;

	if (epfd >= 0)
		(void)xnud_ep_add(epfd, drm->pick.fd, EPOLLIN, XNUD_EP_DRM);

	if (drm->early_black) {
		if (!acquire_display_resources(drm, true)) {
			xnud_drm_destroy(drm);
			return NULL;
		}
		xnud_log("drm", "early-black active on %s %s (%ux%u@%uHz)",
			 drm->pick.card_path, drm->pick.conn_name,
			 drm->dw, drm->dh, drm->hz);
	}
	return drm;
}

void xnud_drm_destroy(struct xnud_drm *drm)
{
	if (!drm)
		return;
	release_display_resources(drm);
	if (drm->fb_map) {
		munmap(drm->fb_map, drm->fb_map_size);
		drm->fb_map = NULL;
	}
	if (drm->fb_fd >= 0) {
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, drm->fb_fd);
		close(drm->fb_fd);
		drm->fb_fd = -1;
	}
	if (drm->pick.fd >= 0) {
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, drm->pick.fd);
		close(drm->pick.fd);
		drm->pick.fd = -1;
	}
	free(drm);
}

uint32_t xnud_drm_width(const struct xnud_drm *drm) { return drm ? drm->dw : 0; }
uint32_t xnud_drm_height(const struct xnud_drm *drm) { return drm ? drm->dh : 0; }
bool xnud_drm_fb_ready(const struct xnud_drm *drm) { return drm && drm->fb_map != NULL; }
bool xnud_drm_pipe_driven(const struct xnud_drm *drm) { return drm && drm->pipe_driven; }
bool xnud_drm_is_suspended(const struct xnud_drm *drm) { return drm && drm->suspended; }
uint64_t xnud_drm_frame_interval_ms(const struct xnud_drm *drm) { return drm ? drm->frame_interval_ms : 16ULL; }

int xnud_drm_try_open_fb(struct xnud_drm *drm, uint64_t now)
{
	if (!drm || drm->fb_map)
		return 0;

	/* Prefer unified /dev/fki-bus SHM binding unless user explicitly overrode --fb-dev. */
	if (drm->bus_dev_path && strcmp(drm->fb_dev_path, "/dev/xnu-fb") == 0) {
		int bfd = open(drm->bus_dev_path, O_RDONLY | O_CLOEXEC);
		if (bfd >= 0) {
			__u32 slot = FKI_BUS_SHM_FB;
			struct xnu_fb_info info;
			if (ioctl(bfd, FKI_BUS_BIND_SHM, &slot) == 0 &&
			    read_fb_info_fd(bfd, true, &info) &&
			    (info.flags & XNU_FB_FLAG_ACTIVE) && info.size > 0) {
				uint8_t *p = mmap(NULL, (size_t)info.size, PROT_READ, MAP_SHARED, bfd, 0);
				if (p != MAP_FAILED) {
					drm->fb_fd = bfd;
					drm->fb_map = p;
					drm->fb_map_size = (size_t)info.size;
					drm->fb_info = info;
					drm->use_dev = true;
					drm->use_bus = true;
					if (drm->epfd >= 0)
						(void)xnud_ep_add(drm->epfd, bfd, EPOLLIN, XNUD_EP_FB);
					goto ready;
				}
			}
			close(bfd);
		}
	}

	int fd = open(drm->fb_dev_path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		struct xnu_fb_info info;
		if (read_fb_info_fd(fd, false, &info) &&
		    (info.flags & XNU_FB_FLAG_ACTIVE) && info.size > 0) {
			uint8_t *p = mmap(NULL, (size_t)info.size, PROT_READ, MAP_SHARED, fd, 0);
			if (p != MAP_FAILED) {
				drm->fb_fd = fd;
				drm->fb_map = p;
				drm->fb_map_size = (size_t)info.size;
				drm->fb_info = info;
				drm->use_dev = true;
				drm->use_bus = false;
				if (drm->epfd >= 0)
					(void)xnud_ep_add(drm->epfd, fd, EPOLLIN, XNUD_EP_FB);
				goto ready;
			}
		}
		close(fd);
	}

	if (drm->fb_file_path && drm->raw_w && drm->raw_h) {
		struct stat st;
		if (stat(drm->fb_file_path, &st) == 0 &&
		    (size_t)st.st_size >= (size_t)drm->raw_w * drm->raw_h * 4) {
			fd = open(drm->fb_file_path, O_RDONLY | O_CLOEXEC);
			if (fd >= 0) {
				uint8_t *p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
				if (p != MAP_FAILED) {
					drm->fb_fd = fd;
					drm->fb_map = p;
					drm->fb_map_size = (size_t)st.st_size;
					drm->fb_info.width = drm->raw_w;
					drm->fb_info.height = drm->raw_h;
					drm->fb_info.stride = drm->raw_w * 4;
					drm->fb_info.refresh_hz = drm->hz;
					drm->fb_info.size = (uint64_t)st.st_size;
					drm->use_dev = false;
					goto ready;
				}
				close(fd);
			}
		}
	}

	if (now >= drm->fb_deadline_ms) {
		xnud_err("drm", "timed out waiting for %s", drm->fb_dev_path);
		return -1;
	}
	return 0;

ready:
	if (!drm->suspended && !drm->display_ready) {
		if (!acquire_display_resources(drm, false))
			return -1;
	}
	drm->last_seq = drm->fb_info.seq;
	drm->prev_w = drm->fb_info.width;
	drm->prev_h = drm->fb_info.height;
	drm->pipe_driven = drm->use_dev && ((drm->fb_info.flags & XNU_FB_FLAG_PIPE) != 0);
	drm->need_present = true;

	xnud_log("drm", "scanning out %s (%ux%u) -> %s %s (%ux%u@%uHz, zero-copy=%s)",
		 drm->use_dev ? drm->fb_dev_path : drm->fb_file_path,
		 drm->fb_info.width, drm->fb_info.height,
		 drm->pick.card_path, drm->pick.conn_name,
		 drm->dw, drm->dh, drm->hz, drm->use_dev ? "yes" : "no");

	if (!drm->suspended)
		(void)present_now(drm, now, true);
	return 1;
}

void xnud_drm_on_drm_fd(struct xnud_drm *drm)
{
	if (!drm || drm->pick.fd < 0)
		return;
	drmEventContext evctx = {
		.version = DRM_EVENT_CONTEXT_VERSION,
		.page_flip_handler = on_page_flip,
	};
	drmHandleEvent(drm->pick.fd, &evctx);
	if (drm->need_present && !drm->flip_pending)
		(void)present_now(drm, xnud_now_ms(), false);
}

bool xnud_drm_on_fb_fd(struct xnud_drm *drm, uint32_t events)
{
	if (!drm)
		return false;
	if (events & (EPOLLHUP | EPOLLERR)) {
		xnud_log("drm", "%s closed (guest halted)", drm->fb_dev_path);
		return true;
	}
	if (events & EPOLLIN) {
		drm->need_present = true;
		if (!drm->suspended && !drm->flip_pending)
			return present_now(drm, xnud_now_ms(), false);
	}
	return false;
}

bool xnud_drm_on_tick(struct xnud_drm *drm, uint64_t now)
{
	if (!drm || !drm->fb_map || drm->suspended)
		return false;
	if (!drm->pipe_driven && now - drm->last_present_ms >= drm->frame_interval_ms)
		drm->need_present = true;
	if (drm->need_present && !drm->flip_pending)
		return present_now(drm, now, false);
	return false;
}

void xnud_drm_on_uevent(struct xnud_drm *drm, const struct xnud_uevent *ev)
{
	if (!drm || !ev || strcmp(ev->subsystem, "drm") != 0)
		return;
	if (strcmp(ev->action, "change") != 0)
		return;
	drm->hotplug_count++;
	if (drm->suspended || !drm->display_ready)
		return;

	struct drm_pick np;
	memset(&np, 0, sizeof(np));
	np.fd = -1;
	bool found = false;
	bool same_fd = false;

	/* First try re-probing the already-open master DRM card to avoid dropping master. */
	if (drm->pick.fd >= 0 &&
	    probe_connector_on_fd(drm->pick.fd, drm->pick.card_path,
				  drm->want_conn, drm->want_mode, &np)) {
		found = true;
		same_fd = true;
	} else if (probe_drm(drm->want_card, drm->want_conn, drm->want_mode, &np)) {
		found = true;
		same_fd = false;
	}

	if (!found) {
		if (drm->output_connected) {
			xnud_log("drm", "hotplug: all outputs disconnected; waiting for display");
			drm->output_connected = false;
			drm->flip_pending = false;
		}
		return;
	}

	uint32_t nw = np.mode.hdisplay;
	uint32_t nh = np.mode.vdisplay;
	uint32_t nhz = mode_hz(&np.mode);
	bool geom_changed = (!same_fd || np.conn_id != drm->pick.conn_id ||
			     np.crtc_id != drm->pick.crtc_id ||
			     nw != drm->dw || nh != drm->dh || nhz != drm->hz);

	if (!same_fd) {
		xnud_log("drm", "hotplug: switching card %s -> %s %s (%ux%u@%uHz)",
			 drm->pick.card_path, np.card_path, np.conn_name, nw, nh, nhz);
		destroy_dumb_buf(drm->pick.fd, &drm->bufs[0]);
		destroy_dumb_buf(drm->pick.fd, &drm->bufs[1]);
		if (drm->pick.saved_crtc) {
			drmModeFreeCrtc(drm->pick.saved_crtc);
			drm->pick.saved_crtc = NULL;
		}
		if (drm->drm_master) {
			drmDropMaster(drm->pick.fd);
			drm->drm_master = false;
		}
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, drm->pick.fd);
		close(drm->pick.fd);
		drm->pick = np;
		if (drmSetMaster(drm->pick.fd) == 0 || errno == EACCES)
			drm->drm_master = true;
		if (drm->epfd >= 0)
			(void)xnud_ep_add(drm->epfd, drm->pick.fd, EPOLLIN, XNUD_EP_DRM);
		drm->pick.saved_crtc = drmModeGetCrtc(drm->pick.fd, drm->pick.crtc_id);
	} else if (geom_changed) {
		xnud_log("drm", "hotplug: display changed %s (%ux%u@%uHz) -> %s (%ux%u@%uHz)",
			 drm->pick.conn_name, drm->dw, drm->dh, drm->hz,
			 np.conn_name, nw, nh, nhz);
		destroy_dumb_buf(drm->pick.fd, &drm->bufs[0]);
		destroy_dumb_buf(drm->pick.fd, &drm->bufs[1]);
		np.saved_crtc = drm->pick.saved_crtc;
		drm->pick = np;
	} else {
		xnud_log("drm", "hotplug: re-applying %s %s (%ux%u@%uHz)",
			 drm->pick.card_path, drm->pick.conn_name, nw, nh, nhz);
	}

	if (geom_changed || !drm->bufs[0].fb_id) {
		drm->dw = nw;
		drm->dh = nh;
		drm->hz = nhz;
		drm->frame_interval_ms = (nhz >= 24) ? (1000ULL / nhz) : 16ULL;
		if (!create_dumb_buf(drm->pick.fd, drm->dw, drm->dh, &drm->bufs[0]) ||
		    !create_dumb_buf(drm->pick.fd, drm->dw, drm->dh, &drm->bufs[1])) {
			xnud_err("drm", "hotplug: failed to allocate dumb buffers (%ux%u)",
				 drm->dw, drm->dh);
			drm->output_connected = false;
			return;
		}
		if (drm->input)
			xnud_input_set_screen_size(drm->input, drm->dw, drm->dh);
	}

	drm->output_connected = true;
	drm->can_flip = true;
	drm->flip_pending = false;
	drm->back = 0;

	if (drm->fb_map) {
		(void)present_now(drm, xnud_now_ms(), true);
	} else {
		memset(drm->bufs[0].map, 0, drm->bufs[0].size);
		(void)drmModeSetCrtc(drm->pick.fd, drm->pick.crtc_id, drm->bufs[0].fb_id, 0, 0,
				     &drm->pick.conn_id, 1, &drm->pick.mode);
		drm->back = 1;
	}
}

void xnud_drm_suspend(struct xnud_drm *drm)
{
	if (!drm || drm->suspended)
		return;
	drm->suspended = true;
	release_display_resources(drm);
	xnud_log("drm", "suspended display (VT restored to text mode)");
}

bool xnud_drm_resume(struct xnud_drm *drm)
{
	if (!drm || !drm->suspended)
		return true;
	/* Re-probe active connector in case a monitor changed while detached. */
	struct drm_pick np;
	memset(&np, 0, sizeof(np));
	np.fd = -1;
	if (drm->pick.fd >= 0 &&
	    probe_connector_on_fd(drm->pick.fd, drm->pick.card_path,
				  drm->want_conn, drm->want_mode, &np)) {
		drm->pick.conn_id = np.conn_id;
		drm->pick.crtc_id = np.crtc_id;
		drm->pick.mode = np.mode;
		snprintf(drm->pick.conn_name, sizeof(drm->pick.conn_name), "%s", np.conn_name);
		drm->dw = np.mode.hdisplay;
		drm->dh = np.mode.vdisplay;
		drm->hz = mode_hz(&np.mode);
		drm->frame_interval_ms = (drm->hz >= 24) ? (1000ULL / drm->hz) : 16ULL;
		if (drm->input)
			xnud_input_set_screen_size(drm->input, drm->dw, drm->dh);
	}

	if (!acquire_display_resources(drm, drm->fb_map == NULL)) {
		xnud_err("drm", "failed to re-acquire DRM display on resume");
		return false;
	}
	drm->suspended = false;
	if (drm->fb_map)
		(void)present_now(drm, xnud_now_ms(), true);
	xnud_log("drm", "resumed scanout on %s %s (%ux%u@%uHz)",
		 drm->pick.card_path, drm->pick.conn_name, drm->dw, drm->dh, drm->hz);
	return true;
}

void xnud_drm_format_status(const struct xnud_drm *drm, char *buf, size_t cap)
{
	if (!drm) {
		snprintf(buf, cap, "disabled");
		return;
	}
	snprintf(buf, cap, "%s %s %ux%u@%uHz fb=%ux%u pipe=%d suspended=%d connected=%d hotplugs=%llu",
		 drm->pick.card_path, drm->pick.conn_name, drm->dw, drm->dh, drm->hz,
		 drm->fb_info.width, drm->fb_info.height,
		 drm->pipe_driven ? 1 : 0,
		 drm->suspended ? 1 : 0,
		 drm->output_connected ? 1 : 0,
		 (unsigned long long)drm->hotplug_count);
}

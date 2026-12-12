// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_drm.c: Direct fullscreen Linux DRM/KMS scanout for xnud with:
 *   - Atomic KMS (universal planes + hardware plane scaling) with legacy fallback
 *   - Zero-copy Vulkan DMA-BUF import (SOCK_SEQPACKET + SCM_RIGHTS -> PRIME -> AddFB2)
 *   - Multi-display scanout & live hotplug (up to 4 concurrent CRTCs via FKI-Bus)
 *   - Seamless SHM (/dev/fki-bus FB0..FB3 / /dev/xnu-fb) fallback & VT suspend/resume
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/kd.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "../hosted/xnu_cursor_shm.h"
#include "dmabuf_proto.h"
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

#define XNUD_DMABUF_MAX       32
#define XNUD_DMABUF_MAX_CONNS 8

struct drm_buf {
	uint32_t handle;
	uint32_t fb_id;
	uint32_t pitch;
	uint64_t size;
	uint8_t *map;
};

struct drm_atomic_props {
	uint32_t conn_crtc_id;
	uint32_t crtc_active;
	uint32_t crtc_mode_id;
	uint32_t plane_fb_id;
	uint32_t plane_crtc_id;
	uint32_t plane_src_x;
	uint32_t plane_src_y;
	uint32_t plane_src_w;
	uint32_t plane_src_h;
	uint32_t plane_crtc_x;
	uint32_t plane_crtc_y;
	uint32_t plane_crtc_w;
	uint32_t plane_crtc_h;
	uint32_t plane_in_fence_fd;
	bool valid;
};

struct probed_output {
	char conn_name[64];
	uint32_t conn_id;
	uint32_t conn_type;
	uint32_t crtc_id;
	uint32_t crtc_idx;
	uint32_t mm_width;
	uint32_t mm_height;
	bool is_builtin;
	bool hidpi;
	drmModeModeInfo mode;
};

struct xnud_drm;

struct drm_output {
	struct xnud_drm *drm;
	uint32_t unit;
	bool connected;
	bool is_builtin;
	bool hidpi;
	char conn_name[64];
	uint32_t conn_id;
	uint32_t crtc_id;
	uint32_t crtc_idx;
	uint32_t plane_id;
	uint32_t mm_width;
	uint32_t mm_height;
	uint32_t dw, dh, hz;
	drmModeModeInfo mode;
	uint32_t mode_blob_id;
	drmModeCrtc *saved_crtc;
	struct drm_atomic_props props;

	struct drm_buf bufs[2];
	int back;
	bool modeset_done;
	bool can_flip;
	bool flip_pending;
	uint32_t active_fb_id;
	uint32_t pending_fb_id;
	uint32_t active_dmabuf_surf_id;
	uint32_t pending_dmabuf_surf_id;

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
	bool need_shm_present;

	bool need_dmabuf_present;
	uint64_t dmabuf_wait_since_ms;
	int wait_fence_fd;
	uint32_t want_surf_id;
	uint32_t want_surf_w;
	uint32_t want_surf_h;
	uint64_t want_write_seq;

	struct drm_buf cursor_bos[2];
	int cursor_back;
	int active_cursor_idx;
	bool cursor_shown;
	uint32_t last_cursor_img_seq;
	uint32_t last_cursor_pos_seq;
	int cursor_x;
	int cursor_y;
	uint32_t cursor_w;
	uint32_t cursor_h;
};

struct dmabuf_entry {
	bool used;
	bool zombie;
	int owner_fd;
	int dmabuf_fd;
	uint32_t surface_id;
	uint32_t generation;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t drm_format;
	uint64_t alloc_size;
	uint64_t modifier;
	uint32_t gem_handle;
	uint32_t fb_id;
	uint64_t ready_seq;
	uint64_t write_seq;
	int fence_fd;
	bool server_busy;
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
	const char *dmabuf_sock_path;
	uint32_t raw_w;
	uint32_t raw_h;
	bool early_black;
	uint64_t fb_deadline_ms;

	int card_fd;
	char card_path[64];
	bool has_atomic;
	bool has_prime;
	bool has_modifiers;
	bool use_atomic;

	struct drm_output outputs[FKI_BUS_UAPI_DISPLAYS];
	uint32_t connected_count;

	int tty_fd;
	bool tty_gfx;
	bool drm_master;
	bool display_ready;
	bool suspended;

	int bus_fd;
	int dmabuf_listen_fd;
	int dmabuf_conns[XNUD_DMABUF_MAX_CONNS];
	struct dmabuf_entry dmabufs[XNUD_DMABUF_MAX];
	uint64_t dmabuf_ready_clock;

	int cursor_fd;
	uint8_t *cursor_map;
	size_t cursor_map_size;

	uint64_t dmabuf_flips;
	uint64_t dmabuf_unmatched_takes;
	uint64_t dmabuf_seq_regressions;
	uint64_t shm_blits;
	uint64_t hotplug_count;
	uint32_t dmabuf_consec_fails;
	bool dmabuf_disabled;
};

bool xnud_drm_dmabuf_note_failure(uint32_t *consec_fails, bool *disabled, uint32_t limit)
{
	if (!consec_fails || !disabled)
		return false;
	(*consec_fails)++;
	if (*consec_fails >= limit && !*disabled) {
		*disabled = true;
		return true;
	}
	return false;
}

enum xnud_present_action xnud_present_decide(uint64_t want_seq, bool force_modeset,
					     bool has_exact, bool has_any_ready,
					     uint64_t max_ready_seq,
					     uint64_t wait_since_ms, uint64_t now_ms,
					     uint64_t max_wait_ms)
{
	if (force_modeset)
		return has_any_ready ? XNUD_PRES_COMMIT : XNUD_PRES_WAIT;
	if (want_seq == 0)
		return has_any_ready ? XNUD_PRES_COMMIT : XNUD_PRES_WAIT;
	if (has_exact)
		return XNUD_PRES_COMMIT;
	if (max_ready_seq > want_seq)
		return XNUD_PRES_REGRESSION;
	if (wait_since_ms != 0 && now_ms >= wait_since_ms &&
	    now_ms - wait_since_ms >= max_wait_ms)
		return XNUD_PRES_UNMATCHED_DROP;
	return XNUD_PRES_WAIT;
}

void xnud_drm_dmabuf_reset(uint32_t *consec_fails, bool *disabled)
{
	if (consec_fails)
		*consec_fails = 0;
	if (disabled)
		*disabled = false;
}

static void note_dmabuf_import_fail(struct xnud_drm *drm)
{
	if (xnud_drm_dmabuf_note_failure(&drm->dmabuf_consec_fails, &drm->dmabuf_disabled, 3U)) {
		xnud_log("drm",
			 "DMA-BUF import failed %u times consecutively; falling back to SHM until next hotplug",
			 drm->dmabuf_consec_fails);
	}
}

int xnud_drm_connector_priority(uint32_t conn_type)
{
	switch (conn_type) {
	case DRM_MODE_CONNECTOR_eDP:
	case DRM_MODE_CONNECTOR_LVDS:
	case DRM_MODE_CONNECTOR_DSI:
		return 0; /* Built-in panels always become unit 0 first. */
	case DRM_MODE_CONNECTOR_DisplayPort:
		return 1;
	case DRM_MODE_CONNECTOR_HDMIA:
	case DRM_MODE_CONNECTOR_HDMIB:
		return 2;
	default:
		return 3;
	}
}

bool xnud_drm_dmabuf_can_reap(uint32_t fb_id, const uint32_t *active_fbs,
			      const uint32_t *pending_fbs, size_t n_outputs)
{
	if (!fb_id)
		return true;
	for (size_t i = 0; i < n_outputs; i++) {
		if (active_fbs && active_fbs[i] == fb_id)
			return false;
		if (pending_fbs && pending_fbs[i] == fb_id)
			return false;
	}
	return true;
}

bool xnud_drm_read_cursor_hdr(const void *shm_base, size_t shm_size, uint32_t unit,
			      uint32_t out_w, uint32_t out_h,
			      struct xnu_cursor_unit_hdr *out_hdr,
			      int *out_x, int *out_y)
{
	const size_t min_sz = (size_t)XNU_CURSOR_HEADER_SIZE +
			      (size_t)FKI_BUS_UAPI_DISPLAYS * XNU_CURSOR_PLANE_BYTES;
	if (!shm_base || shm_size < min_sz || unit >= FKI_BUS_UAPI_DISPLAYS || !out_hdr)
		return false;
	const volatile struct xnu_cursor_unit_hdr *src =
		(const volatile struct xnu_cursor_unit_hdr *)
		((const uint8_t *)shm_base + (size_t)unit * sizeof(struct xnu_cursor_unit_hdr));
	struct xnu_cursor_unit_hdr h;
	h.pos_seq = __atomic_load_n(&src->pos_seq, __ATOMIC_ACQUIRE);
	h.img_seq = __atomic_load_n(&src->img_seq, __ATOMIC_ACQUIRE);
	h.magic = src->magic;
	h.version = src->version;
	h.x = src->x;
	h.y = src->y;
	h.visible = src->visible;
	h.width = src->width;
	h.height = src->height;
	h.hot_x = src->hot_x;
	h.hot_y = src->hot_y;
	h.fb_width = src->fb_width;
	h.fb_height = src->fb_height;
	memset(h.reserved, 0, sizeof(h.reserved));
	if (h.magic != XNU_CURSOR_SHM_MAGIC || h.version != XNU_CURSOR_SHM_VERSION)
		return false;
	*out_hdr = h;
	if (out_x) {
		int cx = h.x;
		if (h.fb_width > 0 && out_w > 0 && h.fb_width != out_w)
			cx = (int)(((int64_t)h.x * (int64_t)out_w) / (int64_t)h.fb_width);
		*out_x = cx;
	}
	if (out_y) {
		int cy = h.y;
		if (h.fb_height > 0 && out_h > 0 && h.fb_height != out_h)
			cy = (int)(((int64_t)h.y * (int64_t)out_h) / (int64_t)h.fb_height);
		*out_y = cy;
	}
	return true;
}

void xnud_drm_blend_cursor_row(uint8_t *rgb_row, uint32_t row_w, int32_t dst_y,
			       const uint32_t *cursor_argb, uint32_t cur_w, uint32_t cur_h,
			       int32_t cur_x, int32_t cur_y)
{
	if (!rgb_row || !cursor_argb || cur_w == 0 || cur_h == 0)
		return;
	if (cur_w > XNU_CURSOR_MAX_DIM)
		cur_w = XNU_CURSOR_MAX_DIM;
	if (cur_h > XNU_CURSOR_MAX_DIM)
		cur_h = XNU_CURSOR_MAX_DIM;
	if (dst_y < cur_y || dst_y >= cur_y + (int32_t)cur_h)
		return;
	uint32_t sy = (uint32_t)(dst_y - cur_y);
	const uint32_t *crow = cursor_argb + (size_t)sy * XNU_CURSOR_MAX_DIM;
	for (uint32_t sx = 0; sx < cur_w; sx++) {
		int32_t dx = cur_x + (int32_t)sx;
		if (dx < 0 || dx >= (int32_t)row_w)
			continue;
		uint32_t c = crow[sx];
		uint32_t a = c >> 24;
		if (a == 0)
			continue;
		uint8_t *dst = rgb_row + (size_t)dx * 3U;
		uint32_t cr = (c >> 16) & 0xffU;
		uint32_t cg = (c >> 8) & 0xffU;
		uint32_t cb = c & 0xffU;
		if (a == 255U) {
			dst[0] = (uint8_t)cr;
			dst[1] = (uint8_t)cg;
			dst[2] = (uint8_t)cb;
		} else {
			uint32_t inv = 255U - a;
			uint32_t or = cr + ((uint32_t)dst[0] * inv + 127U) / 255U;
			uint32_t og = cg + ((uint32_t)dst[1] * inv + 127U) / 255U;
			uint32_t ob = cb + ((uint32_t)dst[2] * inv + 127U) / 255U;
			dst[0] = (uint8_t)(or > 255U ? 255U : or);
			dst[1] = (uint8_t)(og > 255U ? 255U : og);
			dst[2] = (uint8_t)(ob > 255U ? 255U : ob);
		}
	}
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
		uint64_t hz = ((uint64_t)m->clock * 1000ULL +
			       (uint64_t)m->htotal * m->vtotal / 2ULL) /
			      ((uint64_t)m->htotal * m->vtotal);
		if (hz >= 24 && hz <= 240)
			return (uint32_t)hz;
	}
	return 60;
}

static bool compute_hidpi(uint32_t w, uint32_t mm_w, uint32_t mm_h)
{
	if (w >= 2560)
		return true;
	if (mm_w >= 100 && mm_h >= 100) {
		uint64_t ppi = ((uint64_t)w * 254ULL) / ((uint64_t)mm_w * 10ULL);
		if (ppi >= 140)
			return true;
	}
	return false;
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

static int find_crtc_index(const drmModeRes *res, uint32_t crtc_id)
{
	for (int j = 0; j < res->count_crtcs; j++) {
		if (res->crtcs[j] == crtc_id)
			return j;
	}
	return -1;
}

static bool assign_crtc_for_connector(int fd, const drmModeRes *res, const drmModeConnector *conn,
				      uint32_t *used_crtc_mask, uint32_t *out_crtc_id,
				      uint32_t *out_crtc_idx)
{
	if (conn->encoder_id) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
		if (enc) {
			int idx = enc->crtc_id ? find_crtc_index(res, enc->crtc_id) : -1;
			drmModeFreeEncoder(enc);
			if (idx >= 0 && !(*used_crtc_mask & (1U << idx))) {
				*used_crtc_mask |= (1U << idx);
				*out_crtc_id = res->crtcs[idx];
				*out_crtc_idx = (uint32_t)idx;
				return true;
			}
		}
	}
	for (int i = 0; i < conn->count_encoders; i++) {
		drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoders[i]);
		if (!enc)
			continue;
		for (int j = 0; j < res->count_crtcs; j++) {
			if ((enc->possible_crtcs & (1U << j)) && !(*used_crtc_mask & (1U << j))) {
				*used_crtc_mask |= (1U << j);
				*out_crtc_id = res->crtcs[j];
				*out_crtc_idx = (uint32_t)j;
				drmModeFreeEncoder(enc);
				return true;
			}
		}
		drmModeFreeEncoder(enc);
	}
	return false;
}

static uint32_t probe_outputs_on_fd(int fd, const char *want_conn, const char *want_mode,
				    struct probed_output out[FKI_BUS_UAPI_DISPLAYS])
{
	drmModeRes *res = drmModeGetResources(fd);
	if (!res)
		return 0;

	struct probed_output cands[16];
	uint32_t ncands = 0;
	for (int c = 0; c < res->count_connectors && ncands < 16; c++) {
		drmModeConnector *conn = drmModeGetConnector(fd, res->connectors[c]);
		if (!conn)
			continue;
		char cname[64];
		snprintf(cname, sizeof(cname), "%s-%u",
			 conn_type_name(conn->connector_type), conn->connector_type_id);
		if (conn->connection == DRM_MODE_CONNECTED && conn->count_modes > 0 &&
		    (!want_conn || !want_conn[0] || strcmp(cname, want_conn) == 0)) {
			drmModeModeInfo mode;
			const char *mode_hint = (ncands == 0 || (want_conn && want_conn[0]))
						? want_mode : NULL;
			if (pick_mode(conn, mode_hint, &mode)) {
				struct probed_output *p = &cands[ncands++];
				memset(p, 0, sizeof(*p));
				snprintf(p->conn_name, sizeof(p->conn_name), "%s", cname);
				p->conn_id = conn->connector_id;
				p->conn_type = conn->connector_type;
				p->mm_width = conn->mmWidth;
				p->mm_height = conn->mmHeight;
				p->is_builtin = (xnud_drm_connector_priority(conn->connector_type) == 0);
				p->hidpi = compute_hidpi(mode.hdisplay, conn->mmWidth, conn->mmHeight);
				p->mode = mode;
			}
		}
		drmModeFreeConnector(conn);
	}

	/* Stable sort by connector priority so built-in panels (eDP/LVDS/DSI) always claim unit 0. */
	for (uint32_t i = 1; i < ncands; i++) {
		struct probed_output key = cands[i];
		int key_prio = xnud_drm_connector_priority(key.conn_type);
		uint32_t j = i;
		while (j > 0 && xnud_drm_connector_priority(cands[j - 1].conn_type) > key_prio) {
			cands[j] = cands[j - 1];
			j--;
		}
		cands[j] = key;
	}

	uint32_t used_crtcs = 0;
	uint32_t nout = 0;
	for (uint32_t i = 0; i < ncands && nout < FKI_BUS_UAPI_DISPLAYS; i++) {
		drmModeConnector *conn = drmModeGetConnector(fd, cands[i].conn_id);
		if (!conn)
			continue;
		if (assign_crtc_for_connector(fd, res, conn, &used_crtcs,
					      &cands[i].crtc_id, &cands[i].crtc_idx)) {
			out[nout++] = cands[i];
		}
		drmModeFreeConnector(conn);
	}

	drmModeFreeResources(res);
	return nout;
}

static int open_card_and_probe(const char *want_card, const char *want_conn, const char *want_mode,
			       char card_path[64], struct probed_output out[FKI_BUS_UAPI_DISPLAYS],
			       uint32_t *nout)
{
	*nout = 0;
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
		uint32_t n = probe_outputs_on_fd(fd, want_conn, want_mode, out);
		if (n > 0) {
			snprintf(card_path, 64, "%s", path);
			*nout = n;
			return fd;
		}
		close(fd);
	}
	return -1;
}

static uint32_t lookup_prop_id(int fd, uint32_t obj_id, uint32_t obj_type, const char *name)
{
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
	if (!props)
		return 0;
	uint32_t id = 0;
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
		if (!p)
			continue;
		if (strcmp(p->name, name) == 0) {
			id = p->prop_id;
			drmModeFreeProperty(p);
			break;
		}
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return id;
}

static uint64_t lookup_prop_val(int fd, uint32_t obj_id, uint32_t obj_type, const char *name,
				bool *found)
{
	*found = false;
	drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
	if (!props)
		return 0;
	uint64_t val = 0;
	for (uint32_t i = 0; i < props->count_props; i++) {
		drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
		if (!p)
			continue;
		if (strcmp(p->name, name) == 0) {
			val = props->prop_values[i];
			*found = true;
			drmModeFreeProperty(p);
			break;
		}
		drmModeFreeProperty(p);
	}
	drmModeFreeObjectProperties(props);
	return val;
}

static bool resolve_atomic_for_outputs(struct xnud_drm *drm)
{
	if (!drm->has_atomic || drm->card_fd < 0)
		return false;

	drmModePlaneRes *pres = drmModeGetPlaneResources(drm->card_fd);
	if (!pres)
		return false;

	uint32_t used_planes[FKI_BUS_UAPI_DISPLAYS] = { 0 };
	uint32_t nused = 0;
	bool all_ok = true;

	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		struct drm_output *o = &drm->outputs[u];
		memset(&o->props, 0, sizeof(o->props));
		o->plane_id = 0;
		if (!o->connected)
			continue;

		for (uint32_t i = 0; i < pres->count_planes; i++) {
			uint32_t pid = pres->planes[i];
			bool taken = false;
			for (uint32_t k = 0; k < nused; k++) {
				if (used_planes[k] == pid) {
					taken = true;
					break;
				}
			}
			if (taken)
				continue;
			drmModePlane *pl = drmModeGetPlane(drm->card_fd, pid);
			if (!pl)
				continue;
			bool match = (pl->possible_crtcs & (1U << o->crtc_idx)) != 0;
			drmModeFreePlane(pl);
			if (!match)
				continue;
			bool got_type = false;
			uint64_t ptype = lookup_prop_val(drm->card_fd, pid, DRM_MODE_OBJECT_PLANE,
							 "type", &got_type);
			if (got_type && ptype == DRM_PLANE_TYPE_PRIMARY) {
				o->plane_id = pid;
				used_planes[nused++] = pid;
				break;
			}
		}

		if (!o->plane_id) {
			all_ok = false;
			continue;
		}

		struct drm_atomic_props *pr = &o->props;
		pr->conn_crtc_id  = lookup_prop_id(drm->card_fd, o->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
		pr->crtc_active   = lookup_prop_id(drm->card_fd, o->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
		pr->crtc_mode_id  = lookup_prop_id(drm->card_fd, o->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
		pr->plane_fb_id   = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
		pr->plane_crtc_id = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
		pr->plane_src_x   = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
		pr->plane_src_y   = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
		pr->plane_src_w   = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
		pr->plane_src_h   = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
		pr->plane_crtc_x  = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
		pr->plane_crtc_y  = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
		pr->plane_crtc_w  = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
		pr->plane_crtc_h  = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");
		pr->plane_in_fence_fd = lookup_prop_id(drm->card_fd, o->plane_id, DRM_MODE_OBJECT_PLANE, "IN_FENCE_FD");

		pr->valid = pr->conn_crtc_id && pr->crtc_active && pr->crtc_mode_id &&
			    pr->plane_fb_id && pr->plane_crtc_id &&
			    pr->plane_src_x && pr->plane_src_y && pr->plane_src_w && pr->plane_src_h &&
			    pr->plane_crtc_x && pr->plane_crtc_y && pr->plane_crtc_w && pr->plane_crtc_h;
		if (pr->valid && !pr->plane_in_fence_fd) {
			xnud_log("drm", "%s: plane IN_FENCE_FD unavailable; using epoll fence wait",
				 o->conn_name);
		}
		if (!pr->valid)
			all_ok = false;
	}

	drmModeFreePlaneResources(pres);
	return all_ok;
}

static void init_card_caps(struct xnud_drm *drm)
{
	drm->has_atomic = false;
	drm->has_prime = false;
	drm->has_modifiers = false;
	drm->use_atomic = false;
	if (drm->card_fd < 0)
		return;

	uint64_t v = 0;
	if (drmGetCap(drm->card_fd, DRM_CAP_PRIME, &v) == 0 && (v & DRM_PRIME_CAP_IMPORT))
		drm->has_prime = true;
	v = 0;
	if (drmGetCap(drm->card_fd, DRM_CAP_ADDFB2_MODIFIERS, &v) == 0 && v)
		drm->has_modifiers = true;

	if (drmSetClientCap(drm->card_fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) == 0 &&
	    drmSetClientCap(drm->card_fd, DRM_CLIENT_CAP_ATOMIC, 1) == 0) {
		drm->has_atomic = true;
		drm->use_atomic = resolve_atomic_for_outputs(drm);
	}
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

static bool create_dumb_cursor_buf(int fd, struct drm_buf *b)
{
	memset(b, 0, sizeof(*b));
	struct drm_mode_create_dumb creq = {
		.width = XNU_CURSOR_MAX_DIM,
		.height = XNU_CURSOR_MAX_DIM,
		.bpp = 32,
	};
	if (drmIoctl(fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
		return false;
	b->handle = creq.handle;
	b->pitch = creq.pitch;
	b->size = creq.size;

	struct drm_mode_map_dumb mreq = { .handle = b->handle };
	if (drmIoctl(fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
		goto err_destroy;
	b->map = mmap(NULL, b->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)mreq.offset);
	if (b->map == MAP_FAILED) {
		b->map = NULL;
		goto err_destroy;
	}
	memset(b->map, 0, b->size);
	return true;

err_destroy:
	destroy_dumb_buf(fd, b);
	return false;
}

static void ensure_bus_fd(struct xnud_drm *drm)
{
	if (drm->bus_fd >= 0 || !drm->bus_dev_path || !drm->bus_dev_path[0])
		return;
	drm->bus_fd = open(drm->bus_dev_path, O_RDWR | O_CLOEXEC);
}

static void notify_bus_dmabuf(struct xnud_drm *drm, uint32_t surf_id, bool present,
			      uint32_t w, uint32_t h)
{
	ensure_bus_fd(drm);
	if (drm->bus_fd < 0)
		return;
	struct fki_bus_uapi_dmabuf_state st;
	memset(&st, 0, sizeof(st));
	st.surface_id = surf_id;
	st.present = present ? 1U : 0U;
	st.width = w;
	st.height = h;
	(void)ioctl(drm->bus_fd, FKI_BUS_DMABUF_STATE, &st);
}

void xnud_drm_push_displays(struct xnud_drm *drm)
{
	if (!drm)
		return;
	ensure_bus_fd(drm);
	if (drm->bus_fd < 0)
		return;
	bool dmabuf_ok = (drm->dmabuf_listen_fd >= 0 && drm->has_prime && !drm->suspended);
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		struct fki_bus_uapi_display d;
		memset(&d, 0, sizeof(d));
		d.unit = u;
		d.connected = o->connected ? 1U : 0U;
		if (o->connected) {
			d.width = o->dw;
			d.height = o->dh;
			d.refresh_hz = o->hz;
			d.mm_width = o->mm_width;
			d.mm_height = o->mm_height;
			if (o->is_builtin)
				d.flags |= FKI_BUS_DISPLAY_FLAG_BUILTIN;
			if (o->hidpi)
				d.flags |= FKI_BUS_DISPLAY_FLAG_HIDPI;
			if (dmabuf_ok)
				d.flags |= FKI_BUS_DISPLAY_FLAG_DMABUF;
		}
		(void)ioctl(drm->bus_fd, FKI_BUS_DISPLAY_SET, &d);
	}
}

static void dmabuf_close_fence(struct xnud_drm *drm, struct dmabuf_entry *e)
{
	if (!e || e->fence_fd < 0)
		return;
	int fd = e->fence_fd;
	e->fence_fd = -1;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		if (drm->outputs[u].wait_fence_fd == fd) {
			if (drm->epfd >= 0)
				xnud_ep_del(drm->epfd, fd);
			drm->outputs[u].wait_fence_fd = -1;
		}
	}
	close(fd);
}

static bool dmabuf_fb_in_use(const struct xnud_drm *drm, uint32_t fb_id)
{
	if (!fb_id)
		return false;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (o->active_fb_id == fb_id || o->pending_fb_id == fb_id)
			return true;
	}
	return false;
}

static bool dmabuf_entry_is_wanted(const struct xnud_drm *drm, const struct dmabuf_entry *e)
{
	if (!e || !e->used || e->zombie || !e->surface_id || !e->write_seq)
		return false;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (o->connected && o->need_dmabuf_present &&
		    o->want_surf_id == e->surface_id &&
		    o->want_write_seq == e->write_seq)
			return true;
	}
	return false;
}

static void dmabuf_release_to_server(struct xnud_drm *drm, struct dmabuf_entry *e)
{
	if (!e || !e->used || !e->server_busy)
		return;
	if (dmabuf_fb_in_use(drm, e->fb_id))
		return;
	if (dmabuf_entry_is_wanted(drm, e))
		return;
	dmabuf_close_fence(drm, e);
	if (e->owner_fd >= 0 && e->surface_id && e->generation) {
		struct xm2v_dmabuf_event ev = {
			.magic = XM2V_DMABUF_EV_MAGIC,
			.op = XM2V_DMABUF_OP_RELEASED,
			.surface_id = e->surface_id,
			.generation = e->generation,
		};
		(void)send(e->owner_fd, &ev, sizeof(ev), MSG_NOSIGNAL | MSG_DONTWAIT);
	}
	e->server_busy = false;
}

static void destroy_dmabuf_entry(struct xnud_drm *drm, struct dmabuf_entry *e)
{
	if (!e->used)
		return;
	dmabuf_close_fence(drm, e);
	if (e->fb_id && drm->card_fd >= 0)
		drmModeRmFB(drm->card_fd, e->fb_id);
	if (e->gem_handle && drm->card_fd >= 0) {
		bool shared = false;
		for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
			if (&drm->dmabufs[i] != e && drm->dmabufs[i].used &&
			    drm->dmabufs[i].gem_handle == e->gem_handle) {
				shared = true;
				break;
			}
		}
		if (!shared) {
			struct drm_gem_close creq = { .handle = e->gem_handle };
			(void)drmIoctl(drm->card_fd, DRM_IOCTL_GEM_CLOSE, &creq);
		}
	}
	if (e->dmabuf_fd >= 0)
		close(e->dmabuf_fd);
	memset(e, 0, sizeof(*e));
	e->owner_fd = -1;
	e->dmabuf_fd = -1;
	e->fence_fd = -1;
}

static void reap_zombie_dmabufs(struct xnud_drm *drm)
{
	uint32_t active[FKI_BUS_UAPI_DISPLAYS];
	uint32_t pending[FKI_BUS_UAPI_DISPLAYS];
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		active[u] = drm->outputs[u].active_fb_id;
		pending[u] = drm->outputs[u].pending_fb_id;
	}
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *e = &drm->dmabufs[i];
		if (!e->used || !e->zombie)
			continue;
		if (xnud_drm_dmabuf_can_reap(e->fb_id, active, pending, FKI_BUS_UAPI_DISPLAYS))
			destroy_dmabuf_entry(drm, e);
	}
}

static void release_all_dmabufs(struct xnud_drm *drm)
{
	notify_bus_dmabuf(drm, 0, false, 0, 0);
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		if (drm->dmabufs[i].used)
			destroy_dmabuf_entry(drm, &drm->dmabufs[i]);
	}
	/* Close renderer DMA-BUF sockets so xm2v-server drops stale slots and re-registers on resume. */
	for (int i = 0; i < XNUD_DMABUF_MAX_CONNS; i++) {
		if (drm->dmabuf_conns[i] >= 0) {
			if (drm->epfd >= 0)
				xnud_ep_del(drm->epfd, drm->dmabuf_conns[i]);
			close(drm->dmabuf_conns[i]);
			drm->dmabuf_conns[i] = -1;
		}
	}
}

static struct dmabuf_entry *find_dmabuf_by_surface(struct xnud_drm *drm, uint32_t surf_id)
{
	if (!surf_id)
		return NULL;
	struct dmabuf_entry *best = NULL;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *e = &drm->dmabufs[i];
		if (!e->used || e->zombie || e->surface_id != surf_id)
			continue;
		if (!best || e->ready_seq > best->ready_seq ||
		    (e->ready_seq == best->ready_seq && e->generation > best->generation))
			best = e;
	}
	return best;
}

static struct dmabuf_entry *find_dmabuf_by_surface_gen(struct xnud_drm *drm,
						       uint32_t surf_id, uint32_t gen)
{
	if (!surf_id || !gen)
		return NULL;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *e = &drm->dmabufs[i];
		if (e->used && !e->zombie && e->surface_id == surf_id && e->generation == gen)
			return e;
	}
	return NULL;
}

static struct dmabuf_entry *find_dmabuf_by_surface_seq(struct xnud_drm *drm,
						       uint32_t surf_id, uint64_t write_seq)
{
	if (!surf_id || !write_seq)
		return NULL;
	struct dmabuf_entry *best = NULL;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *e = &drm->dmabufs[i];
		if (!e->used || e->zombie || e->surface_id != surf_id || e->write_seq != write_seq)
			continue;
		if (!best || e->ready_seq > best->ready_seq)
			best = e;
	}
	return best;
}

static uint64_t dmabuf_max_write_seq(const struct xnud_drm *drm, uint32_t surf_id)
{
	if (!surf_id)
		return 0;
	uint64_t best = 0;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		const struct dmabuf_entry *e = &drm->dmabufs[i];
		if (e->used && !e->zombie && e->surface_id == surf_id && e->write_seq > best)
			best = e->write_seq;
	}
	return best;
}

static void dmabuf_release_superseded(struct xnud_drm *drm, uint32_t surf_id)
{
	if (!surf_id)
		return;
	struct dmabuf_entry *latest = find_dmabuf_by_surface(drm, surf_id);
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *other = &drm->dmabufs[i];
		if (other == latest || !other->used || other->zombie ||
		    other->surface_id != surf_id || !other->server_busy)
			continue;
		dmabuf_release_to_server(drm, other);
	}
}

static struct dmabuf_entry *find_dmabuf_by_fb(struct xnud_drm *drm, uint32_t fb_id)
{
	if (!fb_id)
		return NULL;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *e = &drm->dmabufs[i];
		if (e->used && e->fb_id == fb_id)
			return e;
	}
	return NULL;
}

static void dmabuf_busy_gens(struct xnud_drm *drm, uint32_t surf_id,
			     uint32_t *out_active, uint32_t *out_pending)
{
	uint32_t ag = 0, pg = 0;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (!o->connected)
			continue;
		if (o->active_fb_id && o->active_dmabuf_surf_id == surf_id) {
			const struct dmabuf_entry *e = find_dmabuf_by_fb(drm, o->active_fb_id);
			if (e && e->surface_id == surf_id)
				ag = e->generation;
		}
		if (o->pending_fb_id && o->pending_dmabuf_surf_id == surf_id) {
			const struct dmabuf_entry *e = find_dmabuf_by_fb(drm, o->pending_fb_id);
			if (e && e->surface_id == surf_id)
				pg = e->generation;
		}
	}
	if (out_active)
		*out_active = ag;
	if (out_pending)
		*out_pending = pg;
}

static int test_atomic_plane_fb(struct xnud_drm *drm, const struct drm_output *o,
				uint32_t fb_id, uint32_t src_w, uint32_t src_h)
{
	if (!drm->use_atomic || !o->connected || !o->props.valid || !o->modeset_done)
		return -ENOTSUP;
	drmModeAtomicReq *req = drmModeAtomicAlloc();
	if (!req)
		return -ENOMEM;
	const struct drm_atomic_props *pr = &o->props;
	int rc = 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_fb_id, fb_id) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_id, o->crtc_id) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_x, 0) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_y, 0) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_w, (uint64_t)src_w << 16) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_h, (uint64_t)src_h << 16) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_x, 0) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_y, 0) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_w, o->dw) < 0;
	rc |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_h, o->dh) < 0;
	int ret = 0;
	if (rc) {
		ret = -EINVAL;
	} else if (drmModeAtomicCommit(drm->card_fd, req, DRM_MODE_ATOMIC_TEST_ONLY, NULL) < 0) {
		ret = -errno;
	}
	drmModeAtomicFree(req);
	return ret;
}

static void notify_bus_flip_done(struct xnud_drm *drm, uint32_t unit);

static int commit_output_fb(struct xnud_drm *drm, struct drm_output *o,
			    uint32_t fb_id, uint32_t src_w, uint32_t src_h,
			    uint32_t dmabuf_surf_id, bool force_modeset,
			    int in_fence_fd)
{
	if (!o->connected || drm->card_fd < 0 || !fb_id)
		return -EINVAL;

	if (drm->use_atomic && o->props.valid) {
		drmModeAtomicReq *req = drmModeAtomicAlloc();
		if (!req)
			return -ENOMEM;
		const struct drm_atomic_props *pr = &o->props;
		bool do_modeset = force_modeset || !o->modeset_done;
		int err = 0;

		if (do_modeset) {
			if (!o->mode_blob_id) {
				if (drmModeCreatePropertyBlob(drm->card_fd, &o->mode,
							      sizeof(o->mode),
							      &o->mode_blob_id) < 0) {
					int e = errno;
					drmModeAtomicFree(req);
					return -e;
				}
			}
			err |= drmModeAtomicAddProperty(req, o->conn_id, pr->conn_crtc_id, o->crtc_id) < 0;
			err |= drmModeAtomicAddProperty(req, o->crtc_id, pr->crtc_active, 1) < 0;
			err |= drmModeAtomicAddProperty(req, o->crtc_id, pr->crtc_mode_id, o->mode_blob_id) < 0;
		}
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_fb_id, fb_id) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_id, o->crtc_id) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_x, 0) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_y, 0) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_w, (uint64_t)src_w << 16) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_src_h, (uint64_t)src_h << 16) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_x, 0) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_y, 0) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_w, o->dw) < 0;
		err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_h, o->dh) < 0;
		if (!do_modeset && in_fence_fd >= 0 && pr->plane_in_fence_fd) {
			err |= drmModeAtomicAddProperty(req, o->plane_id, pr->plane_in_fence_fd,
							(uint64_t)(int64_t)in_fence_fd) < 0;
		}
		if (err) {
			drmModeAtomicFree(req);
			return -EINVAL;
		}

		uint32_t flags = do_modeset
				 ? DRM_MODE_ATOMIC_ALLOW_MODESET
				 : (DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT);
		void *udata = do_modeset ? NULL : o;
		int rc = drmModeAtomicCommit(drm->card_fd, req, flags, udata);
		int saved_errno = errno;
		drmModeAtomicFree(req);
		if (rc == 0) {
			if (do_modeset) {
				uint32_t old_fb = o->active_fb_id;
				o->modeset_done = true;
				o->flip_pending = false;
				o->active_fb_id = fb_id;
				o->pending_fb_id = 0;
				o->active_dmabuf_surf_id = dmabuf_surf_id;
				o->pending_dmabuf_surf_id = 0;
				if (old_fb && old_fb != fb_id) {
					struct dmabuf_entry *oe = find_dmabuf_by_fb(drm, old_fb);
					if (oe)
						dmabuf_release_to_server(drm, oe);
				}
				reap_zombie_dmabufs(drm);
				notify_bus_flip_done(drm, o->unit);
			} else {
				o->flip_pending = true;
				o->pending_fb_id = fb_id;
				o->pending_dmabuf_surf_id = dmabuf_surf_id;
			}
			return 0;
		}
		if (saved_errno == EBUSY)
			return -EBUSY;
		if (do_modeset) {
			xnud_log("drm", "atomic modeset on %s failed (%s); falling back to legacy KMS",
				 o->conn_name, strerror(saved_errno));
			drm->use_atomic = false;
		} else {
			return -saved_errno;
		}
	}

	/* Legacy KMS path: requires 1:1 source size matching the output mode. */
	if (src_w != o->dw || src_h != o->dh)
		return -ENOTSUP;

	if (!force_modeset && o->modeset_done && o->can_flip) {
		int rc = drmModePageFlip(drm->card_fd, o->crtc_id, fb_id,
					 DRM_MODE_PAGE_FLIP_EVENT, o);
		if (rc == 0) {
			o->flip_pending = true;
			o->pending_fb_id = fb_id;
			o->pending_dmabuf_surf_id = dmabuf_surf_id;
			return 0;
		}
		if (errno == EBUSY)
			return -EBUSY;
		if (errno == EINVAL || errno == EOPNOTSUPP)
			o->can_flip = false;
		else
			return -errno;
	}

	if (drmModeSetCrtc(drm->card_fd, o->crtc_id, fb_id, 0, 0,
			   &o->conn_id, 1, &o->mode) < 0)
		return -errno;
	uint32_t old_fb = o->active_fb_id;
	o->modeset_done = true;
	o->flip_pending = false;
	o->active_fb_id = fb_id;
	o->pending_fb_id = 0;
	o->active_dmabuf_surf_id = dmabuf_surf_id;
	o->pending_dmabuf_surf_id = 0;
	if (old_fb && old_fb != fb_id) {
		struct dmabuf_entry *oe = find_dmabuf_by_fb(drm, old_fb);
		if (oe)
			dmabuf_release_to_server(drm, oe);
	}
	reap_zombie_dmabufs(drm);
	notify_bus_flip_done(drm, o->unit);
	return 0;
}

static void disable_output_crtc(struct xnud_drm *drm, struct drm_output *o)
{
	if (drm->card_fd < 0 || !o->crtc_id)
		return;
	if (drm->use_atomic && o->props.valid) {
		drmModeAtomicReq *req = drmModeAtomicAlloc();
		if (req) {
			const struct drm_atomic_props *pr = &o->props;
			(void)drmModeAtomicAddProperty(req, o->conn_id, pr->conn_crtc_id, 0);
			(void)drmModeAtomicAddProperty(req, o->crtc_id, pr->crtc_active, 0);
			(void)drmModeAtomicAddProperty(req, o->crtc_id, pr->crtc_mode_id, 0);
			(void)drmModeAtomicAddProperty(req, o->plane_id, pr->plane_fb_id, 0);
			(void)drmModeAtomicAddProperty(req, o->plane_id, pr->plane_crtc_id, 0);
			(void)drmModeAtomicCommit(drm->card_fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
			drmModeAtomicFree(req);
		}
	} else {
		(void)drmModeSetCrtc(drm->card_fd, o->crtc_id, 0, 0, 0, NULL, 0, NULL);
	}
	if (o->cursor_shown)
		(void)drmModeSetCursor(drm->card_fd, o->crtc_id, 0, 0, 0);
	o->cursor_shown = false;
	o->active_cursor_idx = -1;
	uint32_t old_fb = o->active_fb_id;
	uint32_t pend_fb = o->pending_fb_id;
	o->modeset_done = false;
	o->flip_pending = false;
	o->active_fb_id = 0;
	o->pending_fb_id = 0;
	o->active_dmabuf_surf_id = 0;
	o->pending_dmabuf_surf_id = 0;
	if (old_fb) {
		struct dmabuf_entry *oe = find_dmabuf_by_fb(drm, old_fb);
		if (oe)
			dmabuf_release_to_server(drm, oe);
	}
	if (pend_fb && pend_fb != old_fb) {
		struct dmabuf_entry *pe = find_dmabuf_by_fb(drm, pend_fb);
		if (pe)
			dmabuf_release_to_server(drm, pe);
	}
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
	char card_path[64];
	struct probed_output outs[FKI_BUS_UAPI_DISPLAYS];
	uint32_t nout = 0;
	int fd = open_card_and_probe(want_card, want_conn, want_mode, card_path, outs, &nout);
	if (fd < 0 || nout == 0) {
		xnud_err("drm", "no connected DRM KMS display found");
		return 1;
	}
	uint32_t hz = mode_hz(&outs[0].mode);
	printf("DRM_CARD=%s\n", card_path);
	printf("DRM_CONNECTOR=%s\n", outs[0].conn_name);
	printf("DRM_WIDTH=%u\n", (unsigned)outs[0].mode.hdisplay);
	printf("DRM_HEIGHT=%u\n", (unsigned)outs[0].mode.vdisplay);
	printf("DRM_HZ=%u\n", (unsigned)hz);
	printf("DRM_MM_WIDTH=%u\n", (unsigned)outs[0].mm_width);
	printf("DRM_MM_HEIGHT=%u\n", (unsigned)outs[0].mm_height);
	printf("DRM_HIDPI=%d\n", outs[0].hidpi ? 1 : 0);
	printf("DRM_DISPLAY_COUNT=%u\n", (unsigned)nout);
	close(fd);
	return 0;
}

static void apply_probed_to_output(struct drm_output *o, uint32_t unit,
				   const struct probed_output *p)
{
	o->unit = unit;
	o->connected = true;
	o->is_builtin = p->is_builtin;
	o->hidpi = p->hidpi;
	snprintf(o->conn_name, sizeof(o->conn_name), "%s", p->conn_name);
	o->conn_id = p->conn_id;
	o->crtc_id = p->crtc_id;
	o->crtc_idx = p->crtc_idx;
	o->mm_width = p->mm_width;
	o->mm_height = p->mm_height;
	o->mode = p->mode;
	o->dw = p->mode.hdisplay;
	o->dh = p->mode.vdisplay;
	o->hz = mode_hz(&p->mode);
	o->frame_interval_ms = (o->hz >= 24) ? (1000ULL / o->hz) : 16ULL;
}

static bool acquire_output_buffers(struct xnud_drm *drm, struct drm_output *o, bool scanout_black)
{
	if (!o->connected)
		return true;
	if (!o->saved_crtc)
		o->saved_crtc = drmModeGetCrtc(drm->card_fd, o->crtc_id);
	if (!o->bufs[0].fb_id) {
		if (!create_dumb_buf(drm->card_fd, o->dw, o->dh, &o->bufs[0]) ||
		    !create_dumb_buf(drm->card_fd, o->dw, o->dh, &o->bufs[1])) {
			xnud_err("drm", "failed to allocate DRM dumb buffers on %s (%ux%u)",
				 o->conn_name, o->dw, o->dh);
			return false;
		}
	}
	if (!o->cursor_bos[0].handle) {
		if (!create_dumb_cursor_buf(drm->card_fd, &o->cursor_bos[0]) ||
		    !create_dumb_cursor_buf(drm->card_fd, &o->cursor_bos[1])) {
			destroy_dumb_buf(drm->card_fd, &o->cursor_bos[0]);
			destroy_dumb_buf(drm->card_fd, &o->cursor_bos[1]);
			xnud_log("drm", "warning: hardware cursor dumb BO allocation failed on %s",
				 o->conn_name);
		}
	}
	o->cursor_back = 0;
	o->active_cursor_idx = -1;
	o->cursor_shown = false;
	o->last_cursor_img_seq = 0;
	o->last_cursor_pos_seq = 0;
	o->can_flip = true;
	o->flip_pending = false;
	o->back = 1;

	if (scanout_black) {
		memset(o->bufs[0].map, 0, o->bufs[0].size);
		int rc = commit_output_fb(drm, o, o->bufs[0].fb_id, o->dw, o->dh, 0, true, -1);
		if (rc < 0) {
			xnud_err("drm", "modeset(%s %s %ux%u@%uHz) failed: %s",
				 drm->card_path, o->conn_name, o->dw, o->dh, o->hz, strerror(-rc));
			return false;
		}
	}
	return true;
}

static void unblank_fbcon(void)
{
	static const char *const paths[] = {
		"/sys/class/graphics/fb0/blank",
		"/sys/class/graphics/fb1/blank",
	};
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		int fd = open(paths[i], O_WRONLY | O_CLOEXEC);
		if (fd >= 0) {
			(void)write(fd, "0\n", 2);
			close(fd);
		}
	}
}

static void release_output_drm(struct xnud_drm *drm, struct drm_output *o, bool restore_saved)
{
	if (restore_saved && o->saved_crtc && drm->card_fd >= 0) {
		if (o->saved_crtc->mode_valid && o->saved_crtc->buffer_id != 0) {
			(void)drmModeSetCrtc(drm->card_fd, o->saved_crtc->crtc_id,
					     o->saved_crtc->buffer_id,
					     o->saved_crtc->x, o->saved_crtc->y,
					     &o->conn_id, 1, &o->saved_crtc->mode);
		}
		drmModeFreeCrtc(o->saved_crtc);
		o->saved_crtc = NULL;
	} else if (!restore_saved && o->saved_crtc) {
		drmModeFreeCrtc(o->saved_crtc);
		o->saved_crtc = NULL;
	}
	if (o->mode_blob_id && drm->card_fd >= 0) {
		drmModeDestroyPropertyBlob(drm->card_fd, o->mode_blob_id);
		o->mode_blob_id = 0;
	}
	destroy_dumb_buf(drm->card_fd, &o->bufs[0]);
	destroy_dumb_buf(drm->card_fd, &o->bufs[1]);
	if (drm->card_fd >= 0 && o->crtc_id && o->cursor_shown)
		(void)drmModeSetCursor(drm->card_fd, o->crtc_id, 0, 0, 0);
	destroy_dumb_buf(drm->card_fd, &o->cursor_bos[0]);
	destroy_dumb_buf(drm->card_fd, &o->cursor_bos[1]);
	o->cursor_back = 0;
	o->active_cursor_idx = -1;
	o->cursor_shown = false;
	o->last_cursor_img_seq = 0;
	o->last_cursor_pos_seq = 0;
	uint32_t old_fb = o->active_fb_id;
	uint32_t pend_fb = o->pending_fb_id;
	o->modeset_done = false;
	o->flip_pending = false;
	o->active_fb_id = 0;
	o->pending_fb_id = 0;
	o->active_dmabuf_surf_id = 0;
	o->pending_dmabuf_surf_id = 0;
	if (old_fb) {
		struct dmabuf_entry *oe = find_dmabuf_by_fb(drm, old_fb);
		if (oe)
			dmabuf_release_to_server(drm, oe);
	}
	if (pend_fb && pend_fb != old_fb) {
		struct dmabuf_entry *pe = find_dmabuf_by_fb(drm, pend_fb);
		if (pe)
			dmabuf_release_to_server(drm, pe);
	}
}

static void close_output_fb(struct xnud_drm *drm, struct drm_output *o)
{
	if (o->fb_map) {
		munmap(o->fb_map, o->fb_map_size);
		o->fb_map = NULL;
		o->fb_map_size = 0;
	}
	if (o->fb_fd >= 0) {
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, o->fb_fd);
		close(o->fb_fd);
		o->fb_fd = -1;
	}
}

static bool acquire_display_resources(struct xnud_drm *drm, bool scanout_black)
{
	if (drmSetMaster(drm->card_fd) < 0 && errno != EACCES)
		xnud_log("drm", "warning: drmSetMaster(%s) failed: %s",
			 drm->card_path, strerror(errno));
	drm->drm_master = true;
	init_card_caps(drm);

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

	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		if (!drm->outputs[u].connected)
			continue;
		if (!acquire_output_buffers(drm, &drm->outputs[u], scanout_black)) {
			if (u == 0)
				return false;
			drm->outputs[u].connected = false;
		}
	}
	drm->display_ready = true;
	return true;
}

static void release_display_resources(struct xnud_drm *drm)
{
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++)
		release_output_drm(drm, &drm->outputs[u], true);
	release_all_dmabufs(drm);

	/* Drop DRM master BEFORE switching VT back to KD_TEXT so fbcon's
	 * internal DRM master acquire (drm_fb_helper) succeeds cleanly. */
	if (drm->drm_master && drm->card_fd >= 0) {
		drmDropMaster(drm->card_fd);
		drm->drm_master = false;
	}
	if (drm->tty_gfx && drm->tty_fd >= 0) {
		(void)ioctl(drm->tty_fd, KDSETMODE, KD_TEXT);
		drm->tty_gfx = false;
		unblank_fbcon();
	}
	if (drm->tty_fd >= 0 && drm->tty_fd != STDIN_FILENO) {
		close(drm->tty_fd);
		drm->tty_fd = -1;
	}
	drm->display_ready = false;
}

static bool read_fb_info_fd(int fd, bool use_bus, uint32_t unit, struct xnu_fb_info *out)
{
	memset(out, 0, sizeof(*out));
	if (use_bus) {
		struct fki_bus_uapi_shm_info sh;
		memset(&sh, 0, sizeof(sh));
		sh.slot = FKI_BUS_SHM_FB_UNIT(unit);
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

static void notify_bus_flip_done(struct xnud_drm *drm, uint32_t unit);

static bool present_output_dmabuf(struct xnud_drm *drm, struct drm_output *o,
				  uint64_t now, bool force_modeset)
{
	if (!drm->display_ready || !o->connected || drm->suspended)
		return false;
	if (!force_modeset && o->flip_pending)
		return false;
	struct dmabuf_entry *latest = find_dmabuf_by_surface(drm, o->want_surf_id);
	if (!latest) {
		o->need_dmabuf_present = false;
		o->dmabuf_wait_since_ms = 0;
		notify_bus_flip_done(drm, o->unit);
		return false;
	}
	struct dmabuf_entry *exact = (o->want_write_seq > 0)
		? find_dmabuf_by_surface_seq(drm, o->want_surf_id, o->want_write_seq)
		: NULL;
	uint64_t max_w = dmabuf_max_write_seq(drm, o->want_surf_id);
	uint64_t max_wait_ms = 3ULL * (o->frame_interval_ms ? o->frame_interval_ms : 16ULL);
	if (o->want_write_seq > 0 && max_w > o->want_write_seq && exact != NULL) {
		drm->dmabuf_seq_regressions++;
		xnud_log("drm", "present seq regression surf=0x%x want W=%llu max ready W=%llu (matched exact)",
			 o->want_surf_id, (unsigned long long)o->want_write_seq,
			 (unsigned long long)max_w);
	}
	enum xnud_present_action act = xnud_present_decide(
		o->want_write_seq, force_modeset, exact != NULL, latest != NULL,
		max_w, o->dmabuf_wait_since_ms, now, max_wait_ms);
	if (act == XNUD_PRES_WAIT) {
		if (o->dmabuf_wait_since_ms == 0)
			o->dmabuf_wait_since_ms = now;
		return false;
	}
	if (act == XNUD_PRES_REGRESSION) {
		drm->dmabuf_seq_regressions++;
		xnud_log("drm", "present seq regression surf=0x%x want W=%llu < ready W=%llu; dropping swap",
			 o->want_surf_id, (unsigned long long)o->want_write_seq,
			 (unsigned long long)max_w);
		o->need_dmabuf_present = false;
		o->dmabuf_wait_since_ms = 0;
		dmabuf_release_superseded(drm, o->want_surf_id);
		notify_bus_flip_done(drm, o->unit);
		return false;
	}
	if (act == XNUD_PRES_UNMATCHED_DROP) {
		drm->dmabuf_unmatched_takes++;
		xnud_log("drm", "present W=%llu for surf=0x%x never arrived (max ready W=%llu, waited %llums)",
			 (unsigned long long)o->want_write_seq, o->want_surf_id,
			 (unsigned long long)max_w,
			 (unsigned long long)(now - o->dmabuf_wait_since_ms));
		o->need_dmabuf_present = false;
		o->dmabuf_wait_since_ms = 0;
		dmabuf_release_superseded(drm, o->want_surf_id);
		notify_bus_flip_done(drm, o->unit);
		return false;
	}
	struct dmabuf_entry *e = (o->want_write_seq > 0 && exact) ? exact : latest;
	bool do_modeset = force_modeset || !o->modeset_done;
	if (e->fence_fd >= 0) {
		bool use_kernel_fence = drm->use_atomic && o->props.valid &&
					o->props.plane_in_fence_fd && !do_modeset;
		if (do_modeset) {
			struct pollfd pfd = { .fd = e->fence_fd, .events = POLLIN };
			(void)poll(&pfd, 1, 500);
			dmabuf_close_fence(drm, e);
		} else if (!use_kernel_fence) {
			struct pollfd pfd = { .fd = e->fence_fd, .events = POLLIN };
			if (poll(&pfd, 1, 0) > 0) {
				dmabuf_close_fence(drm, e);
			} else {
				if (o->wait_fence_fd != e->fence_fd) {
					if (o->wait_fence_fd >= 0 && drm->epfd >= 0)
						xnud_ep_del(drm->epfd, o->wait_fence_fd);
					o->wait_fence_fd = e->fence_fd;
					if (drm->epfd >= 0)
						(void)xnud_ep_add(drm->epfd, e->fence_fd, EPOLLIN, XNUD_EP_FENCE);
				}
				return false;
			}
		}
	}
	/* Flush display/FBC/PSR cache on drivers (notably Intel Gen9/9.5 i915) when
	 * re-presenting the same FB ID without an intervening flip. */
	if (e->fb_id == o->active_fb_id && drm->card_fd >= 0)
		(void)drmModeDirtyFB(drm->card_fd, e->fb_id, NULL, 0);
	int pass_fence = (!do_modeset && drm->use_atomic && o->props.valid && o->props.plane_in_fence_fd)
			 ? e->fence_fd : -1;
	int rc = commit_output_fb(drm, o, e->fb_id, e->width, e->height, e->surface_id,
				  force_modeset, pass_fence);
	if (rc == -EINVAL && pass_fence >= 0) {
		xnud_log("drm", "%s: kernel rejected IN_FENCE_FD; switching to epoll fence wait",
			 o->conn_name);
		o->props.plane_in_fence_fd = 0;
		return present_output_dmabuf(drm, o, now, force_modeset);
	}
	if (rc == 0) {
		if (pass_fence >= 0)
			dmabuf_close_fence(drm, e);
		drm->dmabuf_flips++;
		o->last_present_ms = now;
		o->need_dmabuf_present = false;
		o->dmabuf_wait_since_ms = 0;
		o->need_shm_present = false;
		o->pipe_driven = true;
		dmabuf_release_superseded(drm, e->surface_id);
		if (o->use_dev && o->fb_fd >= 0) {
			struct xnu_fb_info cur;
			if (read_fb_info_fd(o->fb_fd, o->use_bus, o->unit, &cur)) {
				o->fb_info = cur;
				o->last_seq = cur.seq;
			}
		}
		return true;
	}
	if (rc == -EBUSY)
		return false;
	/* Unexpected commit failure on this DMA-BUF; clear pending flag and wake guest. */
	xnud_log("drm", "%s: DMA-BUF commit failed (surf=0x%x W=%llu fb=%u): %s",
		 o->conn_name, e->surface_id, (unsigned long long)o->want_write_seq,
		 e->fb_id, strerror(-rc));
	o->need_dmabuf_present = false;
	o->dmabuf_wait_since_ms = 0;
	dmabuf_release_superseded(drm, e->surface_id);
	notify_bus_flip_done(drm, o->unit);
	return false;
}

static bool present_output_shm(struct xnud_drm *drm, struct drm_output *o,
			       uint64_t now, bool force_modeset)
{
	if (!o->fb_map || !drm->display_ready || !o->connected || drm->suspended)
		return false;
	if (!force_modeset && o->flip_pending)
		return false;

	bool skip_blit = false;
	if (o->use_dev) {
		struct xnu_fb_info cur;
		if (read_fb_info_fd(o->fb_fd, o->use_bus, o->unit, &cur)) {
			if (!(cur.flags & XNU_FB_FLAG_ACTIVE))
				return (o->unit == 0); /* unit 0 inactive -> guest halted */
			bool now_pipe = (cur.flags & XNU_FB_FLAG_PIPE) != 0;
			if (o->unit == 0 && now_pipe && !o->pipe_driven)
				xnud_log("drm", "DisplayPipe active, switching to event-driven zero-idle scanout");
			o->pipe_driven = now_pipe;
			if (cur.width != o->prev_w || cur.height != o->prev_h) {
				xnud_log("drm", "display[%u] guest mode changed %ux%u -> %ux%u",
					 o->unit, o->prev_w, o->prev_h, cur.width, cur.height);
				o->prev_w = cur.width;
				o->prev_h = cur.height;
			} else if (!force_modeset && o->pipe_driven && cur.seq == o->last_seq) {
				skip_blit = true;
			}
			o->fb_info = cur;
			o->last_seq = cur.seq;
		}
	}

	if (!skip_blit) {
		int idx = o->back;
		blit_to_drm(o->fb_map, o->fb_info.width, o->fb_info.height,
			    o->fb_info.stride, o->bufs[idx].map,
			    o->dw, o->dh, o->bufs[idx].pitch);
		int rc = commit_output_fb(drm, o, o->bufs[idx].fb_id, o->dw, o->dh, 0, force_modeset, -1);
		if (rc == 0) {
			o->back ^= 1;
			drm->shm_blits++;
		} else if (rc == -EBUSY) {
			return false;
		}
	}
	o->last_present_ms = now;
	o->need_shm_present = false;
	return false;
}

static void notify_bus_flip_done(struct xnud_drm *drm, uint32_t unit)
{
	if (!drm || drm->bus_fd < 0 || unit >= FKI_BUS_UAPI_DISPLAYS)
		return;
	__u32 u = unit;
	(void)ioctl(drm->bus_fd, FKI_BUS_DISPLAY_FLIP_DONE, &u);
}

static void on_page_flip(int fd, unsigned int frame, unsigned int sec,
			 unsigned int usec, void *data)
{
	(void)fd; (void)frame; (void)sec; (void)usec;
	struct drm_output *o = data;
	if (!o)
		return;
	uint32_t old_fb = o->active_fb_id;
	o->flip_pending = false;
	o->active_fb_id = o->pending_fb_id;
	o->pending_fb_id = 0;
	o->active_dmabuf_surf_id = o->pending_dmabuf_surf_id;
	o->pending_dmabuf_surf_id = 0;
	if (old_fb && old_fb != o->active_fb_id) {
		struct dmabuf_entry *oe = find_dmabuf_by_fb(o->drm, old_fb);
		if (oe)
			dmabuf_release_to_server(o->drm, oe);
	}
	notify_bus_flip_done(o->drm, o->unit);
}

static void try_open_secondary_fb(struct xnud_drm *drm, uint32_t u)
{
	if (u == 0 || u >= FKI_BUS_UAPI_DISPLAYS)
		return;
	struct drm_output *o = &drm->outputs[u];
	if (!o->connected || o->fb_map || !drm->bus_dev_path)
		return;
	int bfd = open(drm->bus_dev_path, O_RDONLY | O_CLOEXEC);
	if (bfd < 0)
		return;
	__u32 slot = FKI_BUS_SHM_FB_UNIT(u);
	struct xnu_fb_info info;
	if (ioctl(bfd, FKI_BUS_BIND_SHM, &slot) == 0 &&
	    read_fb_info_fd(bfd, true, u, &info) &&
	    (info.flags & XNU_FB_FLAG_ACTIVE) && info.size > 0) {
		uint8_t *p = mmap(NULL, (size_t)info.size, PROT_READ, MAP_SHARED, bfd, 0);
		if (p != MAP_FAILED) {
			o->fb_fd = bfd;
			o->fb_map = p;
			o->fb_map_size = (size_t)info.size;
			o->fb_info = info;
			o->last_seq = info.seq;
			o->prev_w = info.width;
			o->prev_h = info.height;
			o->use_dev = true;
			o->use_bus = true;
			o->pipe_driven = (info.flags & XNU_FB_FLAG_PIPE) != 0;
			o->need_shm_present = true;
			if (drm->epfd >= 0)
				(void)xnud_ep_add(drm->epfd, bfd, EPOLLIN, XNUD_EP_FB);
			xnud_log("drm", "display[%u] SHM fallback bound (%ux%u, %llu bytes)",
				 u, info.width, info.height, (unsigned long long)info.size);
			return;
		}
	}
	close(bfd);
}

static void close_cursor_shm(struct xnud_drm *drm)
{
	if (!drm)
		return;
	if (drm->cursor_map) {
		munmap(drm->cursor_map, drm->cursor_map_size);
		drm->cursor_map = NULL;
		drm->cursor_map_size = 0;
	}
	if (drm->cursor_fd >= 0) {
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, drm->cursor_fd);
		close(drm->cursor_fd);
		drm->cursor_fd = -1;
	}
}

static void sync_output_cursor(struct xnud_drm *drm, struct drm_output *o)
{
	if (!drm || !o || !drm->cursor_map || !drm->display_ready || !o->connected ||
	    drm->suspended || drm->card_fd < 0 || !o->crtc_id || !o->cursor_bos[0].handle)
		return;
	struct xnu_cursor_unit_hdr hdr;
	int cx = 0, cy = 0;
	if (!xnud_drm_read_cursor_hdr(drm->cursor_map, drm->cursor_map_size, o->unit,
				      o->dw, o->dh, &hdr, &cx, &cy))
		return;

	bool force_move = false;
	if (hdr.img_seq != 0 && hdr.img_seq != o->last_cursor_img_seq) {
		const volatile struct xnu_cursor_unit_hdr *shm_hdr =
			(const volatile struct xnu_cursor_unit_hdr *)
			(drm->cursor_map + (size_t)o->unit * sizeof(struct xnu_cursor_unit_hdr));
		uint32_t seq_before = __atomic_load_n(&shm_hdr->img_seq, __ATOMIC_ACQUIRE);
		if (seq_before & 1U)
			return;
		int idx = o->cursor_back;
		struct drm_buf *bo = &o->cursor_bos[idx];
		if (!bo->map)
			return;
		const uint8_t *src = drm->cursor_map + XNU_CURSOR_HEADER_SIZE +
				     (size_t)o->unit * XNU_CURSOR_PLANE_BYTES;
		size_t row_bytes = (size_t)XNU_CURSOR_MAX_DIM * 4U;
		if (bo->pitch == row_bytes) {
			memcpy(bo->map, src, XNU_CURSOR_PLANE_BYTES);
		} else {
			for (uint32_t y = 0; y < XNU_CURSOR_MAX_DIM; y++)
				memcpy(bo->map + (size_t)y * bo->pitch, src + (size_t)y * row_bytes, row_bytes);
		}
		uint32_t seq_after = __atomic_load_n(&shm_hdr->img_seq, __ATOMIC_ACQUIRE);
		if (seq_after != seq_before || (seq_after & 1U))
			return;
		o->active_cursor_idx = idx;
		o->cursor_back ^= 1;
		o->last_cursor_img_seq = seq_after;
		o->cursor_w = hdr.width <= XNU_CURSOR_MAX_DIM ? hdr.width : XNU_CURSOR_MAX_DIM;
		o->cursor_h = hdr.height <= XNU_CURSOR_MAX_DIM ? hdr.height : XNU_CURSOR_MAX_DIM;
		if (hdr.visible) {
			if (drmModeSetCursor(drm->card_fd, o->crtc_id, bo->handle,
					     XNU_CURSOR_MAX_DIM, XNU_CURSOR_MAX_DIM) == 0) {
				o->cursor_shown = true;
				force_move = true;
			}
		}
	}

	if (hdr.visible) {
		if (!o->cursor_shown && o->active_cursor_idx >= 0) {
			uint32_t hnd = o->cursor_bos[o->active_cursor_idx].handle;
			if (hnd && drmModeSetCursor(drm->card_fd, o->crtc_id, hnd,
						    XNU_CURSOR_MAX_DIM, XNU_CURSOR_MAX_DIM) == 0) {
				o->cursor_shown = true;
				force_move = true;
			}
		}
		if (o->cursor_shown && (hdr.pos_seq != o->last_cursor_pos_seq || force_move)) {
			if (drmModeMoveCursor(drm->card_fd, o->crtc_id, cx, cy) == 0) {
				o->cursor_x = cx;
				o->cursor_y = cy;
				o->last_cursor_pos_seq = hdr.pos_seq;
			}
		}
	} else {
		if (o->cursor_shown) {
			(void)drmModeSetCursor(drm->card_fd, o->crtc_id, 0, 0, 0);
			o->cursor_shown = false;
		}
		o->last_cursor_pos_seq = hdr.pos_seq;
	}
}

static void sync_all_cursors(struct xnud_drm *drm)
{
	if (!drm || !drm->cursor_map)
		return;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++)
		sync_output_cursor(drm, &drm->outputs[u]);
}

static void try_open_cursor_shm(struct xnud_drm *drm)
{
	if (!drm || drm->cursor_map || !drm->bus_dev_path || !drm->bus_dev_path[0])
		return;
	int bfd = open(drm->bus_dev_path, O_RDONLY | O_CLOEXEC);
	if (bfd < 0)
		return;
	__u32 slot = FKI_BUS_SHM_CURSOR;
	struct fki_bus_uapi_shm_info sh;
	memset(&sh, 0, sizeof(sh));
	const size_t min_sz = (size_t)XNU_CURSOR_HEADER_SIZE +
			      (size_t)FKI_BUS_UAPI_DISPLAYS * XNU_CURSOR_PLANE_BYTES;
	if (ioctl(bfd, FKI_BUS_BIND_SHM, &slot) == 0 &&
	    ioctl(bfd, FKI_BUS_SHM_INFO, &sh) == 0 &&
	    (sh.flags & FKI_SHM_FLAG_ACTIVE) &&
	    sh.size >= min_sz) {
		uint8_t *p = mmap(NULL, (size_t)sh.size, PROT_READ, MAP_SHARED, bfd, 0);
		if (p != MAP_FAILED) {
			drm->cursor_fd = bfd;
			drm->cursor_map = p;
			drm->cursor_map_size = (size_t)sh.size;
			if (drm->epfd >= 0)
				(void)xnud_ep_add(drm->epfd, bfd, EPOLLIN, XNUD_EP_FB);
			xnud_log("drm", "hardware cursor plane bound via SHM slot %u (%llu bytes)",
				 (unsigned)slot, (unsigned long long)sh.size);
			sync_all_cursors(drm);
			return;
		}
	}
	close(bfd);
}

static int bind_dmabuf_socket(const char *path)
{
	if (!path || !path[0] || strcmp(path, "none") == 0)
		return -1;
	if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
		xnud_err("drm", "dmabuf socket path too long: %s", path);
		return -1;
	}
	unlink(path);
	int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		xnud_err("drm", "dmabuf socket() failed: %s", strerror(errno));
		return -1;
	}
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		xnud_err("drm", "bind(%s) failed: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	(void)chmod(path, 0600);
	if (listen(fd, 8) < 0) {
		xnud_err("drm", "listen(%s) failed: %s", path, strerror(errno));
		close(fd);
		unlink(path);
		return -1;
	}
	return fd;
}

static void close_dmabuf_conn(struct xnud_drm *drm, int fd)
{
	if (drm->epfd >= 0)
		xnud_ep_del(drm->epfd, fd);
	close(fd);
	for (int i = 0; i < XNUD_DMABUF_MAX_CONNS; i++) {
		if (drm->dmabuf_conns[i] == fd)
			drm->dmabuf_conns[i] = -1;
	}
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		struct dmabuf_entry *e = &drm->dmabufs[i];
		if (e->used && !e->zombie && e->owner_fd == fd) {
			notify_bus_dmabuf(drm, e->surface_id, false, 0, 0);
			dmabuf_close_fence(drm, e);
			e->server_busy = false;
			e->zombie = true;
			e->surface_id = 0;
			e->owner_fd = -1;
		}
	}
	reap_zombie_dmabufs(drm);
}

static int handle_dmabuf_register(struct xnud_drm *drm, int conn_fd,
				  const struct xm2v_dmabuf_msg *msg, int dma_fd)
{
	if (dma_fd < 0)
		return -EBADF;
	if (!drm->has_prime || drm->card_fd < 0 || !drm->drm_master || drm->suspended)
		return -EAGAIN;
	if (drm->dmabuf_disabled)
		return -ENOTSUP;
	if (!msg->surface_id || msg->width < 16 || msg->height < 16 ||
	    msg->stride < msg->width * 4U || msg->offset > UINT32_MAX ||
	    msg->alloc_size < (uint64_t)msg->stride * msg->height)
		return -EINVAL;

	/* Retire previous registrations for surface_id, keeping up to 2 siblings (3-BO ring) when PINGPONG is set. */
	bool pingpong = (msg->flags & XM2V_DMABUF_FLAG_PINGPONG) != 0;
	if (!pingpong) {
		bool retired = false;
		for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
			struct dmabuf_entry *e = &drm->dmabufs[i];
			if (e->used && !e->zombie && e->surface_id == msg->surface_id) {
				dmabuf_close_fence(drm, e);
				e->server_busy = false;
				e->zombie = true;
				e->surface_id = 0;
				retired = true;
			}
		}
		if (retired)
			notify_bus_dmabuf(drm, msg->surface_id, false, 0, 0);
		reap_zombie_dmabufs(drm);
	} else {
		int kept = 0;
		struct dmabuf_entry *oldest = NULL;
		for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
			struct dmabuf_entry *e = &drm->dmabufs[i];
			if (!e->used || e->zombie || e->surface_id != msg->surface_id)
				continue;
			if (e->generation == msg->generation ||
			    e->width != msg->width || e->height != msg->height ||
			    e->drm_format != msg->drm_format) {
				dmabuf_close_fence(drm, e);
				e->server_busy = false;
				e->zombie = true;
				e->surface_id = 0;
				continue;
			}
			kept++;
			if (!oldest || e->ready_seq < oldest->ready_seq)
				oldest = e;
		}
		if (kept >= 3 && oldest) {
			dmabuf_close_fence(drm, oldest);
			oldest->server_busy = false;
			oldest->zombie = true;
			oldest->surface_id = 0;
		}
		reap_zombie_dmabufs(drm);
	}

	uint32_t handle = 0;
	if (drmPrimeFDToHandle(drm->card_fd, dma_fd, &handle) < 0) {
		int e = errno;
		note_dmabuf_import_fail(drm);
		return -e;
	}

	uint32_t fb_id = 0;
	uint32_t handles[4] = { handle, 0, 0, 0 };
	uint32_t pitches[4] = { msg->stride, 0, 0, 0 };
	uint32_t offsets[4] = { (uint32_t)msg->offset, 0, 0, 0 };
	uint64_t mods[4] = { msg->modifier, 0, 0, 0 };
	int rc;
	if (drm->has_modifiers) {
		rc = drmModeAddFB2WithModifiers(drm->card_fd, msg->width, msg->height,
						msg->drm_format, handles, pitches, offsets,
						mods, &fb_id, DRM_MODE_FB_MODIFIERS);
	} else if (msg->modifier == DRM_FORMAT_MOD_LINEAR) {
		rc = drmModeAddFB2(drm->card_fd, msg->width, msg->height, msg->drm_format,
				   handles, pitches, offsets, &fb_id, 0);
	} else {
		rc = -1;
		errno = ENOTSUP;
	}
	if (rc < 0) {
		int e = errno;
		struct drm_gem_close creq = { .handle = handle };
		(void)drmIoctl(drm->card_fd, DRM_IOCTL_GEM_CLOSE, &creq);
		note_dmabuf_import_fail(drm);
		return -e;
	}

	/* Verify scanout compatibility: exact 1:1 on any output or Atomic plane scaler TEST_ONLY. */
	bool compat = false;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (!o->connected)
			continue;
		if (msg->width == o->dw && msg->height == o->dh) {
			compat = true;
			break;
		}
		if (test_atomic_plane_fb(drm, o, fb_id, msg->width, msg->height) == 0) {
			compat = true;
			break;
		}
	}
	if (!compat) {
		drmModeRmFB(drm->card_fd, fb_id);
		struct drm_gem_close creq = { .handle = handle };
		(void)drmIoctl(drm->card_fd, DRM_IOCTL_GEM_CLOSE, &creq);
		note_dmabuf_import_fail(drm);
		return -ENOTSUP;
	}

	reap_zombie_dmabufs(drm);
	struct dmabuf_entry *slot = NULL;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		if (!drm->dmabufs[i].used) {
			slot = &drm->dmabufs[i];
			break;
		}
	}
	if (!slot) {
		drmModeRmFB(drm->card_fd, fb_id);
		struct drm_gem_close creq = { .handle = handle };
		(void)drmIoctl(drm->card_fd, DRM_IOCTL_GEM_CLOSE, &creq);
		return -ENOSPC;
	}

	slot->used = true;
	slot->zombie = false;
	slot->owner_fd = conn_fd;
	slot->dmabuf_fd = dma_fd; /* take ownership */
	slot->surface_id = msg->surface_id;
	slot->generation = msg->generation;
	slot->width = msg->width;
	slot->height = msg->height;
	slot->stride = msg->stride;
	slot->drm_format = msg->drm_format;
	slot->alloc_size = msg->alloc_size;
	slot->modifier = msg->modifier;
	slot->gem_handle = handle;
	slot->fb_id = fb_id;
	slot->ready_seq = 0; /* becomes ready on XM2V_DMABUF_OP_PRESENT (or fallback by generation) */
	slot->write_seq = 0;
	slot->fence_fd = -1;
	slot->server_busy = false;

	drm->dmabuf_consec_fails = 0;
	notify_bus_dmabuf(drm, msg->surface_id, true, msg->width, msg->height);
	xnud_log("drm", "DMA-BUF imported surf=0x%x gen=%u (%ux%u stride=%u fmt=0x%08x -> fb=%u handle=%u%s)",
		 msg->surface_id, msg->generation, msg->width, msg->height, msg->stride,
		 msg->drm_format, fb_id, handle, pingpong ? " pingpong" : "");
	return 0;
}

void xnud_drm_on_dmabuf_listen(struct xnud_drm *drm)
{
	if (!drm || drm->dmabuf_listen_fd < 0)
		return;
	for (;;) {
		int cfd = accept4(drm->dmabuf_listen_fd, NULL, NULL,
				  SOCK_NONBLOCK | SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			break;
		}
		int slot = -1;
		for (int i = 0; i < XNUD_DMABUF_MAX_CONNS; i++) {
			if (drm->dmabuf_conns[i] < 0) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			close(cfd);
			continue;
		}
		drm->dmabuf_conns[slot] = cfd;
		if (drm->epfd >= 0)
			(void)xnud_ep_add(drm->epfd, cfd, EPOLLIN, XNUD_EP_DMABUF_CONN);
	}
}

void xnud_drm_on_dmabuf_conn(struct xnud_drm *drm, int fd, uint32_t events)
{
	if (!drm || fd < 0)
		return;
	if (events & (EPOLLERR | EPOLLHUP)) {
		close_dmabuf_conn(drm, fd);
		return;
	}
	for (;;) {
		struct xm2v_dmabuf_msg msg;
		struct iovec iov = { .iov_base = &msg, .iov_len = sizeof(msg) };
		char cbuf[CMSG_SPACE(sizeof(int) * 4)];
		struct msghdr mh;
		memset(&mh, 0, sizeof(mh));
		mh.msg_iov = &iov;
		mh.msg_iovlen = 1;
		mh.msg_control = cbuf;
		mh.msg_controllen = sizeof(cbuf);

		ssize_t r = recvmsg(fd, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		if (r < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			if (errno == EINTR)
				continue;
			close_dmabuf_conn(drm, fd);
			return;
		}
		if (r == 0) {
			close_dmabuf_conn(drm, fd);
			return;
		}

		int got_fd = -1;
		for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
			if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
				size_t nfds = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
				int *fds = (int *)CMSG_DATA(cm);
				for (size_t i = 0; i < nfds; i++) {
					if (got_fd < 0)
						got_fd = fds[i];
					else
						close(fds[i]);
				}
			}
		}

		struct xm2v_dmabuf_reply rep = {
			.magic = XM2V_DMABUF_MAGIC,
			.status = -EINVAL,
			.active_gen = 0,
			.pending_gen = 0,
		};
		bool send_reply = true;
		if ((size_t)r == sizeof(msg) &&
		    msg.magic == XM2V_DMABUF_MAGIC &&
		    msg.version == XM2V_DMABUF_VERSION) {
			if (msg.op == XM2V_DMABUF_OP_REGISTER) {
				rep.status = handle_dmabuf_register(drm, fd, &msg, got_fd);
				if (rep.status == 0) {
					got_fd = -1; /* ownership transferred to cache */
					dmabuf_busy_gens(drm, msg.surface_id,
							 &rep.active_gen, &rep.pending_gen);
				}
			} else if (msg.op == XM2V_DMABUF_OP_UNREGISTER) {
				for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
					struct dmabuf_entry *e = &drm->dmabufs[i];
					if (!e->used || e->zombie || e->surface_id != msg.surface_id)
						continue;
					if (msg.generation != 0 && e->generation != msg.generation)
						continue;
					dmabuf_close_fence(drm, e);
					e->server_busy = false;
					e->zombie = true;
					e->surface_id = 0;
				}
				if (!find_dmabuf_by_surface(drm, msg.surface_id))
					notify_bus_dmabuf(drm, msg.surface_id, false, 0, 0);
				reap_zombie_dmabufs(drm);
				rep.status = 0;
			} else if (msg.op == XM2V_DMABUF_OP_PRESENT) {
				send_reply = false;
				struct dmabuf_entry *e = find_dmabuf_by_surface_gen(
					drm, msg.surface_id, msg.generation);
				if (e) {
					dmabuf_close_fence(drm, e);
					if ((msg.flags & XM2V_DMABUF_FLAG_HAS_FENCE) && got_fd >= 0) {
						e->fence_fd = got_fd;
						got_fd = -1;
					}
					e->ready_seq = ++drm->dmabuf_ready_clock;
					e->write_seq = msg.write_seq;
					e->server_busy = true;
					/* Release any superseded non-active/non-pending/non-wanted BOs for this surface. */
					dmabuf_release_superseded(drm, e->surface_id);
					rep.status = 0;
				} else {
					rep.status = -ENOENT;
				}
			} else {
				rep.status = -EOPNOTSUPP;
			}
		}
		if (got_fd >= 0)
			close(got_fd);

		if (send_reply)
			(void)send(fd, &rep, sizeof(rep), MSG_NOSIGNAL);

		if (msg.op == XM2V_DMABUF_OP_PRESENT && rep.status == 0 && !drm->suspended) {
			uint64_t now = xnud_now_ms();
			for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
				struct drm_output *o = &drm->outputs[u];
				if (!o->connected || !o->need_dmabuf_present ||
				    o->want_surf_id != msg.surface_id)
					continue;
				if (!o->flip_pending)
					(void)present_output_dmabuf(drm, o, now, !o->modeset_done);
			}
		}
	}
}

void xnud_drm_on_fence_fd(struct xnud_drm *drm, int fd)
{
	if (!drm || fd < 0)
		return;
	if (drm->epfd >= 0)
		xnud_ep_del(drm->epfd, fd);
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		if (drm->dmabufs[i].used && drm->dmabufs[i].fence_fd == fd)
			drm->dmabufs[i].fence_fd = -1;
	}
	close(fd);
	uint64_t now = xnud_now_ms();
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		struct drm_output *o = &drm->outputs[u];
		if (o->wait_fence_fd == fd) {
			o->wait_fence_fd = -1;
			if (o->connected && !drm->suspended && !o->flip_pending && o->need_dmabuf_present)
				(void)present_output_dmabuf(drm, o, now, !o->modeset_done);
		}
	}
}

void xnud_drm_on_bus_event(struct xnud_drm *drm)
{
	if (!drm)
		return;
	try_open_cursor_shm(drm);
	ensure_bus_fd(drm);
	if (drm->bus_fd < 0)
		return;
	struct fki_bus_uapi_display_present pres;
	memset(&pres, 0, sizeof(pres));
	if (ioctl(drm->bus_fd, FKI_BUS_DISPLAY_TAKE_PRESENT, &pres) < 0)
		return;
	if (!pres.pending_mask)
		return;
	uint64_t now = xnud_now_ms();
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		if (!(pres.pending_mask & (1U << u)))
			continue;
		struct drm_output *o = &drm->outputs[u];
		if (!o->connected)
			continue;
		uint32_t prev_surf = o->want_surf_id;
		bool same_wait = o->need_dmabuf_present &&
				 o->want_surf_id == pres.surf_id[u] &&
				 o->want_write_seq == pres.seq[u] &&
				 o->dmabuf_wait_since_ms != 0;
		o->want_surf_id = pres.surf_id[u];
		o->want_surf_w = pres.width[u];
		o->want_surf_h = pres.height[u];
		o->want_write_seq = pres.seq[u];
		o->need_dmabuf_present = true;
		if (!same_wait)
			o->dmabuf_wait_since_ms = now;
		o->need_shm_present = false;
		o->pipe_driven = true;
		if (prev_surf)
			dmabuf_release_superseded(drm, prev_surf);
		if (!drm->suspended && !o->flip_pending)
			(void)present_output_dmabuf(drm, o, now, !o->modeset_done);
	}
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
	drm->dmabuf_sock_path = cfg->dmabuf_sock_path;
	drm->raw_w = cfg->raw_w;
	drm->raw_h = cfg->raw_h;
	drm->early_black = cfg->early_black;
	drm->card_fd = -1;
	drm->tty_fd = -1;
	drm->bus_fd = -1;
	drm->cursor_fd = -1;
	drm->dmabuf_listen_fd = -1;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		drm->outputs[u].drm = drm;
		drm->outputs[u].unit = u;
		drm->outputs[u].fb_fd = -1;
		drm->outputs[u].wait_fence_fd = -1;
		drm->outputs[u].active_cursor_idx = -1;
		drm->outputs[u].can_flip = true;
		drm->outputs[u].frame_interval_ms = 16ULL;
	}
	for (int i = 0; i < XNUD_DMABUF_MAX_CONNS; i++)
		drm->dmabuf_conns[i] = -1;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		drm->dmabufs[i].owner_fd = -1;
		drm->dmabufs[i].dmabuf_fd = -1;
		drm->dmabufs[i].fence_fd = -1;
	}

	/* Retry up to 3s for DP link retraining after rapid service restarts. */
	struct probed_output probed[FKI_BUS_UAPI_DISPLAYS];
	uint32_t nout = 0;
	for (int t = 0; t < 15; t++) {
		drm->card_fd = open_card_and_probe(drm->want_card, drm->want_conn, drm->want_mode,
						   drm->card_path, probed, &nout);
		if (drm->card_fd >= 0 && nout > 0)
			break;
		if (t + 1 < 15)
			usleep(200000);
	}
	if (drm->card_fd < 0 || nout == 0) {
		xnud_err("drm", "no connected DRM KMS display found");
		free(drm);
		return NULL;
	}

	for (uint32_t u = 0; u < nout; u++)
		apply_probed_to_output(&drm->outputs[u], u, &probed[u]);
	drm->connected_count = nout;
	drm->fb_deadline_ms = xnud_now_ms() + (uint64_t)(cfg->wait_sec > 0 ? cfg->wait_sec : 0) * 1000ULL;

	init_card_caps(drm);

	if (epfd >= 0)
		(void)xnud_ep_add(epfd, drm->card_fd, EPOLLIN, XNUD_EP_DRM);

	if (drm->has_prime && drm->dmabuf_sock_path && drm->dmabuf_sock_path[0] &&
	    strcmp(drm->dmabuf_sock_path, "none") != 0) {
		drm->dmabuf_listen_fd = bind_dmabuf_socket(drm->dmabuf_sock_path);
		if (drm->dmabuf_listen_fd >= 0 && epfd >= 0)
			(void)xnud_ep_add(epfd, drm->dmabuf_listen_fd, EPOLLIN, XNUD_EP_DMABUF_LISTEN);
	}

	if (drm->early_black) {
		if (!acquire_display_resources(drm, true)) {
			xnud_drm_destroy(drm);
			return NULL;
		}
		xnud_log("drm", "early-black active on %s (%u output(s), primary=%s %ux%u@%uHz, atomic=%d, prime=%d, dmabuf=%d)",
			 drm->card_path, drm->connected_count,
			 drm->outputs[0].conn_name, drm->outputs[0].dw, drm->outputs[0].dh,
			 drm->outputs[0].hz, drm->use_atomic ? 1 : 0, drm->has_prime ? 1 : 0,
			 drm->dmabuf_listen_fd >= 0 ? 1 : 0);
	}

	if (drm->input)
		xnud_input_set_multi_display(drm->input, drm->connected_count > 1);
	xnud_drm_push_displays(drm);
	return drm;
}

void xnud_drm_destroy(struct xnud_drm *drm)
{
	if (!drm)
		return;
	for (int i = 0; i < XNUD_DMABUF_MAX_CONNS; i++) {
		if (drm->dmabuf_conns[i] >= 0)
			close_dmabuf_conn(drm, drm->dmabuf_conns[i]);
	}
	if (drm->dmabuf_listen_fd >= 0) {
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, drm->dmabuf_listen_fd);
		close(drm->dmabuf_listen_fd);
		drm->dmabuf_listen_fd = -1;
		if (drm->dmabuf_sock_path && drm->dmabuf_sock_path[0] &&
		    strcmp(drm->dmabuf_sock_path, "none") != 0)
			unlink(drm->dmabuf_sock_path);
	}
	release_display_resources(drm);
	close_cursor_shm(drm);
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++)
		close_output_fb(drm, &drm->outputs[u]);
	if (drm->bus_fd >= 0) {
		close(drm->bus_fd);
		drm->bus_fd = -1;
	}
	if (drm->card_fd >= 0) {
		if (drm->epfd >= 0)
			xnud_ep_del(drm->epfd, drm->card_fd);
		close(drm->card_fd);
		drm->card_fd = -1;
	}
	free(drm);
}

uint32_t xnud_drm_width(const struct xnud_drm *drm) { return drm ? drm->outputs[0].dw : 0; }
uint32_t xnud_drm_height(const struct xnud_drm *drm) { return drm ? drm->outputs[0].dh : 0; }
bool xnud_drm_fb_ready(const struct xnud_drm *drm) { return drm && drm->outputs[0].fb_map != NULL; }
bool xnud_drm_pipe_driven(const struct xnud_drm *drm) { return drm && drm->outputs[0].pipe_driven; }
bool xnud_drm_is_suspended(const struct xnud_drm *drm) { return drm && drm->suspended; }
uint64_t xnud_drm_frame_interval_ms(const struct xnud_drm *drm)
{
	return drm ? drm->outputs[0].frame_interval_ms : 16ULL;
}

bool xnud_drm_needs_secondary_poll(const struct xnud_drm *drm)
{
	if (!drm || drm->suspended)
		return false;
	for (uint32_t u = 1; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (o->connected && !o->fb_map && o->active_dmabuf_surf_id == 0)
			return true;
	}
	return false;
}

bool xnud_drm_has_waiting_present(const struct xnud_drm *drm)
{
	if (!drm || drm->suspended)
		return false;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (o->connected && o->need_dmabuf_present && !o->flip_pending &&
		    o->want_write_seq > 0)
			return true;
	}
	return false;
}

int xnud_drm_try_open_fb(struct xnud_drm *drm, uint64_t now)
{
	if (!drm || drm->outputs[0].fb_map)
		return 0;

	struct drm_output *o0 = &drm->outputs[0];

	/* Prefer unified /dev/fki-bus SHM binding unless user explicitly overrode --fb-dev. */
	if (drm->bus_dev_path && strcmp(drm->fb_dev_path, "/dev/xnu-fb") == 0) {
		int bfd = open(drm->bus_dev_path, O_RDONLY | O_CLOEXEC);
		if (bfd >= 0) {
			__u32 slot = FKI_BUS_SHM_FB0;
			struct xnu_fb_info info;
			if (ioctl(bfd, FKI_BUS_BIND_SHM, &slot) == 0 &&
			    read_fb_info_fd(bfd, true, 0, &info) &&
			    (info.flags & XNU_FB_FLAG_ACTIVE) && info.size > 0) {
				uint8_t *p = mmap(NULL, (size_t)info.size, PROT_READ, MAP_SHARED, bfd, 0);
				if (p != MAP_FAILED) {
					o0->fb_fd = bfd;
					o0->fb_map = p;
					o0->fb_map_size = (size_t)info.size;
					o0->fb_info = info;
					o0->use_dev = true;
					o0->use_bus = true;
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
		if (read_fb_info_fd(fd, false, 0, &info) &&
		    (info.flags & XNU_FB_FLAG_ACTIVE) && info.size > 0) {
			uint8_t *p = mmap(NULL, (size_t)info.size, PROT_READ, MAP_SHARED, fd, 0);
			if (p != MAP_FAILED) {
				o0->fb_fd = fd;
				o0->fb_map = p;
				o0->fb_map_size = (size_t)info.size;
				o0->fb_info = info;
				o0->use_dev = true;
				o0->use_bus = false;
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
					o0->fb_fd = fd;
					o0->fb_map = p;
					o0->fb_map_size = (size_t)st.st_size;
					o0->fb_info.width = drm->raw_w;
					o0->fb_info.height = drm->raw_h;
					o0->fb_info.stride = drm->raw_w * 4;
					o0->fb_info.refresh_hz = o0->hz;
					o0->fb_info.size = (uint64_t)st.st_size;
					o0->use_dev = false;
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
	o0->last_seq = o0->fb_info.seq;
	o0->prev_w = o0->fb_info.width;
	o0->prev_h = o0->fb_info.height;
	o0->pipe_driven = o0->use_dev && ((o0->fb_info.flags & XNU_FB_FLAG_PIPE) != 0);
	o0->need_shm_present = true;

	xnud_drm_push_displays(drm);
	for (uint32_t u = 1; u < FKI_BUS_UAPI_DISPLAYS; u++)
		try_open_secondary_fb(drm, u);
	try_open_cursor_shm(drm);

	xnud_log("drm", "scanning out %s (%ux%u) -> %s %s (%ux%u@%uHz, atomic=%d, dmabuf=%d, outputs=%u)",
		 o0->use_dev ? drm->fb_dev_path : drm->fb_file_path,
		 o0->fb_info.width, o0->fb_info.height,
		 drm->card_path, o0->conn_name,
		 o0->dw, o0->dh, o0->hz,
		 drm->use_atomic ? 1 : 0,
		 (drm->dmabuf_listen_fd >= 0 && drm->has_prime) ? 1 : 0,
		 drm->connected_count);

	if (!drm->suspended)
		(void)present_output_shm(drm, o0, now, true);
	return 1;
}

void xnud_drm_on_drm_fd(struct xnud_drm *drm)
{
	if (!drm || drm->card_fd < 0)
		return;
	drmEventContext evctx = {
		.version = DRM_EVENT_CONTEXT_VERSION,
		.page_flip_handler = on_page_flip,
	};
	drmHandleEvent(drm->card_fd, &evctx);
	reap_zombie_dmabufs(drm);

	uint64_t now = xnud_now_ms();
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		struct drm_output *o = &drm->outputs[u];
		if (!o->connected || o->flip_pending || drm->suspended)
			continue;
		if (o->need_dmabuf_present)
			(void)present_output_dmabuf(drm, o, now, false);
		else if (o->need_shm_present)
			(void)present_output_shm(drm, o, now, false);
	}
}

bool xnud_drm_on_fb_fd(struct xnud_drm *drm, int fd, uint32_t events)
{
	if (!drm)
		return false;
	if (!drm->cursor_map)
		try_open_cursor_shm(drm);
	if (drm->cursor_fd >= 0 && fd == drm->cursor_fd) {
		if (events & (EPOLLHUP | EPOLLERR))
			close_cursor_shm(drm);
		else if (events & EPOLLIN)
			sync_all_cursors(drm);
		return false;
	}
	struct drm_output *o = NULL;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		if (drm->outputs[u].fb_fd == fd) {
			o = &drm->outputs[u];
			break;
		}
	}
	if (!o)
		return false;
	if (events & (EPOLLHUP | EPOLLERR)) {
		if (o->unit == 0) {
			xnud_log("drm", "%s closed (guest halted)", drm->fb_dev_path);
			return true;
		}
		xnud_log("drm", "display[%u] SHM closed", o->unit);
		close_output_fb(drm, o);
		return false;
	}
	if (events & EPOLLIN) {
		if (drm->suspended) {
			if (o->use_dev && o->fb_fd >= 0) {
				struct xnu_fb_info cur;
				if (read_fb_info_fd(o->fb_fd, o->use_bus, o->unit, &cur)) {
					o->fb_info = cur;
					o->last_seq = cur.seq;
				}
			}
			o->need_shm_present = false;
			return false;
		}
		o->need_shm_present = true;
		if (!o->flip_pending)
			return present_output_shm(drm, o, xnud_now_ms(), false);
	}
	return false;
}

bool xnud_drm_on_tick(struct xnud_drm *drm, uint64_t now)
{
	if (!drm || !drm->outputs[0].fb_map || drm->suspended)
		return false;
	try_open_cursor_shm(drm);
	for (uint32_t u = 1; u < FKI_BUS_UAPI_DISPLAYS; u++)
		try_open_secondary_fb(drm, u);
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		struct drm_output *o = &drm->outputs[u];
		if (!o->connected)
			continue;
		if (o->need_dmabuf_present && !o->flip_pending)
			(void)present_output_dmabuf(drm, o, now, false);
		if (!o->fb_map)
			continue;
		if (!o->pipe_driven && now - o->last_present_ms >= o->frame_interval_ms)
			o->need_shm_present = true;
		if (o->need_shm_present && !o->flip_pending) {
			if (present_output_shm(drm, o, now, false) && u == 0)
				return true;
		}
	}
	return false;
}

void xnud_drm_on_uevent(struct xnud_drm *drm, const struct xnud_uevent *ev)
{
	if (!drm || !ev || strcmp(ev->subsystem, "drm") != 0)
		return;
	if (strcmp(ev->action, "change") != 0)
		return;
	drm->hotplug_count++;
	if (drm->suspended || !drm->display_ready || drm->card_fd < 0)
		return;

	struct probed_output probed[FKI_BUS_UAPI_DISPLAYS];
	uint32_t nout = probe_outputs_on_fd(drm->card_fd, drm->want_conn, drm->want_mode, probed);

	if (nout == 0) {
		if (drm->connected_count > 0) {
			xnud_log("drm", "hotplug: all outputs disconnected; waiting for display");
			for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
				if (drm->outputs[u].connected) {
					disable_output_crtc(drm, &drm->outputs[u]);
					drm->outputs[u].connected = false;
				}
			}
			drm->connected_count = 0;
			xnud_drm_push_displays(drm);
		}
		return;
	}

	uint64_t now = xnud_now_ms();
	bool any_changed = (nout != drm->connected_count);

	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		struct drm_output *o = &drm->outputs[u];
		if (u >= nout) {
			if (o->connected) {
				xnud_log("drm", "hotplug: display[%u] %s disconnected", u, o->conn_name);
				disable_output_crtc(drm, o);
				release_output_drm(drm, o, false);
				if (u > 0)
					close_output_fb(drm, o);
				o->connected = false;
				any_changed = true;
			}
			continue;
		}

		const struct probed_output *p = &probed[u];
		uint32_t nw = p->mode.hdisplay;
		uint32_t nh = p->mode.vdisplay;
		uint32_t nhz = mode_hz(&p->mode);
		bool changed = (!o->connected || o->conn_id != p->conn_id ||
				o->crtc_id != p->crtc_id ||
				nw != o->dw || nh != o->dh || nhz != o->hz);
		if (changed) {
			xnud_log("drm", "hotplug: display[%u] -> %s (%ux%u@%uHz)",
				 u, p->conn_name, nw, nh, nhz);
			if (o->connected)
				release_output_drm(drm, o, false);
			apply_probed_to_output(o, u, p);
			any_changed = true;
		}
	}

	drm->connected_count = nout;
	if (drm->has_atomic)
		drm->use_atomic = resolve_atomic_for_outputs(drm);

	for (uint32_t u = 0; u < nout; u++) {
		struct drm_output *o = &drm->outputs[u];
		if (!o->bufs[0].fb_id) {
			if (!acquire_output_buffers(drm, o, o->fb_map == NULL)) {
				o->connected = false;
				continue;
			}
		}
		if (o->fb_map && !o->modeset_done)
			(void)present_output_shm(drm, o, now, true);
		else if (!o->modeset_done) {
			memset(o->bufs[0].map, 0, o->bufs[0].size);
			(void)commit_output_fb(drm, o, o->bufs[0].fb_id, o->dw, o->dh, 0, true, -1);
		}
		if (u > 0)
			try_open_secondary_fb(drm, u);
	}

	if (drm->input && drm->outputs[0].connected) {
		xnud_input_set_screen_size(drm->input, drm->outputs[0].dw, drm->outputs[0].dh);
		xnud_input_set_multi_display(drm->input, drm->connected_count > 1);
	}
	if (any_changed) {
		xnud_drm_dmabuf_reset(&drm->dmabuf_consec_fails, &drm->dmabuf_disabled);
		xnud_drm_push_displays(drm);
	}
}

void xnud_drm_suspend(struct xnud_drm *drm)
{
	if (!drm || drm->suspended)
		return;
	drm->suspended = true;
	xnud_drm_push_displays(drm);
	release_display_resources(drm);
	xnud_log("drm", "suspended display (VT restored to text mode)");
}

bool xnud_drm_resume(struct xnud_drm *drm)
{
	if (!drm || !drm->suspended)
		return true;

	struct probed_output probed[FKI_BUS_UAPI_DISPLAYS];
	uint32_t nout = 0;
	if (drm->card_fd >= 0)
		nout = probe_outputs_on_fd(drm->card_fd, drm->want_conn, drm->want_mode, probed);
	if (nout > 0) {
		for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
			if (u < nout) {
				apply_probed_to_output(&drm->outputs[u], u, &probed[u]);
			} else {
				drm->outputs[u].connected = false;
			}
		}
		drm->connected_count = nout;
		if (drm->input) {
			xnud_input_set_screen_size(drm->input, drm->outputs[0].dw, drm->outputs[0].dh);
			xnud_input_set_multi_display(drm->input, drm->connected_count > 1);
		}
	}

	if (!acquire_display_resources(drm, drm->outputs[0].fb_map == NULL)) {
		xnud_err("drm", "failed to re-acquire DRM display on resume");
		return false;
	}
	drm->suspended = false;
	xnud_drm_dmabuf_reset(&drm->dmabuf_consec_fails, &drm->dmabuf_disabled);
	xnud_drm_push_displays(drm);
	uint64_t now = xnud_now_ms();
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS; u++) {
		drm->outputs[u].need_shm_present = false;
		drm->outputs[u].need_dmabuf_present = false;
		drm->outputs[u].want_surf_id = 0;
		drm->outputs[u].want_write_seq = 0;
		drm->outputs[u].dmabuf_wait_since_ms = 0;
		drm->outputs[u].last_cursor_img_seq = 0;
		drm->outputs[u].last_cursor_pos_seq = 0;
		drm->outputs[u].cursor_shown = false;
		drm->outputs[u].active_cursor_idx = -1;
		if (drm->outputs[u].connected && drm->outputs[u].fb_map)
			(void)present_output_shm(drm, &drm->outputs[u], now, true);
	}
	sync_all_cursors(drm);
	xnud_log("drm", "resumed scanout on %s (%u output(s), primary=%s %ux%u@%uHz, atomic=%d)",
		 drm->card_path, drm->connected_count,
		 drm->outputs[0].conn_name, drm->outputs[0].dw, drm->outputs[0].dh,
		 drm->outputs[0].hz, drm->use_atomic ? 1 : 0);
	return true;
}

static int write_ppm_rgb(const char *path, const uint8_t *src, uint32_t w, uint32_t h,
			 uint32_t stride, bool is_xbgr,
			 const struct drm_output *cursor_o,
			 char *errbuf, size_t errcap)
{
	FILE *fp = fopen(path, "wb");
	if (!fp) {
		snprintf(errbuf, errcap, "cannot open %s: %s", path, strerror(errno));
		return -1;
	}
	uint8_t *row = malloc((size_t)w * 3);
	if (!row) {
		fclose(fp);
		snprintf(errbuf, errcap, "out of memory");
		return -1;
	}
	const uint32_t *cur_argb = NULL;
	uint32_t cur_w = 0, cur_h = 0;
	int32_t cur_x = 0, cur_y = 0;
	if (cursor_o && cursor_o->cursor_shown && cursor_o->active_cursor_idx >= 0 &&
	    cursor_o->cursor_bos[cursor_o->active_cursor_idx].map &&
	    cursor_o->cursor_w > 0 && cursor_o->cursor_h > 0) {
		cur_argb = (const uint32_t *)cursor_o->cursor_bos[cursor_o->active_cursor_idx].map;
		cur_w = cursor_o->cursor_w;
		cur_h = cursor_o->cursor_h;
		cur_x = cursor_o->cursor_x;
		cur_y = cursor_o->cursor_y;
		if (cursor_o->dw > 0 && cursor_o->dh > 0 && (w != cursor_o->dw || h != cursor_o->dh)) {
			cur_x = (int32_t)(((int64_t)cur_x * (int64_t)w) / (int64_t)cursor_o->dw);
			cur_y = (int32_t)(((int64_t)cur_y * (int64_t)h) / (int64_t)cursor_o->dh);
		}
	}
	fprintf(fp, "P6\n%u %u\n255\n", w, h);
	for (uint32_t y = 0; y < h; y++) {
		const uint8_t *p = src + (size_t)y * stride;
		if (is_xbgr) {
			for (uint32_t x = 0; x < w; x++) {
				row[x * 3 + 0] = p[x * 4 + 0];
				row[x * 3 + 1] = p[x * 4 + 1];
				row[x * 3 + 2] = p[x * 4 + 2];
			}
		} else {
			for (uint32_t x = 0; x < w; x++) {
				row[x * 3 + 0] = p[x * 4 + 2];
				row[x * 3 + 1] = p[x * 4 + 1];
				row[x * 3 + 2] = p[x * 4 + 0];
			}
		}
		if (cur_argb)
			xnud_drm_blend_cursor_row(row, w, (int32_t)y, cur_argb, cur_w, cur_h, cur_x, cur_y);
		if (fwrite(row, 1, (size_t)w * 3, fp) != (size_t)w * 3) {
			free(row);
			fclose(fp);
			snprintf(errbuf, errcap, "write failed: %s", strerror(errno));
			return -1;
		}
	}
	free(row);
	fclose(fp);
	return 0;
}

int xnud_drm_screenshot_ppm(struct xnud_drm *drm, uint32_t unit, const char *path,
			    char *errbuf, size_t errcap)
{
	if (!drm || unit >= FKI_BUS_UAPI_DISPLAYS || !path || !path[0]) {
		snprintf(errbuf, errcap, "invalid display unit or path");
		return -1;
	}
	const struct drm_output *o = &drm->outputs[unit];
	if (!o->connected) {
		snprintf(errbuf, errcap, "display[%u] not connected", unit);
		return -1;
	}
	if (o->active_dmabuf_surf_id && o->active_fb_id) {
		const struct dmabuf_entry *e = find_dmabuf_by_fb(drm, o->active_fb_id);
		if (e && e->dmabuf_fd >= 0 && e->alloc_size >= (uint64_t)e->stride * e->height) {
			uint8_t *p = mmap(NULL, (size_t)e->alloc_size, PROT_READ, MAP_SHARED,
					  e->dmabuf_fd, 0);
			if (p != MAP_FAILED) {
				struct dma_buf_sync sync_start = {
					.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ,
				};
				struct dma_buf_sync sync_end = {
					.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ,
				};
				(void)ioctl(e->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync_start);
				bool is_xbgr = (e->drm_format == DRM_FORMAT_XBGR8888);
				int rc = write_ppm_rgb(path, p, e->width, e->height, e->stride,
						       is_xbgr, o, errbuf, errcap);
				(void)ioctl(e->dmabuf_fd, DMA_BUF_IOCTL_SYNC, &sync_end);
				munmap(p, (size_t)e->alloc_size);
				return rc;
			}
		}
	}
	if (o->fb_map && o->fb_info.width && o->fb_info.height && o->fb_info.stride) {
		return write_ppm_rgb(path, o->fb_map, o->fb_info.width, o->fb_info.height,
				     o->fb_info.stride, false, o, errbuf, errcap);
	}
	int front = o->back ^ 1;
	if (o->bufs[front].map) {
		return write_ppm_rgb(path, o->bufs[front].map, o->dw, o->dh,
				     o->bufs[front].pitch, false, o, errbuf, errcap);
	}
	snprintf(errbuf, errcap, "no active framebuffer on display[%u]", unit);
	return -1;
}

void xnud_drm_format_status(const struct xnud_drm *drm, char *buf, size_t cap)
{
	if (!drm) {
		snprintf(buf, cap, "disabled");
		return;
	}
	uint32_t live_dmabufs = 0;
	for (int i = 0; i < XNUD_DMABUF_MAX; i++) {
		if (drm->dmabufs[i].used && !drm->dmabufs[i].zombie)
			live_dmabufs++;
	}
	size_t off = (size_t)snprintf(buf, cap,
		"%s atomic=%d prime=%d dmabuf=%d(fbs=%u,flips=%llu,unmatched=%llu,seq_reg=%llu,shm_blits=%llu) outputs=%u [",
		drm->card_path,
		drm->use_atomic ? 1 : 0,
		drm->has_prime ? 1 : 0,
		(drm->dmabuf_listen_fd >= 0 && drm->has_prime && !drm->dmabuf_disabled) ? 1 : 0,
		live_dmabufs,
		(unsigned long long)drm->dmabuf_flips,
		(unsigned long long)drm->dmabuf_unmatched_takes,
		(unsigned long long)drm->dmabuf_seq_regressions,
		(unsigned long long)drm->shm_blits,
		drm->connected_count);
	bool first = true;
	for (uint32_t u = 0; u < FKI_BUS_UAPI_DISPLAYS && off + 1 < cap; u++) {
		const struct drm_output *o = &drm->outputs[u];
		if (!o->connected)
			continue;
		int n = snprintf(buf + off, cap - off, "%s%u:%s %ux%u@%uHz(%s)",
				 first ? "" : ", ",
				 u, o->conn_name, o->dw, o->dh, o->hz,
				 o->active_dmabuf_surf_id ? "dmabuf" : "shm");
		if (n > 0)
			off += (size_t)n < cap - off ? (size_t)n : cap - off - 1;
		first = false;
	}
	if (off + 1 < cap) {
		snprintf(buf + off, cap - off, "] pipe=%d suspended=%d hotplugs=%llu",
			 drm->outputs[0].pipe_driven ? 1 : 0,
			 drm->suspended ? 1 : 0,
			 (unsigned long long)drm->hotplug_count);
	}
}

// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dmabuf_proto.h: Local Unix SOCK_SEQPACKET + SCM_RIGHTS protocol between
 * xm2v-server (Vulkan renderer) and xnud (DRM/KMS compositor) for zero-copy
 * DisplayPipe DMA-BUF direct scanout (Phase 3.2).
 */
#ifndef XM2V_DMABUF_PROTO_H
#define XM2V_DMABUF_PROTO_H

#include <stdint.h>

#define XM2V_DMABUF_MAGIC    0x44424631U /* "DBF1" */
#define XM2V_DMABUF_EV_MAGIC 0x44424556U /* "DBEV" (async xnud -> server event) */
#define XM2V_DMABUF_VERSION  3U

/* FourCC constants matching <drm/drm_fourcc.h> so server.c needs no libdrm header. */
#define XM2V_DRM_FORMAT_XRGB8888     0x34325258U /* 'XR24' (Metal BGRA8Unorm) */
#define XM2V_DRM_FORMAT_XBGR8888     0x34324258U /* 'XB24' (Metal RGBA8Unorm) */
#define XM2V_DRM_FORMAT_XRGB2101010  0x30335258U /* 'XR30' (Metal BGR10A2Unorm) */
#define XM2V_DRM_FORMAT_MOD_LINEAR   0ULL

enum xm2v_dmabuf_op {
	XM2V_DMABUF_OP_REGISTER   = 1, /* 1 SCM_RIGHTS DMA-BUF fd; replies with xm2v_dmabuf_reply */
	XM2V_DMABUF_OP_UNREGISTER = 2, /* no fd; generation=0 drops all for surface_id; replies */
	XM2V_DMABUF_OP_PRESENT    = 4, /* optional 1 SCM_RIGHTS sync_file fd; one-way (no reply) */
	XM2V_DMABUF_OP_RELEASED   = 5, /* xnud -> server async event (xm2v_dmabuf_event) */
};

#define XM2V_DMABUF_FLAG_DEDICATED   (1U << 0)
#define XM2V_DMABUF_FLAG_PINGPONG    (1U << 1) /* retain sibling generation(s) of surface_id */
#define XM2V_DMABUF_FLAG_HAS_FENCE   (1U << 2) /* OP_PRESENT carries SCM_RIGHTS sync_file fd */
#define XM2V_DMABUF_FLAG_HOST_WAITED (1U << 3) /* GPU already finished on host (no sync_file) */

struct xm2v_dmabuf_msg {
	uint32_t magic;
	uint32_t version;
	uint32_t op;
	uint32_t surface_id;
	uint32_t generation;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t drm_format;
	uint32_t flags;
	uint64_t offset;
	uint64_t alloc_size;
	uint64_t modifier;
	uint64_t write_seq; /* guest per-surface monotonic write sequence (0 if legacy/untracked) */
};

struct xm2v_dmabuf_reply {
	uint32_t magic;       /* XM2V_DMABUF_MAGIC */
	int32_t  status;      /* 0 = OK, negative errno on failure */
	uint32_t active_gen;  /* generation currently scanned out for surface_id (0 if none) */
	uint32_t pending_gen; /* generation queued for next page flip for surface_id (0 if none) */
};

struct xm2v_dmabuf_event {
	uint32_t magic;      /* XM2V_DMABUF_EV_MAGIC */
	uint32_t op;         /* XM2V_DMABUF_OP_RELEASED */
	uint32_t surface_id;
	uint32_t generation;
};

/* Host-side Rust bridge exports (libxnu_m2v.so) used by xm2v-server on Linux. */
typedef struct Xm2vDmaBuf Xm2vDmaBuf;

typedef struct Xm2vDmaBufInfo {
	int      fd;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t dedicated;
	uint64_t offset;
	uint64_t length;
	uint64_t alloc_size;
	uint64_t modifier;
} Xm2vDmaBufInfo;

#endif /* XM2V_DMABUF_PROTO_H */

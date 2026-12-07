// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dmabuf_proto.h: Local Unix SOCK_SEQPACKET + SCM_RIGHTS protocol between
 * xm2v-server (Vulkan renderer) and xnud (DRM/KMS compositor) for zero-copy
 * DisplayPipe DMA-BUF direct scanout (Phase 3.2).
 */
#ifndef XM2V_DMABUF_PROTO_H
#define XM2V_DMABUF_PROTO_H

#include <stdint.h>

#define XM2V_DMABUF_MAGIC   0x44424631U /* "DBF1" */
#define XM2V_DMABUF_VERSION 2U

/* FourCC constants matching <drm/drm_fourcc.h> so server.c needs no libdrm header. */
#define XM2V_DRM_FORMAT_XRGB8888     0x34325258U /* 'XR24' (Metal BGRA8Unorm) */
#define XM2V_DRM_FORMAT_XBGR8888     0x34324258U /* 'XB24' (Metal RGBA8Unorm) */
#define XM2V_DRM_FORMAT_XRGB2101010  0x30335258U /* 'XR30' (Metal BGR10A2Unorm) */
#define XM2V_DRM_FORMAT_MOD_LINEAR   0ULL

enum xm2v_dmabuf_op {
	XM2V_DMABUF_OP_REGISTER   = 1, /* 1 SCM_RIGHTS DMA-BUF fd; replies with xm2v_dmabuf_reply */
	XM2V_DMABUF_OP_UNREGISTER = 2, /* no fd; generation=0 drops all for surface_id */
	XM2V_DMABUF_OP_ACQUIRE    = 3, /* no fd; returns busy active/pending generations for surface_id */
	XM2V_DMABUF_OP_PRESENT    = 4, /* no fd; marks (surface_id, generation) as latest completed blit */
};

#define XM2V_DMABUF_FLAG_DEDICATED (1U << 0)
#define XM2V_DMABUF_FLAG_PINGPONG  (1U << 1) /* retain sibling generation(s) of surface_id */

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
};

struct xm2v_dmabuf_reply {
	uint32_t magic;
	int32_t  status;      /* 0 = OK, negative errno on failure */
	uint32_t active_gen;  /* generation currently scanned out for surface_id (0 if none) */
	uint32_t pending_gen; /* generation queued for next page flip for surface_id (0 if none) */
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

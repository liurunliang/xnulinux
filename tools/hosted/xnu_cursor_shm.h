/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Host-side shared-memory layout for FKI_BUS_SHM_CURSOR (slot 6).
 * Matches kexts/XnuFramebuffer/XnuFramebuffer.cpp across the FKI SHM boundary.
 */
#ifndef _XNU_CURSOR_SHM_H
#define _XNU_CURSOR_SHM_H

#include <stdint.h>

#define XNU_CURSOR_SHM_MAGIC   0x58435552U /* 'XCUR' */
#define XNU_CURSOR_SHM_VERSION 1U
#define XNU_CURSOR_MAX_DIM     256U
#define XNU_CURSOR_HEADER_SIZE 4096U
#define XNU_CURSOR_PLANE_BYTES ((size_t)XNU_CURSOR_MAX_DIM * XNU_CURSOR_MAX_DIM * 4U)

struct xnu_cursor_unit_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t pos_seq;
	uint32_t img_seq; /* odd while cursor pixels + metadata are being written */
	int32_t x;
	int32_t y;
	uint32_t visible;
	uint32_t width;
	uint32_t height;
	uint32_t hot_x;
	uint32_t hot_y;
	uint32_t fb_width;
	uint32_t fb_height;
	uint32_t reserved[3];
};

_Static_assert(sizeof(struct xnu_cursor_unit_hdr) == 64U,
	       "xnu_cursor_unit_hdr must stay 64 bytes");

#endif /* _XNU_CURSOR_SHM_H */

/* SPDX-License-Identifier: MIT */
/*
 * Lock-free shared-memory clipboard layout shared between:
 *   - macOS clipboard LaunchAgent (tools/hosted/xnu-clip-agent.m via kexts/XnuClipboard)
 *   - Linux clipboard daemon      (tools/hosted/xnu-clipd.c via /dev/xnu-clip)
 *
 * Uses two independent directional slots with even/odd seqlock counters so
 * Linux -> macOS and macOS -> Linux never contend or tear payloads.
 */
#ifndef XNU_CLIP_SHM_H
#define XNU_CLIP_SHM_H

#include <stdint.h>

#define XNU_CLIP_SHM_MAGIC    0x584e5543U /* 'XNUC' */
#define XNU_CLIP_SHM_VERSION  1U
#define XNU_CLIP_SHM_SIZE     (1024U * 1024U)
#define XNU_CLIP_MAX_DATA     (510U * 1024U)
#define XNU_CLIP_HOST_OFFSET  4096U
#define XNU_CLIP_GUEST_OFFSET (4096U + 512U * 1024U)

struct xnu_clip_shm_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t host_ready;
	uint32_t guest_ready;

	/* Linux -> macOS (even when stable, odd while writing). */
	uint64_t host_seq;
	uint32_t host_len;
	uint32_t host_mime; /* 0 = UTF-8 text */

	/* macOS -> Linux (even when stable, odd while writing). */
	uint64_t guest_seq;
	uint32_t guest_len;
	uint32_t guest_mime; /* 0 = UTF-8 text */
};

static inline uint8_t *xnu_clip_host_buf(void *base)
{
	return (uint8_t *)base + XNU_CLIP_HOST_OFFSET;
}

static inline uint8_t *xnu_clip_guest_buf(void *base)
{
	return (uint8_t *)base + XNU_CLIP_GUEST_OFFSET;
}

#endif /* XNU_CLIP_SHM_H */

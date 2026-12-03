/* SPDX-License-Identifier: MIT */
/*
 * Lock-free shared-memory audio ring buffer layout shared between:
 *   - macOS CoreAudio HAL AudioServerPlugIn (tools/hosted/xnu-audio-plugin.c)
 *   - Linux host audio bridge daemon        (tools/hosted/xnu-audiod.c)
 *
 * Mapped zero-copy on the macOS side via kexts/XnuAudio (IOConnectMapMemory)
 * and on the Linux side via /dev/fki-bus (FKI_BUS_BIND_SHM) or /dev/xnu-audio (fki-ko/fki_shm.c).
 */
#ifndef XNU_AUDIO_SHM_H
#define XNU_AUDIO_SHM_H

#include <stdint.h>

#define XNU_AUDIO_SHM_MAGIC       0x584e5541U /* 'XNUA' */
#define XNU_AUDIO_SHM_VERSION     1U
#define XNU_AUDIO_SHM_SIZE        (256U * 1024U)
#define XNU_AUDIO_SAMPLE_RATE     48000U
#define XNU_AUDIO_CHANNELS        2U
#define XNU_AUDIO_RING_FRAMES     16384U
#define XNU_AUDIO_RING_MASK       (XNU_AUDIO_RING_FRAMES - 1U)
#define XNU_AUDIO_PLAY_OFFSET     4096U
#define XNU_AUDIO_CAP_OFFSET      (4096U + XNU_AUDIO_RING_FRAMES * XNU_AUDIO_CHANNELS * sizeof(int16_t))

struct xnu_audio_shm_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t sample_rate;
	uint32_t channels;
	uint32_t ring_frames;
	uint32_t host_ready;
	uint32_t play_active;
	uint32_t cap_active;

	/* Playback ring: written by macOS (play_write_pos), read by Linux (play_read_pos). */
	uint64_t play_write_pos;
	uint64_t play_read_pos;

	/* Capture ring: written by Linux (cap_write_pos), read by macOS (cap_read_pos). */
	uint64_t cap_write_pos;
	uint64_t cap_read_pos;

	/* Volume (0..65536 = 0.0..1.0) and mute (0/1) synced across shared memory. */
	uint32_t out_volume_q16;
	uint32_t out_mute;
	uint32_t in_volume_q16;
	uint32_t in_mute;
};

static inline int16_t *xnu_audio_play_ring(void *base)
{
	return (int16_t *)((uint8_t *)base + XNU_AUDIO_PLAY_OFFSET);
}

static inline int16_t *xnu_audio_cap_ring(void *base)
{
	return (int16_t *)((uint8_t *)base + XNU_AUDIO_CAP_OFFSET);
}

#endif /* XNU_AUDIO_SHM_H */

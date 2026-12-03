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

#define XNU_AUDIO_MAX_OUT_DEVS       16U
#define XNU_AUDIO_MAX_IN_DEVS        8U

#define XNU_AUDIO_TRANSPORT_BUILTIN  0U
#define XNU_AUDIO_TRANSPORT_HDMI     1U
#define XNU_AUDIO_TRANSPORT_USB      2U
#define XNU_AUDIO_TRANSPORT_DP       3U

#define XNU_AUDIO_DEV_FLAG_DEFAULT   (1U << 0)
#define XNU_AUDIO_DEV_FLAG_CONNECTED (1U << 1)

struct xnu_audio_dev_entry {
	uint32_t slot_id;     /* stable non-zero ID across hotplugs */
	uint32_t transport;   /* XNU_AUDIO_TRANSPORT_* */
	uint32_t flags;       /* XNU_AUDIO_DEV_FLAG_* */
	uint32_t reserved;
	char id[32];          /* backend ID, e.g. "plughw:0,3" or "pulse" */
	char name[64];        /* display name, e.g. "ALC233 Analog", "HDMI 0" */
};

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

	/*
	 * Dynamic host audio device catalog (lives within page 0, offsets 72..4095).
	 * Legacy daemons leave catalog_gen == 0 so XnuAudio.driver falls back cleanly
	 * to a single built-in combo device.
	 */
	uint32_t catalog_gen;     /* incremented by host on catalog change */
	uint32_t out_count;       /* 0..XNU_AUDIO_MAX_OUT_DEVS */
	uint32_t in_count;        /* 0..XNU_AUDIO_MAX_IN_DEVS */
	uint32_t req_out_slot;    /* requested output slot_id from CoreAudio (0 = auto) */
	uint32_t req_in_slot;     /* requested input slot_id from CoreAudio (0 = auto) */
	uint32_t req_gen;         /* incremented by CoreAudio on req_*_slot change */
	uint32_t active_out_slot; /* currently open output slot_id on host */
	uint32_t active_in_slot;  /* currently open input slot_id on host */
	struct xnu_audio_dev_entry out_devs[XNU_AUDIO_MAX_OUT_DEVS];
	struct xnu_audio_dev_entry in_devs[XNU_AUDIO_MAX_IN_DEVS];
};

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(struct xnu_audio_shm_hdr) <= XNU_AUDIO_PLAY_OFFSET,
	       "xnu_audio_shm_hdr must fit within page 0 before play ring");
#endif

static inline int16_t *xnu_audio_play_ring(void *base)
{
	return (int16_t *)((uint8_t *)base + XNU_AUDIO_PLAY_OFFSET);
}

static inline int16_t *xnu_audio_cap_ring(void *base)
{
	return (int16_t *)((uint8_t *)base + XNU_AUDIO_CAP_OFFSET);
}

#endif /* XNU_AUDIO_SHM_H */

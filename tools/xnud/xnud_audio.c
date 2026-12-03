// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_audio.c: Zero-copy Linux audio bridge for xnud (/dev/xnu-audio) with
 * event-driven ALSA card/USB-audio hotplug switching and optional PulseAudio/
 * PipeWire support when libpulse-simple is available at build time.
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef HAVE_PULSE
#include <pulse/error.h>
#include <pulse/simple.h>
#endif

#include "../../fki-ko/fki_bus_uapi.h"
#include "../hosted/xnu_audio_shm.h"
#include "xnud.h"

struct xnu_audio_info {
	uint64_t size;
	uint64_t seq;
	uint32_t flags;
	uint32_t reserved;
};

#define XNU_AUDIO_FLAG_ACTIVE (1U << 0)
#define XNU_AUDIO_GET_INFO    _IOR('A', 1, struct xnu_audio_info)

struct audio_out {
	bool use_pulse;
#ifdef HAVE_PULSE
	pa_simple *pa;
#endif
	snd_pcm_t *alsa;
	char dev_name[64];
};

struct audio_in {
	bool use_pulse;
#ifdef HAVE_PULSE
	pa_simple *pa;
#endif
	snd_pcm_t *alsa;
	char dev_name[64];
};

struct xnud_audio {
	char bus_path[128];
	char dev_path[128];
	enum xnud_audio_backend backend;
	char fixed_alsa_dev[64];
	bool enable_capture;

	int play_wake[2];
	int cap_wake[2];
	int stop_flag;
	uint32_t hotplug_gen;

	pthread_t play_tid;
	bool play_started;

	pthread_mutex_t st_mu;
	bool shm_ready;
	char guest_out_dev[64];
	char guest_in_dev[64];
	char active_out_dev[64];
	char active_in_dev[64];
	uint32_t catalog_outs;
	uint32_t catalog_ins;
	uint64_t hotplug_switches;
};

static void wake_fd(int wfd)
{
	if (wfd >= 0) {
		uint8_t b = 1;
		ssize_t r = write(wfd, &b, 1);
		(void)r;
	}
}

static void drain_fd(int rfd)
{
	uint8_t buf[64];
	while (read(rfd, buf, sizeof(buf)) > 0)
		;
}

static bool find_pcm_for_card(const char *dev_snd_dir, int card_num, bool capture, int *dev_out)
{
	DIR *d = opendir(dev_snd_dir);
	if (!d)
		return false;
	char prefix[32];
	snprintf(prefix, sizeof(prefix), "pcmC%dD", card_num);
	size_t plen = strlen(prefix);
	char want_dir = capture ? 'c' : 'p';

	int best_dev = -1;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, prefix, plen) != 0)
			continue;
		const char *p = de->d_name + plen;
		char *end = NULL;
		long dev_num = strtol(p, &end, 10);
		if (!end || end == p || dev_num < 0 || dev_num > 64)
			continue;
		if (end[0] != want_dir || end[1] != '\0')
			continue;
		if (best_dev < 0 || (int)dev_num < best_dev)
			best_dev = (int)dev_num;
	}
	closedir(d);
	if (best_dev < 0)
		return false;
	*dev_out = best_dev;
	return true;
}

static bool card_is_usb(const char *sys_sound_dir, int card_num)
{
	char link_path[PATH_MAX];
	char resolved[PATH_MAX];

	snprintf(link_path, sizeof(link_path), "%s/card%d/device", sys_sound_dir, card_num);
	if (realpath(link_path, resolved) && strstr(resolved, "/usb") != NULL)
		return true;
	snprintf(link_path, sizeof(link_path), "%s/card%d", sys_sound_dir, card_num);
	if (realpath(link_path, resolved) && strstr(resolved, "/usb") != NULL)
		return true;
	return false;
}

/*
 * Selects the best ALSA plughw:<card>,<dev> from sysfs + /dev/snd:
 *   1. Prefer hotplugged USB audio cards (highest card index = most recently plugged)
 *   2. Otherwise pick the lowest-numbered internal card with a matching PCM stream.
 */
bool xnud_audio_select_alsa_from_paths(const char *sys_sound_dir, const char *dev_snd_dir,
				       bool capture, char *out, size_t out_cap)
{
	if (!sys_sound_dir || !dev_snd_dir || !out || !out_cap)
		return false;
	out[0] = '\0';

	DIR *d = opendir(sys_sound_dir);
	if (!d)
		return false;

	int best_usb_card = -1, best_usb_dev = -1;
	int best_int_card = -1, best_int_dev = -1;

	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "card", 4) != 0)
			continue;
		char *end = NULL;
		long cnum = strtol(de->d_name + 4, &end, 10);
		if (!end || end == de->d_name + 4 || *end != '\0' || cnum < 0 || cnum > 64)
			continue;
		int pcm_dev = -1;
		if (!find_pcm_for_card(dev_snd_dir, (int)cnum, capture, &pcm_dev))
			continue;
		if (card_is_usb(sys_sound_dir, (int)cnum)) {
			if ((int)cnum > best_usb_card) {
				best_usb_card = (int)cnum;
				best_usb_dev = pcm_dev;
			}
		} else {
			if (best_int_card < 0 || (int)cnum < best_int_card) {
				best_int_card = (int)cnum;
				best_int_dev = pcm_dev;
			}
		}
	}
	closedir(d);

	if (best_usb_card >= 0) {
		snprintf(out, out_cap, "plughw:%d,%d", best_usb_card, best_usb_dev);
		return true;
	}
	if (best_int_card >= 0) {
		snprintf(out, out_cap, "plughw:%d,%d", best_int_card, best_int_dev);
		return true;
	}
	return false;
}

static bool has_usb_audio_card(bool capture, char *usb_dev, size_t cap)
{
	DIR *d = opendir("/sys/class/sound");
	if (!d)
		return false;
	int best_card = -1, best_dev = -1;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "card", 4) != 0)
			continue;
		char *end = NULL;
		long cnum = strtol(de->d_name + 4, &end, 10);
		if (!end || end == de->d_name + 4 || *end != '\0' || cnum < 0 || cnum > 64)
			continue;
		if (!card_is_usb("/sys/class/sound", (int)cnum))
			continue;
		int pdev = -1;
		if (!find_pcm_for_card("/dev/snd", (int)cnum, capture, &pdev))
			continue;
		if ((int)cnum > best_card) {
			best_card = (int)cnum;
			best_dev = pdev;
		}
	}
	closedir(d);
	if (best_card >= 0) {
		snprintf(usb_dev, cap, "plughw:%d,%d", best_card, best_dev);
		return true;
	}
	return false;
}

#ifdef HAVE_PULSE
static void discover_pulse_socket(void)
{
	if (getenv("PULSE_SERVER") || getenv("XDG_RUNTIME_DIR"))
		return;
	DIR *dir = opendir("/run/user");
	if (!dir)
		return;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9')
			continue;
		char sock[128];
		int n = snprintf(sock, sizeof(sock), "/run/user/%.32s/pulse/native", de->d_name);
		if (n <= 0 || (size_t)n >= sizeof(sock))
			continue;
		struct stat st;
		if (stat(sock, &st) == 0 && S_ISSOCK(st.st_mode)) {
			char uri[160];
			snprintf(uri, sizeof(uri), "unix:%s", sock);
			setenv("PULSE_SERVER", uri, 0);
			break;
		}
	}
	closedir(dir);
}
#endif

static bool open_alsa_pcm(snd_pcm_t **out_pcm, snd_pcm_stream_t dir,
			  const char *fixed_dev, char *picked_out, size_t picked_cap)
{
	bool capture = (dir == SND_PCM_STREAM_CAPTURE);
	char usb_buf[64] = {0};
	char auto_buf[64] = {0};
	const char *cands[6];
	int nc = 0;

	if (fixed_dev && fixed_dev[0]) {
		cands[nc++] = fixed_dev;
	} else {
		/* Prefer hotplugged USB headset/DAC over internal speakers/HDMI. */
		if (has_usb_audio_card(capture, usb_buf, sizeof(usb_buf)))
			cands[nc++] = usb_buf;
		cands[nc++] = "default";
		if (xnud_audio_select_alsa_from_paths("/sys/class/sound", "/dev/snd",
						      capture, auto_buf, sizeof(auto_buf)) &&
		    strcmp(auto_buf, usb_buf) != 0) {
			cands[nc++] = auto_buf;
		}
		cands[nc++] = "plughw:0,0";
		cands[nc++] = "plughw:1,0";
	}

	for (int i = 0; i < nc; i++) {
		bool dup = false;
		for (int j = 0; j < i; j++) {
			if (strcmp(cands[i], cands[j]) == 0) {
				dup = true;
				break;
			}
		}
		if (dup)
			continue;
		snd_pcm_t *pcm = NULL;
		if (snd_pcm_open(&pcm, cands[i], dir, 0) < 0)
			continue;
		if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
				       XNU_AUDIO_CHANNELS, XNU_AUDIO_SAMPLE_RATE, 1, 30000) == 0) {
			*out_pcm = pcm;
			snprintf(picked_out, picked_cap, "%s", cands[i]);
			xnud_log("audio", "opened ALSA %s device '%s' (48kHz S16LE stereo)",
				 capture ? "capture" : "playback", cands[i]);
			return true;
		}
		snd_pcm_close(pcm);
	}
	return false;
}

static bool open_audio_out(struct audio_out *ao, enum xnud_audio_backend backend,
			   const char *fixed_dev)
{
	memset(ao, 0, sizeof(*ao));
#ifdef HAVE_PULSE
	if (backend == XNUD_AUDIO_AUTO || backend == XNUD_AUDIO_PULSE) {
		static const pa_sample_spec ss = {
			.format = PA_SAMPLE_S16LE,
			.rate = XNU_AUDIO_SAMPLE_RATE,
			.channels = XNU_AUDIO_CHANNELS,
		};
		pa_buffer_attr attr = {
			.maxlength = (uint32_t)-1,
			.tlength = XNU_AUDIO_SAMPLE_RATE * XNU_AUDIO_CHANNELS * 2 * 25 / 1000,
			.prebuf = (uint32_t)-1,
			.minreq = (uint32_t)-1,
			.fragsize = (uint32_t)-1,
		};
		int pa_err = 0;
		pa_simple *pa = pa_simple_new(NULL, "xnulinux macOS", PA_STREAM_PLAYBACK, NULL,
					      "macOS Audio Output", &ss, NULL, &attr, &pa_err);
		if (pa) {
			ao->use_pulse = true;
			ao->pa = pa;
			snprintf(ao->dev_name, sizeof(ao->dev_name), "pulse");
			xnud_log("audio", "opened PipeWire/PulseAudio playback");
			return true;
		}
		if (backend == XNUD_AUDIO_PULSE) {
			xnud_err("audio", "PulseAudio playback failed: %s", pa_strerror(pa_err));
			return false;
		}
	}
#endif
	if (backend == XNUD_AUDIO_AUTO || backend == XNUD_AUDIO_ALSA) {
		if (open_alsa_pcm(&ao->alsa, SND_PCM_STREAM_PLAYBACK, fixed_dev,
				  ao->dev_name, sizeof(ao->dev_name))) {
			ao->use_pulse = false;
			return true;
		}
	}
	return false;
}

static void close_audio_out(struct audio_out *ao)
{
#ifdef HAVE_PULSE
	if (ao->pa) {
		pa_simple_drain(ao->pa, NULL);
		pa_simple_free(ao->pa);
		ao->pa = NULL;
	}
#endif
	if (ao->alsa) {
		snd_pcm_drop(ao->alsa);
		snd_pcm_close(ao->alsa);
		ao->alsa = NULL;
	}
	ao->dev_name[0] = '\0';
}

static bool write_audio_out(struct audio_out *ao, const int16_t *pcm, size_t frames)
{
#ifdef HAVE_PULSE
	if (ao->use_pulse && ao->pa) {
		int err = 0;
		return pa_simple_write(ao->pa, pcm, frames * XNU_AUDIO_CHANNELS * sizeof(int16_t), &err) >= 0;
	}
#endif
	if (ao->alsa) {
		size_t done = 0;
		while (done < frames) {
			snd_pcm_sframes_t r = snd_pcm_writei(ao->alsa, pcm + done * XNU_AUDIO_CHANNELS,
							     frames - done);
			if (r < 0) {
				r = snd_pcm_recover(ao->alsa, (int)r, 1);
				if (r < 0)
					return false;
			} else {
				done += (size_t)r;
			}
		}
		return true;
	}
	return false;
}

static bool open_audio_in(struct audio_in *ai, enum xnud_audio_backend backend,
			  const char *fixed_dev)
{
	memset(ai, 0, sizeof(*ai));
#ifdef HAVE_PULSE
	if (backend == XNUD_AUDIO_AUTO || backend == XNUD_AUDIO_PULSE) {
		static const pa_sample_spec ss = {
			.format = PA_SAMPLE_S16LE,
			.rate = XNU_AUDIO_SAMPLE_RATE,
			.channels = XNU_AUDIO_CHANNELS,
		};
		pa_buffer_attr attr = {
			.maxlength = (uint32_t)-1,
			.tlength = (uint32_t)-1,
			.prebuf = (uint32_t)-1,
			.minreq = (uint32_t)-1,
			.fragsize = XNU_AUDIO_SAMPLE_RATE * XNU_AUDIO_CHANNELS * 2 * 20 / 1000,
		};
		int pa_err = 0;
		pa_simple *pa = pa_simple_new(NULL, "xnulinux macOS", PA_STREAM_RECORD, NULL,
					      "macOS Microphone", &ss, NULL, &attr, &pa_err);
		if (pa) {
			ai->use_pulse = true;
			ai->pa = pa;
			snprintf(ai->dev_name, sizeof(ai->dev_name), "pulse");
			xnud_log("audio", "opened PipeWire/PulseAudio capture");
			return true;
		}
		if (backend == XNUD_AUDIO_PULSE)
			return false;
	}
#endif
	if (backend == XNUD_AUDIO_AUTO || backend == XNUD_AUDIO_ALSA) {
		if (open_alsa_pcm(&ai->alsa, SND_PCM_STREAM_CAPTURE, fixed_dev,
				  ai->dev_name, sizeof(ai->dev_name))) {
			ai->use_pulse = false;
			return true;
		}
	}
	return false;
}

static void close_audio_in(struct audio_in *ai)
{
#ifdef HAVE_PULSE
	if (ai->pa) {
		pa_simple_free(ai->pa);
		ai->pa = NULL;
	}
#endif
	if (ai->alsa) {
		snd_pcm_close(ai->alsa);
		ai->alsa = NULL;
	}
	ai->dev_name[0] = '\0';
}

static bool read_audio_in(struct audio_in *ai, int16_t *pcm, size_t frames)
{
#ifdef HAVE_PULSE
	if (ai->use_pulse && ai->pa) {
		int err = 0;
		return pa_simple_read(ai->pa, pcm, frames * XNU_AUDIO_CHANNELS * sizeof(int16_t), &err) >= 0;
	}
#endif
	if (ai->alsa) {
		size_t done = 0;
		while (done < frames) {
			snd_pcm_sframes_t r = snd_pcm_readi(ai->alsa, pcm + done * XNU_AUDIO_CHANNELS,
							    frames - done);
			if (r < 0) {
				r = snd_pcm_recover(ai->alsa, (int)r, 1);
				if (r < 0)
					return false;
			} else {
				done += (size_t)r;
			}
		}
		return true;
	}
	return false;
}

struct cap_args {
	struct xnud_audio *aud;
	struct xnu_audio_shm_hdr *shm;
};

static void set_active_name(struct xnud_audio *aud, bool capture, const char *name)
{
	pthread_mutex_lock(&aud->st_mu);
	if (capture)
		snprintf(aud->active_in_dev, sizeof(aud->active_in_dev), "%s", name ? name : "");
	else
		snprintf(aud->active_out_dev, sizeof(aud->active_out_dev), "%s", name ? name : "");
	pthread_mutex_unlock(&aud->st_mu);
}

static void trim_ws(char *s);
static void read_card_id(const char *sys_sound_dir, int card_num, char *out, size_t cap);

static uint32_t make_audio_slot_id(unsigned int card, unsigned int dev, bool is_input)
{
	return ((card & 0xffU) << 16) | ((dev & 0xffU) << 8) | (is_input ? 2U : 1U);
}

static uint32_t classify_audio_transport(const char *pcm_name, bool is_usb)
{
	if (is_usb)
		return XNU_AUDIO_TRANSPORT_USB;
	if (pcm_name && (strcasestr(pcm_name, "DisplayPort") || strcasestr(pcm_name, "DP ")))
		return XNU_AUDIO_TRANSPORT_DP;
	if (pcm_name && strcasestr(pcm_name, "HDMI"))
		return XNU_AUDIO_TRANSPORT_HDMI;
	return XNU_AUDIO_TRANSPORT_BUILTIN;
}

void xnud_audio_build_catalog_from_paths(const char *proc_asound_pcm, const char *sys_sound_dir,
					 enum xnud_audio_backend backend, const char *fixed_dev,
					 struct xnu_audio_dev_entry *out_devs, size_t max_out,
					 struct xnu_audio_dev_entry *in_devs, size_t max_in,
					 uint32_t *out_count, uint32_t *in_count)
{
	uint32_t nout = 0, nin = 0;

	if (out_count) *out_count = 0;
	if (in_count) *in_count = 0;

	if (backend == XNUD_AUDIO_PULSE) {
		if (out_devs && max_out > 0) {
			memset(&out_devs[0], 0, sizeof(out_devs[0]));
			out_devs[0].slot_id = 0x00ff0001U;
			out_devs[0].transport = XNU_AUDIO_TRANSPORT_BUILTIN;
			out_devs[0].flags = XNU_AUDIO_DEV_FLAG_DEFAULT | XNU_AUDIO_DEV_FLAG_CONNECTED;
			snprintf(out_devs[0].id, sizeof(out_devs[0].id), "pulse");
			snprintf(out_devs[0].name, sizeof(out_devs[0].name), "Host Audio");
			nout = 1;
		}
		if (in_devs && max_in > 0) {
			memset(&in_devs[0], 0, sizeof(in_devs[0]));
			in_devs[0].slot_id = 0x00ff0002U;
			in_devs[0].transport = XNU_AUDIO_TRANSPORT_BUILTIN;
			in_devs[0].flags = XNU_AUDIO_DEV_FLAG_DEFAULT | XNU_AUDIO_DEV_FLAG_CONNECTED;
			snprintf(in_devs[0].id, sizeof(in_devs[0].id), "pulse");
			snprintf(in_devs[0].name, sizeof(in_devs[0].name), "Host Microphone");
			nin = 1;
		}
		if (out_count) *out_count = nout;
		if (in_count) *in_count = nin;
		return;
	}

	if (!proc_asound_pcm)
		return;
	FILE *fp = fopen(proc_asound_pcm, "r");
	if (!fp)
		return;

	char line[512];
	while (fgets(line, sizeof(line), fp)) {
		bool has_play = (strstr(line, "playback") != NULL);
		bool has_cap = (strstr(line, "capture") != NULL);
		if (!has_play && !has_cap)
			continue;
		unsigned int card = 0, dev = 0;
		char *colon = strchr(line, ':');
		if (!colon || sscanf(line, "%u-%u", &card, &dev) != 2)
			continue;
		char *p1 = colon + 1;
		char *p2 = strchr(p1, ':');
		char pcm_name[96];
		if (p2) {
			size_t n = (size_t)(p2 - p1);
			if (n >= sizeof(pcm_name))
				n = sizeof(pcm_name) - 1;
			memcpy(pcm_name, p1, n);
			pcm_name[n] = '\0';
		} else {
			snprintf(pcm_name, sizeof(pcm_name), "%s", p1);
		}
		trim_ws(pcm_name);

		bool is_usb = sys_sound_dir ? card_is_usb(sys_sound_dir, (int)card) : false;
		char cid[48] = { 0 };
		if (sys_sound_dir)
			read_card_id(sys_sound_dir, (int)card, cid, sizeof(cid));

		uint32_t transport = classify_audio_transport(pcm_name, is_usb);
		char label[64];
		if (is_usb && cid[0] && pcm_name[0] && strcasecmp(cid, pcm_name) != 0)
			snprintf(label, sizeof(label), "%.24s — %.32s", cid, pcm_name);
		else if (is_usb && cid[0])
			snprintf(label, sizeof(label), "%.63s", cid);
		else if (card > 0 && cid[0] && pcm_name[0])
			snprintf(label, sizeof(label), "%.24s — %.32s", cid, pcm_name);
		else if (pcm_name[0])
			snprintf(label, sizeof(label), "%.63s", pcm_name);
		else
			snprintf(label, sizeof(label), "Audio Card %u.%u", card, dev);

		if (has_play && out_devs && nout < max_out) {
			struct xnu_audio_dev_entry *e = &out_devs[nout++];
			memset(e, 0, sizeof(*e));
			e->slot_id = make_audio_slot_id(card, dev, false);
			e->transport = transport;
			e->flags = XNU_AUDIO_DEV_FLAG_CONNECTED;
			snprintf(e->id, sizeof(e->id), "plughw:%u,%u", card, dev);
			snprintf(e->name, sizeof(e->name), "%s", label);
		}
		if (has_cap && in_devs && nin < max_in) {
			struct xnu_audio_dev_entry *e = &in_devs[nin++];
			memset(e, 0, sizeof(*e));
			e->slot_id = make_audio_slot_id(card, dev, true);
			e->transport = transport;
			e->flags = XNU_AUDIO_DEV_FLAG_CONNECTED;
			snprintf(e->id, sizeof(e->id), "plughw:%u,%u", card, dev);
			snprintf(e->name, sizeof(e->name), "%s", label);
		}
	}
	fclose(fp);

	/* Pick default output: explicit fixed_dev > highest USB > first Built-in > first output. */
	if (nout > 0 && out_devs) {
		int def_idx = -1;
		if (fixed_dev && fixed_dev[0]) {
			for (uint32_t i = 0; i < nout; i++) {
				if (strcmp(out_devs[i].id, fixed_dev) == 0) {
					def_idx = (int)i;
					break;
				}
			}
		}
		if (def_idx < 0) {
			for (int i = (int)nout - 1; i >= 0; i--) {
				if (out_devs[i].transport == XNU_AUDIO_TRANSPORT_USB) {
					def_idx = i;
					break;
				}
			}
		}
		if (def_idx < 0) {
			for (uint32_t i = 0; i < nout; i++) {
				if (out_devs[i].transport == XNU_AUDIO_TRANSPORT_BUILTIN) {
					def_idx = (int)i;
					break;
				}
			}
		}
		if (def_idx < 0)
			def_idx = 0;
		out_devs[def_idx].flags |= XNU_AUDIO_DEV_FLAG_DEFAULT;
	}

	/* Pick default input: highest USB > first Built-in > first input. */
	if (nin > 0 && in_devs) {
		int def_idx = -1;
		for (int i = (int)nin - 1; i >= 0; i--) {
			if (in_devs[i].transport == XNU_AUDIO_TRANSPORT_USB) {
				def_idx = i;
				break;
			}
		}
		if (def_idx < 0) {
			for (uint32_t i = 0; i < nin; i++) {
				if (in_devs[i].transport == XNU_AUDIO_TRANSPORT_BUILTIN) {
					def_idx = (int)i;
					break;
				}
			}
		}
		if (def_idx < 0)
			def_idx = 0;
		in_devs[def_idx].flags |= XNU_AUDIO_DEV_FLAG_DEFAULT;
	}

	if (out_count) *out_count = nout;
	if (in_count) *in_count = nin;
}

static void notify_guest_audio_catalog(const struct xnud_audio *aud)
{
	if (!aud || !aud->bus_path[0])
		return;
	int bfd = open(aud->bus_path, O_RDWR | O_CLOEXEC);
	if (bfd < 0)
		return;
	(void)ioctl(bfd, FKI_BUS_AUDIO_NOTIFY, 0);
	close(bfd);
}

static bool publish_audio_catalog(struct xnud_audio *aud, struct xnu_audio_shm_hdr *shm)
{
	struct xnu_audio_dev_entry outs[XNU_AUDIO_MAX_OUT_DEVS];
	struct xnu_audio_dev_entry ins[XNU_AUDIO_MAX_IN_DEVS];
	uint32_t nout = 0, nin = 0;
	char fixed[64];

	pthread_mutex_lock(&aud->st_mu);
	snprintf(fixed, sizeof(fixed), "%s", aud->fixed_alsa_dev);
	pthread_mutex_unlock(&aud->st_mu);

	xnud_audio_build_catalog_from_paths("/proc/asound/pcm", "/sys/class/sound",
					    aud->backend, fixed,
					    outs, XNU_AUDIO_MAX_OUT_DEVS,
					    ins, XNU_AUDIO_MAX_IN_DEVS,
					    &nout, &nin);

	uint32_t prev_gen = __atomic_load_n(&shm->catalog_gen, __ATOMIC_ACQUIRE);
	bool same = (prev_gen > 0 &&
		     shm->out_count == nout &&
		     shm->in_count == nin &&
		     (nout == 0 || memcmp(shm->out_devs, outs, nout * sizeof(outs[0])) == 0) &&
		     (nin == 0 || memcmp(shm->in_devs, ins, nin * sizeof(ins[0])) == 0));
	if (same)
		return false;

	if (nout > 0)
		memcpy(shm->out_devs, outs, nout * sizeof(outs[0]));
	if (nout < XNU_AUDIO_MAX_OUT_DEVS)
		memset(&shm->out_devs[nout], 0, (XNU_AUDIO_MAX_OUT_DEVS - nout) * sizeof(outs[0]));
	if (nin > 0)
		memcpy(shm->in_devs, ins, nin * sizeof(ins[0]));
	if (nin < XNU_AUDIO_MAX_IN_DEVS)
		memset(&shm->in_devs[nin], 0, (XNU_AUDIO_MAX_IN_DEVS - nin) * sizeof(ins[0]));

	__atomic_store_n(&shm->out_count, nout, __ATOMIC_RELEASE);
	__atomic_store_n(&shm->in_count, nin, __ATOMIC_RELEASE);
	uint32_t gen = __atomic_add_fetch(&shm->catalog_gen, 1U, __ATOMIC_ACQ_REL);

	pthread_mutex_lock(&aud->st_mu);
	aud->catalog_outs = nout;
	aud->catalog_ins = nin;
	pthread_mutex_unlock(&aud->st_mu);

	notify_guest_audio_catalog(aud);
	xnud_log("audio", "published CoreAudio catalog gen=%u (%u outputs, %u inputs)", gen, nout, nin);
	return true;
}

static bool resolve_slot_id(const struct xnu_audio_dev_entry *devs, uint32_t count,
			    uint32_t slot_id, char *id_out, size_t cap)
{
	id_out[0] = '\0';
	if (!slot_id)
		return false;
	for (uint32_t i = 0; i < count; i++) {
		if (devs[i].slot_id == slot_id && devs[i].id[0]) {
			snprintf(id_out, cap, "%s", devs[i].id);
			return true;
		}
	}
	return false;
}

static void sync_guest_selection(struct xnud_audio *aud, struct xnu_audio_shm_hdr *shm,
				 bool *out_changed, bool *in_changed)
{
	uint32_t req_out = __atomic_load_n(&shm->req_out_slot, __ATOMIC_ACQUIRE);
	uint32_t req_in = __atomic_load_n(&shm->req_in_slot, __ATOMIC_ACQUIRE);
	uint32_t nout = __atomic_load_n(&shm->out_count, __ATOMIC_ACQUIRE);
	uint32_t nin = __atomic_load_n(&shm->in_count, __ATOMIC_ACQUIRE);
	if (nout > XNU_AUDIO_MAX_OUT_DEVS) nout = XNU_AUDIO_MAX_OUT_DEVS;
	if (nin > XNU_AUDIO_MAX_IN_DEVS) nin = XNU_AUDIO_MAX_IN_DEVS;

	char new_out[64] = { 0 };
	char new_in[64] = { 0 };
	(void)resolve_slot_id(shm->out_devs, nout, req_out, new_out, sizeof(new_out));
	(void)resolve_slot_id(shm->in_devs, nin, req_in, new_in, sizeof(new_in));

	bool oc = false, ic = false;
	pthread_mutex_lock(&aud->st_mu);
	if (strcmp(aud->guest_out_dev, new_out) != 0) {
		snprintf(aud->guest_out_dev, sizeof(aud->guest_out_dev), "%s", new_out);
		/* Native macOS Sound Settings selection takes precedence over prior manual override. */
		if (new_out[0])
			aud->fixed_alsa_dev[0] = '\0';
		oc = true;
	}
	if (strcmp(aud->guest_in_dev, new_in) != 0) {
		snprintf(aud->guest_in_dev, sizeof(aud->guest_in_dev), "%s", new_in);
		ic = true;
	}
	pthread_mutex_unlock(&aud->st_mu);

	if (oc && new_out[0])
		xnud_log("audio", "CoreAudio selected output -> %s (slot=0x%x)", new_out, req_out);
	if (ic && new_in[0])
		xnud_log("audio", "CoreAudio selected input -> %s (slot=0x%x)", new_in, req_in);
	if (out_changed) *out_changed = oc;
	if (in_changed) *in_changed = ic;
}

static void *capture_thread(void *arg)
{
	struct cap_args *ca = arg;
	struct xnud_audio *aud = ca->aud;
	struct xnu_audio_shm_hdr *shm = ca->shm;
	struct audio_in ai;
	memset(&ai, 0, sizeof(ai));
	bool is_open = false;
	uint32_t seen_gen = __atomic_load_n(&aud->hotplug_gen, __ATOMIC_ACQUIRE);
	int16_t tmp[512 * XNU_AUDIO_CHANNELS];
	uint64_t next_retry_ms = 0;

	while (!__atomic_load_n(&aud->stop_flag, __ATOMIC_ACQUIRE)) {
		uint32_t cur_gen = __atomic_load_n(&aud->hotplug_gen, __ATOMIC_ACQUIRE);
		if (cur_gen != seen_gen) {
			seen_gen = cur_gen;
			drain_fd(aud->cap_wake[0]);
			if (is_open && !ai.use_pulse) {
				xnud_log("audio", "sound hotplug: reopening capture device");
				close_audio_in(&ai);
				is_open = false;
				set_active_name(aud, true, "");
				next_retry_ms = 0;
			}
		}

		uint32_t active = __atomic_load_n(&shm->cap_active, __ATOMIC_ACQUIRE);
		if (!active) {
			if (is_open) {
				close_audio_in(&ai);
				is_open = false;
				set_active_name(aud, true, "");
			}
			struct pollfd pfd = { .fd = aud->cap_wake[0], .events = POLLIN };
			if (poll(&pfd, 1, 50) > 0)
				drain_fd(aud->cap_wake[0]);
			continue;
		}
		if (!is_open) {
			uint64_t now = xnud_now_ms();
			if (now < next_retry_ms) {
				struct pollfd pfd = { .fd = aud->cap_wake[0], .events = POLLIN };
				if (poll(&pfd, 1, 50) > 0)
					drain_fd(aud->cap_wake[0]);
				continue;
			}
			char want_in[64];
			pthread_mutex_lock(&aud->st_mu);
			snprintf(want_in, sizeof(want_in), "%s",
				 aud->guest_in_dev[0] ? aud->guest_in_dev : aud->fixed_alsa_dev);
			pthread_mutex_unlock(&aud->st_mu);
			enum xnud_audio_backend eff_backend = aud->backend;
			if (want_in[0] && strcmp(want_in, "pulse") != 0)
				eff_backend = XNUD_AUDIO_ALSA;
			if (!open_audio_in(&ai, eff_backend,
					   strcmp(want_in, "pulse") == 0 ? "" : want_in)) {
				next_retry_ms = now + 5000ULL;
				struct pollfd pfd = { .fd = aud->cap_wake[0], .events = POLLIN };
				if (poll(&pfd, 1, 50) > 0)
					drain_fd(aud->cap_wake[0]);
				continue;
			}
			is_open = true;
			set_active_name(aud, true, ai.dev_name);
		}
		if (!read_audio_in(&ai, tmp, 512)) {
			close_audio_in(&ai);
			is_open = false;
			set_active_name(aud, true, "");
			next_retry_ms = xnud_now_ms() + 1000ULL;
			continue;
		}
		uint64_t wpos = __atomic_load_n(&shm->cap_write_pos, __ATOMIC_RELAXED);
		int16_t *ring = xnu_audio_cap_ring(shm);
		for (size_t i = 0; i < 512; i++) {
			uint32_t idx = (uint32_t)((wpos + i) & XNU_AUDIO_RING_MASK) * XNU_AUDIO_CHANNELS;
			ring[idx]     = tmp[i * 2];
			ring[idx + 1] = tmp[i * 2 + 1];
		}
		__atomic_store_n(&shm->cap_write_pos, wpos + 512, __ATOMIC_RELEASE);
	}
	if (is_open) {
		close_audio_in(&ai);
		set_active_name(aud, true, "");
	}
	return NULL;
}

static void *playback_thread(void *arg)
{
	struct xnud_audio *aud = arg;
	int fd = -1;
	struct xnu_audio_info info;
	memset(&info, 0, sizeof(info));
	struct xnu_audio_shm_hdr *shm = NULL;

	/* Wait asynchronously for FKI_SHM_AUDIO (/dev/fki-bus preferred, /dev/xnu-audio fallback). */
	while (!__atomic_load_n(&aud->stop_flag, __ATOMIC_ACQUIRE)) {
		if (aud->bus_path[0] && strcmp(aud->dev_path, "/dev/xnu-audio") == 0) {
			fd = open(aud->bus_path, O_RDWR | O_CLOEXEC);
			if (fd >= 0) {
				__u32 slot = FKI_BUS_SHM_AUDIO;
				struct fki_bus_uapi_shm_info sh;
				memset(&sh, 0, sizeof(sh));
				sh.slot = slot;
				if (ioctl(fd, FKI_BUS_BIND_SHM, &slot) == 0 &&
				    ioctl(fd, FKI_BUS_SHM_INFO, &sh) == 0 &&
				    (sh.flags & FKI_SHM_FLAG_ACTIVE) &&
				    sh.size >= XNU_AUDIO_SHM_SIZE) {
					void *p = mmap(NULL, (size_t)sh.size, PROT_READ | PROT_WRITE,
						       MAP_SHARED, fd, 0);
					if (p != MAP_FAILED) {
						info.size = sh.size;
						info.seq = sh.seq;
						info.flags = sh.flags;
						shm = p;
						break;
					}
				}
				close(fd);
				fd = -1;
			}
		}
		fd = open(aud->dev_path, O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			if (ioctl(fd, XNU_AUDIO_GET_INFO, &info) == 0 &&
			    (info.flags & XNU_AUDIO_FLAG_ACTIVE) &&
			    info.size >= XNU_AUDIO_SHM_SIZE) {
				void *p = mmap(NULL, (size_t)info.size, PROT_READ | PROT_WRITE,
					       MAP_SHARED, fd, 0);
				if (p != MAP_FAILED) {
					shm = p;
					break;
				}
			}
			close(fd);
			fd = -1;
		}
		struct pollfd pfd = { .fd = aud->play_wake[0], .events = POLLIN };
		if (poll(&pfd, 1, 100) > 0)
			drain_fd(aud->play_wake[0]);
	}

	if (!shm)
		return NULL;

	if (__atomic_load_n(&shm->magic, __ATOMIC_ACQUIRE) != XNU_AUDIO_SHM_MAGIC) {
		shm->version = XNU_AUDIO_SHM_VERSION;
		shm->sample_rate = XNU_AUDIO_SAMPLE_RATE;
		shm->channels = XNU_AUDIO_CHANNELS;
		shm->ring_frames = XNU_AUDIO_RING_FRAMES;
		shm->out_volume_q16 = 65536U;
		shm->in_volume_q16 = 65536U;
		__atomic_store_n(&shm->magic, XNU_AUDIO_SHM_MAGIC, __ATOMIC_RELEASE);
	}
	__atomic_store_n(&shm->host_ready, 1U, __ATOMIC_RELEASE);
	pthread_mutex_lock(&aud->st_mu);
	aud->shm_ready = true;
	pthread_mutex_unlock(&aud->st_mu);
	xnud_log("audio", "serving %s (%llu bytes)", aud->dev_path,
		 (unsigned long long)info.size);
	(void)publish_audio_catalog(aud, shm);

	pthread_t cap_tid;
	bool cap_started = false;
	struct cap_args cargs = { .aud = aud, .shm = shm };
	if (aud->enable_capture && pthread_create(&cap_tid, NULL, capture_thread, &cargs) == 0)
		cap_started = true;

	struct audio_out ao;
	memset(&ao, 0, sizeof(ao));
	bool out_open = false;
	uint64_t idle_since = 0;
	uint64_t next_retry_ms = 0;
	uint32_t seen_gen = __atomic_load_n(&aud->hotplug_gen, __ATOMIC_ACQUIRE);
	uint32_t seen_req_gen = __atomic_load_n(&shm->req_gen, __ATOMIC_ACQUIRE);
	if (seen_req_gen > 0)
		sync_guest_selection(aud, shm, NULL, NULL);
	int16_t tmp[1024 * XNU_AUDIO_CHANNELS];

	while (!__atomic_load_n(&aud->stop_flag, __ATOMIC_ACQUIRE)) {
		uint32_t cur_gen = __atomic_load_n(&aud->hotplug_gen, __ATOMIC_ACQUIRE);
		if (cur_gen != seen_gen) {
			seen_gen = cur_gen;
			drain_fd(aud->play_wake[0]);
			(void)publish_audio_catalog(aud, shm);
			if (out_open) {
				xnud_log("audio", "audio device change: reopening playback device");
				close_audio_out(&ao);
				out_open = false;
				set_active_name(aud, false, "");
				pthread_mutex_lock(&aud->st_mu);
				aud->hotplug_switches++;
				pthread_mutex_unlock(&aud->st_mu);
			}
			next_retry_ms = 0;
		}

		uint32_t cur_req_gen = __atomic_load_n(&shm->req_gen, __ATOMIC_ACQUIRE);
		if (cur_req_gen != seen_req_gen) {
			seen_req_gen = cur_req_gen;
			bool oc = false, ic = false;
			sync_guest_selection(aud, shm, &oc, &ic);
			if (oc && out_open) {
				close_audio_out(&ao);
				out_open = false;
				set_active_name(aud, false, "");
				pthread_mutex_lock(&aud->st_mu);
				aud->hotplug_switches++;
				pthread_mutex_unlock(&aud->st_mu);
				next_retry_ms = 0;
			}
			if (ic) {
				__atomic_add_fetch(&aud->hotplug_gen, 1U, __ATOMIC_ACQ_REL);
				seen_gen = __atomic_load_n(&aud->hotplug_gen, __ATOMIC_ACQUIRE);
				wake_fd(aud->cap_wake[1]);
			}
		}

		uint32_t active = __atomic_load_n(&shm->play_active, __ATOMIC_ACQUIRE);
		uint64_t wpos = __atomic_load_n(&shm->play_write_pos, __ATOMIC_ACQUIRE);
		uint64_t rpos = __atomic_load_n(&shm->play_read_pos, __ATOMIC_RELAXED);
		uint64_t avail = (wpos > rpos) ? (wpos - rpos) : 0;

		if (avail > XNU_AUDIO_RING_FRAMES) {
			rpos = wpos - 512;
			avail = 512;
		}

		if (avail > 0) {
			idle_since = 0;
			if (!out_open) {
				uint64_t now = xnud_now_ms();
				if (now >= next_retry_ms) {
					char want_dev[64];
					pthread_mutex_lock(&aud->st_mu);
					snprintf(want_dev, sizeof(want_dev), "%s",
						 aud->fixed_alsa_dev[0] ? aud->fixed_alsa_dev
									: aud->guest_out_dev);
					pthread_mutex_unlock(&aud->st_mu);
					enum xnud_audio_backend eff_backend = aud->backend;
					if (want_dev[0] && strcmp(want_dev, "pulse") != 0)
						eff_backend = XNUD_AUDIO_ALSA;
					if (open_audio_out(&ao, eff_backend,
							   strcmp(want_dev, "pulse") == 0 ? "" : want_dev)) {
						out_open = true;
						set_active_name(aud, false, ao.dev_name);
					} else {
						next_retry_ms = now + 3000ULL;
					}
				}
			}
			size_t chunk = (avail > 1024) ? 1024 : (size_t)avail;
			int16_t *ring = xnu_audio_play_ring(shm);
			for (size_t i = 0; i < chunk; i++) {
				uint32_t idx = (uint32_t)((rpos + i) & XNU_AUDIO_RING_MASK) * XNU_AUDIO_CHANNELS;
				tmp[i * 2]     = ring[idx];
				tmp[i * 2 + 1] = ring[idx + 1];
			}
			__atomic_store_n(&shm->play_read_pos, rpos + chunk, __ATOMIC_RELEASE);
			if (out_open && !write_audio_out(&ao, tmp, chunk)) {
				close_audio_out(&ao);
				out_open = false;
				set_active_name(aud, false, "");
				next_retry_ms = xnud_now_ms() + 1000ULL;
			}
			continue;
		}

		if (out_open && !active) {
			uint64_t now = xnud_now_ms();
			if (!idle_since) {
				idle_since = now;
			} else if (now - idle_since >= 1500ULL) {
				close_audio_out(&ao);
				out_open = false;
				set_active_name(aud, false, "");
				idle_since = 0;
			}
		}

		struct pollfd pfds[2] = {
			{ .fd = fd, .events = POLLIN },
			{ .fd = aud->play_wake[0], .events = POLLIN },
		};
		int pr = poll(pfds, 2, active ? 5 : 100);
		if (pr > 0) {
			if (pfds[1].revents & POLLIN)
				drain_fd(aud->play_wake[0]);
			if (pfds[0].revents & (POLLHUP | POLLERR)) {
				xnud_log("audio", "%s closed (guest halted)", aud->dev_path);
				break;
			}
		}
	}

	__atomic_store_n(&aud->stop_flag, 1, __ATOMIC_RELEASE);
	wake_fd(aud->cap_wake[1]);
	if (cap_started)
		pthread_join(cap_tid, NULL);
	if (out_open) {
		close_audio_out(&ao);
		set_active_name(aud, false, "");
	}
	__atomic_store_n(&shm->host_ready, 0U, __ATOMIC_RELEASE);
	pthread_mutex_lock(&aud->st_mu);
	aud->shm_ready = false;
	pthread_mutex_unlock(&aud->st_mu);
	munmap(shm, (size_t)info.size);
	close(fd);
	return NULL;
}

struct xnud_audio *xnud_audio_start(const struct xnud_config *cfg)
{
	if (!cfg || cfg->audio_backend == XNUD_AUDIO_OFF)
		return NULL;
	struct xnud_audio *aud = calloc(1, sizeof(*aud));
	if (!aud)
		return NULL;
	aud->play_wake[0] = aud->play_wake[1] = -1;
	aud->cap_wake[0] = aud->cap_wake[1] = -1;
	pthread_mutex_init(&aud->st_mu, NULL);
	snprintf(aud->bus_path, sizeof(aud->bus_path), "%s",
		 cfg->bus_dev_path ? cfg->bus_dev_path : FKI_BUS_DEV_PATH);
	snprintf(aud->dev_path, sizeof(aud->dev_path), "%s",
		 cfg->audio_dev_path ? cfg->audio_dev_path : "/dev/xnu-audio");
	aud->backend = cfg->audio_backend;
	if (cfg->alsa_dev)
		snprintf(aud->fixed_alsa_dev, sizeof(aud->fixed_alsa_dev), "%s", cfg->alsa_dev);
	aud->enable_capture = cfg->enable_capture;

#ifdef HAVE_PULSE
	if (aud->backend == XNUD_AUDIO_AUTO || aud->backend == XNUD_AUDIO_PULSE)
		discover_pulse_socket();
#endif

	if (pipe2(aud->play_wake, O_NONBLOCK | O_CLOEXEC) < 0 ||
	    pipe2(aud->cap_wake, O_NONBLOCK | O_CLOEXEC) < 0) {
		xnud_err("audio", "pipe2 failed: %s", strerror(errno));
		xnud_audio_stop(aud);
		return NULL;
	}
	if (pthread_create(&aud->play_tid, NULL, playback_thread, aud) != 0) {
		xnud_err("audio", "pthread_create failed: %s", strerror(errno));
		xnud_audio_stop(aud);
		return NULL;
	}
	aud->play_started = true;
	return aud;
}

void xnud_audio_stop(struct xnud_audio *aud)
{
	if (!aud)
		return;
	__atomic_store_n(&aud->stop_flag, 1, __ATOMIC_RELEASE);
	wake_fd(aud->play_wake[1]);
	wake_fd(aud->cap_wake[1]);
	if (aud->play_started) {
		pthread_join(aud->play_tid, NULL);
		aud->play_started = false;
	}
	if (aud->play_wake[0] >= 0) close(aud->play_wake[0]);
	if (aud->play_wake[1] >= 0) close(aud->play_wake[1]);
	if (aud->cap_wake[0] >= 0) close(aud->cap_wake[0]);
	if (aud->cap_wake[1] >= 0) close(aud->cap_wake[1]);
	pthread_mutex_destroy(&aud->st_mu);
	free(aud);
}

void xnud_audio_on_uevent(struct xnud_audio *aud, const struct xnud_uevent *ev)
{
	if (!aud || !ev)
		return;
	bool trigger = false;
	if (strcmp(ev->subsystem, "sound") == 0 &&
	    (strcmp(ev->action, "add") == 0 || strcmp(ev->action, "remove") == 0 ||
	     strcmp(ev->action, "change") == 0)) {
		if (!ev->devname[0] || strncmp(ev->devname, "snd/pcm", 7) == 0 ||
		    strncmp(ev->devname, "snd/controlC", 12) == 0)
			trigger = true;
	} else if (strcmp(ev->subsystem, "drm") == 0 && strcmp(ev->action, "change") == 0) {
		/* HDMI/DP monitor plug/unplug can add or drop HDMI audio sinks. */
		trigger = true;
	}
	if (!trigger)
		return;
	__atomic_add_fetch(&aud->hotplug_gen, 1U, __ATOMIC_ACQ_REL);
	wake_fd(aud->play_wake[1]);
	wake_fd(aud->cap_wake[1]);
}

void xnud_audio_format_status(const struct xnud_audio *aud, char *buf, size_t cap)
{
	if (!aud) {
		snprintf(buf, cap, "disabled");
		return;
	}
	struct xnud_audio *m = (struct xnud_audio *)aud;
	pthread_mutex_lock(&m->st_mu);
	const char *sel = m->fixed_alsa_dev[0] ? m->fixed_alsa_dev
			: (m->guest_out_dev[0] ? m->guest_out_dev : "auto");
	snprintf(buf, cap, "shm=%d out=%s in=%s sel=%s cat=%u/%u hotplug_switches=%llu",
		 m->shm_ready ? 1 : 0,
		 m->active_out_dev[0] ? m->active_out_dev : "idle",
		 m->active_in_dev[0] ? m->active_in_dev : "idle",
		 sel, m->catalog_outs, m->catalog_ins,
		 (unsigned long long)m->hotplug_switches);
	pthread_mutex_unlock(&m->st_mu);
}

static void trim_ws(char *s)
{
	size_t len = strlen(s);
	while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
			   s[len - 1] == ' ' || s[len - 1] == '\t'))
		s[--len] = '\0';
	size_t lead = 0;
	while (s[lead] == ' ' || s[lead] == '\t')
		lead++;
	if (lead > 0)
		memmove(s, s + lead, len - lead + 1);
}

static void read_card_id(const char *sys_sound_dir, int card_num, char *out, size_t cap)
{
	out[0] = '\0';
	char p[PATH_MAX];
	int n = snprintf(p, sizeof(p), "%s/card%d/id", sys_sound_dir, card_num);
	if (n <= 0 || (size_t)n >= sizeof(p))
		return;
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	ssize_t r = read(fd, out, cap - 1);
	close(fd);
	if (r > 0) {
		out[r] = '\0';
		trim_ws(out);
	}
}

int xnud_audio_list_outputs_from_paths(const char *proc_asound_pcm, const char *sys_sound_dir,
				       struct xnud_audio_device *out, size_t max_out)
{
	if (!proc_asound_pcm || !out || !max_out)
		return 0;
	FILE *fp = fopen(proc_asound_pcm, "r");
	if (!fp)
		return 0;

	size_t count = 0;
	char line[512];
	while (count < max_out && fgets(line, sizeof(line), fp)) {
		if (!strstr(line, "playback"))
			continue;
		unsigned int card = 0, dev = 0;
		char *colon = strchr(line, ':');
		if (!colon || sscanf(line, "%u-%u", &card, &dev) != 2)
			continue;
		char *p1 = colon + 1;
		char *p2 = strchr(p1, ':');
		char pcm_name[96];
		if (p2) {
			size_t n = (size_t)(p2 - p1);
			if (n >= sizeof(pcm_name))
				n = sizeof(pcm_name) - 1;
			memcpy(pcm_name, p1, n);
			pcm_name[n] = '\0';
		} else {
			snprintf(pcm_name, sizeof(pcm_name), "%s", p1);
		}
		trim_ws(pcm_name);

		bool is_usb = sys_sound_dir ? card_is_usb(sys_sound_dir, (int)card) : false;
		char cid[48] = { 0 };
		if (sys_sound_dir)
			read_card_id(sys_sound_dir, (int)card, cid, sizeof(cid));

		struct xnud_audio_device *d = &out[count++];
		memset(d, 0, sizeof(*d));
		snprintf(d->id, sizeof(d->id), "plughw:%u,%u", card, dev);
		if (cid[0] && pcm_name[0])
			snprintf(d->name, sizeof(d->name), "%s — %s%s",
				 cid, pcm_name, is_usb ? " (USB)" : "");
		else if (pcm_name[0])
			snprintf(d->name, sizeof(d->name), "%s%s",
				 pcm_name, is_usb ? " (USB)" : "");
		else
			snprintf(d->name, sizeof(d->name), "Card %u Device %u%s",
				 card, dev, is_usb ? " (USB)" : "");
		d->is_usb = is_usb;
	}
	fclose(fp);
	return (int)count;
}

int xnud_audio_list_outputs(const struct xnud_audio *aud, struct xnud_audio_device *out, size_t max_out)
{
	(void)aud;
	return xnud_audio_list_outputs_from_paths("/proc/asound/pcm", "/sys/class/sound", out, max_out);
}

void xnud_audio_get_state(const struct xnud_audio *aud, char *selected, size_t sel_cap,
			  char *active, size_t act_cap)
{
	if (selected && sel_cap)
		snprintf(selected, sel_cap, "auto");
	if (active && act_cap)
		snprintf(active, act_cap, "disabled");
	if (!aud)
		return;
	struct xnud_audio *m = (struct xnud_audio *)aud;
	pthread_mutex_lock(&m->st_mu);
	const char *sel = m->fixed_alsa_dev[0] ? m->fixed_alsa_dev
			: (m->guest_out_dev[0] ? m->guest_out_dev : "auto");
	if (selected && sel_cap)
		snprintf(selected, sel_cap, "%s", sel);
	if (active && act_cap)
		snprintf(active, act_cap, "%s", m->active_out_dev[0] ? m->active_out_dev : "idle");
	pthread_mutex_unlock(&m->st_mu);
}

int xnud_audio_set_output(struct xnud_audio *aud, const char *dev_id, char *errbuf, size_t errcap)
{
	if (!aud) {
		if (errbuf && errcap)
			snprintf(errbuf, errcap, "audio bridge disabled");
		return -ENODEV;
	}
	if (!dev_id || !dev_id[0] || strcmp(dev_id, "auto") == 0) {
		pthread_mutex_lock(&aud->st_mu);
		aud->fixed_alsa_dev[0] = '\0';
		pthread_mutex_unlock(&aud->st_mu);
		__atomic_add_fetch(&aud->hotplug_gen, 1U, __ATOMIC_ACQ_REL);
		wake_fd(aud->play_wake[1]);
		xnud_log("audio", "output switched -> auto");
		return 0;
	}
	unsigned int card = 0, dev = 0;
	char extra = 0;
	bool valid = (strcmp(dev_id, "default") == 0 || strcmp(dev_id, "pulse") == 0 ||
		      sscanf(dev_id, "plughw:%u,%u%c", &card, &dev, &extra) == 2 ||
		      sscanf(dev_id, "hw:%u,%u%c", &card, &dev, &extra) == 2);
	if (!valid || strlen(dev_id) >= sizeof(aud->fixed_alsa_dev)) {
		if (errbuf && errcap)
			snprintf(errbuf, errcap, "invalid audio device '%s'", dev_id);
		return -EINVAL;
	}
	pthread_mutex_lock(&aud->st_mu);
	snprintf(aud->fixed_alsa_dev, sizeof(aud->fixed_alsa_dev), "%s", dev_id);
	pthread_mutex_unlock(&aud->st_mu);
	__atomic_add_fetch(&aud->hotplug_gen, 1U, __ATOMIC_ACQ_REL);
	wake_fd(aud->play_wake[1]);
	xnud_log("audio", "output switched -> %s", dev_id);
	return 0;
}

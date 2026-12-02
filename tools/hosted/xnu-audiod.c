// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-audiod: Zero-copy Linux audio bridge daemon for hosted macOS (xnulinux).
 *
 * Maps /dev/xnu-audio read-write directly onto XNU's shared audio ring buffer
 * (fki-ko/fki_audio.c + kexts/XnuAudio + XnuAudio.driver CoreAudio HAL plugin)
 * and bridges 48 kHz stereo PCM playback and microphone capture to the host's
 * PipeWire/PulseAudio server (libpulse-simple) with automatic fallback to ALSA
 * (libasound) on bare-metal headless consoles.
 *
 * Build:
 *   cc -O2 -Wall -Wextra -Werror tools/hosted/xnu-audiod.c \
 *      -lpulse-simple -lpulse -lasound -pthread -o build/tools/xnu-audiod
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pulse/error.h>
#include <pulse/simple.h>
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

#include "xnu_audio_shm.h"

struct xnu_audio_info {
	uint64_t size;
	uint64_t seq;
	uint32_t flags;
	uint32_t reserved;
};

#define XNU_AUDIO_FLAG_ACTIVE	(1U << 0)
#define XNU_AUDIO_GET_INFO	_IOR('A', 1, struct xnu_audio_info)

enum backend_kind {
	BACKEND_AUTO = 0,
	BACKEND_PULSE,
	BACKEND_ALSA,
};

struct audio_out {
	bool use_pulse;
	pa_simple *pa;
	snd_pcm_t *alsa;
};

struct audio_in {
	bool use_pulse;
	pa_simple *pa;
	snd_pcm_t *alsa;
};

static volatile sig_atomic_t g_stop = 0;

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

/*
 * When launched as root via systemd-run, discover an active desktop user's
 * PipeWire/PulseAudio socket under /run/user/<uid>/pulse/native if PULSE_SERVER
 * is not already set.
 */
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
			fprintf(stderr, "xnu-audiod: discovered user PipeWire/Pulse socket %s\n", sock);
			break;
		}
	}
	closedir(dir);
}

static bool open_alsa_pcm(snd_pcm_t **out_pcm, snd_pcm_stream_t dir, const char *dev)
{
	static const char *const defaults[] = { "default", "plughw:0,0", "plughw:1,0", NULL };
	const char *cands[4];
	int nc = 0;

	if (dev && dev[0]) {
		cands[nc++] = dev;
	} else {
		for (int i = 0; defaults[i]; i++)
			cands[nc++] = defaults[i];
	}
	for (int i = 0; i < nc; i++) {
		snd_pcm_t *pcm = NULL;
		if (snd_pcm_open(&pcm, cands[i], dir, 0) < 0)
			continue;
		if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
				       XNU_AUDIO_CHANNELS, XNU_AUDIO_SAMPLE_RATE, 1, 30000) == 0) {
			*out_pcm = pcm;
			fprintf(stderr, "xnu-audiod: opened ALSA %s device '%s' (48kHz S16LE stereo)\n",
				dir == SND_PCM_STREAM_PLAYBACK ? "playback" : "capture", cands[i]);
			return true;
		}
		snd_pcm_close(pcm);
	}
	return false;
}

static bool open_audio_out(struct audio_out *ao, enum backend_kind kind, const char *alsa_dev)
{
	memset(ao, 0, sizeof(*ao));
	if (kind == BACKEND_AUTO || kind == BACKEND_PULSE) {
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
			fprintf(stderr, "xnu-audiod: opened PipeWire/PulseAudio playback (48kHz S16LE stereo)\n");
			return true;
		}
		if (kind == BACKEND_PULSE) {
			fprintf(stderr, "xnu-audiod: PulseAudio playback failed: %s\n", pa_strerror(pa_err));
			return false;
		}
	}
	if (kind == BACKEND_AUTO || kind == BACKEND_ALSA) {
		if (open_alsa_pcm(&ao->alsa, SND_PCM_STREAM_PLAYBACK, alsa_dev)) {
			ao->use_pulse = false;
			return true;
		}
	}
	return false;
}

static void close_audio_out(struct audio_out *ao)
{
	if (ao->pa) {
		pa_simple_drain(ao->pa, NULL);
		pa_simple_free(ao->pa);
		ao->pa = NULL;
	}
	if (ao->alsa) {
		snd_pcm_drain(ao->alsa);
		snd_pcm_close(ao->alsa);
		ao->alsa = NULL;
	}
}

static bool write_audio_out(struct audio_out *ao, const int16_t *pcm, size_t frames)
{
	if (ao->use_pulse && ao->pa) {
		int err = 0;
		if (pa_simple_write(ao->pa, pcm, frames * XNU_AUDIO_CHANNELS * sizeof(int16_t), &err) < 0)
			return false;
		return true;
	}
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

static bool open_audio_in(struct audio_in *ai, enum backend_kind kind, const char *alsa_dev)
{
	memset(ai, 0, sizeof(*ai));
	if (kind == BACKEND_AUTO || kind == BACKEND_PULSE) {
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
			fprintf(stderr, "xnu-audiod: opened PipeWire/PulseAudio capture (48kHz S16LE stereo)\n");
			return true;
		}
		if (kind == BACKEND_PULSE)
			return false;
	}
	if (kind == BACKEND_AUTO || kind == BACKEND_ALSA) {
		if (open_alsa_pcm(&ai->alsa, SND_PCM_STREAM_CAPTURE, alsa_dev)) {
			ai->use_pulse = false;
			return true;
		}
	}
	return false;
}

static void close_audio_in(struct audio_in *ai)
{
	if (ai->pa) {
		pa_simple_free(ai->pa);
		ai->pa = NULL;
	}
	if (ai->alsa) {
		snd_pcm_close(ai->alsa);
		ai->alsa = NULL;
	}
}

static bool read_audio_in(struct audio_in *ai, int16_t *pcm, size_t frames)
{
	if (ai->use_pulse && ai->pa) {
		int err = 0;
		return pa_simple_read(ai->pa, pcm, frames * XNU_AUDIO_CHANNELS * sizeof(int16_t), &err) >= 0;
	}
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

struct cap_ctx {
	struct xnu_audio_shm_hdr *shm;
	enum backend_kind kind;
	const char *alsa_dev;
};

static void *capture_thread(void *arg)
{
	struct cap_ctx *ctx = arg;
	struct xnu_audio_shm_hdr *shm = ctx->shm;
	struct audio_in ai = {0};
	bool is_open = false;
	int16_t tmp[512 * XNU_AUDIO_CHANNELS];
	uint64_t next_retry_ms = 0;

	while (!g_stop) {
		uint32_t active = __atomic_load_n(&shm->cap_active, __ATOMIC_ACQUIRE);
		if (!active) {
			if (is_open) {
				close_audio_in(&ai);
				is_open = false;
			}
			usleep(50000);
			continue;
		}
		if (!is_open) {
			uint64_t now = now_ms();
			if (now < next_retry_ms) {
				usleep(50000);
				continue;
			}
			if (!open_audio_in(&ai, ctx->kind, ctx->alsa_dev)) {
				next_retry_ms = now + 5000ULL;
				usleep(50000);
				continue;
			}
			is_open = true;
		}
		if (!read_audio_in(&ai, tmp, 512)) {
			close_audio_in(&ai);
			is_open = false;
			next_retry_ms = now_ms() + 2000ULL;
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
	if (is_open)
		close_audio_in(&ai);
	return NULL;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  --dev /dev/xnu-audio     FKI audio shared-memory device\n"
		"  --backend auto|pulse|alsa Audio output/capture backend (default: auto)\n"
		"  --alsa-dev NAME          ALSA PCM device name (default: auto)\n"
		"  --no-capture             Disable microphone capture thread\n"
		"  --wait SEC               Wait up to SEC seconds for /dev/xnu-audio (default: 30)\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *dev_path = "/dev/xnu-audio";
	enum backend_kind kind = BACKEND_AUTO;
	const char *alsa_dev = NULL;
	bool enable_capture = true;
	int wait_sec = 30;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--dev") == 0 && i + 1 < argc) {
			dev_path = argv[++i];
		} else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
			const char *b = argv[++i];
			if (strcmp(b, "auto") == 0) kind = BACKEND_AUTO;
			else if (strcmp(b, "pulse") == 0) kind = BACKEND_PULSE;
			else if (strcmp(b, "alsa") == 0) kind = BACKEND_ALSA;
			else { fprintf(stderr, "xnu-audiod: unknown backend '%s'\n", b); return 2; }
		} else if (strcmp(argv[i], "--alsa-dev") == 0 && i + 1 < argc) {
			alsa_dev = argv[++i];
		} else if (strcmp(argv[i], "--no-capture") == 0) {
			enable_capture = false;
		} else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
			wait_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			usage(argv[0]);
			return 2;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);

	discover_pulse_socket();

	int fd = -1;
	struct xnu_audio_info info = {0};
	struct xnu_audio_shm_hdr *shm = NULL;
	uint64_t deadline = now_ms() + (uint64_t)(wait_sec > 0 ? wait_sec : 0) * 1000ULL;

	while (!g_stop) {
		fd = open(dev_path, O_RDWR | O_CLOEXEC);
		if (fd >= 0) {
			if (ioctl(fd, XNU_AUDIO_GET_INFO, &info) == 0 &&
			    (info.flags & XNU_AUDIO_FLAG_ACTIVE) && info.size >= XNU_AUDIO_SHM_SIZE) {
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
		if (now_ms() >= deadline)
			break;
		usleep(100000);
	}

	if (!shm) {
		fprintf(stderr, "xnu-audiod: timed out waiting for %s\n", dev_path);
		return 1;
	}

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
	fprintf(stderr, "xnu-audiod: serving %s (%llu bytes)\n", dev_path,
		(unsigned long long)info.size);

	pthread_t cap_tid;
	bool cap_started = false;
	struct cap_ctx cctx = { .shm = shm, .kind = kind, .alsa_dev = alsa_dev };
	if (enable_capture && pthread_create(&cap_tid, NULL, capture_thread, &cctx) == 0)
		cap_started = true;

	struct audio_out ao = {0};
	bool out_open = false;
	uint64_t idle_since = 0;
	uint64_t next_retry_ms = 0;
	int16_t tmp[1024 * XNU_AUDIO_CHANNELS];

	while (!g_stop) {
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
				uint64_t now = now_ms();
				if (now >= next_retry_ms) {
					if (open_audio_out(&ao, kind, alsa_dev))
						out_open = true;
					else
						next_retry_ms = now + 3000ULL;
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
				next_retry_ms = now_ms() + 2000ULL;
			}
			continue;
		}

		if (out_open && !active) {
			uint64_t now = now_ms();
			if (!idle_since)
				idle_since = now;
			else if (now - idle_since >= 1500ULL) {
				close_audio_out(&ao);
				out_open = false;
				idle_since = 0;
			}
		}

		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, active ? 5 : 100);
		if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
			fprintf(stderr, "xnu-audiod: %s closed (guest halted)\n", dev_path);
			break;
		}
	}

	g_stop = 1;
	if (cap_started)
		pthread_join(cap_tid, NULL);
	if (out_open)
		close_audio_out(&ao);
	__atomic_store_n(&shm->host_ready, 0U, __ATOMIC_RELEASE);
	munmap(shm, (size_t)info.size);
	close(fd);
	return 0;
}

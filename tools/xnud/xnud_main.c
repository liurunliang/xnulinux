// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_main.c: Unified x86_64 host device proxy daemon for xnulinux.
 *
 * Single epoll event loop coordinating:
 *   - DRM/KMS fullscreen scanout + live display hotplug   (xnud_drm.c)
 *   - evdev HID input + multi-touch gestures + hotplug    (xnud_input.c)
 *   - Zero-copy ALSA/Pulse audio + card hotplug           (xnud_audio.c)
 *   - Safe USB external disk hotplug + Finder eject sync  (xnud_storage.c)
 *   - Non-blocking GPU hostcall relay + xm2v-server child (xnud_gpu.c)
 *   - Power supply / backlight / ACPI lid telemetry       (xnud_power.c)
 *   - NETLINK_KOBJECT_UEVENT monitor                      (xnud_udev.c)
 *   - Unix control socket (`xnud ctl status|attach|detach|disk-*`)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "xnud.h"

#define DEFAULT_CTL_SOCK    "/run/xnulinux-direct/xnud.sock"
#define DEFAULT_DMABUF_SOCK "/run/xnulinux-direct/xnud-dmabuf.sock"

static void on_sigusr2(int sig)
{
	/* Interrupts blocking read(/dev/xnu-hostcall) cleanly on shutdown. */
	(void)sig;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s [daemon options]\n"
		"  %s --probe [--card PATH] [--connector NAME] [--mode WxH[@HZ]]\n"
		"  %s ctl [--sock PATH] <status|attach|detach|screenshot PATH [UNIT]|disk-attach [--ro] PATH|disk-detach [SLOT]|disk-status>\n"
		"\nDaemon options:\n"
		"  --no-drm                   Disable DRM/KMS scanout (viewer or headless mode)\n"
		"  --early-black              Take DRM master and scan out black while waiting for /dev/xnu-fb\n"
		"  --tty PATH                 Console TTY for KD_GRAPHICS (default: stdin or /dev/tty0)\n"
		"  --card /dev/dri/cardN      DRM KMS card (default: auto-detect)\n"
		"  --connector NAME           DRM connector name (e.g. DP-1, HDMI-A-1, eDP-1)\n"
		"  --mode WxH[@HZ]            DRM mode override\n"
		"  --fb-dev PATH              Zero-copy FKI FB device (default: /dev/xnu-fb)\n"
		"  --fb-file PATH             Fallback raw FB file\n"
		"  --fb-width W               Fallback raw FB width\n"
		"  --fb-height H              Fallback raw FB height\n"
		"  --wait SEC                 Wait up to SEC seconds for /dev/xnu-fb (default: 30)\n"
		"  --input PATH               Host input device/file (default: /dev/xnu-input)\n"
		"  --relative-mouse           Raw relative mouse mode (toggle with Ctrl+Alt+M)\n"
		"  --no-natural-scroll        Invert 2-finger touchpad scrolling\n"
		"  --no-input                 Disable /dev/input/event* capture\n"
		"  --no-grab                  Read evdev without EVIOCGRAB\n"
		"  --audio-dev PATH           FKI audio SHM device (default: /dev/xnu-audio)\n"
		"  --audio-backend MODE       off|auto|alsa|pulse (default: alsa)\n"
		"  --alsa-dev NAME            Fixed ALSA PCM device (default: auto with USB hotplug)\n"
		"  --no-capture               Disable microphone capture\n"
		"  --gpu-mode MODE            off|local-vk|remote (default: off)\n"
		"  --gpu-server-bin PATH      Path to xm2v-server binary (local-vk)\n"
		"  --gpu-lib-dir PATH         Directory containing libxnu_m2v.so (local-vk)\n"
		"  --gpu-icd PATH             Vulkan ICD JSON path (local-vk)\n"
		"  --gpu-cache-dir PATH       Shader cache directory (local-vk)\n"
		"  --gpu-target TARGET        unix:PATH or HOST:PORT\n"
		"  --gpu-log PATH             Redirect xm2v-server output to PATH\n"
		"  --hostcall-dev PATH        FKI hostcall device (default: /dev/xnu-hostcall)\n"
		"  --bus-dev PATH             FKI-Bus unified device (default: /dev/fki-bus)\n"
		"  --extdisk-dev PATH         Legacy alias for --bus-dev\n"
		"  --rootfs PATH              macOS rootfs image/disk path (excluded from USB hotplug)\n"
		"  --no-auto-usb-disk         Disable automatic USB disk hotplug to XnuExtDisk\n"
		"  --ctl-sock PATH            Unix control socket (default: %s, 'none' to disable)\n"
		"  --dmabuf-sock PATH         Vulkan DMA-BUF SOCK_SEQPACKET socket (local-vk, 'none' to disable)\n"
		"  --hostctl-chan PATH        XnuChan host control channel (default: /dev/xnu-chan1, 'none' to disable)\n"
		"  --bt-chan PATH             XnuChan Bluetooth H4 channel (default: /dev/xnu-chan2, 'none' to disable)\n"
		"  --wifi-chan PATH           XnuChan Wi-Fi bridge channel (default: /dev/xnu-chan3, 'none' to disable)\n"
		"  --ready-file PATH          Atomically create PATH once GPU+DRM are initialized\n"
		"  --hotkey-pid PID           Suspend display & send SIGUSR1 to PID on escape hotkey\n"
		"  -v, --verbose              Verbose logging\n",
		prog, prog, prog, DEFAULT_CTL_SOCK);
}

static int run_ctl_client(int argc, char **argv)
{
	const char *sock_path = DEFAULT_CTL_SOCK;
	int argi = 2;

	while (argi < argc) {
		if (strcmp(argv[argi], "--sock") == 0 && argi + 1 < argc) {
			sock_path = argv[argi + 1];
			argi += 2;
		} else {
			break;
		}
	}
	if (argi >= argc) {
		usage(argv[0]);
		return 2;
	}

	char cmd[1024];
	size_t off = 0;
	for (int i = argi; i < argc; i++) {
		int n = snprintf(cmd + off, sizeof(cmd) - off, "%s%s",
				 (i > argi) ? " " : "", argv[i]);
		if (n < 0 || (size_t)n >= sizeof(cmd) - off - 2) {
			fprintf(stderr, "xnud ctl: command too long\n");
			return 2;
		}
		off += (size_t)n;
	}
	cmd[off++] = '\n';
	cmd[off] = '\0';

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (strlen(sock_path) >= sizeof(sa.sun_path)) {
		fprintf(stderr, "xnud ctl: socket path too long\n");
		close(fd);
		return 2;
	}
	strncpy(sa.sun_path, sock_path, sizeof(sa.sun_path) - 1);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		fprintf(stderr, "xnud ctl: cannot connect to %s: %s\n", sock_path, strerror(errno));
		close(fd);
		return 1;
	}
	if (write(fd, cmd, off) != (ssize_t)off) {
		fprintf(stderr, "xnud ctl: write failed: %s\n", strerror(errno));
		close(fd);
		return 1;
	}
	shutdown(fd, SHUT_WR);

	char resp[4096];
	size_t total = 0;
	while (total < sizeof(resp) - 1) {
		ssize_t r = read(fd, resp + total, sizeof(resp) - 1 - total);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			break;
		total += (size_t)r;
	}
	resp[total] = '\0';
	close(fd);

	if (total > 0)
		fputs(resp, stdout);
	return (strncmp(resp, "ERR ", 4) == 0) ? 1 : 0;
}

static int bind_ctl_socket(const char *path)
{
	if (!path || !path[0] || strcmp(path, "none") == 0)
		return -1;
	if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
		xnud_err("ctl", "socket path too long: %s", path);
		return -1;
	}
	unlink(path);
	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		xnud_err("ctl", "socket failed: %s", strerror(errno));
		return -1;
	}
	struct sockaddr_un sa;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, path, sizeof(sa.sun_path) - 1);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		xnud_err("ctl", "bind(%s) failed: %s", path, strerror(errno));
		close(fd);
		return -1;
	}
	(void)chmod(path, 0600);
	if (listen(fd, 8) < 0) {
		xnud_err("ctl", "listen(%s) failed: %s", path, strerror(errno));
		close(fd);
		unlink(path);
		return -1;
	}
	return fd;
}

static void write_ready_file(const char *path)
{
	if (!path || !path[0])
		return;
	char tmp[PATH_MAX];
	int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
	if (n <= 0 || (size_t)n >= sizeof(tmp))
		return;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	char buf[32];
	int blen = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	if (blen > 0) {
		ssize_t w = write(fd, buf, (size_t)blen);
		(void)w;
	}
	close(fd);
	if (rename(tmp, path) < 0)
		unlink(tmp);
}

static void arm_timer(int tfd, uint64_t interval_ms)
{
	struct itimerspec its;
	memset(&its, 0, sizeof(its));
	if (interval_ms > 0) {
		its.it_value.tv_sec = (time_t)(interval_ms / 1000ULL);
		its.it_value.tv_nsec = (long)((interval_ms % 1000ULL) * 1000000ULL);
		its.it_interval = its.it_value;
	}
	(void)timerfd_settime(tfd, 0, &its, NULL);
}

static void notify_guest_ready(struct xnud_power *power, struct xnud_storage *storage,
			       struct xnud_hostctl *hostctl, struct xnud_bt *bt,
			       struct xnud_wifi *wifi)
{
	xnud_power_push_bus(power);
	xnud_storage_initial_scan(storage);
	xnud_hostctl_notify_guest_ready(hostctl);
	xnud_bt_notify_guest_ready(bt);
	xnud_wifi_notify_guest_ready(wifi);
}

static uint64_t desired_timer_ms(const struct xnud_drm *drm, const struct xnud_input *input,
				 const struct xnud_gpu *gpu)
{
	if (input && xnud_input_has_pending_retries(input))
		return 50;
	if (drm && !xnud_drm_fb_ready(drm))
		return 100;
	if (drm && !xnud_drm_is_suspended(drm) && !xnud_drm_pipe_driven(drm))
		return xnud_drm_frame_interval_ms(drm);
	if (drm && xnud_drm_has_waiting_present(drm))
		return xnud_drm_frame_interval_ms(drm);
	if (drm && xnud_drm_needs_secondary_poll(drm))
		return 200;
	if (gpu && xnud_gpu_needs_timer(gpu))
		return 100;
	return 0; /* Zero idle wakeups once DisplayPipe is active and no periodic task is pending. */
}

static void handle_ctl_connection(int listen_fd, struct xnud_drm *drm, struct xnud_input *input,
				  struct xnud_audio *audio, struct xnud_gpu *gpu,
				  struct xnud_storage *storage, struct xnud_power *power,
				  struct xnud_hostctl *hostctl, struct xnud_bt *bt,
				  struct xnud_wifi *wifi)
{
	for (;;) {
		int cfd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (cfd < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
				break;
			break;
		}
		struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
		setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

		char req[1024];
		ssize_t n = read(cfd, req, sizeof(req) - 1);
		if (n <= 0) {
			close(cfd);
			continue;
		}
		req[n] = '\0';
		while (n > 0 && (req[n - 1] == '\n' || req[n - 1] == '\r'))
			req[--n] = '\0';

		char resp[3072];
		resp[0] = '\0';

		if (strcmp(req, "status") == 0) {
			char s_drm[640], s_in[256], s_aud[256], s_gpu[256], s_st[384], s_pw[256], s_hc[256], s_bt[256], s_wf[256];
			xnud_drm_format_status(drm, s_drm, sizeof(s_drm));
			xnud_input_format_status(input, s_in, sizeof(s_in));
			xnud_audio_format_status(audio, s_aud, sizeof(s_aud));
			xnud_gpu_format_status(gpu, s_gpu, sizeof(s_gpu));
			xnud_storage_format_status(storage, s_st, sizeof(s_st));
			xnud_power_format_status(power, s_pw, sizeof(s_pw));
			xnud_hostctl_format_status(hostctl, s_hc, sizeof(s_hc));
			xnud_bt_format_status(bt, s_bt, sizeof(s_bt));
			xnud_wifi_format_status(wifi, s_wf, sizeof(s_wf));
			snprintf(resp, sizeof(resp),
				 "pid=%d\n"
				 "drm: %s\n"
				 "input: %s\n"
				 "audio: %s\n"
				 "gpu: %s\n"
				 "storage: %s\n"
				 "power: %s\n"
				 "hostctl: %s\n"
				 "bt: %s\n"
				 "wifi: %s\n",
				 (int)getpid(), s_drm, s_in, s_aud, s_gpu, s_st, s_pw, s_hc, s_bt, s_wf);
		} else if (strcmp(req, "detach") == 0) {
			xnud_input_suspend(input);
			xnud_drm_suspend(drm);
			snprintf(resp, sizeof(resp), "OK detached\n");
		} else if (strcmp(req, "attach") == 0) {
			if (!drm) {
				snprintf(resp, sizeof(resp), "ERR DRM is disabled (--no-drm)\n");
			} else if (xnud_drm_resume(drm)) {
				xnud_input_resume(input);
				snprintf(resp, sizeof(resp), "OK attached\n");
			} else {
				snprintf(resp, sizeof(resp), "ERR failed to re-acquire DRM display\n");
			}
		} else if (strncmp(req, "screenshot ", 11) == 0) {
			const char *p = req + 11;
			while (*p == ' ')
				p++;
			char path[512];
			uint32_t unit = 0;
			const char *sp = strchr(p, ' ');
			if (sp) {
				size_t plen = (size_t)(sp - p);
				if (plen >= sizeof(path))
					plen = sizeof(path) - 1;
				memcpy(path, p, plen);
				path[plen] = '\0';
				while (*sp == ' ')
					sp++;
				if (*sp)
					unit = (uint32_t)strtoul(sp, NULL, 0);
			} else {
				snprintf(path, sizeof(path), "%.511s", p);
			}
			char ebuf[256];
			if (xnud_drm_screenshot_ppm(drm, unit, path, ebuf, sizeof(ebuf)) == 0)
				snprintf(resp, sizeof(resp), "OK screenshot unit=%u %s\n", unit, path);
			else
				snprintf(resp, sizeof(resp), "ERR %s\n", ebuf);
		} else if (strcmp(req, "disk-status") == 0) {
			char s_st[512];
			xnud_storage_format_status(storage, s_st, sizeof(s_st));
			snprintf(resp, sizeof(resp), "%s\n", s_st);
		} else if (strcmp(req, "disk-detach") == 0 || strncmp(req, "disk-detach ", 12) == 0) {
			int slot = -1;
			if (req[11] == ' ') {
				const char *sp = req + 12;
				while (*sp == ' ')
					sp++;
				if (*sp)
					slot = atoi(sp);
			}
			char ebuf[256];
			if (xnud_storage_detach_manual(storage, slot, ebuf, sizeof(ebuf)) == 0) {
				if (slot >= 0)
					snprintf(resp, sizeof(resp), "OK detached slot=%d\n", slot);
				else
					snprintf(resp, sizeof(resp), "OK detached\n");
			} else {
				snprintf(resp, sizeof(resp), "ERR %s\n", ebuf);
			}
		} else if (strncmp(req, "disk-attach ", 12) == 0) {
			const char *p = req + 12;
			bool ro = false;
			if (strncmp(p, "--ro ", 5) == 0) {
				ro = true;
				p += 5;
			}
			while (*p == ' ')
				p++;
			uint32_t slot = 0;
			char ebuf[256];
			if (xnud_storage_attach_manual(storage, p, ro, &slot, ebuf, sizeof(ebuf)) == 0)
				snprintf(resp, sizeof(resp), "OK attached slot=%u %s%s\n",
					 slot, p, ro ? " (ro)" : "");
			else
				snprintf(resp, sizeof(resp), "ERR %s\n", ebuf);
		} else {
			snprintf(resp, sizeof(resp), "ERR unknown command '%s'\n", req);
		}

		ssize_t w = write(cfd, resp, strlen(resp));
		(void)w;
		close(cfd);
	}
}

int main(int argc, char **argv)
{
	if (argc >= 2 && strcmp(argv[1], "ctl") == 0)
		return run_ctl_client(argc, argv);

	struct xnud_config cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.enable_input = true;
	cfg.grab_input = true;
	cfg.natural_scroll = true;
	cfg.enable_capture = true;
	cfg.auto_usb_disk = true;
	cfg.wait_sec = 30;
	cfg.fb_dev_path = "/dev/xnu-fb";
	cfg.audio_dev_path = "/dev/xnu-audio";
	cfg.audio_backend = XNUD_AUDIO_ALSA;
	cfg.gpu_mode = XNUD_GPU_OFF;
	cfg.hostcall_dev = "/dev/xnu-hostcall";
	cfg.bus_dev_path = FKI_BUS_DEV_PATH;
	cfg.extdisk_dev = FKI_BUS_DEV_PATH;
	cfg.ctl_sock_path = DEFAULT_CTL_SOCK;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--probe") == 0) {
			cfg.do_probe = true;
		} else if (strcmp(argv[i], "--no-drm") == 0) {
			cfg.no_drm = true;
		} else if (strcmp(argv[i], "--early-black") == 0) {
			cfg.early_black = true;
		} else if (strcmp(argv[i], "--tty") == 0 && i + 1 < argc) {
			cfg.tty_path = argv[++i];
		} else if (strcmp(argv[i], "--card") == 0 && i + 1 < argc) {
			cfg.want_card = argv[++i];
		} else if (strcmp(argv[i], "--connector") == 0 && i + 1 < argc) {
			cfg.want_conn = argv[++i];
		} else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			cfg.want_mode = argv[++i];
		} else if (strcmp(argv[i], "--fb-dev") == 0 && i + 1 < argc) {
			cfg.fb_dev_path = argv[++i];
		} else if (strcmp(argv[i], "--fb-file") == 0 && i + 1 < argc) {
			cfg.fb_file_path = argv[++i];
		} else if (strcmp(argv[i], "--fb-width") == 0 && i + 1 < argc) {
			cfg.raw_w = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--fb-height") == 0 && i + 1 < argc) {
			cfg.raw_h = (uint32_t)strtoul(argv[++i], NULL, 0);
		} else if (strcmp(argv[i], "--wait") == 0 && i + 1 < argc) {
			cfg.wait_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
			cfg.input_path = argv[++i];
		} else if (strcmp(argv[i], "--relative-mouse") == 0) {
			cfg.rel_mouse = true;
		} else if (strcmp(argv[i], "--no-natural-scroll") == 0) {
			cfg.natural_scroll = false;
		} else if (strcmp(argv[i], "--no-input") == 0) {
			cfg.enable_input = false;
		} else if (strcmp(argv[i], "--no-grab") == 0) {
			cfg.grab_input = false;
		} else if (strcmp(argv[i], "--audio-dev") == 0 && i + 1 < argc) {
			cfg.audio_dev_path = argv[++i];
		} else if (strcmp(argv[i], "--audio-backend") == 0 && i + 1 < argc) {
			const char *b = argv[++i];
			if (strcmp(b, "off") == 0) cfg.audio_backend = XNUD_AUDIO_OFF;
			else if (strcmp(b, "auto") == 0) cfg.audio_backend = XNUD_AUDIO_AUTO;
			else if (strcmp(b, "alsa") == 0) cfg.audio_backend = XNUD_AUDIO_ALSA;
			else if (strcmp(b, "pulse") == 0) cfg.audio_backend = XNUD_AUDIO_PULSE;
			else { xnud_err("main", "unknown --audio-backend '%s'", b); return 2; }
		} else if (strcmp(argv[i], "--alsa-dev") == 0 && i + 1 < argc) {
			cfg.alsa_dev = argv[++i];
		} else if (strcmp(argv[i], "--no-capture") == 0) {
			cfg.enable_capture = false;
		} else if (strcmp(argv[i], "--gpu-mode") == 0 && i + 1 < argc) {
			const char *m = argv[++i];
			if (strcmp(m, "off") == 0) cfg.gpu_mode = XNUD_GPU_OFF;
			else if (strcmp(m, "local-vk") == 0) cfg.gpu_mode = XNUD_GPU_LOCAL_VK;
			else if (strcmp(m, "remote") == 0) cfg.gpu_mode = XNUD_GPU_REMOTE;
			else { xnud_err("main", "unknown --gpu-mode '%s'", m); return 2; }
		} else if (strcmp(argv[i], "--gpu-server-bin") == 0 && i + 1 < argc) {
			cfg.gpu_server_bin = argv[++i];
		} else if (strcmp(argv[i], "--gpu-lib-dir") == 0 && i + 1 < argc) {
			cfg.gpu_lib_dir = argv[++i];
		} else if (strcmp(argv[i], "--gpu-icd") == 0 && i + 1 < argc) {
			cfg.gpu_icd = argv[++i];
		} else if (strcmp(argv[i], "--gpu-cache-dir") == 0 && i + 1 < argc) {
			cfg.gpu_cache_dir = argv[++i];
		} else if (strcmp(argv[i], "--gpu-target") == 0 && i + 1 < argc) {
			cfg.gpu_target = argv[++i];
		} else if (strcmp(argv[i], "--gpu-log") == 0 && i + 1 < argc) {
			cfg.gpu_log_path = argv[++i];
		} else if (strcmp(argv[i], "--hostcall-dev") == 0 && i + 1 < argc) {
			cfg.hostcall_dev = argv[++i];
		} else if ((strcmp(argv[i], "--bus-dev") == 0 || strcmp(argv[i], "--extdisk-dev") == 0) &&
			   i + 1 < argc) {
			cfg.bus_dev_path = argv[++i];
			cfg.extdisk_dev = cfg.bus_dev_path;
		} else if (strcmp(argv[i], "--rootfs") == 0 && i + 1 < argc) {
			cfg.rootfs_path = argv[++i];
		} else if (strcmp(argv[i], "--no-auto-usb-disk") == 0) {
			cfg.auto_usb_disk = false;
		} else if (strcmp(argv[i], "--ctl-sock") == 0 && i + 1 < argc) {
			cfg.ctl_sock_path = argv[++i];
		} else if (strcmp(argv[i], "--dmabuf-sock") == 0 && i + 1 < argc) {
			cfg.dmabuf_sock_path = argv[++i];
		} else if (strcmp(argv[i], "--hostctl-chan") == 0 && i + 1 < argc) {
			cfg.hostctl_chan_path = argv[++i];
		} else if (strcmp(argv[i], "--bt-chan") == 0 && i + 1 < argc) {
			cfg.bt_chan_path = argv[++i];
		} else if (strcmp(argv[i], "--wifi-chan") == 0 && i + 1 < argc) {
			cfg.wifi_chan_path = argv[++i];
		} else if (strcmp(argv[i], "--ready-file") == 0 && i + 1 < argc) {
			cfg.ready_file_path = argv[++i];
		} else if (strcmp(argv[i], "--hotkey-pid") == 0 && i + 1 < argc) {
			cfg.hotkey_pid = (pid_t)strtol(argv[++i], NULL, 10);
		} else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
			cfg.verbose = true;
		} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
			usage(argv[0]);
			return 0;
		} else {
			xnud_err("main", "unknown option '%s'", argv[i]);
			usage(argv[0]);
			return 2;
		}
	}

	if (cfg.do_probe)
		return xnud_drm_run_probe(cfg.want_card, cfg.want_conn, cfg.want_mode);

	if (!cfg.no_drm && !cfg.dmabuf_sock_path && cfg.gpu_mode == XNUD_GPU_LOCAL_VK)
		cfg.dmabuf_sock_path = DEFAULT_DMABUF_SOCK;

	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa2;
	memset(&sa2, 0, sizeof(sa2));
	sa2.sa_handler = on_sigusr2;
	sigaction(SIGUSR2, &sa2, NULL);

	sigset_t sigmask;
	sigemptyset(&sigmask);
	sigaddset(&sigmask, SIGINT);
	sigaddset(&sigmask, SIGTERM);
	sigaddset(&sigmask, SIGHUP);
	sigaddset(&sigmask, SIGCHLD);
	sigaddset(&sigmask, SIGUSR1);
	if (sigprocmask(SIG_BLOCK, &sigmask, NULL) < 0) {
		xnud_err("main", "sigprocmask failed: %s", strerror(errno));
		return 1;
	}

	int exit_code = 0;
	int epfd = -1, sigfd = -1, tfd = -1, nl_fd = -1, ctl_fd = -1, bus_fd = -1;
	struct xnud_gpu *gpu = NULL;
	struct xnud_input *input = NULL;
	struct xnud_drm *drm = NULL;
	struct xnud_audio *audio = NULL;
	struct xnud_storage *storage = NULL;
	struct xnud_power *power = NULL;
	struct xnud_hostctl *hostctl = NULL;
	struct xnud_bt *bt = NULL;
	struct xnud_wifi *wifi = NULL;

	epfd = epoll_create1(EPOLL_CLOEXEC);
	sigfd = signalfd(-1, &sigmask, SFD_NONBLOCK | SFD_CLOEXEC);
	tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
	if (epfd < 0 || sigfd < 0 || tfd < 0) {
		xnud_err("main", "failed to create epoll/signalfd/timerfd: %s", strerror(errno));
		exit_code = 1;
		goto cleanup;
	}
	(void)xnud_ep_add(epfd, sigfd, EPOLLIN, XNUD_EP_SIGNAL);
	(void)xnud_ep_add(epfd, tfd, EPOLLIN, XNUD_EP_TIMER);

	nl_fd = xnud_udev_open();
	if (nl_fd >= 0)
		(void)xnud_ep_add(epfd, nl_fd, EPOLLIN, XNUD_EP_UDEV);

	/* Start GPU bridge + supervised xm2v-server before claiming DRM so startup errors stay visible. */
	if (cfg.gpu_mode != XNUD_GPU_OFF) {
		gpu = xnud_gpu_start(&cfg);
		if (!gpu) {
			exit_code = 1;
			goto cleanup;
		}
	}

	if (cfg.enable_input) {
		input = xnud_input_create(epfd, 1920, 1080, cfg.grab_input,
					  cfg.rel_mouse, cfg.natural_scroll);
		if (!input) {
			exit_code = 1;
			goto cleanup;
		}
	}

	if (!cfg.no_drm) {
		drm = xnud_drm_create(epfd, &cfg, input);
		if (!drm) {
			exit_code = 1;
			goto cleanup;
		}
		if (input) {
			xnud_input_set_screen_size(input, xnud_drm_width(drm), xnud_drm_height(drm));
			if (cfg.early_black) {
				xnud_input_open_sink(input, cfg.input_path);
				xnud_input_scan(input);
			}
		}
	} else if (input) {
		xnud_input_open_sink(input, cfg.input_path);
		xnud_input_scan(input);
	}

	audio = xnud_audio_start(&cfg);
	storage = xnud_storage_create(&cfg);
	power = xnud_power_create(&cfg);
	bt = xnud_bt_start(&cfg);
	wifi = xnud_wifi_start(&cfg);
	hostctl = xnud_hostctl_start(&cfg, audio, storage, power, wifi);
	if (xnud_hostctl_action_fd(hostctl) >= 0)
		(void)xnud_ep_add(epfd, xnud_hostctl_action_fd(hostctl), EPOLLIN, XNUD_EP_HOSTCTL);

	bus_fd = open(cfg.bus_dev_path, O_RDWR | O_CLOEXEC);
	if (bus_fd >= 0) {
		struct fki_bus_uapi_info binfo;
		memset(&binfo, 0, sizeof(binfo));
		(void)ioctl(bus_fd, FKI_BUS_GET_INFO, &binfo);
		(void)xnud_ep_add(epfd, bus_fd, EPOLLIN, XNUD_EP_BUS);
	}

	ctl_fd = bind_ctl_socket(cfg.ctl_sock_path);
	if (ctl_fd >= 0)
		(void)xnud_ep_add(epfd, ctl_fd, EPOLLIN, XNUD_EP_CTL);

	write_ready_file(cfg.ready_file_path);

	bool stop = false;
	bool fb_was_ready = false;

	if (cfg.no_drm) {
		fb_was_ready = true;
		notify_guest_ready(power, storage, hostctl, bt, wifi);
	} else {
		int fbr = xnud_drm_try_open_fb(drm, xnud_now_ms());
		if (fbr < 0) {
			exit_code = 1;
			goto cleanup;
		} else if (fbr == 1) {
			fb_was_ready = true;
			if (input) {
				xnud_input_open_sink(input, cfg.input_path);
				if (!cfg.early_black)
					xnud_input_scan(input);
			}
			notify_guest_ready(power, storage, hostctl, bt, wifi);
		}
	}

	uint64_t cur_timer_ms = (uint64_t)-1;
	while (!stop) {
		uint64_t want_ms = desired_timer_ms(drm, input, gpu);
		if (want_ms != cur_timer_ms) {
			arm_timer(tfd, want_ms);
			cur_timer_ms = want_ms;
		}

		struct epoll_event evs[32];
		int n = epoll_wait(epfd, evs, 32, -1);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			xnud_err("main", "epoll_wait failed: %s", strerror(errno));
			exit_code = 1;
			break;
		}

		for (int i = 0; i < n && !stop; i++) {
			enum xnud_ep_tag tag = xnud_ep_tag_of(evs[i].data.u64);
			int fd = xnud_ep_fd_of(evs[i].data.u64);

			switch (tag) {
			case XNUD_EP_SIGNAL: {
				struct signalfd_siginfo si;
				while (read(sigfd, &si, sizeof(si)) == (ssize_t)sizeof(si)) {
					if (si.ssi_signo == SIGINT || si.ssi_signo == SIGTERM ||
					    si.ssi_signo == SIGHUP) {
						stop = true;
					} else if (si.ssi_signo == SIGCHLD) {
						xnud_gpu_on_sigchld(gpu);
					} else if (si.ssi_signo == SIGUSR1) {
						/* Supervisor requests display re-attach after rescue menu [A]. */
						if (drm && xnud_drm_is_suspended(drm)) {
							if (xnud_drm_resume(drm))
								xnud_input_resume(input);
						}
					}
				}
				break;
			}
			case XNUD_EP_UDEV: {
				struct xnud_uevent uev;
				while (xnud_udev_read(nl_fd, &uev) > 0) {
					xnud_drm_on_uevent(drm, &uev);
					xnud_input_on_uevent(input, &uev);
					xnud_audio_on_uevent(audio, &uev);
					xnud_storage_on_uevent(storage, &uev);
					xnud_power_on_uevent(power, &uev);
					xnud_bt_on_uevent(bt, &uev);
					xnud_wifi_on_uevent(wifi, &uev);
				}
				break;
			}
			case XNUD_EP_DRM:
				xnud_drm_on_drm_fd(drm);
				break;
			case XNUD_EP_FB:
				if (xnud_drm_on_fb_fd(drm, fd, evs[i].events))
					stop = true;
				break;
			case XNUD_EP_DMABUF_LISTEN:
				xnud_drm_on_dmabuf_listen(drm);
				break;
			case XNUD_EP_DMABUF_CONN:
				xnud_drm_on_dmabuf_conn(drm, fd, evs[i].events);
				break;
			case XNUD_EP_FENCE:
				xnud_drm_on_fence_fd(drm, fd);
				break;
			case XNUD_EP_EVDEV:
				if (xnud_input_on_fd(input, fd)) {
					if (cfg.hotkey_pid > 0) {
						/* Suspend DRM + evdev while keeping GPU/audio/storage live. */
						xnud_input_suspend(input);
						xnud_drm_suspend(drm);
						(void)kill(cfg.hotkey_pid, SIGUSR1);
					} else {
						exit_code = XNUD_EXIT_HOTKEY;
						stop = true;
					}
				}
				break;
			case XNUD_EP_CTL:
				handle_ctl_connection(ctl_fd, drm, input, audio, gpu, storage, power, hostctl, bt, wifi);
				break;
			case XNUD_EP_HOSTCTL: {
				enum xnud_hostctl_action act = xnud_hostctl_take_action(hostctl);
				if (act == XNUD_HOSTCTL_ACT_RESCUE_CONSOLE && cfg.hotkey_pid > 0) {
					xnud_input_suspend(input);
					xnud_drm_suspend(drm);
					(void)kill(cfg.hotkey_pid, SIGUSR1);
				}
				break;
			}
			case XNUD_EP_BUS: {
				struct fki_bus_uapi_info binfo;
				memset(&binfo, 0, sizeof(binfo));
				if (ioctl(bus_fd, FKI_BUS_GET_INFO, &binfo) == 0) {
					if (binfo.host_events & FKI_BUS_HOST_EV_BACKLIGHT)
						xnud_power_on_bus_event(power);
					if (binfo.host_events & FKI_BUS_HOST_EV_EXTDISK)
						xnud_storage_on_bus_event(storage);
					if (binfo.host_events & FKI_BUS_HOST_EV_DISPLAY)
						xnud_drm_on_bus_event(drm);
					if (binfo.host_events & FKI_BUS_HOST_EV_TELEM)
						xnud_power_push_telemetry(power);
				}
				break;
			}
			case XNUD_EP_TIMER: {
				uint64_t exp = 0;
				while (read(tfd, &exp, sizeof(exp)) > 0)
					;
				uint64_t now = xnud_now_ms();
				if (drm && !fb_was_ready) {
					int r = xnud_drm_try_open_fb(drm, now);
					if (r < 0) {
						exit_code = 1;
						stop = true;
						break;
					} else if (r == 1) {
						fb_was_ready = true;
						if (input) {
							xnud_input_open_sink(input, cfg.input_path);
							if (!cfg.early_black)
								xnud_input_scan(input);
						}
						notify_guest_ready(power, storage, hostctl, bt, wifi);
					}
				} else if (drm) {
					if (xnud_drm_on_tick(drm, now)) {
						stop = true;
						break;
					}
				}
				xnud_input_on_timer(input);
				xnud_gpu_on_timer(gpu, now);
				break;
			}
			}
		}
	}

cleanup:
	if (cfg.ready_file_path && cfg.ready_file_path[0])
		unlink(cfg.ready_file_path);
	if (ctl_fd >= 0) {
		close(ctl_fd);
		if (cfg.ctl_sock_path && cfg.ctl_sock_path[0] && strcmp(cfg.ctl_sock_path, "none") != 0)
			unlink(cfg.ctl_sock_path);
	}
	if (bus_fd >= 0)
		close(bus_fd);
	xnud_hostctl_stop(hostctl);
	xnud_wifi_stop(wifi);
	xnud_bt_stop(bt);
	xnud_audio_stop(audio);
	xnud_gpu_stop(gpu);
	xnud_storage_destroy(storage);
	xnud_power_destroy(power);
	xnud_input_destroy(input);
	xnud_drm_destroy(drm);
	if (nl_fd >= 0) close(nl_fd);
	if (tfd >= 0) close(tfd);
	if (sigfd >= 0) close(sigfd);
	if (epfd >= 0) close(epfd);
	return exit_code;
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud.h: Shared types, configuration, epoll helpers, and module interfaces
 * for xnud (xnulinux unified x86_64 host device proxy daemon).
 */
#ifndef XNUD_H
#define XNUD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/types.h>

#define XNUD_EXIT_HOTKEY 42

enum xnud_ep_tag {
	XNUD_EP_SIGNAL        = 1,
	XNUD_EP_UDEV          = 2,
	XNUD_EP_DRM           = 3,
	XNUD_EP_FB            = 4,
	XNUD_EP_CTL           = 5,
	XNUD_EP_TIMER         = 6,
	XNUD_EP_EVDEV         = 7,
	XNUD_EP_BUS           = 8,
	XNUD_EP_DMABUF_LISTEN = 9,
	XNUD_EP_DMABUF_CONN   = 10,
	XNUD_EP_HOSTCTL       = 11,
	XNUD_EP_FENCE         = 12,
};

enum xnud_audio_backend {
	XNUD_AUDIO_OFF = 0,
	XNUD_AUDIO_AUTO,
	XNUD_AUDIO_ALSA,
	XNUD_AUDIO_PULSE,
};

enum xnud_gpu_mode {
	XNUD_GPU_OFF = 0,
	XNUD_GPU_LOCAL_VK,
	XNUD_GPU_REMOTE,
};

struct xnud_uevent {
	char action[32];
	char subsystem[32];
	char devtype[32];
	char devname[128];
	char devpath[256];
	bool hotplug;
};

struct xnud_config {
	bool do_probe;
	bool no_drm;
	bool early_black;
	bool enable_input;
	bool grab_input;
	bool rel_mouse;
	bool natural_scroll;
	bool enable_capture;
	bool auto_usb_disk;
	bool verbose;

	int wait_sec;
	pid_t hotkey_pid;

	const char *tty_path;
	const char *want_card;
	const char *want_conn;
	const char *want_mode;
	const char *fb_dev_path;
	const char *fb_file_path;
	uint32_t raw_w;
	uint32_t raw_h;

	const char *input_path;
	const char *audio_dev_path;
	enum xnud_audio_backend audio_backend;
	const char *alsa_dev;

	enum xnud_gpu_mode gpu_mode;
	const char *gpu_server_bin;
	const char *gpu_lib_dir;
	const char *gpu_icd;
	const char *gpu_cache_dir;
	const char *gpu_target;     /* "unix:/path" or "host:port" */
	const char *gpu_log_path;
	const char *hostcall_dev;

	const char *bus_dev_path;
	const char *extdisk_dev;
	const char *rootfs_path;

	const char *ctl_sock_path;
	const char *dmabuf_sock_path;
	const char *hostctl_chan_path;
	const char *bt_chan_path;
	const char *wifi_chan_path;
	const char *ready_file_path;
};

/* Common utilities (implemented in xnud_udev.c for reuse by unit tests) */
uint64_t xnud_now_ms(void);
void xnud_log(const char *subsys, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void xnud_err(const char *subsys, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static inline uint64_t xnud_ep_data(enum xnud_ep_tag tag, int fd)
{
	return ((uint64_t)tag << 32) | (uint32_t)fd;
}

static inline enum xnud_ep_tag xnud_ep_tag_of(uint64_t data)
{
	return (enum xnud_ep_tag)(data >> 32);
}

static inline int xnud_ep_fd_of(uint64_t data)
{
	return (int)(data & 0xffffffffU);
}

static inline int xnud_ep_add(int epfd, int fd, uint32_t events, enum xnud_ep_tag tag)
{
	struct epoll_event ev;
	ev.events = events;
	ev.data.u64 = xnud_ep_data(tag, fd);
	return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
}

static inline int xnud_ep_del(int epfd, int fd)
{
	return epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
}

/* ---- xnud_udev.c ---- */
int xnud_udev_open(void);
bool xnud_uevent_parse(const char *buf, size_t len, struct xnud_uevent *ev);
int xnud_udev_read(int nl_fd, struct xnud_uevent *ev);

/* ---- xnud_input.c ---- */
struct xnud_input;

struct xnud_input *xnud_input_create(int epfd, uint32_t scr_w, uint32_t scr_h,
				     bool grab, bool rel_mouse, bool natural_scroll);
void xnud_input_destroy(struct xnud_input *in);
void xnud_input_open_sink(struct xnud_input *in, const char *input_path);
void xnud_input_set_screen_size(struct xnud_input *in, uint32_t w, uint32_t h);
void xnud_input_set_multi_display(struct xnud_input *in, bool multi);
void xnud_input_scan(struct xnud_input *in);
void xnud_input_suspend(struct xnud_input *in);
void xnud_input_resume(struct xnud_input *in);
void xnud_input_on_uevent(struct xnud_input *in, const struct xnud_uevent *ev);
void xnud_input_on_timer(struct xnud_input *in);
bool xnud_input_has_pending_retries(const struct xnud_input *in);
/* Returns true if the escape hotkey (Ctrl+Alt+F12 / Backspace) was pressed. */
bool xnud_input_on_fd(struct xnud_input *in, int fd);
void xnud_input_format_status(const struct xnud_input *in, char *buf, size_t cap);

/* ---- xnud_drm.c ---- */
struct xnud_drm;

int xnud_drm_run_probe(const char *want_card, const char *want_conn, const char *want_mode);
struct xnud_drm *xnud_drm_create(int epfd, const struct xnud_config *cfg,
				 struct xnud_input *input);
void xnud_drm_destroy(struct xnud_drm *drm);
uint32_t xnud_drm_width(const struct xnud_drm *drm);
uint32_t xnud_drm_height(const struct xnud_drm *drm);
bool xnud_drm_fb_ready(const struct xnud_drm *drm);
bool xnud_drm_pipe_driven(const struct xnud_drm *drm);
bool xnud_drm_needs_secondary_poll(const struct xnud_drm *drm);
bool xnud_drm_has_waiting_present(const struct xnud_drm *drm);
bool xnud_drm_is_suspended(const struct xnud_drm *drm);
uint64_t xnud_drm_frame_interval_ms(const struct xnud_drm *drm);
/* Returns: 0 = ok/waiting, 1 = fb just became ready, -1 = timed out */
int xnud_drm_try_open_fb(struct xnud_drm *drm, uint64_t now);
void xnud_drm_on_drm_fd(struct xnud_drm *drm);
/* Returns true if primary /dev/xnu-fb closed (guest halted). */
bool xnud_drm_on_fb_fd(struct xnud_drm *drm, int fd, uint32_t events);
void xnud_drm_on_dmabuf_listen(struct xnud_drm *drm);
void xnud_drm_on_dmabuf_conn(struct xnud_drm *drm, int fd, uint32_t events);
void xnud_drm_on_fence_fd(struct xnud_drm *drm, int fd);
void xnud_drm_on_bus_event(struct xnud_drm *drm);
void xnud_drm_push_displays(struct xnud_drm *drm);
/* Returns true if guest FB deactivated while presenting. */
bool xnud_drm_on_tick(struct xnud_drm *drm, uint64_t now);
void xnud_drm_on_uevent(struct xnud_drm *drm, const struct xnud_uevent *ev);
void xnud_drm_suspend(struct xnud_drm *drm);
bool xnud_drm_resume(struct xnud_drm *drm);
int xnud_drm_screenshot_ppm(struct xnud_drm *drm, uint32_t unit, const char *path,
			    char *errbuf, size_t errcap);
void xnud_drm_format_status(const struct xnud_drm *drm, char *buf, size_t cap);

/* Pure helpers (tested directly by test_xnud.c). */
struct xnu_cursor_unit_hdr;
int xnud_drm_connector_priority(uint32_t conn_type);
bool xnud_drm_dmabuf_can_reap(uint32_t fb_id, const uint32_t *active_fbs,
			      const uint32_t *pending_fbs, size_t n_outputs);
bool xnud_drm_read_cursor_hdr(const void *shm_base, size_t shm_size, uint32_t unit,
			      uint32_t out_w, uint32_t out_h,
			      struct xnu_cursor_unit_hdr *out_hdr,
			      int *out_x, int *out_y);
void xnud_drm_blend_cursor_row(uint8_t *rgb_row, uint32_t row_w, int32_t dst_y,
			       const uint32_t *cursor_argb, uint32_t cur_w, uint32_t cur_h,
			       int32_t cur_x, int32_t cur_y);
bool xnud_drm_dmabuf_note_failure(uint32_t *consec_fails, bool *disabled, uint32_t limit);
void xnud_drm_dmabuf_reset(uint32_t *consec_fails, bool *disabled);

enum xnud_present_action {
	XNUD_PRES_WAIT           = 0,
	XNUD_PRES_COMMIT         = 1,
	XNUD_PRES_REGRESSION     = 2,
	XNUD_PRES_UNMATCHED_DROP = 3,
};

enum xnud_present_action xnud_present_decide(uint64_t want_seq, bool force_modeset,
					     bool has_exact, bool has_any_ready,
					     uint64_t max_ready_seq,
					     uint64_t wait_since_ms, uint64_t now_ms,
					     uint64_t max_wait_ms);

/* ---- xnud_audio.c ---- */
struct xnud_audio;

struct xnud_audio_device {
	char id[64];
	char name[128];
	bool is_usb;
};

struct xnu_audio_dev_entry;

struct xnud_audio *xnud_audio_start(const struct xnud_config *cfg);
void xnud_audio_stop(struct xnud_audio *aud);
void xnud_audio_on_uevent(struct xnud_audio *aud, const struct xnud_uevent *ev);
void xnud_audio_format_status(const struct xnud_audio *aud, char *buf, size_t cap);
int xnud_audio_list_outputs_from_paths(const char *proc_asound_pcm, const char *sys_sound_dir,
				       struct xnud_audio_device *out, size_t max_out);
int xnud_audio_list_outputs(const struct xnud_audio *aud, struct xnud_audio_device *out, size_t max_out);
void xnud_audio_build_catalog_from_paths(const char *proc_asound_pcm, const char *sys_sound_dir,
					 enum xnud_audio_backend backend, const char *fixed_dev,
					 struct xnu_audio_dev_entry *out_devs, size_t max_out,
					 struct xnu_audio_dev_entry *in_devs, size_t max_in,
					 uint32_t *out_count, uint32_t *in_count);
void xnud_audio_get_state(const struct xnud_audio *aud, char *selected, size_t sel_cap,
			  char *active, size_t act_cap);
int xnud_audio_set_output(struct xnud_audio *aud, const char *dev_id, char *errbuf, size_t errcap);
/* Testable ALSA card selector (returns true if a device string was written to out). */
bool xnud_audio_select_alsa_from_paths(const char *sys_sound_dir, const char *dev_snd_dir,
				       bool capture, char *out, size_t out_cap);

/* ---- xnud_storage.c ---- */
struct xnud_storage;

struct xnud_disk_info {
	uint32_t slot;
	uint64_t size_mb;
	bool readonly;
	char path[256];
	char vendor[16];
	char model[32];
};

struct xnud_storage *xnud_storage_create(const struct xnud_config *cfg);
void xnud_storage_destroy(struct xnud_storage *st);
void xnud_storage_initial_scan(struct xnud_storage *st);
void xnud_storage_on_uevent(struct xnud_storage *st, const struct xnud_uevent *ev);
void xnud_storage_on_bus_event(struct xnud_storage *st);
int xnud_storage_attach_manual(struct xnud_storage *st, const char *path, bool ro,
			       uint32_t *slot_out, char *errbuf, size_t errcap);
int xnud_storage_detach_manual(struct xnud_storage *st, int slot, char *errbuf, size_t errcap);
int xnud_storage_list_attached(struct xnud_storage *st, struct xnud_disk_info *out, size_t max_out);
void xnud_storage_format_status(struct xnud_storage *st, char *buf, size_t cap);
/* Testable USB block safety filter & sysfs vendor/model probe. */
bool xnud_storage_is_safe_usb_disk_paths(const char *devname, const char *sys_block_dir,
					 const char *proc_mounts, const char *proc_swaps,
					 dev_t excl_root, dev_t excl_boot, dev_t excl_rootfs);
void xnud_storage_probe_name_paths(const char *sys_block_dir, const char *devname,
				   char *vendor, size_t vcap, char *model, size_t mcap);

/* ---- xnud_gpu.c ---- */
struct xnud_gpu;

struct xnud_gpu *xnud_gpu_start(const struct xnud_config *cfg);
void xnud_gpu_stop(struct xnud_gpu *gpu);
void xnud_gpu_on_sigchld(struct xnud_gpu *gpu);
void xnud_gpu_on_timer(struct xnud_gpu *gpu, uint64_t now);
bool xnud_gpu_needs_timer(const struct xnud_gpu *gpu);
void xnud_gpu_format_status(const struct xnud_gpu *gpu, char *buf, size_t cap);

/* Testable async TX/RX relay primitives (used by test_xnud.c). */
struct xnud_relay;
struct xnud_relay *xnud_relay_create(void (*ready)(void *ctx, uint32_t cid), void *ctx);
void xnud_relay_destroy(struct xnud_relay *r);
int xnud_relay_add_client(struct xnud_relay *r, int fd);
int xnud_relay_send(struct xnud_relay *r, uint32_t cid, const uint8_t *p, size_t len);
int xnud_relay_send_arm(struct xnud_relay *r, uint32_t cid, const uint8_t *p, size_t len, bool arm_rx);
int xnud_relay_recv(struct xnud_relay *r, uint32_t cid, uint8_t *buf, size_t max, size_t *out_len);
int xnud_relay_close_client(struct xnud_relay *r, uint32_t cid);
size_t xnud_relay_client_qlen(struct xnud_relay *r, uint32_t cid);

/* Testable memfd/hostcall SHM mapping table for zero-copy Metal buffers. */
struct xnudrm_range;
struct xnud_pin_ops {
	int (*pin_and_xlate)(void *ctx, void *va, size_t size,
			     struct xnudrm_range **out_ranges, uint32_t *out_nranges);
	void (*unpin)(void *ctx, void *va, size_t size);
};
struct xnud_shm_table;
struct xnud_shm_table *xnud_shm_table_create(const struct xnud_pin_ops *ops, void *ops_ctx);
void xnud_shm_table_destroy(struct xnud_shm_table *t);
/* Returns 1 if message processed (or EAGAIN), 0 if connection closed/fatal. */
int xnud_shm_on_seqpacket(struct xnud_shm_table *t, int conn_fd);
void xnud_shm_on_disconnect(struct xnud_shm_table *t, int conn_fd);
int xnud_shm_handle_map(struct xnud_shm_table *t, uint32_t cid, uint64_t handle,
			uint64_t *out_size, const struct xnudrm_range **out_ranges,
			uint32_t *out_nranges);
int xnud_shm_handle_unmap(struct xnud_shm_table *t, uint32_t cid, uint64_t handle);
void xnud_shm_handle_close_cid(struct xnud_shm_table *t, uint32_t cid);

/* ---- xnud_power.c ---- */
struct xnud_power;

struct xnud_power_snapshot {
	bool ac_online;
	bool has_battery;
	int bat_capacity;
	bool charging;
	bool lid_closed;
	char bat_status[32];
};

struct fki_bus_uapi_telemetry;

struct xnud_power *xnud_power_create(const struct xnud_config *cfg);
void xnud_power_destroy(struct xnud_power *pw);
void xnud_power_push_bus(struct xnud_power *pw);
void xnud_power_push_telemetry(struct xnud_power *pw);
void xnud_power_scan_telemetry_path(const char *sys_hwmon_dir,
				    struct fki_bus_uapi_telemetry *out);
void xnud_power_on_uevent(struct xnud_power *pw, const struct xnud_uevent *ev);
void xnud_power_on_bus_event(struct xnud_power *pw);
void xnud_power_get_snapshot(const struct xnud_power *pw, struct xnud_power_snapshot *out);
void xnud_power_format_status(const struct xnud_power *pw, char *buf, size_t cap);
void xnud_power_scan_paths(struct xnud_power *pw, const char *ps_dir,
			   const char *bl_dir, const char *lid_dir);
bool xnud_power_apply_backlight_req_path(struct xnud_power *pw, const char *bl_dir,
					 uint32_t val, uint32_t max_scale);

/* ---- xnud_hostctl.c ---- */
struct xnud_hostctl;
struct xnud_wifi;

enum xnud_hostctl_action {
	XNUD_HOSTCTL_ACT_NONE           = 0,
	XNUD_HOSTCTL_ACT_RESCUE_CONSOLE = 1,
};

struct xnud_wifi_net {
	char ssid[128];
	char security[48];
	int signal;
	bool connected;
	bool saved;
};

struct xnud_telemetry {
	int cpu_pct;        /* 0..100, or -1 if unknown */
	double load1;
	uint64_t mem_used_mb;
	uint64_t mem_total_mb;
	int cpu_temp_mc;    /* millidegrees C, or -1 */
	int gpu_temp_mc;    /* millidegrees C, or -1 */
	int fan_rpm;        /* RPM, or -1 */
	uint64_t uptime_s;
};

struct xnud_hostctl *xnud_hostctl_start(const struct xnud_config *cfg,
					struct xnud_audio *audio,
					struct xnud_storage *storage,
					struct xnud_power *power,
					struct xnud_wifi *wifi);
void xnud_hostctl_stop(struct xnud_hostctl *hc);
void xnud_hostctl_notify_guest_ready(struct xnud_hostctl *hc);
int xnud_hostctl_action_fd(const struct xnud_hostctl *hc);
enum xnud_hostctl_action xnud_hostctl_take_action(struct xnud_hostctl *hc);
void xnud_hostctl_format_status(const struct xnud_hostctl *hc, char *buf, size_t cap);

/* Pure/testable helpers for test_xnud.c */
size_t xnud_hostctl_parse_nmcli_wifi(const char *text, struct xnud_wifi_net *out, size_t max_out);
size_t xnud_hostctl_parse_iwctl_wifi(const char *text, struct xnud_wifi_net *out, size_t max_out);
void xnud_hostctl_collect_telemetry_paths(const char *proc_loadavg, const char *proc_meminfo,
					  const char *proc_uptime, const char *sys_hwmon_dir,
					  struct xnud_telemetry *out);
void xnud_hostctl_handle_line(struct xnud_hostctl *hc, const char *req_line,
			      char *resp_buf, size_t resp_cap);

/* ---- xnud_bt.c ---- */
struct xnud_bt;

struct xnud_bt_h4_parser {
	uint8_t *buf;
	size_t cap;
	size_t len;
	size_t expected;
};

typedef void (*xnud_bt_h4_cb)(const uint8_t *pkt, size_t len, void *ctx);

struct xnud_bt *xnud_bt_start(const struct xnud_config *cfg);
void xnud_bt_stop(struct xnud_bt *bt);
void xnud_bt_on_uevent(struct xnud_bt *bt, const struct xnud_uevent *ev);
void xnud_bt_notify_guest_ready(struct xnud_bt *bt);
void xnud_bt_format_status(const struct xnud_bt *bt, char *buf, size_t cap);

/* Linux HCI_CHANNEL_USER enforces sk->mtu = 1028 (1B H4 + 4B ACL/ISO hdr + 1023B payload). */
#define XNUD_BT_USER_MAX_FRAME    1028U
#define XNUD_BT_USER_MAX_PAYLOAD  1023U
#define XNUD_BT_MAX_TRACKED_CONNS 64U

struct xnud_bt_conn_tracker {
	uint16_t handles[XNUD_BT_MAX_TRACKED_CONNS];
	size_t count;
};

/* Pure/testable H4 helpers for test_xnud.c */
void xnud_bt_h4_init(struct xnud_bt_h4_parser *p, uint8_t *buf, size_t cap);
void xnud_bt_h4_reset(struct xnud_bt_h4_parser *p);
size_t xnud_bt_h4_feed(struct xnud_bt_h4_parser *p, const uint8_t *data, size_t len,
		       xnud_bt_h4_cb cb, void *ctx);
int xnud_bt_find_hci_dev_path(const char *sys_bt_dir);
bool xnud_bt_synth_vsc_reply(uint16_t hw_manufacturer, const uint8_t *cmd, size_t cmd_len,
			     uint8_t *reply, size_t *reply_len);
bool xnud_bt_cmd_uses_random_own_addr(const uint8_t *pkt, size_t len);
bool xnud_bt_filter_controller_evt(uint16_t hw_manufacturer, uint8_t *pkt, size_t len);
void xnud_bt_tracker_init(struct xnud_bt_conn_tracker *t);
void xnud_bt_tracker_on_guest_cmd(struct xnud_bt_conn_tracker *t, const uint8_t *pkt, size_t len);
void xnud_bt_tracker_on_host_evt(struct xnud_bt_conn_tracker *t, const uint8_t *pkt, size_t len);
size_t xnud_bt_tracker_build_teardown(const struct xnud_bt_conn_tracker *t, uint8_t *out, size_t cap);

/* ---- xnud_wifi.c ---- */
struct xnud_wifi;

struct xnud_wifi_ap {
	char ssid[33];
	uint8_t bssid[6];
	uint16_t channel;
	int16_t rssi;
	uint16_t rate_mbps;
	uint8_t sec_flags;
	bool connected;
};

struct xnud_wifi_frame_parser {
	uint8_t *buf;
	size_t cap;
	size_t len;
};

typedef void (*xnud_wifi_frame_cb)(uint16_t type, const uint8_t *payload, uint16_t len, void *ctx);

struct xnud_wifi *xnud_wifi_start(const struct xnud_config *cfg);
void xnud_wifi_stop(struct xnud_wifi *wf);
void xnud_wifi_on_uevent(struct xnud_wifi *wf, const struct xnud_uevent *ev);
void xnud_wifi_notify_guest_ready(struct xnud_wifi *wf);
void xnud_wifi_notify_link_change(struct xnud_wifi *wf);
void xnud_wifi_format_status(const struct xnud_wifi *wf, char *buf, size_t cap);

/* Pure/testable Wi-Fi helpers for test_xnud.c */
void xnud_wifi_frame_init(struct xnud_wifi_frame_parser *p, uint8_t *buf, size_t cap);
void xnud_wifi_frame_reset(struct xnud_wifi_frame_parser *p);
size_t xnud_wifi_frame_feed(struct xnud_wifi_frame_parser *p, const uint8_t *data, size_t len,
			    xnud_wifi_frame_cb cb, void *ctx);
int xnud_wifi_signal_to_rssi(int signal_pct);
void xnud_wifi_encode_pmk_hex(const uint8_t pmk[32], char hex_out[65]);
size_t xnud_wifi_parse_nmcli_scan(const char *text, struct xnud_wifi_ap *out, size_t max_out);
bool xnud_wifi_find_dev_path(const char *sys_net_dir, char *dev_out, size_t dev_cap, uint8_t mac_out[6]);
bool xnud_wifi_has_active_carrier_path(const char *sys_net_dir, char *active_dev, size_t dev_cap);
bool xnud_wifi_rfkill_unblocked_path(const char *sys_rfkill_dir);
bool xnud_wifi_parse_nmcli_dev_status(const char *text,
				      char *active_dev, size_t dev_cap,
				      char *active_conn, size_t conn_cap,
				      char active_wifi_devs[][64], size_t *active_wifi_count,
				      size_t max_devs, size_t *total_wifi_devs);

#endif /* XNUD_H */

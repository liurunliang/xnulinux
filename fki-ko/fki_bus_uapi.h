/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Userspace ioctl ABI for /dev/fki-bus (FKI v6 unified device bus).
 * Shared between fki-ko/ and Linux host tools (tools/xnud/, tools/hosted/).
 * Never included by APSL code (xnu-ko/, kexts/).
 */
#ifndef _FKI_BUS_UAPI_H
#define _FKI_BUS_UAPI_H

#include <linux/types.h>
#ifdef __KERNEL__
#include <linux/ioctl.h>
#else
#include <sys/ioctl.h>
#endif

#define FKI_BUS_UAPI_VERSION     1U
#define FKI_BUS_DEV_PATH         "/dev/fki-bus"
#define FKI_BUS_PATH_MAX         512U
#define FKI_BUS_AUTO_SLOT        0xffffffffU
#define FKI_BUS_UAPI_MAX_DEVS    32U
#define FKI_BUS_UAPI_EXTDISKS    8U
#define FKI_BUS_UAPI_SHM_SLOTS   8U
#define FKI_BUS_UAPI_DISPLAYS    4U

/* Host-side wakeup bits reported by FKI_BUS_GET_INFO / poll(/dev/fki-bus). */
#define FKI_BUS_HOST_EV_BACKLIGHT (1U << 0)
#define FKI_BUS_HOST_EV_EXTDISK   (1U << 1)
#define FKI_BUS_HOST_EV_DISPLAY   (1U << 2)
#define FKI_BUS_HOST_EV_TELEM     (1U << 3)

/* SHM slot flags. */
#define FKI_SHM_FLAG_ACTIVE       (1U << 0)
#define FKI_SHM_FLAG_NOTIFIED     (1U << 1)

/* Slot IDs (match enum fki_shm_slot in fki.h). */
#define FKI_BUS_SHM_FB            0U
#define FKI_BUS_SHM_FB0           0U
#define FKI_BUS_SHM_AUDIO         1U
#define FKI_BUS_SHM_CLIP          2U
#define FKI_BUS_SHM_FB1           3U
#define FKI_BUS_SHM_FB2           4U
#define FKI_BUS_SHM_FB3           5U
#define FKI_BUS_SHM_CURSOR        6U
#define FKI_BUS_SHM_FB_UNIT(u)    ((u) == 0U ? FKI_BUS_SHM_FB0 : (FKI_BUS_SHM_FB1 + ((u) - 1U)))

/* Display flags (match FKI_DISPLAY_FLAG_* in fki.h). */
#define FKI_BUS_DISPLAY_FLAG_BUILTIN (1U << 0)
#define FKI_BUS_DISPLAY_FLAG_HIDPI   (1U << 1)
#define FKI_BUS_DISPLAY_FLAG_DMABUF  (1U << 2)

struct fki_bus_uapi_info {
	__u32 version;
	__u32 fki_version;
	__u32 max_devs;
	__u32 max_shm_slots;
	__u32 max_extdisks;
	__u32 max_chans;
	__u32 table_gen;
	__u32 host_events;
	__u64 host_ev_seq;
};

struct fki_bus_uapi_dev {
	__u32 type;
	__u32 unit;
	__u32 flags;
	__u32 generation;
	__u32 shm_slot;
	__u32 chan;
	__u64 arg0;
	__u64 arg1;
};

struct fki_bus_uapi_dev_list {
	__u32 generation;
	__u32 count;
	struct fki_bus_uapi_dev devs[FKI_BUS_UAPI_MAX_DEVS];
};

struct fki_bus_uapi_power {
	__u32 ac_online;
	__u32 battery_present;
	__u32 charging;
	__u32 charged;
	__u32 capacity_pct;
	__u32 current_mah;
	__u32 max_mah;
	__u32 voltage_mv;
	__s32 amperage_ma;
	__u32 cycle_count;
	__s32 time_remaining_min;
	__u32 adapter_watts;
	__u32 lid_closed;
	__u32 reserved;
};

struct fki_bus_uapi_backlight {
	__u32 present;
	__u32 current_val;
	__u32 max_val;
	__u32 reserved;
};

struct fki_bus_uapi_backlight_req {
	__u32 pending;
	__u32 val;
	__u32 max_scale;
	__u32 reserved;
};

struct fki_bus_uapi_extdisk_attach {
	__u32 slot;      /* in: 0..7 or FKI_BUS_AUTO_SLOT; out: assigned slot */
	__u32 readonly;
	__u32 generation; /* out */
	__u32 reserved;
	__u64 size;      /* out */
	char path[FKI_BUS_PATH_MAX];
	char vendor[16]; /* optional host-probed vendor string */
	char model[32];  /* optional host-probed product/model string */
};

struct fki_bus_uapi_extdisk_status {
	__u32 slot;      /* in: 0..7 */
	__u32 present;   /* out */
	__u32 readonly;  /* out */
	__u32 generation;/* out */
	__u32 ejected;   /* out: 1 if last detach was guest Finder Eject */
	__u32 reserved;
	__u64 size;      /* out */
	char path[FKI_BUS_PATH_MAX];
	char vendor[16]; /* out */
	char model[32];  /* out */
};

struct fki_bus_uapi_shm_info {
	__u32 slot;      /* in (or ignored when fd is bound via FKI_BUS_BIND_SHM) */
	__u32 flags;     /* out: FKI_SHM_FLAG_ACTIVE | FKI_SHM_FLAG_NOTIFIED */
	__u64 size;      /* out */
	__u64 seq;       /* out */
	__u64 meta0;     /* out: FB = (w<<32)|h */
	__u64 meta1;     /* out: FB = (stride<<32)|(scale<<16)|hz */
	__u64 init_meta0;/* out: initial meta0 at register (FB native w|h) */
};

struct fki_bus_uapi_input {
	__u64 events_ptr; /* pointer to array of 8-byte {u16 type, u16 code, s32 value} */
	__u32 count;      /* number of 8-byte records */
	__u32 written;    /* out: records accepted */
};

struct fki_bus_uapi_display {
	__u32 unit;       /* 0..3 */
	__u32 connected;  /* 0/1 */
	__u32 width;
	__u32 height;
	__u32 refresh_hz;
	__u32 mm_width;
	__u32 mm_height;
	__u32 flags;      /* FKI_BUS_DISPLAY_FLAG_* */
	__u32 generation; /* out (ignored on set) */
	__u32 flip_seq;   /* out: incremented on each DRM page-flip completion */
};

struct fki_bus_uapi_dmabuf_state {
	__u32 surface_id; /* 0 with present=0 clears entire table */
	__u32 present;    /* 1 = ready in DRM, 0 = unregistered */
	__u32 width;
	__u32 height;
};

struct fki_bus_uapi_display_present {
	__u32 pending_mask;                  /* bitmask of units 0..3 with new present */
	__u32 reserved;
	__u32 surf_id[FKI_BUS_UAPI_DISPLAYS];
	__u32 width[FKI_BUS_UAPI_DISPLAYS];
	__u32 height[FKI_BUS_UAPI_DISPLAYS];
	__u64 seq[FKI_BUS_UAPI_DISPLAYS]; /* guest per-surface write_seq (0 if untracked / no GPU write) */
};

#define FKI_BUS_TELEM_VALID_CPU_TEMP (1U << 0)
#define FKI_BUS_TELEM_VALID_GPU_TEMP (1U << 1)
#define FKI_BUS_TELEM_VALID_AMB_TEMP (1U << 2)
#define FKI_BUS_TELEM_VALID_FAN0     (1U << 3)
#define FKI_BUS_TELEM_VALID_FAN1     (1U << 4)

struct fki_bus_uapi_telemetry {
	__u32 valid_mask;
	__s32 cpu_temp_mc;
	__s32 gpu_temp_mc;
	__s32 amb_temp_mc;
	__u32 fan_count;
	__u32 fan0_rpm;
	__u32 fan0_min_rpm;
	__u32 fan0_max_rpm;
	__u32 fan1_rpm;
	__u32 generation;
};

#define FKI_BUS_UAPI_GPU_CLIENTS     1024

#define FKI_BUS_GET_INFO             _IOR('B', 1, struct fki_bus_uapi_info)
#define FKI_BUS_DEV_LIST             _IOWR('B', 2, struct fki_bus_uapi_dev_list)
#define FKI_BUS_DEV_SET              _IOW('B', 3, struct fki_bus_uapi_dev)
#define FKI_BUS_POWER_SET            _IOW('B', 4, struct fki_bus_uapi_power)
#define FKI_BUS_BACKLIGHT_SET        _IOW('B', 5, struct fki_bus_uapi_backlight)
#define FKI_BUS_BACKLIGHT_TAKE_REQ   _IOR('B', 6, struct fki_bus_uapi_backlight_req)
#define FKI_BUS_EXTDISK_ATTACH       _IOWR('B', 7, struct fki_bus_uapi_extdisk_attach)
#define FKI_BUS_EXTDISK_DETACH       _IOW('B', 8, __u32)
#define FKI_BUS_EXTDISK_STATUS       _IOWR('B', 9, struct fki_bus_uapi_extdisk_status)
#define FKI_BUS_SHM_INFO             _IOWR('B', 10, struct fki_bus_uapi_shm_info)
#define FKI_BUS_BIND_SHM             _IOW('B', 11, __u32)
#define FKI_BUS_INPUT_WRITE          _IOWR('B', 12, struct fki_bus_uapi_input)
#define FKI_BUS_DISPLAY_SET          _IOW('B', 13, struct fki_bus_uapi_display)
#define FKI_BUS_DMABUF_STATE         _IOW('B', 14, struct fki_bus_uapi_dmabuf_state)
#define FKI_BUS_DISPLAY_TAKE_PRESENT _IOR('B', 15, struct fki_bus_uapi_display_present)
#define FKI_BUS_AUDIO_NOTIFY         _IO('B', 16)
#define FKI_BUS_TELEM_SET            _IOW('B', 17, struct fki_bus_uapi_telemetry)
#define FKI_BUS_DISPLAY_FLIP_DONE    _IOW('B', 18, __u32)
#define FKI_BUS_GPU_READY            _IOW('B', 19, __u32) /* host: GPU bridge client id has bytes for the guest; raises FKI_EVENT_GPU */

#endif /* _FKI_BUS_UAPI_H */

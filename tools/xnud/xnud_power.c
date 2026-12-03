// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_power.c: Event-driven host power supply, panel backlight, and ACPI lid
 * monitor for xnud (FKI-Bus v6).
 *
 * Scans /sys/class/power_supply, /sys/class/backlight, and /proc/acpi/button/lid
 * on startup and on NETLINK_KOBJECT_UEVENT changes, pushing plain-integer state
 * into /dev/fki-bus (FKI_BUS_POWER_SET / FKI_BUS_BACKLIGHT_SET) so macOS
 * XnuPower and XnuFramebuffer receive instant updates with zero kernel sysfs I/O
 * and zero polling. Also executes guest backlight brightness requests received
 * via FKI_BUS_BACKLIGHT_TAKE_REQ.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../../fki-ko/fki_bus_uapi.h"
#include "xnud.h"

struct xnud_power {
	pthread_mutex_t mu;
	char bus_dev[128];
	int ac_online;           /* 1 = AC, 0 = battery */
	bool has_battery;
	int bat_capacity;        /* 0..100, -1 unknown */
	char bat_status[32];     /* Charging / Discharging / Full / Not charging */
	uint32_t current_mah;
	uint32_t max_mah;
	uint32_t voltage_mv;
	int32_t amperage_ma;
	uint32_t cycle_count;
	int32_t time_remaining_min;
	uint32_t adapter_watts;

	bool has_backlight;
	char bl_name[64];
	uint32_t bl_cur;
	uint32_t bl_max;

	bool has_lid;
	bool lid_closed;
};

static bool read_attr(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return true;
}

static bool read_attr_ll(const char *dir, const char *entry, const char *attr, long long *out)
{
	char p[PATH_MAX], buf[64];
	int pn = snprintf(p, sizeof(p), "%s/%s/%s", dir, entry, attr);
	if (pn <= 0 || (size_t)pn >= sizeof(p))
		return false;
	if (!read_attr(p, buf, sizeof(buf)))
		return false;
	char *end = NULL;
	long long v = strtoll(buf, &end, 10);
	if (end == buf)
		return false;
	*out = v;
	return true;
}

void xnud_power_scan_paths(struct xnud_power *pw, const char *ps_dir,
			   const char *bl_dir, const char *lid_dir)
{
	if (!pw)
		return;

	pw->ac_online = 1;
	pw->has_battery = false;
	pw->bat_capacity = -1;
	pw->bat_status[0] = '\0';
	pw->current_mah = 0;
	pw->max_mah = 0;
	pw->voltage_mv = 0;
	pw->amperage_ma = 0;
	pw->cycle_count = 0;
	pw->time_remaining_min = -1;
	pw->adapter_watts = 85;
	pw->has_backlight = false;
	pw->bl_name[0] = '\0';
	pw->bl_cur = pw->bl_max = 0;
	pw->has_lid = false;
	pw->lid_closed = false;

	if (ps_dir) {
		DIR *d = opendir(ps_dir);
		if (d) {
			bool saw_mains = false;
			int mains_online = 0;
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (de->d_name[0] == '.')
					continue;
				char p[PATH_MAX], type[32];
				int pn = snprintf(p, sizeof(p), "%s/%s/type", ps_dir, de->d_name);
				if (pn <= 0 || (size_t)pn >= sizeof(p))
					continue;
				if (!read_attr(p, type, sizeof(type)))
					continue;
				if (strcmp(type, "Mains") == 0 || strcmp(type, "USB") == 0 ||
				    strcmp(type, "USB_PD") == 0) {
					long long v = 0;
					if (read_attr_ll(ps_dir, de->d_name, "online", &v)) {
						saw_mains = true;
						if (v != 0)
							mains_online = 1;
					}
				} else if (strcmp(type, "Battery") == 0 && !pw->has_battery) {
					pw->has_battery = true;
					long long v = 0;
					if (read_attr_ll(ps_dir, de->d_name, "capacity", &v))
						pw->bat_capacity = (int)v;
					snprintf(p, sizeof(p), "%s/%s/status", ps_dir, de->d_name);
					(void)read_attr(p, pw->bat_status, sizeof(pw->bat_status));

					long long volt_uv = 0;
					if (read_attr_ll(ps_dir, de->d_name, "voltage_now", &volt_uv) && volt_uv > 0)
						pw->voltage_mv = (uint32_t)(volt_uv / 1000LL);
					else
						pw->voltage_mv = 11400U;

					long long chg_now = 0, chg_full = 0, en_now = 0, en_full = 0;
					if (read_attr_ll(ps_dir, de->d_name, "charge_now", &chg_now) &&
					    read_attr_ll(ps_dir, de->d_name, "charge_full", &chg_full) &&
					    chg_full > 0) {
						pw->current_mah = (uint32_t)(chg_now / 1000LL);
						pw->max_mah = (uint32_t)(chg_full / 1000LL);
					} else if (read_attr_ll(ps_dir, de->d_name, "energy_now", &en_now) &&
						   read_attr_ll(ps_dir, de->d_name, "energy_full", &en_full) &&
						   en_full > 0 && pw->voltage_mv > 0) {
						pw->current_mah = (uint32_t)(en_now / pw->voltage_mv);
						pw->max_mah = (uint32_t)(en_full / pw->voltage_mv);
					}

					long long cur_ua = 0, pwr_uw = 0;
					int32_t ma = 0;
					if (read_attr_ll(ps_dir, de->d_name, "current_now", &cur_ua))
						ma = (int32_t)(cur_ua / 1000LL);
					else if (read_attr_ll(ps_dir, de->d_name, "power_now", &pwr_uw) &&
						 pw->voltage_mv > 0)
						ma = (int32_t)(pwr_uw / pw->voltage_mv);
					if (ma < 0)
						ma = -ma;
					if (strcmp(pw->bat_status, "Discharging") == 0)
						pw->amperage_ma = -ma;
					else if (strcmp(pw->bat_status, "Charging") == 0)
						pw->amperage_ma = ma;

					if (ma > 10 && pw->max_mah > 0) {
						if (strcmp(pw->bat_status, "Discharging") == 0)
							pw->time_remaining_min = (int32_t)(((uint64_t)pw->current_mah * 60ULL) / (uint64_t)ma);
						else if (strcmp(pw->bat_status, "Charging") == 0 && pw->max_mah > pw->current_mah)
							pw->time_remaining_min = (int32_t)(((uint64_t)(pw->max_mah - pw->current_mah) * 60ULL) / (uint64_t)ma);
					}

					if (read_attr_ll(ps_dir, de->d_name, "cycle_count", &v) && v >= 0)
						pw->cycle_count = (uint32_t)v;
				}
			}
			closedir(d);
			if (saw_mains)
				pw->ac_online = mains_online;
			else if (pw->has_battery && strcmp(pw->bat_status, "Discharging") == 0)
				pw->ac_online = 0;
		}
	}

	if (bl_dir) {
		DIR *d = opendir(bl_dir);
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (de->d_name[0] == '.')
					continue;
				char p[PATH_MAX], vcur[32], vmax[32];
				snprintf(p, sizeof(p), "%s/%s/max_brightness", bl_dir, de->d_name);
				if (!read_attr(p, vmax, sizeof(vmax)))
					continue;
				unsigned long mx = strtoul(vmax, NULL, 10);
				if (!mx)
					continue;
				snprintf(p, sizeof(p), "%s/%s/brightness", bl_dir, de->d_name);
				unsigned long cur = 0;
				if (read_attr(p, vcur, sizeof(vcur)))
					cur = strtoul(vcur, NULL, 10);
				pw->has_backlight = true;
				snprintf(pw->bl_name, sizeof(pw->bl_name), "%.63s", de->d_name);
				pw->bl_cur = (uint32_t)cur;
				pw->bl_max = (uint32_t)mx;
				break;
			}
			closedir(d);
		}
	}

	if (lid_dir) {
		DIR *d = opendir(lid_dir);
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (de->d_name[0] == '.')
					continue;
				char p[PATH_MAX], state[64];
				int pn = snprintf(p, sizeof(p), "%s/%s/state", lid_dir, de->d_name);
				if (pn <= 0 || (size_t)pn >= sizeof(p))
					continue;
				if (read_attr(p, state, sizeof(state))) {
					pw->has_lid = true;
					pw->lid_closed = (strstr(state, "closed") != NULL);
					break;
				}
			}
			closedir(d);
		}
	}
}

void xnud_power_scan_telemetry_path(const char *sys_hwmon_dir,
				    struct fki_bus_uapi_telemetry *out)
{
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!sys_hwmon_dir)
		return;

	DIR *d = opendir(sys_hwmon_dir);
	if (!d)
		return;

	int cpu_prio = 0;
	int amb_prio = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strncmp(de->d_name, "hwmon", 5) != 0)
			continue;
		char p[PATH_MAX], name[64];
		int pn = snprintf(p, sizeof(p), "%s/%s/name", sys_hwmon_dir, de->d_name);
		if (pn <= 0 || (size_t)pn >= sizeof(p) || !read_attr(p, name, sizeof(name)))
			continue;

		long long mc = 0;
		if (read_attr_ll(sys_hwmon_dir, de->d_name, "temp1_input", &mc) &&
		    mc > 0 && mc < 150000) {
			if (strcmp(name, "coretemp") == 0 || strcmp(name, "k10temp") == 0 ||
			    strcmp(name, "zenpower") == 0 || strcmp(name, "cpu_thermal") == 0) {
				if (cpu_prio < 2) {
					out->cpu_temp_mc = (int32_t)mc;
					out->valid_mask |= FKI_BUS_TELEM_VALID_CPU_TEMP;
					cpu_prio = 2;
				}
			} else if (strcmp(name, "acpitz") == 0) {
				if (cpu_prio < 1) {
					out->cpu_temp_mc = (int32_t)mc;
					out->valid_mask |= FKI_BUS_TELEM_VALID_CPU_TEMP;
					cpu_prio = 1;
				}
				if (amb_prio < 1) {
					out->amb_temp_mc = (int32_t)mc;
					out->valid_mask |= FKI_BUS_TELEM_VALID_AMB_TEMP;
					amb_prio = 1;
				}
			} else if (strncmp(name, "pch_", 4) == 0 || strcmp(name, "thinkpad") == 0 ||
				   strcmp(name, "dell_smm") == 0 || strncmp(name, "iwlwifi", 7) == 0) {
				int pr = (strncmp(name, "pch_", 4) == 0 || strcmp(name, "thinkpad") == 0) ? 2 : 1;
				if (amb_prio < pr) {
					out->amb_temp_mc = (int32_t)mc;
					out->valid_mask |= FKI_BUS_TELEM_VALID_AMB_TEMP;
					amb_prio = pr;
				}
			} else if (strcmp(name, "amdgpu") == 0 || strcmp(name, "i915") == 0 ||
				   strcmp(name, "xe") == 0 || strcmp(name, "nouveau") == 0 ||
				   strcmp(name, "nvidia") == 0) {
				if (!(out->valid_mask & FKI_BUS_TELEM_VALID_GPU_TEMP)) {
					out->gpu_temp_mc = (int32_t)mc;
					out->valid_mask |= FKI_BUS_TELEM_VALID_GPU_TEMP;
				}
			}
		}

		long long rpm = 0;
		if (!(out->valid_mask & FKI_BUS_TELEM_VALID_FAN0) &&
		    read_attr_ll(sys_hwmon_dir, de->d_name, "fan1_input", &rpm) &&
		    rpm >= 0 && rpm < 30000) {
			out->fan0_rpm = (uint32_t)rpm;
			out->valid_mask |= FKI_BUS_TELEM_VALID_FAN0;
			out->fan_count = 1;
			long long lim = 0;
			if (read_attr_ll(sys_hwmon_dir, de->d_name, "fan1_min", &lim) && lim > 0 && lim < 30000)
				out->fan0_min_rpm = (uint32_t)lim;
			if (read_attr_ll(sys_hwmon_dir, de->d_name, "fan1_max", &lim) && lim > 0 && lim < 30000)
				out->fan0_max_rpm = (uint32_t)lim;
			if (read_attr_ll(sys_hwmon_dir, de->d_name, "fan2_input", &lim) && lim >= 0 && lim < 30000) {
				out->fan1_rpm = (uint32_t)lim;
				out->valid_mask |= FKI_BUS_TELEM_VALID_FAN1;
				out->fan_count = 2;
			}
		}
	}
	closedir(d);
}

void xnud_power_push_telemetry(struct xnud_power *pw)
{
	if (!pw || !pw->bus_dev[0])
		return;
	struct fki_bus_uapi_telemetry t;
	xnud_power_scan_telemetry_path("/sys/class/hwmon", &t);
	int fd = open(pw->bus_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	(void)ioctl(fd, FKI_BUS_TELEM_SET, &t);
	close(fd);
}

void xnud_power_push_bus(struct xnud_power *pw)
{
	if (!pw || !pw->bus_dev[0])
		return;
	int fd = open(pw->bus_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;

	struct fki_bus_uapi_power p;
	memset(&p, 0, sizeof(p));
	p.ac_online = pw->ac_online ? 1U : 0U;
	p.battery_present = pw->has_battery ? 1U : 0U;
	p.charging = (pw->has_battery && strcmp(pw->bat_status, "Charging") == 0) ? 1U : 0U;
	p.charged = (pw->has_battery && (strcmp(pw->bat_status, "Full") == 0 || pw->bat_capacity >= 100)) ? 1U : 0U;
	p.capacity_pct = (pw->has_battery && pw->bat_capacity >= 0) ? (uint32_t)pw->bat_capacity : 0U;
	p.current_mah = pw->current_mah;
	p.max_mah = pw->max_mah;
	p.voltage_mv = pw->voltage_mv;
	p.amperage_ma = pw->amperage_ma;
	p.cycle_count = pw->cycle_count;
	p.time_remaining_min = pw->time_remaining_min;
	p.adapter_watts = pw->adapter_watts;
	p.lid_closed = pw->lid_closed ? 1U : 0U;
	(void)ioctl(fd, FKI_BUS_POWER_SET, &p);

	struct fki_bus_uapi_backlight bl;
	memset(&bl, 0, sizeof(bl));
	bl.present = pw->has_backlight ? 1U : 0U;
	bl.current_val = pw->bl_cur;
	bl.max_val = pw->bl_max;
	(void)ioctl(fd, FKI_BUS_BACKLIGHT_SET, &bl);

	struct fki_bus_uapi_telemetry t;
	xnud_power_scan_telemetry_path("/sys/class/hwmon", &t);
	(void)ioctl(fd, FKI_BUS_TELEM_SET, &t);

	close(fd);
}

bool xnud_power_apply_backlight_req_path(struct xnud_power *pw, const char *bl_dir,
					 uint32_t val, uint32_t max_scale)
{
	if (!pw || !pw->has_backlight || !pw->bl_name[0] || !pw->bl_max || !max_scale || !bl_dir)
		return false;
	if (val > max_scale)
		val = max_scale;
	uint64_t scaled = ((uint64_t)val * (uint64_t)pw->bl_max + (max_scale / 2U)) / max_scale;
	if (scaled > pw->bl_max)
		scaled = pw->bl_max;

	char p[PATH_MAX], buf[32];
	int pn = snprintf(p, sizeof(p), "%s/%s/brightness", bl_dir, pw->bl_name);
	if (pn <= 0 || (size_t)pn >= sizeof(p))
		return false;
	int fd = open(p, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	int blen = snprintf(buf, sizeof(buf), "%llu\n", (unsigned long long)scaled);
	ssize_t w = (blen > 0) ? write(fd, buf, (size_t)blen) : -1;
	close(fd);
	if (w > 0) {
		pw->bl_cur = (uint32_t)scaled;
		return true;
	}
	return false;
}

void xnud_power_on_bus_event(struct xnud_power *pw)
{
	if (!pw || !pw->bus_dev[0])
		return;
	int fd = open(pw->bus_dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return;
	struct fki_bus_uapi_backlight_req req;
	memset(&req, 0, sizeof(req));
	if (ioctl(fd, FKI_BUS_BACKLIGHT_TAKE_REQ, &req) == 0 && req.pending && req.max_scale) {
		if (xnud_power_apply_backlight_req_path(pw, "/sys/class/backlight",
							req.val, req.max_scale)) {
			xnud_log("power", "applied guest backlight %u/%u -> %s (%u/%u)",
				 req.val, req.max_scale, pw->bl_name, pw->bl_cur, pw->bl_max);
		}
	}
	close(fd);
}

struct xnud_power *xnud_power_create(const struct xnud_config *cfg)
{
	struct xnud_power *pw = calloc(1, sizeof(*pw));
	if (!pw)
		return NULL;
	pthread_mutex_init(&pw->mu, NULL);
	snprintf(pw->bus_dev, sizeof(pw->bus_dev), "%s",
		 (cfg && cfg->bus_dev_path) ? cfg->bus_dev_path : FKI_BUS_DEV_PATH);
	xnud_power_scan_paths(pw, "/sys/class/power_supply",
			      "/sys/class/backlight", "/proc/acpi/button/lid");
	xnud_power_push_bus(pw);
	char status[256];
	xnud_power_format_status(pw, status, sizeof(status));
	xnud_log("power", "%s", status);
	return pw;
}

void xnud_power_destroy(struct xnud_power *pw)
{
	if (!pw)
		return;
	pthread_mutex_destroy(&pw->mu);
	free(pw);
}

void xnud_power_on_uevent(struct xnud_power *pw, const struct xnud_uevent *ev)
{
	if (!pw || !ev)
		return;
	if (strcmp(ev->subsystem, "power_supply") != 0 &&
	    strcmp(ev->subsystem, "backlight") != 0 &&
	    strcmp(ev->subsystem, "acpi") != 0)
		return;

	pthread_mutex_lock(&pw->mu);
	int old_ac = pw->ac_online;
	int old_cap = pw->bat_capacity;
	bool old_lid = pw->lid_closed;
	uint32_t old_bl = pw->bl_cur;
	xnud_power_scan_paths(pw, "/sys/class/power_supply",
			      "/sys/class/backlight", "/proc/acpi/button/lid");
	bool changed = (pw->ac_online != old_ac || pw->bat_capacity != old_cap ||
			pw->lid_closed != old_lid || pw->bl_cur != old_bl);
	pthread_mutex_unlock(&pw->mu);
	xnud_power_push_bus(pw);
	if (changed) {
		char status[256];
		xnud_power_format_status(pw, status, sizeof(status));
		xnud_log("power", "state changed: %s", status);
	}
}

void xnud_power_get_snapshot(const struct xnud_power *pw, struct xnud_power_snapshot *out)
{
	memset(out, 0, sizeof(*out));
	out->ac_online = true;
	out->bat_capacity = -1;
	if (!pw)
		return;
	struct xnud_power *m = (struct xnud_power *)pw;
	pthread_mutex_lock(&m->mu);
	out->ac_online = m->ac_online != 0;
	out->has_battery = m->has_battery;
	out->bat_capacity = m->bat_capacity;
	out->charging = (m->has_battery && strcmp(m->bat_status, "Charging") == 0);
	out->lid_closed = m->lid_closed;
	snprintf(out->bat_status, sizeof(out->bat_status), "%s", m->bat_status);
	pthread_mutex_unlock(&m->mu);
}

void xnud_power_format_status(const struct xnud_power *pw, char *buf, size_t cap)
{
	if (!pw) {
		snprintf(buf, cap, "disabled");
		return;
	}
	struct xnud_power *m = (struct xnud_power *)pw;
	pthread_mutex_lock(&m->mu);
	char bat[64];
	if (m->has_battery)
		snprintf(bat, sizeof(bat), "%d%%(%s)", m->bat_capacity,
			 m->bat_status[0] ? m->bat_status : "unknown");
	else
		snprintf(bat, sizeof(bat), "none");

	char bl[96];
	if (m->has_backlight)
		snprintf(bl, sizeof(bl), "%s(%u/%u)", m->bl_name, m->bl_cur, m->bl_max);
	else
		snprintf(bl, sizeof(bl), "none");

	snprintf(buf, cap, "ac=%d battery=%s backlight=%s lid=%s",
		 m->ac_online, bat, bl,
		 m->has_lid ? (m->lid_closed ? "closed" : "open") : "none");
	pthread_mutex_unlock(&m->mu);
}

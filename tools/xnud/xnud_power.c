// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnud_power.c: Host power supply, panel backlight, and ACPI lid monitor for xnud.
 *
 * Tracks /sys/class/power_supply, /sys/class/backlight, and
 * /proc/acpi/button/lid entries on startup and on NETLINK_KOBJECT_UEVENT
 * change events, exposing live host power telemetry via xnud ctl status and
 * preparing event-driven hooks for Phase 2B FKI-Bus push and Phase 3 S3 sleep.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "xnud.h"

struct xnud_power {
	int ac_online;           /* 1 = AC, 0 = battery */
	bool has_battery;
	int bat_capacity;        /* 0..100, -1 unknown */
	char bat_status[32];     /* Charging / Discharging / Full / Not charging */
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

void xnud_power_scan_paths(struct xnud_power *pw, const char *ps_dir,
			   const char *bl_dir, const char *lid_dir)
{
	if (!pw)
		return;

	pw->ac_online = 1;
	pw->has_battery = false;
	pw->bat_capacity = -1;
	pw->bat_status[0] = '\0';
	pw->has_backlight = false;
	pw->bl_name[0] = '\0';
	pw->bl_cur = pw->bl_max = 0;
	pw->has_lid = false;
	pw->lid_closed = false;

	if (ps_dir) {
		DIR *d = opendir(ps_dir);
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (de->d_name[0] == '.')
					continue;
				char p[PATH_MAX], type[32], val[64];
				int pn = snprintf(p, sizeof(p), "%s/%s/type", ps_dir, de->d_name);
				if (pn <= 0 || (size_t)pn >= sizeof(p))
					continue;
				if (!read_attr(p, type, sizeof(type)))
					continue;
				if (strcmp(type, "Mains") == 0) {
					snprintf(p, sizeof(p), "%s/%s/online", ps_dir, de->d_name);
					if (read_attr(p, val, sizeof(val)))
						pw->ac_online = (atoi(val) != 0) ? 1 : 0;
				} else if (strcmp(type, "Battery") == 0) {
					pw->has_battery = true;
					snprintf(p, sizeof(p), "%s/%s/capacity", ps_dir, de->d_name);
					if (read_attr(p, val, sizeof(val)))
						pw->bat_capacity = atoi(val);
					snprintf(p, sizeof(p), "%s/%s/status", ps_dir, de->d_name);
					(void)read_attr(p, pw->bat_status, sizeof(pw->bat_status));
				}
			}
			closedir(d);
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

struct xnud_power *xnud_power_create(void)
{
	struct xnud_power *pw = calloc(1, sizeof(*pw));
	if (!pw)
		return NULL;
	xnud_power_scan_paths(pw, "/sys/class/power_supply",
			      "/sys/class/backlight", "/proc/acpi/button/lid");
	char status[256];
	xnud_power_format_status(pw, status, sizeof(status));
	xnud_log("power", "%s", status);
	return pw;
}

void xnud_power_destroy(struct xnud_power *pw)
{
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

	int old_ac = pw->ac_online;
	bool old_lid = pw->lid_closed;
	xnud_power_scan_paths(pw, "/sys/class/power_supply",
			      "/sys/class/backlight", "/proc/acpi/button/lid");
	if (pw->ac_online != old_ac || pw->lid_closed != old_lid) {
		char status[256];
		xnud_power_format_status(pw, status, sizeof(status));
		xnud_log("power", "state changed: %s", status);
	}
}

void xnud_power_format_status(const struct xnud_power *pw, char *buf, size_t cap)
{
	if (!pw) {
		snprintf(buf, cap, "disabled");
		return;
	}
	char bat[64];
	if (pw->has_battery)
		snprintf(bat, sizeof(bat), "%d%%(%s)", pw->bat_capacity,
			 pw->bat_status[0] ? pw->bat_status : "unknown");
	else
		snprintf(bat, sizeof(bat), "none");

	char bl[96];
	if (pw->has_backlight)
		snprintf(bl, sizeof(bl), "%s(%u/%u)", pw->bl_name, pw->bl_cur, pw->bl_max);
	else
		snprintf(bl, sizeof(bl), "none");

	snprintf(buf, cap, "ac=%d battery=%s backlight=%s lid=%s",
		 pw->ac_online, bat, bl,
		 pw->has_lid ? (pw->lid_closed ? "closed" : "open") : "none");
}

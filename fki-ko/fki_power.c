// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host power supply & battery telemetry for hosted foreign kernels.
 *
 * Reads Linux /sys/class/power_supply/ entries (Intel Mac ADP1/BAT0, standard ACPI
 * AC/ACAD/ADP0/BAT0/BAT1/CMB0) from ordinary Linux process context via
 * fki_linux_runs_ext(), populating a plain-integer struct fki_power_info.
 * On AC-only desktops (e.g. Mac mini), reports ac_online=1 and battery_present=0.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/irqflags.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/preempt.h>
#include <linux/string.h>

static int read_sysfs_str(const char *base, const char *attr, char *buf, size_t cap)
{
	char path[128];
	struct file *f;
	loff_t pos = 0;
	ssize_t n;

	if (snprintf(path, sizeof(path), "/sys/class/power_supply/%s/%s", base, attr) >= sizeof(path))
		return -ENAMETOOLONG;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	n = kernel_read(f, buf, cap - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		return -EIO;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return (int)n;
}

static int read_sysfs_s64(const char *base, const char *attr, s64 *out)
{
	char buf[32];

	if (read_sysfs_str(base, attr, buf, sizeof(buf)) <= 0)
		return -ENOENT;
	return kstrtos64(buf, 10, out);
}

struct power_call {
	struct fki_power_info out;
	int err;
};

static void fki_power_read_body(void *p)
{
	static const char *const ac_names[] = {
		"ADP1", "ADP0", "AC", "AC0", "ACAD", "macsmc-ac", NULL
	};
	static const char *const bat_names[] = {
		"BAT0", "BAT1", "CMB0", "macsmc-battery", NULL
	};
	struct power_call *pc = p;
	struct fki_power_info info = {};
	int i, found_ac = 0;

	local_irq_enable();
	preempt_enable();

	info.ac_online = 1;
	info.adapter_watts = 85;

	for (i = 0; ac_names[i]; i++) {
		s64 v = 0;
		if (read_sysfs_s64(ac_names[i], "online", &v) == 0) {
			info.ac_online = (v != 0) ? 1U : 0U;
			found_ac = 1;
			break;
		}
	}

	for (i = 0; bat_names[i]; i++) {
		char status[32];
		s64 present = 1, cap = -1, volt = 0, curr = 0, pwr = 0;
		s64 chg_now = 0, chg_full = 0, en_now = 0, en_full = 0, cyc = 0;

		if (read_sysfs_str(bat_names[i], "status", status, sizeof(status)) <= 0)
			continue;
		if (read_sysfs_s64(bat_names[i], "present", &present) == 0 && !present)
			continue;

		info.battery_present = 1;
		if (!strcmp(status, "Charging")) {
			info.charging = 1;
			if (!found_ac)
				info.ac_online = 1;
		} else if (!strcmp(status, "Full")) {
			info.charged = 1;
			if (!found_ac)
				info.ac_online = 1;
		} else if (!strcmp(status, "Discharging")) {
			if (!found_ac)
				info.ac_online = 0;
		}

		if (read_sysfs_s64(bat_names[i], "voltage_now", &volt) == 0 && volt > 0)
			info.voltage_mv = (unsigned int)(volt / 1000);
		else
			info.voltage_mv = 11400;

		if (read_sysfs_s64(bat_names[i], "charge_now", &chg_now) == 0 &&
		    read_sysfs_s64(bat_names[i], "charge_full", &chg_full) == 0 && chg_full > 0) {
			info.current_mah = (unsigned int)(chg_now / 1000);
			info.max_mah = (unsigned int)(chg_full / 1000);
		} else if (read_sysfs_s64(bat_names[i], "energy_now", &en_now) == 0 &&
			   read_sysfs_s64(bat_names[i], "energy_full", &en_full) == 0 &&
			   en_full > 0 && info.voltage_mv > 0) {
			info.current_mah = (unsigned int)(en_now / info.voltage_mv);
			info.max_mah = (unsigned int)(en_full / info.voltage_mv);
		}

		if (read_sysfs_s64(bat_names[i], "capacity", &cap) == 0 && cap >= 0 && cap <= 100) {
			info.capacity_pct = (unsigned int)cap;
		} else if (info.max_mah > 0) {
			unsigned int pct = (info.current_mah * 100U) / info.max_mah;
			info.capacity_pct = pct > 100U ? 100U : pct;
		} else {
			info.capacity_pct = 100U;
		}

		if (info.max_mah == 0) {
			info.max_mah = 5000U;
			info.current_mah = (info.max_mah * info.capacity_pct) / 100U;
		}

		if (read_sysfs_s64(bat_names[i], "current_now", &curr) == 0) {
			int ma = (int)(curr / 1000);
			if (!info.charging && ma > 0)
				ma = -ma;
			info.amperage_ma = ma;
		} else if (read_sysfs_s64(bat_names[i], "power_now", &pwr) == 0 && info.voltage_mv > 0) {
			int ma = (int)(pwr / info.voltage_mv);
			if (!info.charging && ma > 0)
				ma = -ma;
			info.amperage_ma = ma;
		}

		if (read_sysfs_s64(bat_names[i], "cycle_count", &cyc) == 0 && cyc >= 0)
			info.cycle_count = (unsigned int)cyc;

		if (info.amperage_ma < -10) {
			unsigned int drain = (unsigned int)(-info.amperage_ma);
			info.time_remaining_min = (int)((info.current_mah * 60U) / drain);
		} else if (info.charging && info.amperage_ma > 10 && info.max_mah > info.current_mah) {
			info.time_remaining_min = (int)(((info.max_mah - info.current_mah) * 60U) /
							(unsigned int)info.amperage_ma);
		} else {
			info.time_remaining_min = -1;
		}
		break;
	}

	preempt_disable();
	local_irq_disable();
	pc->out = info;
	pc->err = 0;
}

int fki_power_read(struct fki_power_info *out)
{
	struct power_call pc = { .err = -EIO };

	if (!out)
		return -EINVAL;
	fki_linux_runs_ext(fki_power_read_body, &pc);
	if (!pc.err)
		*out = pc.out;
	return pc.err;
}
EXPORT_SYMBOL(fki_power_read);

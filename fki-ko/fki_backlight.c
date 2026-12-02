// SPDX-License-Identifier: GPL-2.0-only
/*
 * Host laptop panel backlight control (/sys/class/backlight/ entries) for hosted foreign kernels.
 *
 * Detects real Intel Mac (gmux_backlight, apple_backlight) and standard Linux laptop
 * (intel_backlight, amdgpu_bl*, nvidia_0, acpi_video*) backlight devices via sysfs
 * from ordinary Linux process context (fki_linux_runs_ext()).
 * On desktops without a panel backlight, reports present=0.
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

static const char *const bl_names[] = {
	"gmux_backlight",
	"apple_backlight",
	"intel_backlight",
	"amdgpu_bl0",
	"amdgpu_bl1",
	"amdgpu_bl2",
	"radeon_bl0",
	"nvidia_0",
	"acpi_video0",
	"acpi_video1",
	NULL
};

static int bl_read_u32(const char *dev, const char *attr, unsigned int *out)
{
	char path[128], buf[32];
	struct file *f;
	loff_t pos = 0;
	ssize_t n;
	unsigned long v;

	if (snprintf(path, sizeof(path), "/sys/class/backlight/%s/%s", dev, attr) >= sizeof(path))
		return -ENAMETOOLONG;
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	n = kernel_read(f, buf, sizeof(buf) - 1, &pos);
	filp_close(f, NULL);
	if (n <= 0)
		return -EIO;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	if (kstrtoul(buf, 10, &v) != 0)
		return -EINVAL;
	*out = (unsigned int)v;
	return 0;
}

static int bl_write_u32(const char *dev, unsigned int val)
{
	char path[128], buf[32];
	struct file *f;
	loff_t pos = 0;
	int len;
	ssize_t n;

	if (snprintf(path, sizeof(path), "/sys/class/backlight/%s/brightness", dev) >= sizeof(path))
		return -ENAMETOOLONG;
	f = filp_open(path, O_WRONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	len = snprintf(buf, sizeof(buf), "%u\n", val);
	n = kernel_write(f, buf, len, &pos);
	filp_close(f, NULL);
	return n > 0 ? 0 : (n < 0 ? (int)n : -EIO);
}

static const char *bl_find_device(unsigned int *max_out)
{
	int i;

	for (i = 0; bl_names[i]; i++) {
		unsigned int mx = 0;
		if (bl_read_u32(bl_names[i], "max_brightness", &mx) == 0 && mx > 0) {
			if (max_out)
				*max_out = mx;
			return bl_names[i];
		}
	}
	return NULL;
}

struct bl_get_args {
	struct fki_backlight_info out;
	int err;
};

static void bl_get_body(void *p)
{
	struct bl_get_args *a = p;
	const char *dev;
	unsigned int cur = 0, mx = 0;

	local_irq_enable();
	preempt_enable();

	memset(&a->out, 0, sizeof(a->out));
	dev = bl_find_device(&mx);
	if (dev) {
		if (bl_read_u32(dev, "actual_brightness", &cur) != 0)
			bl_read_u32(dev, "brightness", &cur);
		if (cur > mx)
			cur = mx;
		a->out.present = 1;
		a->out.current_val = cur;
		a->out.max_val = mx;
		a->err = 0;
	} else {
		a->err = -ENODEV;
	}

	preempt_disable();
	local_irq_disable();
}

int fki_backlight_get(struct fki_backlight_info *out)
{
	struct bl_get_args a = { .err = -ENODEV };

	if (!out)
		return -EINVAL;
	fki_linux_runs_ext(bl_get_body, &a);
	*out = a.out;
	return a.err;
}
EXPORT_SYMBOL(fki_backlight_get);

struct bl_set_args {
	unsigned int val;
	unsigned int max_scale;
	int err;
};

static void bl_set_body(void *p)
{
	struct bl_set_args *a = p;
	const char *dev;
	unsigned int mx = 0, target;

	local_irq_enable();
	preempt_enable();

	dev = bl_find_device(&mx);
	if (!dev || !mx) {
		a->err = -ENODEV;
	} else {
		if (a->max_scale > 0 && a->max_scale != mx) {
			u64 scaled = ((u64)a->val * (u64)mx + (a->max_scale / 2U)) / (u64)a->max_scale;
			target = (unsigned int)(scaled > mx ? mx : scaled);
		} else {
			target = a->val > mx ? mx : a->val;
		}
		a->err = bl_write_u32(dev, target);
	}

	preempt_disable();
	local_irq_disable();
}

int fki_backlight_set(unsigned int val, unsigned int max_scale)
{
	struct bl_set_args a = { .val = val, .max_scale = max_scale, .err = -ENODEV };

	fki_linux_runs_ext(bl_set_body, &a);
	return a.err;
}
EXPORT_SYMBOL(fki_backlight_set);

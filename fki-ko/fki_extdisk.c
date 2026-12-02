// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hotplug external block device controller (/dev/xnu-extdisk) for hosted foreign kernels.
 *
 * Lets the Linux host attach or detach a USB flash drive, external SSD block
 * device (/dev/sdX), or disk image (.img/.dmg) at runtime while macOS is
 * running. XnuExtDisk (inside kexts/XnuDisk) sees media arrival/removal and
 * notifies IOBlockStorageDriver + diskarbitrationd; clicking Eject in Finder
 * triggers fki_extdisk_eject() so the host device is synced and released cleanly.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define XNU_EXTDISK_PATH_MAX	512

struct xnu_extdisk_attach {
	char path[XNU_EXTDISK_PATH_MAX];
	__u32 readonly;
	__u32 reserved;
};

struct xnu_extdisk_status {
	__u32 present;
	__u32 readonly;
	__u32 generation;
	__u32 reserved;
	__u64 size;
	char path[XNU_EXTDISK_PATH_MAX];
};

#define XNU_EXTDISK_ATTACH	_IOW('D', 1, struct xnu_extdisk_attach)
#define XNU_EXTDISK_DETACH	_IO('D', 2)
#define XNU_EXTDISK_STATUS	_IOR('D', 3, struct xnu_extdisk_status)

static DEFINE_MUTEX(ext_ctl_mutex);
static DEFINE_SPINLOCK(ext_lock);
static struct file *ext_file;
static fki_u64 ext_size;
static unsigned int ext_readonly;
static unsigned int ext_gen;
static char ext_path[XNU_EXTDISK_PATH_MAX];

static void ext_detach_now(void)
{
	struct file *old;
	unsigned long flags;

	mutex_lock(&ext_ctl_mutex);
	spin_lock_irqsave(&ext_lock, flags);
	old = ext_file;
	ext_file = NULL;
	ext_size = 0;
	ext_readonly = 0;
	ext_gen++;
	ext_path[0] = '\0';
	spin_unlock_irqrestore(&ext_lock, flags);
	mutex_unlock(&ext_ctl_mutex);

	if (old) {
		if (old->f_mode & FMODE_WRITE)
			vfs_fsync(old, 0);
		fput(old);
		pr_info("fki: extdisk detached\n");
	}
}

static void ext_eject_work_fn(struct work_struct *work)
{
	(void)work;
	ext_detach_now();
}
static DECLARE_WORK(ext_eject_work, ext_eject_work_fn);

/* Lock-safe snapshot callable from inside fki_enter() (IRQs disabled). */
int fki_extdisk_state(fki_u64 *size_out, unsigned int *gen_out, unsigned int *ro_out)
{
	unsigned long flags;
	int present;

	spin_lock_irqsave(&ext_lock, flags);
	present = ext_file ? 1 : 0;
	if (size_out)
		*size_out = ext_size;
	if (gen_out)
		*gen_out = ext_gen;
	if (ro_out)
		*ro_out = ext_readonly;
	spin_unlock_irqrestore(&ext_lock, flags);
	return present;
}
EXPORT_SYMBOL(fki_extdisk_state);

static struct file *ext_get_file(int want_write, int *err_out)
{
	unsigned long flags;
	struct file *f;

	spin_lock_irqsave(&ext_lock, flags);
	f = ext_file;
	if (!f) {
		*err_out = -ENXIO;
	} else if (want_write && ext_readonly) {
		f = NULL;
		*err_out = -EROFS;
	} else {
		get_file(f);
		*err_out = 0;
	}
	spin_unlock_irqrestore(&ext_lock, flags);
	return f;
}

struct ext_fput_args { struct file *f; };
static void ext_fput_body(void *p)
{
	struct ext_fput_args *a = p;

	local_irq_enable();
	preempt_enable();
	fput(a->f);
	preempt_disable();
	local_irq_disable();
}

long fki_extdisk_rw(int write, void *buf, unsigned long len, fki_u64 off)
{
	int err = 0;
	struct file *f = ext_get_file(write, &err);
	long r;

	if (!f)
		return err;
	r = fki_file_rw(f, write, buf, len, off);
	{
		struct ext_fput_args a = { f };
		fki_linux_runs_ext(ext_fput_body, &a);
	}
	return r;
}
EXPORT_SYMBOL(fki_extdisk_rw);

int fki_extdisk_sync(void)
{
	int err = 0;
	struct file *f = ext_get_file(1, &err);
	int r;

	if (!f)
		return (err == -EROFS) ? 0 : err;
	r = fki_file_sync(f);
	{
		struct ext_fput_args a = { f };
		fki_linux_runs_ext(ext_fput_body, &a);
	}
	return r;
}
EXPORT_SYMBOL(fki_extdisk_sync);

int fki_extdisk_discard(fki_u64 off, fki_u64 len)
{
	int err = 0;
	struct file *f = ext_get_file(1, &err);
	int r;

	if (!f)
		return (err == -EROFS) ? 0 : err;
	r = fki_file_discard(f, off, len);
	{
		struct ext_fput_args a = { f };
		fki_linux_runs_ext(ext_fput_body, &a);
	}
	return r;
}
EXPORT_SYMBOL(fki_extdisk_discard);

/* Called from inside fki_enter() when macOS Finder ejects the external disk. */
void fki_extdisk_eject(void)
{
	schedule_work(&ext_eject_work);
}
EXPORT_SYMBOL(fki_extdisk_eject);

static long ext_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	(void)filp;
	if (cmd == XNU_EXTDISK_ATTACH) {
		struct xnu_extdisk_attach req;
		struct file *nf, *old;
		fki_u64 sz;
		unsigned long flags;
		int ro;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		req.path[XNU_EXTDISK_PATH_MAX - 1] = '\0';
		if (!req.path[0])
			return -EINVAL;
		ro = req.readonly ? 1 : 0;
		nf = filp_open(req.path, (ro ? O_RDONLY : O_RDWR) | O_LARGEFILE, 0);
		if (IS_ERR(nf) && !ro && PTR_ERR(nf) == -EROFS) {
			ro = 1;
			nf = filp_open(req.path, O_RDONLY | O_LARGEFILE, 0);
		}
		if (IS_ERR(nf))
			return PTR_ERR(nf);
		sz = i_size_read(nf->f_mapping->host);
		if (sz < 8192) {
			fput(nf);
			return -EINVAL;
		}
		mutex_lock(&ext_ctl_mutex);
		spin_lock_irqsave(&ext_lock, flags);
		old = ext_file;
		ext_file = nf;
		ext_size = sz;
		ext_readonly = (unsigned int)ro;
		ext_gen++;
		strscpy(ext_path, req.path, sizeof(ext_path));
		spin_unlock_irqrestore(&ext_lock, flags);
		mutex_unlock(&ext_ctl_mutex);
		if (old) {
			if (old->f_mode & FMODE_WRITE)
				vfs_fsync(old, 0);
			fput(old);
		}
		pr_info("fki: extdisk attached %s (%llu bytes, ro=%d, gen=%u)\n",
			req.path, (unsigned long long)sz, ro, ext_gen);
		return 0;
	}
	if (cmd == XNU_EXTDISK_DETACH) {
		ext_detach_now();
		return 0;
	}
	if (cmd == XNU_EXTDISK_STATUS) {
		struct xnu_extdisk_status st = {};
		unsigned long flags;

		spin_lock_irqsave(&ext_lock, flags);
		st.present = ext_file ? 1U : 0U;
		st.readonly = ext_readonly;
		st.generation = ext_gen;
		st.size = ext_size;
		strscpy(st.path, ext_path, sizeof(st.path));
		spin_unlock_irqrestore(&ext_lock, flags);
		return copy_to_user((void __user *)arg, &st, sizeof(st)) ? -EFAULT : 0;
	}
	return -ENOTTY;
}

static const struct file_operations ext_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = ext_ioctl,
};

static struct miscdevice ext_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-extdisk",
	.fops = &ext_fops,
	.mode = 0600,
};

static int ext_dev_up;

int fki_extdisk_init(void)
{
	int err = misc_register(&ext_dev);

	if (!err)
		ext_dev_up = 1;
	return err;
}

void fki_extdisk_exit(void)
{
	cancel_work_sync(&ext_eject_work);
	ext_detach_now();
	if (ext_dev_up) {
		misc_deregister(&ext_dev);
		ext_dev_up = 0;
	}
}

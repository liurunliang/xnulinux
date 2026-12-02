// SPDX-License-Identifier: GPL-2.0-only
/*
 * Zero-copy framebuffer device (/dev/xnu-fb) for hosted foreign kernels.
 *
 * The foreign kernel loader registers the physically contiguous framebuffer
 * region inside the hosted DRAM carve-out via fki_fb_register(). Linux host
 * display clients (such as tools/hosted/xnu-drm-kiosk) mmap /dev/xnu-fb
 * directly onto those physical pages with zero intermediate copies, query live
 * geometry via XNU_FB_GET_INFO, and wait on new frames via poll() or
 * XNU_FB_WAIT_FRAME.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

struct xnu_fb_info {
	__u32 width;		/* active mode width in pixels */
	__u32 height;		/* active mode height in pixels */
	__u32 stride;		/* active bytes per row */
	__u32 refresh_hz;	/* panel / VBL refresh rate in Hz */
	__u32 native_width;	/* allocated physical framebuffer width */
	__u32 native_height;	/* allocated physical framebuffer height */
	__u32 scale_hint;	/* 0 = auto, 1 = 1x, 2 = HiDPI 2x */
	__u32 flags;		/* bit 0: active */
	__u64 size;		/* total mmap-able framebuffer size in bytes (page-aligned) */
	__u64 seq;		/* monotonic frame sequence counter */
};

#define XNU_FB_FLAG_ACTIVE	(1U << 0)
#define XNU_FB_FLAG_PIPE	(1U << 1)
#define XNU_FB_GET_INFO		_IOR('F', 1, struct xnu_fb_info)
#define XNU_FB_WAIT_FRAME	_IOWR('F', 2, __u64)

struct fki_fb_state {
	fki_u64 pa;
	unsigned long size;
	unsigned int native_width;
	unsigned int native_height;
	unsigned int width;
	unsigned int height;
	unsigned int stride;
	unsigned int refresh_hz;
	unsigned int scale_hint;
	unsigned int notify_count;
	int active;
};

struct fki_fb_file {
	u64 last_seq;
};

static DEFINE_SPINLOCK(fb_lock);
static DECLARE_WAIT_QUEUE_HEAD(fb_waitq);
static struct fki_fb_state fb_st;
static atomic64_t fb_seq = ATOMIC64_INIT(0);

int fki_fb_register(fki_u64 pa, unsigned long size, unsigned int width,
		    unsigned int height, unsigned int stride,
		    unsigned int refresh_hz, unsigned int scale_hint)
{
	unsigned long flags;
	unsigned long aligned_size;

	if (!pa || (pa & ~PAGE_MASK) || !size || !width || !height || !stride)
		return -EINVAL;
	aligned_size = PAGE_ALIGN(size);
	spin_lock_irqsave(&fb_lock, flags);
	fb_st.pa = pa;
	fb_st.size = aligned_size;
	fb_st.native_width = width;
	fb_st.native_height = height;
	fb_st.width = width;
	fb_st.height = height;
	fb_st.stride = stride;
	fb_st.refresh_hz = refresh_hz ? refresh_hz : 60U;
	fb_st.scale_hint = scale_hint;
	fb_st.notify_count = 0;
	fb_st.active = 1;
	spin_unlock_irqrestore(&fb_lock, flags);
	atomic64_inc(&fb_seq);
	wake_up_interruptible(&fb_waitq);
	pr_info("fki: /dev/xnu-fb registered (%ux%u @ %uHz, stride=%u, size=%lu, pa=0x%llx)\n",
		width, height, fb_st.refresh_hz, stride, aligned_size,
		(unsigned long long)pa);
	return 0;
}
EXPORT_SYMBOL(fki_fb_register);

void fki_fb_unregister(void)
{
	unsigned long flags;

	spin_lock_irqsave(&fb_lock, flags);
	fb_st.active = 0;
	fb_st.pa = 0;
	fb_st.size = 0;
	spin_unlock_irqrestore(&fb_lock, flags);
	atomic64_inc(&fb_seq);
	wake_up_interruptible(&fb_waitq);
}
EXPORT_SYMBOL(fki_fb_unregister);

/*
 * Notify host display clients that a new frame was committed (and optionally
 * update active mode geometry when width/height/stride are non-zero).
 * Callable from inside fki_enter() with IRQs disabled.
 */
void fki_fb_notify(unsigned int width, unsigned int height, unsigned int stride)
{
	unsigned long flags;

	spin_lock_irqsave(&fb_lock, flags);
	if (fb_st.active) {
		if (width && height && stride &&
		    (unsigned long)stride * (unsigned long)height <= fb_st.size) {
			fb_st.width = width;
			fb_st.height = height;
			fb_st.stride = stride;
		}
		if (fb_st.notify_count < 0xffffffffU)
			fb_st.notify_count++;
	}
	spin_unlock_irqrestore(&fb_lock, flags);
	atomic64_inc(&fb_seq);
	if (wq_has_sleeper(&fb_waitq))
		wake_up_interruptible(&fb_waitq);
}
EXPORT_SYMBOL(fki_fb_notify);

static int fb_open(struct inode *ino, struct file *f)
{
	struct fki_fb_file *ff = kzalloc(sizeof(*ff), GFP_KERNEL);

	if (!ff)
		return -ENOMEM;
	ff->last_seq = (u64)atomic64_read(&fb_seq);
	f->private_data = ff;
	return 0;
}

static int fb_release(struct inode *ino, struct file *f)
{
	kfree(f->private_data);
	return 0;
}

static int fb_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long flags;
	fki_u64 pa;
	unsigned long fb_size;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;

	if (vma->vm_flags & VM_WRITE)
		return -EACCES;

	spin_lock_irqsave(&fb_lock, flags);
	if (!fb_st.active) {
		spin_unlock_irqrestore(&fb_lock, flags);
		return -ENODEV;
	}
	pa = fb_st.pa;
	fb_size = fb_st.size;
	spin_unlock_irqrestore(&fb_lock, flags);

	if (off >= fb_size || len > fb_size - off)
		return -EINVAL;

	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND | VM_IO);
	/* Keep standard cacheable WB attributes matching Linux direct map and XNU PTEs. */
	return remap_pfn_range(vma, vma->vm_start,
			       (unsigned long)((pa + off) >> PAGE_SHIFT),
			       len, vma->vm_page_prot);
}

static __poll_t fb_poll(struct file *f, poll_table *wait)
{
	struct fki_fb_file *ff = f->private_data;
	__poll_t mask = 0;
	u64 cur;

	poll_wait(f, &fb_waitq, wait);
	cur = (u64)atomic64_read(&fb_seq);
	if (!READ_ONCE(fb_st.active))
		return EPOLLHUP;
	if (cur != ff->last_seq) {
		ff->last_seq = cur;
		mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

static long fb_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fki_fb_file *ff = f->private_data;

	if (cmd == XNU_FB_GET_INFO) {
		struct xnu_fb_info info = {};
		unsigned long flags;

		spin_lock_irqsave(&fb_lock, flags);
		info.width = fb_st.width;
		info.height = fb_st.height;
		info.stride = fb_st.stride;
		info.refresh_hz = fb_st.refresh_hz;
		info.native_width = fb_st.native_width;
		info.native_height = fb_st.native_height;
		info.scale_hint = fb_st.scale_hint;
		info.flags = fb_st.active ? XNU_FB_FLAG_ACTIVE : 0U;
		if (fb_st.active && fb_st.notify_count >= 3U)
			info.flags |= XNU_FB_FLAG_PIPE;
		info.size = fb_st.size;
		spin_unlock_irqrestore(&fb_lock, flags);
		info.seq = (u64)atomic64_read(&fb_seq);
		ff->last_seq = info.seq;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	}
	if (cmd == XNU_FB_WAIT_FRAME) {
		u64 seen = 0, cur;
		int err;

		if (copy_from_user(&seen, (void __user *)arg, sizeof(seen)))
			return -EFAULT;
		err = wait_event_interruptible_timeout(
			fb_waitq,
			(u64)atomic64_read(&fb_seq) != seen || !READ_ONCE(fb_st.active),
			msecs_to_jiffies(100));
		if (err < 0)
			return err;
		cur = (u64)atomic64_read(&fb_seq);
		ff->last_seq = cur;
		if (copy_to_user((void __user *)arg, &cur, sizeof(cur)))
			return -EFAULT;
		return READ_ONCE(fb_st.active) ? 0 : -ENODEV;
	}
	return -ENOTTY;
}

static const struct file_operations fb_fops = {
	.owner = THIS_MODULE,
	.open = fb_open,
	.release = fb_release,
	.mmap = fb_mmap,
	.poll = fb_poll,
	.unlocked_ioctl = fb_ioctl,
};

static struct miscdevice fb_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-fb",
	.fops = &fb_fops,
	.mode = 0644,
};

static int fb_dev_up;

int fki_fb_init(void)
{
	int err = misc_register(&fb_dev);

	if (!err)
		fb_dev_up = 1;
	return err;
}

void fki_fb_exit(void)
{
	fki_fb_unregister();
	if (fb_dev_up) {
		misc_deregister(&fb_dev);
		fb_dev_up = 0;
	}
}

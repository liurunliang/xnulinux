// SPDX-License-Identifier: GPL-2.0-only
/*
 * Zero-copy shared-memory clipboard device (/dev/xnu-clip) for hosted foreign kernels.
 *
 * Maps a physically contiguous 1 MiB region inside the foreign kernel's DRAM
 * carve-out into both the Linux clipboard daemon (tools/hosted/xnu-clipd) and
 * the macOS LaunchAgent (tools/hosted/xnu-clip-agent via kexts/XnuClipboard).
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

struct xnu_clip_info {
	__u64 size;
	__u64 seq;
	__u32 flags;
	__u32 reserved;
};

#define XNU_CLIP_FLAG_ACTIVE	(1U << 0)
#define XNU_CLIP_GET_INFO	_IOR('C', 1, struct xnu_clip_info)

struct fki_clip_state {
	fki_u64 pa;
	unsigned long size;
	int active;
};

struct fki_clip_file {
	u64 last_seq;
};

static DEFINE_SPINLOCK(clip_lock);
static DECLARE_WAIT_QUEUE_HEAD(clip_waitq);
static struct fki_clip_state clip_st;
static atomic64_t clip_seq = ATOMIC64_INIT(0);

int fki_clip_register(fki_u64 pa, unsigned long size)
{
	unsigned long flags;
	unsigned long aligned_size;

	if (!pa || (pa & ~PAGE_MASK) || !size)
		return -EINVAL;
	aligned_size = PAGE_ALIGN(size);
	spin_lock_irqsave(&clip_lock, flags);
	clip_st.pa = pa;
	clip_st.size = aligned_size;
	clip_st.active = 1;
	spin_unlock_irqrestore(&clip_lock, flags);
	atomic64_inc(&clip_seq);
	wake_up_interruptible(&clip_waitq);
	pr_info("fki: /dev/xnu-clip registered (size=%lu, pa=0x%llx)\n",
		aligned_size, (unsigned long long)pa);
	return 0;
}
EXPORT_SYMBOL(fki_clip_register);

void fki_clip_unregister(void)
{
	unsigned long flags;

	spin_lock_irqsave(&clip_lock, flags);
	clip_st.active = 0;
	clip_st.pa = 0;
	clip_st.size = 0;
	spin_unlock_irqrestore(&clip_lock, flags);
	atomic64_inc(&clip_seq);
	wake_up_interruptible(&clip_waitq);
}
EXPORT_SYMBOL(fki_clip_unregister);

void fki_clip_notify(void)
{
	atomic64_inc(&clip_seq);
	if (wq_has_sleeper(&clip_waitq))
		wake_up_interruptible(&clip_waitq);
}
EXPORT_SYMBOL(fki_clip_notify);

static int clip_open(struct inode *ino, struct file *f)
{
	struct fki_clip_file *cf = kzalloc(sizeof(*cf), GFP_KERNEL);

	if (!cf)
		return -ENOMEM;
	cf->last_seq = (u64)atomic64_read(&clip_seq);
	f->private_data = cf;
	return 0;
}

static int clip_release(struct inode *ino, struct file *f)
{
	kfree(f->private_data);
	return 0;
}

static int clip_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long flags;
	fki_u64 pa;
	unsigned long sz;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;

	spin_lock_irqsave(&clip_lock, flags);
	if (!clip_st.active) {
		spin_unlock_irqrestore(&clip_lock, flags);
		return -ENODEV;
	}
	pa = clip_st.pa;
	sz = clip_st.size;
	spin_unlock_irqrestore(&clip_lock, flags);

	if (off >= sz || len > sz - off)
		return -EINVAL;

	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND | VM_IO);
	return remap_pfn_range(vma, vma->vm_start,
			       (unsigned long)((pa + off) >> PAGE_SHIFT),
			       len, vma->vm_page_prot);
}

static __poll_t clip_poll(struct file *f, poll_table *wait)
{
	struct fki_clip_file *cf = f->private_data;
	__poll_t mask = 0;
	u64 cur;

	poll_wait(f, &clip_waitq, wait);
	if (!READ_ONCE(clip_st.active))
		return EPOLLHUP;
	cur = (u64)atomic64_read(&clip_seq);
	if (cur != cf->last_seq) {
		cf->last_seq = cur;
		mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

static long clip_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fki_clip_file *cf = f->private_data;

	if (cmd == XNU_CLIP_GET_INFO) {
		struct xnu_clip_info info = {};
		unsigned long flags;

		spin_lock_irqsave(&clip_lock, flags);
		info.size = clip_st.size;
		info.flags = clip_st.active ? XNU_CLIP_FLAG_ACTIVE : 0U;
		spin_unlock_irqrestore(&clip_lock, flags);
		info.seq = (u64)atomic64_read(&clip_seq);
		cf->last_seq = info.seq;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	}
	return -ENOTTY;
}

static const struct file_operations clip_fops = {
	.owner = THIS_MODULE,
	.open = clip_open,
	.release = clip_release,
	.mmap = clip_mmap,
	.poll = clip_poll,
	.unlocked_ioctl = clip_ioctl,
};

static struct miscdevice clip_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-clip",
	.fops = &clip_fops,
	.mode = 0660,
};

static int clip_dev_up;

int fki_clip_init(void)
{
	int err = misc_register(&clip_dev);

	if (!err)
		clip_dev_up = 1;
	return err;
}

void fki_clip_exit(void)
{
	fki_clip_unregister();
	if (clip_dev_up) {
		misc_deregister(&clip_dev);
		clip_dev_up = 0;
	}
}

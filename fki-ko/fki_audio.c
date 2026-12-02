// SPDX-License-Identifier: GPL-2.0-only
/*
 * Zero-copy shared-memory audio device (/dev/xnu-audio) for hosted foreign kernels.
 *
 * The foreign kernel loader reserves a physically contiguous shared-memory
 * region inside the hosted DRAM carve-out and registers it via
 * fki_audio_register(). The Linux host daemon (tools/hosted/xnu-audiod) mmaps
 * /dev/xnu-audio read-write directly onto those physical pages (zero copy),
 * while the macOS CoreAudio HAL plugin maps the same pages through kexts/XnuAudio.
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

struct xnu_audio_info {
	__u64 size;		/* total mmap-able shared ring size in bytes */
	__u64 seq;		/* monotonic wake counter */
	__u32 flags;		/* bit 0: active */
	__u32 reserved;
};

#define XNU_AUDIO_FLAG_ACTIVE	(1U << 0)
#define XNU_AUDIO_GET_INFO	_IOR('A', 1, struct xnu_audio_info)

struct fki_audio_state {
	fki_u64 pa;
	unsigned long size;
	int active;
};

struct fki_audio_file {
	u64 last_seq;
};

static DEFINE_SPINLOCK(audio_lock);
static DECLARE_WAIT_QUEUE_HEAD(audio_waitq);
static struct fki_audio_state audio_st;
static atomic64_t audio_seq = ATOMIC64_INIT(0);

int fki_audio_register(fki_u64 pa, unsigned long size)
{
	unsigned long flags;
	unsigned long aligned_size;

	if (!pa || (pa & ~PAGE_MASK) || !size)
		return -EINVAL;
	aligned_size = PAGE_ALIGN(size);
	spin_lock_irqsave(&audio_lock, flags);
	audio_st.pa = pa;
	audio_st.size = aligned_size;
	audio_st.active = 1;
	spin_unlock_irqrestore(&audio_lock, flags);
	atomic64_inc(&audio_seq);
	wake_up_interruptible(&audio_waitq);
	pr_info("fki: /dev/xnu-audio registered (size=%lu, pa=0x%llx)\n",
		aligned_size, (unsigned long long)pa);
	return 0;
}
EXPORT_SYMBOL(fki_audio_register);

void fki_audio_unregister(void)
{
	unsigned long flags;

	spin_lock_irqsave(&audio_lock, flags);
	audio_st.active = 0;
	audio_st.pa = 0;
	audio_st.size = 0;
	spin_unlock_irqrestore(&audio_lock, flags);
	atomic64_inc(&audio_seq);
	wake_up_interruptible(&audio_waitq);
}
EXPORT_SYMBOL(fki_audio_unregister);

/* Callable from inside fki_enter() with IRQs disabled. */
void fki_audio_notify(void)
{
	atomic64_inc(&audio_seq);
	if (wq_has_sleeper(&audio_waitq))
		wake_up_interruptible(&audio_waitq);
}
EXPORT_SYMBOL(fki_audio_notify);

static int audio_open(struct inode *ino, struct file *f)
{
	struct fki_audio_file *af = kzalloc(sizeof(*af), GFP_KERNEL);

	if (!af)
		return -ENOMEM;
	af->last_seq = (u64)atomic64_read(&audio_seq);
	f->private_data = af;
	return 0;
}

static int audio_release(struct inode *ino, struct file *f)
{
	kfree(f->private_data);
	return 0;
}

static int audio_mmap(struct file *f, struct vm_area_struct *vma)
{
	unsigned long flags;
	fki_u64 pa;
	unsigned long sz;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;

	spin_lock_irqsave(&audio_lock, flags);
	if (!audio_st.active) {
		spin_unlock_irqrestore(&audio_lock, flags);
		return -ENODEV;
	}
	pa = audio_st.pa;
	sz = audio_st.size;
	spin_unlock_irqrestore(&audio_lock, flags);

	if (off >= sz || len > sz - off)
		return -EINVAL;

	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND | VM_IO);
	return remap_pfn_range(vma, vma->vm_start,
			       (unsigned long)((pa + off) >> PAGE_SHIFT),
			       len, vma->vm_page_prot);
}

static __poll_t audio_poll(struct file *f, poll_table *wait)
{
	struct fki_audio_file *af = f->private_data;
	__poll_t mask = 0;
	u64 cur;

	poll_wait(f, &audio_waitq, wait);
	if (!READ_ONCE(audio_st.active))
		return EPOLLHUP;
	cur = (u64)atomic64_read(&audio_seq);
	if (cur != af->last_seq) {
		af->last_seq = cur;
		mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

static long audio_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fki_audio_file *af = f->private_data;

	if (cmd == XNU_AUDIO_GET_INFO) {
		struct xnu_audio_info info = {};
		unsigned long flags;

		spin_lock_irqsave(&audio_lock, flags);
		info.size = audio_st.size;
		info.flags = audio_st.active ? XNU_AUDIO_FLAG_ACTIVE : 0U;
		spin_unlock_irqrestore(&audio_lock, flags);
		info.seq = (u64)atomic64_read(&audio_seq);
		af->last_seq = info.seq;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	}
	return -ENOTTY;
}

static const struct file_operations audio_fops = {
	.owner = THIS_MODULE,
	.open = audio_open,
	.release = audio_release,
	.mmap = audio_mmap,
	.poll = audio_poll,
	.unlocked_ioctl = audio_ioctl,
};

static struct miscdevice audio_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-audio",
	.fops = &audio_fops,
	.mode = 0660,
};

static int audio_dev_up;

int fki_audio_init(void)
{
	int err = misc_register(&audio_dev);

	if (!err)
		audio_dev_up = 1;
	return err;
}

void fki_audio_exit(void)
{
	fki_audio_unregister();
	if (audio_dev_up) {
		misc_deregister(&audio_dev);
		audio_dev_up = 0;
	}
}

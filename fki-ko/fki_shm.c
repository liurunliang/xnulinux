// SPDX-License-Identifier: GPL-2.0-only
/*
 * Unified zero-copy shared-memory slot driver (FKI v6).
 *
 * Replaces the duplicated miscdevice boilerplate previously split across
 * fki_fb.c, fki_audio.c, and fki_clip.c with a single generic FKI_SHM_SLOTS
 * table. Exposes per-slot info/mmap/poll hooks to /dev/fki-bus (fki_bus.c)
 * and registers thin backward-compatible /dev/xnu-{fb,audio,clip} aliases
 * for legacy windowed-mode tools.
 */
#include "fki.h"
#include "fki_bus_uapi.h"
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

/* Legacy compat ioctl payloads for /dev/xnu-{fb,audio,clip} aliases. */
struct xnu_fb_info {
	__u32 width;
	__u32 height;
	__u32 stride;
	__u32 refresh_hz;
	__u32 native_width;
	__u32 native_height;
	__u32 scale_hint;
	__u32 flags;
	__u64 size;
	__u64 seq;
};
#define XNU_FB_GET_INFO		_IOR('F', 1, struct xnu_fb_info)
#define XNU_FB_WAIT_FRAME	_IOWR('F', 2, __u64)

struct xnu_simple_shm_info {
	__u64 size;
	__u64 seq;
	__u32 flags;
	__u32 reserved;
};
#define XNU_AUDIO_GET_INFO	_IOR('A', 1, struct xnu_simple_shm_info)
#define XNU_CLIP_GET_INFO	_IOR('C', 1, struct xnu_simple_shm_info)
#define XNU_CURSOR_GET_INFO	_IOR('R', 1, struct xnu_simple_shm_info)

struct fki_shm_pfn_vec {
	unsigned long ref;
	unsigned long npages;
	fki_u32 pfns[];
};

struct fki_shm_slot_st {
	spinlock_t lock;
	wait_queue_head_t waitq;
	atomic64_t seq;
	fki_u64 pa;
	struct fki_shm_pfn_vec *pfn_vec;
	unsigned long size;
	fki_u64 init_meta0;
	fki_u64 meta0;
	fki_u64 meta1;
	u32 flags;
};

static void shm_vec_free_work(void *arg)
{
	local_irq_enable();
	preempt_enable();
	kvfree(arg);
	preempt_disable();
	local_irq_disable();
}

static void shm_vec_put(struct fki_shm_pfn_vec *vec)
{
	if (!vec)
		return;
	if (__atomic_sub_fetch(&vec->ref, 1UL, __ATOMIC_ACQ_REL) != 0)
		return;
	if (irqs_disabled())
		fki_linux_runs_ext(shm_vec_free_work, vec);
	else
		kvfree(vec);
}

struct shm_alloc_pfns_req {
	const fki_u32 *src;
	unsigned long npages;
	struct fki_shm_pfn_vec *vec;
	int from_fki;
	int err;
};

static void shm_alloc_pfns_work(void *arg)
{
	struct shm_alloc_pfns_req *r = arg;
	const fki_u32 *src = r->src;
	unsigned long npages = r->npages;
	int from_fki = r->from_fki;
	struct fki_shm_pfn_vec *v;
	unsigned long i;
	int err = 0;

	if (npages > ((unsigned long)-1 - sizeof(*v)) / sizeof(fki_u32)) {
		r->err = -EINVAL;
		return;
	}
	if (from_fki) {
		local_irq_enable();
		preempt_enable();
	}
	v = kvcalloc(1, sizeof(*v) + npages * sizeof(fki_u32), GFP_KERNEL);
	if (from_fki) {
		preempt_disable();
		local_irq_disable();
	}
	if (!v) {
		r->err = -ENOMEM;
		return;
	}
	v->ref = 1UL;
	v->npages = npages;
	for (i = 0; i < npages; i++) {
		fki_u32 pfn = src[i];

		if (!pfn) {
			err = -EINVAL;
			break;
		}
		v->pfns[i] = pfn;
	}
	if (err) {
		if (from_fki) {
			local_irq_enable();
			preempt_enable();
		}
		kvfree(v);
		if (from_fki) {
			preempt_disable();
			local_irq_disable();
		}
		r->err = err;
		return;
	}
	r->vec = v;
	r->err = 0;
}

struct fki_shm_alias_file {
	unsigned int slot;
	fki_u64 last_seq;
};

static struct fki_shm_slot_st shm_slots[FKI_SHM_SLOTS];

static void shm_wake_fn(void *arg)
{
	wait_queue_head_t *wq = arg;

	wake_up_interruptible(wq);
}

static void shm_wake(struct fki_shm_slot_st *s)
{
	if (!wq_has_sleeper(&s->waitq))
		return;
	if (irqs_disabled())
		fki_wake_host(shm_wake_fn, &s->waitq);
	else
		wake_up_interruptible(&s->waitq);
}

int fki_shm_register(unsigned int slot, fki_u64 pa, unsigned long size,
		     fki_u64 meta0, fki_u64 meta1)
{
	struct fki_shm_slot_st *s;
	struct fki_shm_pfn_vec *old_vec;
	unsigned long flags;
	unsigned long aligned_size;

	if (slot >= FKI_SHM_SLOTS || !pa || (pa & ~PAGE_MASK) || !size)
		return -EINVAL;
	s = &shm_slots[slot];
	aligned_size = PAGE_ALIGN(size);

	spin_lock_irqsave(&s->lock, flags);
	old_vec = s->pfn_vec;
	s->pfn_vec = NULL;
	s->pa = pa;
	s->size = aligned_size;
	s->init_meta0 = meta0;
	s->meta0 = meta0;
	s->meta1 = meta1;
	s->flags = FKI_SHM_FLAG_ACTIVE;
	spin_unlock_irqrestore(&s->lock, flags);

	shm_vec_put(old_vec);
	atomic64_inc(&s->seq);
	shm_wake(s);
	fki_bus_note_shm(slot, 1, aligned_size, meta0, meta1);
	return 0;
}
EXPORT_SYMBOL(fki_shm_register);

int fki_shm_register_pfns(unsigned int slot, const fki_u32 *pfns, unsigned long npages,
			  fki_u64 meta0, fki_u64 meta1)
{
	struct shm_alloc_pfns_req req;
	struct fki_shm_slot_st *s;
	struct fki_shm_pfn_vec *old_vec;
	unsigned long flags;
	unsigned long aligned_size;

	if (slot >= FKI_SHM_SLOTS || !pfns || !npages ||
	    npages > ((unsigned long)-1 >> PAGE_SHIFT))
		return -EINVAL;

	req.src = pfns;
	req.npages = npages;
	req.vec = NULL;
	req.from_fki = irqs_disabled() ? 1 : 0;
	req.err = -EINVAL;
	if (req.from_fki)
		fki_linux_runs_ext(shm_alloc_pfns_work, &req);
	else
		shm_alloc_pfns_work(&req);
	if (req.err)
		return req.err;

	s = &shm_slots[slot];
	aligned_size = npages << PAGE_SHIFT;

	spin_lock_irqsave(&s->lock, flags);
	old_vec = s->pfn_vec;
	s->pa = 0;
	s->pfn_vec = req.vec;
	s->size = aligned_size;
	s->init_meta0 = meta0;
	s->meta0 = meta0;
	s->meta1 = meta1;
	s->flags = FKI_SHM_FLAG_ACTIVE;
	spin_unlock_irqrestore(&s->lock, flags);

	shm_vec_put(old_vec);
	atomic64_inc(&s->seq);
	shm_wake(s);
	fki_bus_note_shm(slot, 1, aligned_size, meta0, meta1);
	return 0;
}
EXPORT_SYMBOL(fki_shm_register_pfns);

void fki_shm_unregister(unsigned int slot)
{
	struct fki_shm_slot_st *s;
	struct fki_shm_pfn_vec *old_vec;
	unsigned long flags;

	if (slot >= FKI_SHM_SLOTS)
		return;
	s = &shm_slots[slot];

	spin_lock_irqsave(&s->lock, flags);
	old_vec = s->pfn_vec;
	s->pfn_vec = NULL;
	s->pa = 0;
	s->size = 0;
	s->init_meta0 = 0;
	s->meta0 = 0;
	s->meta1 = 0;
	s->flags = 0;
	spin_unlock_irqrestore(&s->lock, flags);

	shm_vec_put(old_vec);
	atomic64_inc(&s->seq);
	shm_wake(s);
	fki_bus_note_shm(slot, 0, 0, 0, 0);
}
EXPORT_SYMBOL(fki_shm_unregister);

static inline int shm_slot_is_fb(unsigned int slot)
{
	return slot == FKI_SHM_FB0 ||
	       (slot >= FKI_SHM_FB1 && slot < FKI_SHM_FB1 + (FKI_MAX_DISPLAYS - 1U));
}

void fki_shm_notify(unsigned int slot, fki_u64 arg0, fki_u64 arg1)
{
	struct fki_shm_slot_st *s;
	unsigned long flags;

	if (slot >= FKI_SHM_SLOTS)
		return;
	s = &shm_slots[slot];

	spin_lock_irqsave(&s->lock, flags);
	if (s->flags & FKI_SHM_FLAG_ACTIVE) {
		s->flags |= FKI_SHM_FLAG_NOTIFIED;
		if (shm_slot_is_fb(slot) && arg0 != 0) {
			u32 w = (u32)(arg0 >> 32);
			u32 h = (u32)(arg0 & 0xffffffffU);
			u32 stride = (u32)(arg1 & 0xffffffffU);

			if (w && h) {
				s->meta0 = arg0;
				if (stride)
					s->meta1 = ((fki_u64)stride << 32) | (s->meta1 & 0xffffffffULL);
			}
		} else if (!shm_slot_is_fb(slot) && (arg0 || arg1)) {
			s->meta0 = arg0;
			s->meta1 = arg1;
		}
	}
	spin_unlock_irqrestore(&s->lock, flags);

	atomic64_inc(&s->seq);
	shm_wake(s);
}
EXPORT_SYMBOL(fki_shm_notify);

fki_u64 fki_shm_current_seq(unsigned int slot)
{
	if (slot >= FKI_SHM_SLOTS)
		return 0;
	return (fki_u64)atomic64_read(&shm_slots[slot].seq);
}

int fki_shm_get_info(unsigned int slot, struct fki_bus_uapi_shm_info *out)
{
	struct fki_shm_slot_st *s;
	unsigned long flags;

	if (slot >= FKI_SHM_SLOTS || !out)
		return -EINVAL;
	s = &shm_slots[slot];
	memset(out, 0, sizeof(*out));
	spin_lock_irqsave(&s->lock, flags);
	out->slot = slot;
	out->flags = s->flags;
	out->size = s->size;
	out->meta0 = s->meta0;
	out->meta1 = s->meta1;
	out->init_meta0 = s->init_meta0;
	spin_unlock_irqrestore(&s->lock, flags);
	out->seq = (fki_u64)atomic64_read(&s->seq);
	return 0;
}

int fki_shm_mmap_slot(unsigned int slot, struct vm_area_struct *vma)
{
	struct fki_shm_slot_st *s;
	struct fki_shm_pfn_vec *vec;
	unsigned long flags;
	fki_u64 pa;
	unsigned long sz;
	unsigned long off = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;
	unsigned long first_pg, nr_pg, i = 0;
	int err = 0;

	if (slot >= FKI_SHM_SLOTS)
		return -EINVAL;
	s = &shm_slots[slot];

	spin_lock_irqsave(&s->lock, flags);
	if (!(s->flags & FKI_SHM_FLAG_ACTIVE)) {
		spin_unlock_irqrestore(&s->lock, flags);
		return -ENODEV;
	}
	pa = s->pa;
	sz = s->size;
	vec = s->pfn_vec;
	if (vec)
		__atomic_add_fetch(&vec->ref, 1UL, __ATOMIC_RELAXED);
	spin_unlock_irqrestore(&s->lock, flags);

	if (off >= sz || len > sz - off) {
		shm_vec_put(vec);
		return -EINVAL;
	}

	vm_flags_set(vma, VM_DONTDUMP | VM_DONTEXPAND | VM_IO);
	if (!vec)
		return remap_pfn_range(vma, vma->vm_start,
				       (unsigned long)((pa + off) >> PAGE_SHIFT),
				       len, vma->vm_page_prot);

	if ((off & ~PAGE_MASK) || (len & ~PAGE_MASK) || !len) {
		shm_vec_put(vec);
		return -EINVAL;
	}
	first_pg = off >> PAGE_SHIFT;
	nr_pg = len >> PAGE_SHIFT;
	if (first_pg > vec->npages || nr_pg > vec->npages - first_pg) {
		shm_vec_put(vec);
		return -EINVAL;
	}
	while (i < nr_pg) {
		unsigned long run_pfn = vec->pfns[first_pg + i];
		unsigned long run = 1;

		while (i + run < nr_pg &&
		       vec->pfns[first_pg + i + run] == run_pfn + run)
			run++;
		err = remap_pfn_range(vma, vma->vm_start + (i << PAGE_SHIFT),
				      run_pfn, run << PAGE_SHIFT, vma->vm_page_prot);
		if (err)
			break;
		i += run;
	}
	shm_vec_put(vec);
	return err;
}

unsigned int fki_shm_poll_slot(unsigned int slot, struct file *f,
			       struct poll_table_struct *wait, fki_u64 *last_seq)
{
	struct fki_shm_slot_st *s;
	__poll_t mask = 0;
	fki_u64 cur;

	if (slot >= FKI_SHM_SLOTS)
		return EPOLLERR;
	s = &shm_slots[slot];
	poll_wait(f, &s->waitq, wait);
	if (!(READ_ONCE(s->flags) & FKI_SHM_FLAG_ACTIVE))
		return EPOLLHUP;
	cur = (fki_u64)atomic64_read(&s->seq);
	if (cur != *last_seq) {
		*last_seq = cur;
		mask |= EPOLLIN | EPOLLRDNORM;
	}
	return mask;
}

/* ---- Thin backward-compatible aliases: /dev/xnu-fb, /dev/xnu-audio, /dev/xnu-clip ---- */

#define SHM_ALIAS_CNT 4U
static struct miscdevice shm_alias_devs[SHM_ALIAS_CNT];
static int shm_alias_up[SHM_ALIAS_CNT];
static const char *const shm_alias_names[SHM_ALIAS_CNT] = {
	"xnu-fb", "xnu-audio", "xnu-clip", "xnu-cursor"
};
static const unsigned int shm_alias_slots[SHM_ALIAS_CNT] = {
	FKI_SHM_FB, FKI_SHM_AUDIO, FKI_SHM_CLIP, FKI_SHM_CURSOR
};

static int shm_alias_open(struct inode *ino, struct file *f)
{
	struct miscdevice *m = f->private_data;
	struct fki_shm_alias_file *af;
	unsigned int slot;

	(void)ino;
	if (m < shm_alias_devs || m >= shm_alias_devs + SHM_ALIAS_CNT)
		return -ENODEV;
	slot = shm_alias_slots[(unsigned int)(m - shm_alias_devs)];
	if (slot == FKI_SHM_CURSOR && (f->f_flags & O_ACCMODE) != O_RDONLY)
		return -EACCES;
	af = kzalloc(sizeof(*af), GFP_KERNEL);
	if (!af)
		return -ENOMEM;
	af->slot = slot;
	af->last_seq = fki_shm_current_seq(slot);
	f->private_data = af;
	return 0;
}

static int shm_alias_release(struct inode *ino, struct file *f)
{
	(void)ino;
	kfree(f->private_data);
	return 0;
}

static int shm_alias_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct fki_shm_alias_file *af = f->private_data;

	if (af->slot == FKI_SHM_CURSOR) {
		if (vma->vm_flags & VM_WRITE)
			return -EACCES;
		vm_flags_clear(vma, VM_MAYWRITE);
	}
	return fki_shm_mmap_slot(af->slot, vma);
}

static __poll_t shm_alias_poll(struct file *f, poll_table *wait)
{
	struct fki_shm_alias_file *af = f->private_data;

	return fki_shm_poll_slot(af->slot, f, wait, &af->last_seq);
}

static long shm_alias_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fki_shm_alias_file *af = f->private_data;
	struct fki_bus_uapi_shm_info sh;

	if (af->slot == FKI_SHM_FB && cmd == XNU_FB_GET_INFO) {
		struct xnu_fb_info fb = {};

		fki_shm_get_info(FKI_SHM_FB, &sh);
		fb.width = (u32)(sh.meta0 >> 32);
		fb.height = (u32)(sh.meta0 & 0xffffffffU);
		fb.stride = (u32)(sh.meta1 >> 32);
		fb.scale_hint = (u32)((sh.meta1 >> 16) & 0xffffU);
		fb.refresh_hz = (u32)(sh.meta1 & 0xffffU);
		fb.native_width = (u32)(sh.init_meta0 >> 32);
		fb.native_height = (u32)(sh.init_meta0 & 0xffffffffU);
		fb.flags = sh.flags;
		fb.size = sh.size;
		fb.seq = sh.seq;
		af->last_seq = sh.seq;
		return copy_to_user((void __user *)arg, &fb, sizeof(fb)) ? -EFAULT : 0;
	}
	if (af->slot == FKI_SHM_FB && cmd == XNU_FB_WAIT_FRAME) {
		__u64 since = 0, cur;
		struct fki_shm_slot_st *s = &shm_slots[FKI_SHM_FB];
		int err;

		if (copy_from_user(&since, (void __user *)arg, sizeof(since)))
			return -EFAULT;
		err = wait_event_interruptible(s->waitq,
			(u64)atomic64_read(&s->seq) != since ||
			!(READ_ONCE(s->flags) & FKI_SHM_FLAG_ACTIVE));
		if (err)
			return err;
		cur = (u64)atomic64_read(&s->seq);
		af->last_seq = cur;
		return copy_to_user((void __user *)arg, &cur, sizeof(cur)) ? -EFAULT : 0;
	}
	if ((af->slot == FKI_SHM_AUDIO && cmd == XNU_AUDIO_GET_INFO) ||
	    (af->slot == FKI_SHM_CLIP && cmd == XNU_CLIP_GET_INFO) ||
	    (af->slot == FKI_SHM_CURSOR && cmd == XNU_CURSOR_GET_INFO)) {
		struct xnu_simple_shm_info si = {};

		fki_shm_get_info(af->slot, &sh);
		si.size = sh.size;
		si.seq = sh.seq;
		si.flags = sh.flags & FKI_SHM_FLAG_ACTIVE;
		af->last_seq = sh.seq;
		return copy_to_user((void __user *)arg, &si, sizeof(si)) ? -EFAULT : 0;
	}
	return -ENOTTY;
}

static const struct file_operations shm_alias_fops = {
	.owner = THIS_MODULE,
	.open = shm_alias_open,
	.release = shm_alias_release,
	.mmap = shm_alias_mmap,
	.poll = shm_alias_poll,
	.unlocked_ioctl = shm_alias_ioctl,
};

int fki_shm_init(void)
{
	unsigned int i;

	for (i = 0; i < FKI_SHM_SLOTS; i++) {
		spin_lock_init(&shm_slots[i].lock);
		init_waitqueue_head(&shm_slots[i].waitq);
		atomic64_set(&shm_slots[i].seq, 0);
		shm_slots[i].pa = 0;
		shm_slots[i].pfn_vec = NULL;
		shm_slots[i].size = 0;
		shm_slots[i].init_meta0 = 0;
		shm_slots[i].meta0 = 0;
		shm_slots[i].meta1 = 0;
		shm_slots[i].flags = 0;
	}
	for (i = 0; i < SHM_ALIAS_CNT; i++) {
		shm_alias_devs[i].minor = MISC_DYNAMIC_MINOR;
		shm_alias_devs[i].name = shm_alias_names[i];
		shm_alias_devs[i].fops = &shm_alias_fops;
		shm_alias_devs[i].mode = (shm_alias_slots[i] == FKI_SHM_CURSOR) ? 0444 : 0660;
		if (misc_register(&shm_alias_devs[i]) == 0)
			shm_alias_up[i] = 1;
		else
			shm_alias_up[i] = 0;
	}
	return 0;
}

void fki_shm_exit(void)
{
	unsigned int i;

	for (i = 0; i < FKI_SHM_SLOTS; i++)
		fki_shm_unregister(i);
	for (i = 0; i < SHM_ALIAS_CNT; i++) {
		if (shm_alias_up[i]) {
			misc_deregister(&shm_alias_devs[i]);
			shm_alias_up[i] = 0;
		}
	}
}

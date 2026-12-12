// SPDX-License-Identifier: GPL-2.0-only
/*
 * FKI-Bus: Unified kernel device bus (/dev/fki-bus) for FKI v6.
 *
 * Converges:
 *  - Device Table (fixed-size plain-integer directory with monotonic generation)
 *  - Event-driven HID input ring (raises FKI_EVENT_INPUT; /dev/xnu-input alias)
 *  - Host-pushed power/backlight/lid telemetry (raises FKI_EVENT_POWER; zero
 *    kernel-space sysfs filp_open) + guest->host backlight request wakeup
 *  - Multi-slot (0..7) hotplug external block storage (raises FKI_EVENT_BUS |
 *    FKI_EVENT_EXTDISK)
 *  - Per-fd SHM slot binding (FKI_BUS_BIND_SHM -> fki_shm.c mmap/poll/info)
 */
#include "fki.h"
#include "fki_bus_uapi.h"
#include "fki_internal.h"
#include <linux/atomic.h>
#include <linux/falloc.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

/* ---- Device table & power/backlight state ---- */

static DEFINE_RAW_SPINLOCK(bus_lock);
static struct fki_bus_dev bus_devs[FKI_BUS_MAX_DEVS];
static u32 bus_table_gen = 1;

static struct fki_bus_power bus_power;
static struct fki_bus_backlight bus_backlight;
static struct fki_bus_telemetry bus_telem;
static u64 bus_telem_last_ns;
static u64 bus_telem_req_ns;
#define BUS_TELEM_STALE_NS 2000000000ULL /* on-demand refresh throttle: 2 seconds */
static u32 bus_bl_req_pending;
static u32 bus_bl_req_val;
static u32 bus_bl_req_max;

/* Multi-display state (0..3) and zero-copy DMA-BUF present state. */
#define BUS_DMABUF_MAX 32U
struct bus_dmabuf_entry {
	u32 surface_id;
	u32 width;
	u32 height;
};
struct bus_disp_present_entry {
	u32 surf_id;
	u32 width;
	u32 height;
	u64 seq;
};
static struct fki_bus_display bus_displays[FKI_MAX_DISPLAYS];
static struct bus_dmabuf_entry bus_dmabufs[BUS_DMABUF_MAX];
static struct bus_disp_present_entry bus_disp_present[FKI_MAX_DISPLAYS];
static u32 bus_disp_present_mask;

_Static_assert(FKI_BUS_UAPI_GPU_CLIENTS == FKI_BUS_GPU_CLIENTS, "GPU client bitmap size mismatch");
static u32 bus_gpu_ready[FKI_BUS_GPU_READY_WORDS];

static DECLARE_WAIT_QUEUE_HEAD(bus_waitq);
static atomic64_t bus_host_ev_seq = ATOMIC64_INIT(0);
static u32 bus_host_events;

static void bus_wake_fn(void *arg)
{
	(void)arg;
	wake_up_interruptible(&bus_waitq);
}

static void bus_wake_host(u32 ev_bits)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&bus_lock, flags);
	bus_host_events |= ev_bits;
	raw_spin_unlock_irqrestore(&bus_lock, flags);
	atomic64_inc(&bus_host_ev_seq);
	if (!wq_has_sleeper(&bus_waitq))
		return;
	if (irqs_disabled())
		fki_wake_host(bus_wake_fn, NULL);
	else
		wake_up_interruptible(&bus_waitq);
}

static int bus_dev_upsert_locked(u32 type, u32 unit, u32 dev_flags,
				 u32 shm_slot, u32 chan, u64 arg0, u64 arg1)
{
	int free_idx = -1;
	int idx = -1;
	int i;

	if (type == FKI_DEV_NONE)
		return -EINVAL;
	for (i = 0; i < FKI_BUS_MAX_DEVS; i++) {
		if (bus_devs[i].type == type && bus_devs[i].unit == unit) {
			idx = i;
			break;
		}
		if (bus_devs[i].type == FKI_DEV_NONE && free_idx < 0)
			free_idx = i;
	}
	if (idx < 0) {
		if (!(dev_flags & FKI_DEV_FLAG_PRESENT))
			return 0;
		if (free_idx < 0)
			return -ENOSPC;
		idx = free_idx;
		memset(&bus_devs[idx], 0, sizeof(bus_devs[idx]));
		bus_devs[idx].type = type;
		bus_devs[idx].unit = unit;
	}
	if (bus_devs[idx].flags == dev_flags &&
	    bus_devs[idx].shm_slot == shm_slot &&
	    bus_devs[idx].chan == chan &&
	    bus_devs[idx].arg0 == arg0 &&
	    bus_devs[idx].arg1 == arg1)
		return 0;

	bus_devs[idx].flags = dev_flags;
	bus_devs[idx].shm_slot = shm_slot;
	bus_devs[idx].chan = chan;
	bus_devs[idx].arg0 = arg0;
	bus_devs[idx].arg1 = arg1;
	bus_devs[idx].generation++;
	bus_table_gen++;
	return 1;
}

void fki_bus_note_shm(unsigned int slot, int active, fki_u64 size, fki_u64 meta0, fki_u64 meta1)
{
	unsigned long flags;
	u32 type = FKI_DEV_NONE;
	u32 unit = 0;
	u32 dev_flags = active ? (FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE) : 0U;
	int changed;
	int is_fb = 0;

	if (slot == FKI_SHM_FB0) {
		type = FKI_DEV_DISPLAY;
		unit = 0;
		is_fb = 1;
	} else if (slot >= FKI_SHM_FB1 && slot < FKI_SHM_FB1 + (FKI_MAX_DISPLAYS - 1U)) {
		type = FKI_DEV_DISPLAY;
		unit = 1U + (slot - FKI_SHM_FB1);
		is_fb = 1;
	} else if (slot == FKI_SHM_AUDIO) {
		type = FKI_DEV_AUDIO;
	} else if (slot == FKI_SHM_CLIP) {
		type = FKI_DEV_CLIPBOARD;
	} else {
		return;
	}

	raw_spin_lock_irqsave(&bus_lock, flags);
	changed = bus_dev_upsert_locked(type, unit, dev_flags, slot, FKI_BUS_NONE,
					is_fb ? meta0 : size,
					is_fb ? meta1 : 0);
	raw_spin_unlock_irqrestore(&bus_lock, flags);
	if (changed > 0)
		fki_event_raise(FKI_EVENT_BUS);
}

/* ---- Event-driven HID input ring (8-byte evdev tuples) ---- */

#define BUS_INPUT_RING_BYTES (2048U * 8U)
#define BUS_INPUT_RING_MASK  (BUS_INPUT_RING_BYTES - 1U)

static DEFINE_RAW_SPINLOCK(input_lock);
static u8 input_ring[BUS_INPUT_RING_BYTES];
static u64 input_head;
static u64 input_tail;

static void bus_input_reset(void)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&input_lock, flags);
	WRITE_ONCE(input_head, 0);
	WRITE_ONCE(input_tail, 0);
	raw_spin_unlock_irqrestore(&input_lock, flags);
}

static size_t bus_input_push_kernel(const u8 *src, size_t bytes)
{
	unsigned long flags;
	u64 used;
	unsigned int pos, first;

	bytes &= ~7UL;
	if (!bytes)
		return 0;
	if (bytes > BUS_INPUT_RING_BYTES) {
		src += bytes - BUS_INPUT_RING_BYTES;
		bytes = BUS_INPUT_RING_BYTES;
	}
	raw_spin_lock_irqsave(&input_lock, flags);
	used = input_head - input_tail;
	if (used + bytes > BUS_INPUT_RING_BYTES) {
		u64 drop = ((used + bytes - BUS_INPUT_RING_BYTES) + 7ULL) & ~7ULL;
		if (drop > used)
			drop = used;
		WRITE_ONCE(input_tail, input_tail + drop);
	}
	pos = (unsigned int)(input_head & BUS_INPUT_RING_MASK);
	first = min_t(unsigned int, (unsigned int)bytes, BUS_INPUT_RING_BYTES - pos);
	memcpy(input_ring + pos, src, first);
	if (first < (unsigned int)bytes)
		memcpy(input_ring, src + first, (unsigned int)bytes - first);
	WRITE_ONCE(input_head, input_head + bytes);
	raw_spin_unlock_irqrestore(&input_lock, flags);
	fki_event_raise(FKI_EVENT_INPUT);
	return bytes;
}

static ssize_t bus_input_push_user(const char __user *ubuf, size_t count)
{
	u8 tmp[512];
	size_t aligned = count & ~7UL;
	size_t done = 0;

	if (!aligned)
		return 0;
	while (done < aligned) {
		size_t chunk = min(aligned - done, sizeof(tmp));

		if (copy_from_user(tmp, ubuf + done, chunk))
			return done ? (ssize_t)done : -EFAULT;
		bus_input_push_kernel(tmp, chunk);
		done += chunk;
	}
	return (ssize_t)done;
}

static long bus_input_read(void *buf, unsigned long len)
{
	unsigned long flags;
	u64 avail, take;
	unsigned int pos, first;

	if (!buf || len < 8)
		return 0;
	if (READ_ONCE(input_head) == READ_ONCE(input_tail))
		return 0;

	raw_spin_lock_irqsave(&input_lock, flags);
	avail = input_head - input_tail;
	take = min_t(u64, avail, (u64)(len & ~7UL));
	if (take >= 8) {
		pos = (unsigned int)(input_tail & BUS_INPUT_RING_MASK);
		first = min_t(unsigned int, (unsigned int)take, BUS_INPUT_RING_BYTES - pos);
		memcpy(buf, input_ring + pos, first);
		if (first < (unsigned int)take)
			memcpy((u8 *)buf + first, input_ring, (unsigned int)take - first);
		WRITE_ONCE(input_tail, input_tail + take);
	} else {
		take = 0;
	}
	raw_spin_unlock_irqrestore(&input_lock, flags);
	return (long)take;
}

/* ---- Multi-slot (0..7) hotplug external block storage ---- */

struct bus_extdisk_slot {
	struct file *file;
	u64 size;
	u32 generation;
	u32 readonly;
	u32 present;
	u32 ejected;
	int active_io;
	char path[FKI_BUS_PATH_MAX];
	char vendor[16];
	char model[32];
};

static DEFINE_MUTEX(extdisk_op_mtx);
static DEFINE_SPINLOCK(extdisk_lock);
static DECLARE_WAIT_QUEUE_HEAD(extdisk_io_wq);
static struct bus_extdisk_slot extdisks[FKI_EXTDISK_SLOTS];

static void extdisk_publish_slot(u32 slot, u32 present, u32 ro, u64 size, u32 gen)
{
	unsigned long flags;
	u32 dev_flags = present ? (FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE |
				   (ro ? FKI_DEV_FLAG_READONLY : 0U)) : 0U;

	raw_spin_lock_irqsave(&bus_lock, flags);
	bus_dev_upsert_locked(FKI_DEV_EXTDISK, slot, dev_flags, FKI_BUS_NONE, FKI_BUS_NONE,
			      present ? size : 0ULL, (u64)gen);
	raw_spin_unlock_irqrestore(&bus_lock, flags);
	fki_event_raise(FKI_EVENT_BUS | FKI_EVENT_EXTDISK);
}

static int extdisk_detach_slot_locked(u32 slot, int by_guest)
{
	struct bus_extdisk_slot *s;
	struct file *old = NULL;
	unsigned long flags;
	u32 gen;

	if (slot >= FKI_EXTDISK_SLOTS)
		return -EINVAL;
	s = &extdisks[slot];

	spin_lock_irqsave(&extdisk_lock, flags);
	if (!s->present && !s->file) {
		spin_unlock_irqrestore(&extdisk_lock, flags);
		return 0;
	}
	s->present = 0;
	s->size = 0;
	s->readonly = 0;
	s->ejected = by_guest ? 1U : 0U;
	s->generation++;
	gen = s->generation;
	s->path[0] = '\0';
	s->vendor[0] = '\0';
	s->model[0] = '\0';
	spin_unlock_irqrestore(&extdisk_lock, flags);

	wait_event(extdisk_io_wq, READ_ONCE(s->active_io) == 0);

	spin_lock_irqsave(&extdisk_lock, flags);
	old = s->file;
	s->file = NULL;
	spin_unlock_irqrestore(&extdisk_lock, flags);

	if (old)
		filp_close(old, NULL);

	extdisk_publish_slot(slot, 0, 0, 0, gen);
	if (by_guest)
		bus_wake_host(FKI_BUS_HOST_EV_EXTDISK);
	return 0;
}

static int extdisk_attach_slot(struct fki_bus_uapi_extdisk_attach *req)
{
	struct file *f;
	u64 sz;
	u32 ro = req->readonly ? 1U : 0U;
	u32 slot = req->slot;
	u32 gen;
	unsigned long flags;
	int err = 0;

	req->path[FKI_BUS_PATH_MAX - 1] = '\0';
	if (!req->path[0])
		return -EINVAL;

	f = filp_open(req->path, (ro ? O_RDONLY : O_RDWR) | O_LARGEFILE, 0);
	if (IS_ERR(f) && !ro && (PTR_ERR(f) == -EROFS || PTR_ERR(f) == -EACCES)) {
		ro = 1U;
		f = filp_open(req->path, O_RDONLY | O_LARGEFILE, 0);
	}
	if (IS_ERR(f))
		return (int)PTR_ERR(f);

	sz = (u64)i_size_read(f->f_mapping->host);
	if (sz < 8192ULL) {
		filp_close(f, NULL);
		return -EINVAL;
	}

	mutex_lock(&extdisk_op_mtx);
	if (slot == FKI_BUS_AUTO_SLOT) {
		u32 i;

		for (i = 0; i < FKI_EXTDISK_SLOTS; i++) {
			if (!READ_ONCE(extdisks[i].present)) {
				slot = i;
				break;
			}
		}
		if (slot == FKI_BUS_AUTO_SLOT) {
			mutex_unlock(&extdisk_op_mtx);
			filp_close(f, NULL);
			return -ENOSPC;
		}
	} else if (slot >= FKI_EXTDISK_SLOTS) {
		mutex_unlock(&extdisk_op_mtx);
		filp_close(f, NULL);
		return -EINVAL;
	}

	if (READ_ONCE(extdisks[slot].present) || extdisks[slot].file)
		extdisk_detach_slot_locked(slot, 0);

	spin_lock_irqsave(&extdisk_lock, flags);
	extdisks[slot].file = f;
	extdisks[slot].size = sz;
	extdisks[slot].readonly = ro;
	extdisks[slot].present = 1U;
	extdisks[slot].ejected = 0U;
	extdisks[slot].generation++;
	gen = extdisks[slot].generation;
	strscpy(extdisks[slot].path, req->path, sizeof(extdisks[slot].path));
	req->vendor[sizeof(req->vendor) - 1] = '\0';
	req->model[sizeof(req->model) - 1] = '\0';
	strscpy(extdisks[slot].vendor, req->vendor, sizeof(extdisks[slot].vendor));
	strscpy(extdisks[slot].model, req->model, sizeof(extdisks[slot].model));
	spin_unlock_irqrestore(&extdisk_lock, flags);

	extdisk_publish_slot(slot, 1U, ro, sz, gen);
	mutex_unlock(&extdisk_op_mtx);

	req->slot = slot;
	req->readonly = ro;
	req->generation = gen;
	req->size = sz;
	pr_info("fki-bus: extdisk[%u] attached %s (%llu MiB, ro=%u, gen=%u)\n",
		slot, req->path, (unsigned long long)(sz >> 20), ro, gen);
	return err;
}

static struct file *extdisk_get_file(u32 slot, int write, u64 *size_out)
{
	struct bus_extdisk_slot *s;
	struct file *f = NULL;
	unsigned long flags;

	if (slot >= FKI_EXTDISK_SLOTS)
		return NULL;
	s = &extdisks[slot];
	spin_lock_irqsave(&extdisk_lock, flags);
	if (s->present && s->file && (!write || !s->readonly)) {
		f = s->file;
		if (size_out)
			*size_out = s->size;
		s->active_io++;
	}
	spin_unlock_irqrestore(&extdisk_lock, flags);
	return f;
}

static void extdisk_put_file(u32 slot)
{
	struct bus_extdisk_slot *s = &extdisks[slot];
	unsigned long flags;
	int wake = 0;

	spin_lock_irqsave(&extdisk_lock, flags);
	if (s->active_io > 0)
		s->active_io--;
	if (s->active_io == 0 && !s->present)
		wake = 1;
	spin_unlock_irqrestore(&extdisk_lock, flags);
	if (wake)
		wake_up(&extdisk_io_wq);
}

/* Sleeping extdisk thunks run via fki_linux_runs_ext() on a Linux stack. */
struct bus_ext_io_args {
	u32 slot;
	int write;
	void *buf;
	unsigned long len;
	fki_u64 off;
	long ret;
};

static void extdisk_rw_thunk(void *p)
{
	struct bus_ext_io_args *a = p;
	u32 slot = a->slot;
	int write = a->write;
	void *buf = a->buf;
	unsigned long len = a->len;
	fki_u64 off = a->off;
	u64 sz = 0;
	struct file *f;
	long ret = 0;

	local_irq_enable();
	preempt_enable();

	f = extdisk_get_file(slot, write, &sz);
	if (!f) {
		ret = -ENXIO;
		goto out;
	}
	if (off >= sz) {
		ret = 0;
		goto put;
	}
	if (len > sz - off)
		len = (unsigned long)(sz - off);

	ret = fki_file_rw_unlocked(f, write, buf, len, off);
put:
	extdisk_put_file(slot);
out:
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

struct bus_disk_sg_args {
	u32 unit;
	int write;
	struct file *file;
	const struct fki_disk_sg_seg *segs;
	unsigned int nr_segs;
	fki_u64 off;
	long ret;
};

static noinline void disk_sg_thunk(void *p)
{
	struct bus_disk_sg_args *a = p;
	struct fki_disk_sg_seg segs[FKI_DISK_SG_MAX];
	u32 slot = a->unit;
	int write = a->write;
	struct file *f = a->file;
	unsigned int i, nr = a->nr_segs;
	fki_u64 off = a->off;
	u64 sz = 0;
	long ret;

	if (!nr || nr > FKI_DISK_SG_MAX) {
		a->ret = -EINVAL;
		return;
	}
	memcpy(segs, a->segs, (size_t)nr * sizeof(segs[0]));
	for (i = 0; i < nr; i++) {
		if (!segs[i].len) {
			a->ret = -EINVAL;
			return;
		}
	}

	local_irq_enable();
	preempt_enable();

	if (slot != FKI_BUS_NONE) {
		u64 rem, total = 0;
		unsigned int used = 0;

		f = extdisk_get_file(slot, write, &sz);
		if (!f) {
			ret = -ENXIO;
			goto out;
		}
		if (off >= sz) {
			ret = 0;
			goto put;
		}
		rem = sz - off;
		for (i = 0; i < nr && total < rem; i++) {
			if ((u64)segs[i].len > rem - total)
				segs[i].len = (fki_u32)(rem - total);
			total += segs[i].len;
			used++;
		}
		nr = used;
	} else if (!f) {
		ret = -EBADF;
		goto out;
	}

	ret = fki_file_rw_sg_unlocked(f, write, segs, nr, off);

put:
	if (slot != FKI_BUS_NONE)
		extdisk_put_file(slot);
out:
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

static void extdisk_sync_thunk(void *p)
{
	struct bus_ext_io_args *a = p;
	u32 slot = a->slot;
	struct file *f;
	long ret = -ENXIO;

	local_irq_enable();
	preempt_enable();
	f = extdisk_get_file(slot, 0, NULL);
	if (f) {
		ret = vfs_fsync(f, 0);
		extdisk_put_file(slot);
	}
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

static void extdisk_discard_thunk(void *p)
{
	struct bus_ext_io_args *a = p;
	u32 slot = a->slot;
	loff_t off = (loff_t)a->off;
	loff_t len = (loff_t)a->len;
	struct file *f;
	long ret = -ENXIO;

	local_irq_enable();
	preempt_enable();
	f = extdisk_get_file(slot, 1, NULL);
	if (f) {
		ret = vfs_fallocate(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len);
		if (ret == -EOPNOTSUPP || ret == -EINVAL)
			ret = 0;
		extdisk_put_file(slot);
	}
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

static void extdisk_eject_thunk(void *p)
{
	struct bus_ext_io_args *a = p;
	u32 slot = a->slot;
	long ret;

	local_irq_enable();
	preempt_enable();
	mutex_lock(&extdisk_op_mtx);
	ret = extdisk_detach_slot_locked(slot, 1);
	mutex_unlock(&extdisk_op_mtx);
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

/* ---- Foreign-kernel semantic entry point: fki_bus_op() ---- */

long fki_bus_op(struct fki_bus_req *req)
{
	unsigned long flags;

	if (!req)
		return -EINVAL;

	switch (req->op) {
	case FKI_BUS_OP_RESET:
		bus_input_reset();
		raw_spin_lock_irqsave(&bus_lock, flags);
		bus_bl_req_pending = 0;
		bus_host_events = 0;
		bus_disp_present_mask = 0;
		bus_telem_req_ns = 0;
		memset(bus_dmabufs, 0, sizeof(bus_dmabufs));
		memset(bus_disp_present, 0, sizeof(bus_disp_present));
		memset(bus_gpu_ready, 0, sizeof(bus_gpu_ready));
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		req->result = 0;
		return 0;

	case FKI_BUS_OP_TABLE_READ: {
		struct fki_bus_dev *dst = req->buf;
		unsigned int cap = (unsigned int)(req->len / sizeof(*dst));
		unsigned int n = 0;
		int i;

		if (!dst && cap) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		raw_spin_lock_irqsave(&bus_lock, flags);
		req->arg0 = bus_table_gen;
		for (i = 0; i < FKI_BUS_MAX_DEVS && n < cap; i++) {
			if (bus_devs[i].type != FKI_DEV_NONE)
				dst[n++] = bus_devs[i];
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		req->result = (fki_s64)n;
		return (long)n;
	}

	case FKI_BUS_OP_INPUT_READ:
		req->result = bus_input_read(req->buf, (unsigned long)req->len);
		return (long)req->result;

	case FKI_BUS_OP_POWER_READ: {
		struct fki_bus_power *dst = req->buf;

		if (!dst || req->len < sizeof(*dst)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		raw_spin_lock_irqsave(&bus_lock, flags);
		*dst = bus_power;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		req->result = 0;
		return 0;
	}

	case FKI_BUS_OP_BACKLIGHT_GET: {
		struct fki_bus_backlight *dst = req->buf;

		if (!dst || req->len < sizeof(*dst)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		raw_spin_lock_irqsave(&bus_lock, flags);
		*dst = bus_backlight;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		req->result = 0;
		return 0;
	}

	case FKI_BUS_OP_BACKLIGHT_SET: {
		u32 val = (u32)req->arg0;
		u32 max_scale = (u32)req->arg1;

		if (!max_scale) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		if (val > max_scale)
			val = max_scale;
		raw_spin_lock_irqsave(&bus_lock, flags);
		bus_bl_req_pending = 1U;
		bus_bl_req_val = val;
		bus_bl_req_max = max_scale;
		if (bus_backlight.present && bus_backlight.max_val > 0) {
			u64 scaled = ((u64)val * (u64)bus_backlight.max_val + (max_scale / 2U)) / max_scale;
			if (scaled > bus_backlight.max_val)
				scaled = bus_backlight.max_val;
			bus_backlight.current_val = (u32)scaled;
			bus_backlight.generation++;
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		bus_wake_host(FKI_BUS_HOST_EV_BACKLIGHT);
		req->result = 0;
		return 0;
	}

	case FKI_BUS_OP_EXTDISK_STATE: {
		struct fki_bus_extdisk *dst = req->buf;
		struct bus_extdisk_slot *s;

		/* Accept both legacy 24-byte callers and full 72-byte callers with vendor/model. */
		if (req->unit >= FKI_EXTDISK_SLOTS || !dst ||
		    req->len < offsetof(struct fki_bus_extdisk, vendor)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		s = &extdisks[req->unit];
		spin_lock_irqsave(&extdisk_lock, flags);
		dst->present = s->present;
		dst->size = s->present ? s->size : 0ULL;
		dst->generation = s->generation;
		dst->readonly = s->readonly;
		dst->reserved = 0;
		if (req->len >= sizeof(*dst)) {
			memset(dst->vendor, 0, sizeof(dst->vendor));
			memset(dst->model, 0, sizeof(dst->model));
			if (s->present) {
				strscpy(dst->vendor, s->vendor, sizeof(dst->vendor));
				strscpy(dst->model, s->model, sizeof(dst->model));
			}
		}
		spin_unlock_irqrestore(&extdisk_lock, flags);
		req->result = dst->present ? 1 : 0;
		return (long)req->result;
	}

	case FKI_BUS_OP_EXTDISK_RW: {
		struct bus_ext_io_args a;

		if (req->unit >= FKI_EXTDISK_SLOTS || (!req->buf && req->len)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		if (!req->len) {
			req->result = 0;
			return 0;
		}
		a.slot = req->unit;
		a.write = (req->flags & 1U) ? 1 : 0;
		a.buf = req->buf;
		a.len = (unsigned long)req->len;
		a.off = req->arg0;
		a.ret = -EIO;
		fki_linux_runs_ext(extdisk_rw_thunk, &a);
		req->result = a.ret;
		return a.ret;
	}

	case FKI_BUS_OP_EXTDISK_SYNC: {
		struct bus_ext_io_args a = { .slot = req->unit, .ret = -ENXIO };

		if (req->unit >= FKI_EXTDISK_SLOTS) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		fki_linux_runs_ext(extdisk_sync_thunk, &a);
		req->result = a.ret;
		return a.ret;
	}

	case FKI_BUS_OP_EXTDISK_EJECT: {
		struct bus_ext_io_args a = { .slot = req->unit, .ret = -ENXIO };

		if (req->unit >= FKI_EXTDISK_SLOTS) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		fki_linux_runs_ext(extdisk_eject_thunk, &a);
		req->result = a.ret;
		return a.ret;
	}

	case FKI_BUS_OP_EXTDISK_DISCARD: {
		struct bus_ext_io_args a = {
			.slot = req->unit,
			.off = req->arg0,
			.len = (unsigned long)req->arg1,
			.ret = -ENXIO,
		};

		if (req->unit >= FKI_EXTDISK_SLOTS) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		if (!req->arg1) {
			req->result = 0;
			return 0;
		}
		fki_linux_runs_ext(extdisk_discard_thunk, &a);
		req->result = a.ret;
		return a.ret;
	}

	case FKI_BUS_OP_SHM_NOTIFY:
		if (req->unit >= FKI_SHM_SLOTS) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		fki_shm_notify(req->unit, req->arg0, req->arg1);
		req->result = 0;
		return 0;

	case FKI_BUS_OP_DISPLAY_GET: {
		struct fki_bus_display *dst = req->buf;

		if (req->unit >= FKI_MAX_DISPLAYS || !dst || req->len < sizeof(*dst)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		raw_spin_lock_irqsave(&bus_lock, flags);
		*dst = bus_displays[req->unit];
		dst->unit = req->unit;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		req->result = 0;
		return 0;
	}

	case FKI_BUS_OP_DISPLAY_PRESENT: {
		u32 unit = req->unit;
		u32 w = (u32)(req->arg0 >> 32);
		u32 h = (u32)(req->arg0 & 0xffffffffU);
		u32 surf_id = (u32)(req->arg1 >> 32);
		int direct = 0;
		u32 i;

		if (unit >= FKI_MAX_DISPLAYS) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		if (surf_id != 0) {
			raw_spin_lock_irqsave(&bus_lock, flags);
			if ((bus_displays[unit].flags & FKI_DISPLAY_FLAG_DMABUF) != 0) {
				for (i = 0; i < BUS_DMABUF_MAX; i++) {
					if (bus_dmabufs[i].surface_id == surf_id) {
						bus_disp_present[unit].surf_id = surf_id;
						bus_disp_present[unit].width = w ? w : bus_dmabufs[i].width;
						bus_disp_present[unit].height = h ? h : bus_dmabufs[i].height;
						bus_disp_present[unit].seq = req->len;
						bus_disp_present_mask |= (1U << unit);
						direct = 1;
						break;
					}
				}
			}
			raw_spin_unlock_irqrestore(&bus_lock, flags);
		}
		if (direct)
			bus_wake_host(FKI_BUS_HOST_EV_DISPLAY);
		req->result = direct;
		return direct;
	}

	case FKI_BUS_OP_TELEM_READ: {
		struct fki_bus_telemetry *dst = req->buf;
		u64 now_ns;
		int need_refresh = 0;

		if (!dst || req->len < sizeof(*dst)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		now_ns = ktime_get_mono_fast_ns();
		raw_spin_lock_irqsave(&bus_lock, flags);
		*dst = bus_telem;
		if ((!bus_telem.generation || (now_ns - bus_telem_last_ns) >= BUS_TELEM_STALE_NS) &&
		    (!bus_telem_req_ns || (now_ns - bus_telem_req_ns) >= BUS_TELEM_STALE_NS)) {
			bus_telem_req_ns = now_ns ? now_ns : 1ULL;
			need_refresh = 1;
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		if (need_refresh)
			bus_wake_host(FKI_BUS_HOST_EV_TELEM);
		req->result = 0;
		return 0;
	}

	case FKI_BUS_OP_GPU_TAKE_READY: {
		if (!req->buf || req->len < sizeof(bus_gpu_ready)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		raw_spin_lock_irqsave(&bus_lock, flags);
		memcpy(req->buf, bus_gpu_ready, sizeof(bus_gpu_ready));
		memset(bus_gpu_ready, 0, sizeof(bus_gpu_ready));
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		req->result = 0;
		return 0;
	}

	case FKI_BUS_OP_DISK_SG: {
		struct bus_disk_sg_args a;
		unsigned int nr;

		if (!(req->flags & FKI_DISK_SG_KVA) || !req->buf || !req->len ||
		    (req->len % sizeof(struct fki_disk_sg_seg)) != 0) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		nr = (unsigned int)(req->len / sizeof(struct fki_disk_sg_seg));
		if (!nr || nr > FKI_DISK_SG_MAX) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		if (req->unit == FKI_BUS_NONE) {
			if (!(req->flags & FKI_DISK_SG_FILE) || !req->arg1) {
				req->result = -EINVAL;
				return -EINVAL;
			}
		} else if (req->unit >= FKI_EXTDISK_SLOTS ||
			   (req->flags & FKI_DISK_SG_FILE)) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		a.unit = req->unit;
		a.write = (req->flags & FKI_DISK_SG_WRITE) ? 1 : 0;
		a.file = (req->unit == FKI_BUS_NONE)
			? (struct file *)(unsigned long)req->arg1 : NULL;
		a.segs = (const struct fki_disk_sg_seg *)req->buf;
		a.nr_segs = nr;
		a.off = req->arg0;
		a.ret = -EIO;
		fki_linux_runs_ext(disk_sg_thunk, &a);
		req->result = a.ret;
		return a.ret;
	}

	case FKI_BUS_OP_NET_TX_BATCH:
	case FKI_BUS_OP_NET_RX_BATCH: {
		long r;

		if (!req->arg0 || !req->buf || !req->len ||
		    !req->arg1 || req->arg1 > FKI_NET_BATCH_MAX) {
			req->result = -EINVAL;
			return -EINVAL;
		}
		r = (req->op == FKI_BUS_OP_NET_TX_BATCH)
			? fki_net_tx_batch((const struct fki_net_frame_desc *)(unsigned long)req->arg0,
					   (unsigned int)req->arg1, req->buf,
					   (unsigned long)req->len)
			: fki_net_rx_batch((struct fki_net_frame_desc *)(unsigned long)req->arg0,
					   (unsigned int)req->arg1, req->buf,
					   (unsigned long)req->len);
		req->result = r;
		return r;
	}

	default:
		req->result = -ENOSYS;
		return -ENOSYS;
	}
}
EXPORT_SYMBOL(fki_bus_op);

/* ---- Userspace /dev/fki-bus file operations ---- */

enum fki_bus_fd_mode {
	BUS_FD_CONTROL = 0,
	BUS_FD_SHM     = 1,
};

struct fki_bus_file {
	enum fki_bus_fd_mode mode;
	unsigned int shm_slot;
	fki_u64 last_seq;
};

static int bus_open(struct inode *ino, struct file *f)
{
	struct fki_bus_file *bf = kzalloc(sizeof(*bf), GFP_KERNEL);

	(void)ino;
	if (!bf)
		return -ENOMEM;
	bf->mode = BUS_FD_CONTROL;
	bf->last_seq = (fki_u64)atomic64_read(&bus_host_ev_seq);
	f->private_data = bf;
	return 0;
}

static int bus_release(struct inode *ino, struct file *f)
{
	(void)ino;
	kfree(f->private_data);
	return 0;
}

static int bus_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct fki_bus_file *bf = f->private_data;

	if (bf->mode != BUS_FD_SHM)
		return -EINVAL;
	return fki_shm_mmap_slot(bf->shm_slot, vma);
}

static __poll_t bus_poll(struct file *f, poll_table *wait)
{
	struct fki_bus_file *bf = f->private_data;
	fki_u64 cur;

	if (bf->mode == BUS_FD_SHM)
		return fki_shm_poll_slot(bf->shm_slot, f, wait, &bf->last_seq);

	poll_wait(f, &bus_waitq, wait);
	cur = (fki_u64)atomic64_read(&bus_host_ev_seq);
	if (cur != bf->last_seq) {
		bf->last_seq = cur;
		return EPOLLIN | EPOLLRDNORM;
	}
	return 0;
}

static long bus_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct fki_bus_file *bf = f->private_data;
	unsigned long flags;

	switch (cmd) {
	case FKI_BUS_GET_INFO: {
		struct fki_bus_uapi_info info = {};

		raw_spin_lock_irqsave(&bus_lock, flags);
		info.table_gen = bus_table_gen;
		info.host_events = bus_host_events;
		bus_host_events = 0;
		raw_spin_unlock_irqrestore(&bus_lock, flags);

		info.version = FKI_BUS_UAPI_VERSION;
		info.fki_version = FKI_VERSION;
		info.max_devs = FKI_BUS_MAX_DEVS;
		info.max_shm_slots = FKI_SHM_SLOTS;
		info.max_extdisks = FKI_EXTDISK_SLOTS;
		info.max_chans = FKI_CHANNELS;
		info.host_ev_seq = (u64)atomic64_read(&bus_host_ev_seq);
		if (bf->mode == BUS_FD_CONTROL)
			bf->last_seq = info.host_ev_seq;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	}

	case FKI_BUS_DEV_LIST: {
		struct fki_bus_uapi_dev_list *list = kzalloc(sizeof(*list), GFP_KERNEL);
		int i, ret;

		if (!list)
			return -ENOMEM;
		raw_spin_lock_irqsave(&bus_lock, flags);
		list->generation = bus_table_gen;
		for (i = 0; i < FKI_BUS_MAX_DEVS; i++) {
			if (bus_devs[i].type != FKI_DEV_NONE) {
				struct fki_bus_uapi_dev *d = &list->devs[list->count++];

				d->type = bus_devs[i].type;
				d->unit = bus_devs[i].unit;
				d->flags = bus_devs[i].flags;
				d->generation = bus_devs[i].generation;
				d->shm_slot = bus_devs[i].shm_slot;
				d->chan = bus_devs[i].chan;
				d->arg0 = bus_devs[i].arg0;
				d->arg1 = bus_devs[i].arg1;
			}
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		ret = copy_to_user((void __user *)arg, list, sizeof(*list)) ? -EFAULT : 0;
		kfree(list);
		return ret;
	}

	case FKI_BUS_DEV_SET: {
		struct fki_bus_uapi_dev dev;
		int changed;

		if (copy_from_user(&dev, (void __user *)arg, sizeof(dev)))
			return -EFAULT;
		raw_spin_lock_irqsave(&bus_lock, flags);
		changed = bus_dev_upsert_locked(dev.type, dev.unit, dev.flags,
						dev.shm_slot, dev.chan, dev.arg0, dev.arg1);
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		if (changed < 0)
			return changed;
		if (changed > 0)
			fki_event_raise(FKI_EVENT_BUS);
		return 0;
	}

	case FKI_BUS_POWER_SET: {
		struct fki_bus_uapi_power p;
		int changed;

		if (copy_from_user(&p, (void __user *)arg, sizeof(p)))
			return -EFAULT;
		raw_spin_lock_irqsave(&bus_lock, flags);
		changed = (bus_power.generation == 0 ||
			   bus_power.ac_online != p.ac_online ||
			   bus_power.battery_present != p.battery_present ||
			   bus_power.charging != p.charging ||
			   bus_power.charged != p.charged ||
			   bus_power.capacity_pct != p.capacity_pct ||
			   bus_power.current_mah != p.current_mah ||
			   bus_power.max_mah != p.max_mah ||
			   bus_power.voltage_mv != p.voltage_mv ||
			   bus_power.amperage_ma != p.amperage_ma ||
			   bus_power.cycle_count != p.cycle_count ||
			   bus_power.time_remaining_min != p.time_remaining_min ||
			   bus_power.adapter_watts != p.adapter_watts ||
			   bus_power.lid_closed != p.lid_closed);
		if (changed) {
			bus_power.ac_online = p.ac_online;
			bus_power.battery_present = p.battery_present;
			bus_power.charging = p.charging;
			bus_power.charged = p.charged;
			bus_power.capacity_pct = p.capacity_pct;
			bus_power.current_mah = p.current_mah;
			bus_power.max_mah = p.max_mah;
			bus_power.voltage_mv = p.voltage_mv;
			bus_power.amperage_ma = p.amperage_ma;
			bus_power.cycle_count = p.cycle_count;
			bus_power.time_remaining_min = p.time_remaining_min;
			bus_power.adapter_watts = p.adapter_watts;
			bus_power.lid_closed = p.lid_closed;
			bus_power.generation++;
			bus_dev_upsert_locked(FKI_DEV_POWER, 0,
					      FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE,
					      FKI_BUS_NONE, FKI_BUS_NONE,
					      ((u64)p.ac_online << 32) | p.capacity_pct,
					      ((u64)p.lid_closed << 32) | bus_power.generation);
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		if (changed)
			fki_event_raise(FKI_EVENT_POWER | FKI_EVENT_BUS);
		return 0;
	}

	case FKI_BUS_BACKLIGHT_SET: {
		struct fki_bus_uapi_backlight bl;
		int changed;

		if (copy_from_user(&bl, (void __user *)arg, sizeof(bl)))
			return -EFAULT;
		raw_spin_lock_irqsave(&bus_lock, flags);
		changed = (bus_backlight.generation == 0 ||
			   bus_backlight.present != bl.present ||
			   bus_backlight.current_val != bl.current_val ||
			   bus_backlight.max_val != bl.max_val);
		if (changed) {
			bus_backlight.present = bl.present;
			bus_backlight.current_val = bl.current_val;
			bus_backlight.max_val = bl.max_val;
			bus_backlight.generation++;
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		if (changed)
			fki_event_raise(FKI_EVENT_POWER | FKI_EVENT_BUS);
		return 0;
	}

	case FKI_BUS_BACKLIGHT_TAKE_REQ: {
		struct fki_bus_uapi_backlight_req req = {};

		raw_spin_lock_irqsave(&bus_lock, flags);
		req.pending = bus_bl_req_pending;
		req.val = bus_bl_req_val;
		req.max_scale = bus_bl_req_max;
		bus_bl_req_pending = 0;
		bus_host_events &= ~FKI_BUS_HOST_EV_BACKLIGHT;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	}

	case FKI_BUS_EXTDISK_ATTACH: {
		struct fki_bus_uapi_extdisk_attach *req = kzalloc(sizeof(*req), GFP_KERNEL);
		int err;

		if (!req)
			return -ENOMEM;
		if (copy_from_user(req, (void __user *)arg, sizeof(*req))) {
			kfree(req);
			return -EFAULT;
		}
		err = extdisk_attach_slot(req);
		if (!err && copy_to_user((void __user *)arg, req, sizeof(*req)))
			err = -EFAULT;
		kfree(req);
		return err;
	}

	case FKI_BUS_EXTDISK_DETACH: {
		__u32 slot = 0;
		int err;

		if (copy_from_user(&slot, (void __user *)arg, sizeof(slot)))
			return -EFAULT;
		if (slot >= FKI_EXTDISK_SLOTS)
			return -EINVAL;
		mutex_lock(&extdisk_op_mtx);
		err = extdisk_detach_slot_locked(slot, 0);
		mutex_unlock(&extdisk_op_mtx);
		if (!err)
			pr_info("fki-bus: extdisk[%u] detached\n", slot);
		return err;
	}

	case FKI_BUS_EXTDISK_STATUS: {
		struct fki_bus_uapi_extdisk_status *st = kzalloc(sizeof(*st), GFP_KERNEL);
		struct bus_extdisk_slot *s;
		int ret;

		if (!st)
			return -ENOMEM;
		if (copy_from_user(st, (void __user *)arg, sizeof(*st))) {
			kfree(st);
			return -EFAULT;
		}
		if (st->slot >= FKI_EXTDISK_SLOTS) {
			kfree(st);
			return -EINVAL;
		}
		s = &extdisks[st->slot];
		spin_lock_irqsave(&extdisk_lock, flags);
		st->present = s->present;
		st->readonly = s->readonly;
		st->generation = s->generation;
		st->ejected = s->ejected;
		st->size = s->size;
		strscpy(st->path, s->path, sizeof(st->path));
		strscpy(st->vendor, s->vendor, sizeof(st->vendor));
		strscpy(st->model, s->model, sizeof(st->model));
		spin_unlock_irqrestore(&extdisk_lock, flags);
		ret = copy_to_user((void __user *)arg, st, sizeof(*st)) ? -EFAULT : 0;
		kfree(st);
		return ret;
	}

	case FKI_BUS_BIND_SHM: {
		__u32 slot = 0;

		if (copy_from_user(&slot, (void __user *)arg, sizeof(slot)))
			return -EFAULT;
		if (slot >= FKI_SHM_SLOTS)
			return -EINVAL;
		bf->mode = BUS_FD_SHM;
		bf->shm_slot = slot;
		bf->last_seq = fki_shm_current_seq(slot);
		return 0;
	}

	case FKI_BUS_SHM_INFO: {
		struct fki_bus_uapi_shm_info info;
		unsigned int slot;
		int err;

		if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
			return -EFAULT;
		slot = (bf->mode == BUS_FD_SHM) ? bf->shm_slot : info.slot;
		err = fki_shm_get_info(slot, &info);
		if (err)
			return err;
		if (bf->mode == BUS_FD_SHM)
			bf->last_seq = info.seq;
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ? -EFAULT : 0;
	}

	case FKI_BUS_INPUT_WRITE: {
		struct fki_bus_uapi_input req;
		ssize_t n;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (!req.count || req.count > 4096U)
			return -EINVAL;
		n = bus_input_push_user((const char __user *)(unsigned long)req.events_ptr,
					(size_t)req.count * 8UL);
		if (n < 0)
			return n;
		req.written = (u32)(n / 8L);
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	}

	case FKI_BUS_DISPLAY_SET: {
		struct fki_bus_uapi_display d;
		struct fki_bus_display *cur;
		int changed;

		if (copy_from_user(&d, (void __user *)arg, sizeof(d)))
			return -EFAULT;
		if (d.unit >= FKI_MAX_DISPLAYS)
			return -EINVAL;
		raw_spin_lock_irqsave(&bus_lock, flags);
		cur = &bus_displays[d.unit];
		changed = (cur->generation == 0 ||
			   cur->connected != d.connected ||
			   cur->width != d.width ||
			   cur->height != d.height ||
			   cur->refresh_hz != d.refresh_hz ||
			   cur->mm_width != d.mm_width ||
			   cur->mm_height != d.mm_height ||
			   cur->flags != d.flags);
		if (changed) {
			cur->unit = d.unit;
			cur->connected = d.connected ? 1U : 0U;
			cur->width = d.width;
			cur->height = d.height;
			cur->refresh_hz = d.refresh_hz;
			cur->mm_width = d.mm_width;
			cur->mm_height = d.mm_height;
			cur->flags = d.flags;
			cur->generation++;
			if (!cur->connected) {
				bus_disp_present_mask &= ~(1U << d.unit);
				bus_disp_present[d.unit].surf_id = 0;
			}
			bus_dev_upsert_locked(FKI_DEV_DISPLAY, d.unit,
					      cur->connected ? (FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE) : 0U,
					      FKI_SHM_FB_UNIT(d.unit), FKI_BUS_NONE,
					      ((u64)cur->width << 32) | cur->height,
					      ((u64)cur->flags << 32) | (cur->refresh_hz & 0xffffU));
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		if (changed)
			fki_event_raise(FKI_EVENT_DISPLAY | FKI_EVENT_BUS);
		return 0;
	}

	case FKI_BUS_DMABUF_STATE: {
		struct fki_bus_uapi_dmabuf_state st;
		u32 i;

		if (copy_from_user(&st, (void __user *)arg, sizeof(st)))
			return -EFAULT;
		raw_spin_lock_irqsave(&bus_lock, flags);
		if (st.surface_id == 0 && !st.present) {
			memset(bus_dmabufs, 0, sizeof(bus_dmabufs));
			bus_disp_present_mask = 0;
		} else if (st.surface_id != 0) {
			if (st.present) {
				int free_idx = -1;
				int found = -1;

				for (i = 0; i < BUS_DMABUF_MAX; i++) {
					if (bus_dmabufs[i].surface_id == st.surface_id) {
						found = (int)i;
						break;
					}
					if (bus_dmabufs[i].surface_id == 0 && free_idx < 0)
						free_idx = (int)i;
				}
				if (found < 0)
					found = (free_idx >= 0) ? free_idx : 0;
				bus_dmabufs[found].surface_id = st.surface_id;
				bus_dmabufs[found].width = st.width;
				bus_dmabufs[found].height = st.height;
			} else {
				for (i = 0; i < BUS_DMABUF_MAX; i++) {
					if (bus_dmabufs[i].surface_id == st.surface_id) {
						bus_dmabufs[i].surface_id = 0;
						bus_dmabufs[i].width = 0;
						bus_dmabufs[i].height = 0;
					}
				}
			}
		}
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		return 0;
	}

	case FKI_BUS_DISPLAY_TAKE_PRESENT: {
		struct fki_bus_uapi_display_present out = {};
		u32 i;

		raw_spin_lock_irqsave(&bus_lock, flags);
		out.pending_mask = bus_disp_present_mask;
		for (i = 0; i < FKI_MAX_DISPLAYS; i++) {
			out.surf_id[i] = bus_disp_present[i].surf_id;
			out.width[i] = bus_disp_present[i].width;
			out.height[i] = bus_disp_present[i].height;
			out.seq[i] = bus_disp_present[i].seq;
		}
		bus_disp_present_mask = 0;
		bus_host_events &= ~FKI_BUS_HOST_EV_DISPLAY;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		return copy_to_user((void __user *)arg, &out, sizeof(out)) ? -EFAULT : 0;
	}

	case FKI_BUS_DISPLAY_FLIP_DONE: {
		__u32 unit = 0;

		if (copy_from_user(&unit, (void __user *)arg, sizeof(unit)))
			return -EFAULT;
		if (unit >= FKI_MAX_DISPLAYS)
			return -EINVAL;
		raw_spin_lock_irqsave(&bus_lock, flags);
		bus_displays[unit].flip_seq++;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		fki_event_raise(FKI_EVENT_DISPLAY);
		return 0;
	}

	case FKI_BUS_AUDIO_NOTIFY:
		fki_event_raise(FKI_EVENT_AUDIO);
		return 0;

	case FKI_BUS_TELEM_SET: {
		struct fki_bus_uapi_telemetry t;
		u64 now_ns;

		if (copy_from_user(&t, (void __user *)arg, sizeof(t)))
			return -EFAULT;
		now_ns = ktime_get_mono_fast_ns();
		raw_spin_lock_irqsave(&bus_lock, flags);
		bus_telem.valid_mask = t.valid_mask;
		bus_telem.cpu_temp_mc = t.cpu_temp_mc;
		bus_telem.gpu_temp_mc = t.gpu_temp_mc;
		bus_telem.amb_temp_mc = t.amb_temp_mc;
		bus_telem.fan_count = t.fan_count;
		bus_telem.fan0_rpm = t.fan0_rpm;
		bus_telem.fan0_min_rpm = t.fan0_min_rpm;
		bus_telem.fan0_max_rpm = t.fan0_max_rpm;
		bus_telem.fan1_rpm = t.fan1_rpm;
		bus_telem.generation++;
		bus_telem_last_ns = now_ns ? now_ns : 1ULL;
		bus_telem_req_ns = 0;
		bus_host_events &= ~FKI_BUS_HOST_EV_TELEM;
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		return 0;
	}

	case FKI_BUS_GPU_READY: {
		__u32 cid = 0;

		if (copy_from_user(&cid, (void __user *)arg, sizeof(cid)))
			return -EFAULT;
		if (cid >= FKI_BUS_GPU_CLIENTS)
			return -EINVAL;
		raw_spin_lock_irqsave(&bus_lock, flags);
		bus_gpu_ready[cid >> 5] |= (1U << (cid & 31U));
		raw_spin_unlock_irqrestore(&bus_lock, flags);
		fki_event_raise(FKI_EVENT_GPU);
		return 0;
	}

	default:
		return -ENOTTY;
	}
}

static const struct file_operations bus_fops = {
	.owner = THIS_MODULE,
	.open = bus_open,
	.release = bus_release,
	.mmap = bus_mmap,
	.poll = bus_poll,
	.unlocked_ioctl = bus_ioctl,
};

static struct miscdevice bus_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "fki-bus",
	.fops = &bus_fops,
	.mode = 0660,
};

/* Thin backward-compatible /dev/xnu-input alias feeding the same event-driven HID ring. */
static ssize_t input_alias_write(struct file *f, const char __user *ubuf, size_t count, loff_t *ppos)
{
	(void)f;
	(void)ppos;
	return bus_input_push_user(ubuf, count);
}

static __poll_t input_alias_poll(struct file *f, poll_table *wait)
{
	(void)f;
	(void)wait;
	return EPOLLOUT | EPOLLWRNORM;
}

static const struct file_operations input_alias_fops = {
	.owner = THIS_MODULE,
	.write = input_alias_write,
	.poll = input_alias_poll,
};

static struct miscdevice input_alias_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-input",
	.fops = &input_alias_fops,
	.mode = 0666,
};

static int bus_dev_up;
static int input_alias_up;

int fki_bus_init(void)
{
	unsigned long flags;
	int err;

	memset(bus_devs, 0, sizeof(bus_devs));
	memset(&bus_power, 0, sizeof(bus_power));
	memset(&bus_backlight, 0, sizeof(bus_backlight));
	memset(extdisks, 0, sizeof(extdisks));
	memset(bus_displays, 0, sizeof(bus_displays));
	memset(bus_dmabufs, 0, sizeof(bus_dmabufs));
	memset(bus_disp_present, 0, sizeof(bus_disp_present));
	bus_disp_present_mask = 0;
	bus_power.ac_online = 1U;
	bus_bl_req_pending = 0;
	bus_host_events = 0;
	atomic64_set(&bus_host_ev_seq, 0);
	bus_input_reset();

	raw_spin_lock_irqsave(&bus_lock, flags);
	bus_table_gen = 1;
	bus_dev_upsert_locked(FKI_DEV_INPUT, 0, FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE,
			      FKI_BUS_NONE, FKI_BUS_NONE, 0, 0);
	bus_dev_upsert_locked(FKI_DEV_POWER, 0, FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE,
			      FKI_BUS_NONE, FKI_BUS_NONE, 1ULL << 32, 0);
	bus_dev_upsert_locked(FKI_DEV_HOSTCTL, 0, FKI_DEV_FLAG_PRESENT,
			      FKI_BUS_NONE, 1U, 0, 0);
	bus_dev_upsert_locked(FKI_DEV_CONSOLE, 0, FKI_DEV_FLAG_PRESENT | FKI_DEV_FLAG_ACTIVE,
			      FKI_BUS_NONE, 0U, 0, 0);
	bus_dev_upsert_locked(FKI_DEV_GPU, 0, FKI_DEV_FLAG_PRESENT,
			      FKI_BUS_NONE, FKI_BUS_NONE, 0, 0);
	raw_spin_unlock_irqrestore(&bus_lock, flags);

	err = misc_register(&bus_dev);
	if (err)
		return err;
	bus_dev_up = 1;

	if (misc_register(&input_alias_dev) == 0)
		input_alias_up = 1;
	return 0;
}

void fki_bus_exit(void)
{
	u32 i;

	if (input_alias_up) {
		misc_deregister(&input_alias_dev);
		input_alias_up = 0;
	}
	if (bus_dev_up) {
		misc_deregister(&bus_dev);
		bus_dev_up = 0;
	}
	mutex_lock(&extdisk_op_mtx);
	for (i = 0; i < FKI_EXTDISK_SLOTS; i++)
		extdisk_detach_slot_locked(i, 0);
	mutex_unlock(&extdisk_op_mtx);
	bus_input_reset();
}

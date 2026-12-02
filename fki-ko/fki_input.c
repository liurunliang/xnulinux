// SPDX-License-Identifier: GPL-2.0-only
/*
 * Event-driven HID input char device (/dev/xnu-input) for hosted foreign kernels.
 *
 * Host clients (xnu-drm-kiosk, xnu-viewer.py, xnu-input.py) write 8-byte little-endian
 * (u16 type, u16 code, s32 value) Linux evdev tuples directly to /dev/xnu-input.
 * Writes enqueue into a lock-protected kernel ring buffer and immediately wake an
 * idle hosted CPU 0; the hosted kernel drains events in nanoseconds with zero VFS I/O.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>

#define FKI_INPUT_RING_SZ	32768U
#define FKI_INPUT_RING_MASK	(FKI_INPUT_RING_SZ - 1U)

static DEFINE_SPINLOCK(input_lock);
static u8 input_ring[FKI_INPUT_RING_SZ];
static u64 input_head;
static u64 input_tail;

long fki_input_read(void *buf, unsigned long len)
{
	unsigned long flags;
	u64 avail, take;
	unsigned int pos, first;

	if (!buf || len < 8UL)
		return 0;
	if (READ_ONCE(input_head) == READ_ONCE(input_tail))
		return 0;

	spin_lock_irqsave(&input_lock, flags);
	avail = input_head - input_tail;
	take = min_t(u64, avail, (u64)len) & ~7ULL;
	if (take) {
		pos = (unsigned int)(input_tail & FKI_INPUT_RING_MASK);
		first = min_t(unsigned int, (unsigned int)take, FKI_INPUT_RING_SZ - pos);
		memcpy(buf, input_ring + pos, first);
		if (first < (unsigned int)take)
			memcpy((u8 *)buf + first, input_ring, (unsigned int)take - first);
		WRITE_ONCE(input_tail, input_tail + take);
	}
	spin_unlock_irqrestore(&input_lock, flags);
	return (long)take;
}
EXPORT_SYMBOL(fki_input_read);

void fki_input_reset(void)
{
	unsigned long flags;

	spin_lock_irqsave(&input_lock, flags);
	WRITE_ONCE(input_head, 0);
	WRITE_ONCE(input_tail, 0);
	spin_unlock_irqrestore(&input_lock, flags);
}
EXPORT_SYMBOL(fki_input_reset);

static ssize_t input_write(struct file *f, const char __user *ubuf, size_t count, loff_t *ppos)
{
	u8 tmp[512];
	size_t done = 0;

	(void)f;
	(void)ppos;
	if (!count)
		return 0;

	while (done < count) {
		size_t chunk = min(count - done, sizeof(tmp));
		unsigned long flags;
		u64 used;
		unsigned int pos, first;

		if (copy_from_user(tmp, ubuf + done, chunk))
			return done ? (ssize_t)done : -EFAULT;

		spin_lock_irqsave(&input_lock, flags);
		used = input_head - input_tail;
		if (used + chunk > FKI_INPUT_RING_SZ) {
			/* Drop oldest whole 8-byte events so writers never stall. */
			u64 drop = ALIGN((used + chunk) - FKI_INPUT_RING_SZ, 8ULL);
			if (drop > used)
				drop = used;
			WRITE_ONCE(input_tail, input_tail + drop);
		}
		pos = (unsigned int)(input_head & FKI_INPUT_RING_MASK);
		first = min_t(unsigned int, (unsigned int)chunk, FKI_INPUT_RING_SZ - pos);
		memcpy(input_ring + pos, tmp, first);
		if (first < (unsigned int)chunk)
			memcpy(input_ring, tmp + first, (unsigned int)chunk - first);
		WRITE_ONCE(input_head, input_head + chunk);
		spin_unlock_irqrestore(&input_lock, flags);

		done += chunk;
	}
	fki_kick_idle_cpu0();
	return (ssize_t)done;
}

static __poll_t input_poll(struct file *f, poll_table *wait)
{
	(void)f;
	(void)wait;
	return EPOLLOUT | EPOLLWRNORM;
}

static const struct file_operations input_fops = {
	.owner = THIS_MODULE,
	.write = input_write,
	.poll = input_poll,
};

static struct miscdevice input_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-input",
	.fops = &input_fops,
	.mode = 0666,
};

static int input_dev_up;

int fki_input_init(void)
{
	int err = misc_register(&input_dev);

	if (!err)
		input_dev_up = 1;
	return err;
}

void fki_input_exit(void)
{
	if (input_dev_up) {
		misc_deregister(&input_dev);
		input_dev_up = 0;
	}
	fki_input_reset();
}

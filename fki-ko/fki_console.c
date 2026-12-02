// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bidirectional console char device (/dev/xnu-console) for hosted foreign kernels.
 *
 * - write(): queues host console input into a kernel RX ring and wakes an idle
 *   hosted CPU 0 immediately; the hosted kernel drains it via fki_console_read()
 *   with zero VFS/file overhead.
 * - read() / poll(): streams raw hosted console output recorded by fki_console_write().
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define FKI_CONS_RX_SZ		16384U
#define FKI_CONS_RX_MASK	(FKI_CONS_RX_SZ - 1U)
#define FKI_CONS_TX_SZ		65536U
#define FKI_CONS_TX_MASK	(FKI_CONS_TX_SZ - 1U)

struct fki_cons_file {
	u64 read_pos;
};

static DEFINE_SPINLOCK(cons_rx_lock);
static u8 cons_rx[FKI_CONS_RX_SZ];
static u64 cons_rx_head;
static u64 cons_rx_tail;

static DEFINE_SPINLOCK(cons_tx_lock);
static DECLARE_WAIT_QUEUE_HEAD(cons_tx_waitq);
static u8 cons_tx[FKI_CONS_TX_SZ];
static u64 cons_tx_head;

long fki_console_read(void *buf, unsigned long len)
{
	unsigned long flags;
	u64 avail, take;
	unsigned int pos, first;

	if (!buf || !len)
		return 0;
	if (READ_ONCE(cons_rx_head) == READ_ONCE(cons_rx_tail))
		return 0;

	spin_lock_irqsave(&cons_rx_lock, flags);
	avail = cons_rx_head - cons_rx_tail;
	take = min_t(u64, avail, (u64)len);
	if (take) {
		pos = (unsigned int)(cons_rx_tail & FKI_CONS_RX_MASK);
		first = min_t(unsigned int, (unsigned int)take, FKI_CONS_RX_SZ - pos);
		memcpy(buf, cons_rx + pos, first);
		if (first < (unsigned int)take)
			memcpy((u8 *)buf + first, cons_rx, (unsigned int)take - first);
		WRITE_ONCE(cons_rx_tail, cons_rx_tail + take);
	}
	spin_unlock_irqrestore(&cons_rx_lock, flags);
	return (long)take;
}
EXPORT_SYMBOL(fki_console_read);

void fki_console_write(const void *buf, unsigned long len)
{
	unsigned long flags;
	const u8 *src = buf;
	unsigned long left = len;

	if (!buf || !len)
		return;
	if (left > FKI_CONS_TX_SZ) {
		src += left - FKI_CONS_TX_SZ;
		left = FKI_CONS_TX_SZ;
	}
	spin_lock_irqsave(&cons_tx_lock, flags);
	{
		unsigned int pos = (unsigned int)(cons_tx_head & FKI_CONS_TX_MASK);
		unsigned int first = min_t(unsigned int, (unsigned int)left, FKI_CONS_TX_SZ - pos);

		memcpy(cons_tx + pos, src, first);
		if (first < (unsigned int)left)
			memcpy(cons_tx, src + first, (unsigned int)left - first);
		WRITE_ONCE(cons_tx_head, cons_tx_head + left);
	}
	spin_unlock_irqrestore(&cons_tx_lock, flags);
	if (wq_has_sleeper(&cons_tx_waitq))
		wake_up_interruptible(&cons_tx_waitq);
}
EXPORT_SYMBOL(fki_console_write);

void fki_console_reset(void)
{
	unsigned long flags;

	spin_lock_irqsave(&cons_rx_lock, flags);
	WRITE_ONCE(cons_rx_head, 0);
	WRITE_ONCE(cons_rx_tail, 0);
	spin_unlock_irqrestore(&cons_rx_lock, flags);
}
EXPORT_SYMBOL(fki_console_reset);

static int console_open(struct inode *ino, struct file *f)
{
	struct fki_cons_file *cf = kzalloc(sizeof(*cf), GFP_KERNEL);
	u64 head;

	(void)ino;
	if (!cf)
		return -ENOMEM;
	head = READ_ONCE(cons_tx_head);
	cf->read_pos = (head > FKI_CONS_TX_SZ) ? (head - FKI_CONS_TX_SZ) : 0;
	f->private_data = cf;
	return 0;
}

static int console_release(struct inode *ino, struct file *f)
{
	(void)ino;
	kfree(f->private_data);
	return 0;
}

static ssize_t console_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct fki_cons_file *cf = f->private_data;
	u8 tmp[1024];
	unsigned long flags;
	u64 head, oldest, take = 0;
	unsigned int pos, first;

	(void)ppos;
	if (!count)
		return 0;
	for (;;) {
		head = READ_ONCE(cons_tx_head);
		if (head > cf->read_pos)
			break;
		if (f->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(cons_tx_waitq, READ_ONCE(cons_tx_head) > cf->read_pos))
			return -ERESTARTSYS;
	}

	spin_lock_irqsave(&cons_tx_lock, flags);
	head = cons_tx_head;
	oldest = (head > FKI_CONS_TX_SZ) ? (head - FKI_CONS_TX_SZ) : 0;
	if (cf->read_pos < oldest)
		cf->read_pos = oldest;
	take = min_t(u64, head - cf->read_pos, min_t(size_t, count, sizeof(tmp)));
	if (take) {
		pos = (unsigned int)(cf->read_pos & FKI_CONS_TX_MASK);
		first = min_t(unsigned int, (unsigned int)take, FKI_CONS_TX_SZ - pos);
		memcpy(tmp, cons_tx + pos, first);
		if (first < (unsigned int)take)
			memcpy(tmp + first, cons_tx, (unsigned int)take - first);
		cf->read_pos += take;
	}
	spin_unlock_irqrestore(&cons_tx_lock, flags);

	if (take && copy_to_user(ubuf, tmp, (size_t)take))
		return -EFAULT;
	return (ssize_t)take;
}

static ssize_t console_write(struct file *f, const char __user *ubuf, size_t count, loff_t *ppos)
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

		spin_lock_irqsave(&cons_rx_lock, flags);
		used = cons_rx_head - cons_rx_tail;
		if (used + chunk > FKI_CONS_RX_SZ) {
			u64 drop = (used + chunk) - FKI_CONS_RX_SZ;
			if (drop > used)
				drop = used;
			WRITE_ONCE(cons_rx_tail, cons_rx_tail + drop);
		}
		pos = (unsigned int)(cons_rx_head & FKI_CONS_RX_MASK);
		first = min_t(unsigned int, (unsigned int)chunk, FKI_CONS_RX_SZ - pos);
		memcpy(cons_rx + pos, tmp, first);
		if (first < (unsigned int)chunk)
			memcpy(cons_rx, tmp + first, (unsigned int)chunk - first);
		WRITE_ONCE(cons_rx_head, cons_rx_head + chunk);
		spin_unlock_irqrestore(&cons_rx_lock, flags);

		done += chunk;
	}
	fki_kick_idle_cpu0();
	return (ssize_t)done;
}

static __poll_t console_poll(struct file *f, poll_table *wait)
{
	struct fki_cons_file *cf = f->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(f, &cons_tx_waitq, wait);
	if (READ_ONCE(cons_tx_head) > cf->read_pos)
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static const struct file_operations console_fops = {
	.owner = THIS_MODULE,
	.open = console_open,
	.release = console_release,
	.read = console_read,
	.write = console_write,
	.poll = console_poll,
};

static struct miscdevice console_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "xnu-console",
	.fops = &console_fops,
	.mode = 0666,
};

static int console_dev_up;

int fki_console_init(void)
{
	int err = misc_register(&console_dev);

	if (!err)
		console_dev_up = 1;
	return err;
}

void fki_console_exit(void)
{
	if (console_dev_up) {
		misc_deregister(&console_dev);
		console_dev_up = 0;
	}
	fki_console_reset();
}

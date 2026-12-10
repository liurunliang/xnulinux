// SPDX-License-Identifier: GPL-2.0-only
/*
 * Foreign kernel interface, version 1 (architecture-independent core).
 * See fki.h.
 *
 * Exports are plain EXPORT_SYMBOL on purpose: this file defines a narrow,
 * stable, semantic interface of its own, and nothing behind it is
 * re-exported.
 */
#include "fki.h"
#include "fki_internal.h"
#include <linux/atomic.h>
#include <linux/bvec.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/etherdevice.h>
#include <linux/falloc.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/irqflags.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/preempt.h>
#include <linux/printk.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/smp.h>
#include <linux/timekeeping.h>
#include <linux/uio.h>
#include <linux/version.h>

int fki_version(void)
{
	return FKI_VERSION;
}
EXPORT_SYMBOL(fki_version);

void fki_log(const char *s, unsigned long len)
{
	pr_info("fki: %.*s\n", (int)len, s);
}
EXPORT_SYMBOL(fki_log);

/* what an operator must see even with the console quiet (an XNU panic, a CPU gone silent): KERN_ALERT */
void fki_log_alert(const char *s, unsigned long len)
{
	pr_alert("fki: %.*s\n", (int)len, s);
}
EXPORT_SYMBOL(fki_log_alert);

int fki_blob_get(const char *name, const void **data, unsigned long *size, void **handle)
{
	const struct firmware *fw;
	int err = request_firmware(&fw, name, NULL);

	if (err)
		return err;
	*data = fw->data;
	*size = fw->size;
	*handle = (void *)fw;
	return 0;
}
EXPORT_SYMBOL(fki_blob_get);

void fki_blob_put(void *handle)
{
	release_firmware(handle);
}
EXPORT_SYMBOL(fki_blob_put);

void fki_random(void *buf, unsigned long len)
{
	get_random_bytes(buf, len);
}
EXPORT_SYMBOL(fki_random);

int fki_random_wait(void)
{
	return wait_for_random_bytes();
}
EXPORT_SYMBOL(fki_random_wait);

static int cpu_list[NR_CPUS];
static int cpu_list_n;
module_param_array(cpu_list, int, &cpu_list_n, 0444);

int fki_cpu_map(int cpu)
{
	if (!cpu_list_n)
		return cpu;
	return cpu >= 0 && cpu < cpu_list_n ? cpu_list[cpu] : -1;
}

int fki_lcpu_to_xnu_cpu(int lcpu)
{
	int i;

	if (!cpu_list_n)
		return lcpu;
	for (i = 0; i < cpu_list_n; i++) {
		if (cpu_list[i] == lcpu)
			return i;
	}
	return 0;
}

int fki_bind_cpu(int cpu)
{
	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return -EINVAL;
	return set_cpus_allowed_ptr(current, cpumask_of(cpu));
}
EXPORT_SYMBOL(fki_bind_cpu);

int fki_num_cpus(void)
{
	return cpu_list_n ? cpu_list_n : num_online_cpus();
}
EXPORT_SYMBOL(fki_num_cpus);

void *fki_thread_start(int (*fn)(void *), void *arg, int cpu, const char *name)
{
	struct task_struct *t;

	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids || !cpu_online(cpu))
		return NULL;
	t = kthread_create(fn, arg, "%s", name);
	if (IS_ERR(t))
		return NULL;
	kthread_bind(t, cpu);
	get_task_struct(t);
	wake_up_process(t);
	return t;
}
EXPORT_SYMBOL(fki_thread_start);

void fki_thread_stop(void *thread)
{
	if (thread) {
		kthread_stop(thread);
		put_task_struct(thread);
	}
}
EXPORT_SYMBOL(fki_thread_stop);

int fki_thread_should_stop(void)
{
	return kthread_should_stop();
}
EXPORT_SYMBOL(fki_thread_should_stop);

void fki_thread_wait(const volatile unsigned long *flag)
{
	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);
		if (READ_ONCE(*flag) || kthread_should_stop())
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);
}
EXPORT_SYMBOL(fki_thread_wait);

void fki_thread_wake(void *thread)
{
	if (thread)
		wake_up_process(thread);
}
EXPORT_SYMBOL(fki_thread_wake);

void fki_msleep(unsigned int ms)
{
	unsigned long t = msecs_to_jiffies(ms) + 1;

	while (t)
		t = schedule_timeout_idle(t);
}
EXPORT_SYMBOL(fki_msleep);

/* ---- running Linux from inside fki_enter() ---- */

struct fki_runs {
	void (*fn)(void *);
	void *arg;
};

/* fn runs with interrupts on and turns them off again; then, before the foreign kernel resumes, fki_fpsimd_forget */
static void fki_runs_then_forget(void *p)
{
	struct fki_runs *r = p;

	r->fn(r->arg);
	local_irq_enable();
	fki_fpsimd_forget();
	local_irq_disable();
}

static void fki_linux_runs(void (*fn)(void *), void *arg)
{
	struct fki_runs r = { fn, arg };

	fki_arch_linux_runs(fki_runs_then_forget, &r);
}

void fki_linux_runs_ext(void (*fn)(void *), void *arg)
{
	fki_linux_runs(fn, arg);
}

struct fki_idle_args { fki_u64 ns; const volatile unsigned int *wake; };

static struct task_struct *fki_idle_task[NR_CPUS];	/* the task sleeping in fki_idle_until on each CPU, for wakeups */
static atomic_t fki_wake_pending[NR_CPUS];		/* coalesce wake_up_process calls per idle transition */
static atomic_t fki_event_bits;				/* host events raised and not taken yet (fki_events) */

static void fki_idle_body(void *p)
{
	struct fki_idle_args *a = p;
	ktime_t t = ns_to_ktime(a->ns);
	int cpu = smp_processor_id();
	u64 slack = min_t(u64, a->ns >> 3, 10000ULL);

	local_irq_enable();
	preempt_enable();
	atomic_set(&fki_wake_pending[cpu], 0);
	smp_wmb();
	set_current_state(TASK_IDLE);
	WRITE_ONCE(fki_idle_task[cpu], current);
	smp_mb();	/* pairs with fki_kick_cpu: it sees this task, or this sees the word (or the host event) it set first */
	if ((!a->wake || !READ_ONCE(*a->wake)) && !(cpu == fki_cpu_map(0) && atomic_read(&fki_event_bits)))
		schedule_hrtimeout_range(&t, slack, HRTIMER_MODE_REL);
	__set_current_state(TASK_RUNNING);
	WRITE_ONCE(fki_idle_task[cpu], NULL);
	atomic_set_release(&fki_wake_pending[cpu], 0);
	preempt_disable();
	local_irq_disable();
}

static void fki_yield_body(void *p)
{
	local_irq_enable();
	preempt_enable();
	cond_resched();
	preempt_disable();
	local_irq_disable();
}

void fki_idle_until(fki_u64 counter_deadline, fki_u64 max_ns, const volatile unsigned int *wake)
{
	u64 now = fki_counter(), freq = fki_counter_frequency(), ns;
	struct fki_idle_args a;

	if (counter_deadline <= now) {
		/* already due: still let Linux take its interrupts and reschedule (an idle loop that never sleeps starves it) */
		fki_linux_runs(fki_yield_body, NULL);
		return;
	}
	ns = div64_u64((counter_deadline - now) * 1000000ULL, freq) * 1000ULL;
	if (ns > max_ns)
		ns = max_ns;
	a.ns = ns;
	a.wake = wake;
	fki_linux_runs(fki_idle_body, &a);
}
EXPORT_SYMBOL(fki_idle_until);

void fki_yield(void)
{
	fki_linux_runs(fki_yield_body, NULL);
}
EXPORT_SYMBOL(fki_yield);

/*
 * Make the foreign kernel on a CPU look at what another CPU left for it: wake it if it sleeps in fki_idle_until,
 * otherwise interrupt that CPU (its user code runs with interrupts on; its kernel looks where it enables its own).
 * Callable with interrupts off.
 */
static atomic_t fki_kick_claimed[NR_CPUS];
static void fki_kick_fn(void *unused) { atomic_set_release(&fki_kick_claimed[smp_processor_id()], 0); }
static DEFINE_PER_CPU(call_single_data_t, fki_kick_csd);

void fki_kick_cpu(int cpu)
{
	struct task_struct *t;

	cpu = fki_cpu_map(cpu);
	if (cpu < 0 || cpu >= nr_cpu_ids)
		return;
	smp_mb();	/* the caller's pending word before the idle task: pairs with fki_idle_body */
	t = READ_ONCE(fki_idle_task[cpu]);
	if (t) {
		if (atomic_cmpxchg_acquire(&fki_wake_pending[cpu], 0, 1) == 0)
			wake_up_process(t);
	} else if (cpu != smp_processor_id() && atomic_cmpxchg_acquire(&fki_kick_claimed[cpu], 0, 1) == 0) {
		/* irq_work_queue_on is not exported; an IPI already on its way (claimed) is just as good */
		if (smp_call_function_single_async(cpu, per_cpu_ptr(&fki_kick_csd, cpu)))
			atomic_set_release(&fki_kick_claimed[cpu], 0);
	}
}
EXPORT_SYMBOL(fki_kick_cpu);

/* ---- host events ---- */

/*
 * From any Linux context: the events are pending, and the foreign kernel's first CPU is made to look. Raised on that
 * CPU itself there is nothing to wake or interrupt: the foreign kernel is off it, inside a call of fki's that let Linux
 * run, and asks for its events (fki_events) when that call returns.
 */
void fki_event_raise(unsigned int events)
{
	atomic_or(events, &fki_event_bits);
	preempt_disable();	/* fki_kick_cpu() asks which CPU this is */
	fki_kick_cpu(0);
	preempt_enable();
}

unsigned int fki_events(void)
{
	return atomic_read(&fki_event_bits) ? atomic_xchg(&fki_event_bits, 0) : 0;
}
EXPORT_SYMBOL(fki_events);

void fki_realtime(fki_u64 *sec, fki_u64 *nsec)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	*sec = ts.tv_sec;
	*nsec = ts.tv_nsec;
}
EXPORT_SYMBOL(fki_realtime);

/*
 * A virtual Ethernet link to the foreign kernel: the Linux netdev "xnu0". What Linux transmits on xnu0 is queued for
 * the foreign kernel (fki_net_recv); what the foreign kernel sends (fki_net_send) arrives on xnu0 as received frames.
 */
#define FKI_NET_QLEN 1024
static struct net_device *fki_netdev;
static struct sk_buff_head fki_net_rxq;	/* Linux -> foreign */

void fki_kick_idle_cpu0(void)
{
	int first = fki_cpu_map(0);
	struct task_struct *t;

	if (first < 0 || first >= nr_cpu_ids)
		return;
	t = READ_ONCE(fki_idle_task[first]);
	if (t && atomic_cmpxchg_acquire(&fki_wake_pending[first], 0, 1) == 0)
		wake_up_process(t);
}

static netdev_tx_t fki_net_xmit(struct sk_buff *skb, struct net_device *dev)
{
	if (skb_queue_len(&fki_net_rxq) >= FKI_NET_QLEN) {
		dev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	dev->stats.tx_packets++;
	dev->stats.tx_bytes += skb->len;
	skb_queue_tail(&fki_net_rxq, skb);
	fki_event_raise(FKI_EVENT_NET);	/* wake XnuEthernet immediately (event-driven RX) */
	return NETDEV_TX_OK;
}

static int fki_net_up(struct net_device *dev) { netif_start_queue(dev); return 0; }
static int fki_net_down(struct net_device *dev) { netif_stop_queue(dev); return 0; }

static const struct net_device_ops fki_net_ops = {
	.ndo_open = fki_net_up,
	.ndo_stop = fki_net_down,
	.ndo_start_xmit = fki_net_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

struct fki_net_io { const void *in; void *out; unsigned long len; long result; };

static void fki_net_send_body(void *p)
{
	struct fki_net_io *io = p;
	struct sk_buff *skb;

	io->result = -ENODEV;
	if (!fki_netdev || io->len < ETH_HLEN || io->len > ETH_FRAME_LEN + 4)
		return;
	skb = netdev_alloc_skb(fki_netdev, io->len + NET_IP_ALIGN);
	if (!skb) {
		fki_netdev->stats.rx_dropped++;
		io->result = -ENOMEM;
		return;
	}
	skb_reserve(skb, NET_IP_ALIGN);
	skb_put_data(skb, io->in, io->len);
	skb->protocol = eth_type_trans(skb, fki_netdev);
	fki_netdev->stats.rx_packets++;
	fki_netdev->stats.rx_bytes += io->len;
	local_irq_enable();	/* netif_rx re-enables bottom halves, which must not happen with interrupts off */
	netif_rx(skb);
	local_irq_disable();
	io->result = io->len;
}

long fki_net_send(const void *frame, unsigned long len)
{
	struct fki_net_io io = { .in = frame, .len = len };

	fki_linux_runs(fki_net_send_body, &io);
	return io.result;
}
EXPORT_SYMBOL(fki_net_send);

static void fki_net_recv_body(void *p)
{
	struct fki_net_io *io = p;
	struct sk_buff *skb = skb_dequeue(&fki_net_rxq);

	io->result = 0;
	if (!skb)
		return;
	if (skb->len > io->len) {
		io->result = -EMSGSIZE;
	} else if (skb_copy_bits(skb, 0, io->out, skb->len) == 0) {
		io->result = skb->len;
	} else {
		io->result = -EIO;
	}
	dev_consume_skb_any(skb);
}

long fki_net_recv(void *buf, unsigned long len)
{
	struct fki_net_io io = { .out = buf, .len = len };

	/* Fast path: avoid alt-stack switch and FPU save/forget when RX queue is empty. */
	if (skb_queue_empty_lockless(&fki_net_rxq))
		return 0;
	fki_linux_runs(fki_net_recv_body, &io);
	return io.result;
}
EXPORT_SYMBOL(fki_net_recv);

long fki_net_pending(void)
{
	return skb_queue_len(&fki_net_rxq);
}
EXPORT_SYMBOL(fki_net_pending);

struct fki_net_batch_io {
	const struct fki_net_frame_desc *tx_descs;
	struct fki_net_frame_desc *rx_descs;
	unsigned int count;
	const void *tx_arena;
	void *rx_arena;
	unsigned long arena_len;
	long result;
};

static noinline void fki_net_tx_batch_body(void *p)
{
	struct fki_net_batch_io *io = p;
	struct sk_buff *skbs[FKI_NET_BATCH_MAX];
	unsigned int i, nskb = 0;
	long err = -EINVAL;

	if (!fki_netdev) {
		io->result = -ENODEV;
		return;
	}
	for (i = 0; i < io->count; i++) {
		fki_u32 off = io->tx_descs[i].offset;
		fki_u32 len = io->tx_descs[i].len;
		struct sk_buff *skb;

		if (len < ETH_HLEN || len > ETH_FRAME_LEN + 4 ||
		    (unsigned long)off > io->arena_len ||
		    (unsigned long)len > io->arena_len - (unsigned long)off) {
			fki_netdev->stats.rx_dropped++;
			err = -EINVAL;
			continue;
		}
		skb = netdev_alloc_skb(fki_netdev, len + NET_IP_ALIGN);
		if (!skb) {
			fki_netdev->stats.rx_dropped++;
			err = -ENOMEM;
			break;
		}
		skb_reserve(skb, NET_IP_ALIGN);
		skb_put_data(skb, (const char *)io->tx_arena + off, len);
		skb->protocol = eth_type_trans(skb, fki_netdev);
		fki_netdev->stats.rx_packets++;
		fki_netdev->stats.rx_bytes += len;
		skbs[nskb++] = skb;
	}
	if (!nskb) {
		io->result = err;
		return;
	}
	local_irq_enable();	/* deliver batched skbs with one IRQ toggle */
	for (i = 0; i < nskb; i++)
		netif_rx(skbs[i]);
	local_irq_disable();
	io->result = (long)nskb;
}

long fki_net_tx_batch(const struct fki_net_frame_desc *descs, unsigned int count,
		      const void *arena, unsigned long arena_len)
{
	struct fki_net_batch_io io = {
		.tx_descs = descs,
		.count = count,
		.tx_arena = arena,
		.arena_len = arena_len,
	};

	if (!descs || !arena || !arena_len || !count || count > FKI_NET_BATCH_MAX)
		return -EINVAL;
	if (!fki_netdev)
		return -ENODEV;
	fki_linux_runs(fki_net_tx_batch_body, &io);
	return io.result;
}

static void fki_net_rx_batch_body(void *p)
{
	struct fki_net_batch_io *io = p;
	unsigned long off = 0;
	unsigned int got = 0;
	long err = 0;

	while (got < io->count) {
		struct sk_buff *skb = skb_dequeue(&fki_net_rxq);

		if (!skb)
			break;
		if (skb->len < ETH_HLEN || skb->len > ETH_FRAME_LEN + 4) {
			dev_consume_skb_any(skb);
			continue;
		}
		if (off >= io->arena_len || (unsigned long)skb->len > io->arena_len - off) {
			if (got == 0) {
				dev_consume_skb_any(skb);
				err = -EMSGSIZE;
			} else {
				skb_queue_head(&fki_net_rxq, skb);
			}
			break;
		}
		if (skb_copy_bits(skb, 0, (char *)io->rx_arena + off, skb->len) == 0) {
			io->rx_descs[got].offset = (fki_u32)off;
			io->rx_descs[got].len = skb->len;
			got++;
			off = ALIGN(off + skb->len, 8UL);
			dev_consume_skb_any(skb);
		} else {
			dev_consume_skb_any(skb);
			if (got == 0)
				err = -EIO;
			break;
		}
	}
	io->result = got > 0 ? (long)got : err;
}

long fki_net_rx_batch(struct fki_net_frame_desc *descs, unsigned int max_frames,
		      void *arena, unsigned long arena_len)
{
	struct fki_net_batch_io io = {
		.rx_descs = descs,
		.count = max_frames,
		.rx_arena = arena,
		.arena_len = arena_len,
	};

	if (!descs || !arena || !arena_len || !max_frames || max_frames > FKI_NET_BATCH_MAX)
		return -EINVAL;
	if (skb_queue_empty_lockless(&fki_net_rxq))
		return 0;
	fki_linux_runs(fki_net_rx_batch_body, &io);
	return io.result;
}

/* ---- host file backing store ---- */

void *fki_file_open(const char *path, int writable, fki_u64 *size)
{
	struct file *f = filp_open(path, (writable ? O_RDWR : O_RDONLY) | O_LARGEFILE, 0);

	if (IS_ERR(f))
		return NULL;
	if (size)	/* the mapping's host: a block device's own size (a device node's inode says 0) */
		*size = i_size_read(f->f_mapping->host);
	return f;
}
EXPORT_SYMBOL(fki_file_open);

#define FKI_FILE_CHUNK   (256UL << 10)
#define FKI_BOUNCE_SLOTS 4U
#define FKI_DIO_BATCH    64U

static void *fki_contig_va;
static unsigned long fki_contig_size;
static int fki_contig_page_backed;
static int fki_pmem_active;

static void *fki_bounce_pool[FKI_BOUNCE_SLOTS];
static atomic_t fki_bounce_busy[FKI_BOUNCE_SLOTS];

void fki_contig_note(void *va, unsigned long size, int page_backed)
{
	fki_contig_va = va;
	fki_contig_size = size;
	fki_contig_page_backed = page_backed;
}

void fki_pmem_note(int active)
{
	WRITE_ONCE(fki_pmem_active, active ? 1 : 0);
}

static inline int fki_pmem_direct_va_ok(const void *buf, unsigned long len)
{
	unsigned long addr = (unsigned long)buf;

	return READ_ONCE(fki_pmem_active) && len > 0 &&
	       addr + len - 1 >= addr &&
	       virt_addr_valid(buf) &&
	       virt_addr_valid((const char *)buf + len - 1);
}

static inline int fki_in_contig(const void *buf, unsigned long len)
{
	unsigned long addr = (unsigned long)buf;
	unsigned long base = (unsigned long)fki_contig_va;

	if (!fki_contig_va || !len || addr < base)
		return 0;
	return addr - base <= fki_contig_size &&
	       len <= fki_contig_size - (addr - base);
}

static void *fki_bounce_claim(unsigned long len, int *slot_out, int *dyn_out)
{
	unsigned int i;

	for (i = 0; i < FKI_BOUNCE_SLOTS; i++) {
		if (fki_bounce_pool[i] &&
		    atomic_cmpxchg(&fki_bounce_busy[i], 0, 1) == 0) {
			*slot_out = (int)i;
			*dyn_out = 0;
			return fki_bounce_pool[i];
		}
	}
	*slot_out = -1;
	*dyn_out = 1;
	return kvmalloc(min(len, FKI_FILE_CHUNK), GFP_KERNEL);
}

static void fki_bounce_release(void *buf, int slot, int dyn)
{
	if (dyn)
		kvfree(buf);
	else if (slot >= 0)
		atomic_set_release(&fki_bounce_busy[slot], 0);
}

/* Zero-copy page-backed O_DIRECT path; returns 1 if handled (*out_ret set), 0 to fall back. */
static noinline int fki_file_dio_sg(struct file *f, int write,
				    const struct fki_disk_sg_seg *segs,
				    unsigned int nr_segs, fki_u64 off,
				    long *out_ret)
{
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 8, 0)
	struct bio_vec bvs[FKI_DIO_BATCH];
	loff_t pos = (loff_t)off;
	unsigned long done = 0;
	long err = 0;
	unsigned int i, si = 0;
	u32 soff = 0;

	if ((!fki_contig_page_backed && !READ_ONCE(fki_pmem_active)) ||
	    !(f->f_mode & FMODE_CAN_ODIRECT) || !nr_segs || (off & ~PAGE_MASK))
		return 0;

	for (i = 0; i < nr_segs; i++) {
		const void *va = (const void *)(unsigned long)segs[i].addr;

		if (!segs[i].len || (segs[i].addr & ~PAGE_MASK) ||
		    (segs[i].len & ~PAGE_MASK) || !virt_addr_valid(va) ||
		    !virt_addr_valid((const char *)va + segs[i].len - 1) ||
		    (!fki_in_contig(va, segs[i].len) && !READ_ONCE(fki_pmem_active)))
			return 0;
	}

	while (si < nr_segs) {
		unsigned int nbv = 0;
		unsigned long batch = 0;
		struct kiocb kiocb;
		struct iov_iter iter;
		ssize_t r;

		while (si < nr_segs && nbv < FKI_DIO_BATCH) {
			unsigned long va = (unsigned long)segs[si].addr + soff;
			u32 rem = segs[si].len - soff;
			unsigned int take = (unsigned int)min_t(u32, rem, PAGE_SIZE);

			bvec_set_virt(&bvs[nbv], (void *)va, take);
			nbv++;
			batch += take;
			soff += take;
			if (soff == segs[si].len) {
				si++;
				soff = 0;
			}
		}
		if (!nbv)
			break;

		init_sync_kiocb(&kiocb, f);
		kiocb.ki_pos = pos;
		kiocb.ki_flags |= IOCB_DIRECT;
		iov_iter_bvec(&iter, write ? ITER_SOURCE : ITER_DEST, bvs, nbv, batch);
		r = write ? vfs_iocb_iter_write(f, &kiocb, &iter)
			  : vfs_iocb_iter_read(f, &kiocb, &iter);
		if (r == -EIOCBQUEUED) {
			err = -EIO;
			break;
		}
		if (r < 0) {
			if (!done && (r == -EINVAL || r == -EOPNOTSUPP))
				return 0;
			err = r;
			break;
		}
		done += (unsigned long)r;
		pos += r;
		if ((unsigned long)r < batch)
			break;
	}
	*out_ret = (err < 0 && !done) ? err : (long)done;
	return 1;
#else
	(void)f;
	(void)write;
	(void)segs;
	(void)nr_segs;
	(void)off;
	(void)out_ret;
	return 0;
#endif
}

/* Unlocked host file I/O (preemptible, IRQs on): zero-copy KVA or 4-slot bounce fallback. */
long fki_file_rw_unlocked(void *file, int write, void *buf, unsigned long len, fki_u64 off)
{
	struct file *f = file;
	unsigned long done = 0;
	long ret = 0;
	void *bounce;
	int slot = -1, dyn = 0;

	if (!f || (write && !(f->f_mode & FMODE_WRITE)))
		return -EBADF;
	if (!len)
		return 0;

	if (fki_in_contig(buf, len) || fki_pmem_direct_va_ok(buf, len)) {
		if (len <= 0x40000000UL) {
			struct fki_disk_sg_seg seg = {
				.addr = (fki_u64)(unsigned long)buf,
				.len = (fki_u32)len,
				.reserved = 0,
			};
			if (fki_file_dio_sg(f, write, &seg, 1, off, &ret))
				return ret;
		}
		while (done < len) {
			unsigned long rem = len - done;
			loff_t pos = (loff_t)(off + done);
			ssize_t r = write ? kernel_write(f, (char *)buf + done, rem, &pos)
					  : kernel_read(f, (char *)buf + done, rem, &pos);
			if (r < 0) {
				ret = r;
				break;
			}
			done += (unsigned long)r;
			if ((unsigned long)r < rem)
				break;
		}
		return (ret < 0 && !done) ? ret : (long)done;
	}

	bounce = fki_bounce_claim(len, &slot, &dyn);
	if (!bounce)
		return -ENOMEM;
	while (done < len) {
		unsigned long n = min(len - done, FKI_FILE_CHUNK);
		loff_t pos = (loff_t)(off + done);
		ssize_t r;

		if (write) {
			preempt_disable();
			local_irq_disable();
			memcpy(bounce, (char *)buf + done, n);
			local_irq_enable();
			preempt_enable();
			r = kernel_write(f, bounce, n, &pos);
		} else {
			r = kernel_read(f, bounce, n, &pos);
			if (r > 0) {
				preempt_disable();
				local_irq_disable();
				memcpy((char *)buf + done, bounce, (size_t)r);
				local_irq_enable();
				preempt_enable();
			}
		}
		if (r < 0) {
			ret = r;
			break;
		}
		done += (unsigned long)r;
		if ((unsigned long)r < n)
			break;
	}
	fki_bounce_release(bounce, slot, dyn);
	return (ret < 0 && !done) ? ret : (long)done;
}

long fki_file_rw_sg_unlocked(void *file, int write, const struct fki_disk_sg_seg *segs,
			     unsigned int nr_segs, fki_u64 off)
{
	struct file *f = file;
	unsigned long done = 0;
	long ret = 0;
	unsigned int i;

	if (!f || (write && !(f->f_mode & FMODE_WRITE)))
		return -EBADF;
	if (!nr_segs)
		return 0;

	if (fki_file_dio_sg(f, write, segs, nr_segs, off, &ret))
		return ret;

	for (i = 0; i < nr_segs; i++) {
		long r = fki_file_rw_unlocked(f, write, (void *)(unsigned long)segs[i].addr,
					      segs[i].len, off + done);
		if (r < 0) {
			ret = r;
			break;
		}
		done += (unsigned long)r;
		if ((unsigned long)r < segs[i].len)
			break;
	}
	return (ret < 0 && !done) ? ret : (long)done;
}

static long fki_file_rw_body(void *file, int write, void *buf, unsigned long len, fki_u64 off);
struct fki_file_args { void *file; int write; void *buf; unsigned long len; fki_u64 off; long ret; };
static void fki_file_rw_thunk(void *p)
{
	struct fki_file_args *a = p;
	a->ret = fki_file_rw_body(a->file, a->write, a->buf, a->len, a->off);
}

long fki_file_rw(void *file, int write, void *buf, unsigned long len, fki_u64 off)
{
	struct fki_file_args a = { file, write, buf, len, off, -EIO };

	if (!file || (write && !(((struct file *)file)->f_mode & FMODE_WRITE)))
		return -EBADF;		/* (a file opened to read: kernel_write() says so with a WARN) */
	fki_linux_runs(fki_file_rw_thunk, &a);
	return a.ret;
}
EXPORT_SYMBOL(fki_file_rw);

static long fki_file_rw_body(void *file, int write, void *buf, unsigned long len, fki_u64 off)
{
	long ret;

	local_irq_enable();
	preempt_enable();
	ret = fki_file_rw_unlocked(file, write, buf, len, off);
	preempt_disable();
	local_irq_disable();
	return ret;
}

long fki_file_pread(void *file, void *buf, unsigned long len, fki_u64 off)
{
	loff_t pos = off;

	if (!file)
		return -EBADF;
	return kernel_read(file, buf, len, &pos);
}
EXPORT_SYMBOL(fki_file_pread);

long fki_file_pwrite(void *file, const void *buf, unsigned long len, fki_u64 off)
{
	loff_t pos = off;

	if (!file || !(((struct file *)file)->f_mode & FMODE_WRITE))
		return -EBADF;
	return kernel_write(file, buf, len, &pos);
}
EXPORT_SYMBOL(fki_file_pwrite);

/* The arguments are on the foreign stack: read before Linux runs and written after, with IRQs and preemption off. */
struct fki_sync_args { void *file; long ret; };
static void fki_file_sync_body(void *p)
{
	struct fki_sync_args *a = p;
	struct file *f = a->file;
	long ret;

	local_irq_enable();
	preempt_enable();
	ret = vfs_fsync(f, 0);
	preempt_disable();
	local_irq_disable();
	a->ret = ret;
}

long fki_file_sync(void *file)
{
	struct fki_sync_args a = { .file = file, .ret = -EIO };

	if (!file)
		return -EBADF;
	fki_linux_runs(fki_file_sync_body, &a);
	return a.ret;
}
EXPORT_SYMBOL(fki_file_sync);

struct fki_discard_args { void *file; fki_u64 off; fki_u64 len; int ret; };
static void fki_file_discard_body(void *p)
{
	struct fki_discard_args *a = p;
	struct file *f = a->file;
	loff_t off = (loff_t)a->off;
	loff_t len = (loff_t)a->len;
	int r;

	local_irq_enable();
	preempt_enable();
	/* Works for both sparse regular files (hole punch) and block devices (TRIM/discard). */
	r = vfs_fallocate(f, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, len);
	if (r == -EOPNOTSUPP || r == -EINVAL)
		r = 0;	/* harmless no-op on filesystems/devices without discard support */
	preempt_disable();
	local_irq_disable();
	a->ret = r;
}

int fki_file_discard(void *file, fki_u64 off, fki_u64 len)
{
	struct fki_discard_args a = { file, off, len, -EBADF };

	if (!file || !(((struct file *)file)->f_mode & FMODE_WRITE))
		return -EBADF;
	if (!len)
		return 0;
	fki_linux_runs(fki_file_discard_body, &a);
	return a.ret;
}
EXPORT_SYMBOL(fki_file_discard);

void fki_file_close(void *file)
{
	if (file)
		filp_close(file, NULL);
}
EXPORT_SYMBOL(fki_file_close);

/* ---- module init / exit ---- */

static void fki_bounce_pool_free(void)
{
	unsigned int i;

	for (i = 0; i < FKI_BOUNCE_SLOTS; i++) {
		if (fki_bounce_pool[i]) {
			kvfree(fki_bounce_pool[i]);
			fki_bounce_pool[i] = NULL;
		}
		atomic_set(&fki_bounce_busy[i], 0);
	}
}

static int __init fki_init(void)
{
	struct net_device *dev;
	unsigned int i;
	int err, cpu;

	for (i = 0; i < FKI_BOUNCE_SLOTS; i++) {
		fki_bounce_pool[i] = kvzalloc(FKI_FILE_CHUNK, GFP_KERNEL);
		if (!fki_bounce_pool[i]) {
			fki_bounce_pool_free();
			return -ENOMEM;
		}
	}
	for_each_possible_cpu(cpu)
		INIT_CSD(per_cpu_ptr(&fki_kick_csd, cpu), fki_kick_fn, NULL);
	err = fki_arch_init();
	if (err) {
		fki_bounce_pool_free();
		return err;
	}
	err = fki_chan_init();
	if (err) {
		pr_err("fki: no byte channels (%d)\n", err);
		fki_arch_exit();
		fki_bounce_pool_free();
		return err;
	}
	skb_queue_head_init(&fki_net_rxq);
	err = fki_hostcall_init();
	if (err)
		pr_warn("fki: no /dev/xnu-hostcall (%d)\n", err);
	err = fki_bus_init();
	if (err)
		pr_warn("fki: no /dev/fki-bus (%d)\n", err);
	err = fki_shm_init();
	if (err)
		pr_warn("fki: shm init failed (%d)\n", err);
	err = fki_console_init();
	if (err)
		pr_warn("fki: no /dev/xnu-console (%d)\n", err);
	dev = alloc_etherdev(0);
	if (!dev)
		return 0;	/* no link; the rest of fki still works */
	strscpy(dev->name, "xnu0", IFNAMSIZ);
	dev->netdev_ops = &fki_net_ops;
	eth_hw_addr_random(dev);
	dev->min_mtu = 68;
	dev->max_mtu = ETH_DATA_LEN;
	err = register_netdev(dev);
	if (err) {
		free_netdev(dev);
		pr_warn("fki: no xnu0 link (%d)\n", err);
		return 0;
	}
	fki_netdev = dev;
	return 0;
}

static void __exit fki_exit(void)
{
	fki_console_exit();
	fki_shm_exit();
	fki_bus_exit();
	fki_hostcall_exit();
	fki_chan_exit();
	if (fki_netdev) {
		unregister_netdev(fki_netdev);
		free_netdev(fki_netdev);
		fki_netdev = NULL;
	}
	skb_queue_purge(&fki_net_rxq);
	fki_arch_exit();
	fki_bounce_pool_free();
}
module_init(fki_init);
module_exit(fki_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Foreign kernel interface v6");

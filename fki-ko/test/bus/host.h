/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal Linux kernel stand-in for user-space ASan/UBSan testing of
 * fki_shm.c and fki_bus.c directly.
 */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef int32_t s32;
typedef uint64_t u64;
typedef int64_t s64;
typedef unsigned int __poll_t;
typedef long long host_loff_t;
#define loff_t host_loff_t
#define __user
#define EXPORT_SYMBOL(x)
#define THIS_MODULE 0
#define GFP_KERNEL 0
#define ERESTARTSYS 512
#ifndef O_LARGEFILE
#define O_LARGEFILE 0
#endif
#ifndef FALLOC_FL_KEEP_SIZE
#define FALLOC_FL_KEEP_SIZE 0x01
#endif
#ifndef FALLOC_FL_PUNCH_HOLE
#define FALLOC_FL_PUNCH_HOLE 0x02
#endif

#define PAGE_SHIFT 12
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define PAGE_MASK (~(PAGE_SIZE - 1UL))
#define PAGE_ALIGN(x) (((x) + PAGE_SIZE - 1UL) & PAGE_MASK)

#define EPOLLIN     0x001U
#define EPOLLOUT    0x004U
#define EPOLLERR    0x008U
#define EPOLLHUP    0x010U
#define EPOLLRDNORM 0x040U
#define EPOLLWRNORM 0x100U

#define VM_WRITE      0x00000002UL
#define VM_MAYWRITE   0x00000020UL
#define VM_IO         0x00004000UL
#define VM_DONTEXPAND 0x00040000UL
#define VM_DONTDUMP   0x04000000UL

#define min(a, b) ({ __typeof__(a) a_ = (a); __typeof__(b) b_ = (b); a_ < b_ ? a_ : b_; })
#define min_t(type, a, b) ({ type a_ = (a); type b_ = (b); a_ < b_ ? a_ : b_; })

#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)

typedef struct { int64_t v; } atomic64_t;
#define ATOMIC64_INIT(x) { (x) }
static inline int64_t atomic64_read(const atomic64_t *a) { return __atomic_load_n(&a->v, __ATOMIC_SEQ_CST); }
static inline void atomic64_set(atomic64_t *a, int64_t v) { __atomic_store_n(&a->v, v, __ATOMIC_SEQ_CST); }
static inline void atomic64_inc(atomic64_t *a) { __atomic_add_fetch(&a->v, 1, __ATOMIC_SEQ_CST); }

typedef struct { pthread_mutex_t m; } raw_spinlock_t;
typedef struct { pthread_mutex_t m; } spinlock_t;
#define DEFINE_RAW_SPINLOCK(x) raw_spinlock_t x = { PTHREAD_MUTEX_INITIALIZER }
#define DEFINE_SPINLOCK(x)     spinlock_t x = { PTHREAD_MUTEX_INITIALIZER }
#define spin_lock_init(l) pthread_mutex_init(&(l)->m, NULL)
#define raw_spin_lock_irqsave(l, flags) do { (flags) = 0; pthread_mutex_lock(&(l)->m); } while (0)
#define raw_spin_unlock_irqrestore(l, flags) do { (void)(flags); pthread_mutex_unlock(&(l)->m); } while (0)
#define spin_lock_irqsave(l, flags) do { (flags) = 0; pthread_mutex_lock(&(l)->m); } while (0)
#define spin_unlock_irqrestore(l, flags) do { (void)(flags); pthread_mutex_unlock(&(l)->m); } while (0)

struct mutex { pthread_mutex_t m; };
#define DEFINE_MUTEX(x) struct mutex x = { PTHREAD_MUTEX_INITIALIZER }
#define mutex_lock(l) pthread_mutex_lock(&(l)->m)
#define mutex_unlock(l) pthread_mutex_unlock(&(l)->m)

typedef struct wait_queue_head {
	pthread_mutex_t m;
	pthread_cond_t c;
	int sleepers, polled, wakes;
} wait_queue_head_t;
#define DECLARE_WAIT_QUEUE_HEAD(x) wait_queue_head_t x = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0, 0, 0 }
static inline void init_waitqueue_head(wait_queue_head_t *wq)
{
	pthread_mutex_init(&wq->m, NULL);
	pthread_cond_init(&wq->c, NULL);
	wq->sleepers = wq->polled = wq->wakes = 0;
}
static inline void wake_up_interruptible(wait_queue_head_t *wq)
{
	pthread_mutex_lock(&wq->m);
	wq->wakes++;
	pthread_cond_broadcast(&wq->c);
	pthread_mutex_unlock(&wq->m);
}
#define wake_up(wq) wake_up_interruptible(wq)
static inline bool wq_has_sleeper(wait_queue_head_t *wq)
{
	return __atomic_load_n(&wq->sleepers, __ATOMIC_SEQ_CST) ||
	       __atomic_load_n(&wq->polled, __ATOMIC_SEQ_CST);
}
#define wait_event(wq, cond) do { while (!(cond)) {} } while (0)
#define wait_event_interruptible(wq, cond) ({ while (!(cond)) {} 0; })

struct inode { loff_t size; };
struct address_space { struct inode *host; };
struct file {
	void *private_data;
	unsigned int f_flags;
	int fd;
	struct inode ino;
	struct address_space mapping;
	struct address_space *f_mapping;
};
typedef struct poll_table_struct { int unused; } poll_table;
static inline void poll_wait(struct file *f, wait_queue_head_t *wq, poll_table *pt)
{
	(void)f;
	if (pt)
		__atomic_store_n(&wq->polled, 1, __ATOMIC_SEQ_CST);
}

struct vm_area_struct {
	unsigned long vm_start;
	unsigned long vm_end;
	unsigned long vm_pgoff;
	unsigned long vm_flags;
	unsigned long vm_page_prot;
};
static inline void vm_flags_set(struct vm_area_struct *vma, unsigned long f) { vma->vm_flags |= f; }
static inline void vm_flags_clear(struct vm_area_struct *vma, unsigned long f) { vma->vm_flags &= ~f; }

struct file_operations {
	void *owner;
	int (*open)(struct inode *, struct file *);
	int (*release)(struct inode *, struct file *);
	ssize_t (*read)(struct file *, char *, size_t, loff_t *);
	ssize_t (*write)(struct file *, const char *, size_t, loff_t *);
	int (*mmap)(struct file *, struct vm_area_struct *);
	__poll_t (*poll)(struct file *, poll_table *);
	long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
};

#define MISC_DYNAMIC_MINOR 255
struct miscdevice {
	int minor;
	const char *name;
	const struct file_operations *fops;
	unsigned short mode;
	void *this_device;
};
int misc_register(struct miscdevice *m);
void misc_deregister(struct miscdevice *m);

static inline void *kzalloc(size_t n, int gfp) { (void)gfp; return calloc(1, n); }
static inline void kfree(const void *p) { free((void *)p); }
static inline void *kvmalloc(size_t n, int gfp) { (void)gfp; return malloc(n); }
static inline void *kvcalloc(size_t n, size_t sz, int gfp) { (void)gfp; return calloc(n, sz); }
static inline void kvfree(const void *p) { free((void *)p); }

static inline size_t strscpy(char *dst, const char *src, size_t size)
{
	if (!size)
		return 0;
	size_t len = strlen(src);
	if (len >= size)
		len = size - 1;
	memcpy(dst, src, len);
	dst[len] = '\0';
	return len;
}

#define ERR_PTR(err) ((void *)(intptr_t)(err))
#define PTR_ERR(ptr) ((long)(intptr_t)(ptr))
#define IS_ERR(ptr)  ((uintptr_t)(ptr) >= (uintptr_t)-4095L)

struct file *filp_open(const char *path, int flags, int mode);
int filp_close(struct file *f, void *id);
loff_t i_size_read(const struct inode *ino);
ssize_t kernel_read(struct file *f, void *buf, size_t count, loff_t *pos);
ssize_t kernel_write(struct file *f, const void *buf, size_t count, loff_t *pos);
int vfs_fsync(struct file *f, int datasync);
int vfs_fallocate(struct file *f, int mode, loff_t offset, loff_t len);
int remap_pfn_range(struct vm_area_struct *vma, unsigned long addr, unsigned long pfn,
		    unsigned long size, unsigned long prot);

unsigned long copy_to_user(void *to, const void *from, unsigned long n);
unsigned long copy_from_user(void *to, const void *from, unsigned long n);

extern int host_irqs_off;
extern u64 host_mono_ns;
static inline u64 ktime_get_mono_fast_ns(void) { return host_mono_ns; }
#define irqs_disabled() host_irqs_off
static inline void local_irq_enable(void) { host_irqs_off = 0; }
static inline void local_irq_disable(void) { host_irqs_off = 1; }
static inline void preempt_enable(void) {}
static inline void preempt_disable(void) {}
#ifndef noinline
#define noinline __attribute__((__noinline__))
#endif
#define pr_info(...) do {} while (0)
#define pr_warn(...) do {} while (0)

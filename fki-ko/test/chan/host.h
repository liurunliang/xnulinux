/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What fki_chan.c uses of Linux, for user space (run.sh makes each <linux/...> header it includes a line that includes
 * this one): the types, a file's operations and a misc device as data, locks and a wait queue on pthreads, the
 * barriers and once-accesses as the compiler's atomics. test.c is the rest of the host: user copies, the wakeup's
 * context, fki's own functions that fki_chan.c calls.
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
#include <sys/types.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef unsigned int __poll_t;
typedef long long host_loff_t;
#define loff_t host_loff_t
#define __user
#define ____cacheline_aligned_in_smp __attribute__((aligned(64)))
#define EXPORT_SYMBOL(x)
#define THIS_MODULE 0
#define ERESTARTSYS 512
#define EPOLLIN 0x001U
#define EPOLLOUT 0x004U
#define EPOLLHUP 0x010U
#define EPOLLRDNORM 0x040U
#define EPOLLWRNORM 0x100U
/* (each argument evaluated once, as the kernel's: one of them is a ring's fill, which the other side changes meanwhile) */
#define min(a, b) ({ __typeof__(a) a_ = (a); __typeof__(b) b_ = (b); a_ < b_ ? a_ : b_; })
#define min_t(type, a, b) ({ type a_ = (a); type b_ = (b); a_ < b_ ? a_ : b_; })
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))

#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define WRITE_ONCE(x, v) __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define smp_load_acquire(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define smp_store_release(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define smp_mb() __atomic_thread_fence(__ATOMIC_SEQ_CST)

typedef struct { pthread_mutex_t m; } raw_spinlock_t;
#define raw_spin_lock_init(l) pthread_mutex_init(&(l)->m, NULL)
#define raw_spin_lock_irqsave(l, flags) do { (flags) = 0; pthread_mutex_lock(&(l)->m); } while (0)
#define raw_spin_unlock_irqrestore(l, flags) do { (void)(flags); pthread_mutex_unlock(&(l)->m); } while (0)
struct mutex { pthread_mutex_t m; };
#define mutex_init(l) pthread_mutex_init(&(l)->m, NULL)
#define mutex_lock_interruptible(l) pthread_mutex_lock(&(l)->m)
#define mutex_unlock(l) pthread_mutex_unlock(&(l)->m)

/*
 * A wait queue: who sleeps in wait_event_interruptible (sleepers), whether a poller left its entry (polled, as epoll's
 * stays for good), and how often it was woken (wakes). A sleeper is on the queue, then (smp_mb) tests its condition,
 * as prepare_to_wait() and set_current_state() make it; host_signal is a signal for whoever sleeps or is about to.
 */
typedef struct wait_queue_head { pthread_mutex_t m; pthread_cond_t c; int sleepers, polled, wakes; } wait_queue_head_t;
extern int host_signal;
static inline void init_waitqueue_head(wait_queue_head_t *wq)
{
	pthread_mutex_init(&wq->m, NULL);
	pthread_cond_init(&wq->c, NULL);
}
#define wait_event_interruptible(wq, cond) ({							\
	int r_ = 0;										\
	pthread_mutex_lock(&(wq).m);								\
	__atomic_add_fetch(&(wq).sleepers, 1, __ATOMIC_SEQ_CST);				\
	smp_mb();										\
	while (!(cond)) {									\
		if (__atomic_load_n(&host_signal, __ATOMIC_SEQ_CST)) { r_ = -ERESTARTSYS; break; }	\
		pthread_cond_wait(&(wq).c, &(wq).m);						\
	}											\
	__atomic_sub_fetch(&(wq).sleepers, 1, __ATOMIC_SEQ_CST);				\
	pthread_mutex_unlock(&(wq).m);								\
	r_; })
static inline void wake_up_interruptible(wait_queue_head_t *wq)
{
	pthread_mutex_lock(&wq->m);
	wq->wakes++;
	pthread_cond_broadcast(&wq->c);
	pthread_mutex_unlock(&wq->m);
}
static inline bool wq_has_sleeper(wait_queue_head_t *wq)
{
	smp_mb();
	return __atomic_load_n(&wq->sleepers, __ATOMIC_SEQ_CST) || __atomic_load_n(&wq->polled, __ATOMIC_SEQ_CST);
}

struct inode { int unused; };
struct file { void *private_data; unsigned int f_flags; };
typedef struct poll_table_struct { int unused; } poll_table;
static inline void poll_wait(struct file *f, wait_queue_head_t *wq, poll_table *pt)
{
	(void)f;
	if (pt) __atomic_store_n(&wq->polled, 1, __ATOMIC_SEQ_CST);
}
struct file_operations {
	void *owner;
	int (*open)(struct inode *, struct file *);
	int (*release)(struct inode *, struct file *);
	ssize_t (*read)(struct file *, char *, size_t, loff_t *);
	ssize_t (*write)(struct file *, const char *, size_t, loff_t *);
	__poll_t (*poll)(struct file *, poll_table *);
};
static inline int stream_open(struct inode *i, struct file *f) { (void)i; (void)f; return 0; }

#define MISC_DYNAMIC_MINOR 255
struct miscdevice { int minor; const char *name; const struct file_operations *fops; unsigned short mode; void *this_device; };
int misc_register(struct miscdevice *m);
void misc_deregister(struct miscdevice *m);

unsigned long copy_to_user(void *to, const void *from, unsigned long n);
unsigned long copy_from_user(void *to, const void *from, unsigned long n);
#define vzalloc(n) calloc(1, (n))
#define vfree(p) free(p)
extern int host_irqs_off;	/* the caller is the foreign kernel, inside fki_enter() */
#define irqs_disabled() host_irqs_off

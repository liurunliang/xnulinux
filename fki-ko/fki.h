/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
/*
 * Foreign kernel interface (FKI), version 6.
 *
 * The only interface between Linux and a foreign-kernel module. It is
 * semantic and shaped like a hypervisor interface: plain integer types and
 * opaque handles, no Linux structure crosses it. A foreign module includes
 * this header only.
 */
#ifndef _LINUX_FKI_H
#define _LINUX_FKI_H

#define FKI_VERSION 6

#ifndef __KERNEL__
#include <stdint.h>
typedef uint32_t fki_u32;
typedef int32_t  fki_s32;
typedef uint64_t fki_u64;
typedef int64_t  fki_s64;
#else
#include <linux/types.h>
typedef u32 fki_u32;
typedef s32 fki_s32;
typedef u64 fki_u64;
typedef s64 fki_s64;
#endif

/* Host capability bits returned by fki_caps(). */
#define FKI_CAP_EL0         (1UL << 0)	/* hosted kernel runs at EL0 */
#define FKI_CAP_HIGH_WINDOW (1UL << 1)	/* host manages TTBR1 high window */
#define FKI_CAP_PAC         (1UL << 2)	/* per-context PAC keys supported */
#define FKI_CAP_EXEC_ONLY   (1UL << 3)	/* execute-only (--x) user mappings supported */
#define FKI_CAP_CARVE_OUT   (1UL << 4)	/* x86_64: static memmap= carve-out path supported */
#define FKI_CAP_PMEM        (1UL << 5)	/* x86_64: paged discontiguous guest RAM (fki_pmem) supported */

/* Page mapping protection bits for fki_high_map() and fki_as_map(). */
#define FKI_PROT_READ       (1 << 0)
#define FKI_PROT_WRITE      (1 << 1)
#define FKI_PROT_EXEC       (1 << 2)

/* Physically contiguous memory, mapped contiguously and executable. */
struct fki_region {
	void *va;
	fki_u64 pa;
	fki_u64 size;
	void *handle;
};

/* Pointer authentication keys (each 128 bits: lo, hi). */
struct fki_pac_keys {
	fki_u64 ia[2], ib[2], da[2], db[2], ga[2];
	fki_u64 sctlr_en;	/* SCTLR_EL1 EnIA|EnIB|EnDA|EnDB bits */
};

/* User-context register state and stop info (FKI_CAP_EL0 hosts). */
struct fki_utcb_regs {
	fki_u64 x[31];
	fki_u64 sp, pc, pstate, tpidr, tpidrro;
};

enum {
	FKI_STOP_SYSCALL   = 1,
	FKI_STOP_PAGEFAULT = 2,
	FKI_STOP_EXCEPTION = 3,
	FKI_STOP_INTERRUPT = 4,
};

struct fki_utcb_stop {
	int kind;
	fki_u64 fault_addr, fault_ip, esr;
};

#if defined(__x86_64__)
/* Native Ring 0 -> Ring 3 user execution state on x86_64. */
struct fki_x86_user_regs {
	fki_u64 rax, rbx, rcx, rdx;
	fki_u64 rsi, rdi, rbp, rsp;
	fki_u64 r8, r9, r10, r11;
	fki_u64 r12, r13, r14, r15;
	fki_u64 rip, rflags;
	fki_u64 fsbase, gsbase;
	fki_u64 cr3;
	fki_u64 fx_ptr;		/* optional 16-byte (FXSAVE64) or 64-byte (XSAVE64) aligned save area (0 = skip) */
	fki_u64 xsave_mask;	/* 0 = legacy FXSAVE64/FXRSTOR64; nonzero = XSAVE64/XRSTOR64 mask (e.g. 0x7 for AVX) */
};

struct fki_x86_user_stop {
	int kind;		/* FKI_STOP_SYSCALL / PAGEFAULT / EXCEPTION / INTERRUPT */
	int vector;		/* IDT vector (0..255), 0 for SYSCALL */
	fki_u64 err_code;	/* hardware error code (or 0) */
	fki_u64 cr2;		/* faulting linear address (for PAGEFAULT) */
};
#endif

#ifdef __cplusplus
extern "C" {
#endif
int fki_version(void);
unsigned long fki_caps(void);
int fki_cpu_id(void);
void fki_log(const char *s, unsigned long len);
void fki_log_alert(const char *s, unsigned long len);	/* KERN_ALERT: on the console even when it is quiet */
int fki_region_alloc(unsigned long size, struct fki_region *r);
void fki_region_free(struct fki_region *r);
/* A named blob from the firmware search path. */
int fki_blob_get(const char *name, const void **data, unsigned long *size, void **handle);
void fki_blob_put(void *handle);
/* Enter and leave a foreign context on this CPU: no preemption, no interrupts, foreign PAC keys; the FP/SIMD registers are
 * the foreign kernel's to use (the current task's state saved first). */
unsigned long fki_enter(const struct fki_pac_keys *foreign, struct fki_pac_keys *saved);
void fki_leave(unsigned long cookie, const struct fki_pac_keys *saved);
/* Swap PAC keys only (caller already in a foreign context): save current into *save, load *load. */
int fki_pac_swap(const struct fki_pac_keys *load, struct fki_pac_keys *save);
fki_u64 fki_counter_frequency(void);
fki_u64 fki_counter(void);
void fki_random(void *buf, unsigned long len);
/* sleeps until Linux's generator is seeded (process context): 0, or -errno when a signal comes first */
int fki_random_wait(void);
/*
 * Physically contiguous memory with real physical addresses (for a foreign kernel whose own page tables
 * the hardware walks). va is a kernel linear-map address (RW, not executable). size rounds up to a power of two.
 */
int fki_contig_alloc(unsigned long size, struct fki_region *r);
void fki_contig_free(struct fki_region *r);
/*
 * The top foreign window: the L1 table that Linux's TTBR1 L0 entry for va points to. A foreign kernel may
 * own L1 entries Linux leaves empty in that table; fki_window_set installs one (then a full TLB flush).
 */
int fki_window_l1(unsigned long va, unsigned long long **l1_va, fki_u64 *l1_pa);
void fki_window_set(unsigned long long *slot, fki_u64 desc);
/*
 * Host-managed foreign kernel memory and high-window mappings (FKI_CAP_HIGH_WINDOW):
 * fki_kmem_alloc allocates backing memory (no multi-GB physical contiguity required), maps it at high_va
 * as RWX, associates synthetic physical addresses starting at pa_base, and binds the high window on all CPUs.
 * fki_high_map/unmap/flush mirror additional kernel-VA mappings backed by xpa in [pa_base, pa_base + size).
 * fki_high_map only supports new mappings or in-place same-PFN re-protection; cross-PFN replacement
 * returns -EBUSY and requires the caller to fki_high_unmap while quiescent first.
 * fki_kmem_alias maps the first size bytes of the memory a second time, at va, in the same frames and as RWX and
 * as permanent as at high_va (2 MiB aligned, apart from the first mapping, nothing else mapped there). A later
 * call with the same va and another size grows or shrinks it. Only before the foreign kernel runs.
 */
int fki_kmem_alloc(unsigned long size, unsigned long high_va, fki_u64 pa_base, struct fki_region *r);
int fki_kmem_alias(struct fki_region *r, unsigned long va, unsigned long size);
void fki_kmem_free(struct fki_region *r);
int fki_high_map(unsigned long va, fki_u64 xpa, unsigned long size, int prot);
void fki_high_unmap(unsigned long va, unsigned long size);
void fki_high_flush(void);
int fki_high_txn_begin(unsigned long va, unsigned long size, void **handle_out);
void fki_high_txn_restore(void *txn);
void fki_high_txn_end(void *txn);
int fki_high_read_u64x2(unsigned long va, fki_u64 *out0, fki_u64 *out1);
void fki_icache_flush(unsigned long va, unsigned long size);
/*
 * Host-managed user address spaces and user execution contexts (FKI_CAP_EL0).
 * Passing as == NULL to fki_as_unmap() broadcasts the unmap of [va, va + size)
 * across all active user address spaces (for shared/nested page tables).
 */
void *fki_as_create(void);
void fki_as_destroy(void *as);
int fki_as_map(void *as, unsigned long va, fki_u64 xpa, unsigned long size, int prot);
void fki_as_unmap(void *as, unsigned long va, unsigned long size);
void fki_as_flush(void *as);
void *fki_utcb_create(void *as);
void fki_utcb_destroy(void *utcb);
int fki_utcb_set_as(void *utcb, void *as);
int fki_utcb_set_pac(void *utcb, const struct fki_pac_keys *keys);
int fki_utcb_run(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop);
int fki_utcb_resume(void *utcb, struct fki_utcb_regs *regs, struct fki_utcb_stop *stop);
int fki_utcb_sync_regs(void *utcb, struct fki_utcb_regs *regs);
int fki_utcb_fpu_read(void *utcb, void *buf, unsigned long len);
int fki_utcb_fpu_write(void *utcb, const void *buf, unsigned long len);
#if defined(__x86_64__)
/* Run Ring 3 user code on this CPU (called inside fki_enter, IRQs & preemption off). */
int fki_x86_run_user(struct fki_x86_user_regs *regs, struct fki_x86_user_stop *stop);
/*
 * Native Ring 0 XNU kernel #PF (vector 14) and #GP (vector 13) trap hooks.
 * pf_fn(cr2, err_code, &rip) and gp_fn(err_code, &rip) execute directly in XNU Ring 0
 * with XNU's CR3 and GSBASE live, then iretq back to the faulting instruction (or
 * updated recovery RIP). Pass 0, 0 to disarm.
 */
void fki_x86_kern_trap_set(unsigned long pf_fn, unsigned long gp_fn);
void fki_x86_kern_idt_load(void);
void fki_x86_linux_idt_load(void);

/*
 * Paged discontiguous guest memory (x86_64): keeps guest-relative GPAs [0, max_pages)
 * dense via 4 KiB page tables while backing pages individually from Linux RAM without
 * physically contiguous allocations. h2g covers host physical space up to 2 TiB
 * (41-bit HPA) using a 2-level table storing (gppn + 1).
 */
#define FKI_X86_HOST_PA_BITS    41U
#define FKI_X86_H2G_L2_SHIFT    10U
#define FKI_X86_H2G_L2_ENTRIES  (1U << FKI_X86_H2G_L2_SHIFT)
#define FKI_X86_H2G_L2_MASK     (FKI_X86_H2G_L2_ENTRIES - 1U)
#define FKI_X86_H2G_L1_SHIFT    (FKI_X86_HOST_PA_BITS - 12U - FKI_X86_H2G_L2_SHIFT)
#define FKI_X86_H2G_L1_ENTRIES  (1U << FKI_X86_H2G_L1_SHIFT)

#define FKI_PMEM_FLAG_PAGED     (1ULL << 0)
#define FKI_PMEM_FLAG_LOW_HOST  (1ULL << 1)

struct fki_pmem_stats {
	fki_u64 max_pages;            /* virtual guest RAM capacity in 4 KiB pages */
	fki_u64 min_pages;            /* balloon minimum floor in 4 KiB pages */
	fki_u64 backed_pages;         /* currently backed guest 4 KiB pages */
	fki_u64 target_pages;         /* host-recommended target in 4 KiB pages */
	fki_u64 host_avail_pages;     /* host si_mem_available() in 4 KiB pages */
	fki_u64 host_reserve_pages;   /* configured host_reserve_mb in 4 KiB pages */
	fki_u64 shrink_pending_pages; /* pending host reclaim request in 4 KiB pages */
	fki_u64 flags;                /* FKI_PMEM_FLAG_* */
};

struct fki_pmem {
	fki_u64 max_pages;
	fki_u64 min_pages;
	fki_u64 host_reserve_pages;
	fki_u64 backed_pages;
	fki_u32 *g2h_pfn;
	fki_u32 **h2g_l1;
	void *priv;
};

int fki_pmem_alloc(struct fki_pmem *pm, unsigned long max_pages,
		   unsigned long min_pages, unsigned long host_reserve_pages);
int fki_pmem_build_boot_pd(struct fki_pmem *pm, unsigned int first_pde,
			   unsigned long map_pages, fki_u64 *pd_pa_out);
void fki_pmem_free(struct fki_pmem *pm);
int fki_pmem_populate_range(struct fki_pmem *pm, unsigned long gfn,
			    unsigned long count, int zero);
long fki_pmem_grow(struct fki_pmem *pm, const fki_u64 *gfns, unsigned long count);
long fki_pmem_shrink(struct fki_pmem *pm, const fki_u64 *gfns, unsigned long count);
int fki_pmem_query(struct fki_pmem *pm, struct fki_pmem_stats *out);
void *fki_pmem_kva(const struct fki_pmem *pm, unsigned long gfn);
#endif
/*
 * Called from inside fki_enter() (preemption and IRQs off): let Linux run (IRQs and preemption on)
 * until the counter reaches deadline or max_ns pass, or fki_kick_cpu() is called for this CPU, then return with them off
 * again. Not at all if *wake (when given) is already nonzero: the kicker sets it before kicking.
 */
void fki_idle_until(fki_u64 counter_deadline, fki_u64 max_ns, const volatile unsigned int *wake);
/*
 * Called from inside fki_enter() while the hosted kernel is busy: let Linux take its pending interrupts and
 * reschedule if it must (RCU, other tasks on this CPU), then return with IRQs and preemption off again.
 */
void fki_yield(void);
/* The host's wall clock (UTC): seconds and nanoseconds since 1970. */
void fki_realtime(fki_u64 *sec, fki_u64 *nsec);
/*
 * A virtual Ethernet link to Linux (the netdev "xnu0"): send one frame (header included, no FCS); receive the next
 * frame Linux sent (its length, 0 when none waits); how many frames wait.
 */
long fki_net_send(const void *frame, unsigned long len);
long fki_net_recv(void *buf, unsigned long len);
long fki_net_pending(void);
/* Keep the calling task on one CPU (the hosted kernel sees that CPU's MPIDR). */
int fki_bind_cpu(int cpu);
/* CPUs: how many are online, and a CPU's MPIDR (from ordinary Linux context) */
int fki_num_cpus(void);
int fki_cpu_mpidr(int cpu, fki_u64 *mpidr);
/* Make the foreign kernel on a CPU look at its pending work: wake its idle call, or interrupt it (interrupts may be off) */
void fki_kick_cpu(int cpu);
/*
 * A helper kernel thread bound to one CPU: fn(arg) runs until it returns or fki_thread_stop() is called;
 * fn should loop on !fki_thread_should_stop() and sleep with fki_msleep().
 */
void *fki_thread_start(int (*fn)(void *), void *arg, int cpu, const char *name);
void fki_thread_stop(void *thread);
int fki_thread_should_stop(void);
/* In a helper thread: sleep until *flag is non-zero or the thread is told to stop; fki_thread_wake() wakes it (callable
 * with interrupts off, after setting the flag) */
void fki_thread_wait(const volatile unsigned long *flag);
void fki_thread_wake(void *thread);
void fki_msleep(unsigned int ms);
/*
 * Foreign kernel faults: a kernel-mode data or instruction abort whose address or faulting pc is in [lo, hi) is offered
 * to handler (far, esr, the faulting registers) before Linux's own handling; handler returns 0 when the exception should
 * return (the faulting instruction runs again, or wherever fki_regs_set_pc points it), nonzero to let Linux handle it as
 * usual. One registration at a time.
 */
unsigned long fki_regs_pc(void *regs);
unsigned long fki_regs_lr(void *regs);
unsigned long fki_regs_pstate(void *regs);	/* the interrupted PSTATE (SPSR) */
void fki_regs_set_pc(void *regs, unsigned long pc);
void fki_regs_set_reg(void *regs, unsigned int n, unsigned long v);	/* x0..x30 */
unsigned long fki_regs_reg(void *regs, unsigned int n);			/* x0..x30 */
int fki_fault_register(unsigned long lo, unsigned long hi, int (*handler)(unsigned long far, unsigned long esr, void *regs));
void fki_fault_unregister(void);
/* Read 8 bytes of RAM by physical address (debugging: walking a foreign page table). */
fki_u64 fki_phys_peek(fki_u64 pa);
/*
 * A host file as backing store (a foreign block device's image). fki_file_open is called from ordinary Linux context
 * and returns an opaque handle (NULL on failure) and the file's size. fki_file_rw is called from inside fki_enter():
 * it lets Linux run (IRQs and preemption on) for the I/O, copies through a Linux bounce buffer to or from buf
 * (with IRQs off again), and returns the bytes moved or a negative errno.
 */
void *fki_file_open(const char *path, int writable, fki_u64 *size);
long fki_file_rw(void *file, int write, void *buf, unsigned long len, fki_u64 off);
/*
 * What was written to a host file to stable storage (vfs_fsync, data and metadata); from inside fki_enter(), as
 * fki_file_rw. 0 or a negative errno (an I/O error of an earlier write-back included).
 */
long fki_file_sync(void *file);
int fki_file_discard(void *file, fki_u64 off, fki_u64 len);
void fki_file_close(void *file);
/* Read/write a host file from ordinary Linux context (not inside fki_enter()); bytes moved or -errno. */
long fki_file_pread(void *file, void *buf, unsigned long len, fki_u64 off);
long fki_file_pwrite(void *file, const void *buf, unsigned long len, fki_u64 off);
/*
 * A host call (from inside fki_enter()): len bytes at req to the Linux service reading /dev/xnu-hostcall, its reply into
 * reply (at most max bytes). Returns the reply's length or a negative errno (-ETIMEDOUT: no service answered).
 */
long fki_hostcall(const void *req, unsigned long len, void *reply, unsigned long max);
/*
 * Byte channels to Linux user processes: FKI_CHANNELS of them, numbered from 0. Each is a ring of bytes each way between
 * the foreign kernel's end and a character device (/dev/xnu-chan0, /dev/xnu-chan1: read, write and poll, blocking or
 * not; one open at a time, another is refused with -EBUSY).
 *
 * An end that opens has nothing to read: what was written to it before is dropped. Bytes written to an end that is not
 * open are refused (-EPIPE). A stream is two ends open together, and it is over when one of them closes: the other
 * reads what was written before the close and then the end of the stream (the device: 0 bytes and EPOLLHUP; the foreign
 * kernel: FKI_CHAN_HUP), and its writes are refused (-EPIPE), until it closes and opens again itself. That holds
 * whoever opens the closed end meanwhile: the new opener's writes find no room until then, so no byte of one stream is
 * read in another, and a reader that comes late still reads where its stream ended. Until the other end has been open
 * at all there is no end of the stream, only nothing to read yet.
 *
 * The foreign kernel's calls never wait: they move what fits now. From inside fki_enter() or ordinary Linux context, on
 * any CPU; the foreign kernel has one reader and one writer in a channel at a time.
 */
#define FKI_CHANNELS 16
#define FKI_CHAN_OPEN (1U << 0)	/* the device is open */
#define FKI_CHAN_HUP  (1U << 1)	/* this end's stream is over: the device, open with it, has closed (and may be open again) */
/* The foreign kernel's end: 0, -EBUSY when it is open already, -ENODEV when there is no such channel. */
int fki_chan_open(unsigned int chan);
void fki_chan_close(unsigned int chan);
/*
 * The foreign kernel's end, open, closes and opens in one step: what it has not read is dropped and a stream that was
 * over for it is behind it, without the device finding this end closed in between (a process waiting to write to it
 * would be refused there). For an end that stays open across the device's openers, when it has read the end of a
 * stream. 0, -EBADF when the end is not open.
 */
int fki_chan_reopen(unsigned int chan);
/* Bytes moved: fewer than len when no more wait (read) or fit (write), 0 when none; or a negative errno. */
long fki_chan_read(unsigned int chan, void *buf, unsigned long len);
long fki_chan_write(unsigned int chan, const void *buf, unsigned long len);
/*
 * FKI_CHAN_* bits; into *in the bytes that wait to be read, into *out the room to write (0 while a write would not go:
 * the device is not open, or this end's stream or the device's previous one is over and not left yet).
 */
unsigned int fki_chan_state(unsigned int chan, unsigned long *in, unsigned long *out);
/*
 * Host events: what happens on the host's side of something the foreign kernel may be waiting on.
 *   Bits  0..15: FKI_EVENT_CHAN(n) — byte channel n opened/closed, data readable or room writable.
 *   Bits 16..31: FKI-Bus / host device events (device table, HID input, power/backlight, extdisk, net RX).
 * Raising one makes the foreign kernel's first CPU look, as fki_kick_cpu() does, and fki_idle_until() on that CPU does
 * not sleep while one is pending. fki_events() returns the pending events and clears them.
 */
#define FKI_EVENT_CHAN(n)  (1U << (n))
#define FKI_EVENT_BUS      (1U << 16)
#define FKI_EVENT_INPUT    (1U << 17)
#define FKI_EVENT_POWER    (1U << 18)
#define FKI_EVENT_EXTDISK  (1U << 19)
#define FKI_EVENT_NET      (1U << 20)
#define FKI_EVENT_DISPLAY  (1U << 21)
#define FKI_EVENT_AUDIO    (1U << 22)
#define FKI_EVENT_GPU      (1U << 23) /* host: armed GPU bridge client has reply bytes ready */
#define FKI_EVENT_MEM      (1U << 24) /* host: Linux memory pressure / shrinker / reclaim_mb pending */
#define FKI_EVENT_BUS_MASK (FKI_EVENT_BUS | FKI_EVENT_INPUT | FKI_EVENT_POWER | \
			    FKI_EVENT_EXTDISK | FKI_EVENT_NET | FKI_EVENT_DISPLAY | \
			    FKI_EVENT_AUDIO | FKI_EVENT_GPU | FKI_EVENT_MEM)
unsigned int fki_events(void);
/*
 * Unified shared-memory slots (fki_shm): register physically contiguous ranges inside the foreign kernel's carve-out
 * for zero-copy host mmap + poll wakeup (exposed via /dev/fki-bus FKI_BUS_BIND_SHM and slot aliases).
 *
 * Slot metadata convention:
 *   FKI_SHM_FB / FB0..3 (0, 3, 4, 5): meta0 = ((u64)width << 32) | height,
 *                                     meta1 = ((u64)stride << 32) | ((u64)scale_hint << 16) | (refresh_hz & 0xffffU)
 *   FKI_SHM_AUDIO (1): meta0 = 0, meta1 = 0
 *   FKI_SHM_CLIP  (2): meta0 = 0, meta1 = 0
 */
enum fki_shm_slot {
	FKI_SHM_FB     = 0,
	FKI_SHM_FB0    = 0,
	FKI_SHM_AUDIO  = 1,
	FKI_SHM_CLIP   = 2,
	FKI_SHM_FB1    = 3,
	FKI_SHM_FB2    = 4,
	FKI_SHM_FB3    = 5,
	FKI_SHM_CURSOR = 6,
	FKI_SHM_SLOTS  = 8,
};
#define FKI_MAX_DISPLAYS    4U
#define FKI_SHM_FB_UNIT(u)  ((u) == 0U ? (unsigned int)FKI_SHM_FB0 : (unsigned int)(FKI_SHM_FB1 + ((u) - 1U)))
int fki_shm_register(unsigned int slot, fki_u64 pa, unsigned long size, fki_u64 meta0, fki_u64 meta1);
int fki_shm_register_pfns(unsigned int slot, const fki_u32 *pfns, unsigned long npages,
			  fki_u64 meta0, fki_u64 meta1);
void fki_shm_unregister(unsigned int slot);
void fki_shm_notify(unsigned int slot, fki_u64 arg0, fki_u64 arg1);
/*
 * Unified device bus (FKI-Bus, /dev/fki-bus): single plain-integer entry point for the device table, event-driven HID
 * input, host-pushed power/backlight state, multi-slot hotplug external disks (0..7), and SHM notifications.
 */
enum fki_dev_type {
	FKI_DEV_NONE      = 0,
	FKI_DEV_DISPLAY   = 1,
	FKI_DEV_GPU       = 2,
	FKI_DEV_INPUT     = 3,
	FKI_DEV_AUDIO     = 4,
	FKI_DEV_EXTDISK   = 5,
	FKI_DEV_POWER     = 6,
	FKI_DEV_HOSTCTL   = 7,
	FKI_DEV_CONSOLE   = 8,
	FKI_DEV_CLIPBOARD = 9,
};
#define FKI_DEV_FLAG_PRESENT  (1U << 0)
#define FKI_DEV_FLAG_READONLY (1U << 1)
#define FKI_DEV_FLAG_ACTIVE   (1U << 2)
#define FKI_BUS_NONE          0xffffffffU
#define FKI_BUS_MAX_DEVS        32
#define FKI_EXTDISK_SLOTS       8
#define FKI_BUS_GPU_CLIENTS     1024
#define FKI_BUS_GPU_READY_WORDS (FKI_BUS_GPU_CLIENTS / 32)

struct fki_bus_dev {
	fki_u32 type;
	fki_u32 unit;
	fki_u32 flags;
	fki_u32 generation;
	fki_u32 shm_slot;
	fki_u32 chan;
	fki_u64 arg0;
	fki_u64 arg1;
};

struct fki_bus_power {
	fki_u32 ac_online;
	fki_u32 battery_present;
	fki_u32 charging;
	fki_u32 charged;
	fki_u32 capacity_pct;
	fki_u32 current_mah;
	fki_u32 max_mah;
	fki_u32 voltage_mv;
	fki_s32 amperage_ma;
	fki_u32 cycle_count;
	fki_s32 time_remaining_min;
	fki_u32 adapter_watts;
	fki_u32 lid_closed;
	fki_u32 generation;
};

struct fki_bus_backlight {
	fki_u32 present;
	fki_u32 current_val;
	fki_u32 max_val;
	fki_u32 generation;
};

struct fki_bus_extdisk {
	fki_u64 size;
	fki_u32 present;
	fki_u32 generation;
	fki_u32 readonly;
	fki_u32 reserved;
	char vendor[16];
	char model[32];
};

#define FKI_TELEM_VALID_CPU_TEMP (1U << 0)
#define FKI_TELEM_VALID_GPU_TEMP (1U << 1)
#define FKI_TELEM_VALID_AMB_TEMP (1U << 2)
#define FKI_TELEM_VALID_FAN0     (1U << 3)
#define FKI_TELEM_VALID_FAN1     (1U << 4)

struct fki_bus_telemetry {
	fki_u32 valid_mask;
	fki_s32 cpu_temp_mc;
	fki_s32 gpu_temp_mc;
	fki_s32 amb_temp_mc;
	fki_u32 fan_count;
	fki_u32 fan0_rpm;
	fki_u32 fan0_min_rpm;
	fki_u32 fan0_max_rpm;
	fki_u32 fan1_rpm;
	fki_u32 generation;
};

#define FKI_DISPLAY_FLAG_BUILTIN (1U << 0)
#define FKI_DISPLAY_FLAG_HIDPI   (1U << 1)
#define FKI_DISPLAY_FLAG_DMABUF  (1U << 2)

struct fki_bus_display {
	fki_u32 unit;
	fki_u32 connected;
	fki_u32 width;
	fki_u32 height;
	fki_u32 refresh_hz;
	fki_u32 mm_width;
	fki_u32 mm_height;
	fki_u32 flags;
	fki_u32 generation;
	fki_u32 flip_seq;
};

#define FKI_DISK_SG_MAX   64U
#define FKI_DISK_SG_WRITE (1U << 0) /* req->flags: write instead of read */
#define FKI_DISK_SG_KVA   (1U << 1) /* seg[i].addr translated to Linux KVA inside guest DRAM */
#define FKI_DISK_SG_FILE  (1U << 2) /* unit == FKI_BUS_NONE: req->arg1 carries struct file * */

struct fki_disk_sg_seg {
	fki_u64 addr;
	fki_u32 len;
	fki_u32 reserved;
};

#define FKI_NET_BATCH_MAX 64U

struct fki_net_frame_desc {
	fki_u32 offset;
	fki_u32 len;
};

enum fki_bus_op_code {
	FKI_BUS_OP_RESET           = 0,  /* guest boot/shutdown reset (clears input ring & transient requests) */
	FKI_BUS_OP_TABLE_READ      = 1,  /* buf = fki_bus_dev[], len = bytes; arg0 out = table gen; ret = count */
	FKI_BUS_OP_INPUT_READ      = 2,  /* buf = 8-byte evdev records, len = bytes; ret = bytes or -errno */
	FKI_BUS_OP_POWER_READ      = 3,  /* buf = fki_bus_power, len = sizeof; ret = 0 or -errno */
	FKI_BUS_OP_BACKLIGHT_GET   = 4,  /* buf = fki_bus_backlight, len = sizeof; ret = 0 */
	FKI_BUS_OP_BACKLIGHT_SET   = 5,  /* arg0 = val, arg1 = max_scale; ret = 0 or -errno */
	FKI_BUS_OP_EXTDISK_STATE   = 6,  /* unit = slot (0..7), buf = fki_bus_extdisk; ret = present (0/1) or -errno */
	FKI_BUS_OP_EXTDISK_RW      = 7,  /* unit = slot, flags = write(0/1), arg0 = off, buf, len; ret = bytes or -errno */
	FKI_BUS_OP_EXTDISK_SYNC    = 8,  /* unit = slot; ret = 0 or -errno */
	FKI_BUS_OP_EXTDISK_EJECT   = 9,  /* unit = slot; ret = 0 or -errno */
	FKI_BUS_OP_EXTDISK_DISCARD = 10, /* unit = slot, arg0 = off, arg1 = len; ret = 0 or -errno */
	FKI_BUS_OP_SHM_NOTIFY      = 11, /* unit = shm_slot, arg0, arg1; ret = 0 or -errno */
	FKI_BUS_OP_DISPLAY_GET     = 12, /* unit = 0..3, buf = fki_bus_display, len = sizeof; ret = 0 or -errno */
	FKI_BUS_OP_DISPLAY_PRESENT = 13, /* unit = 0..3, arg0 = (w<<32)|h, arg1 = ((u64)surf_id<<32)|stride, len = guest write_seq (0 if untracked); ret = 1(dmabuf)/0(shm)/-errno */
	FKI_BUS_OP_SHM_REGISTER    = 14, /* handled by xnu.ko: unit = FB1..3, arg0 = gpa, arg1 = size, buf = u64 meta[2] */
	FKI_BUS_OP_SHM_UNREGISTER  = 15, /* handled by xnu.ko: unit = FB1..3 */
	FKI_BUS_OP_TELEM_READ      = 16, /* buf = fki_bus_telemetry, len = sizeof; ret = 0 or -errno */
	FKI_BUS_OP_GPU_TAKE_READY  = 17, /* buf = u32[FKI_BUS_GPU_READY_WORDS], len >= sizeof; copies clients with bytes to read since the last take (bit n = client n) and clears them; ret = 0 or -errno */
	FKI_BUS_OP_DISK_SG         = 18, /* unit = slot or FKI_BUS_NONE, flags = FKI_DISK_SG_*, arg0 = file_off, buf = fki_disk_sg_seg[], len = nr * sizeof; ret = bytes or -errno */
	FKI_BUS_OP_NET_TX_BATCH    = 19, /* arg0 = fki_net_frame_desc[], arg1 = count (1..64), buf = arena, len = arena_bytes; ret = frames sent or -errno */
	FKI_BUS_OP_NET_RX_BATCH    = 20, /* arg0 = fki_net_frame_desc[] out, arg1 = max_frames (1..64), buf = arena, len = arena_bytes; ret = frames received (0 if empty) or -errno */
	FKI_BUS_OP_MEM_POPULATE    = 21, /* arg0 = start_gfn, arg1 = count; ensures [start_gfn, start_gfn + count) are backed; ret = 0 or -errno */
	FKI_BUS_OP_MEM_GROW        = 22, /* arg0 = count, buf = const fki_u64 gfns[], len = count * sizeof(fki_u64); backs up to count GFNs; ret = backed count or -errno */
	FKI_BUS_OP_MEM_SHRINK      = 23, /* arg0 = count, buf = const fki_u64 gfns[], len = count * sizeof(fki_u64); frees pages to Linux; ret = freed count or -errno */
	FKI_BUS_OP_MEM_QUERY       = 24, /* buf = struct fki_pmem_stats out, len >= sizeof; ret = 0 or -errno */
};

struct fki_bus_req {
	fki_u32 op;
	fki_u32 unit;
	fki_u32 flags;
	fki_u32 reserved;
	fki_u64 arg0;
	fki_u64 arg1;
	void *buf;
	fki_u64 len;
	fki_s64 result;
};

long fki_bus_op(struct fki_bus_req *req);
/* Bidirectional console (/dev/xnu-console) char device. */
long fki_console_read(void *buf, unsigned long len);
void fki_console_write(const void *buf, unsigned long len);
void fki_console_reset(void);
#ifdef __cplusplus
}
#endif
#endif

// SPDX-License-Identifier: APSL-2.0
/*
 * Copyright (c) 2026 xnulinux contributors. All rights reserved.
 *
 * @APPLE_OSREFERENCE_LICENSE_HEADER_START@
 * This file contains Original Code and/or Modifications of Original Code as defined in and that are subject to the Apple
 * Public Source License Version 2.0 (the 'License'). You may not use this file except in compliance with the License.
 * @APPLE_OSREFERENCE_LICENSE_HEADER_END@
 */
/*
 * The interface between a hosted XNU (the LINUX64 machine layer) and its host, xnu.ko.
 *
 * xnu.ko calls arm_init with linux64_hook set to its entry point. XNU calls into the host with `blr linux64_hook`:
 * x0 = the call (enum linux64_call), x1 and x2 = its arguments; x0 on return is 0 to go on, non-zero when the host ends
 * the run. Requests are in XNU memory (the host and XNU share the kernel address space); `result` fields are filled by
 * the host: a count, or a negative Linux errno.
 *
 * linux64_dbg[] (enum linux64_counter) is read by the host's monitor thread on another CPU while XNU runs.
 *
 * This header is shared by both sides and includes nothing: it is copied into XNU's tree (osfmk/arm64) when the
 * patches are applied, and xnu.ko includes it from here.
 */
#ifndef _LINUX64_ABI_H_
#define _LINUX64_ABI_H_

#define LINUX64_ABI_VERSION 9

enum linux64_call {
	LINUX64_CALL_KERNEL_TABLES  = 210,	/* boot: a1 = XNU's kernel L1 table; the host installs its kernel-range entries */
	LINUX64_CALL_KMAP           = 211,	/* EL0 host: a1 = struct linux64_map_req: map [va, va+size) -> pa in high window */
	LINUX64_CALL_KUNMAP         = 212,	/* EL0 host: a1 = struct linux64_map_req: unmap [va, va+size) from high window */
	LINUX64_CALL_KFLUSH         = 213,	/* EL0 host: flush high window TLB */
	LINUX64_CALL_KMAP_TXN       = 214,	/* EL0 host: a1 = struct linux64_map_req: high-window overwrite rollback txn */
	LINUX64_CALL_AS_CREATE      = 220,	/* EL0 host: create user address space */
	LINUX64_CALL_AS_DESTROY     = 221,	/* EL0 host: destroy user address space */
	LINUX64_CALL_AS_MAP         = 222,	/* EL0 host: map pages in user address space */
	LINUX64_CALL_AS_UNMAP       = 223,	/* EL0 host: unmap pages in user address space */
	LINUX64_CALL_AS_FLUSH       = 224,	/* EL0 host: flush user address space TLB */
	/* 225 retired (former LINUX64_CALL_UTCB_RUN before ABI v4 handshake) */
	LINUX64_CALL_UTCB_FPU_SYNC  = 226,	/* EL0 host: flush/invalidate user FPU state */
	LINUX64_CALL_UTCB_RESUME    = 227,	/* EL0 host: resume user context with unchanged GP regs after PF */
	LINUX64_CALL_UTCB_SYNC_REGS = 228,	/* EL0 host: read full GP regs after a lazy PF stop */
	LINUX64_CALL_ICACHE_FLUSH   = 229,	/* EL0 host: a1 = va, a2 = size: cross-CPU icache flush */
	LINUX64_CALL_USER_PAC_OP    = 230,	/* EL0 host: a1 = struct linux64_user_pac_req: user JOP key sign/auth */
	LINUX64_CALL_UTCB_RUN       = 231,	/* EL0 host: run user context */
	LINUX64_CALL_X86_USER_RUN   = 232,	/* x86_64 Ring 0 host: a1 = struct linux64_x86_user_req: run Ring 3 user context */
	LINUX64_CALL_IDLE           = 810,	/* a1 = nanoseconds to XNU's next timer (0: one is due), a2 = this CPU's pending-IPI word
					 * (the host does not sleep while it is set); the host runs Linux meanwhile */
	LINUX64_CALL_PREEMPTED      = 811,	/* a host interrupt is pending: let Linux handle it; a1 = 1 from the kernel, 0 from EL0 */
	LINUX64_CALL_WALLCLOCK      = 812,	/* a1 = u64[2]: {seconds, nanoseconds} UTC */
	LINUX64_CALL_NET_SEND       = 816,	/* a1 = struct linux64_buf_req: one Ethernet frame */
	LINUX64_CALL_NET_RECV       = 817,	/* a1 = struct linux64_buf_req: one Ethernet frame, result 0 when none */
	LINUX64_CALL_INPUT_READ     = 818,	/* a1 = struct linux64_buf_req: whole struct linux64_input_event records, 0 when
					 * none wait; -ENODEV: the host has no input source (none will come) */
	LINUX64_CALL_KEYSTORE_RW    = 819,	/* a1 = struct linux64_rw_req on the keystore file */
	LINUX64_CALL_DISK_RW        = 820,	/* a1 = struct linux64_rw_req on the system disk */
	LINUX64_CALL_DISK_SIZE      = 821,	/* a1 = u64 *: the system disk's size in bytes, 0 when there is none */
	LINUX64_CALL_RANDOM         = 822,	/* a1 = buffer, a2 = length: bytes from the host's cryptographic generator */
	LINUX64_CALL_DISK_SYNC      = 823,	/* a1 = i64 *: what was written to the system disk to stable storage; 0 or a
					 * negative errno into *a1 */
	LINUX64_CALL_CHAN           = 824,	/* a1 = struct linux64_chan_req: one of the byte channels to the host's processes */
	LINUX64_CALL_BUS            = 825,	/* a1 = struct linux64_bus_req: unified FKI-Bus operation */
	LINUX64_CALL_HOSTCALL       = 830,	/* a1 = struct linux64_hostcall_req: a message to a Linux service and its reply */
	/* 831..839 retired (converged into LINUX64_CALL_BUS = 825) */
	LINUX64_CALL_CPU_START      = 840,	/* a1 = a CPU's MPIDR, a2 = its cpu_data_t: the host enters linux64_cpu_entry(a2) there */
	LINUX64_CALL_IPI            = 841,	/* a1 = the target CPU's MPIDR: its linux64_ipi_pending slot is set; make it look */
	LINUX64_CALL_DISK_DISCARD   = 842,	/* a1 = byte offset, a2 = byte length: TRIM / punch hole in system disk */
	/* 843..845 retired (converged into LINUX64_CALL_BUS = 825) */
	LINUX64_CALL_HALT           = 992,	/* a1 = 1 restart, 0 halt: the hosted system shut down (halt_all_cpus); the run ends */
	LINUX64_CALL_CONSOLE_READ   = 993,	/* a1 = struct linux64_buf_req: console input bytes, result 0 when none wait */
	LINUX64_CALL_RAMDISK_RW     = 994,	/* a1 = struct linux64_rw_req on the host-file md disk */
	LINUX64_CALL_RAMDISK_SIZE   = 995,	/* a1 = u64 *: the host-file md disk's size, 0 when there is none */
	LINUX64_CALL_CONSOLE_WRITE  = 996,	/* a1 = bytes, a2 = length: /dev/console output */
	LINUX64_CALL_ASSERT         = 997,	/* a1 = struct linux64_assert_info: a failed assert(); non-zero return ends the run */
	LINUX64_CALL_KPRINTF        = 998,	/* a1 = a NUL-terminated line of kprintf/printf output */
	LINUX64_CALL_PANIC          = 999,	/* a1 = the panic message, a2 = the caller; the run ends */
	LINUX64_CALL_USER_ENTER     = 9100,	/* a1 = user pc: the first entry into user space */
};

/* Page mapping protection bits (match FKI_PROT_*). */
#define LINUX64_PROT_READ  (1 << 0)
#define LINUX64_PROT_WRITE (1 << 1)
#define LINUX64_PROT_EXEC  (1 << 2)

/*
 * Pure EL0 host: where the host maps all of the hosted system's DRAM, linearly, for good (the kernel's physical
 * aperture): the start of the kernel's window (VM_MIN_KERNEL_ADDRESS), below the kernel, so that it takes none of the
 * 48 GiB after the kernel's link address, which are the kernel map's. The image and the boot data (up to
 * topOfKernelData, rounded up to 2 MiB) are mapped a second time at the kernel's base, virtBase.
 */
#define LINUX64_EL0_APERTURE_VA 0xffffffe000000000ULL
#define LINUX64_EL0_APERTURE_END 0xfffffff000000000ULL	/* LOW_GLOBAL_BASE_ADDRESS: the aperture ends at or below it */

/* EL0 host capability bits exported to XNU via linux64_el0_caps. */
#define LINUX64_EL0_CAP_EXEC_ONLY (1U << 0)	/* host supports execute-only (--x) user mappings */
#define LINUX64_EL0_CAP_XO_COMPAT (1U << 1)	/* opt-in: relax --x to r-x when host lacks EXEC_ONLY */

/*
 * Hosted x86_64 external host physical address tags (bits 41..42, ppnum_t bits 29..30):
 * XNU's managed DRAM uses guest-relative GPAs [0, linux64_mem_size), which pa_to_pte()
 * offsets by linux64_phys_base. Host physical pages outside XNU's carve-out (Linux SHM/GEM
 * pages mapped by XnuDrm, or host MMIO windows mapped by XnuSmcNub) carry
 * LINUX64_X86_HOST_PA_TAG (plus LINUX64_X86_HOST_PA_UC for uncached MMIO):
 *   - Survives 32-bit ppnum_t (atop_64 / ptoa_64) losslessly for any host PA < 2 TiB.
 *   - Keeps signed ppn_to_pai(pn) positive (0x40000000 .. 0x7fffffff), strictly above
 *     last_managed_page and away from vm_page_guard_addr / vm_page_fictitious_addr.
 *   - Emits the raw host PA in pa_to_pte(), restores the tag(s) in pte_to_pa(), selects
 *     WB vs UC default cache attributes in pmap_get_cache_attributes(), and resolves
 *     WB host DRAM via linux64_host_physmap_base in PHYSMAP_PTOV().
 */
#define LINUX64_X86_HOST_PA_UC    (1ULL << 41)
#define LINUX64_X86_HOST_PA_TAG   (1ULL << 42)
#define LINUX64_X86_HOST_PA_MASK  (LINUX64_X86_HOST_PA_TAG | LINUX64_X86_HOST_PA_UC)
#define LINUX64_X86_HOST_PA_LIMIT LINUX64_X86_HOST_PA_UC
#define LINUX64_X86_HOST_PPN_UC   ((unsigned int)(LINUX64_X86_HOST_PA_UC >> 12))
#define LINUX64_X86_HOST_PPN_TAG  ((unsigned int)(LINUX64_X86_HOST_PA_TAG >> 12))
#define LINUX64_X86_HOST_PPN_MASK (LINUX64_X86_HOST_PPN_TAG | LINUX64_X86_HOST_PPN_UC)

#if defined(__x86_64__)
#define LINUX64_X86_HOST_PA_BITS    41U
#define LINUX64_X86_H2G_L2_SHIFT    10U
#define LINUX64_X86_H2G_L2_ENTRIES  (1U << LINUX64_X86_H2G_L2_SHIFT)
#define LINUX64_X86_H2G_L2_MASK     (LINUX64_X86_H2G_L2_ENTRIES - 1U)
#define LINUX64_X86_H2G_L1_SHIFT    (LINUX64_X86_HOST_PA_BITS - 12U - LINUX64_X86_H2G_L2_SHIFT)
#define LINUX64_X86_H2G_L1_ENTRIES  (1U << LINUX64_X86_H2G_L1_SHIFT)

#if !defined(__linux__) && !defined(ASSEMBLER) && !defined(__ASSEMBLER__)
#ifdef __cplusplus
extern "C" {
#endif
extern unsigned long linux64_phys_base;
extern unsigned long linux64_mem_size;
extern unsigned int *linux64_g2h_pfn;
extern unsigned long linux64_g2h_pages;
extern unsigned int **linux64_h2g_l1;

static inline int
linux64_x86_is_guest_hpa_range(unsigned long long hpa, unsigned long long len)
{
	if (len == 0 || hpa + len < hpa)
		return 1;
	if (linux64_phys_base != 0) {
		return (linux64_mem_size != 0 &&
			hpa < (unsigned long long)linux64_phys_base + (unsigned long long)linux64_mem_size &&
			(unsigned long long)linux64_phys_base < hpa + len) ? 1 : 0;
	}
	if (linux64_h2g_l1 != 0) {
		unsigned long long pfn = hpa >> 12;
		unsigned long long last = (hpa + len - 1ULL) >> 12;

		for (; pfn <= last; pfn++) {
			if (pfn < (1ULL << (LINUX64_X86_HOST_PA_BITS - 12U))) {
				unsigned int *leaf = __atomic_load_n(
				    &linux64_h2g_l1[pfn >> LINUX64_X86_H2G_L2_SHIFT], __ATOMIC_ACQUIRE);

				if (leaf && __atomic_load_n(
				    &leaf[pfn & LINUX64_X86_H2G_L2_MASK], __ATOMIC_RELAXED) != 0)
					return 1;
			}
		}
	}
	return 0;
}
#ifdef __cplusplus
}
#endif
#endif
#endif

/* High-window overwrite transaction ops (LINUX64_CALL_KMAP_TXN, passed in linux64_map_req.prot). */
enum {
	LINUX64_KMAP_TXN_BEGIN   = 0,
	LINUX64_KMAP_TXN_RESTORE = 1,
	LINUX64_KMAP_TXN_END     = 2,
};

/* Kernel/user page mapping request for EL0 hosts (LINUX64_CALL_KMAP/KUNMAP/KMAP_TXN/AS_*). */
struct linux64_map_req {
	__UINT64_TYPE__ as_handle;
	__UINT64_TYPE__ va;
	__UINT64_TYPE__ pa;
	__UINT64_TYPE__ size;
	__UINT64_TYPE__ prot;
	__INT64_TYPE__ result;
};

/* User-context stop reasons (match FKI_STOP_*). */
enum {
	LINUX64_STOP_SYSCALL   = 1,
	LINUX64_STOP_PAGEFAULT = 2,
	LINUX64_STOP_EXCEPTION = 3,
	LINUX64_STOP_INTERRUPT = 4,
};

/* User-context FPU sync request for EL0 hosts (LINUX64_CALL_UTCB_FPU_SYNC). */
#define LINUX64_FPU_FLUSH      (1U << 0)
#define LINUX64_FPU_INVALIDATE (1U << 1)

struct linux64_fpu_sync_req {
	__UINT64_TYPE__ thread_id;
	__UINT64_TYPE__ neon_ptr;	/* &thread->machine.uNeon->ns_64 (520B) */
	__UINT32_TYPE__ flags;
	__INT32_TYPE__ result;
};

/* User-context execution request for EL0 hosts (LINUX64_CALL_UTCB_RUN). */
struct linux64_utcb_req {
	__UINT64_TYPE__ as_handle;
	__UINT64_TYPE__ thread_id;
	__UINT64_TYPE__ disable_jop;
	__UINT64_TYPE__ rop_pid;
	__UINT64_TYPE__ jop_pid;
	__UINT64_TYPE__ x[31];
	__UINT64_TYPE__ sp, pc, pstate, tpidr, tpidrro;
	__UINT64_TYPE__ neon_ptr;	/* &thread->machine.uNeon->ns_64 (520B) */
	__UINT32_TYPE__ fpu_dirty;
	__INT32_TYPE__ stop_kind;
	__UINT64_TYPE__ fault_addr, fault_ip, esr;
	__INT64_TYPE__ result;
};

/* User-context execution request for native x86_64 Ring 0 host (LINUX64_CALL_X86_USER_RUN). */
struct linux64_x86_user_req {
	__UINT64_TYPE__ rax, rbx, rcx, rdx;
	__UINT64_TYPE__ rsi, rdi, rbp, rsp;
	__UINT64_TYPE__ r8, r9, r10, r11;
	__UINT64_TYPE__ r12, r13, r14, r15;
	__UINT64_TYPE__ rip, rflags;
	__UINT64_TYPE__ fsbase, gsbase;
	__UINT64_TYPE__ cr3;
	__UINT64_TYPE__ fx_ptr;		/* optional 16-byte (FXSAVE64) or 64-byte (XSAVE64) aligned save area (0 = skip) */
	__UINT64_TYPE__ xsave_mask;	/* 0 = legacy FXSAVE64/FXRSTOR64; nonzero = XSAVE64/XRSTOR64 mask (e.g. 0x7 for AVX) */
	__INT32_TYPE__ stop_kind;	/* LINUX64_STOP_* */
	__INT32_TYPE__ vector;		/* IDT vector (0..255), 0 for SYSCALL */
	__UINT64_TYPE__ err_code;	/* hardware error code (or 0) */
	__UINT64_TYPE__ cr2;		/* faulting linear address (for PAGEFAULT) */
	__INT64_TYPE__ result;
};

/* User JOP-key PAC sign/auth request for EL0 hosts (LINUX64_CALL_USER_PAC_OP). */
enum {
	LINUX64_PAC_KEY_IA = 0,
	LINUX64_PAC_KEY_DA = 2,
};

struct linux64_user_pac_req {
	__UINT64_TYPE__ value;
	__UINT64_TYPE__ discriminator;
	__UINT64_TYPE__ jop_key;
	__UINT64_TYPE__ result;
	__UINT32_TYPE__ key;		/* LINUX64_PAC_KEY_IA or LINUX64_PAC_KEY_DA */
	__UINT32_TYPE__ is_auth;	/* 0: sign, 1: auth */
	__INT32_TYPE__ err;		/* 0 on success, negative Linux errno on PAC swap failure */
	__UINT32_TYPE__ reserved;
};

/* A buffer: bytes to send or room to receive into. */
struct linux64_buf_req {
	void *buf;
	__UINT64_TYPE__ len;
	__INT64_TYPE__ result;
};

/* Reads or writes of a host file at an offset. */
struct linux64_rw_req {
	__UINT64_TYPE__ write;	/* 0: read into buf, 1: write from buf */
	__UINT64_TYPE__ off;
	__UINT64_TYPE__ len;
	void *buf;
	__INT64_TYPE__ result;
};

/* A host call: request and reply in XNU memory. result: the reply's length or -errno. */
struct linux64_hostcall_req {
	const void *req;
	__UINT64_TYPE__ len;
	void *reply;
	__UINT64_TYPE__ max;
	__INT64_TYPE__ result;
};

/*
 * Byte channels (LINUX64_CALL_CHAN): each a stream of bytes each way between XNU's end and a device of the host's that
 * one process there has open. No op waits: a read or a write moves what is there or fits now (result: the bytes moved,
 * 0 when none), and the host says when to come again with the channel's event (below). Channel 0 is the host's own
 * (what is written to its device is the console's input, LINUX64_CALL_CONSOLE_READ): opening it here is -EBUSY.
 *
 * An end that opens has nothing to read. A write while the host's device is not open is -EPIPE. A stream is the two
 * ends open together and is over when the device closes: a reader has read all of it when a state says
 * LINUX64_CHAN_HUP with `in` 0, writes are -EPIPE from then on, and both stay so, whoever opens the device meanwhile,
 * until XNU's end closes and opens again. The device's next opener has no room to write until then, and XNU's end has
 * none (`out` 0) while a device that was left in a stream by XNU's close has not closed and opened again itself.
 */
#define LINUX64_CHANNELS 16

enum {
	LINUX64_CHAN_OP_OPEN  = 0,	/* XNU's end: 0, -EBUSY when it is open, -ENODEV when the host has no such channel */
	LINUX64_CHAN_OP_CLOSE = 1,
	LINUX64_CHAN_OP_READ  = 2,	/* into buf, at most len bytes */
	LINUX64_CHAN_OP_WRITE = 3,	/* from buf, at most len bytes */
	LINUX64_CHAN_OP_STATE = 4,	/* result: LINUX64_CHAN_* bits; in: the bytes that wait to be read; out: the room to write */
};

#define LINUX64_CHAN_OPEN (1U << 0)	/* the host's device is open */
#define LINUX64_CHAN_HUP  (1U << 1)	/* XNU's end's stream is over: the device, open with it, has closed (it may be open again) */

struct linux64_chan_req {
	__UINT32_TYPE__ chan;
	__UINT32_TYPE__ op;
	void *buf;
	__UINT64_TYPE__ len;
	__UINT64_TYPE__ in, out;
	__INT64_TYPE__ result;
};

/*
 * Host events: what happened on the host's side of something XNU may be waiting on. The host sets their bits in
 * linux64_host_events (an atomic or), together with linux64_ipi_pending of XNU's boot CPU, where that CPU returns from a
 * call into the host; XNU takes them as it takes its CPUs' interrupts (linux64_ipi_take -> linux64_host_events_take).
 *   Bits  0..15: LINUX64_EVENT_CHAN(n) — byte channels
 *   Bits 16..31: LINUX64_EVENT_*       — FKI-Bus / host device wakeups
 */
#define LINUX64_EVENT_CHAN(n)     (1U << (n))
#define LINUX64_EVENT_BIT_BUS     16U
#define LINUX64_EVENT_BIT_INPUT   17U
#define LINUX64_EVENT_BIT_POWER   18U
#define LINUX64_EVENT_BIT_EXTDISK 19U
#define LINUX64_EVENT_BIT_NET     20U
#define LINUX64_EVENT_BIT_DISPLAY 21U
#define LINUX64_EVENT_BIT_AUDIO   22U
#define LINUX64_EVENT_BIT_GPU     23U
#define LINUX64_EVENT_BIT_MEM     24U
#define LINUX64_EVENT_BUS         (1U << LINUX64_EVENT_BIT_BUS)
#define LINUX64_EVENT_INPUT       (1U << LINUX64_EVENT_BIT_INPUT)
#define LINUX64_EVENT_POWER       (1U << LINUX64_EVENT_BIT_POWER)
#define LINUX64_EVENT_EXTDISK     (1U << LINUX64_EVENT_BIT_EXTDISK)
#define LINUX64_EVENT_NET         (1U << LINUX64_EVENT_BIT_NET)
#define LINUX64_EVENT_DISPLAY     (1U << LINUX64_EVENT_BIT_DISPLAY)
#define LINUX64_EVENT_AUDIO       (1U << LINUX64_EVENT_BIT_AUDIO)
#define LINUX64_EVENT_GPU         (1U << LINUX64_EVENT_BIT_GPU)
#define LINUX64_EVENT_MEM         (1U << LINUX64_EVENT_BIT_MEM)
#define LINUX64_EVENT_BUS_MASK    (LINUX64_EVENT_BUS | LINUX64_EVENT_INPUT | LINUX64_EVENT_POWER | \
				   LINUX64_EVENT_EXTDISK | LINUX64_EVENT_NET | LINUX64_EVENT_DISPLAY | \
				   LINUX64_EVENT_AUDIO | LINUX64_EVENT_GPU | LINUX64_EVENT_MEM)

/* Unified SHM slot indices (LINUX64_BUS_OP_SHM_NOTIFY / SHM_REGISTER). */
enum linux64_shm_slot {
	LINUX64_SHM_FB     = 0,
	LINUX64_SHM_FB0    = 0,
	LINUX64_SHM_AUDIO  = 1,
	LINUX64_SHM_CLIP   = 2,
	LINUX64_SHM_FB1    = 3,
	LINUX64_SHM_FB2    = 4,
	LINUX64_SHM_FB3    = 5,
	LINUX64_SHM_CURSOR = 6,
	LINUX64_SHM_SLOTS  = 8,
};
#define LINUX64_MAX_DISPLAYS    4U
#define LINUX64_SHM_FB_UNIT(u)  ((u) == 0U ? (unsigned int)LINUX64_SHM_FB0 : (unsigned int)(LINUX64_SHM_FB1 + ((u) - 1U)))

/* Unified FKI-Bus device types and directory entries (LINUX64_CALL_BUS). */
enum linux64_dev_type {
	LINUX64_DEV_NONE      = 0,
	LINUX64_DEV_DISPLAY   = 1,
	LINUX64_DEV_GPU       = 2,
	LINUX64_DEV_INPUT     = 3,
	LINUX64_DEV_AUDIO     = 4,
	LINUX64_DEV_EXTDISK   = 5,
	LINUX64_DEV_POWER     = 6,
	LINUX64_DEV_HOSTCTL   = 7,
	LINUX64_DEV_CONSOLE   = 8,
	LINUX64_DEV_CLIPBOARD = 9,
};

#define LINUX64_DEV_FLAG_PRESENT  (1U << 0)
#define LINUX64_DEV_FLAG_READONLY (1U << 1)
#define LINUX64_DEV_FLAG_ACTIVE   (1U << 2)
#define LINUX64_BUS_NONE          0xffffffffU
#define LINUX64_BUS_MAX_DEVS      32U
#define LINUX64_EXTDISK_SLOTS     8U
#define LINUX64_BUS_GPU_CLIENTS   1024U

struct linux64_bus_dev {
	__UINT32_TYPE__ type;
	__UINT32_TYPE__ unit;
	__UINT32_TYPE__ flags;
	__UINT32_TYPE__ generation;
	__UINT32_TYPE__ shm_slot;
	__UINT32_TYPE__ chan;
	__UINT64_TYPE__ arg0;
	__UINT64_TYPE__ arg1;
};

struct linux64_bus_power {
	__UINT32_TYPE__ ac_online;
	__UINT32_TYPE__ battery_present;
	__UINT32_TYPE__ charging;
	__UINT32_TYPE__ charged;
	__UINT32_TYPE__ capacity_pct;
	__UINT32_TYPE__ current_mah;
	__UINT32_TYPE__ max_mah;
	__UINT32_TYPE__ voltage_mv;
	__INT32_TYPE__  amperage_ma;
	__UINT32_TYPE__ cycle_count;
	__INT32_TYPE__  time_remaining_min;
	__UINT32_TYPE__ adapter_watts;
	__UINT32_TYPE__ lid_closed;
	__UINT32_TYPE__ generation;
};

struct linux64_bus_backlight {
	__UINT32_TYPE__ present;
	__UINT32_TYPE__ current_val;
	__UINT32_TYPE__ max_val;
	__UINT32_TYPE__ generation;
};

struct linux64_bus_extdisk {
	__UINT64_TYPE__ size;
	__UINT32_TYPE__ present;
	__UINT32_TYPE__ generation;
	__UINT32_TYPE__ readonly;
	__UINT32_TYPE__ reserved;
	char vendor[16];
	char model[32];
};

#define LINUX64_TELEM_VALID_CPU_TEMP (1U << 0)
#define LINUX64_TELEM_VALID_GPU_TEMP (1U << 1)
#define LINUX64_TELEM_VALID_AMB_TEMP (1U << 2)
#define LINUX64_TELEM_VALID_FAN0     (1U << 3)
#define LINUX64_TELEM_VALID_FAN1     (1U << 4)

struct linux64_bus_telemetry {
	__UINT32_TYPE__ valid_mask;
	__INT32_TYPE__  cpu_temp_mc;
	__INT32_TYPE__  gpu_temp_mc;
	__INT32_TYPE__  amb_temp_mc;
	__UINT32_TYPE__ fan_count;
	__UINT32_TYPE__ fan0_rpm;
	__UINT32_TYPE__ fan0_min_rpm;
	__UINT32_TYPE__ fan0_max_rpm;
	__UINT32_TYPE__ fan1_rpm;
	__UINT32_TYPE__ generation;
};

#define LINUX64_DISPLAY_FLAG_BUILTIN (1U << 0)
#define LINUX64_DISPLAY_FLAG_HIDPI   (1U << 1)
#define LINUX64_DISPLAY_FLAG_DMABUF  (1U << 2)

struct linux64_bus_display {
	__UINT32_TYPE__ unit;
	__UINT32_TYPE__ connected;
	__UINT32_TYPE__ width;
	__UINT32_TYPE__ height;
	__UINT32_TYPE__ refresh_hz;
	__UINT32_TYPE__ mm_width;
	__UINT32_TYPE__ mm_height;
	__UINT32_TYPE__ flags;
	__UINT32_TYPE__ generation;
	__UINT32_TYPE__ flip_seq;
};

#define LINUX64_DISK_SG_MAX   64U
#define LINUX64_DISK_SG_WRITE (1U << 0)
#define LINUX64_DISK_SG_KVA   (1U << 1)
#define LINUX64_DISK_SG_FILE  (1U << 2)

struct linux64_disk_sg_seg {
	__UINT64_TYPE__ addr;
	__UINT32_TYPE__ len;
	__UINT32_TYPE__ reserved;
};

#define LINUX64_NET_BATCH_MAX 64U

struct linux64_net_frame_desc {
	__UINT32_TYPE__ offset;
	__UINT32_TYPE__ len;
};

enum linux64_bus_op_code {
	LINUX64_BUS_OP_RESET           = 0,
	LINUX64_BUS_OP_TABLE_READ      = 1,
	LINUX64_BUS_OP_INPUT_READ      = 2,
	LINUX64_BUS_OP_POWER_READ      = 3,
	LINUX64_BUS_OP_BACKLIGHT_GET   = 4,
	LINUX64_BUS_OP_BACKLIGHT_SET   = 5,
	LINUX64_BUS_OP_EXTDISK_STATE   = 6,
	LINUX64_BUS_OP_EXTDISK_RW      = 7,
	LINUX64_BUS_OP_EXTDISK_SYNC    = 8,
	LINUX64_BUS_OP_EXTDISK_EJECT   = 9,
	LINUX64_BUS_OP_EXTDISK_DISCARD = 10,
	LINUX64_BUS_OP_SHM_NOTIFY      = 11,
	LINUX64_BUS_OP_DISPLAY_GET     = 12,
	LINUX64_BUS_OP_DISPLAY_PRESENT = 13,
	LINUX64_BUS_OP_SHM_REGISTER    = 14,
	LINUX64_BUS_OP_SHM_UNREGISTER  = 15,
	LINUX64_BUS_OP_TELEM_READ      = 16,
	LINUX64_BUS_OP_GPU_TAKE_READY  = 17,
	LINUX64_BUS_OP_DISK_SG         = 18,
	LINUX64_BUS_OP_NET_TX_BATCH    = 19,
	LINUX64_BUS_OP_NET_RX_BATCH    = 20,
	LINUX64_BUS_OP_MEM_POPULATE    = 21,
	LINUX64_BUS_OP_MEM_GROW        = 22,
	LINUX64_BUS_OP_MEM_SHRINK      = 23,
	LINUX64_BUS_OP_MEM_QUERY       = 24,
};

#define LINUX64_MEM_FLAG_PAGED     (1ULL << 0)
#define LINUX64_MEM_FLAG_LOW_HOST  (1ULL << 1)

struct linux64_mem_stats {
	__UINT64_TYPE__ max_pages;
	__UINT64_TYPE__ min_pages;
	__UINT64_TYPE__ backed_pages;
	__UINT64_TYPE__ target_pages;
	__UINT64_TYPE__ host_avail_pages;
	__UINT64_TYPE__ host_reserve_pages;
	__UINT64_TYPE__ shrink_pending_pages;
	__UINT64_TYPE__ flags;
};

struct linux64_bus_req {
	__UINT32_TYPE__ op;
	__UINT32_TYPE__ unit;
	__UINT32_TYPE__ flags;
	__UINT32_TYPE__ reserved;
	__UINT64_TYPE__ arg0;
	__UINT64_TYPE__ arg1;
	void *buf;
	__UINT64_TYPE__ len;
	__INT64_TYPE__ result;
};

struct linux64_assert_info {
	const char *file;
	long line;
	const char *expr;
};

/* An input event: Linux evdev's type, code and value. */
struct linux64_input_event {
	unsigned short type;
	unsigned short code;
	int value;
};

/*
 * Per-CPU state shared by XNU and the host lives in arrays indexed by a CPU's slot: affinity 0 and affinity 1 of its
 * MPIDR, four bits each. The host only starts CPUs whose slots differ.
 */
#define LINUX64_CPU_SLOTS 256
#define LINUX64_CPU_SLOT(mpidr) ((unsigned)(((mpidr) & 0xf) | (((mpidr) >> 4) & 0xf0)))

/*
 * The most CPUs the hosted system can have: the size of XNU's per-CPU tables on the virtual board (MAX_CPUS in
 * pexpert's board_config.h, which xnu-patches/0010 sets and osfmk/arm64/machine_routines.c checks against this) and
 * of the host's (xnu.ko gives XNU no more, whatever its cpus parameter asks). A power of two (LINUX64_EL0_CPUS).
 */
#define LINUX64_MAX_CPUS 32

/*
 * linux64_el0_stat[cpu][0][class]: exceptions taken from user space, by class; [cpu][1][class]: counter ticks from
 * taking one until the CPU next enters user space (blocking included). Classes: SVC, data abort, instruction abort,
 * host IRQ, other. By XNU CPU number (cpu_number() & (LINUX64_EL0_CPUS - 1)): one row for each CPU there can be (two
 * CPUs sharing a row would also share its pending start time and class).
 */
#define LINUX64_EL0_CLASSES 5
#define LINUX64_EL0_CPUS LINUX64_MAX_CPUS

enum linux64_counter {
	LINUX64_CTR_IDLE_THREAD  = 0,	/* XNU's idle thread loops */
	LINUX64_CTR_MACHINE_IDLE = 1,	/* machine_idle calls */
	LINUX64_CTR_CPU_IDLE     = 2,	/* cpu_idle calls */
	LINUX64_CTR_HOST_IDLE    = 3,	/* LINUX64_CALL_IDLE calls */
	LINUX64_CTR_SWITCHES     = 4,	/* thread_invoke calls */
	LINUX64_CTR_LAST_CALL    = 6,	/* the last enum linux64_call made */
	LINUX64_CTR_RTCLOCK      = 7,	/* timer interrupts delivered */
	LINUX64_CTR_THREAD       = 9,	/* the thread last switched to */
	LINUX64_CTR_EL0_EXC      = 10,	/* exceptions from user space */
	LINUX64_CTR_EL0_ESR      = 11,	/* the last one's ESR, FAR and PC */
	LINUX64_CTR_EL0_FAR      = 12,
	LINUX64_CTR_EL0_PC       = 13,
	LINUX64_CTR_BAD_ESR      = 14,	/* the ESR of an exception the EL0 vectors could not take */
	LINUX64_CTR_DUMP_REQ     = 15,	/* host to XNU: nonzero asks for a thread dump (linux64_dump_threads) at the next idle */
	LINUX64_NCOUNTERS        = 16,
};

#endif /* _LINUX64_ABI_H_ */

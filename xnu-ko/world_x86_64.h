// SPDX-License-Identifier: APSL-2.0
/* World switch between Linux and the hosted XNU on x86_64 (see world_x86_64.S). */
#pragma once
#include "../fki-ko/fki.h"

struct xnu_world_x86 {
	unsigned long long linux_regs[8];	/*   0: rbx, rbp, r12, r13, r14, r15, rsp, irq_cookie */
	unsigned long long xnu_regs[7];		/*  64: rbx, rbp, r12, r13, r14, r15, rsp */
	unsigned long long linux_cr3;		/* 120 */
	unsigned long long xnu_cr3;		/* 128: active XNU CR3 (0 = share Linux CR3 initially) */
	unsigned long long linux_gsbase;	/* 136 */
	unsigned long long xnu_gsbase;		/* 144: active XNU GSBASE (0 = none yet) */
	unsigned long long linux_fsbase;	/* 152 */
	unsigned long long xnu_fsbase;		/* 160 */
	unsigned long long xnu_stack_top;	/* 168 */
	unsigned long long call_ret;		/* 176: raw %rax returned by fn(arg) */
	unsigned long long xnu_rflags;		/* 184: saved XNU RFLAGS across upcall */
};

_Static_assert(__builtin_offsetof(struct xnu_world_x86, xnu_regs) == 64, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, linux_cr3) == 120, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, xnu_cr3) == 128, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, linux_gsbase) == 136, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, xnu_gsbase) == 144, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, linux_fsbase) == 152, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, xnu_fsbase) == 160, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, call_ret) == 176, "xnu_world_x86 layout");
_Static_assert(__builtin_offsetof(struct xnu_world_x86, xnu_rflags) == 184, "xnu_world_x86 layout");

extern struct xnu_world_x86 xnu_W;
extern struct xnu_world_x86 *xnu_worlds[];

/* Run fn(arg) in the XNU world. Returns 0 if fn returned normally (raw return value in w->call_ret), 1 on hook abort. */
long xnu_world_call(unsigned long fn, unsigned long arg);
/* Run fn(arg0, arg1, arg2) in the XNU world (M1 helper for multi-arg calls such as crc32). */
long xnu_world_call3(unsigned long fn, unsigned long a0, unsigned long a1, unsigned long a2);
/* Upcall entry XNU calls via linux64_hook(stage, a1, a2); transitions to Linux world and calls xnu_hook. */
long xnu_world_upcall(unsigned long stage, unsigned long a1, unsigned long a2);
/* Linux-world upcall handler implemented in xnu_main_x86_64.c. */
long xnu_hook(unsigned long stage, unsigned long a1, unsigned long a2);

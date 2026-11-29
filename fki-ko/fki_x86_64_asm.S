/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>
#include <asm/unwind_hints.h>

/*
 * void fki_run_on_stack(void (*fn)(void *), void *arg, void *top)
 * Switch %rsp to a Linux-owned stack before invoking Linux C code.
 * %rdi = fn, %rsi = arg, %rdx = top.
 */
SYM_FUNC_START(fki_run_on_stack)
	pushq	%rbp
	movq	%rsp, %rbp
	movq	%rdx, %rsp
	andq	$-16, %rsp
	call	fki_stack_call
	movq	%rbp, %rsp
	popq	%rbp
	RET
SYM_FUNC_END(fki_run_on_stack)

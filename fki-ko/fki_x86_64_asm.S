/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>
#include <asm/unwind_hints.h>
#include <asm/nospec-branch.h>

/* Must match struct fki_x86_user_ctx in fki_x86_64.c (verified by BUILD_BUG_ON). */
#define CTX_SELF		0xe00
#define CTX_HOST_RSP		0xe08
#define CTX_REGS_PTR		0xe10
#define CTX_STOP_PTR		0xe18
#define CTX_LINUX_CR3		0xe20
#define CTX_LINUX_GSBASE	0xe28
#define CTX_LINUX_FSBASE	0xe30
#define CTX_LINUX_KGSBASE	0xe38
#define CTX_LINUX_LSTAR		0xe40
#define CTX_LINUX_SP0		0xe48
#define CTX_LINUX_IDT_TABLE	0xe50
#define CTX_SP0_PTR		0xe58
#define CTX_TMP_USER_RSP	0xe60
#define CTX_TMP_RAX		0xe68
#define CTX_TMP_RDI		0xe70
#define CTX_TMP_RCX		0xe78
#define CTX_TMP_RDX		0xe80
#define CTX_LINUX_IDTR		0xe88
#define CTX_USER_IDTR		0xe98
#define CTX_USER_CS		0xea8
#define CTX_USER_DS		0xeb0
#define CTX_KERN_CS		0xeb8
#define CTX_KERN_DS		0xec0
#define CTX_USER_ENV_ARMED	0xec8
#define CTX_XSAVEOPT_EN		0xed0

/* Must match struct fki_x86_user_regs in fki.h. */
#define REGS_RAX		0x00
#define REGS_RBX		0x08
#define REGS_RCX		0x10
#define REGS_RDX		0x18
#define REGS_RSI		0x20
#define REGS_RDI		0x28
#define REGS_RBP		0x30
#define REGS_RSP		0x38
#define REGS_R8			0x40
#define REGS_R9			0x48
#define REGS_R10		0x50
#define REGS_R11		0x58
#define REGS_R12		0x60
#define REGS_R13		0x68
#define REGS_R14		0x70
#define REGS_R15		0x78
#define REGS_RIP		0x80
#define REGS_RFLAGS		0x88
#define REGS_FSBASE		0x90
#define REGS_GSBASE		0x98
#define REGS_CR3		0xa0
#define REGS_FX_PTR		0xa8
#define REGS_XSAVE_MASK		0xb0

/* Must match struct fki_x86_user_stop in fki.h. */
#define STOP_KIND		0x00
#define STOP_VECTOR		0x04
#define STOP_ERR		0x08
#define STOP_CR2		0x10

#define FKI_STOP_SYSCALL_V	1
#define FKI_STOP_PAGEFAULT_V	2
#define FKI_STOP_EXCEPTION_V	3
#define FKI_STOP_INTERRUPT_V	4

#define MSR_LSTAR_NUM		0xc0000082
#define MSR_KGSBASE_NUM		0xc0000102
#define MSR_IA32_S_CET_NUM	0x000006a2
#define CET_ENDBR_EN_BIT	4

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

/*
 * int fki_x86_user_enter(struct fki_x86_user_ctx *ctx)
 *
 * Temporarily swaps IDTR, MSR_LSTAR, MSR_IA32_KERNEL_GS_BASE, TSS.sp0, CR3,
 * FSBASE, and GSBASE to run native x86_64 Ring 3 code with zero hypervisor.
 * Returns 0 on any Ring 3 SYSCALL, exception, or external IRQ after fully
 * restoring Linux state (and forwarding external IRQs >= 32 to Linux's IDT
 * so hardware interrupts and LAPIC EOIs are never dropped).
 */
SYM_CODE_START(fki_x86_user_enter)
	UNWIND_HINT_FUNC
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	subq	$8, %rsp			/* align host_rsp to 16 bytes */

	movq	%rsp, CTX_HOST_RSP(%rdi)
	movq	%rdi, %r12			/* %r12 = ctx */
	movq	CTX_REGS_PTR(%r12), %r13	/* %r13 = regs */

	/* Switch CR3 to the user task's pmap before xrstor64 so XNU PHYSMAP
	 * (PML4[258..271], mirrored into every user pmap) is directly accessible. */
	movq	REGS_CR3(%r13), %rax
	movq	%rax, %cr3

	/* Restore optional user XSAVE64 (x87/SSE/AVX/AVX-512) or FXSAVE64 state before entering Ring 3. */
	movq	REGS_FX_PTR(%r13), %rcx
	testq	%rcx, %rcx
	jz	.Lno_fxrstor
	movq	REGS_XSAVE_MASK(%r13), %rax
	testq	%rax, %rax
	jz	.Ldo_fxrstor
	movq	%rax, %rdx
	shrq	$32, %rdx
	xrstor64 (%rcx)
	jmp	.Lno_fxrstor
.Ldo_fxrstor:
	fxrstor64 (%rcx)
.Lno_fxrstor:

	cmpq	$0, CTX_USER_ENV_ARMED(%r12)
	jnz	.Lenv_armed

	/* Point TSS.sp0 to &ctx->self (16-byte aligned top of ctx->trap_stack). */
	leaq	CTX_SELF(%r12), %rax
	movq	CTX_SP0_PTR(%r12), %rcx
	movq	%rax, (%rcx)

	/* Point MSR_LSTAR to our Ring 3 SYSCALL landing stub. */
	leaq	fki_x86_user_syscall_entry(%rip), %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_LSTAR_NUM, %ecx
	wrmsr

	/* Point MSR_IA32_KERNEL_GS_BASE to ctx so swapgs on SYSCALL finds ctx. */
	movq	%r12, %rax
	movq	%r12, %rdx
	shrq	$32, %rdx
	movl	$MSR_KGSBASE_NUM, %ecx
	wrmsr

	movq	$1, CTX_USER_ENV_ARMED(%r12)
.Lenv_armed:

	/* Install our temporary 256-entry Ring 3 IDT. */
	lidt	CTX_USER_IDTR(%r12)

	/* Load user TLS bases (macOS x86_64 uses GSBASE for pthread TSD; skip wrfsbase when unchanged). */
	movq	REGS_FSBASE(%r13), %rax
	cmpq	CTX_LINUX_FSBASE(%r12), %rax
	je	.Lskip_user_fsbase
	wrfsbase %rax
.Lskip_user_fsbase:
	movq	REGS_GSBASE(%r13), %rax
	wrgsbase %rax

	/* Fast sysretq path for clean canonical Ring 3 syscall returns. */
	cmpl	$0, fki_x86_sysret_active(%rip)
	jz	.Luse_iretq
	movq	REGS_RIP(%r13), %rax
	cmpq	REGS_RCX(%r13), %rax
	jne	.Luse_iretq
	movabsq	$0x00007ffffffff000, %rdx
	cmpq	%rdx, %rax
	jae	.Luse_iretq
	movq	REGS_RFLAGS(%r13), %rax
	cmpq	REGS_R11(%r13), %rax
	jne	.Luse_iretq
	testl	$0x10100, %eax			/* TF | RF must be clear */
	jnz	.Luse_iretq
	cmpq	$0x33, CTX_USER_CS(%r12)
	jne	.Luse_iretq
	cmpq	$0x2b, CTX_USER_DS(%r12)
	jne	.Luse_iretq

	UNWIND_HINT_UNDEFINED
	movq	REGS_RAX(%r13), %rax
	movq	REGS_RBX(%r13), %rbx
	movq	REGS_RCX(%r13), %rcx
	movq	REGS_RDX(%r13), %rdx
	movq	REGS_RSI(%r13), %rsi
	movq	REGS_RDI(%r13), %rdi
	movq	REGS_RBP(%r13), %rbp
	movq	REGS_R8(%r13),  %r8
	movq	REGS_R9(%r13),  %r9
	movq	REGS_R10(%r13), %r10
	movq	REGS_R11(%r13), %r11
	movq	REGS_R12(%r13), %r12
	movq	REGS_R14(%r13), %r14
	movq	REGS_R15(%r13), %r15
	movq	REGS_RSP(%r13), %rsp
	movq	REGS_R13(%r13), %r13
	sysretq

.Luse_iretq:
	/* Build iretq frame on ctx->trap_stack (below CTX_SELF). */
	UNWIND_HINT_UNDEFINED
	leaq	CTX_SELF(%r12), %rsp
	pushq	CTX_USER_DS(%r12)		/* SS = __USER_DS */
	pushq	REGS_RSP(%r13)			/* user RSP */
	pushq	REGS_RFLAGS(%r13)		/* sanitized RFLAGS (IF=1, IOPL=0, NT=0) */
	pushq	CTX_USER_CS(%r12)		/* CS = __USER_CS */
	pushq	REGS_RIP(%r13)			/* user RIP */

	/* Restore all 16 user GPRs (load %r13 last). */
	movq	REGS_RAX(%r13), %rax
	movq	REGS_RBX(%r13), %rbx
	movq	REGS_RCX(%r13), %rcx
	movq	REGS_RDX(%r13), %rdx
	movq	REGS_RSI(%r13), %rsi
	movq	REGS_RDI(%r13), %rdi
	movq	REGS_RBP(%r13), %rbp
	movq	REGS_R8(%r13),  %r8
	movq	REGS_R9(%r13),  %r9
	movq	REGS_R10(%r13), %r10
	movq	REGS_R11(%r13), %r11
	movq	REGS_R12(%r13), %r12
	movq	REGS_R14(%r13), %r14
	movq	REGS_R15(%r13), %r15
	movq	REGS_R13(%r13), %r13
	iretq
SYM_CODE_END(fki_x86_user_enter)

/*
 * Temporary MSR_LSTAR target while executing Ring 3 user code.
 * Hardware sets %rcx = next user RIP, %r11 = user RFLAGS, clears IF/DF/TF/AC,
 * and leaves %rsp at the user stack pointer.
 */
SYM_CODE_START_LOCAL(fki_x86_user_syscall_entry)
	UNWIND_HINT_ENTRY
	ANNOTATE_NOENDBR
	swapgs					/* %gs now points to ctx */
	movq	%rsp, %gs:CTX_TMP_USER_RSP
	movq	%rax, %gs:CTX_TMP_RAX
	movq	%rdi, %gs:CTX_TMP_RDI
	movq	%rcx, %gs:CTX_TMP_RCX
	movq	%rdx, %gs:CTX_TMP_RDX

	movq	%gs:CTX_REGS_PTR, %rdi
	movq	%gs:CTX_TMP_RAX, %rax
	movq	%rax, REGS_RAX(%rdi)
	movq	%rbx, REGS_RBX(%rdi)
	movq	%gs:CTX_TMP_RCX, %rax
	movq	%rax, REGS_RCX(%rdi)
	movq	%rax, REGS_RIP(%rdi)
	movq	%gs:CTX_TMP_RDX, %rax
	movq	%rax, REGS_RDX(%rdi)
	movq	%rsi, REGS_RSI(%rdi)
	movq	%gs:CTX_TMP_RDI, %rax
	movq	%rax, REGS_RDI(%rdi)
	movq	%rbp, REGS_RBP(%rdi)
	movq	%gs:CTX_TMP_USER_RSP, %rax
	movq	%rax, REGS_RSP(%rdi)
	movq	%r8,  REGS_R8(%rdi)
	movq	%r9,  REGS_R9(%rdi)
	movq	%r10, REGS_R10(%rdi)
	movq	%r11, REGS_R11(%rdi)
	movq	%r11, REGS_RFLAGS(%rdi)
	movq	%r12, REGS_R12(%rdi)
	movq	%r13, REGS_R13(%rdi)
	movq	%r14, REGS_R14(%rdi)
	movq	%r15, REGS_R15(%rdi)

	movq	%gs:CTX_SELF, %r12
	movq	%gs:CTX_STOP_PTR, %rsi

	/* Capture live user FSBASE and GSBASE (leaving KERNEL_GS_BASE == ctx). */
	rdfsbase %rax
	movq	%rax, REGS_FSBASE(%rdi)
	swapgs
	rdgsbase %rax
	movq	%rax, REGS_GSBASE(%rdi)

	/* Save optional user XSAVE64 (prefer XSAVEOPT64) or FXSAVE64 state before restoring Linux. */
	movq	REGS_FX_PTR(%rdi), %rcx
	testq	%rcx, %rcx
	jz	.Lsc_no_fxsave
	movq	REGS_XSAVE_MASK(%rdi), %rax
	testq	%rax, %rax
	jz	.Lsc_do_fxsave
	movq	%rax, %rdx
	shrq	$32, %rdx
	cmpq	$0, CTX_XSAVEOPT_EN(%r12)
	jz	.Lsc_do_xsave
	xsaveopt64 (%rcx)
	jmp	.Lsc_no_fxsave
.Lsc_do_xsave:
	xsave64 (%rcx)
	jmp	.Lsc_no_fxsave
.Lsc_do_fxsave:
	fxsave64 (%rcx)
.Lsc_no_fxsave:

	movl	$FKI_STOP_SYSCALL_V, STOP_KIND(%rsi)
	movl	$0, STOP_VECTOR(%rsi)
	movq	$0, STOP_ERR(%rsi)
	movq	$0, STOP_CR2(%rsi)

	xorl	%r14d, %r14d			/* vector = 0 (not an external IRQ) */
	movq	CTX_HOST_RSP(%r12), %rsp
	jmp	.Lrestore_linux
SYM_CODE_END(fki_x86_user_syscall_entry)

/*
 * Common IDT entry for all 256 vectors from Ring 3.
 * Hardware switched %rsp to TSS.sp0 (= &ctx->self) and pushed SS/RSP/RFLAGS/CS/RIP
 * (+ optional ERR); the per-vector stub pushed dummy 0 (if no ERR) and vector.
 * Stack on entry:
 *   0(%rsp) = vector, 8(%rsp) = err_code, 16(%rsp) = rip, 24(%rsp) = cs,
 *   32(%rsp) = rflags, 40(%rsp) = user_rsp, 48(%rsp) = ss, 56(%rsp) = ctx
 */
SYM_CODE_START_LOCAL(fki_x86_user_trap_common)
	UNWIND_HINT_ENTRY
	ANNOTATE_NOENDBR
	cld
	pushq	%rax				/* +8 */
	pushq	%rdi				/* +16 */

	movq	72(%rsp), %rdi			/* %rdi = ctx */
	movq	CTX_REGS_PTR(%rdi), %rax	/* %rax = regs */

	movq	%rbx, REGS_RBX(%rax)
	movq	%rcx, REGS_RCX(%rax)
	movq	%rdx, REGS_RDX(%rax)
	movq	%rsi, REGS_RSI(%rax)
	movq	%rbp, REGS_RBP(%rax)
	movq	%r8,  REGS_R8(%rax)
	movq	%r9,  REGS_R9(%rax)
	movq	%r10, REGS_R10(%rax)
	movq	%r11, REGS_R11(%rax)
	movq	%r12, REGS_R12(%rax)
	movq	%r13, REGS_R13(%rax)
	movq	%r14, REGS_R14(%rax)
	movq	%r15, REGS_R15(%rax)

	movq	0(%rsp), %rcx			/* saved user %rdi */
	movq	%rcx, REGS_RDI(%rax)
	movq	8(%rsp), %rcx			/* saved user %rax */
	movq	%rcx, REGS_RAX(%rax)
	movq	32(%rsp), %rcx			/* user RIP */
	movq	%rcx, REGS_RIP(%rax)
	movq	48(%rsp), %rcx			/* user RFLAGS */
	movq	%rcx, REGS_RFLAGS(%rax)
	movq	56(%rsp), %rcx			/* user RSP */
	movq	%rcx, REGS_RSP(%rax)

	/* Capture live user FSBASE and GSBASE (no swapgs occurred on IDT trap). */
	rdfsbase %rcx
	movq	%rcx, REGS_FSBASE(%rax)
	rdgsbase %rcx
	movq	%rcx, REGS_GSBASE(%rax)

	/* Save optional user XSAVE64 (prefer XSAVEOPT64) or FXSAVE64 state before restoring Linux / forwarding IRQ. */
	movq	REGS_FX_PTR(%rax), %rcx
	testq	%rcx, %rcx
	jz	.Ltrap_no_fxsave
	movq	REGS_XSAVE_MASK(%rax), %rax
	testq	%rax, %rax
	jz	.Ltrap_do_fxsave
	movq	%rax, %rdx
	shrq	$32, %rdx
	cmpq	$0, CTX_XSAVEOPT_EN(%rdi)
	jz	.Ltrap_do_xsave
	xsaveopt64 (%rcx)
	jmp	.Ltrap_no_fxsave
.Ltrap_do_xsave:
	xsave64 (%rcx)
	jmp	.Ltrap_no_fxsave
.Ltrap_do_fxsave:
	fxsave64 (%rcx)
.Ltrap_no_fxsave:

	movq	%rdi, %r12			/* %r12 = ctx */
	movq	%cr2, %r13			/* %r13 = CR2 */
	movq	16(%rsp), %r14			/* %r14 = vector */
	movq	24(%rsp), %r15			/* %r15 = err_code */

	movq	CTX_STOP_PTR(%r12), %rsi
	movl	%r14d, STOP_VECTOR(%rsi)
	movq	%r15, STOP_ERR(%rsi)
	movq	%r13, STOP_CR2(%rsi)
	cmpl	$14, %r14d
	jne	.Ltrap_not_pf
	movl	$FKI_STOP_PAGEFAULT_V, STOP_KIND(%rsi)
	jmp	.Ltrap_kind_done
.Ltrap_not_pf:
	cmpl	$2, %r14d
	je	.Ltrap_is_irq
	cmpl	$32, %r14d
	jae	.Ltrap_is_irq
	movl	$FKI_STOP_EXCEPTION_V, STOP_KIND(%rsi)
	jmp	.Ltrap_kind_done
.Ltrap_is_irq:
	movl	$FKI_STOP_INTERRUPT_V, STOP_KIND(%rsi)
.Ltrap_kind_done:
	movq	CTX_HOST_RSP(%r12), %rsp

.Lrestore_linux:
	/* Always restore Linux's CR3, IDTR, FSBASE, and GSBASE. */
	movq	CTX_LINUX_CR3(%r12), %rax
	movq	%rax, %cr3

	lidt	CTX_LINUX_IDTR(%r12)

	rdfsbase %rdx
	movq	CTX_LINUX_FSBASE(%r12), %rax
	cmpq	%rdx, %rax
	je	.Lskip_linux_fsbase
	wrfsbase %rax
.Lskip_linux_fsbase:
	movq	CTX_LINUX_GSBASE(%r12), %rax
	wrgsbase %rax

	/* Keep TSS.sp0 / MSR_LSTAR / MSR_KERNEL_GS_BASE armed across syscalls and
	 * traps (vector < 32, except NMI vector 2); disarm them and re-enable Kernel
	 * IBT when forwarding NMI or an external hardware IRQ (vector >= 32) to Linux. */
	cmpl	$2, %r14d
	je	.Lforward_linux_vec
	cmpl	$32, %r14d
	jb	.Ldone_return
.Lforward_linux_vec:

	movq	CTX_SP0_PTR(%r12), %rax
	movq	CTX_LINUX_SP0(%r12), %rcx
	movq	%rcx, (%rax)

	movq	CTX_LINUX_LSTAR(%r12), %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_LSTAR_NUM, %ecx
	wrmsr

	movq	CTX_LINUX_KGSBASE(%r12), %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_KGSBASE_NUM, %ecx
	wrmsr

	movq	$0, CTX_USER_ENV_ARMED(%r12)

	cmpl	$0, fki_x86_ibt_active(%rip)
	jz	.Lirq_ibt_done
	movq	fki_x86_linux_s_cet(%rip), %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_IA32_S_CET_NUM, %ecx
	wrmsr
.Lirq_ibt_done:

	movq	CTX_LINUX_IDT_TABLE(%r12), %rcx
	movq	%r14, %rdx
	shlq	$4, %rdx
	addq	%rdx, %rcx
	movzwq	0(%rcx), %rax			/* offset_low [15:0] */
	movzwq	6(%rcx), %rdx			/* offset_middle [31:16] */
	shlq	$16, %rdx
	orq	%rdx, %rax
	movl	8(%rcx), %edx			/* offset_high [63:32] */
	shlq	$32, %rdx
	orq	%rdx, %rax			/* %rax = Linux IDT handler VA */

	/* Outer Ring 0 return frame: Linux's IDT handler iretqs right back to .Ldone_return. */
	movq	%rsp, %rcx
	pushq	CTX_KERN_DS(%r12)		/* SS = __KERNEL_DS */
	pushq	%rcx				/* RSP = host_rsp */
	pushq	$0x2				/* RFLAGS (IF=0, DF=0, AC=0) */
	pushq	CTX_KERN_CS(%r12)		/* CS = __KERNEL_CS */
	leaq	.Ldone_return(%rip), %rdx
	pushq	%rdx				/* RIP = .Ldone_return */
	/* Inner iretq frame targeting Linux's IDT handler VA (%rax): avoids an
	 * indirect jmp *%rax into a non-ENDBR IDT entry when Kernel IBT is active. */
	movq	%rsp, %rcx
	pushq	CTX_KERN_DS(%r12)		/* SS = __KERNEL_DS */
	pushq	%rcx				/* RSP -> outer frame */
	pushq	$0x2				/* RFLAGS (IF=0, DF=0, AC=0) */
	pushq	CTX_KERN_CS(%r12)		/* CS = __KERNEL_CS */
	pushq	%rax				/* RIP = Linux IDT handler VA */
	iretq

.Ldone_return:
	cmpl	$2, %r14d
	jne	.Lnot_user_nmi
	movq	%rsp, %rcx
	pushq	CTX_KERN_DS(%r12)
	pushq	%rcx
	pushq	$0x2
	pushq	CTX_KERN_CS(%r12)
	leaq	.Lrearm_xnu_ibt(%rip), %rax
	pushq	%rax
	iretq
.Lnot_user_nmi:
	cmpl	$32, %r14d
	jb	.Ldone_pop
.Lrearm_xnu_ibt:
	cmpl	$0, fki_x86_ibt_active(%rip)
	jz	.Ldone_pop
	movq	fki_x86_linux_s_cet(%rip), %rax
	andq	$~CET_ENDBR_EN_BIT, %rax
	movq	%rax, %rdx
	shrq	$32, %rdx
	movl	$MSR_IA32_S_CET_NUM, %ecx
	wrmsr

.Ldone_pop:
	addq	$8, %rsp			/* undo 16-byte stack alignment pad */
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	xorl	%eax, %eax
	RET
SYM_CODE_END(fki_x86_user_trap_common)

/*
 * 256 fixed-stride (16-byte) IDT entry stubs for vectors 0..255.
 * Hardware pushes an error code on vectors 8, 10, 11, 12, 13, 14, 17, 21, 29, 30.
 */
	.balign 16
SYM_CODE_START(fki_x86_idt_stubs)
	ANNOTATE_NOENDBR
	.set vec, 0
	.rept 256
	.balign 16
	UNWIND_HINT_ENTRY
	.if vec == 8 || vec == 10 || vec == 11 || vec == 12 || vec == 13 || vec == 14 || vec == 17 || vec == 21 || vec == 29 || vec == 30
		pushq	$vec
		jmp	fki_x86_user_trap_common
	.else
		pushq	$0
		pushq	$vec
		jmp	fki_x86_user_trap_common
	.endif
	.set vec, vec + 1
	.endr
SYM_CODE_END(fki_x86_idt_stubs)

/*
 * Fast, register-preserving IDTR switch used by xnu.ko world_x86_64.S on
 * TO_XNU_STATE / TO_LINUX_STATE when Ring 0 #PF/#GP trap hooks are armed.
 * Kernel IBT (MSR_IA32_S_CET.ENDBR_EN) is toggled once at fki_enter / fki_leave
 * and fki_arch_linux_runs boundaries instead of on every upcall.
 */
SYM_FUNC_START(fki_x86_kern_idt_load)
	cmpl	$0, fki_x86_kern_idt_armed(%rip)
	jz	1f
	lidt	fki_x86_kern_idtr(%rip)
1:
	RET
SYM_FUNC_END(fki_x86_kern_idt_load)

SYM_FUNC_START(fki_x86_linux_idt_load)
	cmpl	$0, fki_x86_kern_idt_armed(%rip)
	jz	1f
	lidt	fki_x86_linux_idtr(%rip)
1:
	RET
SYM_FUNC_END(fki_x86_linux_idt_load)

/*
 * XNU Ring 0 #PF (vector 14) handler.
 * Hardware pushed SS/RSP/RFLAGS/CS/RIP/ERR on XNU's kernel stack with XNU's
 * CR3 and GSBASE live and IF=0. Saves all caller-saved registers + %rbp,
 * calls fki_x86_kern_pf_cb(cr2, err_code, &rip), restores registers, and iretqs.
 */
SYM_CODE_START(fki_x86_kern_pf_entry)
	UNWIND_HINT_ENTRY
	ANNOTATE_NOENDBR
	cld
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%rbp
	movq	%rsp, %rbp
	andq	$-16, %rsp

	movq	%cr2, %rdi
	movq	80(%rbp), %rsi			/* err_code */
	leaq	88(%rbp), %rdx			/* &rip */
	movq	fki_x86_kern_pf_cb(%rip), %rax
	ANNOTATE_RETPOLINE_SAFE
	call	*%rax

	movq	%rbp, %rsp
	popq	%rbp
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rax
	addq	$8, %rsp			/* drop hardware error code */
	iretq
SYM_CODE_END(fki_x86_kern_pf_entry)

/*
 * XNU Ring 0 #GP (vector 13) handler.
 * Calls fki_x86_kern_gp_cb(err_code, &rip), restores registers, and iretqs.
 */
SYM_CODE_START(fki_x86_kern_gp_entry)
	UNWIND_HINT_ENTRY
	ANNOTATE_NOENDBR
	cld
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%rbp
	movq	%rsp, %rbp
	andq	$-16, %rsp

	movq	80(%rbp), %rdi			/* err_code */
	leaq	88(%rbp), %rsi			/* &rip */
	movq	fki_x86_kern_gp_cb(%rip), %rax
	ANNOTATE_RETPOLINE_SAFE
	call	*%rax

	movq	%rbp, %rsp
	popq	%rbp
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rax
	addq	$8, %rsp			/* drop hardware error code */
	iretq
SYM_CODE_END(fki_x86_kern_gp_entry)

/*
 * XNU Ring 0 NMI (vector 2) handler.
 * Acknowledge NMI latching directly via iretq without invoking Linux IDT handlers
 * while XNU's CR3 and GSBASE are live.
 */
SYM_CODE_START(fki_x86_kern_nmi_entry)
	UNWIND_HINT_ENTRY
	ANNOTATE_NOENDBR
	iretq
SYM_CODE_END(fki_x86_kern_nmi_entry)

/*
 * Catch-all XNU Ring 0 trap handler for all vectors other than 13 (#GP) and 14 (#PF).
 * Prevents any unexpected Ring 0 exception/IRQ from falling into Linux's IDT while
 * XNU's GSBASE/CR3 are live; packs (vector << 32) | err_code into arg0 of kern_gp_cb.
 */
SYM_CODE_START_LOCAL(fki_x86_kern_other_common)
	UNWIND_HINT_ENTRY
	ANNOTATE_NOENDBR
	cld
	pushq	%rax
	pushq	%rcx
	pushq	%rdx
	pushq	%rsi
	pushq	%rdi
	pushq	%r8
	pushq	%r9
	pushq	%r10
	pushq	%r11
	pushq	%rbp
	movq	%rsp, %rbp
	andq	$-16, %rsp

	/* Stack at %rbp: 0=%rbp, 8..72=regs, 80=vec, 88=err_code, 96=rip */
	movq	80(%rbp), %rdi
	shlq	$32, %rdi
	movl	88(%rbp), %eax
	orq	%rax, %rdi			/* (vec << 32) | err_code */
	leaq	96(%rbp), %rsi			/* &rip */
	movq	fki_x86_kern_gp_cb(%rip), %rax
	ANNOTATE_RETPOLINE_SAFE
	call	*%rax

	movq	%rbp, %rsp
	popq	%rbp
	popq	%r11
	popq	%r10
	popq	%r9
	popq	%r8
	popq	%rdi
	popq	%rsi
	popq	%rdx
	popq	%rcx
	popq	%rax
	addq	$16, %rsp			/* drop vec + err_code */
	iretq
SYM_CODE_END(fki_x86_kern_other_common)

	.balign 16
SYM_CODE_START(fki_x86_kern_other_stubs)
	ANNOTATE_NOENDBR
	.set kvec, 0
	.rept 256
	.balign 16
	UNWIND_HINT_ENTRY
	.if kvec == 8 || kvec == 10 || kvec == 11 || kvec == 12 || kvec == 13 || kvec == 14 || kvec == 17 || kvec == 21 || kvec == 29 || kvec == 30
		pushq	$kvec
		jmp	fki_x86_kern_other_common
	.else
		pushq	$0
		pushq	$kvec
		jmp	fki_x86_kern_other_common
	.endif
	.set kvec, kvec + 1
	.endr
SYM_CODE_END(fki_x86_kern_other_stubs)

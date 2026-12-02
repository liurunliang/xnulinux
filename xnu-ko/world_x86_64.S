// SPDX-License-Identifier: APSL-2.0
/*
 * x86_64 world switch between Linux and hosted XNU (Ring 0).
 * See world_x86_64.h for struct xnu_world_x86 offsets.
 *
 * Per-CPU save area lookup uses RDTSCP (IA32_TSC_AUX & 0xff = Linux logical CPU id),
 * which works regardless of whether Linux's or XNU's GSBASE is currently loaded.
 * Clobbers %rax, %rcx, %rdx.
 */
.macro W reg
	rdtscp
	andl	$0xff, %ecx
	leaq	xnu_worlds(%rip), \reg
	movq	(\reg, %rcx, 8), \reg
.endm

/*
 * Switch CR3 / GSBASE / FSBASE from Linux to XNU. %r11 = &world; clobbers %rax, %rcx, %rdx.
 * Hardware IF remains 0 (masked) while in XNU kernel mode.
 * When XNU runs with a disjoint user PCID (>= 16), set CR3_NOFLUSH (bit 63) so
 * re-entering XNU preserves its TLB entries.
 */
.macro TO_XNU_STATE
	movq	%cr3, %rax
	movq	%rax, 120(%r11)		/* linux_cr3 */
	rdgsbase %rcx
	movq	%rcx, 136(%r11)		/* linux_gsbase */
	rdfsbase %rcx
	movq	%rcx, 152(%r11)		/* linux_fsbase */

	movq	128(%r11), %rcx		/* xnu_cr3 */
	testq	%rcx, %rcx
	jz	101f
	cmpq	%rax, %rcx
	je	101f
	movl	%ecx, %edx
	andl	$0xfff, %edx
	cmpl	$16, %edx
	jb	100f
	btsq	$63, %rcx		/* XNU user PCID (>= 16): CR3_NOFLUSH */
100:
	movq	%rcx, %cr3
101:
	movq	144(%r11), %rax		/* xnu_gsbase */
	testq	%rax, %rax
	jz	102f
	wrgsbase %rax
102:
	movq	160(%r11), %rax		/* xnu_fsbase */
	testq	%rax, %rax
	jz	103f
	wrfsbase %rax
103:
	call	fki_x86_kern_idt_load
.endm

/*
 * Switch CR3 / GSBASE / FSBASE from XNU back to Linux. %r11 = &world; clobbers %rax, %rcx, %rdx.
 * Always captures the live XNU CR3/GSBASE/FSBASE (even if XNU switched them itself via
 * set_cr3_raw or wrgsbase) and restores Linux's exact state.
 * Linux dynamic kernel ASIDs (1..6) are disjoint from XNU PCIDs (0, 16..2047), so set
 * CR3_NOFLUSH (bit 63) when restoring a Linux dynamic kernel PCID to preserve Linux's TLB.
 */
.macro TO_LINUX_STATE
	pushfq
	popq	%rax
	movq	%rax, 184(%r11)		/* xnu_rflags */
	cli

	movq	%cr3, %rax
	movq	%rax, 128(%r11)		/* save live xnu_cr3 */
	movq	120(%r11), %rcx		/* linux_cr3 */
	cmpq	%rax, %rcx
	je	201f
	movl	%ecx, %edx
	andl	$0xfff, %edx
	jz	200f
	cmpl	$7, %edx
	jae	200f
	btsq	$63, %rcx		/* Linux kernel PCID (1..6): CR3_NOFLUSH */
200:
	movq	%rcx, %cr3
201:
	rdgsbase %rax
	movq	%rax, 144(%r11)		/* save live xnu_gsbase */
	movq	136(%r11), %rcx		/* linux_gsbase */
	cmpq	%rax, %rcx
	je	202f
	wrgsbase %rcx
202:
	rdfsbase %rax
	movq	%rax, 160(%r11)		/* save live xnu_fsbase */
	movq	152(%r11), %rcx		/* linux_fsbase */
	cmpq	%rax, %rcx
	je	203f
	wrfsbase %rcx
203:
	call	fki_x86_linux_idt_load
.endm

	.text

/* long xnu_world_call(unsigned long fn, unsigned long arg) */
	.globl	xnu_world_call
	.type	xnu_world_call, @function
xnu_world_call:
	endbr64
	xorl	%edx, %edx
	xorl	%ecx, %ecx
	jmp	xnu_world_call3
	.size	xnu_world_call, . - xnu_world_call

/* long xnu_world_call3(unsigned long fn, unsigned long a0, unsigned long a1, unsigned long a2) */
	.globl	xnu_world_call3
	.type	xnu_world_call3, @function
xnu_world_call3:
	endbr64
	/* Preserve a1 (%rdx) and a2 (%rcx) before RDTSCP clobbers %rax, %rcx, %rdx. */
	movq	%rdx, %r8
	movq	%rcx, %r9
	W	%r11
	movq	%rbx,  0(%r11)
	movq	%rbp,  8(%r11)
	movq	%r12, 16(%r11)
	movq	%r13, 24(%r11)
	movq	%r14, 32(%r11)
	movq	%r15, 40(%r11)
	movq	%rsp, 48(%r11)		/* orig_rsp (%rsp % 16 == 8) */
	subq	$8, %rsp		/* align stack to 16 bytes before calls */

	movq	%rdi, %r12		/* fn */
	movq	%rsi, %r13		/* a0 */
	movq	%r8,  %r14		/* a1 */
	movq	%r9,  %r15		/* a2 */

	xorl	%edi, %edi
	xorl	%esi, %esi
	call	fki_enter		/* no preemption, no IRQs; FPU saved/forgotten */
	movq	%rax, %rbx		/* irq_cookie */
	W	%r11
	movq	%rbx, 56(%r11)
	TO_XNU_STATE

	movq	%r13, %rdi
	movq	%r14, %rsi
	movq	%r15, %rdx
	call	*%r12			/* fn(a0, a1, a2) in XNU world */
	movq	%rax, %r12		/* raw return value */

	W	%r11
	movq	%r12, 176(%r11)		/* w->call_ret */
	TO_LINUX_STATE
	xorl	%ebx, %ebx		/* normal return: 0 */
	jmp	.Lleave

/* From xnu_world_upcall when xnu_hook returned nonzero: Linux state is already live. */
xnu_world_abort:
	W	%r11
	movl	$1, %ebx		/* aborted: 1 */

.Lleave:
	movq	48(%r11), %rsp
	subq	$8, %rsp		/* 16-byte aligned before fki_leave */
	movq	56(%r11), %rdi		/* irq_cookie */
	xorl	%esi, %esi
	call	fki_leave		/* IRQs and preemption restored */

	W	%r11
	movq	%rbx, %rax		/* 0 = normal, 1 = abort */
	movq	48(%r11), %rsp
	movq	 0(%r11), %rbx
	movq	 8(%r11), %rbp
	movq	16(%r11), %r12
	movq	24(%r11), %r13
	movq	32(%r11), %r14
	movq	40(%r11), %r15
	ret
	.size	xnu_world_call3, . - xnu_world_call3

/* long xnu_world_upcall(unsigned long stage, unsigned long a1, unsigned long a2) */
	.globl	xnu_world_upcall
	.type	xnu_world_upcall, @function
xnu_world_upcall:
	endbr64
	movq	%rdx, %r10		/* save a2 before RDTSCP clobbers %rdx */
	W	%r11
	movq	%rbx,  64(%r11)
	movq	%rbp,  72(%r11)
	movq	%r12,  80(%r11)
	movq	%r13,  88(%r11)
	movq	%r14,  96(%r11)
	movq	%r15, 104(%r11)
	movq	%rsp, 112(%r11)

	movq	%rdi, %r12		/* stage */
	movq	%rsi, %r13		/* a1 */
	movq	%r10, %r14		/* a2 */

	TO_LINUX_STATE

	/*
	 * If XNU has already pivoted onto its own stack (inside [0xffffff8000000000, 0xffffffef00000000)),
	 * switch back to Linux's saved kernel stack (48(%r11) - 8) so fki_leave/schedule/printk run
	 * on Linux's task stack. If XNU is still on Linux's stack (early boot before x86_init_wrapper),
	 * stay below XNU's live frames on that stack.
	 */
	movq	112(%r11), %rax
	movabsq	$0xffffff8000000000, %rcx
	cmpq	%rcx, %rax
	jb	301f
	movabsq	$0xffffffef00000000, %rcx
	cmpq	%rcx, %rax
	jae	301f
	movq	48(%r11), %rsp
	subq	$8, %rsp		/* orig_rsp is 8 mod 16 -> 16-byte aligned */
	jmp	302f
301:
	andq	$-16, %rsp		/* guarantee 16-byte stack alignment for C */
302:
	movq	%r12, %rdi
	movq	%r13, %rsi
	movq	%r14, %rdx
	call	xnu_hook
	testq	%rax, %rax
	jnz	xnu_world_abort

	W	%r11
	TO_XNU_STATE
	movq	112(%r11), %rsp
	movq	 64(%r11), %rbx
	movq	 72(%r11), %rbp
	movq	 80(%r11), %r12
	movq	 88(%r11), %r13
	movq	 96(%r11), %r14
	movq	104(%r11), %r15
	xorl	%eax, %eax
	ret
	.size	xnu_world_upcall, . - xnu_world_upcall

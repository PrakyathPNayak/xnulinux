// SPDX-License-Identifier: APSL-2.0
/* World switch, x86_64, see world.h. No PAC instructions and no address-space switch here: XNU and Linux share one
 * address space, and XNU's user half (if it ever runs here) is the x86 LINUX64 machine layer's matter, not the switch's.
 *
 * The GS base stays Linux's throughout: Linux's exception entry reads its per-CPU data through GS, and a fault taken in
 * XNU code has to reach it while XNU runs. XNU's own per-CPU and thread pointers must therefore live elsewhere (the x86
 * LINUX64 machine layer's concern, as TPIDR_EL1 is the arm64 one's).
 *
 * Each CPU has its own save area: xnu_worlds[slot], slot = LINUX64_CPU_SLOT of the Linux CPU number (fki_cpu_id(); the
 * x86 fki_cpu_mpidr() reports that number, so build_boot's slots and this lookup agree). */

/* struct xnu_world: the Linux side of a world call */
#define W_RBX		0
#define W_RBP		8
#define W_R12		16
#define W_R13		24
#define W_R14		32
#define W_R15		40
#define W_RSP		48	/* the stack the caller of xnu_world_call had, before its return address */
#define W_COOKIE	56	/* fki_enter's IRQ/preemption cookie */

/* -> r15 = this CPU's save area; clobbers rax, rcx, rdx */
	.macro	world_lookup
	call	fki_cpu_id
	movl	%eax, %eax
	movl	%eax, %ecx
	andl	$0xf, %ecx
	shrl	$4, %eax
	andl	$0xf0, %eax
	orl	%eax, %ecx
	leaq	xnu_worlds(%rip), %rdx
	movq	(%rdx,%rcx,8), %r15
	.endm

	.text
	.p2align 4
	.globl	xnu_world_call
	.type	xnu_world_call, @function
xnu_world_call:				/* fn in rdi, arg in rsi */
	pushq	%rbp
	movq	%rsp, %rbp		/* frame pointer: objtool wants it before a call, and the frame chain has it */
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	subq	$8, %rsp		/* 16-byte alignment for the calls below */
	movq	%rdi, %r12		/* fn */
	movq	%rsi, %r13		/* arg */
	xorl	%edi, %edi		/* no PAC keys on x86_64 */
	xorl	%esi, %esi
	call	fki_enter		/* no preemption, no IRQs; Linux's FP state saved */
	movq	%rax, %r14		/* the cookie fki_leave wants */
	world_lookup
	/* Linux's callee-saved registers as they were at entry, and the stack the abort path returns to: the pushes
	 * above are in the reverse order, from rsp+8 (r15) to rsp+48 (rbp) */
	movq	40(%rsp), %rdx
	movq	%rdx, W_RBX(%r15)
	movq	48(%rsp), %rdx
	movq	%rdx, W_RBP(%r15)
	movq	32(%rsp), %rdx
	movq	%rdx, W_R12(%r15)
	movq	24(%rsp), %rdx
	movq	%rdx, W_R13(%r15)
	movq	16(%rsp), %rdx
	movq	%rdx, W_R14(%r15)
	movq	8(%rsp), %rdx
	movq	%rdx, W_R15(%r15)
	movq	%rsp, W_RSP(%r15)
	movq	%r14, W_COOKIE(%r15)
	movq	%r13, %rdi
	call	__x86_indirect_thunk_r12	/* fn(arg) in the XNU world; the thunk is the RETPOLINE build's form */
	xorl	%r12d, %r12d		/* fn returned: 0 */
	/* Linux's stack again, registers as they were, fki_leave's cookie */
	movq	W_RSP(%r15), %rsp
	movq	W_COOKIE(%r15), %rdi
	xorl	%esi, %esi
	call	fki_leave		/* IRQs and preemption back */
	addq	$8, %rsp		/* the alignment slot */
	movq	%r12, %rax
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	jmp	__x86_return_thunk	/* RETHUNK build: returns go through the thunk, never a bare ret */
	.size	xnu_world_call, . - xnu_world_call

	.globl	xnu_world_upcall
	.type	xnu_world_upcall, @function
xnu_world_upcall:			/* stage in rdi, a1 in rsi, a2 in rdx; called by XNU */
	pushq	%rbp
	movq	%rsp, %rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	subq	$8, %rsp		/* 16-byte alignment for xnu_hook */
	call	xnu_hook
	testq	%rax, %rax
	jnz	.Lworld_abort		/* the hook ended the run: do not return to XNU */
	addq	$8, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	jmp	__x86_return_thunk
	.size	xnu_world_upcall, . - xnu_world_upcall

/* The hook ended the run: abandon the stack this call came in on (XNU's) and leave the way xnu_world_call does,
 * through the exit it saved: this CPU's save area holds Linux's stack and registers. */
.Lworld_abort:
	world_lookup
	movq	W_RSP(%r15), %rsp
	movq	W_COOKIE(%r15), %rdi
	xorl	%esi, %esi
	call	fki_leave
	addq	$8, %rsp
	movl	$1, %eax		/* 1: the run was ended, not returned from */
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	jmp	__x86_return_thunk

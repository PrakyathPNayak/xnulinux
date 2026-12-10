/* SPDX-License-Identifier: GPL-2.0-only */
#include <linux/linkage.h>
#include <linux/objtool.h>
#include <asm/nospec-branch.h>
#include <asm/segment.h>
#include <asm/unwind_hints.h>
#include "fki_x86_user.h"

	.text

SYM_FUNC_START(fki_x86_user_enter_asm)
	pushq	%rbp
	movq	%rsp, %rbp
	pushq	%rbx
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	pushq	%rdi			/* (%rsp) == ctx; stack is 16-byte aligned */

	movl	$0xc0000081, %ecx	/* MSR_STAR */
	movl	TRAMP_USER_STAR(%rdi), %eax
	movl	TRAMP_USER_STAR+4(%rdi), %edx
	wrmsr

	movl	$0xc0000082, %ecx	/* MSR_LSTAR */
	movl	TRAMP_USER_LSTAR(%rdi), %eax
	movl	TRAMP_USER_LSTAR+4(%rdi), %edx
	wrmsr

	movl	$0xc0000084, %ecx	/* MSR_SYSCALL_MASK */
	movl	TRAMP_USER_SFMASK(%rdi), %eax
	movl	TRAMP_USER_SFMASK+4(%rdi), %edx
	wrmsr

	movl	$0xc0000100, %ecx	/* MSR_FS_BASE */
	movl	TRAMP_FS_BASE(%rdi), %eax
	movl	TRAMP_FS_BASE+4(%rdi), %edx
	wrmsr

	movl	$0xc0000102, %ecx	/* MSR_KERNEL_GS_BASE = user gs_base */
	movl	TRAMP_GS_BASE(%rdi), %eax
	movl	TRAMP_GS_BASE+4(%rdi), %edx
	wrmsr

	movq	%rsp, %gs:cpu_tss_rw + TRAMP_TSS_SP0

	lidt	TRAMP_USER_IDT_LIM(%rdi)
	movq	TRAMP_USER_CR3(%rdi), %rax
	movq	%rax, %cr3

	pushq	$__USER_DS
	pushq	TRAMP_RSP(%rdi)
	pushq	TRAMP_RFLAGS(%rdi)
	pushq	$__USER_CS
	pushq	TRAMP_RIP(%rdi)

	movq	TRAMP_RAX(%rdi), %rax
	movq	TRAMP_RBX(%rdi), %rbx
	movq	TRAMP_RCX(%rdi), %rcx
	movq	TRAMP_RDX(%rdi), %rdx
	movq	TRAMP_RSI(%rdi), %rsi
	movq	TRAMP_RBP(%rdi), %rbp
	movq	TRAMP_R8(%rdi), %r8
	movq	TRAMP_R9(%rdi), %r9
	movq	TRAMP_R10(%rdi), %r10
	movq	TRAMP_R11(%rdi), %r11
	movq	TRAMP_R12(%rdi), %r12
	movq	TRAMP_R13(%rdi), %r13
	movq	TRAMP_R14(%rdi), %r14
	movq	TRAMP_R15(%rdi), %r15
	movq	TRAMP_RDI(%rdi), %rdi

	swapgs
	iretq
SYM_FUNC_END(fki_x86_user_enter_asm)
STACK_FRAME_NON_STANDARD(fki_x86_user_enter_asm)

SYM_CODE_START(fki_user_syscall)
	UNWIND_HINT_END_OF_STACK
	swapgs
	movq	%rsp, %gs:cpu_tss_rw + TRAMP_TSS_SP2
	movq	%gs:cpu_tss_rw + TRAMP_TSS_SP0, %rsp
	pushq	%rdi
	movq	8(%rsp), %rdi		/* ctx */
	movq	%rax, TRAMP_RAX(%rdi)
	movq	%rbx, TRAMP_RBX(%rdi)
	movq	%rcx, TRAMP_RCX(%rdi)
	movq	%rdx, TRAMP_RDX(%rdi)
	movq	%rsi, TRAMP_RSI(%rdi)
	movq	%rbp, TRAMP_RBP(%rdi)
	movq	%r8, TRAMP_R8(%rdi)
	movq	%r9, TRAMP_R9(%rdi)
	movq	%r10, TRAMP_R10(%rdi)
	movq	%r11, TRAMP_R11(%rdi)
	movq	%r12, TRAMP_R12(%rdi)
	movq	%r13, TRAMP_R13(%rdi)
	movq	%r14, TRAMP_R14(%rdi)
	movq	%r15, TRAMP_R15(%rdi)
	popq	%rax
	movq	%rax, TRAMP_RDI(%rdi)
	movq	%gs:cpu_tss_rw + TRAMP_TSS_SP2, %rax
	movq	%rax, TRAMP_RSP(%rdi)
	movq	%rcx, TRAMP_RIP(%rdi)
	movq	%r11, TRAMP_RFLAGS(%rdi)
	movl	$1, TRAMP_STOP_KIND(%rdi)	/* FKI_STOP_SYSCALL */
	movl	$0, TRAMP_STOP_TRAP(%rdi)
	movq	$0, TRAMP_STOP_ERR(%rdi)
	movq	$0, TRAMP_STOP_CR2(%rdi)
	jmp	.Lfki_tramp_restore

.Lfki_idt_exit_common:
	cld
	testb	$3, 24(%rsp)
	jz	.Lfki_ring0_unexpected
	swapgs
	pushq	%rdi
	movq	64(%rsp), %rdi		/* ctx */
	movq	%rax, TRAMP_RAX(%rdi)
	movq	%rbx, TRAMP_RBX(%rdi)
	movq	%rcx, TRAMP_RCX(%rdi)
	movq	%rdx, TRAMP_RDX(%rdi)
	movq	%rsi, TRAMP_RSI(%rdi)
	movq	%rbp, TRAMP_RBP(%rdi)
	movq	%r8, TRAMP_R8(%rdi)
	movq	%r9, TRAMP_R9(%rdi)
	movq	%r10, TRAMP_R10(%rdi)
	movq	%r11, TRAMP_R11(%rdi)
	movq	%r12, TRAMP_R12(%rdi)
	movq	%r13, TRAMP_R13(%rdi)
	movq	%r14, TRAMP_R14(%rdi)
	movq	%r15, TRAMP_R15(%rdi)
	popq	%rax
	movq	%rax, TRAMP_RDI(%rdi)

	movq	16(%rsp), %rax		/* RIP */
	movq	%rax, TRAMP_RIP(%rdi)
	movq	32(%rsp), %rax		/* RFLAGS */
	movq	%rax, TRAMP_RFLAGS(%rdi)
	movq	40(%rsp), %rax		/* RSP */
	movq	%rax, TRAMP_RSP(%rdi)
	movq	8(%rsp), %rax		/* err */
	movq	%rax, TRAMP_STOP_ERR(%rdi)
	movl	(%rsp), %ebx		/* vec */
	movl	%ebx, TRAMP_STOP_TRAP(%rdi)
	addq	$56, %rsp		/* back to host_rsp: (%rsp) == ctx */
	UNWIND_HINT_END_OF_STACK

	cmpl	$14, %ebx
	jne	1f
	movq	%cr2, %rax
	movq	%rax, TRAMP_STOP_CR2(%rdi)
	movl	$2, TRAMP_STOP_KIND(%rdi)	/* FKI_STOP_PAGEFAULT */
	jmp	.Lfki_tramp_restore
1:
	movq	$0, TRAMP_STOP_CR2(%rdi)
	cmpl	$32, %ebx
	jb	2f
	cmpl	$0x80, %ebx
	je	2f
	movl	$4, TRAMP_STOP_KIND(%rdi)	/* FKI_STOP_INTERRUPT */
	jmp	.Lfki_tramp_restore
2:
	movl	$3, TRAMP_STOP_KIND(%rdi)	/* FKI_STOP_EXCEPTION */

.Lfki_tramp_restore:
	/* Save user FS_BASE and GS_BASE (in KERNEL_GS_BASE) in case Ring 3 used wrfsbase/wrgsbase. */
	movl	$0xc0000100, %ecx
	rdmsr
	movl	%eax, TRAMP_FS_BASE(%rdi)
	movl	%edx, TRAMP_FS_BASE+4(%rdi)

	movl	$0xc0000102, %ecx
	rdmsr
	movl	%eax, TRAMP_GS_BASE(%rdi)
	movl	%edx, TRAMP_GS_BASE+4(%rdi)

	/* Restore Linux host page tables, IDT, MSRs, and TSS slots. */
	movq	TRAMP_HOST_CR3(%rdi), %rax
	movq	%rax, %cr3
	lidt	TRAMP_HOST_IDT_LIM(%rdi)

	movl	$0xc0000081, %ecx
	movl	TRAMP_HOST_STAR(%rdi), %eax
	movl	TRAMP_HOST_STAR+4(%rdi), %edx
	wrmsr

	movl	$0xc0000082, %ecx
	movl	TRAMP_HOST_LSTAR(%rdi), %eax
	movl	TRAMP_HOST_LSTAR+4(%rdi), %edx
	wrmsr

	movl	$0xc0000084, %ecx
	movl	TRAMP_HOST_SFMASK(%rdi), %eax
	movl	TRAMP_HOST_SFMASK+4(%rdi), %edx
	wrmsr

	movl	$0xc0000100, %ecx
	movl	TRAMP_HOST_FS(%rdi), %eax
	movl	TRAMP_HOST_FS+4(%rdi), %edx
	wrmsr

	movl	$0xc0000102, %ecx
	movl	TRAMP_HOST_KGS(%rdi), %eax
	movl	TRAMP_HOST_KGS+4(%rdi), %edx
	wrmsr

	movq	TRAMP_HOST_SP0(%rdi), %rax
	movq	%rax, %gs:cpu_tss_rw + TRAMP_TSS_SP0
	movq	TRAMP_HOST_SP2(%rdi), %rax
	movq	%rax, %gs:cpu_tss_rw + TRAMP_TSS_SP2

	cmpl	$4, TRAMP_STOP_KIND(%rdi)
	jne	.Lfki_tramp_done

	/* Forward external/APIC vector to Linux's idt_table[vec] on a Ring-0 iret frame (IF=0). */
	movl	TRAMP_STOP_TRAP(%rdi), %ebx
	movq	TRAMP_IDT_TABLE_VA(%rdi), %rsi
	shlq	$4, %rbx
	movzwq	(%rsi,%rbx), %rdx
	movzwq	6(%rsi,%rbx), %rax
	shlq	$16, %rax
	orq	%rax, %rdx
	movl	8(%rsi,%rbx), %eax
	shlq	$32, %rax
	orq	%rax, %rdx

	movq	%rsp, %rax
	pushq	$__KERNEL_DS
	pushq	%rax
	pushq	$0x2
	pushq	$__KERNEL_CS
	leaq	.Lafter_irq_forward(%rip), %rcx
	pushq	%rcx
	ANNOTATE_RETPOLINE_SAFE
	JMP_NOSPEC rdx

	.align 8
.Lafter_irq_forward:
	UNWIND_HINT_END_OF_STACK
	UNTRAIN_RET
.Lfki_tramp_done:
	popq	%rdi
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbx
	popq	%rbp
	RET

.Lfki_ring0_unexpected:
	ud2
SYM_CODE_END(fki_user_syscall)

	.align 16
SYM_CODE_START(fki_user_idt_stubs)
	.set _vec, 0
	.rept 256
	.align 16
	.if (_vec == 8 || _vec == 10 || _vec == 11 || _vec == 12 || _vec == 13 || _vec == 14 || _vec == 17 || _vec == 21 || _vec == 29 || _vec == 30)
	UNWIND_HINT_IRET_REGS offset=8
	pushq	$_vec
	jmp	.Lfki_idt_exit_common
	.else
	UNWIND_HINT_IRET_REGS offset=0
	pushq	$0
	pushq	$_vec
	jmp	.Lfki_idt_exit_common
	.endif
	.set _vec, _vec + 1
	.endr
SYM_CODE_END(fki_user_idt_stubs)

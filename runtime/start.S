/* SPDX-License-Identifier: GPL-2.0 */
	.text
	.globl _start
_start:
	mov	%rsp, %rdi		/* the kernel's argc, argv, envp, auxv */
	movabs	$rt_stack_top, %rsp
	xor	%ebp, %ebp
	movabs	$rt_main, %rax
	call	*%rax
	ud2

/* long rt_syscall(long nr, long a, long b, long c, long d, long e, long f) */
	.globl rt_syscall
rt_syscall:
	mov	%rdi, %rax
	mov	%rsi, %rdi
	mov	%rdx, %rsi
	mov	%rcx, %rdx
	mov	%r8, %r10
	mov	%r9, %r8
	mov	8(%rsp), %r9
	syscall
	ret

/*
 * long rt_guest_syscall(const struct pv_vcpu_regs *r, u32 closed, u32 open)
 *
 * Make the guest's system call with PKRU = closed: the runtime's own memory is
 * then out of reach for the kernel's user accesses on our behalf, wherever the
 * guest hid the pointer. That includes our stack, so nothing between the two
 * WRPKRUs may touch memory. Offsets: struct pv_vcpu_regs.
 */
	.globl rt_guest_syscall
rt_guest_syscall:
	push	%rbx
	push	%rbp
	push	%r12
	push	%r13
	push	%r14
	push	%r15
	mov	%edx, %r15d
	mov	0(%rdi), %rbx		/* rax: nr */
	mov	24(%rdi), %r12		/* rdx */
	mov	32(%rdi), %r14		/* rsi */
	mov	40(%rdi), %r13		/* rdi */
	mov	64(%rdi), %r8
	mov	72(%rdi), %r9
	mov	80(%rdi), %r10
	mov	%esi, %eax
	xor	%ecx, %ecx
	xor	%edx, %edx
	wrpkru
	mov	%rbx, %rax
	mov	%r12, %rdx
	mov	%r13, %rdi
	mov	%r14, %rsi
	syscall
	mov	%rax, %rbx
	mov	%r15d, %eax
	xor	%ecx, %ecx
	xor	%edx, %edx
	wrpkru
	mov	%rbx, %rax
	pop	%r15
	pop	%r14
	pop	%r13
	pop	%r12
	pop	%rbp
	pop	%rbx
	ret

	.section .note.GNU-stack, "", @progbits

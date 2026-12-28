/* SPDX-License-Identifier: GPL-2.0 */
#include <asm/unistd.h>
#include "pv_loop.h"

/* The C headers cannot be used here; main.c checks these. */
#define RT_IOC_RESUME		0xb733		/* PV_IOC_RESUME */
#define RT_SET_MM		35		/* PR_SET_MM */
#define RT_SET_MM_EXE_FILE	13		/* PR_SET_MM_EXE_FILE */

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
 * rt_leave(const struct rt_leave *l): jump to the copied loop, for good.
 */
	.globl rt_leave
rt_leave:
	mov	0(%rdi), %rax		/* the loop's page */
	mov	8(%rdi), %rbx		/* vCPU fd */
	mov	16(%rdi), %r12		/* pv-run itself: start, length */
	mov	24(%rdi), %r13
	mov	32(%rdi), %r14		/* the program's file */
	xor	%esp, %esp		/* no stack from here on */
	jmp	*%rax

/*
 * The relay loop, copied to a page of its own (see PV_IOC_RESUME). The state
 * is in registers the kernel preserves: rbx (see also pv_loop.h).
 */
	.globl rt_loop, rt_loop_end, rt_loop_resumed, rt_loop_call
rt_loop:
	mov	$__NR_munmap, %eax	/* remove pv-run */
	mov	%r12, %rdi
	mov	%r13, %rsi
	syscall
	test	%rax, %rax
	jnz	9f
	mov	$__NR_prctl, %eax	/* so that /proc/self/exe can be the program */
	mov	$RT_SET_MM, %edi
	mov	$RT_SET_MM_EXE_FILE, %esi
	mov	%r14, %rdx
	xor	%r10d, %r10d
	xor	%r8d, %r8d
	syscall
	mov	$__NR_close, %eax
	mov	%r14, %rdi
	syscall
	xor	%edx, %edx
1:	mov	$__NR_ioctl, %eax
	mov	%ebx, %edi
	mov	$RT_IOC_RESUME, %esi
	syscall				/* run the guest up to a system call */
	/* The module knows the layout from here, see pv_loop.h and pv-run.lds. */
rt_loop_resumed:
	test	%rax, %rax
	js	9f
rt_loop_call:
	syscall				/* make it */
	mov	%rax, %rdx
	jmp	1b
9:	ud2
rt_loop_end:
	.globl rt_loop_call_offset
	.set rt_loop_call_offset, PV_LOOP_CALL	/* for pv-run.lds */

	.section .note.GNU-stack, "", @progbits

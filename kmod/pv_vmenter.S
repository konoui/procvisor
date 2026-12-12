/* SPDX-License-Identifier: GPL-2.0 */
/* VM entry/exit trampoline and NMI re-injection for procvisor. */
#include <linux/linkage.h>
#include <asm/asm.h>
#include <asm/segment.h>
#include <asm/unwind_hints.h>

#include "pv_regs.h"

#define VMCS_HOST_RSP	0x00006c14

	.text

/*
 * int pv_vmenter(struct pv_regs *regs, unsigned int launched)
 *
 * Called with IRQs disabled. Loads the guest GPRs from *regs and does
 * VMLAUNCH (launched == 0) or VMRESUME. On VM exit the CPU continues at
 * pv_vmexit with RSP = HOST_RSP, which points at the saved regs pointer.
 *
 * Returns 0 after a VM exit (guest GPRs stored back to *regs), 1 if VMWRITE,
 * VMLAUNCH or VMRESUME failed (VMfail: see VM_INSTRUCTION_ERROR).
 */
SYM_FUNC_START(pv_vmenter)
	push	%rbp
	mov	%rsp, %rbp
	push	%r15
	push	%r14
	push	%r13
	push	%r12
	push	%rbx
	push	%rdi

	mov	$VMCS_HOST_RSP, %rax
	vmwrite	%rsp, %rax
	jbe	.Lfail

	/* MOVs below leave the flags of this TEST intact. */
	test	%esi, %esi
	mov	PV_REG_RAX(%rdi), %rax
	mov	PV_REG_RCX(%rdi), %rcx
	mov	PV_REG_RDX(%rdi), %rdx
	mov	PV_REG_RBX(%rdi), %rbx
	mov	PV_REG_RBP(%rdi), %rbp
	mov	PV_REG_RSI(%rdi), %rsi
	mov	PV_REG_R8(%rdi), %r8
	mov	PV_REG_R9(%rdi), %r9
	mov	PV_REG_R10(%rdi), %r10
	mov	PV_REG_R11(%rdi), %r11
	mov	PV_REG_R12(%rdi), %r12
	mov	PV_REG_R13(%rdi), %r13
	mov	PV_REG_R14(%rdi), %r14
	mov	PV_REG_R15(%rdi), %r15
	mov	PV_REG_RDI(%rdi), %rdi

	UNWIND_HINT_SAVE
	jnz	.Lresume
	vmlaunch
	jmp	.Lfail
.Lresume:
	vmresume
	jmp	.Lfail

SYM_INNER_LABEL(pv_vmexit, SYM_L_GLOBAL)
	UNWIND_HINT_RESTORE
	ENDBR
	push	%rax
	mov	8(%rsp), %rax		/* regs pointer */
	mov	%rcx, PV_REG_RCX(%rax)
	mov	%rdx, PV_REG_RDX(%rax)
	mov	%rbx, PV_REG_RBX(%rax)
	mov	%rbp, PV_REG_RBP(%rax)
	mov	%rsi, PV_REG_RSI(%rax)
	mov	%rdi, PV_REG_RDI(%rax)
	mov	%r8,  PV_REG_R8(%rax)
	mov	%r9,  PV_REG_R9(%rax)
	mov	%r10, PV_REG_R10(%rax)
	mov	%r11, PV_REG_R11(%rax)
	mov	%r12, PV_REG_R12(%rax)
	mov	%r13, PV_REG_R13(%rax)
	mov	%r14, PV_REG_R14(%rax)
	mov	%r15, PV_REG_R15(%rax)
	pop	PV_REG_RAX(%rax)	/* guest RAX */
	pop	%rdi
	xor	%eax, %eax
	jmp	.Lout

.Lfail:
	pop	%rdi
	mov	$1, %eax
.Lout:
	pop	%rbx
	pop	%r12
	pop	%r13
	pop	%r14
	pop	%r15
	pop	%rbp
	RET
SYM_FUNC_END(pv_vmenter)

/*
 * An NMI that arrives in the guest causes a VM exit (NMI exiting) and is not
 * delivered to the host. Hand it to the kernel's NMI handler, building the
 * interrupt frame it expects (same idea as KVM's vmx_do_nmi_irqoff).
 * asm_exc_nmi_kvm_vmx is exported to modules named kvm-intel only.
 */
SYM_FUNC_START(pv_do_nmi_irqoff)
	push	%rbp
	mov	%rsp, %rbp
	and	$-16, %rsp
	push	$__KERNEL_DS
	push	%rbp
	pushf
	push	$__KERNEL_CS
	call	asm_exc_nmi_kvm_vmx
	leave
	RET
SYM_FUNC_END(pv_do_nmi_irqoff)

/* SPDX-License-Identifier: GPL-2.0 */
/* Guest general purpose registers, shared by C and pv_vmenter.S. */
#ifndef PV_REGS_H
#define PV_REGS_H

#define PV_REG_RAX	0
#define PV_REG_RCX	8
#define PV_REG_RDX	16
#define PV_REG_RBX	24
#define PV_REG_RSP	32	/* unused: guest RSP lives in the VMCS */
#define PV_REG_RBP	40
#define PV_REG_RSI	48
#define PV_REG_RDI	56
#define PV_REG_R8	64
#define PV_REG_R9	72
#define PV_REG_R10	80
#define PV_REG_R11	88
#define PV_REG_R12	96
#define PV_REG_R13	104
#define PV_REG_R14	112
#define PV_REG_R15	120

#ifndef __ASSEMBLY__
#include <linux/types.h>

struct pv_regs {
	u64 rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi;
	u64 r8, r9, r10, r11, r12, r13, r14, r15;
};

/* pv_vmenter.S */
int pv_vmenter(struct pv_regs *regs, unsigned int launched);
void pv_vmexit(void);
void pv_do_nmi_irqoff(void);
#endif

#endif /* PV_REGS_H */

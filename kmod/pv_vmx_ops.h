/* SPDX-License-Identifier: GPL-2.0 */
/* VMX instruction wrappers and VMCS helpers shared by the test run and vCPUs. */
#ifndef PV_VMX_OPS_H
#define PV_VMX_OPS_H

#include <linux/types.h>
#include <linux/errno.h>
#include <asm/vmx.h>

static __always_inline int pv_vmwrite(unsigned long field, unsigned long val)
{
	asm goto("vmwrite %[val], %[field]\n\t"
		 "jbe %l[fail]"
		 : : [field] "r" (field), [val] "rm" (val) : "cc" : fail);
	return 0;
fail:
	return -EIO;
}

static __always_inline unsigned long pv_vmread(unsigned long field)
{
	unsigned long val;

	asm volatile("vmread %[field], %[val]"
		     : [val] "=rm" (val) : [field] "r" (field) : "cc");
	return val;
}

static inline int pv_vmclear(u64 pa)
{
	asm goto("vmclear %[pa]\n\t"
		 "jbe %l[fail]"
		 : : [pa] "m" (pa) : "cc", "memory" : fail);
	return 0;
fail:
	return -EIO;
}

static inline int pv_vmptrld(u64 pa)
{
	asm goto("vmptrld %[pa]\n\t"
		 "jbe %l[fail]"
		 : : [pa] "m" (pa) : "cc", "memory" : fail);
	return 0;
fail:
	return -EIO;
}

static inline void pv_invept(u64 type, u64 eptp)
{
	struct { u64 eptp, reserved; } desc = { eptp, 0 };

	asm volatile("invept %0, %1" : : "m" (desc), "r" (type) : "cc", "memory");
}

static inline void pv_invvpid(u64 type, u16 vpid)
{
	struct { u64 vpid : 16; u64 reserved : 48; u64 gva; } desc = { vpid, 0, 0 };

	asm volatile("invvpid %0, %1" : : "m" (desc), "r" (type) : "cc", "memory");
}

/* pv_vmcs.c */
bool pv_vmx_true_ctls(void);
int pv_adjust_ctl(u32 msr, u32 want, u32 required, u32 *out);
unsigned long pv_fixed_bits(unsigned long val, u32 msr0, u32 msr1);
int pv_vmcs_host_const(void);
int pv_vmcs_host_percpu(void);

#endif /* PV_VMX_OPS_H */

/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PV_H
#define PV_H

#include "pv_ioctl.h"

#define PV_NAME "procvisor"

#include <linux/version.h>
#include <linux/list.h>
#include <linux/cpumask.h>
#include <asm/msr.h>

/* rdmsrl() etc. were renamed rdmsrq() etc. in v6.16. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define pv_rdmsr(msr, val) rdmsrq(msr, val)
#define pv_rdmsr_safe(msr, p) rdmsrq_safe(msr, p)
#else
#define pv_rdmsr(msr, val) rdmsrl(msr, val)
#define pv_rdmsr_safe(msr, p) rdmsrl_safe(msr, p)
#endif

int pv_vmx_init(void);
void pv_vmx_exit(void);
int pv_vmx_enable(void);
int pv_vmx_disable(void);
void pv_vmx_status(struct pv_status *st);
/* Count a user of VMX (fails with -ENXIO if it is off); disable refuses while users exist. */
int pv_vmx_get(void);
void pv_vmx_put(void);
u64 pv_vmx_basic(void);			/* IA32_VMX_BASIC */
struct page *pv_vmcs_alloc(void);	/* zeroed, with the revision; NULL if out of memory */
u64 pv_msr_bitmap(void);		/* physical address; every MSR access exits */

/* A VMCS that may stay active on a CPU between VM entries (vCPUs). */
struct pv_loaded_vmcs {
	struct list_head node;	/* on the per-CPU list while active */
	u64 pa;
	int cpu;		/* CPU where it is active, -1 if clear */
	bool launched;
};
int pv_vmcs_activate(struct pv_loaded_vmcs *lv, bool *moved);
void pv_vmcs_release(struct pv_loaded_vmcs *lv);
void pv_invept_on_cpus(const struct cpumask *mask, u64 eptp);

long pv_test_run(struct pv_test_run *r);
long pv_vm_create(void);

/* pv_xom.c */
int pv_xom_init(void);
void pv_xom_exit(void);
void pv_xom_record(u64 rip, u64 addr);
long pv_xom_read_log(struct pv_xom_log __user *ulog);

#endif /* PV_H */

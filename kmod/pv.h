/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PV_H
#define PV_H

#include "pv_ioctl.h"

#define PV_NAME "procvisor"

#include <linux/version.h>
#include <asm/msr.h>

/* rdmsrl() was renamed rdmsrq() in v6.16. */
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 16, 0)
#define pv_rdmsr(msr, val) rdmsrq(msr, val)
#else
#define pv_rdmsr(msr, val) rdmsrl(msr, val)
#endif

int pv_vmx_init(void);
void pv_vmx_exit(void);
int pv_vmx_enable(void);
int pv_vmx_disable(void);
void pv_vmx_status(struct pv_status *st);
/* Hold VMX enabled on all CPUs (fails with -ENXIO if it is not). */
int pv_vmx_get(void);
void pv_vmx_put(void);
u32 pv_vmx_revision(void);

long pv_test_run(struct pv_test_run *r);

#endif /* PV_H */

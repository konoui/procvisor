/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PV_H
#define PV_H

#include "pv_ioctl.h"

#define PV_NAME "procvisor"

int pv_vmx_init(void);
void pv_vmx_exit(void);
int pv_vmx_enable(void);
int pv_vmx_disable(void);
void pv_vmx_status(struct pv_status *st);

#endif /* PV_H */

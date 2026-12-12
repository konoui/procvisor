/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/* ioctl interface of /dev/procvisor, shared by pv.ko and tools/. */
#ifndef PV_IOCTL_H
#define PV_IOCTL_H

#include <linux/types.h>
#include <linux/ioctl.h>

struct pv_status {
	__u32 online_cpus;
	__u32 vmx_on_cpus;	/* CPUs on which procvisor holds VMXON */
	__u32 enabled;		/* 1 between PV_IOC_VMX_ENABLE and _DISABLE */
	__u32 reserved;
};

#define PV_IOC_MAGIC		0xB7
#define PV_IOC_VMX_ENABLE	_IO(PV_IOC_MAGIC, 0x01)
#define PV_IOC_VMX_DISABLE	_IO(PV_IOC_MAGIC, 0x02)
#define PV_IOC_STATUS		_IOR(PV_IOC_MAGIC, 0x03, struct pv_status)

#endif /* PV_IOCTL_H */

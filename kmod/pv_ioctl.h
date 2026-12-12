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

/* M2: run the built-in test guest on the calling thread. */
struct pv_test_run {
	__u64 count;		/* in: PING hypercalls the guest makes (>= 1) */
	/* out (zeroed by the kernel) */
	__u64 pings;		/* PING hypercalls seen by the host */
	__u64 guest_rbx;	/* guest's own loop counter at the end */
	__u64 exits;		/* all VM exits */
	__u64 ext_intr_exits;
	__u64 nmi_exits;
	__u64 elapsed_ns;
	__u64 exit_qual;	/* of the exit that ended the run, if unexpected */
	__u64 guest_rip;
	__u32 exit_reason;
	__u32 insn_error;	/* VM_INSTRUCTION_ERROR after a VMfail */
	__s32 result;		/* 0: guest reached DONE; negative errno otherwise */
	__u32 reserved;
};

#define PV_IOC_MAGIC		0xB7
#define PV_IOC_VMX_ENABLE	_IO(PV_IOC_MAGIC, 0x01)
#define PV_IOC_VMX_DISABLE	_IO(PV_IOC_MAGIC, 0x02)
#define PV_IOC_STATUS		_IOR(PV_IOC_MAGIC, 0x03, struct pv_status)
#define PV_IOC_TEST_RUN		_IOWR(PV_IOC_MAGIC, 0x10, struct pv_test_run)

#endif /* PV_IOCTL_H */

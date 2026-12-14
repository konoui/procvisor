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

/*
 * VM and vCPUs. PV_IOC_CREATE_VM on /dev/procvisor returns a VM fd bound to
 * the caller's address space: the EPT and what else the process's threads
 * share. PV_IOC_CREATE_VCPU on the VM fd returns a vCPU fd, one per thread;
 * it keeps the VM alive even if the VM fd is closed. Both only work for tasks
 * that share the creator's address space (EPERM in a forked child).
 *
 * PV_IOC_RUN on a vCPU fd runs the guest (the process's own code, at guest
 * CPL3) from regs until something needs user space: a SYSCALL, a VMCALL, a
 * fault, a pending signal.
 *
 * The guest sees the process's memory at the same virtual addresses, but
 * only in the 512 GiB slots chosen when the VM was created (low 4 TiB,
 * binary and heap, stack, and the mmap area down from mmap_base, up to 127
 * slots). Anything else raises #PF (PV_EXIT_EXCEPTION, vector 14).
 */
struct pv_vcpu_regs {
	__u64 rax, rbx, rcx, rdx, rsi, rdi, rbp, rsp;
	__u64 r8, r9, r10, r11, r12, r13, r14, r15;
	__u64 rip, rflags, fs_base, gs_base;
};

enum pv_exit {
	PV_EXIT_SYSCALL = 1,	/* rax = nr, args in rdi rsi rdx r10 r8 r9; rip is past
				   the SYSCALL, rcx/r11 already set like the CPU does.
				   Put the result in rax and RUN again. */
	PV_EXIT_HYPERCALL,	/* VMCALL; rip is past it */
	PV_EXIT_EXCEPTION,	/* vector, error_code; #PF: addr = linear address */
	PV_EXIT_MEMFAULT,	/* no such mapping or no permission: addr = VA,
				   qual bit 0/1/2 = read/write/fetch */
	PV_EXIT_INTR,		/* a signal is pending (delivered on return); RUN again */
	PV_EXIT_UNHANDLED,	/* other VM exit (privileged instruction ...): exit_reason, qual */
	PV_EXIT_FAILED_ENTRY,	/* VM entry failed on guest state: exit_reason, qual */
};

struct pv_run {
	struct pv_vcpu_regs regs;	/* in and out */
	__u32 exit;			/* out: enum pv_exit */
	__u32 vector;
	__u32 error_code;
	__u32 exit_reason;		/* raw VMX exit reason */
	__u64 qual;			/* raw exit qualification */
	__u64 addr;
	__u64 gpa;
	__u64 reserved[4];
};

struct pv_vcpu_stats {
	__u64 runs, exits, syscalls, hypercalls, intr_exits, nmi_exits, cpuid_exits;
	__u64 migrations;
};

/* PV_IOC_HIDE: page-aligned range of the process's addresses. */
struct pv_range {
	__u64 start;
	__u64 len;
};

struct pv_vm_stats {
	__u64 ept_faults;	/* leaves installed */
	__u64 pfnmap_faults;	/* ... of them VM_PFNMAP (vvar) */
	__u64 fault_retries;	/* raced with an invalidation, guest refaults */
	__u64 spurious_faults;	/* already mapped: stale TLB, or another vCPU was faster */
	__u64 invalidations;	/* mmu_notifier ranges that hit mapped pages */
	__u64 zapped_pages;
	__u64 mapped_pages;	/* now */
	__u64 ept_tables;	/* now */
};

#define PV_IOC_MAGIC		0xB7
#define PV_IOC_VMX_ENABLE	_IO(PV_IOC_MAGIC, 0x01)
#define PV_IOC_VMX_DISABLE	_IO(PV_IOC_MAGIC, 0x02)
#define PV_IOC_STATUS		_IOR(PV_IOC_MAGIC, 0x03, struct pv_status)
#define PV_IOC_TEST_RUN		_IOWR(PV_IOC_MAGIC, 0x10, struct pv_test_run)
#define PV_IOC_CREATE_VM	_IO(PV_IOC_MAGIC, 0x20)		/* returns a VM fd */
/* on a VM fd */
#define PV_IOC_CREATE_VCPU	_IO(PV_IOC_MAGIC, 0x21)		/* returns a vCPU fd */
#define PV_IOC_FLUSH		_IO(PV_IOC_MAGIC, 0x22)		/* drop all guest mappings (debug) */
#define PV_IOC_VM_STATS		_IOR(PV_IOC_MAGIC, 0x23, struct pv_vm_stats)
/*
 * Never map the range in the guest, whatever the process maps there: access
 * ends in PV_EXIT_MEMFAULT. Cannot be undone; at most PV_MAX_HIDDEN ranges.
 */
#define PV_IOC_HIDE		_IOW(PV_IOC_MAGIC, 0x24, struct pv_range)
#define PV_MAX_HIDDEN		8
/* on a vCPU fd */
#define PV_IOC_RUN		_IOWR(PV_IOC_MAGIC, 0x30, struct pv_run)
#define PV_IOC_VCPU_STATS	_IOR(PV_IOC_MAGIC, 0x31, struct pv_vcpu_stats)

#endif /* PV_IOCTL_H */

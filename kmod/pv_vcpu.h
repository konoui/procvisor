/* SPDX-License-Identifier: GPL-2.0 */
/* A vCPU, one per thread. Private to pv_vcpu.c and pv_relay.c. */
#ifndef PV_VCPU_H
#define PV_VCPU_H

#include <linux/mutex.h>
#include <asm/fpu/types.h>

#include "pv.h"
#include "pv_regs.h"
#include "pv_signal.h"
#include "pv_vm.h"

#define PV_HAS_RIP	BIT(0)
#define PV_HAS_RSP	BIT(1)
#define PV_HAS_RFLAGS	BIT(2)
#define PV_HAS_FS	BIT(3)
#define PV_HAS_GS	BIT(4)
#define PV_HAS_HOST_FS	BIT(5)
#define PV_HAS_CTL	BIT(6)
#define PV_DIRTY_ALL	(PV_HAS_RIP | PV_HAS_RSP | PV_HAS_RFLAGS | PV_HAS_FS | PV_HAS_GS | PV_HAS_HOST_FS | \
			 PV_HAS_CTL)

enum pv_pending {
	PV_PENDING_NONE,	/* no system call under way */
	PV_PENDING_RESULT,	/* just hand it to the guest */
	PV_PENDING_CLOSE_RANGE,	/* then close the part above our fd */
	PV_PENDING_CLOSE_ABOVE,
	PV_PENDING_MAP,		/* note which memory is execute-only now */
	PV_PENDING_FORK,	/* forget the child's state if there is no child */
	PV_PENDING_CHILD_DUP,	/* in a new child: close the temporary fd */
	PV_PENDING_CHILD_CLOSE,	/* ... and return 0 from fork */
};

struct pv_call {
	u64 nr, arg[6];
};

struct pv_vcpu {
	struct pv_vm *vm;		/* holds a reference */
	struct mutex lock;		/* one RUN at a time */
	struct pv_loaded_vmcs lv;
	struct page *vmcs;
	struct fpu_guest gfpu;
	bool ept_flush;			/* INVEPT before the next entry */
	int vpid;
	bool vmcs_ready;		/* controls and constant guest state written */
	bool moved;			/* newly active on a CPU since the last entry */
	int host_cpu;			/* CPU whose per-CPU host state is in the VMCS */
	unsigned long host_cr3, host_cr4;
	u64 host_fs_base;

	/*
	 * Guest registers; rip..gs_base are cached VMCS fields (dirty = newer
	 * here). The guest changes fs_base and gs_base without an exit, too:
	 * pv_vcpu_read_bases() before they are used.
	 */
	struct_group_tagged(pv_guest, guest,
		struct pv_regs gpr;
		u64 rip, rsp, rflags, fs_base, gs_base;
	);
	unsigned int dirty;
	bool bases_stale;		/* the guest has run since they were read */

	struct pv_vcpu_stats stats;

	/* PV_XOM_LOG: code pages readable for one instruction. */
	u32 cpu_ctl;			/* CPU_BASED_VM_EXEC_CONTROL without MTF */
	bool has_mtf;
	unsigned int nr_open;
	u64 open_gpa[4];

	/* After PV_IOC_START, see pv_relay.c. */
	bool managed;
	enum pv_pending pending;	/* what to do with the result of the system call */
	struct pv_call call;		/* the one user space is to make */
	struct pv_sigstate sig;

	struct task_struct *task;	/* not a reference; NULL after exit */
	u64 map_ticket;			/* != 0: it is our turn, see pv_vm.map_ticket */

	/* pv_proc.c */
	u64 fork_id;			/* of the latest child */
	int tmp_fd;			/* in a new child */
	const void *exec_bprm;		/* the exec that was redirected to pv-run */
};

struct pv_vcpu *pv_vcpu_new(struct pv_vm *vm);	/* ERR_PTR */
int pv_vcpu_getfd(struct pv_vcpu *v);		/* consumes @v only on success */
void pv_vcpu_free(struct pv_vcpu *v);

/* Registers as the guest may set them (pv_vcpu.c). */
u64 pv_guest_rflags(u64 rflags);
/* Bring v->fs_base and v->gs_base up to date. v->lock held; sleeps. */
int pv_vcpu_read_bases(struct pv_vcpu *v);

/* pv_proc.c */
bool pv_relay_fork(struct pv_vcpu *v, struct pv_call *call);
void pv_fork_failed(struct pv_vcpu *v);
void pv_fork_drop_all(struct pv_vm *vm);
/* In the child, with the parent's fd. 0 and the call to make, or an error. */
int pv_fork_child(struct pv_vcpu *parent, u64 id, struct pv_call *call);
/* In a new thread: its vCPU or ERR_PTR. */
struct pv_vcpu *pv_thread_child(struct pv_vcpu *first, u64 id);
/* In pv_fork_child() and pv_thread_child(), and for the first thread. */
int pv_vcpu_adopt(struct pv_vcpu *v);

/* pv_relay.c */
bool pv_relay_done(struct pv_vcpu *v, long ret);	/* returns false, for the relay */
bool pv_map_lock(struct pv_vcpu *v);
void pv_map_unlock(struct pv_vm *vm, u64 ticket);

/*
 * pv_relay.c. The guest made the system call in v->gpr. True: user space has
 * to make it (or another one) with the registers in *call; v->pending is set.
 * False: done, the result is in v->gpr.rax.
 */
bool pv_relay_begin(struct pv_vcpu *v, struct pv_call *call);
/*
 * Its result, or no result if it was @cancelled. Same return value: true if one
 * more call is needed.
 */
bool pv_relay_result(struct pv_vcpu *v, long result, bool cancelled, struct pv_call *call);

#endif /* PV_VCPU_H */

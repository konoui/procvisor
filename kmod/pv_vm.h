/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pv_vm: what the threads of one process share: the EPT, the guest page
 * tables and the link to the mm. Each vCPU (pv_vcpu.c) holds a reference.
 */
#ifndef PV_VM_H
#define PV_VM_H

#include <linux/cpumask.h>
#include <linux/maple_tree.h>
#include <linux/mmu_notifier.h>
#include <linux/refcount.h>
#include <linux/xarray.h>
#include <linux/spinlock.h>

#include "pv_ept.h"
#include "pv_ioctl.h"

/* ---- guest-physical layout --------------------------------------------- */

#define PV_SLOT_SHIFT		39				/* one PML4 entry: 512 GiB */
#define PV_MIN_PHYS_BITS	46
#define PV_GPA_SLOTS		(1U << (PV_MIN_PHYS_BITS - PV_SLOT_SHIFT))	/* 128 */
#define PV_USER_SLOTS		(PV_GPA_SLOTS - 1)
#define PV_VA_SLOTS		256				/* user half of the PML4 */
#define PV_GPA_INTERNAL		((u64)PV_USER_SLOTS << PV_SLOT_SHIFT)	/* guest page tables */
#define PV_GPT_PAGES		(1 + PV_USER_SLOTS)
#define PV_NO_SLOT		0xffff	/* VA slot 255 (the stack) is a valid value */

struct pv_vm {
	refcount_t refs;		/* the VM fd and each vCPU */
	struct mm_struct *mm;		/* mmgrab()ed; used only by tasks of this mm */

	/* Set at creation, constant afterwards. */
	struct page *gpt[PV_GPT_PAGES];
	u16 slot_va[PV_GPA_SLOTS];	/* GPA slot -> VA slot (PML4 index), PV_NO_SLOT */
	u16 va_slot[PV_VA_SLOTS];	/* VA slot -> GPA slot, PV_NO_SLOT */
	unsigned int nr_slots;

	struct pv_ept ept;		/* leaves: under mmu_lock */
	cpumask_var_t ept_used;		/* CPUs that may cache translations of this EPTP */

	/* Set by PV_IOC_START, inherited on fork: see pv_proc.c. */
	struct file *runner;		/* pv-run */
	int fd;				/* the vCPU fd in the process, hidden from the guest */
	struct list_head node;		/* on pv_managed if there is a runner */
	struct xarray threads;		/* pid -> vCPU, if there is a runner */
	struct pv_sigacts *acts;	/* see pv_signal.c */
	spinlock_t fork_lock;
	struct list_head forks;		/* children that have not yet asked for their state */
	unsigned int nr_forks;
	u64 fork_id;			/* of the latest one */

	/*
	 * One system call at a time that changes mappings, or copies them for
	 * a fork: from before the call until its result is in @xo. 0 if free.
	 */
	u64 map_ticket, map_last;
	wait_queue_head_t map_wait;

	enum pv_xom_mode xom;
	struct maple_tree xo;		/* VA ranges that are execute-only for the guest */

	spinlock_t mmu_lock;		/* everything below */
	struct mmu_notifier mn;
	bool mn_registered;
	bool mm_dead;			/* ->release ran */
	unsigned long mmu_seq;		/* bumped at the end of every invalidation */
	int mmu_in_progress;		/* invalidations between start and end ... */
	u64 inv_start, inv_end;		/* ... and the union of their ranges */
	struct pv_vm_stats stats;
};

struct pv_vm *pv_vm_new(void);		/* for current->mm; ERR_PTR */
void pv_vm_get(struct pv_vm *vm);
void pv_vm_put(struct pv_vm *vm);	/* may sleep */
bool pv_vm_gpa_to_va(struct pv_vm *vm, u64 gpa, u64 *va);

enum pv_access {
	PV_ACC_READ,
	PV_ACC_WRITE,
	PV_ACC_FETCH,
	PV_ACC_READ_CODE,	/* make execute-only memory readable, too */
};
/* -EACCES: data access to execute-only memory. */
int pv_vm_fault(struct pv_vm *vm, u64 gpa, u64 va, enum pv_access acc, bool *flush);
/* Forget the leaf at @gpa; the guest refaults. */
void pv_vm_drop_page(struct pv_vm *vm, u64 gpa);
/* Is the range (no longer) execute-only? Its host mapping has just changed. */
int pv_vm_set_xo(struct pv_vm *vm, u64 start, u64 len, bool xo);
/* All of the range is execute-only, or none of it. */
bool pv_vm_xo_uniform(struct pv_vm *vm, u64 start, u64 len);
static inline bool pv_vm_is_xo(struct pv_vm *vm, u64 va)
{
	return vm->xom && mtree_load(&vm->xo, va);
}

/* pv_proc.c */
int pv_proc_init(void);
void pv_proc_exit(void);
int pv_vm_manage(struct pv_vm *vm);	/* the caller is pv-run */
void pv_vm_inherit(struct pv_vm *vm, struct file *runner);
void pv_vm_unmanage(struct pv_vm *vm);

/* pv_vcpu.c */
long pv_vcpu_create(struct pv_vm *vm);

#endif /* PV_VM_H */

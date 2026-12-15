/* SPDX-License-Identifier: GPL-2.0 */
/* Signals of a program in the guest, see pv_signal.c. */
#ifndef PV_SIGNAL_H
#define PV_SIGNAL_H

#include <linux/signal.h>
#include <linux/task_work.h>
#include <linux/wait.h>

struct pv_vcpu;
struct pv_run;

/* Signal numbers are sigset_t bits: one 64-bit word on x86-64. */
#define PV_SIG(sig)	(1ULL << ((sig) - 1))
#define PV_NSIG		64

/* Per process, in pv_vm. */
struct pv_sigacts {
	spinlock_t lock;
	struct k_sigaction act[PV_NSIG];	/* as the guest sees them */
	u64 handled;				/* signals with a handler */
	u64 ignored;				/* explicitly or by default */
};

/* Per thread. */
struct pv_sigstate {
	struct pv_poke *poke;
	void *fpbuf;			/* for the FPU state in signal frames */
	u64 mask;			/* blocked by the guest */
	u64 saved_mask;			/* while a call like ppoll() has replaced it */
	bool mask_saved;
	long restart;			/* -ERESTART* of an interrupted call, or 0 */
	bool resume_block;		/* go on with restart_syscall() */
	bool unblocked;			/* for the kernel to act on a signal */
	u64 tty;			/* acts->handled when the host mask was set */
	u64 alt_sp, alt_size;
	u32 alt_flags;
};

/* For the current thread. @parent NULL: the first one, pv-run's. */
int pv_signal_init(struct pv_vcpu *v, const struct pv_sigstate *parent);
void pv_signal_free(struct pv_vcpu *v);
struct pv_sigacts *pv_signal_copy_acts(struct pv_sigacts *acts);
void pv_signal_free_acts(struct pv_sigacts *acts);

/* PV_IOC_RESUME starts. True: the last call was not even made. */
bool pv_signal_resume(struct pv_vcpu *v, struct pt_regs *regs);
/* Before the guest runs. An error: go to user space, the kernel has work to do. */
int pv_signal_deliver(struct pv_vcpu *v);
/* A fault in the guest: true if a handler takes it. */
bool pv_signal_fault(struct pv_vcpu *v, int sig, const struct pv_run *run);

long pv_sys_rt_sigaction(struct pv_vcpu *v, u64 sig, u64 act, u64 oact, u64 size);
long pv_sys_rt_sigprocmask(struct pv_vcpu *v, u64 how, u64 set, u64 oset, u64 size);
long pv_sys_rt_sigpending(struct pv_vcpu *v, u64 set, u64 size);
long pv_sys_sigaltstack(struct pv_vcpu *v, u64 ss, u64 oss);
void pv_sys_rt_sigreturn(struct pv_vcpu *v);
/* Replace the mask for one call. */
long pv_signal_temp_mask(struct pv_vcpu *v, u64 set, u64 size);
void pv_signal_end_mask(struct pv_vcpu *v);
/* Is there a signal to deliver? */
bool pv_signal_waiting(struct pv_vcpu *v);

#endif /* PV_SIGNAL_H */

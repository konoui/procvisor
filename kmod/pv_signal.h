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

/* Per process. */
struct pv_sigacts {
	struct k_sigaction act[PV_NSIG];	/* as the guest sees them */
	u64 handled;				/* signals with a handler */
};

/* Per thread. */
struct pv_sigstate {
	struct pv_sigacts *acts;
	struct pv_poke *poke;
	void *fpbuf;			/* for the FPU state in signal frames */
	u64 mask;			/* blocked by the guest */
	u64 saved_mask;			/* while a call like ppoll() has replaced it */
	bool mask_saved;
	long restart;			/* -ERESTART* of an interrupted call, or 0 */
	u64 alt_sp, alt_size;
	u32 alt_flags;
};

int pv_signal_init(struct pv_vcpu *v, const struct pv_sigstate *parent);
void pv_signal_free(struct pv_vcpu *v);

/* PV_IOC_RESUME starts: was the last call interrupted, or not even made? */
void pv_signal_resume(struct pv_vcpu *v, struct pt_regs *regs, bool *cancelled, bool *spurious);
/* Before the guest runs. An error means that the process is being killed. */
int pv_signal_deliver(struct pv_vcpu *v);
/* A fault in the guest: true if a handler takes it. */
bool pv_signal_fault(struct pv_vcpu *v, int sig, const struct pv_run *run);

long pv_sys_rt_sigaction(struct pv_vcpu *v, u64 sig, u64 act, u64 oact, u64 size);
long pv_sys_rt_sigprocmask(struct pv_vcpu *v, u64 how, u64 set, u64 oset, u64 size);
long pv_sys_sigaltstack(struct pv_vcpu *v, u64 ss, u64 oss);
void pv_sys_rt_sigreturn(struct pv_vcpu *v);
/* Replace the mask for one call. */
long pv_signal_temp_mask(struct pv_vcpu *v, u64 set, u64 size);
void pv_signal_end_mask(struct pv_vcpu *v);
/* Is there a signal to deliver? */
bool pv_signal_waiting(struct pv_vcpu *v);

#endif /* PV_SIGNAL_H */

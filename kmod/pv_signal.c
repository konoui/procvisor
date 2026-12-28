// SPDX-License-Identifier: GPL-2.0
/*
 * Signal handlers run in the guest.
 *
 * If the kernel called them, they would run outside the VM, and it would save
 * the relay loop's registers where the program can change them. So the host
 * threads keep all signals blocked: the kernel queues them and does nothing
 * else. (All, not only those with a handler: a thread cannot change the mask of
 * the others when it installs one.) The module takes a signal from the queue,
 * writes a signal frame with the guest's registers to the guest's stack, and
 * starts the handler. rt_sigreturn is emulated and changes guest registers
 * only, so a forged frame is of no use. For a signal without a handler, the
 * module unblocks it and lets the kernel kill or stop the process.
 *
 * A blocked signal does not interrupt a system call. The module hears of it
 * the way signalfd does, and queues task work with TWA_SIGNAL (a "poke"). That
 * makes the host thread leave its system call, or the guest, and pass through
 * pv_poke_work() before it is back in user space. There the module sees how
 * far the relay loop has got: a call that has not been made yet is taken back,
 * and the result of an interrupted one is kept from the kernel's own restart
 * logic, for the module to decide what the guest gets.
 *
 * Should the kernel deliver a signal to the loop all the same, it finds no
 * stack (rsp is 0) and kills the process.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/ptrace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/fpu/api.h>
#include <asm/sigframe.h>
#include <asm/trapnr.h>
#include <asm/unistd.h>

#include "pv_loop.h"
#include "pv_vcpu.h"

/* The tty code looks at the mask: blocked, background jobs get EIO, not a stop. */
#define PV_TTY		(sigmask(SIGTTIN) | sigmask(SIGTTOU))

/* ---- pokes ------------------------------------------------------------------- */

struct pv_poke {
	refcount_t refs;		/* the vCPU, queued work */
	struct task_struct *task;
	struct callback_head work;
	atomic_t queued;
	wait_queue_entry_t wait;	/* on sighand->signalfd_wqh */
	wait_queue_head_t *whead;	/* NULL once the sighand is gone */
	u64 mask;			/* blocked by the guest */
	struct pv_sigacts *acts;	/* NULL: the vCPU is gone */
	u64 loop_ip;			/* 0: not in the loop yet */
	bool cancelled;
	struct rcu_head rcu;
};

static void pv_poke_put(struct pv_poke *p)
{
	if (refcount_dec_and_test(&p->refs)) {
		put_task_struct(p->task);
		kfree_rcu(p, rcu);
		module_put(THIS_MODULE);
	}
}

/* current->sighand->siglock held, or the result is only a hint. */
static u64 pv_sig_pending(void)
{
	return READ_ONCE(current->pending.signal.sig[0]) |
	       READ_ONCE(current->signal->shared_pending.signal.sig[0]);
}

/* Signals that are to interrupt the thread. */
static u64 pv_poke_want(const struct pv_poke *p)
{
	return ~READ_ONCE(p->mask) & ~READ_ONCE(p->acts->ignored);
}

/* Runs in the poked task on its way to user space, before signal handling. */
static void pv_poke_work(struct callback_head *work)
{
	struct pv_poke *p = container_of(work, struct pv_poke, work);
	struct pt_regs *regs = task_pt_regs(current);
	u64 off = regs->ip - p->loop_ip;
	long ax = regs->ax;
	bool wanted;

	atomic_set(&p->queued, 0);
	smp_mb__after_atomic();
	/* An exiting thread no longer keeps its vCPU alive. */
	if ((current->flags & PF_EXITING) || !p->acts)
		goto put;
	/* The sender wakes us first and queues the signal after, all under the lock. */
	spin_lock_irq(&current->sighand->siglock);
	wanted = pv_sig_pending() & pv_poke_want(p);
	spin_unlock_irq(&current->sighand->siglock);

	if (!p->loop_ip || !user_mode(regs))
		goto put;
	if (off <= PV_LOOP_CALL && !(off == 0 && ax < 0)) {
		/* A call is set up but not made. Go back to PV_IOC_RESUME. */
		if (wanted) {
			p->cancelled = true;
			regs->ax = __NR_ioctl;
			regs->di = regs->bx;
			regs->si = PV_IOC_RESUME;
			regs->dx = 0;
			regs->orig_ax = -1;
			regs->ip = p->loop_ip - 2;
		}
	} else if (off == PV_LOOP_CALLED && regs->orig_ax != -1) {
		switch (ax) {
		case -ERESTARTSYS:
		case -ERESTARTNOINTR:
		case -ERESTARTNOHAND:
		case -ERESTART_RESTARTBLOCK:
			if (wanted)
				regs->orig_ax = -1;	/* the kernel leaves the result alone */
			break;
		}
	}
put:
	pv_poke_put(p);
}

static void pv_poke(struct pv_poke *p)
{
	if (atomic_xchg(&p->queued, 1))
		return;
	refcount_inc(&p->refs);
	if (task_work_add(p->task, &p->work, TWA_SIGNAL)) {	/* exiting */
		atomic_set(&p->queued, 0);
		refcount_dec(&p->refs);		/* the vCPU still has one */
	}
}

/* Any signal was sent to the process. siglock and the queue's lock held. */
static int pv_poke_wake(wait_queue_entry_t *wait, unsigned int mode, int sync, void *key)
{
	struct pv_poke *p = container_of(wait, struct pv_poke, wait);

	if (key_to_poll(key) & POLLFREE) {
		list_del_init(&wait->entry);
		smp_store_release(&p->whead, NULL);	/* pairs with pv_poke_free() */
		return 0;
	}
	if (pv_poke_want(p))
		pv_poke(p);
	return 0;
}

static struct pv_poke *pv_poke_new(struct pv_sigacts *acts)
{
	struct pv_poke *p = kzalloc(sizeof(*p), GFP_KERNEL_ACCOUNT);

	if (!p)
		return NULL;
	__module_get(THIS_MODULE);
	refcount_set(&p->refs, 1);
	p->task = get_task_struct(current);
	init_task_work(&p->work, pv_poke_work);
	p->acts = acts;
	p->mask = ~0ULL;
	init_waitqueue_func_entry(&p->wait, pv_poke_wake);
	p->whead = &current->sighand->signalfd_wqh;
	add_wait_queue(p->whead, &p->wait);
	return p;
}

/*
 * The process may be gone already, and its sighand with it. Its memory is not
 * reused for something else within an RCU grace period, like in epoll.
 */
static void pv_poke_free(struct pv_poke *p)
{
	wait_queue_head_t *wh;

	rcu_read_lock();
	wh = smp_load_acquire(&p->whead);
	if (wh) {
		spin_lock_irq(&wh->lock);
		list_del_init(&p->wait.entry);
		spin_unlock_irq(&wh->lock);
	}
	rcu_read_unlock();
	WRITE_ONCE(p->acts, NULL);	/* work may still be queued */
	pv_poke_put(p);
}

/* ---- state ------------------------------------------------------------------- */

/* What the host thread should have blocked. */
static u64 pv_host_mask(const struct pv_vcpu *v)
{
	u64 tty = PV_TTY & ~(v->sig.mask | READ_ONCE(v->vm->acts->handled));

	return ~(SIG_KERNEL_ONLY_MASK | tty);
}

/* The mask or the handlers have changed. */
static void pv_signal_update(struct pv_vcpu *v)
{
	struct pv_sigstate *s = &v->sig;
	sigset_t host = { .sig = { pv_host_mask(v) } };

	WRITE_ONCE(s->poke->mask, s->mask);
	sigprocmask(SIG_SETMASK, &host, NULL);
}

int pv_signal_init(struct pv_vcpu *v, const struct pv_sigstate *parent)
{
	struct pv_sigstate *s = &v->sig;
	int i;

	if (!v->vm->acts) {
		v->vm->acts = kvzalloc(sizeof(*v->vm->acts), GFP_KERNEL_ACCOUNT);
		if (!v->vm->acts)
			return -ENOMEM;
		spin_lock_init(&v->vm->acts->lock);
	}
	s->fpbuf = kvzalloc(v->gfpu.uabi_size, GFP_KERNEL_ACCOUNT);
	s->poke = pv_poke_new(v->vm->acts);
	if (!s->fpbuf || !s->poke)
		return -ENOMEM;		/* pv_signal_free() comes with the vCPU */

	if (parent) {
		s->mask = parent->mask;
		s->alt_sp = parent->alt_sp;
		s->alt_size = parent->alt_size;
		s->alt_flags = parent->alt_flags;
	} else {
		s->mask = current->blocked.sig[0];
		s->alt_flags = SS_DISABLE;
		spin_lock_irq(&current->sighand->siglock);
		for (i = 0; i < _NSIG; i++) {
			struct k_sigaction *ka = &v->vm->acts->act[i];

			*ka = current->sighand->action[i];
			if (ka->sa.sa_handler == SIG_IGN || sig_kernel_ignore(i + 1))
				v->vm->acts->ignored |= sigmask(i + 1);
		}
		spin_unlock_irq(&current->sighand->siglock);
	}
	pv_signal_update(v);
	return 0;
}

void pv_signal_free(struct pv_vcpu *v)
{
	struct pv_sigstate *s = &v->sig;

	if (s->poke)
		pv_poke_free(s->poke);
	kvfree(s->fpbuf);
	s->poke = NULL;
	s->fpbuf = NULL;
}

struct pv_sigacts *pv_signal_copy_acts(struct pv_sigacts *acts)
{
	struct pv_sigacts *new = kvzalloc(sizeof(*new), GFP_KERNEL_ACCOUNT);

	if (!new)
		return NULL;
	spin_lock_init(&new->lock);
	spin_lock(&acts->lock);
	memcpy(new->act, acts->act, sizeof(new->act));
	new->handled = acts->handled;
	new->ignored = acts->ignored;
	spin_unlock(&acts->lock);
	return new;
}

void pv_signal_free_acts(struct pv_sigacts *acts)
{
	kvfree(acts);
}

bool pv_signal_resume(struct pv_vcpu *v, struct pt_regs *regs)
{
	struct pv_poke *p = v->sig.poke;
	bool cancelled = p->cancelled;

	p->loop_ip = regs->ip;
	p->cancelled = false;
	if (current->blocked.sig[0] != pv_host_mask(v))
		pv_signal_update(v);
	return cancelled;
}

/*
 * vm->threads is stable enough: a thread removes itself, then frees its vCPU.
 * Lock out the latter with the xarray's lock.
 */
static void pv_poke_others(struct pv_vcpu *v)
{
	struct pv_vcpu *other;
	unsigned long pid;

	xa_lock(&v->vm->threads);
	xa_for_each(&v->vm->threads, pid, other)
		if (other != v && other->sig.poke)
			pv_poke(other->sig.poke);
	xa_unlock(&v->vm->threads);
}

/* @acts->lock held. */
static void pv_signal_set_act(struct pv_sigacts *acts, int sig, const struct k_sigaction *ka)
{
	const u64 bit = sigmask(sig);
	const bool ign = ka->sa.sa_handler == SIG_IGN ||
			 (ka->sa.sa_handler == SIG_DFL && sig_kernel_ignore(sig));
	const bool handler = ka->sa.sa_handler != SIG_IGN && ka->sa.sa_handler != SIG_DFL;

	acts->act[sig - 1] = *ka;
	WRITE_ONCE(acts->handled, handler ? acts->handled | bit : acts->handled & ~bit);
	WRITE_ONCE(acts->ignored, ign ? acts->ignored | bit : acts->ignored & ~bit);
}

long pv_sys_rt_sigaction(struct pv_vcpu *v, u64 usig, u64 act, u64 oact, u64 size)
{
	struct pv_sigacts *acts = v->vm->acts;
	struct k_sigaction new = { }, old, *host;
	int sig = usig;
	bool handler;

	if (size != sizeof(sigset_t))
		return -EINVAL;
	if (act && copy_from_user(&new.sa, (void __user *)act, sizeof(new.sa)))
		return -EFAULT;
	if (sig < 1 || sig > _NSIG || (act && (sigmask(sig) & SIG_KERNEL_ONLY_MASK)))
		return -EINVAL;
	spin_lock(&acts->lock);
	old = acts->act[sig - 1];
	if (act) {
		handler = new.sa.sa_handler != SIG_DFL && new.sa.sa_handler != SIG_IGN;
		new.sa.sa_flags &= UAPI_SA_FLAGS;
		new.sa.sa_mask.sig[0] &= ~SIG_KERNEL_ONLY_MASK;
		if (!handler && (new.sa.sa_handler == SIG_IGN || sig_kernel_ignore(sig)))
			kernel_sigaction(sig, SIG_IGN);	/* forgets pending ones */
		pv_signal_set_act(acts, sig, &new);
		/*
		 * The kernel takes a signal with a handler for a default one. It
		 * is blocked, but SIGCHLD's settings matter when a child ends.
		 */
		spin_lock_irq(&current->sighand->siglock);
		host = &current->sighand->action[sig - 1];
		host->sa.sa_handler = handler ? SIG_DFL : new.sa.sa_handler;
		host->sa.sa_flags = new.sa.sa_flags & (SA_NOCLDSTOP | SA_NOCLDWAIT);
		spin_unlock_irq(&current->sighand->siglock);
	}
	spin_unlock(&acts->lock);
	if (act && (sigmask(sig) & PV_TTY)) {
		pv_signal_update(v);
		pv_poke_others(v);	/* they have to update their masks */
	}
	if (oact && copy_to_user((void __user *)oact, &old.sa, sizeof(old.sa)))
		return -EFAULT;
	return 0;
}

long pv_sys_rt_sigprocmask(struct pv_vcpu *v, u64 how, u64 set, u64 oset, u64 size)
{
	struct pv_sigstate *s = &v->sig;
	u64 old = s->mask, new;

	if (size != sizeof(sigset_t))
		return -EINVAL;
	if (set) {
		if (get_user(new, (u64 __user *)set))
			return -EFAULT;
		new &= ~SIG_KERNEL_ONLY_MASK;
		switch ((int)how) {
		case SIG_BLOCK: s->mask |= new; break;
		case SIG_UNBLOCK: s->mask &= ~new; break;
		case SIG_SETMASK: s->mask = new; break;
		default: return -EINVAL;
		}
		pv_signal_update(v);
	}
	if (oset && put_user(old, (u64 __user *)oset))
		return -EFAULT;
	return 0;
}

long pv_sys_rt_sigpending(struct pv_vcpu *v, u64 set, u64 size)
{
	if (size != sizeof(sigset_t))
		return -EINVAL;
	return put_user(pv_sig_pending() & v->sig.mask, (u64 __user *)set);
}

long pv_signal_temp_mask(struct pv_vcpu *v, u64 set, u64 size)
{
	struct pv_sigstate *s = &v->sig;
	u64 new;

	if (size != sizeof(sigset_t))
		return -EINVAL;
	if (get_user(new, (u64 __user *)set))
		return -EFAULT;
	s->saved_mask = s->mask;
	s->mask_saved = true;
	s->mask = new & ~SIG_KERNEL_ONLY_MASK;
	pv_signal_update(v);
	return 0;
}

void pv_signal_end_mask(struct pv_vcpu *v)
{
	v->sig.mask = v->sig.saved_mask;
	v->sig.mask_saved = false;
	pv_signal_update(v);
}

bool pv_signal_waiting(struct pv_vcpu *v)
{
	return pv_sig_pending() & pv_poke_want(v->sig.poke);
}

static bool pv_on_altstack(const struct pv_sigstate *s, u64 sp)
{
	return !(s->alt_flags & (SS_DISABLE | SS_AUTODISARM)) &&
	       sp > s->alt_sp && sp - s->alt_sp <= s->alt_size;
}

static void pv_get_altstack(const struct pv_sigstate *s, u64 sp, stack_t *ss)
{
	memset(ss, 0, sizeof(*ss));
	ss->ss_sp = (void __user *)s->alt_sp;
	ss->ss_size = s->alt_size;
	ss->ss_flags = s->alt_flags | (pv_on_altstack(s, sp) ? SS_ONSTACK : 0);
}

static long pv_set_altstack(struct pv_sigstate *s, u64 sp, const stack_t *ss, u64 min)
{
	u32 mode = ss->ss_flags & ~SS_AUTODISARM;

	if (pv_on_altstack(s, sp))
		return -EPERM;
	if (mode != 0 && mode != SS_ONSTACK && mode != SS_DISABLE)
		return -EINVAL;
	if (mode == SS_DISABLE) {
		s->alt_sp = s->alt_size = 0;
	} else {
		if (ss->ss_size < min)
			return -ENOMEM;
		s->alt_sp = (u64)ss->ss_sp;
		s->alt_size = ss->ss_size;
	}
	s->alt_flags = ss->ss_flags & ~SS_ONSTACK;
	return 0;
}

long pv_sys_sigaltstack(struct pv_vcpu *v, u64 uss, u64 uoss)
{
	stack_t ss, old;
	long ret;

	pv_get_altstack(&v->sig, v->rsp, &old);
	if (uss) {
		if (copy_from_user(&ss, (void __user *)uss, sizeof(ss)))
			return -EFAULT;
		ret = pv_set_altstack(&v->sig, v->rsp, &ss,
				      sizeof(struct rt_sigframe) + v->gfpu.uabi_size);
		if (ret)
			return ret;
	}
	if (uoss && copy_to_user((void __user *)uoss, &old, sizeof(old)))
		return -EFAULT;
	return 0;
}

/* ---- frames ------------------------------------------------------------------ */

static u64 pv_fp_features(struct pv_vcpu *v)
{
	return v->gfpu.fpstate->user_xfeatures & ~(u64)XFEATURE_MASK_PKRU;
}

static int pv_fp_save(struct pv_vcpu *v, u64 to)
{
	struct pv_sigstate *s = &v->sig;
	const u32 size = v->gfpu.uabi_size;
	struct _fpx_sw_bytes *sw = s->fpbuf + offsetof(struct fxregs_state, sw_reserved);
	const u32 magic2 = FP_XSTATE_MAGIC2;

	memset(s->fpbuf, 0, size);
	fpu_copy_guest_fpstate_to_uabi(&v->gfpu, s->fpbuf, size, pv_fp_features(v), 0);
	*sw = (struct _fpx_sw_bytes) {
		.magic1 = FP_XSTATE_MAGIC1,
		.extended_size = size + FP_XSTATE_MAGIC2_SIZE,
		.xfeatures = pv_fp_features(v),
		.xstate_size = size,
	};
	if (copy_to_user((void __user *)to, s->fpbuf, size) ||
	    copy_to_user((void __user *)(to + size), &magic2, sizeof(magic2)))
		return -EFAULT;
	return 0;
}

/* @from 0: the initial state. */
static int pv_fp_restore(struct pv_vcpu *v, u64 from)
{
	struct pv_sigstate *s = &v->sig;
	const u32 size = v->gfpu.uabi_size;
	struct xregs_state *x = s->fpbuf;
	struct _fpx_sw_bytes *sw = (void *)&x->i387.sw_reserved;
	u32 vpkru = 0;

	memset(x, 0, size);
	if (!from) {
		x->i387.cwd = 0x37f;
		x->i387.mxcsr = MXCSR_DEFAULT;
	} else {
		if (copy_from_user(x, (void __user *)from, sizeof(x->i387)))
			return -EFAULT;
		if (sw->magic1 == FP_XSTATE_MAGIC1 && sw->xstate_size == size &&
		    sw->extended_size == size + FP_XSTATE_MAGIC2_SIZE) {
			if (copy_from_user(x, (void __user *)from, size))
				return -EFAULT;
		} else {
			x->header.xfeatures = XFEATURE_MASK_FPSSE;
		}
		memset(x->i387.sw_reserved, 0, sizeof(x->i387.sw_reserved));
	}
	return fpu_copy_uabi_to_guest_fpstate(&v->gfpu, x, pv_fp_features(v), &vpkru);
}

static int pv_push_frame(struct pv_vcpu *v, int sig, const struct k_sigaction *ka,
			 const kernel_siginfo_t *info, const struct pv_run *fault)
{
	struct pv_sigstate *s = &v->sig;
	const u64 oldmask = s->mask_saved ? s->saved_mask : s->mask;
	struct rt_sigframe f = { };
	struct sigcontext *sc = &f.uc.uc_mcontext;
	u64 sp = v->rsp, fp, at;

	if (!(ka->sa.sa_flags & SA_RESTORER))
		return -EFAULT;
	if ((ka->sa.sa_flags & SA_ONSTACK) && !(s->alt_flags & SS_DISABLE) &&
	    !pv_on_altstack(s, sp))
		sp = s->alt_sp + s->alt_size;
	else
		sp -= 128;				/* red zone */
	fp = round_down(sp - v->gfpu.uabi_size - FP_XSTATE_MAGIC2_SIZE, 64);
	at = round_down(fp - sizeof(f), 16) - 8;
	/* Like the kernel: do not run off the alternate stack. */
	if (pv_on_altstack(s, v->rsp) && !pv_on_altstack(s, at))
		return -EFAULT;

	f.pretcode = (char __user *)ka->sa.sa_restorer;
	f.uc.uc_flags = UC_FP_XSTATE | UC_SIGCONTEXT_SS | UC_STRICT_RESTORE_SS;
	pv_get_altstack(s, v->rsp, &f.uc.uc_stack);
	f.uc.uc_sigmask.sig[0] = oldmask;
	*sc = (struct sigcontext) {
		.r8 = v->gpr.r8, .r9 = v->gpr.r9, .r10 = v->gpr.r10, .r11 = v->gpr.r11,
		.r12 = v->gpr.r12, .r13 = v->gpr.r13, .r14 = v->gpr.r14, .r15 = v->gpr.r15,
		.di = v->gpr.rdi, .si = v->gpr.rsi, .bp = v->gpr.rbp, .bx = v->gpr.rbx,
		.dx = v->gpr.rdx, .ax = v->gpr.rax, .cx = v->gpr.rcx, .sp = v->rsp,
		.ip = v->rip, .flags = v->rflags, .cs = __USER_CS, .ss = __USER_DS,
		.oldmask = oldmask, .fpstate = fp,
	};
	if (fault) {
		if (fault->exit == PV_EXIT_EXCEPTION) {
			sc->trapno = fault->vector;
			sc->err = fault->error_code;
		} else {
			sc->trapno = X86_TRAP_PF;
			sc->err = 4 | (fault->qual & 2) | (fault->qual & 4 ? 16 : 0);
			sc->cr2 = fault->addr;
		}
	}
	/* The kernel's siginfo is the first part of the one in user space. */
	BUILD_BUG_ON(sizeof(*info) > sizeof(f.info));
	memcpy(&f.info, info, sizeof(*info));

	if (pv_fp_save(v, fp) || copy_to_user((void __user *)at, &f, sizeof(f)) ||
	    pv_fp_restore(v, 0))
		return -EFAULT;

	v->gpr.rdi = sig;
	v->gpr.rsi = at + offsetof(struct rt_sigframe, info);
	v->gpr.rdx = at + offsetof(struct rt_sigframe, uc);
	v->gpr.rax = 0;
	v->rsp = at;
	v->rip = (u64)ka->sa.sa_handler;
	v->rflags &= ~(u64)(X86_EFLAGS_DF | X86_EFLAGS_RF | X86_EFLAGS_TF);
	v->dirty |= PV_HAS_RIP | PV_HAS_RSP | PV_HAS_RFLAGS;
	if (v->rip >= TASK_SIZE_MAX)
		return -EFAULT;

	if (s->alt_flags & SS_AUTODISARM) {
		s->alt_sp = s->alt_size = 0;
		s->alt_flags = SS_DISABLE;
	}
	s->mask_saved = false;
	s->mask |= ka->sa.sa_mask.sig[0];
	if (!(ka->sa.sa_flags & SA_NODEFER))
		s->mask |= sigmask(sig);
	pv_signal_update(v);
	return 0;
}

static void pv_signal_bad_frame(struct pv_vcpu *v, const char *what)
{
	pr_info_ratelimited(PV_NAME ": %s[%d]: bad signal frame (%s): rip 0x%llx rsp 0x%llx\n",
			    current->comm, task_pid_nr(current), what, v->rip, v->rsp);
	force_sig(SIGSEGV);
}

void pv_sys_rt_sigreturn(struct pv_vcpu *v)
{
	struct pv_sigstate *s = &v->sig;
	struct rt_sigframe f;
	const struct sigcontext *sc = &f.uc.uc_mcontext;

	if (copy_from_user(&f, (void __user *)(v->rsp - 8), sizeof(f)) ||
	    !__is_canonical_address(sc->ip, 48) || !__is_canonical_address(sc->sp, 48) ||
	    pv_fp_restore(v, (u64)sc->fpstate)) {
		pv_signal_bad_frame(v, "return");
		return;
	}
	v->gpr = (struct pv_regs) {
		.rax = sc->ax, .rcx = sc->cx, .rdx = sc->dx, .rbx = sc->bx,
		.rbp = sc->bp, .rsi = sc->si, .rdi = sc->di,
		.r8 = sc->r8, .r9 = sc->r9, .r10 = sc->r10, .r11 = sc->r11,
		.r12 = sc->r12, .r13 = sc->r13, .r14 = sc->r14, .r15 = sc->r15,
	};
	v->rip = sc->ip;
	v->rsp = sc->sp;
	v->rflags = pv_guest_rflags(sc->flags);
	v->dirty |= PV_HAS_RIP | PV_HAS_RSP | PV_HAS_RFLAGS;
	s->mask = f.uc.uc_sigmask.sig[0] & ~SIG_KERNEL_ONLY_MASK;
	pv_signal_update(v);
	pv_set_altstack(s, v->rsp, &f.uc.uc_stack, 0);	/* errors are ignored natively, too */
}

/* ---- delivery ---------------------------------------------------------------- */

static void pv_signal_restart(struct pv_vcpu *v, const struct k_sigaction *ka)
{
	struct pv_sigstate *s = &v->sig;

	if (!s->restart)
		return;
	if (!ka && s->restart == -ERESTART_RESTARTBLOCK) {
		s->restart = 0;
		s->resume_block = true;
		return;
	}
	if (ka && (s->restart == -ERESTARTNOHAND || s->restart == -ERESTART_RESTARTBLOCK ||
		   (s->restart == -ERESTARTSYS && !(ka->sa.sa_flags & SA_RESTART)))) {
		v->gpr.rax = -EINTR;
	} else {
		v->rip -= 2;		/* SYSCALL again; rax still has its number */
		v->dirty |= PV_HAS_RIP;
	}
	s->restart = 0;
}

/* The handler to call, which SA_RESETHAND removes at the same time. */
static bool pv_signal_get_act(struct pv_vcpu *v, int sig, struct k_sigaction *ka)
{
	struct pv_sigacts *acts = v->vm->acts;
	struct k_sigaction dfl = { };
	bool ret;

	spin_lock(&acts->lock);
	*ka = acts->act[sig - 1];
	ret = acts->handled & sigmask(sig);
	if (ret && (ka->sa.sa_flags & SA_ONESHOT)) {
		dfl = *ka;
		dfl.sa.sa_handler = SIG_DFL;
		pv_signal_set_act(acts, sig, &dfl);
	}
	spin_unlock(&acts->lock);
	return ret;
}

int pv_signal_deliver(struct pv_vcpu *v)
{
	struct pv_sigstate *s = &v->sig;
	u64 handled, ignored, rest;
	struct k_sigaction ka;
	kernel_siginfo_t info;
	enum pid_type type;
	sigset_t skip;
	int sig;

	while (pv_sig_pending() & ~s->mask) {
		handled = READ_ONCE(v->vm->acts->handled);
		ignored = READ_ONCE(v->vm->acts->ignored);
		skip.sig[0] = s->mask | ~(handled | ignored);
		spin_lock_irq(&current->sighand->siglock);
		sig = dequeue_signal(&skip, &info, &type);
		rest = pv_sig_pending() & ~s->mask & ~(handled | ignored | SIG_KERNEL_ONLY_MASK);
		spin_unlock_irq(&current->sighand->siglock);
		if (!sig) {
			if (!rest)
				break;
			/* The default action: kill or stop, in the kernel's hands. */
			skip.sig[0] = ~(rest | SIG_KERNEL_ONLY_MASK);
			sigprocmask(SIG_SETMASK, &skip, NULL);
			return -EINTR;
		}
		if (!pv_signal_get_act(v, sig, &ka))
			continue;		/* ignored, or no longer handled */
		pv_signal_restart(v, &ka);
		if (pv_push_frame(v, sig, &ka, &info, NULL)) {
			pv_signal_bad_frame(v, "delivery");
			return -EFAULT;
		}
	}
	pv_signal_restart(v, NULL);
	if (s->mask_saved) {
		pv_signal_end_mask(v);
		/* That may have unblocked something. */
		if (pv_signal_waiting(v)) {
			s->resume_block = false;
			return pv_signal_deliver(v);
		}
	}
	return 0;
}

static bool pv_mapped(u64 addr)
{
	bool ret;

	mmap_read_lock(current->mm);
	ret = vma_lookup(current->mm, addr);
	mmap_read_unlock(current->mm);
	return ret;
}

/* What the kernel makes of an exception; SIGSEGV with SI_KERNEL if not listed. */
static const struct { int sig, code; } pv_traps[32] = {
	[X86_TRAP_DE] = { SIGFPE, FPE_INTDIV },
	[X86_TRAP_DB] = { SIGTRAP, TRAP_TRACE },
	[X86_TRAP_BP] = { SIGTRAP, SI_KERNEL },
	[X86_TRAP_UD] = { SIGILL, ILL_ILLOPN },
	[X86_TRAP_MF] = { SIGFPE, FPE_FLTUNK },
	[X86_TRAP_AC] = { SIGBUS, BUS_ADRALN },
	[X86_TRAP_XF] = { SIGFPE, FPE_FLTUNK },
};

/* True if a handler of the guest takes it; the caller ends the process if not. */
static bool pv_fault_handler(struct pv_vcpu *v, const struct pv_run *run, int sig, int code)
{
	struct k_sigaction ka;
	kernel_siginfo_t info;

	/*
	 * Not for reads of execute-only memory: a program that survives them
	 * lets an attacker try as often as they like.
	 */
	if (run->exit != PV_EXIT_EXCEPTION && run->exit != PV_EXIT_MEMFAULT)
		return false;
	if ((v->sig.mask & sigmask(sig)) || !pv_signal_get_act(v, sig, &ka))
		return false;

	clear_siginfo(&info);
	info.si_signo = sig;
	info.si_code = code;
	if (run->exit == PV_EXIT_MEMFAULT || run->vector == X86_TRAP_PF) {
		info.si_code = pv_mapped(run->addr) ? SEGV_ACCERR : SEGV_MAPERR;
		info.si_addr = (void __user *)run->addr;
	} else if (code != SI_KERNEL) {
		info.si_addr = (void __user *)v->rip;
	}
	if (run->exit == PV_EXIT_EXCEPTION && run->vector == X86_TRAP_BP) {
		v->rip++;
		v->dirty |= PV_HAS_RIP;
	}
	return !pv_push_frame(v, sig, &ka, &info, run);
}

bool pv_signal_fault(struct pv_vcpu *v, const struct pv_run *run)
{
	int sig = SIGSEGV, code = SI_KERNEL;

	if (run->exit == PV_EXIT_EXCEPTION && pv_traps[run->vector & 31].sig) {
		sig = pv_traps[run->vector & 31].sig;
		code = pv_traps[run->vector & 31].code;
	}
	if (pv_fault_handler(v, run, sig, code))
		return true;
	pr_info_ratelimited(PV_NAME ": %s[%d]: guest stopped: exit %u vector %u reason %u addr 0x%llx rip 0x%llx rsp 0x%llx\n",
			    current->comm, task_pid_nr(current), run->exit, run->vector,
			    run->exit_reason, run->addr, v->rip, v->rsp);
	force_sig(sig);
	return false;
}

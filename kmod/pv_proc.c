// SPDX-License-Identifier: GPL-2.0
/*
 * Processes started by a program in the guest stay in the guest.
 *
 * fork: the child begins as a copy of the parent's host thread, inside the
 * relay loop and with the parent's vCPU fd. Its first PV_IOC_RESUME is
 * recognised by the different mm: it gets a VM and a vCPU of its own, set up
 * from what the parent put aside before the fork.
 *
 * exec: a binfmt handler starts pv-run instead of the program, as if it were
 * a script's interpreter. This happens in the kernel, so the guest has no say
 * in it, and pv-run gets its options from here.
 */
#include <linux/kernel.h>
#include <linux/binfmts.h>
#include <linux/elf.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <asm/fpu/api.h>
#include <asm/unistd.h>

#include "pv_vcpu.h"

/* Children that died before they asked for their state leave it behind. */
#define PV_MAX_FORKS	256

static LIST_HEAD(pv_managed);
static DEFINE_SPINLOCK(pv_managed_lock);

/* ---- fork ------------------------------------------------------------------ */

struct pv_fork {
	struct list_head node;
	u64 id;
	struct pv_regs gpr;
	u64 rip, rsp, rflags, fs_base, gs_base;
	enum pv_xom_mode xom;
	struct maple_tree xo;
	struct file *runner;
	struct pv_sigstate sig;		/* a copy; with its own acts */
	unsigned int fpu_size;
	u8 fpu[] __aligned(64);
};

static void pv_fork_free(struct pv_fork *f)
{
	mtree_destroy(&f->xo);
	if (f->runner)
		fput(f->runner);
	kvfree(f->sig.acts);
	kvfree(f);
}

static struct pv_fork *pv_fork_take(struct pv_vcpu *v, u64 id)
{
	struct pv_fork *f, *found = NULL;

	spin_lock(&v->fork_lock);
	list_for_each_entry(f, &v->forks, node) {
		if (f->id == id) {
			found = f;
			list_del(&f->node);
			v->nr_forks--;
			break;
		}
	}
	spin_unlock(&v->fork_lock);
	return found;
}

static int pv_fork_prepare(struct pv_vcpu *v, u64 flags, u64 stack, u64 tls)
{
	const unsigned int size = v->gfpu.fpstate->size;
	struct pv_fork *f, *old = NULL;
	int ret;

	f = kvzalloc(struct_size(f, fpu, size), GFP_KERNEL_ACCOUNT);
	if (!f)
		return -ENOMEM;
	mt_init(&f->xo);
	ret = mtree_dup(&v->vm->xo, &f->xo, GFP_KERNEL);
	if (ret) {
		kvfree(f);
		return ret;
	}
	f->sig = v->sig;
	f->sig.acts = kvmemdup(v->sig.acts, sizeof(*v->sig.acts), GFP_KERNEL_ACCOUNT);
	if (!f->sig.acts) {
		pv_fork_free(f);
		return -ENOMEM;
	}
	f->gpr = v->gpr;
	f->gpr.rax = 0;
	f->rip = v->rip;
	f->rsp = stack ?: v->rsp;
	f->rflags = v->rflags;
	f->fs_base = flags & CLONE_SETTLS ? tls : v->fs_base;
	f->gs_base = v->gs_base;
	f->xom = v->vm->xom;
	f->runner = get_file(v->vm->runner);
	f->fpu_size = size;
	memcpy(f->fpu, &v->gfpu.fpstate->regs, size);	/* saved: the guest is not running */

	spin_lock(&v->fork_lock);
	f->id = ++v->fork_id;
	list_add_tail(&f->node, &v->forks);
	if (v->nr_forks >= PV_MAX_FORKS) {
		old = list_first_entry(&v->forks, struct pv_fork, node);
		list_del(&old->node);
	} else {
		v->nr_forks++;
	}
	spin_unlock(&v->fork_lock);
	if (old)
		pv_fork_free(old);
	return 0;
}

void pv_fork_failed(struct pv_vcpu *v)
{
	struct pv_fork *f = pv_fork_take(v, v->fork_id);

	if (f)
		pv_fork_free(f);
}

void pv_fork_drop_all(struct pv_vcpu *v)
{
	struct pv_fork *f, *n;

	list_for_each_entry_safe(f, n, &v->forks, node)
		pv_fork_free(f);
}

static bool pv_fork_refuse(struct pv_vcpu *v, long err)
{
	v->gpr.rax = err;
	return false;
}

/*
 * vfork() and posix_spawn() share the address space until exec. Here the
 * child gets a copy, and the parent still waits. What the child writes is then
 * lost to the parent; posix_spawn() reports a failed exec as exit status 127,
 * as POSIX allows.
 */
bool pv_relay_fork(struct pv_vcpu *v, struct pv_call *call)
{
	u64 flags = SIGCHLD, stack = 0, ptid = 0, ctid = 0, tls = 0;
	int ret;

	switch ((u32)v->gpr.rax) {
	case __NR_clone:
		flags = lower_32_bits(v->gpr.rdi);
		stack = v->gpr.rsi;
		ptid = v->gpr.rdx;
		ctid = v->gpr.r10;
		tls = v->gpr.r8;
		break;
	case __NR_vfork:
		flags |= CLONE_VFORK | CLONE_VM;
		break;
	}
	/* Threads, or processes that share our fd. */
	if ((flags & (CLONE_VM | CLONE_VFORK)) == CLONE_VM ||
	    (flags & (CLONE_THREAD | CLONE_SIGHAND | CLONE_FILES)))
		return pv_fork_refuse(v, -ENOSYS);
	if (stack >= TASK_SIZE_MAX || ((flags & CLONE_SETTLS) && tls >= TASK_SIZE_MAX))
		return pv_fork_refuse(v, -EPERM);
	ret = pv_fork_prepare(v, flags, stack, tls);
	if (ret)
		return pv_fork_refuse(v, ret);

	/* The host thread has no stack, and its FS base is not the guest's. */
	*call = (struct pv_call) {
		.nr = __NR_clone,
		.arg = { flags & ~(u64)(CLONE_VM | CLONE_SETTLS), 0, ptid, ctid, 0 },
	};
	v->pending = PV_PENDING_FORK;
	return true;
}

int pv_fork_child(struct pv_vcpu *parent, u64 id, struct pv_call *call)
{
	struct pv_fork *f = pv_fork_take(parent, id);
	struct pv_vcpu *v;
	struct pv_vm *vm;
	int ret;

	if (!f)
		return -ESRCH;
	vm = pv_vm_new();
	if (IS_ERR(vm)) {
		ret = PTR_ERR(vm);
		if (ret != -EINTR)
			goto free;
		/* Any signal interrupts mmu_notifier_register(): try again after it. */
		spin_lock(&parent->fork_lock);
		list_add_tail(&f->node, &parent->forks);
		parent->nr_forks++;
		spin_unlock(&parent->fork_lock);
		return -ERESTARTNOINTR;
	}
	vm->xom = f->xom;
	ret = mtree_dup(&f->xo, &vm->xo, GFP_KERNEL);
	if (ret)
		goto put_vm;
	pv_vm_inherit(vm, f->runner);

	v = pv_vcpu_new(vm);
	if (IS_ERR(v)) {
		ret = PTR_ERR(v);
		goto put_vm;
	}
	v->gpr = f->gpr;
	v->rip = f->rip;
	v->rsp = f->rsp;
	v->rflags = f->rflags;
	v->fs_base = f->fs_base;
	v->gs_base = f->gs_base;
	v->dirty = PV_DIRTY_ALL;
	ret = -EINVAL;
	if (WARN_ON_ONCE(v->gfpu.fpstate->size != f->fpu_size))
		goto free_vcpu;
	memcpy(&v->gfpu.fpstate->regs, f->fpu, f->fpu_size);
	ret = pv_signal_init(v, &f->sig);
	if (ret)
		goto free_vcpu;
	v->fd = parent->fd;
	v->managed = true;
	v->pending = PV_PENDING_CHILD_DUP;

	/* Let the loop move the new vCPU to the number it knows. */
	ret = pv_vcpu_getfd(v);
	if (ret < 0)
		goto free_vcpu;
	v->tmp_fd = ret;
	*call = (struct pv_call) {
		.nr = __NR_dup3,
		.arg = { v->tmp_fd, v->fd, O_CLOEXEC },
	};
	ret = 0;
	goto put_vm;

free_vcpu:
	pv_vcpu_free(v);
put_vm:
	pv_vm_put(vm);		/* the vCPU has its own reference */
free:
	pv_fork_free(f);
	return ret;
}

/* ---- exec ------------------------------------------------------------------ */

void pv_vm_inherit(struct pv_vm *vm, struct file *runner)
{
	vm->runner = get_file(runner);
	spin_lock(&pv_managed_lock);
	list_add(&vm->node, &pv_managed);
	spin_unlock(&pv_managed_lock);
}

int pv_vm_manage(struct pv_vm *vm)
{
	struct file *runner;

	if (vm->runner)
		return 0;
	runner = open_exec("/proc/self/exe");
	if (IS_ERR(runner))
		return PTR_ERR(runner);
	exe_file_allow_write_access(runner);	/* denied again for each exec */
	pv_vm_inherit(vm, runner);
	fput(runner);
	return 0;
}

void pv_vm_unmanage(struct pv_vm *vm)
{
	if (!vm->runner)
		return;
	spin_lock(&pv_managed_lock);
	list_del(&vm->node);
	spin_unlock(&pv_managed_lock);
	fput(vm->runner);
}

/* The VM of the current process. The exec keeps it alive until it succeeds. */
static struct pv_vm *pv_current_vm(void)
{
	struct pv_vm *vm;

	if (!current->mm || list_empty_careful(&pv_managed))
		return NULL;
	spin_lock(&pv_managed_lock);
	list_for_each_entry(vm, &pv_managed, node) {
		if (vm->mm == current->mm) {
			spin_unlock(&pv_managed_lock);
			return vm;
		}
	}
	spin_unlock(&pv_managed_lock);
	return NULL;
}

static int pv_push_arg(struct linux_binprm *bprm, const char *arg)
{
	int ret = copy_string_kernel(arg, bprm);

	if (!ret)
		bprm->argc++;
	return ret;
}

/*
 * Runs first for every exec in the system. Scripts are left to binfmt_script,
 * which comes back here with the interpreter.
 */
static int pv_load_binary(struct linux_binprm *bprm)
{
	static const char * const modes[] = {
		[PV_XOM_OFF] = "--xom=off",
		[PV_XOM_LOG] = "--xom=log",
		[PV_XOM_ENFORCE] = "--xom=enforce",
	};
	const struct elfhdr *eh = (const struct elfhdr *)bprm->buf;
	struct pv_vm *vm = pv_current_vm();
	struct file *file;
	char mask[40];
	int ret;

	if (!vm || vm->exec_bprm == bprm)	/* this is pv-run itself */
		return -ENOEXEC;
	if (memcmp(eh->e_ident, ELFMAG, SELFMAG))
		return -ENOEXEC;
	/* -ENOEXEC would hand a 32-bit program to the next handler. */
	if (eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_machine != EM_X86_64)
		return -EACCES;
	if (bprm->interp_flags & BINPRM_FLAGS_PATH_INACCESSIBLE)
		return -ENOENT;

	/*
	 * pv-run --xom=MODE --sigmask=HEX --exec PATH, followed by argv as it
	 * is. The host thread's own mask has the signals with handlers in it.
	 */
	snprintf(mask, sizeof(mask), "--sigmask=%llx", vm->exec_mask);
	ret = pv_push_arg(bprm, bprm->interp);
	if (!ret)
		ret = pv_push_arg(bprm, "--exec");
	if (!ret)
		ret = pv_push_arg(bprm, mask);
	if (!ret)
		ret = pv_push_arg(bprm, modes[vm->xom]);
	if (!ret)
		ret = pv_push_arg(bprm, "pv-run");
	if (ret)
		return ret;

	file = file_clone_open(vm->runner);
	if (IS_ERR(file))
		return PTR_ERR(file);
	ret = exe_file_deny_write_access(file);
	if (ret) {
		fput(file);
		return ret;
	}
	bprm->interpreter = file;
	vm->exec_bprm = bprm;
	return 0;
}

static struct linux_binfmt pv_binfmt = {
	.module = THIS_MODULE,
	.load_binary = pv_load_binary,
};

int pv_proc_init(void)
{
	insert_binfmt(&pv_binfmt);
	return 0;
}

void pv_proc_exit(void)
{
	unregister_binfmt(&pv_binfmt);
}

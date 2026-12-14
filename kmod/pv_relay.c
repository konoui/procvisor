// SPDX-License-Identifier: GPL-2.0
/*
 * System calls of a program that runs entirely in the guest (pv-run).
 *
 * The module cannot make system calls itself, so it hands each one to a small
 * loop in user space (see PV_IOC_RESUME) that executes it on the process's
 * host thread. That loop keeps its state in registers, and its code page is
 * read-only and sealed. So pointers need no checking here: the kernel can
 * only write where the program itself may, wherever in the arguments the
 * pointer is. What is left to decide:
 *  - what would run the program's code outside the VM is refused (ENOSYS);
 *    processes are continued in a VM of their own, see pv_proc.c;
 *  - what writes to memory regardless of permissions is refused, as that
 *    includes the loop's code;
 *  - what acts on the host thread instead of the guest is emulated.
 */
#include <linux/kernel.h>
#include <linux/fdtable.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/err.h>
#include <linux/magic.h>
#include <linux/mman.h>
#include <uapi/linux/shm.h>
#include <linux/mm.h>
#include <linux/prctl.h>
#include <linux/sched.h>
#include <linux/signal.h>
#include <linux/uaccess.h>
#include <asm/prctl.h>
#include <asm/unistd.h>

#include "pv_vcpu.h"

static long pv_relay_arch_prctl(struct pv_vcpu *v, u64 code, u64 addr)
{
	u64 __user *uaddr = (u64 __user *)addr;

	switch (code) {
	case ARCH_SET_FS:
	case ARCH_SET_GS:
		if (addr >= TASK_SIZE_MAX)
			return -EPERM;
		if (code == ARCH_SET_FS) {
			v->fs_base = addr;
			v->dirty |= PV_HAS_FS;
		} else {
			v->gs_base = addr;
			v->dirty |= PV_HAS_GS;
		}
		return 0;
	case ARCH_GET_FS:
		return put_user(v->fs_base, uaddr);
	case ARCH_GET_GS:
		return put_user(v->gs_base, uaddr);
	default:
		return -EINVAL;		/* shadow stacks etc. would apply to the host thread */
	}
}

/*
 * /proc/<pid>/mem writes to a process without regard for page permissions.
 * Look at what was opened, not at the path: links, directory fds and bind
 * mounts lead there too.
 */
static long pv_relay_check_open(long fd)
{
	struct file *file;
	bool mem;

	if (fd < 0)
		return fd;
	file = fget_raw(fd);
	if (!file)
		return fd;
	mem = file_inode(file)->i_sb->s_magic == PROC_SUPER_MAGIC &&
	      S_ISREG(file_inode(file)->i_mode) &&
	      !strcmp(file->f_path.dentry->d_name.name, "mem");
	fput(file);
	if (!mem)
		return fd;
	close_fd(fd);
	return -EACCES;
}

/*
 * Execute-only memory: what the guest wants executable but not writable is
 * PROT_NONE in the process's own page tables. The kernel, acting for the
 * guest, then gets EFAULT for it like for any other unmapped address.
 */
static bool pv_wants_xo(struct pv_vcpu *v, u64 prot)
{
	return v->vm->xom && (prot & PROT_EXEC) && !(prot & PROT_WRITE);
}

/* A mapping call succeeded; its arguments are still in v->gpr. */
static int pv_relay_mapped(struct pv_vcpu *v, u64 result)
{
	u64 addr = v->gpr.rdi, len = v->gpr.rsi, new_len = v->gpr.rdx;
	bool xo;
	int ret;

	switch ((u32)v->gpr.rax) {
	case __NR_mmap:
		return pv_vm_set_xo(v->vm, result, len, pv_wants_xo(v, v->gpr.rdx));
	case __NR_mprotect:
		return pv_vm_set_xo(v->vm, addr, len, pv_wants_xo(v, v->gpr.rdx));
	case __NR_munmap:
		return pv_vm_set_xo(v->vm, addr, len, false);
	case __NR_mremap:
		xo = pv_vm_is_xo(v->vm, addr);
		ret = 0;
		if (!(v->gpr.r10 & MREMAP_DONTUNMAP))
			ret = pv_vm_set_xo(v->vm, addr, len, false);
		return ret ?: pv_vm_set_xo(v->vm, result, new_len, xo);
	}
	return 0;
}

static bool pv_relay_done(struct pv_vcpu *v, long ret)
{
	v->pending = PV_PENDING_NONE;
	v->gpr.rax = ret;
	return false;
}

/*
 * Calls that wait with another signal mask. The mask of the host thread is the
 * module's business, so the kernel gets the call without one.
 */
static bool pv_relay_with_mask(struct pv_vcpu *v, struct pv_call *call, u64 set, u64 size)
{
	long ret = pv_signal_temp_mask(v, set, size);

	if (ret)
		return pv_relay_done(v, ret);
	if (pv_signal_waiting(v)) {		/* do not even start to wait */
		v->sig.restart = -ERESTARTNOHAND;
		v->pending = PV_PENDING_NONE;
		return false;
	}
	return true;
}

static bool pv_relay_pass(struct pv_vcpu *v, struct pv_call *call, enum pv_pending pending)
{
	*call = (struct pv_call) {
		.nr = (u32)v->gpr.rax,
		.arg = { v->gpr.rdi, v->gpr.rsi, v->gpr.rdx, v->gpr.r10, v->gpr.r8, v->gpr.r9 },
	};
	v->pending = pending;
	return true;
}

/* close_range() that leaves our fd out: first below it, then above. */
static bool pv_relay_close_above(struct pv_vcpu *v, struct pv_call *call)
{
	if (v->fd >= v->close_hi)
		return pv_relay_done(v, 0);
	*call = (struct pv_call) {
		.nr = __NR_close_range,
		.arg = { v->fd + 1, v->close_hi, v->close_flags },
	};
	v->pending = PV_PENDING_CLOSE_ABOVE;
	return true;
}

static bool pv_relay_close_range(struct pv_vcpu *v, struct pv_call *call)
{
	u32 lo = v->gpr.rdi, hi = v->gpr.rsi, fd = v->fd;

	if (lo > hi || fd < lo || fd > hi)
		return pv_relay_pass(v, call, PV_PENDING_RESULT);
	v->close_hi = hi;
	v->close_flags = v->gpr.rdx;
	if (lo == fd)
		return pv_relay_close_above(v, call);
	pv_relay_pass(v, call, PV_PENDING_CLOSE_RANGE);
	call->arg[1] = fd - 1;
	return true;
}

bool pv_relay_begin(struct pv_vcpu *v, struct pv_call *call)
{
	u64 a = v->gpr.rdi, b = v->gpr.rsi;
	u32 nr = v->gpr.rax;
	u64 set[2];

	if (nr & ~0x3fffffffU)		/* negative, or the x32 ABI */
		return pv_relay_done(v, -ENOSYS);

	switch (nr) {
	case __NR_clone:
	case __NR_fork:
	case __NR_vfork:
		return pv_relay_fork(v, call);
	case __NR_execve:
	case __NR_execveat:
		WRITE_ONCE(v->vm->exec_bprm, NULL);	/* see pv_load_binary() */
		v->vm->exec_mask = v->sig.mask;
		break;

	case __NR_clone3:		/* glibc falls back to clone */
	/* Write without regard for page permissions, or open files unseen. */
	case __NR_ptrace:
	case __NR_io_uring_setup:
	/*
	 * Would not work: rseq is updated only when the host thread returns to
	 * user space, the EPT fault path cannot wait for userfaultfd, and the
	 * guest has no protection keys, shadow stack or LDT.
	 */
	case __NR_rseq:
	case __NR_userfaultfd:
	case __NR_pkey_alloc:
	case __NR_pkey_free:
	case __NR_pkey_mprotect:
	case __NR_map_shadow_stack:
	case __NR_modify_ldt:
		return pv_relay_done(v, -ENOSYS);

	case __NR_arch_prctl:
		return pv_relay_done(v, pv_relay_arch_prctl(v, a, b));
	case __NR_prctl:
		/* Either would hit the relay loop: its system calls, its memory. */
		if (a == PR_SET_SYSCALL_USER_DISPATCH || a == PR_SET_MM)
			return pv_relay_done(v, -EINVAL);
		break;
	case __NR_mmap:
	case __NR_mprotect:
	case __NR_munmap:
	case __NR_mremap:
		if (!v->vm->xom)
			break;
		/* Since 6.17 one call can move several mappings, code and data. */
		if (nr == __NR_mremap && !pv_vm_xo_uniform(v->vm, v->gpr.rdi, v->gpr.rsi))
			return pv_relay_done(v, -EFAULT);
		pv_relay_pass(v, call, PV_PENDING_MAP);
		if ((nr == __NR_mmap || nr == __NR_mprotect) && pv_wants_xo(v, v->gpr.rdx))
			call->arg[2] = PROT_NONE;
		return true;

	/*
	 * Another process may be pv-run, not yet in its VM: its memory is off
	 * limits.
	 */
	case __NR_process_vm_readv:
	case __NR_process_vm_writev:
		if ((pid_t)a != task_tgid_vnr(current))
			return pv_relay_done(v, -EPERM);
		break;

	case __NR_shmat:
		/* Not tracked: would be readable code, or lie over execute-only memory. */
		if (v->vm->xom && (v->gpr.rdx & (SHM_EXEC | SHM_REMAP)))
			return pv_relay_done(v, -EINVAL);
		break;

	/* Signals: see pv_signal.c. */
	case __NR_rt_sigaction:
		return pv_relay_done(v, pv_sys_rt_sigaction(v, a, b, v->gpr.rdx, v->gpr.r10));
	case __NR_rt_sigprocmask:
		return pv_relay_done(v, pv_sys_rt_sigprocmask(v, a, b, v->gpr.rdx, v->gpr.r10));
	case __NR_sigaltstack:
		return pv_relay_done(v, pv_sys_sigaltstack(v, a, b));
	case __NR_rt_sigreturn:
		pv_sys_rt_sigreturn(v);
		v->pending = PV_PENDING_NONE;
		return false;
	case __NR_rt_sigsuspend:
		if (!pv_relay_with_mask(v, call, a, b))
			return false;
		*call = (struct pv_call) { .nr = __NR_pause };
		v->pending = PV_PENDING_RESULT;
		return true;
	case __NR_ppoll:
		if (!v->gpr.r10)
			break;
		if (!pv_relay_with_mask(v, call, v->gpr.r10, v->gpr.r8))
			return false;
		pv_relay_pass(v, call, PV_PENDING_RESULT);
		call->arg[3] = 0;
		return true;
	case __NR_epoll_pwait:
	case __NR_epoll_pwait2:
		if (!v->gpr.r8)
			break;
		if (!pv_relay_with_mask(v, call, v->gpr.r8, v->gpr.r9))
			return false;
		pv_relay_pass(v, call, PV_PENDING_RESULT);
		call->arg[4] = 0;
		return true;
	case __NR_pselect6:
		if (!v->gpr.r9)
			break;
		if (copy_from_user(set, (void __user *)v->gpr.r9, sizeof(set)))
			return pv_relay_done(v, -EFAULT);
		if (set[0] && !pv_relay_with_mask(v, call, set[0], set[1]))
			return false;
		pv_relay_pass(v, call, PV_PENDING_RESULT);
		call->arg[5] = 0;
		return true;
	case __NR_io_pgetevents:
		if (v->gpr.r9)
			return pv_relay_done(v, -ENOSYS);
		break;

	case __NR_open:
	case __NR_openat:
	case __NR_openat2:
	case __NR_creat:
	case __NR_open_by_handle_at:
	case __NR_open_tree:
		return pv_relay_pass(v, call, PV_PENDING_OPEN);

	/* The vCPU fd does not exist for the guest, nor do procvisor's ioctls:
	   they would run code of its choice in a VM of its own making. */
	case __NR_ioctl:
		if (_IOC_TYPE((u32)b) == PV_IOC_MAGIC)
			return pv_relay_done(v, -ENOTTY);
		fallthrough;
	case __NR_close:
	case __NR_dup:
	case __NR_fcntl:
		if ((int)a == v->fd)
			return pv_relay_done(v, -EBADF);
		break;
	case __NR_dup2:
	case __NR_dup3:
		if ((int)a == v->fd || (int)b == v->fd)
			return pv_relay_done(v, -EBADF);
		break;
	case __NR_close_range:
		return pv_relay_close_range(v, call);
	}
	return pv_relay_pass(v, call, PV_PENDING_RESULT);
}

bool pv_relay_repeatable(const struct pv_vcpu *v)
{
	switch ((u32)v->gpr.rax) {
	case __NR_epoll_wait:
	case __NR_epoll_pwait:
	case __NR_epoll_pwait2:
	case __NR_semop:
	case __NR_semtimedop:
		return true;
	}
	return false;
}

bool pv_relay_interrupted(struct pv_vcpu *v, long result, bool cancelled)
{
	switch (v->pending) {
	case PV_PENDING_CLOSE_ABOVE:
	case PV_PENDING_CHILD_DUP:
	case PV_PENDING_CHILD_CLOSE:
		return true;		/* these do not wait: the signal can */
	case PV_PENDING_FORK:
		pv_fork_failed(v);
		break;
	default:
		break;
	}
	v->pending = PV_PENDING_NONE;
	/* A signal that comes before ppoll() and the like interrupts them, too. */
	v->sig.restart = !cancelled ? result :
			 v->sig.mask_saved ? -ERESTARTNOHAND : -ERESTARTNOINTR;
	return false;
}

bool pv_relay_end(struct pv_vcpu *v, long result, struct pv_call *call)
{
	/* An interrupted call keeps its mask until the handler has been set up. */
	if (v->sig.mask_saved && result != -EINTR)
		pv_signal_end_mask(v);
	switch (v->pending) {
	case PV_PENDING_OPEN:
		return pv_relay_done(v, pv_relay_check_open(result));
	case PV_PENDING_CLOSE_RANGE:
		if (!result)
			return pv_relay_close_above(v, call);
		return pv_relay_done(v, result);
	case PV_PENDING_FORK:
		if (result < 0)
			pv_fork_failed(v);
		return pv_relay_done(v, result);
	case PV_PENDING_CHILD_DUP:
		*call = (struct pv_call) { .nr = __NR_close, .arg = { v->tmp_fd } };
		v->pending = PV_PENDING_CHILD_CLOSE;
		return true;
	case PV_PENDING_CHILD_CLOSE:
		return pv_relay_done(v, 0);
	case PV_PENDING_MAP:
		if (!IS_ERR_VALUE(result) && pv_relay_mapped(v, result))
			result = -ENOMEM;
		return pv_relay_done(v, result);
	default:
		return pv_relay_done(v, result);
	}
}

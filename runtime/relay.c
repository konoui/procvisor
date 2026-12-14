// SPDX-License-Identifier: GPL-2.0
/*
 * The guest's system calls. Most go to the kernel as they are, with the
 * runtime's memory closed by its protection key. Handled here:
 *  - what would run the program's code outside the VM: refused (ENOSYS);
 *  - what could change or reach the runtime despite the key: refused;
 *  - what acts on this host thread instead of the guest: emulated.
 */
#include <asm/prctl.h>
#include <linux/close_range.h>
#include <linux/fcntl.h>
#include <linux/magic.h>
#include <linux/mman.h>
#include <linux/prctl.h>
#include <linux/shm.h>
#include <linux/stat.h>
#include <linux/uio.h>
#include <asm/statfs.h>

#include "rt.h"

/* linux/signal.h drags in too much; the kernel's struct sigaction. */
struct k_sigaction {
	u64 handler, flags, restorer, mask;
};
#define K_SIG_IGN	1	/* 0 is SIG_DFL */

/* Does [addr, addr + len), rounded out to pages, touch the runtime? */
static int hits_runtime(u64 addr, u64 len)
{
	u64 end;

	addr = PG_DOWN(addr);
	if (__builtin_add_overflow(addr, len, &end) || end > -PG)
		end = -PG;
	end = PG_UP(end + (len == 0));
	return addr < (u64)rt_end && end > (u64)rt_start;
}

/*
 * Copies between the runtime and an address given by the guest. The kernel
 * does them, so a bad address is an error and not our crash; it ignores the
 * protection key here, hence the explicit check.
 */
static long guest_copy(long nr, void *mine, u64 addr, size_t n)
{
	struct iovec l = { mine, n }, r = { (void *)addr, n };

	if (hits_runtime(addr, n))
		return -EFAULT;
	return rt_syscall(nr, SYS(getpid), (long)&l, 1, (long)&r, 1, 0) == (long)n ? 0 : -EFAULT;
}

static long from_guest(void *to, u64 addr, size_t n)
{
	return guest_copy(__NR_process_vm_readv, to, addr, n);
}

static long to_guest(u64 addr, void *from, size_t n)
{
	return guest_copy(__NR_process_vm_writev, from, addr, n);
}

static long pass(const struct pv_vcpu_regs *r)
{
	return rt_guest_syscall(r, rt_pkru_closed, rt_pkru_open);
}

/* ---- individual calls --------------------------------------------------- */

static long do_arch_prctl(struct pv_vcpu_regs *r)
{
	u64 addr = r->rsi;

	switch (r->rdi) {
	case ARCH_SET_FS:
	case ARCH_SET_GS:
		if (addr >> 47)
			return -EPERM;
		if (r->rdi == ARCH_SET_FS)
			r->fs_base = addr;
		else
			r->gs_base = addr;
		return 0;
	case ARCH_GET_FS:
		return to_guest(addr, &r->fs_base, 8);
	case ARCH_GET_GS:
		return to_guest(addr, &r->gs_base, 8);
	default:
		return -EINVAL;		/* shadow stacks etc. would apply to the host thread */
	}
}

/* Handlers would run outside the VM. Ignoring and resetting is fine. */
static long do_sigaction(const struct pv_vcpu_regs *r)
{
	struct k_sigaction act, old;
	long ret;

	if (r->r10 != 8)
		return -EINVAL;
	if (r->rsi) {
		if (from_guest(&act, r->rsi, sizeof(act)))
			return -EFAULT;
		if (act.handler > K_SIG_IGN)
			return -ENOSYS;
	}
	ret = SYS(rt_sigaction, r->rdi, r->rsi ? &act : 0, r->rdx ? &old : 0, 8);
	if (!ret && r->rdx)
		ret = to_guest(r->rdx, &old, sizeof(old));
	return ret;
}

/*
 * /proc/<pid>/mem writes to a process without regard for protection keys or
 * page permissions. Look at what was opened, not at the path: links and
 * directory fds lead there too.
 */
static long check_opened(long fd)
{
	char link[24] = "/proc/self/fd/", target[256];
	char num[12];
	struct statfs sfs;
	int n = 0, i = 14;
	long len, v = fd;

	if (fd < 0)
		return fd;
	if (!SYS(fstatfs, fd, &sfs) && sfs.f_type != PROC_SUPER_MAGIC)
		return fd;
	do
		num[n++] = '0' + v % 10;
	while (v /= 10);
	while (n)
		link[i++] = num[--n];
	link[i] = 0;
	len = SYS(readlinkat, AT_FDCWD, link, target, sizeof(target));
	if (len < 4 || len == sizeof(target) ||
	    (target[len - 4] == '/' && target[len - 3] == 'm' && target[len - 2] == 'e' &&
	     target[len - 1] == 'm')) {
		SYS(close, fd);
		return -EACCES;
	}
	return fd;
}

/* /proc/self/exe is pv-run; tell the program its own path. */
static long do_readlink(const struct pv_vcpu_regs *r, u64 path, u64 buf, u64 size)
{
	static const char self[] = "/proc/self/exe";
	char p[sizeof(self)];
	size_t n = rt_strlen(rt_exe_path);

	if (from_guest(p, path, sizeof(p)) || p[sizeof(p) - 1] || !rt_streq(p, self))
		return pass(r);
	if ((int)size <= 0)
		return -EINVAL;
	if (n > size)
		n = size;
	return to_guest(buf, rt_exe_path, n) ? -EFAULT : (long)n;
}

static long do_close_range(const struct pv_vcpu_regs *r)
{
	u32 lo = r->rdi, hi = r->rsi, fd = rt_vcpu_fd;
	long ret = 0;

	if (lo > hi || fd < lo || fd > hi)
		return pass(r);
	if (lo < fd)
		ret = SYS(close_range, lo, fd - 1, r->rdx);
	if (!ret && fd < hi)
		ret = SYS(close_range, fd + 1, hi, r->rdx);
	return ret;
}

static long do_prctl(const struct pv_vcpu_regs *r)
{
	switch (r->rdi) {
	case PR_SET_MM:
	case PR_SET_SYSCALL_USER_DISPATCH:	/* would hit our own system calls */
		return -EINVAL;
	default:
		return pass(r);
	}
}

/* ---- dispatch --------------------------------------------------------------- */

static long relay(struct pv_vcpu_regs *r)
{
	u64 a = r->rdi, b = r->rsi, c = r->rdx, d = r->r10, e = r->r8;

	switch (r->rax) {
	/* Code that would run outside the VM. */
	case __NR_clone:
	case __NR_clone3:
	case __NR_fork:
	case __NR_vfork:
	case __NR_execve:
	case __NR_execveat:
	case __NR_rt_sigreturn:
	/* The kernel would update the area only when the host thread returns to
	   user space, so the guest would read stale CPU numbers. */
	case __NR_rseq:
	/* Ways to the runtime's memory past the key, or asynchronous. */
	case __NR_ptrace:
	case __NR_process_vm_readv:
	case __NR_process_vm_writev:
	case __NR_process_madvise:
	case __NR_userfaultfd:
	case __NR_io_uring_setup:
	case __NR_pkey_alloc:
	case __NR_pkey_free:
	case __NR_pkey_mprotect:
#ifdef __NR_map_shadow_stack
	case __NR_map_shadow_stack:
#endif
		return -ENOSYS;

	case __NR_rt_sigaction:
		return do_sigaction(r);
	case __NR_arch_prctl:
		return do_arch_prctl(r);
	case __NR_prctl:
		return do_prctl(r);

	/* Mapping changes. */
	case __NR_mmap:
		if ((d & (MAP_FIXED | MAP_FIXED_NOREPLACE)) && hits_runtime(a, b))
			return -EPERM;
		return pass(r);
	case __NR_munmap:
	case __NR_mprotect:
	case __NR_madvise:
	case __NR_remap_file_pages:
		return hits_runtime(a, b) ? -EPERM : pass(r);
	case __NR_mremap:
		if (hits_runtime(a, b) || ((d & MREMAP_FIXED) && hits_runtime(e, c)))
			return -EPERM;
		return pass(r);
	case __NR_shmat:
		return c & SHM_REMAP ? -EINVAL : pass(r);

	/* Addresses the kernel keeps and writes to later. */
	case __NR_set_tid_address:
	case __NR_set_robust_list:
		return hits_runtime(a, 8) ? -EFAULT : pass(r);

	case __NR_open:
	case __NR_openat:
	case __NR_openat2:
	case __NR_creat:
		return check_opened(pass(r));
	case __NR_readlink:
		return do_readlink(r, a, b, c);
	case __NR_readlinkat:
		return do_readlink(r, b, c, d);

	/* Our vCPU fd does not exist for the guest, nor do procvisor's ioctls: a
	   VM of its own would show it the runtime. */
	case __NR_ioctl:
		if (_IOC_TYPE((u32)b) == PV_IOC_MAGIC)
			return -ENOTTY;
		return (int)a == rt_vcpu_fd ? -EBADF : pass(r);
	case __NR_close:
	case __NR_dup:
	case __NR_fcntl:
		return (int)a == rt_vcpu_fd ? -EBADF : pass(r);
	case __NR_dup2:
	case __NR_dup3:
		return (int)a == rt_vcpu_fd || (int)b == rt_vcpu_fd ? -EBADF : pass(r);
	case __NR_close_range:
		return do_close_range(r);

	default:
		return pass(r);
	}
}

void rt_relay(struct pv_vcpu_regs *r)
{
	r->rax = relay(r);
}

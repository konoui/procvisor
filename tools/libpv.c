// SPDX-License-Identifier: GPL-2.0
/* libpv: user-space side of a procvisor vCPU (see libpv.h). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <asm/prctl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>

#include "libpv.h"

#define PV_STACK_SIZE	(8UL << 20)
#define PV_STR_(x)	#x
#define PV_STR(x)	PV_STR_(x)

/* The guest function returns here: hand its result to the host. */
void pv_guest_return(void);
asm(".text\n"
    ".globl pv_guest_return\n"
    ".type pv_guest_return, @function\n"
    "pv_guest_return:\n"
    "	mov %rax, %rdi\n"
    "	mov $" PV_STR(PV_HC_RETURN) ", %eax\n"
    "	vmcall\n"
    "	ud2\n"
    ".size pv_guest_return, .-pv_guest_return\n");

static long raw_syscall6(long nr, long a, long b, long c, long d, long e, long f)
{
	register long r10 asm("r10") = d;
	register long r8 asm("r8") = e;
	register long r9 asm("r9") = f;
	long ret;

	asm volatile("syscall"
		     : "=a" (ret)
		     : "a" (nr), "D" (a), "S" (b), "d" (c), "r" (r10), "r" (r8), "r" (r9)
		     : "rcx", "r11", "memory");
	return ret;
}

static int canonical(uint64_t a)
{
	return (uint64_t)((int64_t)(a << 16) >> 16) == a;
}

static long emulate_arch_prctl(struct pv_vcpu_regs *r)
{
	unsigned long code = r->rdi, addr = r->rsi;

	switch (code) {
	case ARCH_SET_FS:
	case ARCH_SET_GS:
		if (!canonical(addr))
			return -EPERM;
		if (code == ARCH_SET_FS)
			r->fs_base = addr;
		else
			r->gs_base = addr;
		return 0;
	case ARCH_GET_FS:
		*(unsigned long *)addr = r->fs_base;
		return 0;
	case ARCH_GET_GS:
		*(unsigned long *)addr = r->gs_base;
		return 0;
	default:
		return raw_syscall6(SYS_arch_prctl, code, addr, 0, 0, 0, 0);
	}
}

static void handle_syscall(struct pv_ctx *c, struct pv_vcpu_regs *r)
{
	long nr = r->rax, ret;

	switch (nr) {
	case SYS_arch_prctl:
		ret = emulate_arch_prctl(r);
		break;
	case SYS_clone:
	case SYS_clone3:
	case SYS_fork:
	case SYS_vfork:
	case SYS_rt_sigreturn:
		ret = -ENOSYS;		/* not supported in the guest */
		break;
	case SYS_execve:
	case SYS_execveat:
		/* The new program would run outside the VM: refuse until pv-run. */
		ret = -ENOSYS;
		break;
	default:
		/* Mapping changes reach the guest's EPT through the mmu_notifier. */
		ret = raw_syscall6(nr, r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9);
	}
	r->rax = ret;
	c->syscalls++;
}

/* Takes over @vm. */
static int open_vcpu(struct pv_ctx *c, int vm)
{
	memset(c, 0, sizeof(*c));
	c->vm = vm;
	c->vcpu = -1;
	if (vm < 0)
		return -1;
	c->vcpu = ioctl(vm, PV_IOC_CREATE_VCPU);
	if (c->vcpu < 0)
		goto fail;
	c->stack_size = PV_STACK_SIZE;
	c->stack = mmap(NULL, c->stack_size, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
	if (c->stack == MAP_FAILED)
		goto fail;
	/* Guard page at the bottom. */
	mprotect(c->stack, 4096, PROT_NONE);
	return 0;
fail:
	pv_close(c);
	return -1;
}

int pv_open(struct pv_ctx *c)
{
	int dev = open("/dev/procvisor", O_RDWR | O_CLOEXEC), vm = -1, err;

	if (dev >= 0) {
		vm = ioctl(dev, PV_IOC_CREATE_VM);
		err = errno;
		close(dev);
		errno = err;
	}
	return open_vcpu(c, vm);
}

int pv_open_vcpu(struct pv_ctx *c, const struct pv_ctx *vm)
{
	return open_vcpu(c, fcntl(vm->vm, F_DUPFD_CLOEXEC, 0));
}

void pv_close(struct pv_ctx *c)
{
	int err = errno;

	if (c->stack && c->stack != MAP_FAILED)
		munmap(c->stack, c->stack_size);
	if (c->vcpu >= 0)
		close(c->vcpu);
	if (c->vm >= 0)
		close(c->vm);
	c->stack = NULL;
	c->vcpu = c->vm = -1;
	errno = err;
}

int pv_call(struct pv_ctx *c, long (*fn)(void *), void *arg, long *ret)
{
	struct pv_run run;
	uint64_t top;

	memset(&run, 0, sizeof(run));
	top = ((uint64_t)c->stack + c->stack_size) & ~15ULL;
	top -= 8;					/* as if called: rsp % 16 == 8 */
	*(uint64_t *)top = (uint64_t)pv_guest_return;
	run.regs.rip = (uint64_t)fn;
	run.regs.rdi = (uint64_t)arg;
	run.regs.rsp = top;
	run.regs.rflags = 0x2;
	raw_syscall6(SYS_arch_prctl, ARCH_GET_FS, (long)&run.regs.fs_base, 0, 0, 0, 0);
	raw_syscall6(SYS_arch_prctl, ARCH_GET_GS, (long)&run.regs.gs_base, 0, 0, 0, 0);

	for (;;) {
		if (ioctl(c->vcpu, PV_IOC_RUN, &run) < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		switch (run.exit) {
		case PV_EXIT_SYSCALL:
			handle_syscall(c, &run.regs);
			continue;
		case PV_EXIT_INTR:
			continue;		/* the signal was handled on the way out */
		case PV_EXIT_HYPERCALL:
			if (run.regs.rax == PV_HC_RETURN) {
				*ret = run.regs.rdi;
				return 0;
			}
			/* fall through */
		default:
			c->last = run;
			errno = EFAULT;
			return -1;
		}
	}
}

int pv_get_stats(struct pv_ctx *c, struct pv_stats *st)
{
	if (ioctl(c->vcpu, PV_IOC_VCPU_STATS, &st->cpu))
		return -1;
	return ioctl(c->vm, PV_IOC_VM_STATS, &st->vm);
}

const char *pv_exit_name(unsigned int exit)
{
	static const char *const names[] = {
		[PV_EXIT_SYSCALL] = "syscall", [PV_EXIT_HYPERCALL] = "hypercall",
		[PV_EXIT_EXCEPTION] = "exception", [PV_EXIT_MEMFAULT] = "memfault",
		[PV_EXIT_INTR] = "intr", [PV_EXIT_UNHANDLED] = "unhandled",
		[PV_EXIT_FAILED_ENTRY] = "failed-entry",
	};

	return exit < sizeof(names) / sizeof(names[0]) && names[exit] ? names[exit] : "?";
}

void pv_print_exit(FILE *f, const struct pv_run *r)
{
	fprintf(f, "exit=%s reason=%u qual=0x%llx vector=%u err=0x%x addr=0x%llx gpa=0x%llx rip=0x%llx rsp=0x%llx\n",
		pv_exit_name(r->exit), r->exit_reason, (unsigned long long)r->qual, r->vector,
		r->error_code, (unsigned long long)r->addr, (unsigned long long)r->gpa,
		(unsigned long long)r->regs.rip, (unsigned long long)r->regs.rsp);
}

void pv_print_stats(FILE *f, const struct pv_stats *st)
{
	const struct pv_vcpu_stats *c = &st->cpu;
	const struct pv_vm_stats *m = &st->vm;

	fprintf(f, "PV_STATS vcpu: runs=%llu exits=%llu syscalls=%llu hypercalls=%llu intr=%llu "
		"nmi=%llu cpuid=%llu migrations=%llu\n",
		c->runs, c->exits, c->syscalls, c->hypercalls, c->intr_exits, c->nmi_exits,
		c->cpuid_exits, c->migrations);
	fprintf(f, "PV_STATS vm: ept_faults=%llu pfnmap=%llu retries=%llu spurious=%llu "
		"invalidations=%llu zapped=%llu mapped=%llu tables=%llu\n",
		m->ept_faults, m->pfnmap_faults, m->fault_retries, m->spurious_faults,
		m->invalidations, m->zapped_pages, m->mapped_pages, m->ept_tables);
}

// SPDX-License-Identifier: GPL-2.0
/* pv-run PROGRAM [ARG...]: see rt.h. */
#include <linux/auxvec.h>
#include <linux/fcntl.h>
#include <linux/mman.h>
#include <linux/prctl.h>
#include <linux/resource.h>

#include "rt.h"

#define VCPU_FD_MIN	1000		/* out of the way of the program's fds */
#define STACK_MAX	(64UL << 20)
#define STACK_GUARD	(1UL << 20)
#define MAX_AUXV	64

#define SIGILL_		4
#define SIGTRAP_	5
#define SIGBUS_		7
#define SIGFPE_		8
#define SIGSEGV_	11

/* The runtime's own stack; the kernel's initial one is left to the program. */
__attribute__((aligned(4096))) char rt_stack[16 * 4096];
__asm__(".globl rt_stack_top\n.set rt_stack_top, rt_stack + 65536\n");

int rt_vcpu_fd = -1;
u32 rt_pkru_open, rt_pkru_closed;
char rt_exe_path[4096];

/* ---- helpers ------------------------------------------------------------------ */

void *memcpy(void *d, const void *s, size_t n)
{
	void *ret = d;

	__asm__ volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
	return ret;
}

void *memset(void *d, int c, size_t n)
{
	void *ret = d;

	__asm__ volatile("rep stosb" : "+D"(d), "+c"(n) : "a"(c) : "memory");
	return ret;
}

void rt_print(const char *s)
{
	SYS(write, 2, s, rt_strlen(s));
}

static void print_num(u64 v, unsigned int base)
{
	char b[24], *p = b + sizeof(b) - 1;

	*p = 0;
	do
		*--p = "0123456789abcdef"[v % base];
	while (v /= base);
	rt_print(p);
}

void rt_die(const char *what, const char *arg, long err)
{
	rt_print("pv-run: ");
	rt_print(what);
	if (arg) {
		rt_print(" ");
		rt_print(arg);
	}
	if (err) {
		rt_print(": errno ");
		print_num(-err, 10);
	}
	rt_print("\n");
	SYS(exit_group, err == -ENOENT ? 127 : 126);
	__builtin_trap();
}

static u32 rdpkru(void)
{
	u32 a, d;

	__asm__ volatile("rdpkru" : "=a"(a), "=d"(d) : "c"(0));
	return a;
}

/* ---- setup -------------------------------------------------------------------- */

static int open_program(const char *name, char **envp)
{
	static char path[4096];
	const char *p = NULL;
	long fd, err = -ENOENT;
	size_t n, i;

	for (n = 0; name[n]; n++)
		if (name[n] == '/')
			break;
	if (name[n]) {
		fd = SYS(openat, AT_FDCWD, name, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			rt_die("cannot open", name, fd);
		return fd;
	}
	for (; *envp; envp++)
		if ((*envp)[0] == 'P' && (*envp)[1] == 'A' && (*envp)[2] == 'T' &&
		    (*envp)[3] == 'H' && (*envp)[4] == '=')
			p = *envp + 5;
	if (!p)
		p = "/usr/bin:/bin";
	while (n && *p) {
		for (i = 0; p[i] && p[i] != ':'; i++)
			;
		if (i && i + n + 2 <= sizeof(path)) {
			memcpy(path, p, i);
			path[i] = '/';
			memcpy(path + i + 1, name, n + 1);
			if (!SYS(access, path, 1 /* X_OK */)) {
				fd = SYS(openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
				if (fd >= 0)
					return fd;
				err = fd;
			}
		}
		p += i + !!p[i];
	}
	rt_die("cannot find", name, err);
}

/* The program's path as the kernel sees it, and the process name. */
static void set_identity(int fd)
{
	char link[] = "/proc/self/fd/\0\0\0\0\0\0\0\0\0\0\0";
	const char *base = rt_exe_path;
	char num[12];
	int n = 0, i = 14;
	long len, v = fd;

	do
		num[n++] = '0' + v % 10;
	while (v /= 10);
	while (n)
		link[i++] = num[--n];
	len = SYS(readlink, link, rt_exe_path, sizeof(rt_exe_path) - 1);
	if (len < 0)
		rt_die("cannot read", link, len);
	for (i = 0; i < len; i++)
		if (rt_exe_path[i] == '/')
			base = rt_exe_path + i + 1;
	SYS(prctl, PR_SET_NAME, base);
}

/*
 * A new stack for the program: argc, argv, envp and auxv as the kernel lays
 * them out. It does not grow on demand (the guest's faults do not extend
 * VM_GROWSDOWN areas), so it has its full size from the start.
 */
static u64 build_stack(int argc, char **argv, char **envp, const u64 *auxv,
		       const struct rt_image *img)
{
	struct rlimit rl = { 8UL << 20, 0 };
	size_t size, bytes = 0, words;
	int envc = 0, i, n;
	char *str;
	u64 *sp;
	long r;

	SYS(prlimit64, 0, RLIMIT_STACK, 0, &rl);
	size = rl.rlim_cur > STACK_MAX ? STACK_MAX : PG_UP(rl.rlim_cur);
	for (i = 0; i < argc; i++)
		bytes += rt_strlen(argv[i]) + 1;
	for (; envp[envc]; envc++)
		bytes += rt_strlen(envp[envc]) + 1;
	words = argc + envc + 3 + 2 * MAX_AUXV;
	if (size < bytes + words * 8 + (1UL << 20))
		size = PG_UP(bytes + words * 8 + (1UL << 20));

	r = SYS(mmap, 0, size + STACK_GUARD, PROT_NONE,
		MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_STACK, -1, 0);
	if (!IS_ERR(r)) {
		long r2 = SYS(mprotect, r + STACK_GUARD, size, PROT_READ | PROT_WRITE);

		if (r2)
			r = r2;
	}
	if (IS_ERR(r))
		rt_die("cannot allocate the stack", NULL, r);

	str = (char *)(r + STACK_GUARD + size - 16 - bytes);
	sp = (u64 *)(((u64)str - words * 8) & ~15UL);
	n = 0;
	sp[n++] = argc;
	for (i = 0; i < argc + envc; i++) {
		const char *s = i < argc ? argv[i] : envp[i - argc];
		size_t len = rt_strlen(s) + 1;

		if (i == argc)
			sp[n++] = 0;
		sp[n++] = (u64)str;
		memcpy(str, s, len);
		str += len;
	}
	if (!envc)
		sp[n++] = 0;
	sp[n++] = 0;
	for (i = 0; auxv[i] != AT_NULL && i < 2 * (MAX_AUXV - 1); i += 2) {
		u64 v = auxv[i + 1];

		switch (auxv[i]) {
		case AT_PHDR:	v = img->phdr; break;
		case AT_PHNUM:	v = img->phnum; break;
		case AT_ENTRY:	v = img->entry; break;
		case AT_BASE:	v = img->base; break;
		case AT_EXECFN:	v = sp[1]; break;	/* argv[0] */
		}
		sp[n++] = auxv[i];
		sp[n++] = v;
	}
	sp[n++] = AT_NULL;
	sp[n++] = 0;
	return (u64)sp;
}

/* Give the runtime its protection key. From here on rt_pkru_closed denies it. */
static void protect_runtime(void)
{
	long key = SYS(pkey_alloc, 0, 0), r;

	if (key < 0)
		rt_die("no protection key for the runtime", NULL, key);
	r = SYS(pkey_mprotect, rt_start, rt_data - rt_start, PROT_READ | PROT_EXEC, key);
	if (!r)
		r = SYS(pkey_mprotect, rt_data, rt_end - rt_data, PROT_READ | PROT_WRITE, key);
	if (r)
		rt_die("cannot protect the runtime", NULL, r);
	rt_pkru_open = rdpkru();
	rt_pkru_closed = rt_pkru_open | 3u << (2 * key);
}

static void create_vm(void)
{
	struct pv_range hide = { (u64)rt_start, rt_end - rt_start };
	long dev, vm, vcpu, r;

	dev = SYS(openat, AT_FDCWD, "/dev/procvisor", O_RDWR | O_CLOEXEC);
	if (dev < 0)
		rt_die("cannot open /dev/procvisor", NULL, dev);
	vm = SYS(ioctl, dev, PV_IOC_CREATE_VM);
	if (vm < 0)
		rt_die("cannot create a VM (pvctl on?)", NULL, vm);
	r = SYS(ioctl, vm, PV_IOC_HIDE, &hide);
	if (r)
		rt_die("cannot hide the runtime", NULL, r);
	vcpu = SYS(ioctl, vm, PV_IOC_CREATE_VCPU);
	if (vcpu < 0)
		rt_die("cannot create a vCPU", NULL, vcpu);
	r = SYS(fcntl, vcpu, F_DUPFD_CLOEXEC, VCPU_FD_MIN);
	if (r >= 0) {
		SYS(close, vcpu);
		vcpu = r;
	}
	rt_vcpu_fd = vcpu;
	SYS(close, vm);
	SYS(close, dev);
}

/* ---- run ------------------------------------------------------------------------ */

/* End like the program would have natively: killed by the fault's signal. */
__attribute__((noreturn)) static void guest_crashed(const struct pv_run *run)
{
	u64 act[4] = { 0 }, mask = 0;
	int sig = SIGSEGV_;
	long pid;

	if (run->exit == PV_EXIT_EXCEPTION) {
		switch (run->vector) {
		case 0: case 16: case 19: sig = SIGFPE_; break;
		case 1: case 3: sig = SIGTRAP_; break;
		case 6: sig = SIGILL_; break;
		case 17: sig = SIGBUS_; break;
		}
	}
	rt_print("pv-run: guest stopped: exit ");
	print_num(run->exit, 10);
	rt_print(" vector ");
	print_num(run->vector, 10);
	rt_print(" reason ");
	print_num(run->exit_reason, 10);
	rt_print(" addr 0x");
	print_num(run->addr, 16);
	rt_print(" rip 0x");
	print_num(run->regs.rip, 16);
	rt_print("\n");
	SYS(rt_sigaction, sig, act, 0, 8);
	SYS(rt_sigprocmask, 2 /* SIG_SETMASK */, &mask, 0, 8);
	pid = SYS(getpid);
	SYS(kill, pid, sig);
	SYS(exit_group, 128 + sig);
	__builtin_trap();
}

__attribute__((noreturn)) void rt_main(u64 *sp)
{
	static struct pv_run run;
	struct rt_image img;
	int argc = sp[0];
	char **argv = (char **)(sp + 1), **envp = argv + argc + 1;
	u64 *auxv = (u64 *)envp;
	long r;
	int fd;

	if (argc < 2) {
		rt_print("usage: pv-run PROGRAM [ARG...]\n");
		SYS(exit_group, 2);
	}
	while (*auxv++)
		;
	fd = open_program(argv[1], envp);
	set_identity(fd);
	rt_load(argv[1], fd, &img);
	SYS(close, fd);
	run.regs.rsp = build_stack(argc - 1, argv + 1, envp, auxv, &img);
	run.regs.rip = img.start;
	run.regs.rflags = 0x202;

	protect_runtime();
	create_vm();
	for (;;) {
		r = SYS(ioctl, rt_vcpu_fd, PV_IOC_RUN, &run);
		if (r == -EINTR)
			continue;
		if (r)
			rt_die("cannot run the guest", NULL, r);
		switch (run.exit) {
		case PV_EXIT_SYSCALL:
			rt_relay(&run.regs);
			break;
		case PV_EXIT_INTR:
			break;
		default:
			guest_crashed(&run);
		}
	}
}

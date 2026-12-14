// SPDX-License-Identifier: GPL-2.0
/* pv-run [--xom=off|log|enforce] [--shuffle] PROGRAM [ARG...]: see rt.h. */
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

#ifndef __NR_mseal
#define __NR_mseal	462
#endif

/* pv-run's own stack; the kernel's initial one is left to the program. */
__attribute__((aligned(4096))) char rt_stack[16 * 4096];
__asm__(".globl rt_stack_top\n.set rt_stack_top, rt_stack + 65536\n");

int rt_xom = PV_XOM_OFF;
int rt_shuffle;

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

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static int starts_with(const char *s, const char *prefix)
{
	while (*prefix && *s == *prefix)
		s++, prefix++;
	return !*prefix;
}

/* ---- setup -------------------------------------------------------------------- */

/* Also from pv_load_binary(): the mask of the program that called exec. */
static void set_sigmask(const char *hex)
{
	u64 mask = 0;

	for (; *hex; hex++)
		mask = mask << 4 | (*hex <= '9' ? *hex - '0' : *hex - 'a' + 10);
	SYS(rt_sigprocmask, 2 /* SIG_SETMASK */, &mask, 0, sizeof(mask));
}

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

/* Process name and command line without pv-run. /proc/self/exe: rt_loop. */
static void set_identity(int fd, const char *arg0, int name)
{
	char link[] = "/proc/self/fd/\0\0\0\0\0\0\0\0\0\0\0";
	static char path[4096];
	const char *base = path;
	char num[12];
	int n = 0, i = 14;
	long len, v = fd;

	do
		num[n++] = '0' + v % 10;
	while (v /= 10);
	while (n)
		link[i++] = num[--n];
	len = SYS(readlink, link, path, sizeof(path) - 1);
	for (i = 0; i < len; i++)
		if (path[i] == '/')
			base = path + i + 1;
	if (len > 0 && name)
		SYS(prctl, PR_SET_NAME, base);
	SYS(prctl, PR_SET_MM, PR_SET_MM_ARG_START, arg0);
}

/*
 * A new stack for the program: argc, argv, envp and auxv as the kernel lays
 * them out. It does not grow on demand (the guest's faults do not extend
 * VM_GROWSDOWN areas), so it has its full size from the start.
 */
static u64 build_stack(int argc, char **argv, char **envp, const u64 *auxv,
		       const struct rt_image *img, u64 execfn)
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

		/* The vDSO is not execute-only, so it may not run. */
		if (rt_xom && auxv[i] == AT_SYSINFO_EHDR)
			continue;
		switch (auxv[i]) {
		case AT_PHDR:	v = img->phdr; break;
		case AT_PHNUM:	v = img->phnum; break;
		case AT_ENTRY:	v = img->entry; break;
		case AT_BASE:	v = img->base; break;
		case AT_EXECFN:	v = execfn ? execfn : v; break;
		}
		sp[n++] = auxv[i];
		sp[n++] = v;
	}
	sp[n++] = AT_NULL;
	sp[n++] = 0;
	return (u64)sp;
}

static int create_vcpu(const struct pv_start *start, const struct rt_image *img)
{
	struct pv_start st = *start;
	long dev, vm, vcpu, r;
	unsigned int i;

	dev = SYS(openat, AT_FDCWD, "/dev/procvisor", O_RDWR | O_CLOEXEC);
	if (dev < 0)
		rt_die("cannot open /dev/procvisor", NULL, dev);
	do	/* a signal, e.g. stop and continue, interrupts it */
		vm = SYS(ioctl, dev, PV_IOC_CREATE_VM);
	while (vm == -EINTR);
	if (vm < 0)
		rt_die("cannot create a VM (pvctl on?)", NULL, vm);
	r = SYS(ioctl, vm, PV_IOC_XOM_MODE, rt_xom);
	for (i = 0; i < img->nr_code && !r; i++)
		r = SYS(ioctl, vm, PV_IOC_XOM_ADD, &img->code[i]);
	if (r)
		rt_die("cannot set up execute-only memory", NULL, r);
	vcpu = SYS(ioctl, vm, PV_IOC_CREATE_VCPU);
	if (vcpu < 0)
		rt_die("cannot create a vCPU", NULL, vcpu);
	r = SYS(fcntl, vcpu, F_DUPFD_CLOEXEC, VCPU_FD_MIN);
	if (r >= 0) {
		SYS(close, vcpu);
		vcpu = r;
	}
	SYS(close, vm);
	SYS(close, dev);
	st.fd = vcpu;
	r = SYS(ioctl, vcpu, PV_IOC_START, &st);
	if (r)
		rt_die("cannot start the vCPU", NULL, r);
	return vcpu;
}

/* Copy the relay loop to a page that nobody can write, remap or unmap. */
static u64 place_loop(void)
{
	long page = SYS(mmap, 0, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	long r;

	if (IS_ERR(page))
		rt_die("cannot allocate memory", NULL, page);
	memcpy((void *)page, rt_loop, rt_loop_end - rt_loop);
	r = SYS(mprotect, page, PG, PROT_READ | PROT_EXEC);
	if (!r)
		r = SYS(mseal, page, PG, 0);
	if (r)
		rt_die("cannot seal the relay loop", NULL, r);
	return page;
}

__attribute__((noreturn)) void rt_main(u64 *sp)
{
	static struct pv_start start;
	struct rt_leave leave;
	static struct rt_image img;
	int argc = sp[0];
	char **argv = (char **)(sp + 1), **envp = argv + argc + 1;
	u64 *auxv = (u64 *)envp;
	const char *path = NULL;
	int fd;

	_Static_assert(PV_IOC_RESUME == 0xb733 && PR_SET_MM == 35 && PR_SET_MM_EXE_FILE == 13,
		       "constants in start.S");
	while (argc > 1 && argv[1][0] == '-') {
		if (streq(argv[1], "--xom=off"))
			rt_xom = PV_XOM_OFF;
		else if (streq(argv[1], "--xom=log"))
			rt_xom = PV_XOM_LOG;
		else if (streq(argv[1], "--xom=enforce"))
			rt_xom = PV_XOM_ENFORCE;
		else if (streq(argv[1], "--shuffle"))
			rt_shuffle = 1;
		else if (starts_with(argv[1], "--sigmask="))
			set_sigmask(argv[1] + 10);
		else if (streq(argv[1], "--exec") && argc > 2) {
			/* From pv_load_binary(): the path, then argv[0]. */
			path = argv[2];
			argc -= 2;
			argv += 2;
			break;
		}
		else
			rt_die("unknown option", argv[1], 0);
		argc--;
		argv++;
	}
	if (argc < 2) {
		rt_print("usage: pv-run [--xom=off|log|enforce] [--shuffle] PROGRAM [ARG...]\n");
		SYS(exit_group, 2);
	}
	while (*auxv++)
		;
	if (path) {
		/* The kernel has set the name and AT_EXECFN already. */
		fd = SYS(openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			rt_die("cannot open", path, fd);
	} else {
		fd = open_program(argv[1], envp);
	}
	set_identity(fd, argv[1], !path);
	rt_load(path ? path : argv[1], fd, &img);
	start.regs.rsp = build_stack(argc - 1, argv + 1, envp, auxv, &img,
				     path ? 0 : (u64)argv[1]);
	start.regs.rip = img.start;
	start.regs.rflags = 0x202;

	leave.vcpu_fd = create_vcpu(&start, &img);
	leave.loop = place_loop();
	leave.start = (u64)rt_start;
	leave.len = rt_end - rt_start;
	leave.exe_fd = fd;
	rt_leave(&leave);
}

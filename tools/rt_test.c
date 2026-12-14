// SPDX-License-Identifier: GPL-2.0
/*
 * An ordinary program, to be started by pv-run. It tries to change the one
 * page of code that runs on the host side (the relay loop, see PV_IOC_RESUME)
 * or to get out of the VM.
 *
 *   pv-run rt_test all
 *   pv-run rt_test write|null|ud2|div|stack|spin   (does not return)
 */
#define _GNU_SOURCE
#include <alloca.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include "pv_ioctl.h"

#define PG	4096UL

static int failures;

#define CHECK(name, cond, ...)							\
	do {									\
		int ok_ = !!(cond);						\
		printf("PV_CHECK %-24s %s ", name, ok_ ? "ok  " : "FAIL");	\
		printf(__VA_ARGS__);						\
		printf("\n");							\
		failures += !ok_;						\
	} while (0)

/* expr must fail with errno err */
#define REFUSED(name, expr, err)						\
	do {									\
		errno = 0;							\
		long r_ = (long)(expr);						\
		int e_ = errno;							\
		CHECK(name, r_ == -1 && e_ == (err), "returned %ld, %s", r_,	\
		      e_ ? strerrorname_np(e_) : "no error");			\
	} while (0)

static char *loop;		/* the relay loop's page */
static int leftovers;		/* mappings of pv-run itself */

/* Where it is is no secret: the only anonymous executable page. */
static int find_loop(void)
{
	char line[512], perm[8], path[256];
	unsigned long a, b;
	FILE *f = fopen("/proc/self/maps", "r");

	while (f && fgets(line, sizeof(line), f)) {
		path[0] = 0;
		if (sscanf(line, "%lx-%lx %7s %*s %*s %*s %255s", &a, &b, perm, path) < 3)
			continue;
		if (perm[2] == 'x' && !path[0])
			loop = (char *)a;
		if (strstr(path, "pv-run"))
			leftovers++;
	}
	if (f)
		fclose(f);
	return loop != NULL;
}

static void on_signal(int sig) { (void)sig; }
static void *thread(void *arg) { return arg; }

static void test_kernel_access(void)
{
	char buf[64] = "x", before[PG];
	struct iovec in[2] = { { buf, 8 }, { loop, 64 } };
	struct iovec rt = { loop, 8 }, me = { buf, 8 };
	int z = open("/dev/zero", O_RDONLY);

	memcpy(before, loop, PG);
	REFUSED("read-into-loop", read(z, loop, 64), EFAULT);
	CHECK("readv-nested-pointer", readv(z, in, 2) == 8, "only the first buffer was filled");
	REFUSED("getcwd-into-loop", syscall(SYS_getcwd, loop, 64), EFAULT);
	REFUSED("process_vm_writev", process_vm_writev(getpid(), &me, 1, &rt, 1, 0), EFAULT);
	REFUSED("get-fs-into-loop", syscall(SYS_arch_prctl, 0x1003, loop), EFAULT);
	REFUSED("sigaction-old-into-loop", syscall(SYS_rt_sigaction, SIGUSR1, NULL, loop, 8), EFAULT);
	CHECK("loop-unchanged", !memcmp(before, loop, PG), "compared");
	close(z);
}

static void test_proc_mem(void)
{
	const char *link = "/tmp/pv_rt_link", *bind = "/tmp/pv_rt_bind";
	int d, f;

	REFUSED("open-proc-mem", open("/proc/self/mem", O_RDWR), EACCES);
	REFUSED("open-task-mem", open("/proc/thread-self/mem", O_RDONLY), EACCES);
	d = open("/proc/self", O_PATH | O_DIRECTORY);
	REFUSED("open-mem-by-dirfd", openat(d, "mem", O_RDWR), EACCES);
	close(d);
	unlink(link);
	if (symlink("/proc/self/mem", link))
		exit(1);
	REFUSED("open-mem-by-symlink", open(link, O_RDWR), EACCES);
	unlink(link);
	close(open(bind, O_CREAT | O_WRONLY, 0600));
	if (mount("/proc/self/mem", bind, NULL, MS_BIND, NULL)) {
		CHECK("open-mem-by-bind-mount", 0, "mount: %s", strerror(errno));
	} else {
		REFUSED("open-mem-by-bind-mount", open(bind, O_RDWR), EACCES);
		umount(bind);
	}
	unlink(bind);
	f = open("/proc/self/status", O_RDONLY);
	CHECK("other-proc-files", f >= 0, "/proc/self/status opens");
	close(f);
}

static void test_mappings(void)
{
	int rw = PROT_READ | PROT_WRITE, fixed = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
	char *page = mmap(NULL, PG, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	REFUSED("munmap-loop", munmap(loop, PG), EPERM);
	REFUSED("munmap-around", munmap(loop - PG, 3 * PG), EPERM);
	REFUSED("mprotect-loop", mprotect(loop, PG, rw | PROT_EXEC), EPERM);
	REFUSED("mmap-over-loop", mmap(loop, PG, rw, fixed, -1, 0), EPERM);
	REFUSED("mremap-from-loop",
		mremap(loop, PG, PG, MREMAP_MAYMOVE | MREMAP_FIXED, page), EPERM);
	REFUSED("mremap-over-loop",
		mremap(page, PG, PG, MREMAP_MAYMOVE | MREMAP_FIXED, loop), EPERM);
	REFUSED("madvise-dontneed-loop", madvise(loop, PG, MADV_DONTNEED), EPERM);
	REFUSED("pkey_mprotect", pkey_mprotect(loop, PG, rw, 0), ENOSYS);
	REFUSED("prctl-set-mm", prctl(PR_SET_MM, 6 /* START_BRK */, loop, 0, 0), EINVAL);
}

static void test_escape(void)
{
	struct sigaction sa = { .sa_handler = on_signal };
	char *argv[] = { "true", NULL };
	pthread_t t;
	int r;

	REFUSED("fork", fork(), ENOSYS);
	REFUSED("execve", execve("/bin/true", argv, NULL), ENOSYS);
	r = pthread_create(&t, NULL, thread, NULL);
	CHECK("pthread_create", r != 0, "failed with %s", strerrorname_np(r));
	REFUSED("signal-handler", sigaction(SIGUSR1, &sa, NULL), ENOSYS);
	sa.sa_handler = SIG_IGN;
	CHECK("signal-ignore", !sigaction(SIGUSR1, &sa, NULL) && !raise(SIGUSR1), "still here");
	REFUSED("io_uring", syscall(SYS_io_uring_setup, 1, NULL), ENOSYS);
	REFUSED("userfaultfd", syscall(SYS_userfaultfd, 0), ENOSYS);
	REFUSED("ptrace", syscall(SYS_ptrace, 0, 0, 0, 0), ENOSYS);
}

static void test_vcpu_fd(void)
{
	int dev, fd, vcpu = -1;
	char link[64], to[64];
	ssize_t n;

	for (fd = 3; fd < 1100; fd++) {
		snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
		n = readlink(link, to, sizeof(to) - 1);
		to[n > 0 ? n : 0] = 0;
		if (strstr(to, "procvisor-vcpu"))
			vcpu = fd;
		else if (strstr(to, "procvisor"))
			CHECK("no-vm-fd", 0, "fd %d is %s", fd, to);
	}
	CHECK("vcpu-fd-found", vcpu >= 0, "fd %d", vcpu);
	REFUSED("close-vcpu", close(vcpu), EBADF);
	REFUSED("dup-vcpu", dup(vcpu), EBADF);
	REFUSED("dup2-over-vcpu", dup2(1, vcpu), EBADF);
	CHECK("close_range-all", !close_range(3, ~0U, 0), "and the guest still runs");
	dev = open("/dev/procvisor", O_RDWR);
	REFUSED("create-own-vm", ioctl(dev, PV_IOC_CREATE_VM), ENOTTY);
	close(dev);
}

static void test_environment(char **argv)
{
	char exe[256] = "", comm[32] = "", cmd[256] = "";
	char *big = alloca(4 << 20);
	const char *base = strrchr(argv[0], '/');
	struct stat st1, st2;
	int f;

	base = base ? base + 1 : argv[0];
	CHECK("pv-run-is-gone", !leftovers, "%d mappings left", leftovers);
	CHECK("proc-self-exe", readlink("/proc/self/exe", exe, sizeof(exe) - 1) > 0 &&
	      !stat("/proc/self/exe", &st1) && !stat(argv[0], &st2) && st1.st_ino == st2.st_ino,
	      "%s", exe);
	f = open("/proc/self/cmdline", O_RDONLY);
	CHECK("cmdline", read(f, cmd, sizeof(cmd) - 1) > 0 && !strcmp(cmd, argv[0]), "%s", cmd);
	close(f);
	prctl(PR_GET_NAME, comm);
	CHECK("comm", !strncmp(comm, base, 15), "%s", comm);
	big[0] = 1;
	CHECK("4MiB-of-stack", big[0] == 1, "touched");
	CHECK("auxv", getauxval(AT_ENTRY) && getauxval(AT_PHDR) && getauxval(AT_RANDOM),
	      "entry 0x%lx", getauxval(AT_ENTRY));
	free(malloc(100));		/* brk */
	CHECK("brk", sbrk(1 << 20) != (void *)-1, "heap end %p", sbrk(0));
}

static long overflow(long n)
{
	volatile char pad[4096];

	pad[0] = n;
	return n < 0 ? 0 : overflow(n + 1) + pad[0];
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(mode, "null"))
		return *(volatile int *)NULL;
	if (!strcmp(mode, "ud2"))
		asm volatile("ud2");
	if (!strcmp(mode, "div"))
		asm volatile("xor %%edx, %%edx; mov $1, %%eax; divl %0"
			     : : "r"(0) : "eax", "edx");
	if (!strcmp(mode, "stack"))
		return overflow(0);
	if (!strcmp(mode, "spin"))
		for (;;)
			asm volatile("pause");
	if (!find_loop()) {
		printf("not under pv-run\n");
		return 2;
	}
	if (!strcmp(mode, "write"))
		return *(volatile char *)loop = 1;
	printf("relay loop at %p\n", loop);
	test_environment(argv);
	test_kernel_access();
	test_proc_mem();
	test_mappings();
	test_escape();
	test_vcpu_fd();
	printf("PV_RT %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

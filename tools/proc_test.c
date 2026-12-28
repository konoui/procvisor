// SPDX-License-Identifier: GPL-2.0
/*
 * Processes started from inside the VM (pv-run proc_test).
 *
 *   proc_test all      fork, vfork, posix_spawn, exec
 *   proc_test inside   exit status 0 if this process is inside a VM
 *   proc_test ident    what the process knows about itself, to compare
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <asm/hwcap2.h>
#include <asm/prctl.h>
#include <unistd.h>

#include "test.h"

extern char **environ;
static int xom;
static __thread int tls_value = 77;
static char *self;

/* Can the kernel read this program's code for it? */
static int code_readable(void)
{
	int p[2], r;

	if (pipe(p))
		return -1;
	r = write(p[1], (void *)inside, 8);
	close(p[0]);
	close(p[1]);
	return r == 8;
}

static int status_of(pid_t pid)
{
	int st;

	while (waitpid(pid, &st, 0) < 0)
		if (errno != EINTR)
			return -1;
	return st;
}

static int run(char *const argv[])
{
	pid_t pid = fork();

	if (!pid) {
		execv(argv[0], argv);
		_exit(99);
	}
	return status_of(pid);
}

static int child_checks(pid_t parent, volatile int *data)
{
	if (getppid() != parent || getpid() == parent)
		return 10;
	if (tls_value != 77 || *data != 1)
		return 11;
	if (!inside())
		return 12;
	if (code_readable() == xom)
		return 13;
	*data = 2;
	return 42;
}

/* fork by hand, to see registers that a C function would not keep. */
static int fork_keeps_registers(void)
{
	unsigned long r12 = 0x1234567, r15 = 0x7654321, in = 0x1122334455667788, out = 0;
	register unsigned long a12 asm("r12") = r12, a15 asm("r15") = r15;
	long ret;

	asm volatile("movq %[in], %%xmm13\n\tsyscall\n\tmovq %%xmm13, %[out]"
		     : "=a"(ret), [out] "=r"(out), "+r"(a12), "+r"(a15)
		     : "a"((long)SYS_fork), [in] "r"(in) : "rcx", "r11", "xmm13", "memory");
	if (!ret)
		syscall(SYS_exit_group, out == in && a12 == r12 && a15 == r15 ? 42 : 1);
	return status_of(ret);
}

static unsigned long gs_base(void)
{
	unsigned long v;

	asm volatile("rdgsbase %0" : "=r"(v));
	return v;
}

static void *gs_thread(void *ret)
{
	*(unsigned long *)ret = gs_base();
	return NULL;
}

/* WRFSBASE and WRGSBASE: the module does not see the guest change these. */
static void test_bases(void)
{
	const unsigned long set = 0x123456789000;
	unsigned long fs = 0, gs = 0, thread = 0;
	pthread_t th;
	long ret;
	int st;

	if (!(getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE)) {
		printf("no FSGSBASE\n");
		return;
	}
	/* No C code, which may use thread-local storage, while FS is off. */
	asm volatile("rdfsbase %%r12\n\twrfsbase %[set]\n\tsyscall\n\twrfsbase %%r12"
		     : "=a"(ret)
		     : "a"((long)SYS_arch_prctl), "D"((long)ARCH_GET_FS), "S"(&fs), [set] "r"(set)
		     : "rcx", "r11", "r12", "memory");
	CHECK("get-fs-after-wrfsbase", !ret && fs == set, "0x%lx", fs);

	asm volatile("wrgsbase %0" : : "r"(set));
	ret = syscall(SYS_arch_prctl, ARCH_GET_GS, &gs);
	CHECK("get-gs-after-wrgsbase", !ret && gs == set, "0x%lx", gs);
	asm volatile("wrgsbase %0" : : "r"(set + 1));
	st = fork();
	if (!st)
		_exit(gs_base() == set + 1 ? 42 : 1);
	st = status_of(st);
	CHECK("fork-keeps-gs-base", st == 42 << 8, "status 0x%x", st);
	asm volatile("wrgsbase %0" : : "r"(set + 2));
	if (!pthread_create(&th, NULL, gs_thread, &thread))
		pthread_join(th, NULL);
	CHECK("thread-keeps-gs-base", thread == set + 2, "0x%lx", thread);
	CHECK("gs-base-unchanged", gs_base() == set + 2, "0x%lx", gs_base());

	/* Set by a system call, then not to be overwritten with an older value. */
	ret = syscall(SYS_arch_prctl, ARCH_SET_GS, set + 3);
	gs = 0;
	ret |= syscall(SYS_arch_prctl, ARCH_GET_GS, &gs);
	CHECK("get-gs-after-set-gs", !ret && gs == set + 3 && gs_base() == set + 3, "0x%lx", gs);
	asm volatile("wrgsbase %0" : : "r"(0UL));
}

static void test_fork(void)
{
	volatile int *data = mmap(NULL, PG, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	static const unsigned char ret42[] = { 0xb8, 42, 0, 0, 0, 0xc3 };
	pid_t parent = getpid(), pid;
	char byte = 1;
	struct iovec me = { &byte, 1 }, it = { &byte, 1 };
	int st, i, bad = 0, fd, lowest;
	char *code;

	CHECK("parent-inside", inside(), "before any fork");
	*data = 1;
	pid = fork();
	if (!pid)
		_exit(child_checks(parent, data));
	st = status_of(pid);
	CHECK("fork", WIFEXITED(st) && WEXITSTATUS(st) == 42, "status 0x%x", st);
	CHECK("fork-copies-memory", *data == 1, "parent sees %d", *data);
	st = fork_keeps_registers();
	CHECK("fork-keeps-registers", st == 42 << 8, "status 0x%x", st);

	pid = fork();
	if (!pid) {
		pid = fork();
		if (!pid) {
			pid = fork();
			if (!pid)
				_exit(inside() && code_readable() != xom ? 42 : 1);
			_exit(WEXITSTATUS(status_of(pid)));
		}
		_exit(WEXITSTATUS(status_of(pid)));
	}
	st = status_of(pid);
	CHECK("fork-of-a-fork", st == 42 << 8, "status 0x%x", st);

	/* Each side changes its mappings; the other must not notice. */
	code = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memcpy(code, ret42, sizeof(ret42));
	mprotect(code, PG, PROT_READ | PROT_EXEC);
	pid = fork();
	if (!pid) {
		i = ((int (*)(void))code)();
		munmap(code, PG);
		_exit(i);
	}
	st = status_of(pid);
	CHECK("fork-own-mappings", st == 42 << 8 && ((int (*)(void))code)() == 42,
	      "status 0x%x", st);

	fd = dup(0);
	close(fd);
	pid = fork();
	if (!pid) {
		lowest = dup(0);
		_exit(lowest == fd ? 42 : 1);
	}
	st = status_of(pid);
	CHECK("fork-fd-numbers", st == 42 << 8, "status 0x%x", st);

	pid = fork();
	if (!pid)
		for (;;)
			;
	i = process_vm_writev(pid, &me, 1, &it, 1, 0);
	CHECK("write-to-other-process", i == -1 && errno == EPERM, "%s", strerror(errno));
	kill(pid, SIGKILL);
	st = status_of(pid);
	CHECK("kill-child", WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "status 0x%x", st);

	/* Some die before they are set up. */
	for (i = 0; i < 400; i++) {
		pid = fork();
		if (!pid)
			_exit(42);
		if (pid < 0) {
			bad++;
			continue;
		}
		if (i % 2)
			kill(pid, SIGKILL);
		st = status_of(pid);
		bad += st != 42 << 8 && !(i % 2 && st == SIGKILL);
	}
	CHECK("many-forks", !bad, "%d of 400 wrong", bad);

	/* Stopped and continued at any point of the set-up, also pv-run's. */
	for (bad = 0, i = 0; i < 400; i++) {
		char *in[] = { self, "inside", NULL };

		pid = fork();
		if (!pid) {
			if (i % 2)
				execv(self, in);
			_exit(0);
		}
		usleep(i % 2 ? i * 5 : 0);
		kill(pid, SIGSTOP);
		kill(pid, SIGCONT);
		st = status_of(pid);
		bad += st != 0;
	}
	CHECK("stop-and-continue", !bad, "%d of 400 wrong", bad);
}

static void test_refused(void)
{
	int r;

	r = syscall(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0);
	if (!r)
		_exit(0);
	CHECK("clone-files", r == -1 && errno == ENOSYS, "refused: %s", strerror(errno));
}

static void test_exec(void)
{
	char *in[] = { self, "inside", xom ? "xom" : NULL, NULL };
	char *none[] = { "/no/such/program", NULL }, *elf32[] = { "/tmp/pv_elf32", NULL };
	unsigned char head[64] = { 0x7f, 'E', 'L', 'F', 1, 1, 1, 0, [16] = 2, [18] = 3 };
	pid_t pid;
	int st, fd;
	FILE *p;
	char line[64] = "";

	st = run(in);
	CHECK("exec", st == 0, "status 0x%x", st);
	pid = vfork();
	if (!pid) {
		execv(in[0], in);
		_exit(99);
	}
	st = status_of(pid);
	CHECK("vfork-exec", st == 0, "status 0x%x", st);
	st = posix_spawn(&pid, in[0], NULL, NULL, in, environ);
	CHECK("posix_spawn", !st && status_of(pid) == 0, "%s", strerror(st));
	st = posix_spawn(&pid, none[0], NULL, NULL, none, environ);
	CHECK("posix_spawn-missing", st == ENOENT || status_of(pid) == 127 << 8,
	      "returned %d", st);

	CHECK("exec-missing", execv(none[0], none) == -1 && errno == ENOENT, "%s",
	      strerror(errno));
	fd = open(elf32[0], O_CREAT | O_TRUNC | O_WRONLY, 0755);
	st = write(fd, head, sizeof(head));
	close(fd);
	CHECK("exec-32-bit", execv(elf32[0], elf32) == -1 && errno == EACCES, "%s",
	      strerror(errno));
	unlink(elf32[0]);
	fd = open(self, O_RDONLY | O_CLOEXEC);
	pid = fork();
	if (!pid) {
		in[2] = NULL;
		fcntl(fd, F_SETFD, 0);
		fexecve(fd, in, environ);
		_exit(99);
	}
	st = status_of(pid);
	close(fd);
	CHECK("fexecve", st == 0, "status 0x%x", st);
	st = system("exit 3");
	CHECK("system", st == 3 << 8, "status 0x%x", st);
	p = popen("echo hello | tr a-z A-Z", "r");
	CHECK("popen", p && fgets(line, sizeof(line), p) && !strcmp(line, "HELLO\n"), "%s", "read");
	pclose(p);
}

static void ident(int argc, char **argv)
{
	const char *files[] = { "/proc/self/comm", "/proc/self/cmdline" };
	char buf[4096];
	int i, n, fd;

	for (i = 0; i < argc; i++)
		printf("argv[%d] = %s\n", i, argv[i]);
	printf("execfn = %s\n", (char *)getauxval(AT_EXECFN));
	n = readlink("/proc/self/exe", buf, sizeof(buf));
	printf("exe = %.*s\n", n, buf);
	for (i = 0; i < 2; i++) {
		fd = open(files[i], O_RDONLY);
		n = read(fd, buf, sizeof(buf));
		close(fd);
		while (n > 0 && !buf[n - 1])
			n--;
		for (fd = 0; fd < n; fd++)
			buf[fd] = buf[fd] ? buf[fd] : '|';
		printf("%s = %.*s\n", files[i], n, buf);
	}
	printf("lowest fd = %d\n", dup(0));
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";

	setvbuf(stdout, NULL, _IOLBF, 0);
	self = argv[0];
	if (!strcmp(mode, "inside")) {
		if (!inside())
			return 1;
		return argc > 2 && code_readable() ? 2 : 0;
	}
	if (!strcmp(mode, "ident")) {
		ident(argc, argv);
		return 0;
	}
	xom = !code_readable();
	printf("XoM is %s\n", xom ? "on" : "off");
	test_fork();
	test_bases();
	test_refused();
	test_exec();
	return verdict("PV_PROC");
}

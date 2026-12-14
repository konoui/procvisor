// SPDX-License-Identifier: GPL-2.0
/*
 * Signal handlers. Everything here also holds natively, except that handlers
 * run in the VM ("sig_test native" leaves that check out).
 *
 *   sig_test [native]
 *   sig_test xom       survives reading its own code? (it must not)
 *   sig_test forge     returns from a handler to a non-canonical address
 *   sig_test inherited exit status: 1 if SIGUSR1 is blocked + 2 if it is ignored
 *                      + 4 if SIGUSR2 has a handler or is ignored
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include "pv_ioctl.h"

static int failures, native;
static char *self;

#define CHECK(name, cond, ...)							\
	do {									\
		int ok_ = !!(cond);						\
		printf("PV_CHECK %-24s %s ", name, ok_ ? "ok  " : "FAIL");	\
		printf(__VA_ARGS__);						\
		printf("\n");							\
		failures += !ok_;						\
	} while (0)

static int inside(void)
{
	int fd = open("/dev/procvisor", O_RDWR | O_CLOEXEC), r, e;

	if (fd < 0)
		return 0;
	r = ioctl(fd, PV_IOC_CREATE_VM);
	e = errno;
	close(fd);
	return r < 0 && e == ENOTTY;
}

static volatile sig_atomic_t count, depth, max_depth, was_inside, last_code, last_pid, last_value;
static void *volatile last_addr;
static volatile int skip;
static sigjmp_buf jump;

static void set(int sig, void (*h)(int, siginfo_t *, void *), int flags, int also)
{
	struct sigaction sa = { .sa_sigaction = h, .sa_flags = flags | SA_SIGINFO };

	if (also)
		sigaddset(&sa.sa_mask, also);
	if (sigaction(sig, &sa, NULL))
		perror("sigaction");
}

static void counting(int sig, siginfo_t *si, void *uc)
{
	(void)sig, (void)uc;
	count++;
	last_code = si->si_code;
	last_pid = si->si_pid;
	last_value = si->si_value.sival_int;
}

static void nesting(int sig, siginfo_t *si, void *uc)
{
	(void)si, (void)uc;
	depth++;
	if (depth > max_depth)
		max_depth = depth;
	if (depth < 3 && count < 5)
		raise(sig);
	depth--;
	count++;
}

static void checking(int sig, siginfo_t *si, void *uc)
{
	(void)sig, (void)si, (void)uc;
	was_inside = inside();
	count++;
}

static void clobbering(int sig, siginfo_t *si, void *uc)
{
	(void)sig, (void)si, (void)uc;
	asm volatile("pcmpeqb %%xmm0, %%xmm0\n\tmovdqa %%xmm0, %%xmm7\n\tmovdqa %%xmm0, %%xmm15"
		     : : : "xmm0", "xmm7", "xmm15");
	count++;
}

static void fixing(int sig, siginfo_t *si, void *uc)
{
	(void)sig;
	count++;
	last_addr = si->si_addr;
	last_code = si->si_code;
	((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP] += skip;
}

static void jumping(int sig, siginfo_t *si, void *uc)
{
	(void)sig, (void)uc;
	last_addr = si->si_addr;
	siglongjmp(jump, 1);
}

static void forging(int sig, siginfo_t *si, void *uc)
{
	(void)sig, (void)si;
	((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP] = 0x8000000000000000;
}

static long ms_since(const struct timespec *t)
{
	struct timespec n;

	clock_gettime(CLOCK_MONOTONIC, &n);
	return (n.tv_sec - t->tv_sec) * 1000 + (n.tv_nsec - t->tv_nsec) / 1000000;
}

static void timer_ms(int first, int every)
{
	struct itimerval it = { { 0, every * 1000 }, { 0, first * 1000 } };

	setitimer(ITIMER_REAL, &it, NULL);
}

static void test_basics(void)
{
	struct sigaction old;
	union sigval val = { .sival_int = 4711 };
	sigset_t s, pend;

	set(SIGUSR1, checking, 0, 0);
	raise(SIGUSR1);
	CHECK("handler-runs", count == 1 && (native || was_inside), "in the VM: %d", (int)was_inside);

	set(SIGUSR1, counting, 0, 0);
	count = 0;
	sigqueue(getpid(), SIGUSR1, val);
	CHECK("siginfo", count == 1 && last_code == SI_QUEUE && last_pid == getpid() &&
	      last_value == 4711, "value %d", (int)last_value);
	sigaction(SIGUSR1, NULL, &old);
	CHECK("sigaction-old", old.sa_sigaction == counting && (old.sa_flags & SA_SIGINFO), "kept");

	count = 0;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	sigprocmask(SIG_BLOCK, &s, NULL);
	raise(SIGUSR1);
	raise(SIGUSR1);
	sigpending(&pend);
	CHECK("blocked", count == 0 && sigismember(&pend, SIGUSR1), "pending");
	sigprocmask(SIG_UNBLOCK, &s, NULL);
	CHECK("unblocked", count == 1, "delivered %d time", (int)count);

	count = 0;
	set(SIGUSR1, nesting, SA_NODEFER, 0);
	raise(SIGUSR1);
	CHECK("SA_NODEFER", count == 3 && max_depth == 3, "depth %d", (int)max_depth);
	count = max_depth = 0;
	set(SIGUSR1, nesting, 0, 0);
	raise(SIGUSR1);
	CHECK("deferred", max_depth == 1 && count >= 3, "depth %d", (int)max_depth);

	count = 0;
	set(SIGUSR1, counting, SA_RESETHAND, 0);
	raise(SIGUSR1);
	sigaction(SIGUSR1, NULL, &old);
	CHECK("SA_RESETHAND", count == 1 && old.sa_handler == SIG_DFL, "reset");
	CHECK("SIGKILL", sigaction(SIGKILL, &old, NULL) == -1 && errno == EINVAL, "refused");
}

static void test_registers(void)
{
	uint64_t in[6] = { 1, 2, 3, 4, 5, 6 }, out[6] = { 0 };
	unsigned long loops = 0, bad = 0, sum = 0, want = 0, i;

	/* Interrupted at any instruction of this loop. */
	set(SIGALRM, clobbering, 0, 0);
	count = 0;
	timer_ms(1, 1);
	while (count < 300) {
		asm volatile("movdqu (%1), %%xmm0\n\tmovdqu 16(%1), %%xmm7\n\tmovdqu 32(%1), %%xmm15\n\t"
			     "mov $2000, %%ecx\n"
			     "1:	add $3, %0\n\tdec %%ecx\n\tjnz 1b\n\t"
			     "movdqu %%xmm0, (%2)\n\tmovdqu %%xmm7, 16(%2)\n\tmovdqu %%xmm15, 32(%2)"
			     : "+r"(sum) : "r"(in), "r"(out)
			     : "rcx", "xmm0", "xmm7", "xmm15", "memory", "cc");
		want += 6000;
		bad += sum != want;
		for (i = 0; i < 6; i++)
			bad += in[i] != out[i];
		loops++;
	}
	timer_ms(0, 0);
	CHECK("registers-and-fpu", !bad, "%lu loops, %d signals", loops, (int)count);
}

static void test_interrupted_calls(void)
{
	struct timespec t, req = { 1, 0 }, rem = { 0, 0 };
	struct epoll_event ev;
	char c = 0;
	int p[2], r, ep = epoll_create1(0);
	pid_t pid;

	if (pipe(p))
		exit(1);
	set(SIGALRM, counting, 0, 0);
	count = 0;
	timer_ms(50, 0);
	r = read(p[0], &c, 1);
	CHECK("read-EINTR", r == -1 && errno == EINTR && count == 1, "returned %d", r);

	set(SIGALRM, counting, SA_RESTART, 0);
	count = 0;
	pid = fork();
	if (!pid) {
		usleep(200000);
		r = write(p[1], "x", 1);
		_exit(0);
	}
	timer_ms(50, 0);
	r = read(p[0], &c, 1);
	CHECK("read-SA_RESTART", r == 1 && c == 'x' && count == 1, "returned %d", r);
	while (waitpid(pid, NULL, 0) < 0)
		;

	count = 0;
	timer_ms(50, 0);
	clock_gettime(CLOCK_MONOTONIC, &t);
	r = nanosleep(&req, &rem);
	CHECK("nanosleep", r == -1 && errno == EINTR && count == 1 && rem.tv_nsec > 800000000 &&
	      ms_since(&t) < 500, "%ld ms left", rem.tv_nsec / 1000000);
	timer_ms(50, 0);
	r = epoll_wait(ep, &ev, 1, 2000);
	CHECK("epoll-EINTR", r == -1 && errno == EINTR, "returned %d", r);
	timer_ms(50, 0);
	r = pause();
	CHECK("pause", r == -1 && errno == EINTR, "returned %d", r);

	/*
	 * A signal that is blocked must not be noticed. With another handler
	 * in place, the module has to look which signal it was.
	 */
	{
		sigset_t s;

		set(SIGUSR2, counting, 0, 0);
		sigemptyset(&s);
		sigaddset(&s, SIGALRM);
		sigprocmask(SIG_BLOCK, &s, NULL);
		count = 0;
		timer_ms(50, 0);
		clock_gettime(CLOCK_MONOTONIC, &t);
		r = epoll_wait(ep, &ev, 1, 200);
		CHECK("blocked-epoll", r == 0 && !count && ms_since(&t) >= 190, "returned %d", r);
		timer_ms(50, 0);
		req = (struct timespec){ 0, 200000000 };
		clock_gettime(CLOCK_MONOTONIC, &t);
		r = nanosleep(&req, NULL);
		CHECK("blocked-nanosleep", r == 0 && ms_since(&t) >= 190 && ms_since(&t) < 400,
		      "%ld ms", ms_since(&t));
		sigprocmask(SIG_UNBLOCK, &s, NULL);
		CHECK("then-delivered", count == 1, "%d", (int)count);
	}
	close(ep);
	close(p[0]);
	close(p[1]);
}

/* A lost wakeup here means a hang: the child sends the next one only after a reply. */
static void test_wakeups(const char *name, int how)
{
	sigset_t block, none, old;
	int i, bad = 0, p[2], r = 0, n = 3000;
	struct pollfd pfd;
	fd_set fds;
	pid_t pid, me = getpid();
	char c;

	if (pipe(p))
		exit(1);
	sigemptyset(&none);
	sigemptyset(&block);
	sigaddset(&block, SIGUSR2);
	sigprocmask(SIG_BLOCK, &block, &old);
	set(SIGUSR2, counting, 0, 0);
	count = 0;
	pid = fork();
	if (!pid) {
		for (i = 0; i < n; i++) {
			kill(me, SIGUSR2);
			if (read(p[0], &c, 1) != 1)
				break;
		}
		_exit(0);
	}
	for (i = 0; i < n; i++) {
		switch (how) {
		case 0:
			r = sigsuspend(&none);
			break;
		case 1:
			pfd = (struct pollfd){ p[0], POLLPRI, 0 };
			r = ppoll(&pfd, 1, NULL, &none);
			break;
		case 2:
			FD_ZERO(&fds);
			r = pselect(1, NULL, NULL, &fds, NULL, &none);
			break;
		case 3:			/* not blocked at all: interrupts anything */
			sigprocmask(SIG_SETMASK, &none, NULL);
			while (count <= i)
				getppid();
			r = -1;
			errno = EINTR;
			break;
		}
		bad += r != -1 || errno != EINTR || count != i + 1;
		if (write(p[1], "x", 1) != 1)
			bad++;
	}
	sigprocmask(SIG_SETMASK, &old, NULL);
	while (waitpid(pid, NULL, 0) < 0)
		;
	CHECK(name, !bad, "%d of %d wrong", bad, n);
	close(p[0]);
	close(p[1]);
}

/* System calls neither lost nor made twice under a storm of signals. */
static void test_storm(void)
{
	int p[2], i, bad = 0, r;
	unsigned int in, out;

	if (pipe(p))
		exit(1);
	set(SIGALRM, counting, SA_RESTART, 0);
	count = 0;
	timer_ms(1, 1);
	for (i = 0; i < 60000; i++) {
		in = i;
		r = write(p[1], &in, sizeof(in));
		bad += r != sizeof(in);
		r = read(p[0], &out, sizeof(out));
		bad += r != sizeof(out) || out != in;
	}
	timer_ms(0, 0);
	CHECK("storm", !bad && count > 20, "%d wrong, %d signals", bad, (int)count);
	close(p[0]);
	close(p[1]);
}

static volatile char *wild = (volatile char *)0x1000;

#pragma GCC diagnostic ignored "-Winfinite-recursion"
static __attribute__((noinline)) int overflow(int n)
{
	volatile char a[4096];

	a[0] = n;
	return overflow(n + 1) + a[0];
}

static void test_faults(void)
{
	char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	stack_t ss = { .ss_sp = malloc(65536), .ss_size = 65536 }, old;

	set(SIGSEGV, fixing, 0, 0);
	count = 0;
	skip = 2;			/* movb %al, (%rcx) */
	asm volatile("movb %%al, (%%rcx)" : : "a"(1), "c"(wild) : "memory");
	CHECK("SIGSEGV", count == 1 && last_addr == wild && last_code == SEGV_MAPERR, "at %p",
	      last_addr);
	asm volatile("movb %%al, (%%rcx)" : : "a"(1), "c"(ro) : "memory");
	CHECK("SIGSEGV-read-only", count == 2 && last_addr == ro && last_code == SEGV_ACCERR,
	      "at %p", last_addr);
	set(SIGILL, fixing, 0, 0);
	asm volatile("ud2");
	CHECK("SIGILL", count == 3, "skipped");
	set(SIGFPE, fixing, 0, 0);
	asm volatile("divl %%ecx" : : "a"(1), "d"(0), "c"(0) : "cc");
	CHECK("SIGFPE", count == 4 && last_code == FPE_INTDIV, "skipped");
	skip = 0;
	set(SIGTRAP, fixing, 0, 0);
	asm volatile("int3");
	CHECK("SIGTRAP", count == 5, "went on");

	sigaltstack(&ss, NULL);
	set(SIGSEGV, jumping, SA_ONSTACK, 0);
	if (!sigsetjmp(jump, 1))
		overflow(0);
	else
		count++;
	sigaltstack(NULL, &old);
	CHECK("stack-overflow", count == 6 && old.ss_sp == ss.ss_sp && !old.ss_flags,
	      "handled on the alternate stack");
	signal(SIGSEGV, SIG_DFL);
}

static void test_children(void)
{
	sigset_t s, old;
	struct signalfd_siginfo si;
	struct timespec zero = { 0, 0 };
	int st = 0, fd, r;
	pid_t pid;
	char *in[] = { self, "inherited", NULL };

	set(SIGCHLD, counting, SA_RESTART, 0);
	count = 0;
	pid = fork();
	if (!pid)
		_exit(5);
	while (waitpid(pid, &st, 0) < 0)
		;
	CHECK("SIGCHLD", count == 1 && st == 5 << 8 && last_pid == pid, "status 0x%x", st);

	/* A handler is inherited by fork ... */
	set(SIGUSR2, counting, 0, 0);
	count = 0;
	pid = fork();
	if (!pid) {
		raise(SIGUSR2);
		_exit(count == 1 && (native || inside()) ? 42 : 1);
	}
	while (waitpid(pid, &st, 0) < 0)
		;
	CHECK("fork-keeps-handlers", st == 42 << 8, "status 0x%x", st);

	/* ... and reset by exec, which keeps the mask and what is ignored. */
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	sigprocmask(SIG_BLOCK, &s, &old);
	signal(SIGUSR1, SIG_IGN);
	pid = fork();
	if (!pid) {
		execv(self, in);
		_exit(99);
	}
	while (waitpid(pid, &st, 0) < 0)
		;
	CHECK("exec", st == 3 << 8, "status 0x%x", st);

	set(SIGUSR1, counting, 0, 0);
	count = 0;
	fd = signalfd(-1, &s, SFD_NONBLOCK);
	raise(SIGUSR1);
	r = read(fd, &si, sizeof(si));
	CHECK("signalfd", r == sizeof(si) && si.ssi_signo == SIGUSR1 && !count, "read %d", r);
	raise(SIGUSR1);
	r = sigtimedwait(&s, NULL, &zero);
	CHECK("sigtimedwait", r == SIGUSR1 && !count, "returned %d", r);
	close(fd);
	sigprocmask(SIG_SETMASK, &old, NULL);
	signal(SIGUSR1, SIG_DFL);
	signal(SIGCHLD, SIG_DFL);

	pid = fork();
	if (!pid) {
		signal(SIGTERM, SIG_DFL);
		pause();
		_exit(1);
	}
	usleep(10000);
	kill(pid, SIGTERM);
	waitpid(pid, &st, 0);
	CHECK("default-kills", WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, "status 0x%x", st);
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "";

	setvbuf(stdout, NULL, _IOLBF, 0);
	self = argv[0];
	native = !strcmp(mode, "native");
	if (!strcmp(mode, "xom")) {
		set(SIGSEGV, jumping, 0, 0);
		if (!sigsetjmp(jump, 1))
			return *(volatile unsigned char *)main;
		return 0;
	}
	if (!strcmp(mode, "forge")) {
		set(SIGUSR1, forging, 0, 0);
		raise(SIGUSR1);
		return 0;
	}
	if (!strcmp(mode, "inherited")) {
		struct sigaction a, b;
		sigset_t s;

		sigprocmask(SIG_BLOCK, NULL, &s);
		sigaction(SIGUSR1, NULL, &a);
		sigaction(SIGUSR2, NULL, &b);
		return sigismember(&s, SIGUSR1) + 2 * (a.sa_handler == SIG_IGN) +
		       4 * (b.sa_handler != SIG_DFL);
	}
	test_basics();
	test_registers();
	test_interrupted_calls();
	test_wakeups("wakeups-sigsuspend", 0);
	test_wakeups("wakeups-ppoll", 1);
	test_wakeups("wakeups-pselect", 2);
	test_wakeups("wakeups-running", 3);
	test_storm();
	test_faults();
	test_children();
	printf("PV_SIG %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures != 0;
}

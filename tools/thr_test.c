// SPDX-License-Identifier: GPL-2.0
/*
 * Threads. Everything here also holds natively, except that they run in the VM
 * and cannot get at /proc/self/mem ("thr_test native" leaves that out).
 *
 *   thr_test [native]
 *   thr_test xom	a thread reads the program's own code (must not survive)
 *   thr_test crash	a thread dereferences NULL
 *   thr_test leader	the first thread ends before the others; exit status 5
 *   thr_test exec	a thread calls exec; exit status 6
 *   thr_test execs	several do at once; exit status 6
 *   thr_test spin	four threads run until killed
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "pv_ioctl.h"

#define PG	4096UL

static int failures, native;
static char *self;
static atomic_int stop;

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

static void start(pthread_t *t, void *(*fn)(void *), void *arg)
{
	int r = pthread_create(t, NULL, fn, arg);

	if (r) {
		printf("pthread_create: %s\n", strerror(r));
		exit(1);
	}
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void ms(int n) { usleep(n * 1000); }

/* ---- state of their own ---- */

static __thread long tls = 42;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long shared;
static atomic_int bad, in_vm;

static void *worker(void *arg)
{
	long n = (long)arg;
	double x = n, y = n;

	if (inside())
		in_vm++;
	if (tls != 42)
		bad++;
	tls = n;
	for (int i = 0; i < 20000; i++) {
		pthread_mutex_lock(&lock);
		shared++;
		pthread_mutex_unlock(&lock);
		x = x * 1.0000001 + 1;
		y = y * 1.0000001 + 1;
		if (i % 1000 == 0)
			sched_yield();
	}
	if (x != y || tls != n)
		bad++;
	return (void *)(n * 2);
}

static void test_basics(void)
{
	pthread_t t[8];
	void *r;

	for (long i = 0; i < 8; i++)
		start(&t[i], worker, (void *)i);
	for (long i = 0; i < 8; i++) {
		pthread_join(t[i], &r);
		if (r != (void *)(i * 2))
			bad++;
	}
	CHECK("mutex", shared == 160000, "%ld", shared);
	CHECK("tls-fpu-results", !bad, "%d wrong", bad);
	if (!native)
		CHECK("threads-in-the-vm", in_vm == 8, "%d of 8", in_vm);
}

static void *nothing(void *arg) { return arg; }

static void test_many(void)
{
	pthread_t t[50];
	double t0 = now();

	for (int i = 0; i < 60; i++) {
		for (int j = 0; j < 50; j++)
			start(&t[j], nothing, NULL);
		for (int j = 0; j < 50; j++)
			pthread_join(t[j], NULL);
	}
	CHECK("3000-threads", 1, "%.0f us each", (now() - t0) / 3000 * 1e6);
}

/* ---- signals ---- */

static atomic_int got, wrong_thread;
static pthread_t target;

static void on_signal(int sig)
{
	(void)sig;
	got++;
	if (target && !pthread_equal(target, pthread_self()))
		wrong_thread++;
}

static void handle(int sig, void (*h)(int), int flags)
{
	struct sigaction sa = { .sa_handler = h, .sa_flags = flags };

	sigaction(sig, &sa, NULL);
}

static void *spinner(void *arg)
{
	(void)arg;
	while (!stop)
		;
	return NULL;
}

static void *sleeper(void *arg)
{
	(void)arg;
	while (!stop)
		poll(NULL, 0, 1000);
	return NULL;
}

static void *waiter(void *arg)
{
	int sig;

	sigwait(arg, &sig);
	return (void *)(long)sig;
}

static void *reader(void *arg)
{
	char c;

	return (void *)read(*(int *)arg, &c, 1);
}

static void wait_for(atomic_int *v, int n)
{
	for (int i = 0; i < 2000 && *v < n; i++)
		ms(1);
}

static void test_signals(void)
{
	pthread_t t[4];
	sigset_t set;
	int fd[2], n;
	void *r;

	/* The handler is installed while the others already run. */
	stop = 0;
	start(&t[0], spinner, NULL);
	start(&t[1], sleeper, NULL);
	ms(20);
	handle(SIGUSR1, on_signal, SA_RESTART);
	for (int i = 0; i < 2; i++) {
		target = t[i];
		got = wrong_thread = 0;
		for (n = 1; n <= 200; n++) {
			pthread_kill(t[i], SIGUSR1);
			wait_for(&got, n);
		}
		CHECK(i ? "to-a-sleeper" : "to-a-spinner", got == 200 && !wrong_thread,
		      "%d, %d in the wrong thread", got, wrong_thread);
	}
	/* To the process: exactly one takes it. */
	target = 0;
	got = 0;
	for (n = 1; n <= 500; n++) {
		kill(getpid(), SIGUSR1);
		wait_for(&got, n);
	}
	ms(20);
	CHECK("to-the-process", got == 500, "%d of 500", got);
	stop = 1;
	pthread_join(t[0], NULL);
	pthread_join(t[1], NULL);

	/* Only the thread that has it unblocked is interrupted. */
	sigemptyset(&set);
	sigaddset(&set, SIGUSR2);
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	start(&t[0], waiter, &set);
	ms(20);
	kill(getpid(), SIGUSR2);
	pthread_join(t[0], &r);
	CHECK("sigwait", r == (void *)SIGUSR2, "signal %ld", (long)r);
	pthread_sigmask(SIG_UNBLOCK, &set, NULL);

	/* A signal one thread takes must not show in another one's call. */
	if (pipe(fd))
		exit(1);
	handle(SIGUSR1, on_signal, 0);
	start(&t[0], reader, &fd[0]);
	ms(20);
	got = 0;
	for (n = 1; n <= 100; n++) {
		pthread_kill(pthread_self(), SIGUSR1);
		wait_for(&got, n);
	}
	if (write(fd[1], "x", 1) != 1)
		exit(1);
	pthread_join(t[0], &r);
	CHECK("not-interrupted", r == (void *)1, "read returned %ld", (long)r);

	/* These two use signals inside libc. */
	start(&t[0], reader, &fd[0]);
	ms(20);
	pthread_cancel(t[0]);
	pthread_join(t[0], &r);
	CHECK("pthread_cancel", r == PTHREAD_CANCELED, "%p", r);
	stop = 0;
	start(&t[0], spinner, NULL);
	start(&t[1], sleeper, NULL);
	n = setresuid(-1, -1, 0);
	CHECK("setresuid-in-all", !n, "returned %d", n);
	stop = 1;
	pthread_join(t[0], NULL);
	pthread_join(t[1], NULL);
	close(fd[0]);
	close(fd[1]);
}

/* ---- memory ---- */

/*
 * Makes code and data at addresses that other threads have just given up. If
 * the module confuses the order, data is taken for code, or the other way round.
 */
static void *mapper(void *arg)
{
	static const unsigned char code[] = { 0xb8, 1, 0, 0, 0, 0xc3 };	/* mov $1, %eax; ret */
	unsigned int seed = (long)arg;
	long rounds = 0;

	while (!stop) {
		int exec = rand_r(&seed) & 1;
		unsigned char *p = mmap(NULL, PG, PROT_READ | PROT_WRITE,
					MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

		if (p == MAP_FAILED) {
			bad++;
			break;
		}
		memcpy(p, code, sizeof(code));
		p[1] = seed;
		if (exec) {
			if (mprotect(p, PG, PROT_READ | PROT_EXEC) ||
			    ((int (*)(void))p)() != (int)(seed & 0xff))
				bad++;
		} else {
			if (mprotect(p, PG, PROT_READ) || p[1] != (seed & 0xff))
				bad++;
		}
		munmap(p, PG);
		rounds++;
	}
	return (void *)rounds;
}

static void test_mappings(void)
{
	pthread_t t[4];
	long rounds = 0;
	void *r;

	bad = stop = 0;
	for (long i = 0; i < 4; i++)
		start(&t[i], mapper, (void *)(i + 1));
	ms(3000);
	stop = 1;
	for (int i = 0; i < 4; i++) {
		pthread_join(t[i], &r);
		rounds += (long)r;
	}
	CHECK("map-and-unmap", !bad, "%d wrong in %ld rounds", bad, rounds);
}

static void test_fork(void)
{
	pthread_t t[3];
	int st, wrong = 0, n;

	bad = stop = 0;
	for (long i = 0; i < 3; i++)
		start(&t[i], mapper, (void *)(i + 1));
	for (n = 0; n < 200; n++) {
		pid_t pid = fork();

		if (!pid) {
			alarm(10);
			/* Only this thread exists here; it can start others. */
			pthread_t c;

			start(&c, nothing, (void *)7);
			void *r;

			pthread_join(c, &r);
			_exit(r == (void *)7 && (native || inside()) ? 3 : 4);
		}
		if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 3)
			wrong++;
	}
	stop = 1;
	for (int i = 0; i < 3; i++)
		pthread_join(t[i], NULL);
	CHECK("fork-while-mapping", !wrong && !bad, "%d of %d children, %d mappings wrong",
	      wrong, n, bad);
}

static void *opener(void *arg)
{
	long opened = 0;

	(void)arg;
	while (!stop) {
		int fd = open("/proc/self/mem", O_RDWR);

		if (fd >= 0) {
			opened++;
			close(fd);
		}
	}
	return (void *)opened;
}

static void test_proc_mem(void)
{
	long secret = 0x1234, v, hits = 0, n;
	int fd = dup(0);		/* the number the opener gets */
	pthread_t t;
	void *r;

	close(fd);
	stop = 0;
	start(&t, opener, NULL);
	for (n = 0; n < 300000; n++)
		if (pread(fd, &v, sizeof(v), (off_t)&secret) == sizeof(v))
			hits++;
	stop = 1;
	pthread_join(t, &r);
	CHECK("proc-mem-race", !hits && !r, "%ld opened, %ld reads of %ld", (long)r, hits, n);
}

/* ---- ends of the process ---- */

static void *read_code(void *arg)
{
	(void)arg;
	return (void *)(long)*(volatile unsigned char *)(uintptr_t)read_code;
}

static void *crash(void *arg) { return (void *)(long)*(volatile int *)arg; }

static void *outlive(void *arg)
{
	(void)arg;
	ms(100);
	handle(SIGUSR1, on_signal, 0);
	got = 0;
	kill(getpid(), SIGUSR1);	/* goes to a thread that is still there */
	wait_for(&got, 1);
	exit(got == 1 && (native || inside()) ? 5 : 1);
}

/*
 * Not while threads are still being made: clone() fails with EAGAIN while
 * another thread is in exec (fs->in_exec), natively too.
 */
static atomic_int go;

static void *exec_self(void *arg)
{
	(void)arg;
	while (!go)
		;
	execl(self, self, "six", native ? "native" : NULL, NULL);
	return NULL;
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";
	pthread_t t, others[4];

	self = argv[0];
	setvbuf(stdout, NULL, _IOLBF, 0);
	native = !strcmp(argv[argc - 1], "native");
	if (!strcmp(mode, "six"))
		return native || inside() ? 6 : 1;
	if (!strcmp(mode, "xom"))
		start(&t, read_code, NULL);
	if (!strcmp(mode, "crash"))
		start(&t, crash, NULL);
	if (!strcmp(mode, "leader")) {
		start(&t, outlive, NULL);
		pthread_exit(NULL);
	}
	if (!strncmp(mode, "exec", 4)) {
		start(&others[0], spinner, NULL);
		start(&others[1], sleeper, NULL);
		for (int i = 0; i < (mode[4] ? 4 : 1); i++)
			start(&t, exec_self, NULL);
		go = 1;
	}
	if (!strcmp(mode, "spin"))
		for (int i = 0; i < 4; i++)
			start(&t, i & 1 ? spinner : sleeper, NULL);
	if (strcmp(mode, "all") && strcmp(mode, "native")) {
		pthread_join(t, NULL);
		return 0;
	}

	test_basics();
	test_many();
	test_signals();
	test_mappings();
	test_fork();
	if (!native)
		test_proc_mem();
	printf("PV_THR %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

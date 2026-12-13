// SPDX-License-Identifier: GPL-2.0
/*
 * M3 test: run functions of this process in a procvisor vCPU.
 *
 *   m3_test all       functional checks + numbers
 *   m3_test exit N    the guest calls exit(N)
 *   m3_test spin      the guest spins forever (to be killed)
 *   m3_test quick     one small call (vCPU create/destroy churn)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>

#include "libpv.h"

static int failures;

#define CHECK(name, cond, ...)							\
	do {									\
		if (cond) {							\
			printf("PV_CHECK %-22s ok   ", name);			\
		} else {							\
			printf("PV_CHECK %-22s FAIL ", name);			\
			failures++;						\
		}								\
		printf(__VA_ARGS__);						\
		printf("\n");							\
		fflush(stdout);							\
	} while (0)

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- guest functions --------------------------------------------------- */

static long fib(long n)
{
	return n < 2 ? n : fib(n - 1) + fib(n - 2);
}

static long g_fib(void *arg) { return fib((long)arg); }
static long g_nop(void *arg) { return (long)arg; }
static long g_getpid(void *arg) { (void)arg; return getpid(); }

static long g_hello(void *arg)
{
	static const char msg[] = "PV_GUEST hello from the guest via write(2)\n";

	(void)arg;
	return write(1, msg, sizeof(msg) - 1);
}

static long g_printf(void *arg)
{
	volatile double x = 1.0;
	double y = 0;
	int i;

	(void)arg;
	for (i = 0; i < 1000; i++)
		y += x / (i + 1);
	printf("PV_GUEST printf: %d %.6f %s\n", 42, y, "ok");
	fflush(stdout);
	return (long)(y * 1e6);
}

static long g_malloc(void *arg)
{
	size_t n = (size_t)arg, i;
	unsigned char *p = malloc(n);
	long sum = 0;

	if (!p)
		return -1;
	memset(p, 0x5a, n);
	for (i = 0; i < n; i += 4096)
		sum += p[i];
	free(p);
	return sum;
}

static long g_file(void *arg)
{
	const char *path = arg;
	char buf[64] = "";
	FILE *f = fopen(path, "w");

	if (!f)
		return -1;
	fprintf(f, "procvisor %d\n", 7);
	fclose(f);
	f = fopen(path, "r");
	if (!f)
		return -2;
	if (!fgets(buf, sizeof(buf), f))
		buf[0] = 0;
	fclose(f);
	unlink(path);
	return strcmp(buf, "procvisor 7\n") == 0;
}

static long g_syscalls(void *arg)
{
	long n = (long)arg, i;

	for (i = 0; i < n; i++)
		syscall(SYS_getppid);
	return n;
}

struct migrate_arg { int ncpu, rounds; };

static long g_migrate(void *arg)
{
	struct migrate_arg *m = arg;
	long bad = 0;
	int i;

	for (i = 0; i < m->rounds; i++) {
		cpu_set_t set;
		unsigned int cpu = ~0u;
		int target = i % m->ncpu;

		CPU_ZERO(&set);
		CPU_SET(target, &set);
		if (sched_setaffinity(0, sizeof(set), &set))
			return -1000 - errno;
		syscall(SYS_getcpu, &cpu, NULL, NULL);
		if ((int)cpu != target)
			bad++;
	}
	return bad;
}

static volatile sig_atomic_t alarm_flag;

static void on_alarm(int sig)
{
	(void)sig;
	alarm_flag = 1;
}

static long g_wait_flag(void *arg)
{
	long i, limit = (long)arg;

	for (i = 0; i < limit && !alarm_flag; i++)
		asm volatile("pause");
	return alarm_flag ? 1 : 0;
}

static long g_touch(void *arg)
{
	size_t n = (size_t)arg, i;
	unsigned char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	long sum = 0;

	if (p == MAP_FAILED)
		return -1;
	for (i = 0; i < n; i += 4096)
		p[i] = 1;
	for (i = 0; i < n; i += 4096)
		sum += p[i];
	munmap(p, n);
	return sum;
}

static const char ro_string[] = "read only";

static long g_null_read(void *arg) { (void)arg; return *(volatile long *)0; }
static long g_ro_write(void *arg) { (void)arg; *(volatile char *)ro_string = 'X'; return 0; }
static long g_hlt(void *arg) { (void)arg; asm volatile("hlt"); return 0; }
static long g_wrmsr(void *arg) { (void)arg; asm volatile("wrmsr" : : "c"(0x10), "a"(0), "d"(0)); return 0; }
static long g_int3(void *arg) { (void)arg; asm volatile("int3"); return 0; }
static long g_ud2(void *arg) { (void)arg; asm volatile("ud2"); return 0; }
static long g_cr3(void *arg) { (void)arg; asm volatile("mov %0, %%cr3" : : "r"(0UL)); return 0; }
static long g_cli(void *arg) { (void)arg; asm volatile("cli"); return 0; }
static long g_swapgs(void *arg) { (void)arg; asm volatile("swapgs"); return 0; }
static long g_inb(void *arg) { (void)arg; asm volatile("inb $0x80, %%al" : : : "al"); return 0; }
static long g_int80(void *arg) { (void)arg; asm volatile("int $0x80" : : "a"(20)); return 0; }

static long g_cs(void *arg)
{
	unsigned long cs;

	(void)arg;
	asm volatile("mov %%cs, %0" : "=r"(cs));
	return cs & 0xffff;
}

static long g_execve(void *arg)
{
	char *argv[] = { "true", NULL };

	(void)arg;
	return syscall(SYS_execve, "/bin/true", argv, NULL) == -1 ? errno : 0;
}

static long g_execveat(void *arg)
{
	char *argv[] = { "true", NULL };

	(void)arg;
	return syscall(SYS_execveat, -1, "/bin/true", argv, NULL, 0) == -1 ? errno : 0;
}

static long g_read_at(void *arg) { return *(volatile long *)arg; }

static long g_mprotect(void *arg)
{
	volatile char *p = arg;

	p[0] = 1;
	if (mprotect((void *)p, 4096, PROT_READ))
		return -1;
	p[0] = 2;		/* must fault now */
	return 0;
}

static long g_exit(void *arg) { exit((int)(long)arg); }
static long g_spin(void *arg) { (void)arg; for (;;) asm volatile("pause"); return 0; }

/* ---- host side ------------------------------------------------------------ */

static int expect_stop(struct pv_ctx *c, const char *name, long (*fn)(void *), void *arg,
		       unsigned int exit, unsigned int detail)
{
	long ret = 0;
	int r = pv_call(c, fn, arg, &ret);
	unsigned int got = c->last.exit == PV_EXIT_EXCEPTION ? c->last.vector :
			   c->last.exit == PV_EXIT_UNHANDLED ? c->last.exit_reason : 0;
	int ok = r < 0 && c->last.exit == exit && (detail == ~0u || got == detail);

	CHECK(name, ok, "stopped with %s (detail %u, addr 0x%llx)", pv_exit_name(c->last.exit),
	      got, (unsigned long long)c->last.addr);
	return ok;
}

static void call_check(struct pv_ctx *c, const char *name, long (*fn)(void *), void *arg,
		       long want)
{
	long ret = -12345;
	int r = pv_call(c, fn, arg, &ret);

	if (r < 0) {
		CHECK(name, 0, "pv_call failed: %s", strerror(errno));
		pv_print_exit(stdout, &c->last);
		return;
	}
	CHECK(name, ret == want, "returned %ld (want %ld)", ret, want);
}

static int run_all(void)
{
	struct pv_ctx c;
	struct pv_vcpu_stats st;
	struct migrate_arg ma;
	long ret, i;
	double t0, t1, t2;
	char path[64];
	void *far;
	char *page;
	int n;

	if (pv_open(&c)) {
		perror("pv_open");
		return 1;
	}

	call_check(&c, "compute-fib", g_fib, (void *)25L, fib(25));
	call_check(&c, "syscall-getpid", g_getpid, NULL, getpid());
	call_check(&c, "syscall-write", g_hello, NULL, 43);
	if (pv_call(&c, g_printf, NULL, &ret) == 0) {
		double y = 0;
		volatile double x = 1.0;

		for (i = 0; i < 1000; i++)
			y += x / (i + 1);
		CHECK("libc-printf-fpu", ret == (long)(y * 1e6), "returned %ld", ret);
	} else {
		CHECK("libc-printf-fpu", 0, "pv_call failed");
		pv_print_exit(stdout, &c.last);
	}
	call_check(&c, "malloc-small", g_malloc, (void *)(64L << 10), 0x5aL * 16);
	call_check(&c, "malloc-large", g_malloc, (void *)(16L << 20), 0x5aL * 4096);
	snprintf(path, sizeof(path), "/tmp/pv_m3_%d.txt", getpid());
	call_check(&c, "file-io", g_file, path, 1);

	/* mprotect while mapped: the flush must remove the writable mapping. */
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	expect_stop(&c, "mprotect-revokes-write", g_mprotect, page, PV_EXIT_MEMFAULT, ~0u);
	CHECK("mprotect-fault-addr", c.last.addr == (uint64_t)page, "addr 0x%llx page %p",
	      (unsigned long long)c.last.addr, page);
	munmap(page, 4096);

	call_check(&c, "ring-3", g_cs, NULL, g_cs(NULL));
	call_check(&c, "execve-refused", g_execve, NULL, ENOSYS);
	call_check(&c, "execveat-refused", g_execveat, NULL, ENOSYS);

	/* Faults and privileged instructions (#GP) stop the guest, not the host. */
	expect_stop(&c, "null-read", g_null_read, NULL, PV_EXIT_MEMFAULT, ~0u);
	expect_stop(&c, "rodata-write", g_ro_write, NULL, PV_EXIT_MEMFAULT, ~0u);
	expect_stop(&c, "hlt", g_hlt, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "wrmsr", g_wrmsr, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "mov-cr3", g_cr3, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "cli", g_cli, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "swapgs", g_swapgs, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "port-io", g_inb, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "int80", g_int80, NULL, PV_EXIT_EXCEPTION, 13);
	expect_stop(&c, "kernel-read", g_read_at, (void *)0xffff888000000000UL,
		    PV_EXIT_EXCEPTION, 14);
	expect_stop(&c, "int3", g_int3, NULL, PV_EXIT_EXCEPTION, 3);
	expect_stop(&c, "ud2", g_ud2, NULL, PV_EXIT_EXCEPTION, 6);
	/* 16 TiB: above the low slots, far below heap and mmap area. */
	far = mmap((void *)0x100000000000ULL, 4096, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (far != MAP_FAILED) {
		expect_stop(&c, "outside-windows", g_read_at, far, PV_EXIT_EXCEPTION, 14);
		munmap(far, 4096);
	}
	call_check(&c, "usable-after-faults", g_fib, (void *)20L, fib(20));

	/* A signal while the guest runs: handler on the host, guest continues. */
	signal(SIGALRM, on_alarm);
	alarm_flag = 0;
	setitimer(ITIMER_REAL, &(struct itimerval){ .it_value = { 0, 50000 } }, NULL);
	call_check(&c, "signal-while-running", g_wait_flag, (void *)2000000000L, 1);

	/* Migration between CPUs from inside the guest. */
	ma.ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	ma.rounds = 2000;
	call_check(&c, "migrate-cpus", g_migrate, &ma, 0);

	call_check(&c, "touch-256MiB", g_touch, (void *)(256L << 20), 65536);

	/* Numbers (nested virtualization: reference only). */
	n = 200000;
	t0 = now();
	for (i = 0; i < n; i++)
		syscall(SYS_getppid);
	t1 = now();
	pv_call(&c, g_syscalls, (void *)(long)n, &ret);
	t2 = now();
	printf("PV_PERF syscall native %.0f ns, in guest %.0f ns\n",
	       (t1 - t0) / n * 1e9, (t2 - t1) / n * 1e9);
	t0 = now();
	for (i = 0; i < 20000; i++)
		pv_call(&c, g_nop, NULL, &ret);
	t1 = now();
	printf("PV_PERF pv_call round trip %.0f ns\n", (t1 - t0) / 20000 * 1e9);
	t0 = now();
	pv_call(&c, g_touch, (void *)(256L << 20), &ret);
	t1 = now();
	printf("PV_PERF first touch %.0f ns per 4KiB page\n", (t1 - t0) / 65536 * 1e9);

	if (!pv_stats(&c, &st))
		pv_print_stats(stdout, &st);
	pv_close(&c);
	printf("PV_M3 %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

int main(int argc, char **argv)
{
	struct pv_ctx c;
	long ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 2 || !strcmp(argv[1], "all"))
		return run_all();
	if (pv_open(&c)) {
		perror("pv_open");
		return 100;
	}
	if (!strcmp(argv[1], "exit") && argc == 3) {
		pv_call(&c, g_exit, (void *)strtol(argv[2], NULL, 0), &ret);
		printf("exit: guest returned?\n");
		return 101;
	}
	if (!strcmp(argv[1], "spin")) {
		pv_call(&c, g_spin, NULL, &ret);
		return 102;
	}
	if (!strcmp(argv[1], "quick")) {
		if (pv_call(&c, g_fib, (void *)15L, &ret) || ret != fib(15))
			return 103;
		pv_close(&c);
		return 0;
	}
	fprintf(stderr, "usage: m3_test all|exit N|spin|quick\n");
	return 2;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * Several vCPUs on one VM: host threads of one process, each with its own
 * vCPU, share the EPT.
 *
 *   smp_test all     functional checks and races
 *   smp_test spin    two vCPUs run until killed
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "libpv.h"

#define PG		4096UL
#define PMD		(2UL << 20)
#define MAX_THREADS	8

static int failures;

#define CHECK(name, cond, ...)							\
	do {									\
		int ok_ = !!(cond);						\
		printf("PV_CHECK %-24s %s ", name, ok_ ? "ok  " : "FAIL");	\
		printf(__VA_ARGS__);						\
		printf("\n");							\
		failures += !ok_;						\
	} while (0)

static void *anon(size_t len)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);

	if (p == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return p;
}

/* ---- run fn on n threads, each in its own vCPU of the same VM ------------- */

struct worker {
	pthread_t th;
	const struct pv_ctx *vm;
	pthread_barrier_t *start;
	long (*fn)(void *);
	void *arg;
	int id;
	long ret;
	int err;
};

static void *worker_main(void *p)
{
	struct worker *w = p;
	struct pv_ctx c;

	w->err = pv_open_vcpu(&c, w->vm) ? errno : 0;
	pthread_barrier_wait(w->start);
	if (w->err)
		return NULL;
	if (pv_call(&c, w->fn, w->arg, &w->ret)) {
		w->err = errno;
		pv_print_exit(stdout, &c.last);
	}
	pv_close(&c);
	return NULL;
}

/* Returns the sum of the results, or -1 if any thread failed. */
static long run_threads(const struct pv_ctx *vm, int n, long (*fn)(void *), void *args, size_t size)
{
	struct worker w[MAX_THREADS] = { 0 };
	pthread_barrier_t start;
	long sum = 0;
	int i, bad = 0;

	pthread_barrier_init(&start, NULL, n);
	for (i = 0; i < n; i++) {
		w[i] = (struct worker){ .vm = vm, .start = &start, .fn = fn, .id = i,
					.arg = (char *)args + i * size };
		pthread_create(&w[i].th, NULL, worker_main, &w[i]);
	}
	for (i = 0; i < n; i++) {
		pthread_join(w[i].th, NULL);
		bad |= w[i].err;
		sum += w[i].ret;
	}
	pthread_barrier_destroy(&start);
	return bad ? -1 : sum;
}

/* ---- guest functions ------------------------------------------------------ */

struct span { volatile long *p; size_t len, stride; long id; };

static long g_fill(void *arg)		/* slot id of each page = page number + id */
{
	struct span *s = arg;
	size_t o;

	for (o = 0; o < s->len; o += s->stride)
		s->p[o / sizeof(long) + s->id] = o / s->stride + s->id + 1;
	return 0;
}

static long g_verify(void *arg)
{
	struct span *s = arg;
	long bad = 0;
	size_t o;

	for (o = 0; o < s->len; o += s->stride)
		bad += s->p[o / sizeof(long) + s->id] != (long)(o / s->stride) + s->id + 1;
	return bad;
}

static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
static long locked_counter;
static __thread long tls_value;

static long g_mutex(void *arg)
{
	long i, n = *(long *)arg;

	for (i = 0; i < n; i++) {
		pthread_mutex_lock(&mtx);
		locked_counter++;
		tls_value++;
		pthread_mutex_unlock(&mtx);
	}
	return tls_value;	/* each thread's own copy */
}

struct race {
	volatile long *page;
	volatile long begin, gen;
	volatile int stop;
	int seconds;
	long strict[2], stale[2];
};
struct reader { struct race *r; int id; };

/* See g_race() in m4_test.c: while no replacement is under way, page == gen. */
static long g_reader(void *arg)
{
	struct reader *rd = arg;
	struct race *r = rd->r;

	while (!r->stop) {
		long gen = __atomic_load_n(&r->gen, __ATOMIC_ACQUIRE);
		long v = __atomic_load_n(r->page, __ATOMIC_ACQUIRE);
		long begin = __atomic_load_n(&r->begin, __ATOMIC_ACQUIRE);

		if (begin == gen) {
			r->strict[rd->id]++;
			r->stale[rd->id] += v != gen;
		}
	}
	return r->stale[rd->id];
}

static volatile int stop_flag;
static volatile long ticks;

static long g_tick(void *arg)
{
	(void)arg;
	while (!stop_flag)
		ticks++;
	return 0;
}

static long g_nop(void *arg) { (void)arg; return 0; }
static long g_spin(void *arg) { (void)arg; for (;;) asm volatile("pause"); return 0; }

/* ---- tests ------------------------------------------------------------------ */

static void test_shared_ept(struct pv_ctx *c)
{
	struct span s = { anon(64 * PMD), 64 * PMD, PG, 0 };
	struct pv_stats a, b;
	long bad = -1, ret;

	pv_call(c, g_fill, &s, &ret);
	pv_get_stats(c, &a);
	bad = run_threads(c, 1, g_verify, &s, 0);
	pv_get_stats(c, &b);
	CHECK("shared-ept", bad == 0 && b.vm.ept_faults - a.vm.ept_faults < 100,
	      "%ld bad pages, second vCPU took %llu faults for %zu pages", bad,
	      b.vm.ept_faults - a.vm.ept_faults, s.len / PG);
	munmap((void *)s.p, s.len);
}

/*
 * All threads walk the same fresh pages, each 2 MiB apart: every step also
 * needs a new EPT table, so they race to allocate it. Tables live as long as
 * the VM, hence a new VM per round.
 */
static void test_parallel_faults(int n)
{
	size_t len = 1024 * PMD;	/* 2 GiB, 1024 pages touched */
	unsigned long long lost = 0, tables = 0;
	long bad = 0, r = 0;
	int round, i;

	for (round = 0; round < 40; round++) {
		struct span s[MAX_THREADS];
		char *raw = anon(len + PMD);
		long *base = (long *)(((uintptr_t)raw + PMD - 1) & ~(PMD - 1));
		struct pv_stats st = { 0 };
		struct pv_ctx c;

		madvise(raw, len + PMD, MADV_NOHUGEPAGE);
		if (pv_open(&c)) {
			r = -1;
			break;
		}
		for (i = 0; i < n; i++)
			s[i] = (struct span){ base, len, PMD, i };
		r |= run_threads(&c, n, g_fill, s, sizeof(s[0]));
		for (i = 0; i < n; i++)		/* the host sees every write ... */
			bad += g_verify(&s[i]);
		r |= run_threads(&c, n, g_verify, s, sizeof(s[0]));	/* ... so do all vCPUs */
		pv_get_stats(&c, &st);
		lost += st.vm.spurious_faults;
		if (st.vm.ept_tables > tables)
			tables = st.vm.ept_tables;
		pv_close(&c);
		munmap(raw, len + PMD);
	}
	/* 1024 page tables and a few more; a lost allocation race would leak one. */
	CHECK("parallel-faults", r == 0 && bad == 0 && tables < 1024 + 64, "%d threads, %d rounds: %ld lost writes, "
	      "%llu faults where another vCPU was faster, at most %llu tables per VM", n, round, bad,
	      lost, tables);
}

static void test_mutex(struct pv_ctx *c, int n)
{
	long loops = 200000, sum;

	locked_counter = 0;
	sum = run_threads(c, n, g_mutex, &loops, 0);
	CHECK("mutex-and-tls", sum == loops * n && locked_counter == loops * n,
	      "counter %ld, sum of TLS copies %ld (want %ld)", locked_counter, sum, loops * n);
}

static void *race_helper(void *arg)
{
	struct race *r = arg;
	struct timespec t0, t, w;
	long g = 0;

	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		long *n;

		g++;
		__atomic_store_n(&r->begin, g, __ATOMIC_SEQ_CST);
		n = mmap((void *)r->page, PG, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (n == MAP_FAILED)
			break;
		__atomic_store_n(n, g, __ATOMIC_RELEASE);
		__atomic_store_n(&r->gen, g, __ATOMIC_RELEASE);
		clock_gettime(CLOCK_MONOTONIC, &t);
		w = t;
		while ((g & 1) && (t.tv_sec - w.tv_sec) * 1000000000L + t.tv_nsec - w.tv_nsec < 100000)
			clock_gettime(CLOCK_MONOTONIC, &t);
	} while (t.tv_sec - t0.tv_sec < r->seconds);
	r->stop = 1;
	return NULL;
}

static void test_race(struct pv_ctx *c)
{
	struct race r = { .page = anon(PG), .seconds = 5 };
	struct reader rd[2] = { { &r, 0 }, { &r, 1 } };
	pthread_t th;
	long stale;

	pthread_create(&th, NULL, race_helper, &r);
	stale = run_threads(c, 2, g_reader, rd, sizeof(rd[0]));
	pthread_join(th, NULL);
	CHECK("race-two-readers", stale == 0 && r.strict[0] > 1000 && r.strict[1] > 1000,
	      "%ld replacements, %ld + %ld checked, %ld stale", r.gen, r.strict[0], r.strict[1],
	      stale);
	munmap((void *)r.page, PG);
}

static void *tick_main(void *arg)
{
	struct pv_ctx *c = arg;
	long ret = -1;

	return (void *)(long)(pv_call(c, g_tick, NULL, &ret) || ret);
}

/* A vCPU keeps running while siblings come and go and the VM fd is closed. */
static void test_lifetime(void)
{
	struct pv_ctx first, c;
	long t0, ret, bad = 0;
	pthread_t th;
	void *r;
	int i;

	if (pv_open(&first) || pv_open_vcpu(&c, &first)) {
		CHECK("lifetime", 0, "open: %s", strerror(errno));
		return;
	}
	stop_flag = 0;
	pthread_create(&th, NULL, tick_main, &c);
	for (i = 0; i < 200; i++) {
		struct pv_ctx t;

		if (pv_open_vcpu(&t, &first)) {
			bad++;
			break;
		}
		bad += pv_call(&t, g_nop, NULL, &ret) != 0;
		pv_close(&t);
	}
	pv_close(&first);
	close(c.vm);
	c.vm = -1;
	t0 = ticks;
	usleep(200000);
	bad += ticks == t0;
	stop_flag = 1;
	pthread_join(th, &r);
	bad += r != NULL;
	pv_close(&c);
	CHECK("lifetime", bad == 0, "%d siblings created and closed, then the VM fd", i);
}

/* A forked child has its own mm: the inherited fds must not work there. */
static void test_other_mm(struct pv_ctx *c)
{
	int status = -1;
	pid_t pid = fork();

	if (pid == 0) {
		struct pv_run run = { 0 };
		int ok = ioctl(c->vm, PV_IOC_CREATE_VCPU) == -1 && errno == EPERM;

		ok = ok && ioctl(c->vm, PV_IOC_FLUSH) == -1 && errno == EPERM;
		ok = ok && ioctl(c->vcpu, PV_IOC_RUN, &run) == -1 && errno == EPERM;
		_exit(ok ? 0 : 1);
	}
	waitpid(pid, &status, 0);
	CHECK("other-mm-refused", status == 0, "create, flush and run in a forked child");
}

int main(int argc, char **argv)
{
	struct pv_stats st;
	struct pv_ctx c;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (pv_open(&c)) {
		perror("pv_open");
		return 100;
	}
	if (argc > 1 && !strcmp(argv[1], "spin")) {
		run_threads(&c, 2, g_spin, NULL, 0);
		return 1;
	}
	test_shared_ept(&c);
	test_parallel_faults(2);
	test_parallel_faults(4);
	test_mutex(&c, 4);
	test_race(&c);
	test_lifetime();
	test_other_mm(&c);
	if (!pv_get_stats(&c, &st))
		pv_print_stats(stdout, &st);
	pv_close(&c);
	printf("PV_SMP %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

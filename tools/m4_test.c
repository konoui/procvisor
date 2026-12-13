// SPDX-License-Identifier: GPL-2.0
/*
 * M4 test: the guest's EPT follows the process's page tables (mmu_notifier).
 *
 *   m4_test all         functional checks and the invalidation race
 *   m4_test touch MB    the guest writes MB MiB of anonymous memory, then exit
 *   m4_test race SEC    only the race, for SEC seconds
 *
 * Every mapping change here is made by the host side, behind libpv's back.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

#include "libpv.h"

#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif

#define PG	4096UL
#define THP	(2UL << 20)

static int failures;

#define CHECK(name, cond, ...)							\
	do {									\
		int ok_ = !!(cond);						\
		printf("PV_CHECK %-24s %s ", name, ok_ ? "ok  " : "FAIL");	\
		printf(__VA_ARGS__);						\
		printf("\n");							\
		failures += !ok_;						\
	} while (0)

/* ---- guest functions ------------------------------------------------------ */

struct rw { volatile long *p; long val; };

static long g_load(void *arg) { return *(volatile long *)arg; }
static long g_store(void *arg) { struct rw *rw = arg; *rw->p = rw->val; return 0; }

static long g_clock(void *arg)
{
	struct timespec ts;

	(void)arg;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

struct span { volatile long *p; size_t len; };

static long g_fill(void *arg)
{
	struct span *s = arg;
	size_t i;

	for (i = 0; i < s->len / PG; i++)
		s->p[i * PG / sizeof(long)] = i + 1;
	return 0;
}

static long g_verify(void *arg)
{
	struct span *s = arg;
	long bad = 0;
	size_t i;

	for (i = 0; i < s->len / PG; i++)
		bad += s->p[i * PG / sizeof(long)] != (long)i + 1;
	return bad;
}

struct race {
	volatile long *page;
	volatile long begin;	/* generation whose replacement has started */
	volatile long gen;	/* newest generation written to *page */
	volatile int stop;
	int seconds;
	long loops, strict, stale;
};

/*
 * The helper keeps replacing the page: begin = g, new page, write g into it,
 * gen = g. If no replacement had begun by the time the guest finished its
 * read, it must have seen exactly gen. Anything else (zero included: freed
 * pages are often zeroed) came through a stale translation.
 */
static long g_race(void *arg)
{
	struct race *r = arg;

	while (!r->stop) {
		long gen = __atomic_load_n(&r->gen, __ATOMIC_ACQUIRE);
		long v = __atomic_load_n(r->page, __ATOMIC_ACQUIRE);
		long begin = __atomic_load_n(&r->begin, __ATOMIC_ACQUIRE);

		if (begin == gen) {
			r->strict++;
			if (v != gen)
				r->stale++;
		}
		r->loops++;
	}
	return r->stale;
}

/* ---- host side --------------------------------------------------------------- */

static long load(struct pv_ctx *c, volatile long *p)
{
	long ret = -1;

	return pv_call(c, g_load, (void *)p, &ret) ? -2 : ret;
}

static int store(struct pv_ctx *c, volatile long *p, long val)
{
	struct rw rw = { p, val };
	long ret;

	return pv_call(c, g_store, &rw, &ret);
}

static void *anon(size_t len)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	if (p == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	return p;
}

static void test_private(struct pv_ctx *c, int fd)
{
	volatile long *p = anon(PG);
	long v;
	int r;

	v = load(c, p);
	CHECK("zero-page", v == 0, "guest reads %ld", v);
	*p = 0x41;
	v = load(c, p);
	CHECK("host-cow-seen", v == 0x41, "guest reads 0x%lx after host write", v);
	store(c, p, 0x42);
	CHECK("guest-write-seen", *p == 0x42, "host reads 0x%lx", *p);

	madvise((void *)p, PG, MADV_DONTNEED);
	v = load(c, p);
	CHECK("dontneed-zeroes", v == 0, "guest reads %ld", v);

	mprotect((void *)p, PG, PROT_READ);
	r = store(c, p, 1);
	CHECK("host-mprotect-ro", r < 0 && c->last.exit == PV_EXIT_MEMFAULT, "guest write %s",
	      r < 0 ? "stopped" : "went through");
	mprotect((void *)p, PG, PROT_READ | PROT_WRITE);
	r = store(c, p, 0x43);
	CHECK("host-mprotect-rw", r == 0 && *p == 0x43, "host reads 0x%lx", *p);

	mmap((void *)p, PG, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0);
	v = load(c, p);
	CHECK("remap-to-file", v == 0x1234567, "guest reads 0x%lx", v);
	munmap((void *)p, PG);
	r = pv_call(c, g_load, (void *)p, &v);
	CHECK("munmap-faults", r < 0 && c->last.exit == PV_EXIT_MEMFAULT, "guest read %s",
	      r < 0 ? "stopped" : "went through");
}

static void test_file(struct pv_ctx *c, const char *path, int fd)
{
	volatile long *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	unsigned char vec = 1;
	long v = 0;

	store(c, p, 0x1111);
	if (pread(fd, &v, sizeof(v), 0) < 0)
		perror("pread");
	CHECK("shared-file-write", v == 0x1111, "read(2) sees 0x%lx", v);

	/* Writeback write-protects the page; the next guest write must redirty it. */
	fsync(fd);
	store(c, p, 0x2222);
	fsync(fd);
	madvise((void *)p, PG, MADV_PAGEOUT);
	mincore((void *)p, PG, &vec);
	CHECK("page-reclaimable", !(vec & 1), "in core after MADV_PAGEOUT: %d", vec & 1);
	v = load(c, p);
	CHECK("refault-from-disk", v == 0x2222, "guest reads 0x%lx", v);
	munmap((void *)p, PG);
	(void)path;
}

static void test_fork(struct pv_ctx *c)
{
	volatile long *p = anon(PG);
	int up[2], down[2], status = 0;
	char b = 0;
	long v;
	pid_t pid;

	*p = 1;
	store(c, p, 2);		/* mapped writable in the EPT */
	if (pipe(up) || pipe(down))
		exit(1);
	pid = fork();		/* write-protects the page: COW */
	if (pid == 0) {
		if (read(down[0], &b, 1) != 1)	/* parent's guest has written 3 */
			_exit(1);
		v = *p;				/* must still be 2 */
		*p = 4;
		b = v == 2;
		if (write(up[1], &b, 1) != 1)
			_exit(1);
		_exit(0);
	}
	store(c, p, 3);
	if (write(down[1], "x", 1) != 1 || read(up[0], &b, 1) != 1)
		b = 0;
	waitpid(pid, &status, 0);
	CHECK("fork-child-cow", b == 1, "child %s its own copy", b ? "kept" : "lost");
	v = load(c, p);
	CHECK("fork-parent-cow", v == 3 && *p == 3, "guest reads %ld", v);
	munmap((void *)p, PG);
	close(up[0]); close(up[1]); close(down[0]); close(down[1]);
}

static void test_thp(struct pv_ctx *c)
{
	size_t len = 8 * THP;
	char *raw = anon(len + THP);
	char *base = (char *)(((uintptr_t)raw + THP - 1) & ~(THP - 1));
	struct span s = { (volatile long *)base, len };
	long bad = -1;
	int r;

	pv_call(c, g_fill, &s, &bad);
	r = madvise(base, len, MADV_COLLAPSE);
	bad = -1;
	pv_call(c, g_verify, &s, &bad);
	CHECK("thp-collapse", bad == 0, "collapse %s, %ld bad pages", r ? strerror(errno) : "ok", bad);
	pv_call(c, g_fill, &s, &bad);		/* write through the huge mapping */
	madvise(base + PG, PG, MADV_DONTNEED);	/* splits it again */
	s.p = (volatile long *)(base + 2 * PG);
	s.len = PG;
	bad = load(c, s.p);
	CHECK("thp-split", bad == 3, "guest reads %ld", bad);
	munmap(raw, len + THP);
}

static void test_vdso(struct pv_ctx *c)
{
	struct pv_stats a, b;
	struct timespec ts;
	long t = 0, before, after;

	pv_get_stats(c, &a);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	before = ts.tv_sec * 1000000000L + ts.tv_nsec;
	if (pv_call(c, g_clock, NULL, &t))
		pv_print_exit(stdout, &c->last);
	clock_gettime(CLOCK_MONOTONIC, &ts);
	after = ts.tv_sec * 1000000000L + ts.tv_nsec;
	pv_get_stats(c, &b);
	CHECK("vdso-clock", t >= before && t <= after, "%ld ns after the host's reading", t - before);
	CHECK("vdso-no-syscall", b.cpu.syscalls == a.cpu.syscalls, "%llu system calls, %llu pfnmap faults",
	      b.cpu.syscalls - a.cpu.syscalls, b.vm.pfnmap_faults - a.vm.pfnmap_faults);
}

static void *race_helper(void *arg)
{
	struct race *r = arg;
	struct timespec t0, t;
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
		/*
		 * Every other round leave the guest time to refault (~10 us) and
		 * check; the rest go back to back to hit the fault path itself.
		 */
		clock_gettime(CLOCK_MONOTONIC, &t);
		if (g & 1) {
			struct timespec w = t;

			while ((t.tv_sec - w.tv_sec) * 1000000000L + t.tv_nsec - w.tv_nsec < 50000)
				clock_gettime(CLOCK_MONOTONIC, &t);
		}
	} while (t.tv_sec - t0.tv_sec < r->seconds);
	r->stop = 1;
	return NULL;
}

static void test_race(struct pv_ctx *c, int sec)
{
	struct race r = { .page = anon(PG), .seconds = sec };
	struct pv_stats a, b;
	pthread_t th;
	long ret = -1;

	pv_get_stats(c, &a);
	pthread_create(&th, NULL, race_helper, &r);
	if (pv_call(c, g_race, &r, &ret))
		pv_print_exit(stdout, &c->last);
	pthread_join(th, NULL);
	pv_get_stats(c, &b);
	CHECK("invalidation-race", ret == 0 && r.stale == 0 && r.strict > 1000,
	      "%ld replacements, %ld guest reads, %ld checked, %ld stale", r.gen, r.loops,
	      r.strict, r.stale);
	printf("         invalidations %llu, retried faults %llu, spurious %llu\n",
	       b.vm.invalidations - a.vm.invalidations, b.vm.fault_retries - a.vm.fault_retries,
	       b.vm.spurious_faults - a.vm.spurious_faults);
	munmap((void *)r.page, PG);
}

static long g_touch(void *arg)
{
	struct span *s = arg;

	g_fill(s);
	return g_verify(s);
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";
	struct pv_stats st;
	struct pv_ctx c;
	long ret = -1;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (pv_open(&c)) {
		perror("pv_open");
		return 100;
	}

	if (!strcmp(mode, "touch") && argc == 3) {
		struct span s = { .len = strtoul(argv[2], NULL, 0) << 20 };

		s.p = anon(s.len);
		if (pv_call(&c, g_touch, &s, &ret) || ret)
			return 101;
		return 0;	/* exit with everything still mapped */
	}
	if (!strcmp(mode, "race") && argc == 3) {
		test_race(&c, atoi(argv[2]));
	} else {
		char path[64];
		long magic = 0x1234567;
		int fd;

		snprintf(path, sizeof(path), "/root/pv_m4_%d.dat", getpid());
		fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		if (fd < 0 || write(fd, &magic, sizeof(magic)) < 0 || ftruncate(fd, PG)) {
			perror(path);
			return 1;
		}
		test_private(&c, fd);
		test_file(&c, path, fd);
		test_fork(&c);
		test_thp(&c);
		test_vdso(&c);
		test_race(&c, 3);
		unlink(path);
		close(fd);
	}
	if (!pv_get_stats(&c, &st))
		pv_print_stats(stdout, &st);
	pv_close(&c);
	printf("PV_M4 %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

// SPDX-License-Identifier: GPL-2.0
/*
 * Execute-only memory, seen from the program (pv-run --xom=...).
 *
 *   xom_test all          what must work, and reads through the kernel
 *   xom_test read         reads its own code: ends with --xom=enforce
 *   xom_test write        writes to its own code
 *   xom_test read-mmap    reads code it made executable itself
 *   xom_test exec-none    runs code after mprotect(PROT_NONE): ends always
 *   xom_test exec-moved   runs code at the address mremap() moved it from
 *   xom_test exec-vdso    runs code the kernel mapped, and that is readable
 *   xom_test exec-loop    runs pv-run's relay loop, also readable
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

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

static const unsigned char ret42[] = { 0xb8, 42, 0, 0, 0, 0xc3 };	/* mov $42,%eax; ret */
static const unsigned char ret43[] = { 0xb8, 43, 0, 0, 0, 0xc3 };

__attribute__((noinline)) static int secret(int x) { return x * 3 + 1; }

static int call(void *p) { return ((int (*)(void))p)(); }

/* The executable mapping called @name, "" for the anonymous one. */
static void *find_exec(const char *name)
{
	char line[512], perm[8], path[256];
	FILE *f = fopen("/proc/self/maps", "r");
	unsigned long a;

	while (f && fgets(line, sizeof(line), f)) {
		path[0] = 0;
		if (sscanf(line, "%lx-%*x %7s %*s %*s %*s %255s", &a, perm, path) >= 2 &&
		    perm[2] == 'x' && !strcmp(path, name))
			return (void *)a;
	}
	printf("no such mapping\n");
	exit(3);
}

static void *make_code(void)
{
	void *p = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

	memcpy(p, ret42, sizeof(ret42));
	if (mprotect(p, PG, PROT_READ | PROT_EXEC))
		perror("mprotect");
	return p;
}

static void test_all(void)
{
	void *code = make_code(), *h, *moved;
	unsigned char buf[16];
	struct iovec me = { buf, 16 }, it = { (void *)secret, 16 };
	double (*cosine)(double);
	int fd = open("/tmp/xom_test.out", O_RDWR | O_CREAT | O_TRUNC, 0600), r;

	CHECK("call-own-code", secret(5) == 16, "secret(5) = %d", secret(5));
	errno = 0;
	r = write(fd, (void *)secret, 16);
	CHECK("write-own-code", r == -1 && errno == EFAULT, "write(2) returned %d, %s", r,
	      strerror(errno));
	errno = 0;
	r = process_vm_readv(getpid(), &me, 1, &it, 1, 0);
	CHECK("process_vm_readv-code", r == -1 && errno == EFAULT, "returned %d, %s", r,
	      strerror(errno));
	errno = 0;
	r = write(fd, code, 6);
	CHECK("write-mprotected-code", r == -1 && errno == EFAULT, "returned %d, %s", r,
	      strerror(errno));

	CHECK("run-mprotected-code", call(code) == 42, "returned %d", call(code));
	mprotect(code, PG, PROT_READ | PROT_WRITE);
	CHECK("readable-again", !memcmp(code, ret42, sizeof(ret42)), "compared");
	memcpy(code, ret43, sizeof(ret43));
	mprotect(code, PG, PROT_READ | PROT_EXEC);
	CHECK("changed-code", call(code) == 43, "returned %d", call(code));
	moved = mremap(code, PG, PG, MREMAP_MAYMOVE | MREMAP_FIXED,
		       mmap(NULL, PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
	CHECK("moved-code", moved != code && call(moved) == 43, "from %p to %p", code, moved);
	errno = 0;
	r = write(fd, moved, 6);
	CHECK("write-moved-code", r == -1 && errno == EFAULT, "returned %d, %s", r,
	      strerror(errno));
	munmap(moved, PG);
	code = mmap(moved, PG, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	*(volatile int *)code = 7;
	CHECK("data-after-code", *(volatile int *)code == 7 && write(fd, code, 4) == 4,
	      "same address, now data");

	/* One mremap() over code and data must not make the data executable. */
	code = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(code, PG, PROT_READ | PROT_EXEC);
	errno = 0;
	moved = mremap(code, 2 * PG, 2 * PG, MREMAP_MAYMOVE | MREMAP_FIXED, (char *)code + 2 * PG);
	CHECK("move-code-and-data", moved == MAP_FAILED && errno == EFAULT, "%s", strerror(errno));

	{
		struct timespec a, b;

		CHECK("clock", !clock_gettime(CLOCK_MONOTONIC, &a) && !usleep(1000) &&
		      !clock_gettime(CLOCK_MONOTONIC, &b) &&
		      (b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec >= 1000000,
		      "goes on without the vDSO");
	}

	h = dlopen("libm.so.6", RTLD_NOW);
	cosine = h ? (double (*)(double))dlsym(h, "cos") : NULL;
	CHECK("dlopen", cosine && cosine(0.0) == 1.0, "cos(0) works");
	close(fd);
	unlink("/tmp/xom_test.out");
}

int main(int argc, char **argv)
{
	const char *mode = argc > 1 ? argv[1] : "all";
	void *code;

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!strcmp(mode, "read")) {
		const volatile unsigned char *p = (const void *)secret;
		int i, sum = 0;

		for (i = 0; i < 8; i++)
			sum += p[i];
		printf("read 8 bytes of code, sum %d\n", sum);
		return sum == 0;
	}
	if (!strcmp(mode, "write")) {
		*(volatile unsigned char *)secret = 0xcc;
		return 0;
	}
	if (!strcmp(mode, "read-mmap")) {
		code = make_code();
		return memcmp(code, ret42, sizeof(ret42));
	}
	if (!strcmp(mode, "exec-none")) {
		code = make_code();
		if (call(code) != 42)
			return 1;
		mprotect(code, PG, PROT_NONE);
		return call(code);
	}
	if (!strcmp(mode, "exec-moved")) {
		code = make_code();
		if (call(code) != 42)
			return 1;
		mremap(code, PG, PG, MREMAP_MAYMOVE | MREMAP_FIXED, (char *)code + PG);
		return call(code);
	}
	if (!strcmp(mode, "exec-vdso"))
		return call(find_exec("[vdso]"));
	if (!strcmp(mode, "exec-loop"))
		return call(find_exec(""));
	test_all();
	printf("PV_XOM %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

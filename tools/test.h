/* SPDX-License-Identifier: GPL-2.0 */
/* What the test programs have in common. */
#ifndef TEST_H
#define TEST_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

#include "pv_ioctl.h"

#define PG	4096UL

static int failures;

#define CHECK(name, cond, ...)							\
	do {									\
		int ok_ = !!(cond);						\
		printf("PV_CHECK %-24s %s ", name, ok_ ? "ok  " : "FAIL");	\
		printf(__VA_ARGS__);						\
		printf("\n");							\
		fflush(stdout);		/* in case the program is killed */	\
		failures += !ok_;						\
	} while (0)

/* The last line, which the scripts look for, and the exit status. */
static inline int verdict(const char *name)
{
	printf("%s %s (%d failures)\n", name, failures ? "FAIL" : "ok", failures);
	return failures ? 1 : 0;
}

/* The module answers ENOTTY to its own ioctls from inside a VM. */
static inline int inside(void)
{
	int fd = open("/dev/procvisor", O_RDWR | O_CLOEXEC), r, e;

	if (fd < 0)
		return 0;
	r = ioctl(fd, PV_IOC_CREATE_VM);
	e = errno;
	close(fd);
	return r < 0 && e == ENOTTY;
}

static inline double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

#endif /* TEST_H */

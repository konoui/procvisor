/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pv-run: start a program inside a procvisor VM.
 *
 * Loads the program like execve would, hands its initial registers to the
 * module, and leaves: what remains on the host side is a loop of a few
 * instructions (rt_loop in start.S) in a sealed, read-only page. It makes the
 * system calls the module tells it to; everything else is in kmod/pv_relay.c.
 */
#ifndef RT_H
#define RT_H

#include <stddef.h>
#include <stdint.h>
#include <asm/unistd.h>
#include <linux/errno.h>

#include "pv_ioctl.h"

typedef uint64_t u64;
typedef uint32_t u32;

#define PG		4096UL
#define PG_DOWN(x)	((x) & ~(PG - 1))
#define PG_UP(x)	(((x) + PG - 1) & ~(PG - 1))
#define IS_ERR(x)	((unsigned long)(x) > -4096UL)

extern char rt_start[], rt_end[];	/* pv-run.lds */

/* start.S */
long rt_syscall(long nr, long a, long b, long c, long d, long e, long f);
struct rt_leave {
	u64 loop, vcpu_fd, start, len, exe_fd;
};
__attribute__((noreturn)) void rt_leave(const struct rt_leave *l);
extern char rt_loop[], rt_loop_end[];
#define SYS(nr, ...)	SYS_(nr, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define SYS_(nr, a, b, c, d, e, f, ...)						\
	rt_syscall(__NR_##nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* main.c */
void rt_print(const char *s);
__attribute__((noreturn)) void rt_die(const char *what, const char *arg, long err);

static inline size_t rt_strlen(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);

/* load.c */
struct rt_image {
	u64 entry;		/* of the program */
	u64 base;		/* load bias of the interpreter, 0 if none */
	u64 start;		/* where to begin: interpreter or program */
	u64 phdr;
	u64 phnum;
	unsigned int nr_code;	/* with rt_xom: code segments, mapped PROT_NONE */
	struct pv_range code[16];
};
extern int rt_xom;		/* enum pv_xom_mode */
extern int rt_shuffle;
void rt_load(const char *path, int fd, struct rt_image *img);

/* shuffle.c: reorder the functions of a mapped program; returns its new entry */
u64 rt_shuffle_code(const char *path, int fd, u64 bias);

#endif /* RT_H */

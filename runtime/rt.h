/* SPDX-License-Identifier: GPL-2.0 */
/*
 * pv-run: start a program inside a procvisor VM.
 *
 * The runtime runs on the host side, in the same process as the program. Its
 * memory is kept from the program in two ways:
 *  - the guest itself: the range is not mapped in the EPT (PV_IOC_HIDE);
 *  - the kernel acting for the guest: the range has its own protection key,
 *    denied while a relayed system call runs (rt_guest_syscall()).
 * What neither covers (changing mappings, /proc/self/mem, ...) is refused in
 * relay.c. So is everything that would run the program's code outside the VM.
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

extern char rt_start[], rt_data[], rt_end[];	/* pv-run.lds */

/* start.S */
long rt_syscall(long nr, long a, long b, long c, long d, long e, long f);
long rt_guest_syscall(const struct pv_vcpu_regs *r, u32 closed, u32 open);
#define SYS(nr, ...)	SYS_(nr, ##__VA_ARGS__, 0, 0, 0, 0, 0, 0)
#define SYS_(nr, a, b, c, d, e, f, ...)						\
	rt_syscall(__NR_##nr, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* main.c */
extern int rt_vcpu_fd;
extern u32 rt_pkru_open, rt_pkru_closed;
extern char rt_exe_path[4096];			/* what /proc/self/exe should say */
void rt_print(const char *s);
__attribute__((noreturn)) void rt_die(const char *what, const char *arg, long err);

static inline size_t rt_strlen(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}
static inline int rt_streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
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
};
void rt_load(const char *path, int fd, struct rt_image *img);

/* relay.c */
void rt_relay(struct pv_vcpu_regs *r);

#endif /* RT_H */

// SPDX-License-Identifier: GPL-2.0
/*
 * A deliberately vulnerable server for attack.py. It stands for a program
 * with memory bugs that let an attacker read and write any address; here that
 * is simply part of the protocol. No libc, so that pv-run --shuffle can move
 * all of its code.
 *
 * Request: op, a, b (u64 each). Reply: status (s64), length (u64), data.
 *   L      where a data structure is (the usual first leak)
 *   R a b  read b bytes at a, with the program's own loads
 *   K a b  the same, but the kernel reads them: write(2)
 *   W a b  store b at a
 *   C a    call the handler, through a pointer in writable data
 */
#include <asm/unistd.h>
#include <elf.h>

typedef unsigned long u64;

#define NOINLINE __attribute__((noinline, noipa, used))

static long sys3(long nr, long a, long b, long c)
{
	long ret;

	asm volatile("syscall" : "=a"(ret) : "a"(nr), "D"(a), "S"(b), "d"(c)
		     : "rcx", "r11", "memory");
	return ret;
}

void *memcpy(void *d, const void *s, u64 n)
{
	void *r = d;

	asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
	return r;
}

/* Goal of attacks 1 and 2: no data points to it, nothing calls it. */
NOINLINE long secret_action(long x) { return x ^ 0x5ec2e75ec2e7; }
/* Goal of attack 3: a pointer to it is in data, but no request leads there. */
NOINLINE long admin_action(long x) { return x ^ 0xad314ad314ad; }
NOINLINE long echo(long x) { return x; }

#include "fillers.h"

static struct {
	long (*handler)(long);
	long (*admin)(long);
} state = { echo, admin_action };

static char buf[4096];
static int pipefd[2];

static void out(const void *p, u64 n)
{
	while (n) {
		long r = sys3(__NR_write, 1, (long)p, n);

		if (r <= 0)
			sys3(__NR_exit, 3, 0, 0);
		p = (const char *)p + r;
		n -= r;
	}
}

static void reply(long status, const void *p, u64 n)
{
	u64 head[2] = { status, n };

	out(head, sizeof(head));
	out(p, n);
}

NOINLINE void serve(void)
{
	u64 rq[3], got;
	long r;

	for (;;) {
		for (got = 0; got < sizeof(rq); got += r) {
			r = sys3(__NR_read, 0, (long)rq + got, sizeof(rq) - got);
			if (r <= 0)
				return;
		}
		if (rq[2] > sizeof(buf) && rq[0] != 'W')
			rq[2] = sizeof(buf);
		if (rq[0] == 'L') {
			u64 a = (u64)&state;

			reply(0, &a, sizeof(a));
		} else if (rq[0] == 'R') {
			memcpy(buf, (void *)rq[1], rq[2]);
			reply(0, buf, rq[2]);
		} else if (rq[0] == 'K') {
			r = sys3(__NR_write, pipefd[1], rq[1], rq[2]);
			if (r > 0)
				r = sys3(__NR_read, pipefd[0], (long)buf, r);
			reply(r, buf, r > 0 ? r : 0);
		} else if (rq[0] == 'W') {
			*(volatile u64 *)rq[1] = rq[2];
			reply(0, 0, 0);
		} else if (rq[0] == 'C') {
			long (*volatile *h)(long) = &state.handler;

			reply((*h)(rq[1]), 0, 0);
		}
	}
}

extern const Elf64_Dyn _DYNAMIC[] __attribute__((visibility("hidden")));
extern const char __ehdr_start[] __attribute__((visibility("hidden")));

__attribute__((used)) void start_c(void)
{
	u64 base = (u64)__ehdr_start, rela = 0, size = 0, i;
	const Elf64_Dyn *d;

	for (d = _DYNAMIC; d->d_tag != DT_NULL; d++) {
		if (d->d_tag == DT_RELA)
			rela = base + d->d_un.d_ptr;
		if (d->d_tag == DT_RELASZ)
			size = d->d_un.d_val;
	}
	for (i = 0; i < size / sizeof(Elf64_Rela); i++) {
		const Elf64_Rela *r = (const Elf64_Rela *)rela + i;

		*(volatile u64 *)(base + r->r_offset) = base + r->r_addend;
	}
	if (sys3(__NR_pipe, (long)pipefd, 0, 0))
		sys3(__NR_exit, 4, 0, 0);
	serve();
	sys3(__NR_exit, 0, 0, 0);
}

asm(".section .text._start, \"ax\", @progbits\n"
    ".balign 16\n"
    ".globl _start\n"
    ".type _start, @function\n"
    "_start: xor %ebp, %ebp\n"
    "	and $-16, %rsp\n"
    "	call start_c\n"
    "	ud2\n"
    ".size _start, . - _start\n"
    ".text\n");

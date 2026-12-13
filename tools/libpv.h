/* SPDX-License-Identifier: GPL-2.0 */
/*
 * libpv: run functions of this process inside a procvisor vCPU.
 *
 *   struct pv_ctx c;
 *   long ret;
 *   pv_open(&c);
 *   pv_call(&c, fn, arg, &ret);     // fn(arg) runs in the guest (ring 3, own EPT)
 *
 * A context belongs to one thread at a time. For another host thread, make a
 * second one with pv_open_vcpu(): its own vCPU and stack on the same VM.
 *
 * System calls made by the guest come back here and are performed by this
 * (host) thread; arch_prctl(FS/GS) is emulated, fork/clone are refused.
 * Signal handlers run on the host side.
 */
#ifndef LIBPV_H
#define LIBPV_H

#include <stdio.h>
#include <linux/types.h>
#include "pv_ioctl.h"

#define PV_HC_RETURN	0x7076	/* guest function returned; value in rdi */

struct pv_ctx {
	int vm, vcpu;
	void *stack;
	size_t stack_size;
	unsigned long syscalls;
	struct pv_run last;		/* exit that ended the last failed pv_call */
};

struct pv_stats {
	struct pv_vcpu_stats cpu;
	struct pv_vm_stats vm;
};

int pv_open(struct pv_ctx *c);				/* new VM and its first vCPU */
int pv_open_vcpu(struct pv_ctx *c, const struct pv_ctx *vm);	/* another vCPU on vm's VM */
void pv_close(struct pv_ctx *c);
/* 0: fn returned (*ret set). -1: errno set, or the guest stopped (c->last). */
int pv_call(struct pv_ctx *c, long (*fn)(void *), void *arg, long *ret);
int pv_get_stats(struct pv_ctx *c, struct pv_stats *st);
const char *pv_exit_name(unsigned int exit);
void pv_print_exit(FILE *f, const struct pv_run *r);
void pv_print_stats(FILE *f, const struct pv_stats *st);

#endif /* LIBPV_H */

/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * What the module knows of the relay loop (runtime/start.S). Also used in
 * assembly: only #defines here.
 *
 * Registers: the loop keeps the vCPU fd in rbx, where pv_poke_work() takes it
 * from. PV_IOC_RESUME returns the id of the latest fork in r12, and a new child
 * or thread hands it back with its first one. The loop must leave r12 alone.
 */
#ifndef PV_LOOP_H
#define PV_LOOP_H

/* Offsets from the instruction after PV_IOC_RESUME. */
#define PV_LOOP_CALL	5			/* the SYSCALL that makes the guest's call */
#define PV_LOOP_CALLED	(PV_LOOP_CALL + 2)

#endif /* PV_LOOP_H */

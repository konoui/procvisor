// SPDX-License-Identifier: GPL-2.0
/*
 * Log of data accesses to execute-only memory: which instruction read which
 * address, and how often. One table for all VMs, read and cleared with
 * PV_IOC_XOM_LOG. The enforcement itself is in pv_vm.c and pv_relay.c.
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/jhash.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include "pv.h"

#define PV_XOM_RECS	(1U << 15)

static struct pv_xom_rec *pv_xom_recs;	/* open addressing; count 0 = free */
static unsigned int pv_xom_nr;
static u64 pv_xom_lost;
static DEFINE_MUTEX(pv_xom_mutex);

int pv_xom_init(void)
{
	pv_xom_recs = vcalloc(PV_XOM_RECS, sizeof(*pv_xom_recs));
	return pv_xom_recs ? 0 : -ENOMEM;
}

void pv_xom_exit(void)
{
	vfree(pv_xom_recs);
}

/* mmap_lock held. */
static u64 pv_xom_locate(u64 va, char *name, size_t size)
{
	struct vm_area_struct *vma = find_vma(current->mm, va);

	if (!vma || va < vma->vm_start || !vma->vm_file)
		return va;
	strscpy(name, vma->vm_file->f_path.dentry->d_name.name, size);
	return va - vma->vm_start + ((u64)vma->vm_pgoff << PAGE_SHIFT);
}

/* The current task accessed @addr with the instruction at @rip. May sleep. */
void pv_xom_record(u64 rip, u64 addr)
{
	struct pv_xom_rec r = { 0 };
	const size_t key = offsetof(struct pv_xom_rec, count);
	u32 i, n;

	mmap_read_lock(current->mm);
	r.rip = pv_xom_locate(rip, r.rip_file, sizeof(r.rip_file));
	r.addr = pv_xom_locate(addr, r.addr_file, sizeof(r.addr_file));
	mmap_read_unlock(current->mm);
	strscpy(r.comm, current->comm, sizeof(r.comm));
	r.count = 1;

	mutex_lock(&pv_xom_mutex);
	i = jhash(&r, key, 0);
	for (n = 0; n < PV_XOM_RECS; n++, i++) {
		struct pv_xom_rec *e = &pv_xom_recs[i & (PV_XOM_RECS - 1)];

		if (!e->count) {
			if (pv_xom_nr >= PV_XOM_RECS / 4 * 3)
				break;
			*e = r;
			pv_xom_nr++;
			goto out;
		}
		if (!memcmp(e, &r, key) && !memcmp(e->rip_file, r.rip_file,
						   sizeof(r) - offsetof(struct pv_xom_rec, rip_file))) {
			e->count++;
			goto out;
		}
	}
	pv_xom_lost++;
out:
	mutex_unlock(&pv_xom_mutex);
}

long pv_xom_read_log(struct pv_xom_log __user *ulog)
{
	struct pv_xom_rec __user *to;
	struct pv_xom_log log;
	long ret = 0;
	u32 i;

	if (copy_from_user(&log, ulog, sizeof(log)))
		return -EFAULT;
	to = (struct pv_xom_rec __user *)log.recs;
	log.nr = 0;
	mutex_lock(&pv_xom_mutex);
	for (i = 0; i < PV_XOM_RECS && !ret; i++) {
		if (!pv_xom_recs[i].count)
			continue;
		if (log.nr == log.max)
			ret = -ENOSPC;
		else if (copy_to_user(&to[log.nr++], &pv_xom_recs[i], sizeof(*to)))
			ret = -EFAULT;
	}
	log.lost = pv_xom_lost;
	if (!ret) {
		memset(pv_xom_recs, 0, PV_XOM_RECS * sizeof(*pv_xom_recs));
		pv_xom_nr = 0;
		pv_xom_lost = 0;
	}
	mutex_unlock(&pv_xom_mutex);
	if (!ret && copy_to_user(ulog, &log, sizeof(log)))
		ret = -EFAULT;
	return ret;
}

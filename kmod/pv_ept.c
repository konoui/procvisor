// SPDX-License-Identifier: GPL-2.0
/*
 * 4-level EPT, built lazily one 4 KiB leaf at a time.
 *
 * Table pages are allocated by the faulting vCPU threads (pv_ept_prepare(),
 * may sleep, no lock) and freed only on destroy. A new table is zeroed, then
 * published with cmpxchg: of two vCPUs needing the same table one wins and
 * the other frees its page. Leaves are written and cleared under the VM's
 * mmu_lock, from the fault path and from the mmu_notifier. TLB invalidation
 * is the caller's job.
 */
#include <linux/kernel.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <asm/io.h>

#include "pv_ept.h"

#define PV_EPT_ENTRIES		512
#define PV_EPT_SHIFT(level)	(12 + 9 * (level))	/* level 3 = PML4 ... 0 = PT */
#define PV_EPTP_WB_4LVL		(6ULL | (3ULL << 3))

static inline u64 *pv_ept_table(u64 entry)
{
	return phys_to_virt(entry & PV_EPT_ADDR_MASK);
}

static inline unsigned int pv_ept_index(u64 gpa, int level)
{
	return (gpa >> PV_EPT_SHIFT(level)) & (PV_EPT_ENTRIES - 1);
}

int pv_ept_init(struct pv_ept *ept)
{
	ept->root = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	if (!ept->root)
		return -ENOMEM;
	ept->eptp = page_to_phys(ept->root) | PV_EPTP_WB_4LVL;
	return 0;
}

u64 *pv_ept_prepare(struct pv_ept *ept, u64 gpa)
{
	u64 *table = page_address(ept->root);
	int level;

	for (level = 3; level >= 1; level--) {
		u64 *ent = &table[pv_ept_index(gpa, level)];
		u64 v = READ_ONCE(*ent);

		if (!(v & PV_EPT_RWX)) {
			struct page *p = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);

			if (!p)
				return ERR_PTR(-ENOMEM);
			v = cmpxchg64(ent, 0, page_to_phys(p) | PV_EPT_RWX);
			if (v) {		/* another vCPU was faster */
				__free_page(p);
			} else {
				v = page_to_phys(p) | PV_EPT_RWX;
				atomic_long_inc(&ept->tables);
			}
		}
		table = pv_ept_table(v);
	}
	return &table[pv_ept_index(gpa, 0)];
}

bool pv_ept_install(struct pv_ept *ept, u64 *slot, u64 entry)
{
	bool replaced = READ_ONCE(*slot) & PV_EPT_RWX;

	WRITE_ONCE(*slot, entry);
	if (!replaced)
		ept->mapped++;
	return replaced;
}

static unsigned long pv_ept_zap_table(struct pv_ept *ept, u64 *table, int level, u64 base,
				      u64 start, u64 end)
{
	u64 span = 1ULL << PV_EPT_SHIFT(level);
	unsigned long n = 0;
	unsigned int i;

	for (i = 0; i < PV_EPT_ENTRIES; i++) {
		u64 lo = base + i * span, v;

		if (lo >= end)
			break;
		if (lo + span <= start)
			continue;
		v = READ_ONCE(table[i]);
		if (!(v & PV_EPT_RWX))
			continue;
		if (level == 0) {
			WRITE_ONCE(table[i], 0);
			ept->mapped--;
			n++;
		} else {
			n += pv_ept_zap_table(ept, pv_ept_table(v), level - 1, lo, start, end);
		}
	}
	return n;
}

unsigned long pv_ept_zap(struct pv_ept *ept, u64 start, u64 end)
{
	if (start >= end)
		return 0;
	return pv_ept_zap_table(ept, page_address(ept->root), 3, 0, start, end);
}

u64 pv_ept_lookup(struct pv_ept *ept, u64 gpa)
{
	u64 *table = page_address(ept->root);
	int level;

	for (level = 3; level >= 1; level--) {
		u64 v = READ_ONCE(table[pv_ept_index(gpa, level)]);

		if (!(v & PV_EPT_RWX))
			return 0;
		table = pv_ept_table(v);
	}
	return READ_ONCE(table[pv_ept_index(gpa, 0)]);
}

static void pv_ept_free_table(struct pv_ept *ept, u64 *table, int level)
{
	unsigned int i;

	for (i = 0; i < PV_EPT_ENTRIES; i++) {
		u64 v = table[i];

		if (!(v & PV_EPT_RWX))
			continue;
		if (level == 0) {
			ept->mapped--;
			continue;
		}
		pv_ept_free_table(ept, pv_ept_table(v), level - 1);
		free_page((unsigned long)pv_ept_table(v));
		atomic_long_dec(&ept->tables);
	}
}

void pv_ept_destroy(struct pv_ept *ept)
{
	if (!ept->root)
		return;
	pv_ept_free_table(ept, page_address(ept->root), 3);
	__free_page(ept->root);
	ept->root = NULL;
	WARN_ON_ONCE(atomic_long_read(&ept->tables) || ept->mapped);
}

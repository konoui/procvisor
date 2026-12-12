// SPDX-License-Identifier: GPL-2.0
/*
 * 4-level EPT, built lazily one 4 KiB leaf at a time. Only the owning vCPU
 * thread changes it (vCPU lock held), and never while the guest runs, so no
 * locking here; TLB invalidation is the caller's job.
 */
#include <linux/kernel.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <asm/io.h>

#include "pv_ept.h"

#define PV_EPT_ENTRIES	512
#define PV_EPT_SHIFT(level)	(12 + 9 * (level))	/* level 3 = PML4 ... 0 = PT */
#define PV_EPTP_WB_4LVL	(6ULL | (3ULL << 3))

static inline u64 *pv_ept_table(u64 entry)
{
	return phys_to_virt(entry & PV_EPT_ADDR_MASK);
}

int pv_ept_init(struct pv_ept *ept)
{
	ept->root = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	if (!ept->root)
		return -ENOMEM;
	ept->eptp = page_to_phys(ept->root) | PV_EPTP_WB_4LVL;
	return 0;
}

static u64 *pv_ept_leaf_slot(struct pv_ept *ept, u64 gpa)
{
	u64 *table = page_address(ept->root);
	int level;

	for (level = 3; level >= 1; level--) {
		u64 *ent = &table[(gpa >> PV_EPT_SHIFT(level)) & (PV_EPT_ENTRIES - 1)];

		if (!(*ent & PV_EPT_RWX)) {
			struct page *p = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);

			if (!p)
				return ERR_PTR(-ENOMEM);
			*ent = page_to_phys(p) | PV_EPT_RWX;
			ept->tables++;
		}
		table = pv_ept_table(*ent);
	}
	return &table[(gpa >> PV_EPT_SHIFT(0)) & (PV_EPT_ENTRIES - 1)];
}

static void pv_ept_drop_leaf(struct pv_ept *ept, u64 *slot)
{
	u64 v = *slot;
	struct page *page;

	*slot = 0;
	if (!(v & PV_EPT_PINNED))
		return;
	page = pfn_to_page((v & PV_EPT_ADDR_MASK) >> PAGE_SHIFT);
	/* The guest may have written through a writable mapping. */
	unpin_user_pages_dirty_lock(&page, 1, v & PV_EPT_W);
	ept->pinned--;
}

int pv_ept_set(struct pv_ept *ept, u64 gpa, u64 entry, bool *replaced)
{
	u64 *slot = pv_ept_leaf_slot(ept, gpa);

	if (IS_ERR(slot))
		return PTR_ERR(slot);
	*replaced = *slot & PV_EPT_RWX;
	if (*replaced)
		pv_ept_drop_leaf(ept, slot);
	*slot = entry;
	if (entry & PV_EPT_PINNED)
		ept->pinned++;
	return 0;
}

static void pv_ept_walk(struct pv_ept *ept, u64 *table, int level, u64 base,
			u64 limit, bool free_tables)
{
	int i;

	for (i = 0; i < PV_EPT_ENTRIES; i++) {
		u64 gpa = base + ((u64)i << PV_EPT_SHIFT(level));
		u64 v = table[i];

		if (!(v & PV_EPT_RWX) || gpa >= limit)
			continue;
		if (level == 0) {
			pv_ept_drop_leaf(ept, &table[i]);
			continue;
		}
		pv_ept_walk(ept, pv_ept_table(v), level - 1, gpa, limit, free_tables);
		if (free_tables) {
			free_page((unsigned long)pv_ept_table(v));
			table[i] = 0;
			ept->tables--;
		}
		if (level == 1)
			cond_resched();
	}
}

void pv_ept_clear_below(struct pv_ept *ept, u64 limit)
{
	pv_ept_walk(ept, page_address(ept->root), 3, 0, limit, false);
}

void pv_ept_destroy(struct pv_ept *ept)
{
	if (!ept->root)
		return;
	pv_ept_walk(ept, page_address(ept->root), 3, 0, ~0ULL, true);
	__free_page(ept->root);
	ept->root = NULL;
	WARN_ON_ONCE(ept->tables || ept->pinned);
}

/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PV_EPT_H
#define PV_EPT_H

#include <linux/types.h>
#include <linux/atomic.h>
#include <linux/bits.h>

#define PV_EPT_R		BIT_ULL(0)
#define PV_EPT_W		BIT_ULL(1)
#define PV_EPT_X		BIT_ULL(2)
#define PV_EPT_RWX		(PV_EPT_R | PV_EPT_W | PV_EPT_X)
#define PV_EPT_MT_UC		(0ULL << 3)	/* leaf memory type: uncacheable */
#define PV_EPT_MT_WB		(6ULL << 3)	/* leaf memory type: write-back */
#define PV_EPT_ADDR_MASK	GENMASK_ULL(51, 12)

/*
 * Leaves hold no page reference: the VM's mmu_notifier zaps them before
 * the kernel can free or change the page behind them (as KVM does).
 */
struct pv_ept {
	struct page *root;
	u64 eptp;
	atomic_long_t tables;		/* non-root table pages */
	unsigned long mapped;		/* present leaves */
};

int pv_ept_init(struct pv_ept *ept);
/*
 * Allocate the tables down to @gpa's leaf and return the leaf slot. Sleeps;
 * callers may run in parallel. Tables are only freed by pv_ept_destroy(), so the
 * slot stays valid; read or write the leaf only under the owner's lock.
 */
u64 *pv_ept_prepare(struct pv_ept *ept, u64 gpa);
/* Under the owner's lock. Return whether a present leaf was replaced. */
bool pv_ept_install(struct pv_ept *ept, u64 *slot, u64 entry);
/* Under the owner's lock: clear leaves in [start, end); returns how many. */
unsigned long pv_ept_zap(struct pv_ept *ept, u64 start, u64 end);
/* Leaf value for @gpa, 0 if none. Under the owner's lock. */
u64 pv_ept_lookup(struct pv_ept *ept, u64 gpa);
void pv_ept_destroy(struct pv_ept *ept);

#endif /* PV_EPT_H */

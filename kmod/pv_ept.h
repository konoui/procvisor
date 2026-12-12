/* SPDX-License-Identifier: GPL-2.0 */
#ifndef PV_EPT_H
#define PV_EPT_H

#include <linux/types.h>
#include <linux/bits.h>

#define PV_EPT_R		BIT_ULL(0)
#define PV_EPT_W		BIT_ULL(1)
#define PV_EPT_X		BIT_ULL(2)
#define PV_EPT_RWX		(PV_EPT_R | PV_EPT_W | PV_EPT_X)
#define PV_EPT_MT_WB		(6ULL << 3)	/* leaf memory type: write-back */
#define PV_EPT_PINNED		BIT_ULL(52)	/* software bit: unpin the page when dropped */
#define PV_EPT_ADDR_MASK	GENMASK_ULL(51, 12)

struct pv_ept {
	struct page *root;
	u64 eptp;
	unsigned long tables;		/* non-root table pages */
	unsigned long pinned;		/* leaves holding a pinned user page */
};

int pv_ept_init(struct pv_ept *ept);
/* Install a 4 KiB leaf; *replaced tells whether a present leaf was dropped. */
int pv_ept_set(struct pv_ept *ept, u64 gpa, u64 entry, bool *replaced);
/* Drop every leaf below @limit (unpinning user pages); keeps the tables. */
void pv_ept_clear_below(struct pv_ept *ept, u64 limit);
void pv_ept_destroy(struct pv_ept *ept);

#endif /* PV_EPT_H */

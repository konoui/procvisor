// SPDX-License-Identifier: GPL-2.0
/*
 * The memory of a guest: one per process (mm), shared by its vCPUs.
 *
 * The guest page table, built here and kept out of the guest's reach, maps
 * the process's virtual addresses 1:1 (guest VA == process VA) but onto
 * guest-physical addresses chosen per 512 GiB slot: MAXPHYADDR is 46 on the
 * target, so only 127 of the 256 user slots fit. They are picked when the VM
 * is created from the process's layout (low addresses, binary and heap,
 * stack, then as much of the mmap area as fits).
 *
 * The EPT starts empty; on an EPT violation the page behind that VA is looked
 * up and mapped with the VMA's permissions, writable only if it was looked up
 * for write (so COW and dirty tracking keep working). No page reference is
 * kept: an mmu_notifier on the process's mm zaps the leaves and INVEPTs before
 * the kernel changes or frees a page, and the fault path retries if an
 * invalidation ran meanwhile (mmu_seq; the same protocol as KVM).
 *
 * Lock order: vCPU mutex, mmap_lock, mmu_lock.
 */
#include <linux/kernel.h>
#include <linux/anon_inodes.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/cpufeature.h>
#include <asm/processor.h>

#include "pv.h"
#include "pv_vcpu.h"

#define PV_PTE_P	BIT_ULL(0)
#define PV_PTE_RW	BIT_ULL(1)
#define PV_PTE_US	BIT_ULL(2)
#define PV_PTE_PS	BIT_ULL(7)

/* ---- layout -------------------------------------------------------------- */

bool pv_vm_gpa_to_va(struct pv_vm *vm, u64 gpa, u64 *va)
{
	u64 slot = gpa >> PV_SLOT_SHIFT;

	if (slot >= PV_USER_SLOTS || vm->slot_va[slot] == PV_NO_SLOT)
		return false;
	*va = ((u64)vm->slot_va[slot] << PV_SLOT_SHIFT) | (gpa & ((1ULL << PV_SLOT_SHIFT) - 1));
	return true;
}

/* Give VA slots [first, last] a GPA slot each, nearest to @last first if @down. */
static void pv_assign_slots(struct pv_vm *vm, long first, long last, bool down)
{
	long i, n = last - first + 1;

	for (; n > 0; n--) {
		i = down ? first + n - 1 : last - n + 1;
		if (i < 0 || i >= PV_VA_SLOTS || vm->va_slot[i] != PV_NO_SLOT)
			continue;
		if (vm->nr_slots >= PV_USER_SLOTS)
			return;
		vm->va_slot[i] = vm->nr_slots;
		vm->slot_va[vm->nr_slots] = i;
		vm->nr_slots++;
	}
}

static void pv_choose_slots(struct pv_vm *vm, struct mm_struct *mm)
{
#define S(addr) ((long)((addr) >> PV_SLOT_SHIFT))
	int i;

	for (i = 0; i < PV_GPA_SLOTS; i++)
		vm->slot_va[i] = PV_NO_SLOT;
	for (i = 0; i < PV_VA_SLOTS; i++)
		vm->va_slot[i] = PV_NO_SLOT;
	pv_assign_slots(vm, 0, 7, false);					/* low 4 TiB */
	pv_assign_slots(vm, S(mm->start_code), S(mm->brk) + 8, false);	/* binary, heap */
	pv_assign_slots(vm, S(mm->start_stack) - 1, S(mm->start_stack), true);
	pv_assign_slots(vm, 0, S(mm->mmap_base), true);			/* mmap grows down */
#undef S
}

static int pv_vm_build_memory(struct pv_vm *vm)
{
	u64 *pml4;
	int i, k, j;

	pv_choose_slots(vm, vm->mm);
	for (i = 0; i < PV_GPT_PAGES; i++) {
		vm->gpt[i] = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
		if (!vm->gpt[i])
			return -ENOMEM;
	}

	pml4 = page_address(vm->gpt[0]);
	for (k = 0; k < (int)vm->nr_slots; k++) {
		u64 *pdpt = page_address(vm->gpt[1 + k]);
		u64 gpa = (u64)k << PV_SLOT_SHIFT;

		pml4[vm->slot_va[k]] = (PV_GPA_INTERNAL + (u64)(1 + k) * PAGE_SIZE) |
				      PV_PTE_P | PV_PTE_RW | PV_PTE_US;
		for (j = 0; j < 512; j++)
			pdpt[j] = (gpa + (u64)j * SZ_1G) | PV_PTE_P | PV_PTE_RW |
				  PV_PTE_US | PV_PTE_PS;
	}

	/* The page tables are reachable through the EPT but not through themselves. */
	for (i = 0; i < PV_GPT_PAGES; i++) {
		u64 *slot = pv_ept_prepare(&vm->ept, PV_GPA_INTERNAL + (u64)i * PAGE_SIZE);

		if (IS_ERR(slot))
			return PTR_ERR(slot);
		pv_ept_install(&vm->ept, slot,
			       page_to_phys(vm->gpt[i]) | PV_EPT_R | PV_EPT_W | PV_EPT_MT_WB);
	}
	return 0;
}

/* ---- EPT ----------------------------------------------------------------- */

/* Drop leaves for [start, end) of the process's VA. mmu_lock held. */
static unsigned long pv_vm_zap_va(struct pv_vm *vm, u64 start, u64 end)
{
	unsigned long n = 0, slot;

	for (slot = start >> PV_SLOT_SHIFT;
	     slot < PV_VA_SLOTS && ((u64)slot << PV_SLOT_SHIFT) < end; slot++) {
		u64 base = (u64)slot << PV_SLOT_SHIFT;
		u64 lo = max(start, base), hi = min(end, base + (1ULL << PV_SLOT_SHIFT));
		u64 gpa;

		if (vm->va_slot[slot] == PV_NO_SLOT)
			continue;
		gpa = (u64)vm->va_slot[slot] << PV_SLOT_SHIFT;
		n += pv_ept_zap(&vm->ept, gpa + (lo - base), gpa + (hi - base));
	}
	return n;
}

/*
 * After a zap: no CPU may keep translations into the zapped pages when this
 * returns. A CPU in guest mode takes the IPI as a VM exit; one about to enter
 * takes it right after entry. IRQs on, no sleeping.
 *
 * Call it with mmu_lock still held. Otherwise a second, overlapping
 * invalidation would find the leaves gone and return while the first one's
 * INVEPTs are still under way, and its caller would free the pages. Waiting
 * for IPIs under mmu_lock is fine: it is never taken with IRQs off.
 */
static void pv_vm_flush_tlb(struct pv_vm *vm)
{
	smp_mb();	/* see pv_vcpu_enter() */
	pv_invept_on_cpus(vm->ept_used, vm->ept.eptp);
}

static int pv_mn_invalidate_range_start(struct mmu_notifier *mn,
					const struct mmu_notifier_range *range)
{
	struct pv_vm *vm = container_of(mn, struct pv_vm, mn);
	unsigned long n;

	spin_lock(&vm->mmu_lock);
	if (!vm->mmu_in_progress++) {
		vm->inv_start = range->start;
		vm->inv_end = range->end;
	} else {
		vm->inv_start = min_t(u64, vm->inv_start, range->start);
		vm->inv_end = max_t(u64, vm->inv_end, range->end);
	}
	n = pv_vm_zap_va(vm, range->start, range->end);
	if (n) {
		vm->stats.invalidations++;
		vm->stats.zapped_pages += n;
		pv_vm_flush_tlb(vm);
	}
	spin_unlock(&vm->mmu_lock);
	return 0;
}

static void pv_mn_invalidate_range_end(struct mmu_notifier *mn,
				       const struct mmu_notifier_range *range)
{
	struct pv_vm *vm = container_of(mn, struct pv_vm, mn);

	spin_lock(&vm->mmu_lock);
	/* A fault that looked the page up before this point must retry. */
	vm->mmu_seq++;
	WARN_ON_ONCE(--vm->mmu_in_progress < 0);
	spin_unlock(&vm->mmu_lock);
}

/* The mm is going away (exit_mmap) or the notifier is being unregistered. */
static void pv_mn_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	struct pv_vm *vm = container_of(mn, struct pv_vm, mn);
	unsigned long n;

	spin_lock(&vm->mmu_lock);
	vm->mm_dead = true;
	n = pv_vm_zap_va(vm, 0, ~0ULL);
	vm->stats.zapped_pages += n;
	if (n)
		pv_vm_flush_tlb(vm);
	spin_unlock(&vm->mmu_lock);
}

static const struct mmu_notifier_ops pv_mn_ops = {
	.release = pv_mn_release,
	.invalidate_range_start = pv_mn_invalidate_range_start,
	.invalidate_range_end = pv_mn_invalidate_range_end,
};

/* A VM_IO / VM_PFNMAP page, e.g. the vDSO's vvar. mmap_lock held for read. */
static int pv_follow_pfnmap(struct mm_struct *mm, struct vm_area_struct *vma, u64 va,
			    bool write, u64 *pa, bool *writable)
{
	struct follow_pfnmap_args args = { .vma = vma, .address = va };
	bool unlocked = false;

	if (follow_pfnmap_start(&args)) {
		if (fixup_user_fault(mm, va, write ? FAULT_FLAG_WRITE : 0, &unlocked))
			return -EFAULT;
		if (unlocked)
			return -EAGAIN;		/* @vma may be stale; let the guest refault */
		if (follow_pfnmap_start(&args))
			return -EFAULT;
	}
	*pa = (u64)args.pfn << PAGE_SHIFT;
	*writable = args.writable;
	follow_pfnmap_end(&args);
	return write && !*writable ? -EFAULT : 0;
}

/*
 * Map the page behind @va. Returns 0 (mapped, or the guest should simply
 * refault), -EFAULT if the process may not access it, or another errno.
 * Sets *flush if the calling vCPU must INVEPT before it enters again. vCPUs of
 * one VM may fault at the same time, also on the same page.
 */
int pv_vm_fault(struct pv_vm *vm, u64 gpa, u64 va, enum pv_access acc, bool *flush)
{
	const bool write = acc == PV_ACC_WRITE, fetch = acc == PV_ACC_FETCH;
	struct mm_struct *mm = vm->mm;
	struct vm_area_struct *vma;
	struct page *page = NULL;
	unsigned long flags, seq;
	bool writable = false, pfnmap, exec, xo = pv_vm_is_xo(vm, va);
	u64 *slot, perm, need, cur, pa, mt = PV_EPT_MT_WB;
	long n = 1;
	int ret = 0;

	if (xo && !fetch && acc != PV_ACC_READ_CODE)
		return -EACCES;
	slot = pv_ept_prepare(&vm->ept, gpa);
	if (IS_ERR(slot))
		return PTR_ERR(slot);

	seq = READ_ONCE(vm->mmu_seq);
	smp_rmb();	/* read the sequence before looking the page up */

	mmap_read_lock(mm);
	vma = find_vma(mm, va);
	if (!vma || va < vma->vm_start) {
		mmap_read_unlock(mm);
		return -EFAULT;
	}
	flags = vma->vm_flags;
	/*
	 * With XoM, code that can be read must not run: that leaves out what is
	 * executable without the guest having mapped it (vDSO, relay loop).
	 */
	exec = (flags & VM_EXEC) && (!vm->xom || (flags & VM_WRITE));
	if (xo ? !(flags & VM_MAYEXEC) || (flags & (VM_IO | VM_PFNMAP)) :
	    (write && !(flags & VM_WRITE)) || (fetch && !exec) ||
	    (!write && !fetch && !(flags & VM_READ))) {
		mmap_read_unlock(mm);
		return -EFAULT;
	}
	pfnmap = flags & (VM_IO | VM_PFNMAP);
	va &= PAGE_MASK;
	if (xo) {
		/* PROT_NONE for the host: only we get at the page, by force. */
		n = get_user_pages(va, 1, FOLL_FORCE, &page);
	} else if (pfnmap) {
		ret = pv_follow_pfnmap(mm, vma, va, write, &pa, &writable);
	} else if (write) {
		n = get_user_pages(va, 1, FOLL_WRITE, &page);
		writable = true;
	} else if ((flags & VM_WRITE) && get_user_page_fast_only(va, FOLL_WRITE, &page)) {
		writable = true;	/* already writable in the host: saves a later fault */
	} else {
		n = get_user_pages(va, 1, 0, &page);
	}
	mmap_read_unlock(mm);

	if (ret == -EAGAIN)
		return 0;
	if (ret)
		return ret;
	if (n != 1)	/* -EINTR: being killed, e.g. by another thread's exec */
		return n == -ENOMEM || n == -EINTR ? n : -EFAULT;
	if (!pfnmap)
		pa = page_to_phys(page);
	else if (!pfn_valid(pa >> PAGE_SHIFT))
		mt = PV_EPT_MT_UC;	/* device memory */

	perm = PV_EPT_R;
	if (writable && (flags & VM_WRITE))
		perm |= PV_EPT_W;
	if (exec)
		perm |= PV_EPT_X;
	need = write ? PV_EPT_W : fetch ? PV_EPT_X : PV_EPT_R;
	if (xo)
		perm = acc == PV_ACC_READ_CODE ? PV_EPT_R | PV_EPT_X : PV_EPT_X;

	spin_lock(&vm->mmu_lock);
	if (vm->mm_dead || vm->mmu_seq != seq ||
	    (vm->mmu_in_progress && va < vm->inv_end && va + PAGE_SIZE > vm->inv_start)) {
		vm->stats.fault_retries++;	/* the page may be stale: refault */
	} else {
		cur = READ_ONCE(*slot);
		if ((cur & need) && (cur & PV_EPT_ADDR_MASK) == pa) {
			/* Stale TLB, or another vCPU was faster. */
			vm->stats.spurious_faults++;
			*flush = true;
		} else {
			if (pv_ept_install(&vm->ept, slot, pa | perm | mt)) {
				/*
				 * More permissions for the same page: other CPUs
				 * at worst fault once more. Anything else must
				 * be gone from all of them.
				 */
				*flush = true;
				if ((cur & PV_EPT_ADDR_MASK) != pa || (cur & ~perm & PV_EPT_RWX))
					pv_vm_flush_tlb(vm);
			}
			vm->stats.ept_faults++;
			if (pfnmap)
				vm->stats.pfnmap_faults++;
		}
	}
	spin_unlock(&vm->mmu_lock);

	if (page)
		put_page(page);		/* the notifier keeps the mapping valid from here */
	return 0;
}

void pv_vm_drop_page(struct pv_vm *vm, u64 gpa)
{
	gpa &= PAGE_MASK;
	spin_lock(&vm->mmu_lock);
	if (pv_ept_zap(&vm->ept, gpa, gpa + PAGE_SIZE))
		pv_vm_flush_tlb(vm);
	spin_unlock(&vm->mmu_lock);
}

bool pv_vm_xo_uniform(struct pv_vm *vm, u64 start, u64 len)
{
	MA_STATE(mas, &vm->xo, 0, 0);
	const bool first = pv_vm_is_xo(vm, start);
	unsigned long pos = start;
	bool same = true;

	if (len > TASK_SIZE_MAX || start > TASK_SIZE_MAX - len)
		return false;
	rcu_read_lock();
	while (same && pos < start + len) {
		mas_set(&mas, pos);
		same = !!mas_walk(&mas) == first;
		if (mas.last == ULONG_MAX)
			break;
		pos = mas.last + 1;
	}
	rcu_read_unlock();
	return same;
}

int pv_vm_set_xo(struct pv_vm *vm, u64 start, u64 len, bool xo)
{
	u64 end = start + PAGE_ALIGN(len);
	int ret;

	if (!len || end <= start)
		return 0;
	ret = mtree_store_range(&vm->xo, start, end - 1, xo ? xa_mk_value(1) : NULL, GFP_KERNEL);
	/*
	 * The mmu_notifier need not have run: PROT_NONE to PROT_NONE is no
	 * change for the host. A fault that looked before must not install
	 * what it found.
	 */
	spin_lock(&vm->mmu_lock);
	vm->mmu_seq++;
	if (pv_vm_zap_va(vm, start, end))
		pv_vm_flush_tlb(vm);
	spin_unlock(&vm->mmu_lock);
	return ret;
}

/* ---- lifetime ------------------------------------------------------------ */

static void pv_vm_free(struct pv_vm *vm)
{
	int i;

	pv_fork_drop_all(vm);
	pv_signal_free_acts(vm->acts);
	xa_destroy(&vm->threads);
	pv_vm_unmanage(vm);
	if (vm->mn_registered)		/* waits for running callbacks; calls ->release */
		mmu_notifier_unregister(&vm->mn, vm->mm);
	/* No CPU may keep translations into pages we are about to free. */
	if (vm->ept.root && cpumask_available(vm->ept_used))
		pv_invept_on_cpus(vm->ept_used, vm->ept.eptp);
	pv_ept_destroy(&vm->ept);
	for (i = 0; i < PV_GPT_PAGES; i++)
		if (vm->gpt[i])
			__free_page(vm->gpt[i]);
	mtree_destroy(&vm->xo);
	free_cpumask_var(vm->ept_used);
	mmdrop(vm->mm);
	kfree(vm);
	pv_vmx_put();
}

void pv_vm_get(struct pv_vm *vm)
{
	refcount_inc(&vm->refs);
}

void pv_vm_put(struct pv_vm *vm)
{
	if (refcount_dec_and_test(&vm->refs))
		pv_vm_free(vm);
}

static long pv_vm_flush(struct pv_vm *vm)
{
	if (current->mm != vm->mm)
		return -EPERM;
	spin_lock(&vm->mmu_lock);
	pv_ept_zap(&vm->ept, 0, PV_GPA_INTERNAL);
	pv_vm_flush_tlb(vm);
	spin_unlock(&vm->mmu_lock);
	return 0;
}

/* Before the VM has vCPUs. */
static long pv_vm_xom_mode(struct pv_vm *vm, unsigned long mode)
{
	if (current->mm != vm->mm)
		return -EPERM;
	if (mode > PV_XOM_ENFORCE)
		return -EINVAL;
	if (refcount_read(&vm->refs) != 1)
		return -EBUSY;
	vm->xom = mode;
	return 0;
}

static long pv_vm_xom_add(struct pv_vm *vm, const struct pv_range *r)
{
	if (current->mm != vm->mm)
		return -EPERM;
	if (!r->len || !PAGE_ALIGNED(r->start | r->len) || r->start >= TASK_SIZE_MAX ||
	    r->len > TASK_SIZE_MAX - r->start || !vm->xom)
		return -EINVAL;
	return pv_vm_set_xo(vm, r->start, r->len, true);
}

static long pv_vm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pv_vm *vm = file->private_data;
	struct pv_vm_stats st;
	struct pv_range range;

	switch (cmd) {
	case PV_IOC_CREATE_VCPU:
		if (current->mm != vm->mm)
			return -EPERM;
		return pv_vcpu_create(vm);
	case PV_IOC_FLUSH:
		return pv_vm_flush(vm);
	case PV_IOC_XOM_MODE:
		return pv_vm_xom_mode(vm, arg);
	case PV_IOC_XOM_ADD:
		if (copy_from_user(&range, (void __user *)arg, sizeof(range)))
			return -EFAULT;
		return pv_vm_xom_add(vm, &range);
	case PV_IOC_VM_STATS:
		spin_lock(&vm->mmu_lock);
		st = vm->stats;
		st.mapped_pages = vm->ept.mapped - PV_GPT_PAGES;	/* minus guest page tables */
		spin_unlock(&vm->mmu_lock);
		st.ept_tables = atomic_long_read(&vm->ept.tables);
		return copy_to_user((void __user *)arg, &st, sizeof(st)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

static int pv_vm_release(struct inode *inode, struct file *file)
{
	pv_vm_put(file->private_data);
	return 0;
}

static const struct file_operations pv_vm_fops = {
	.owner = THIS_MODULE,
	.release = pv_vm_release,
	.unlocked_ioctl = pv_vm_ioctl,
	.llseek = noop_llseek,
};

struct pv_vm *pv_vm_new(void)
{
	struct pv_vm *vm;
	int ret;

	if (boot_cpu_data.x86_phys_bits < PV_MIN_PHYS_BITS || !boot_cpu_has(X86_FEATURE_GBPAGES))
		return ERR_PTR(-EOPNOTSUPP);
	ret = pv_vmx_get();		/* put by pv_vm_free() */
	if (ret)
		return ERR_PTR(ret);
	vm = kzalloc(sizeof(*vm), GFP_KERNEL_ACCOUNT);
	if (!vm) {
		pv_vmx_put();
		return ERR_PTR(-ENOMEM);
	}
	refcount_set(&vm->refs, 1);
	INIT_LIST_HEAD(&vm->node);
	spin_lock_init(&vm->mmu_lock);
	mt_init_flags(&vm->xo, MT_FLAGS_USE_RCU);	/* faults look while a call changes it */
	xa_init(&vm->threads);
	spin_lock_init(&vm->fork_lock);
	INIT_LIST_HEAD(&vm->forks);
	init_waitqueue_head(&vm->map_wait);
	vm->mm = current->mm;
	mmgrab(vm->mm);

	ret = -ENOMEM;
	if (!zalloc_cpumask_var(&vm->ept_used, GFP_KERNEL_ACCOUNT))
		goto fail;
	ret = pv_ept_init(&vm->ept);
	if (ret)
		goto fail;
	ret = pv_vm_build_memory(vm);
	if (ret)
		goto fail;
	vm->mn.ops = &pv_mn_ops;
	ret = mmu_notifier_register(&vm->mn, vm->mm);
	if (ret)
		goto fail;
	vm->mn_registered = true;
	return vm;
fail:
	pv_vm_put(vm);
	return ERR_PTR(ret);
}

long pv_vm_create(void)
{
	struct pv_vm *vm = pv_vm_new();
	int fd;

	if (IS_ERR(vm))
		return PTR_ERR(vm);
	fd = anon_inode_getfd("procvisor-vm", &pv_vm_fops, vm, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		pv_vm_put(vm);
	return fd;
}

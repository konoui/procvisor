// SPDX-License-Identifier: GPL-2.0
/*
 * M1: per-CPU VMXON / VMXOFF.
 *
 * Rules carried over from ksm (see docs/DESIGN.md):
 *  - VMXON regions are allocated in process context, once, for every possible
 *    CPU. Nothing is allocated in IPI context.
 *  - Enabling is all-or-nothing: if any CPU fails, every CPU is turned off.
 *  - CR4.VMXE is only cleared after VMXOFF, and only by the owner.
 *  - A CPU where CR4.VMXE is already set belongs to someone else (kvm_intel):
 *    leave it alone and fail with -EBUSY.
 *
 * Locking: pv_vmx_lock serialises enable/disable, the user count and
 * pv_vmcs_release(). pv_enabled is written only with cpus_read_lock() held and
 * read by the hotplug callbacks, which run under the hotplug write lock, so the
 * two never race. The hotplug callbacks must not take pv_vmx_lock (enable
 * takes it before cpus_read_lock()).
 *
 * M3: every CPU keeps a list of the vCPU VMCSs that are active on it. A VMCS
 * may be active on one CPU only; moving it means VMCLEAR on the old CPU first.
 * The list and pv_cpu.cur_vmcs are only touched on their own CPU with IRQs
 * off (from the vCPU thread, an IPI or the hotplug callback).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/reboot.h>
#include <linux/smp.h>
#include <asm/asm.h>
#include <asm/cpufeature.h>
#include <asm/msr.h>
#include <asm/msr-index.h>
#include <asm/processor-flags.h>
#include <asm/reboot.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>

#include "pv.h"
#include "pv_vmx_ops.h"

struct pv_cpu {
	struct page *vmxon_page;
	bool vmx_on;
	int last_err;
	struct list_head loaded;	/* struct pv_loaded_vmcs active here */
	u64 cur_vmcs;			/* physical address of the current VMCS, 0 if none */
};

static DEFINE_PER_CPU(struct pv_cpu, pv_cpus);
static DEFINE_MUTEX(pv_vmx_lock);
static bool pv_enabled;
static unsigned int pv_users;		/* vCPUs and test runs holding VMX on */
static u64 pv_basic;
static struct page *pv_msr_bitmap_page;
static int pv_hp_state;

static int pv_vmxon(u64 pa)
{
	asm goto("1: vmxon %[pa]\n\t"
		 "jbe %l[fail]\n\t"		/* CF=1 or ZF=1: VMfail */
		 _ASM_EXTABLE(1b, %l[fault])
		 : : [pa] "m" (pa) : "cc", "memory" : fail, fault);
	return 0;
fail:
	return -EIO;
fault:
	return -EFAULT;
}

static int pv_vmxoff(void)
{
	asm goto("1: vmxoff\n\t"
		 _ASM_EXTABLE(1b, %l[fault])
		 : : : "cc", "memory" : fault);
	return 0;
fault:
	return -EFAULT;
}

/* Must run with IRQs off on the CPU being enabled. */
static int pv_cpu_vmxon(void)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);
	u64 fc, fixed0, fixed1;
	unsigned long cr0, cr4;
	int ret;

	if (pc->vmx_on)
		return 0;

	cr4 = __read_cr4();
	if (cr4 & X86_CR4_VMXE)
		return -EBUSY;

	pv_rdmsr(MSR_IA32_FEAT_CTL, fc);
	if (!(fc & FEAT_CTL_LOCKED) || !(fc & FEAT_CTL_VMX_ENABLED_OUTSIDE_SMX))
		return -EACCES;

	/* Refuse rather than silently rewrite CR0/CR4 behind the kernel's back. */
	cr0 = read_cr0();
	pv_rdmsr(MSR_IA32_VMX_CR0_FIXED0, fixed0);
	pv_rdmsr(MSR_IA32_VMX_CR0_FIXED1, fixed1);
	if ((cr0 & fixed0) != fixed0 || (cr0 & ~fixed1))
		return -EINVAL;

	cr4 |= X86_CR4_VMXE;
	pv_rdmsr(MSR_IA32_VMX_CR4_FIXED0, fixed0);
	pv_rdmsr(MSR_IA32_VMX_CR4_FIXED1, fixed1);
	if ((cr4 & fixed0) != fixed0 || (cr4 & ~fixed1))
		return -EINVAL;

	cr4_set_bits(X86_CR4_VMXE);
	ret = pv_vmxon(page_to_phys(pc->vmxon_page));
	if (ret) {
		cr4_clear_bits(X86_CR4_VMXE);
		return ret;
	}

	/* Drop EPT/VPID-tagged translations left from an earlier VMX session. */
	pv_invept(VMX_EPT_EXTENT_GLOBAL, 0);
	pv_invvpid(VMX_VPID_EXTENT_ALL_CONTEXT, 0);
	pc->cur_vmcs = 0;
	pc->vmx_on = true;
	return 0;
}

/* VMCLEAR @lv, which is active on this CPU. IRQs off. */
static void pv_cpu_vmclear(struct pv_cpu *pc, struct pv_loaded_vmcs *lv)
{
	if (pc->vmx_on)
		pv_vmclear(lv->pa);
	if (pc->cur_vmcs == lv->pa)
		pc->cur_vmcs = 0;
	list_del_init(&lv->node);
	lv->launched = false;
	WRITE_ONCE(lv->cpu, -1);
}

/* Must run with IRQs off on the CPU being disabled. */
static void pv_cpu_vmxoff(void)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);
	struct pv_loaded_vmcs *lv, *tmp;

	if (!pc->vmx_on)
		return;

	list_for_each_entry_safe(lv, tmp, &pc->loaded, node)
		pv_cpu_vmclear(pc, lv);
	if (pv_vmxoff())
		pr_err(PV_NAME ": cpu%d: VMXOFF faulted\n", smp_processor_id());
	cr4_clear_bits(X86_CR4_VMXE);
	pc->vmx_on = false;
}

static void pv_ipi_vmxon(void *unused)
{
	this_cpu_ptr(&pv_cpus)->last_err = pv_cpu_vmxon();
}

static void pv_ipi_vmxoff(void *unused)
{
	pv_cpu_vmxoff();
}

int pv_vmx_enable(void)
{
	int cpu, err, ret = 0;

	mutex_lock(&pv_vmx_lock);
	cpus_read_lock();
	if (!pv_enabled) {
		on_each_cpu(pv_ipi_vmxon, NULL, 1);
		for_each_online_cpu(cpu) {
			err = per_cpu(pv_cpus, cpu).last_err;
			if (err) {
				pr_err(PV_NAME ": cpu%d: VMXON failed: %d\n", cpu, err);
				ret = err;
			}
		}
		if (ret)		/* all or nothing */
			on_each_cpu(pv_ipi_vmxoff, NULL, 1);
		else
			pv_enabled = true;
	}
	cpus_read_unlock();
	mutex_unlock(&pv_vmx_lock);
	return ret;
}

static int __pv_vmx_disable(bool force)
{
	int ret = 0;

	mutex_lock(&pv_vmx_lock);
	cpus_read_lock();
	if (pv_users && !force) {
		ret = -EBUSY;
	} else if (pv_enabled) {
		/* vCPU threads notice at their next entry and fail with -ENXIO. */
		WRITE_ONCE(pv_enabled, false);
		on_each_cpu(pv_ipi_vmxoff, NULL, 1);
	}
	cpus_read_unlock();
	mutex_unlock(&pv_vmx_lock);
	return ret;
}

/* Fails with -EBUSY while vCPUs exist. */
int pv_vmx_disable(void)
{
	return __pv_vmx_disable(false);
}

int pv_vmx_get(void)
{
	int ret = 0;

	mutex_lock(&pv_vmx_lock);
	if (pv_enabled)
		pv_users++;
	else
		ret = -ENXIO;
	mutex_unlock(&pv_vmx_lock);
	return ret;
}

void pv_vmx_put(void)
{
	mutex_lock(&pv_vmx_lock);
	if (!WARN_ON_ONCE(!pv_users))
		pv_users--;
	mutex_unlock(&pv_vmx_lock);
}

/*
 * Make @lv current on this CPU. IRQs and preemption off. The caller must have
 * released it from any other CPU first (pv_vmcs_release()).
 *
 * Returns 0 (*moved: newly active here, so VMLAUNCH and per-CPU host state),
 * -EAGAIN if this CPU is leaving VMX operation (going offline), -ENXIO if VMX
 * was turned off, -EXDEV if @lv is still active elsewhere.
 */
int pv_vmcs_activate(struct pv_loaded_vmcs *lv, bool *moved)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);
	int cpu = smp_processor_id();

	lockdep_assert_irqs_disabled();
	*moved = false;
	if (!pc->vmx_on)
		return READ_ONCE(pv_enabled) ? -EAGAIN : -ENXIO;
	if (lv->cpu != cpu) {
		if (lv->cpu >= 0)
			return -EXDEV;
		list_add(&lv->node, &pc->loaded);
		lv->launched = false;
		WRITE_ONCE(lv->cpu, cpu);
		*moved = true;
	}
	if (pc->cur_vmcs != lv->pa) {
		if (pv_vmptrld(lv->pa))
			return -EIO;
		pc->cur_vmcs = lv->pa;
	}
	return 0;
}

static void pv_ipi_vmcs_clear(void *data)
{
	struct pv_loaded_vmcs *lv = data;

	if (lv->cpu == smp_processor_id())	/* else the CPU went through VMXOFF */
		pv_cpu_vmclear(this_cpu_ptr(&pv_cpus), lv);
}

/* VMCLEAR @lv wherever it is active. Sleeps. */
void pv_vmcs_release(struct pv_loaded_vmcs *lv)
{
	int cpu;

	mutex_lock(&pv_vmx_lock);
	cpus_read_lock();
	cpu = READ_ONCE(lv->cpu);
	if (cpu >= 0)
		smp_call_function_single(cpu, pv_ipi_vmcs_clear, lv, 1);
	WARN_ON_ONCE(READ_ONCE(lv->cpu) >= 0);
	cpus_read_unlock();
	mutex_unlock(&pv_vmx_lock);
}

static void pv_ipi_invept(void *data)
{
	if (this_cpu_ptr(&pv_cpus)->vmx_on)
		pv_invept(VMX_EPT_EXTENT_CONTEXT, *(u64 *)data);
}

/*
 * INVEPT single-context for @eptp on the online CPUs in @mask, and wait. Does
 * not sleep (mmu_notifier callbacks may not), but needs IRQs on. A CPU that
 * goes offline meanwhile leaves VMX operation, and VMXON invalidates
 * everything, so missing it is harmless.
 */
void pv_invept_on_cpus(const struct cpumask *mask, u64 eptp)
{
	on_each_cpu_mask(mask, pv_ipi_invept, &eptp, 1);
}

u64 pv_vmx_basic(void)
{
	return pv_basic;
}

u64 pv_msr_bitmap(void)
{
	return page_to_phys(pv_msr_bitmap_page);
}

struct page *pv_vmcs_alloc(void)
{
	struct page *page = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);

	if (page)
		*(u32 *)page_address(page) = vmx_basic_vmcs_revision_id(pv_basic);
	return page;
}

void pv_vmx_status(struct pv_status *st)
{
	int cpu;

	memset(st, 0, sizeof(*st));
	cpus_read_lock();
	st->enabled = pv_enabled;
	for_each_online_cpu(cpu) {
		st->online_cpus++;
		if (per_cpu(pv_cpus, cpu).vmx_on)
			st->vmx_on_cpus++;
	}
	cpus_read_unlock();
}

/* Hotplug callbacks run on the CPU in question, under the hotplug lock. */
static int pv_cpu_online(unsigned int cpu)
{
	unsigned long flags;
	int ret;

	if (!pv_enabled)
		return 0;

	local_irq_save(flags);
	ret = pv_cpu_vmxon();
	local_irq_restore(flags);
	if (ret)
		pr_err(PV_NAME ": cpu%u: VMXON on online failed: %d\n", cpu, ret);
	return ret;
}

static int pv_cpu_offline(unsigned int cpu)
{
	unsigned long flags;

	local_irq_save(flags);
	pv_cpu_vmxoff();
	local_irq_restore(flags);
	return 0;
}

/*
 * A CPU left in VMX operation blocks INIT, which can hang reboot/kexec.
 * Orderly reboot goes through this notifier, emergencies through
 * pv_emergency_vmxoff() below.
 */
static int pv_reboot(struct notifier_block *nb, unsigned long action, void *data)
{
	__pv_vmx_disable(true);
	return NOTIFY_OK;
}

static struct notifier_block pv_reboot_nb = {
	.notifier_call = pv_reboot,
};

/*
 * Emergency reboot/kexec/crash: called on every CPU (possibly in NMI context)
 * so that no CPU is left in VMX operation, which would block INIT.
 */
static void pv_emergency_vmxoff(void)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);

	if (!pc->vmx_on)
		return;
	pv_vmxoff();
	cr4_clear_bits(X86_CR4_VMXE);
	pc->vmx_on = false;
	pc->cur_vmcs = 0;
}

static void pv_free_regions(void)
{
	int cpu;

	for_each_possible_cpu(cpu) {
		struct pv_cpu *pc = per_cpu_ptr(&pv_cpus, cpu);

		if (pc->vmxon_page) {
			__free_page(pc->vmxon_page);
			pc->vmxon_page = NULL;
		}
	}
	if (pv_msr_bitmap_page)
		__free_page(pv_msr_bitmap_page);
}

int pv_vmx_init(void)
{
	int cpu, ret;

	if (!boot_cpu_has(X86_FEATURE_VMX))
		return -ENODEV;

	pv_rdmsr(MSR_IA32_VMX_BASIC, pv_basic);
	if (vmx_basic_vmcs_size(pv_basic) > PAGE_SIZE ||
	    (pv_basic & VMX_BASIC_32BIT_PHYS_ADDR_ONLY))
		return -EOPNOTSUPP;

	pv_msr_bitmap_page = alloc_page(GFP_KERNEL);
	if (!pv_msr_bitmap_page)
		return -ENOMEM;
	memset(page_address(pv_msr_bitmap_page), 0xff, PAGE_SIZE);
	for_each_possible_cpu(cpu) {
		struct page *page;

		page = alloc_pages_node(cpu_to_node(cpu), GFP_KERNEL | __GFP_ZERO, 0);
		if (!page) {
			pv_free_regions();
			return -ENOMEM;
		}
		*(u32 *)page_address(page) = vmx_basic_vmcs_revision_id(pv_basic);
		per_cpu(pv_cpus, cpu).vmxon_page = page;
		INIT_LIST_HEAD(&per_cpu(pv_cpus, cpu).loaded);
	}

	ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, PV_NAME ":online",
					pv_cpu_online, pv_cpu_offline);
	if (ret < 0) {
		pv_free_regions();
		return ret;
	}
	pv_hp_state = ret;

	register_reboot_notifier(&pv_reboot_nb);
	cpu_emergency_register_virt_callback(pv_emergency_vmxoff);
	return 0;
}

void pv_vmx_exit(void)
{
	/* No vCPU can exist here: each vCPU file holds a module reference. */
	__pv_vmx_disable(true);
	cpu_emergency_unregister_virt_callback(pv_emergency_vmxoff);
	unregister_reboot_notifier(&pv_reboot_nb);
	cpuhp_remove_state_nocalls(pv_hp_state);
	pv_free_regions();
}

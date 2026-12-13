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
#include <linux/version.h>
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

#define PV_BASIC_REGION_SIZE(b)	(((b) >> 32) & 0x1fff)
#define PV_BASIC_32BIT_ADDR	(1ULL << 48)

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
static u32 pv_vmcs_revision;
static int pv_hp_state = -1;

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

/* VMCLEAR every vCPU VMCS active on this CPU. IRQs off. */
static void pv_cpu_clear_loaded(void)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);
	struct pv_loaded_vmcs *lv, *tmp;

	list_for_each_entry_safe(lv, tmp, &pc->loaded, node) {
		if (pc->vmx_on)
			pv_vmclear(lv->pa);
		list_del_init(&lv->node);
		lv->launched = false;
		WRITE_ONCE(lv->cpu, -1);
	}
	pc->cur_vmcs = 0;
}

/* Must run with IRQs off on the CPU being disabled. */
static void pv_cpu_vmxoff(void)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);

	if (!pc->vmx_on)
		return;

	pv_cpu_clear_loaded();
	if (pv_vmxoff())
		pr_err(PV_NAME ": cpu%d: VMXOFF faulted\n", smp_processor_id());
	cr4_clear_bits(X86_CR4_VMXE);
	pc->vmx_on = false;
}

static void pv_ipi_vmxon(void *failed)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);

	pc->last_err = pv_cpu_vmxon();
	if (pc->last_err)
		cpumask_set_cpu(smp_processor_id(), failed);
}

static void pv_ipi_vmxoff(void *unused)
{
	pv_cpu_vmxoff();
}

int pv_vmx_enable(void)
{
	cpumask_var_t failed;
	int cpu, ret = 0;

	if (!zalloc_cpumask_var(&failed, GFP_KERNEL))
		return -ENOMEM;

	mutex_lock(&pv_vmx_lock);
	cpus_read_lock();
	if (!pv_enabled) {
		on_each_cpu(pv_ipi_vmxon, failed, 1);
		if (cpumask_empty(failed)) {
			pv_enabled = true;
		} else {
			for_each_cpu(cpu, failed) {
				ret = per_cpu(pv_cpus, cpu).last_err;
				pr_err(PV_NAME ": cpu%d: VMXON failed: %d\n", cpu, ret);
			}
			/* All or nothing. */
			on_each_cpu(pv_ipi_vmxoff, NULL, 1);
		}
	}
	cpus_read_unlock();
	mutex_unlock(&pv_vmx_lock);

	free_cpumask_var(failed);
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
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);

	if (lv->cpu != smp_processor_id())
		return;		/* already cleared (CPU went through VMXOFF) */
	if (pc->vmx_on)
		pv_vmclear(lv->pa);
	if (pc->cur_vmcs == lv->pa)
		pc->cur_vmcs = 0;
	list_del_init(&lv->node);
	lv->launched = false;
	WRITE_ONCE(lv->cpu, -1);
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

/* The caller VMCLEARed the current VMCS itself (test run). Preemption off. */
void pv_vmcs_forget_current(void)
{
	this_cpu_ptr(&pv_cpus)->cur_vmcs = 0;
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

u32 pv_vmx_revision(void)
{
	return pv_vmcs_revision;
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
}

int pv_vmx_init(void)
{
	u64 basic;
	int cpu, ret;

	if (!boot_cpu_has(X86_FEATURE_VMX))
		return -ENODEV;

	pv_rdmsr(MSR_IA32_VMX_BASIC, basic);
	pv_vmcs_revision = basic & 0x7fffffff;
	if (PV_BASIC_REGION_SIZE(basic) > PAGE_SIZE || (basic & PV_BASIC_32BIT_ADDR))
		return -EOPNOTSUPP;

	for_each_possible_cpu(cpu) {
		struct page *page;

		page = alloc_pages_node(cpu_to_node(cpu), GFP_KERNEL | __GFP_ZERO, 0);
		if (!page) {
			pv_free_regions();
			return -ENOMEM;
		}
		*(u32 *)page_address(page) = pv_vmcs_revision;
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
	if (pv_hp_state >= 0)
		cpuhp_remove_state_nocalls(pv_hp_state);
	pv_free_regions();
}

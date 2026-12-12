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
 * Locking: pv_vmx_lock serialises enable/disable. pv_enabled is written only
 * with cpus_read_lock() held and read by the hotplug callbacks, which run under
 * the hotplug write lock, so the two never race. The hotplug callbacks must not
 * take pv_vmx_lock (enable takes it before cpus_read_lock()).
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

#define PV_BASIC_REGION_SIZE(b)	(((b) >> 32) & 0x1fff)
#define PV_BASIC_32BIT_ADDR	(1ULL << 48)

struct pv_cpu {
	struct page *vmxon_page;
	bool vmx_on;
	int last_err;
};

static DEFINE_PER_CPU(struct pv_cpu, pv_cpus);
static DEFINE_MUTEX(pv_vmx_lock);
static bool pv_enabled;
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

	pc->vmx_on = true;
	return 0;
}

/* Must run with IRQs off on the CPU being disabled. */
static void pv_cpu_vmxoff(void)
{
	struct pv_cpu *pc = this_cpu_ptr(&pv_cpus);

	if (!pc->vmx_on)
		return;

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

int pv_vmx_disable(void)
{
	mutex_lock(&pv_vmx_lock);
	cpus_read_lock();
	if (pv_enabled) {
		on_each_cpu(pv_ipi_vmxoff, NULL, 1);
		pv_enabled = false;
	}
	cpus_read_unlock();
	mutex_unlock(&pv_vmx_lock);
	return 0;
}

int pv_vmx_get(void)
{
	mutex_lock(&pv_vmx_lock);
	if (!pv_enabled) {
		mutex_unlock(&pv_vmx_lock);
		return -ENXIO;
	}
	return 0;
}

void pv_vmx_put(void)
{
	mutex_unlock(&pv_vmx_lock);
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
	pv_vmx_disable();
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
	pv_vmx_disable();
	cpu_emergency_unregister_virt_callback(pv_emergency_vmxoff);
	unregister_reboot_notifier(&pv_reboot_nb);
	if (pv_hp_state >= 0)
		cpuhp_remove_state_nocalls(pv_hp_state);
	pv_free_regions();
}

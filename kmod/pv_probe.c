// SPDX-License-Identifier: GPL-2.0
/*
 * pv_probe: milestone 0 of procvisor.
 *
 * Reports whether this (possibly nested) CPU exposes the VMX features that
 * procvisor needs, most importantly EPT execute-only pages. It touches no VMX
 * state: it only reads MSRs and CR4, prints a report and stays loaded doing
 * nothing until it is removed.
 *
 *   sudo insmod pv_probe.ko && sudo dmesg | grep pv_probe && sudo rmmod pv_probe
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/smp.h>
#include <linux/cpumask.h>
#include <asm/cpufeature.h>
#include <asm/msr.h>
#include <asm/msr-index.h>
#include <asm/processor-flags.h>
#include <asm/special_insns.h>
#include <asm/vmx.h>

#include "pv.h"

static const char *pv_yn(bool v)
{
	return v ? "yes" : "NO";
}

static void read_cr4_vmxe(void *info)
{
	if (__read_cr4() & X86_CR4_VMXE)
		atomic_inc((atomic_t *)info);
}

static int read_msr(u32 msr, u64 *val, const char *name)
{
	if (pv_rdmsr_safe(msr, val)) {
		pr_err("pv_probe: reading %s (0x%x) faulted\n", name, msr);
		return -EIO;
	}
	return 0;
}

static int __init pv_probe_init(void)
{
	u64 feat_ctl, basic, procbased, procbased2, ept_vpid;
	u32 cpu_allowed1, sec_allowed1, vpid;
	atomic_t vmxe_cpus = ATOMIC_INIT(0);
	bool ok = true;

	if (!boot_cpu_has(X86_FEATURE_VMX)) {
		pr_err("pv_probe: no VMX (AMD CPU, nested virtualization off, or VMX disabled by firmware)\n");
		return -ENODEV;
	}

	if (read_msr(MSR_IA32_FEAT_CTL, &feat_ctl, "IA32_FEATURE_CONTROL") ||
	    read_msr(MSR_IA32_VMX_BASIC, &basic, "IA32_VMX_BASIC"))
		return -EIO;

	if (read_msr((basic & VMX_BASIC_TRUE_CTLS) ?
		     MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS,
		     &procbased, "IA32_VMX_(TRUE_)PROCBASED_CTLS"))
		return -EIO;
	cpu_allowed1 = procbased >> 32;

	sec_allowed1 = 0;
	ept_vpid = 0;
	if (cpu_allowed1 & CPU_BASED_ACTIVATE_SECONDARY_CONTROLS) {
		if (read_msr(MSR_IA32_VMX_PROCBASED_CTLS2, &procbased2,
			     "IA32_VMX_PROCBASED_CTLS2"))
			return -EIO;
		sec_allowed1 = procbased2 >> 32;
	}
	if (sec_allowed1 & (SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID)) {
		if (read_msr(MSR_IA32_VMX_EPT_VPID_CAP, &ept_vpid,
			     "IA32_VMX_EPT_VPID_CAP"))
			return -EIO;
	}

	vpid = ept_vpid >> 32;		/* where the kernel counts its VMX_VPID_* bits from */

	on_each_cpu(read_cr4_vmxe, &vmxe_cpus, 1);

	pr_info("pv_probe: ---- VMX capability report ----\n");
	pr_info("pv_probe: FEATURE_CONTROL=0x%llx locked=%s vmx_outside_smx=%s\n",
		feat_ctl, pv_yn(feat_ctl & FEAT_CTL_LOCKED),
		pv_yn(feat_ctl & FEAT_CTL_VMX_ENABLED_OUTSIDE_SMX));
	pr_info("pv_probe: VMX_BASIC=0x%llx revision=0x%x true_ctls=%s\n",
		basic, (u32)(basic & 0x7fffffff), pv_yn(basic & VMX_BASIC_TRUE_CTLS));
	pr_info("pv_probe: primary: secondary=%s cr3_load_exiting=%s mtf=%s\n",
		pv_yn(cpu_allowed1 & CPU_BASED_ACTIVATE_SECONDARY_CONTROLS),
		pv_yn(cpu_allowed1 & CPU_BASED_CR3_LOAD_EXITING),
		pv_yn(cpu_allowed1 & CPU_BASED_MONITOR_TRAP_FLAG));
	pr_info("pv_probe: secondary: ept=%s vpid=%s unrestricted=%s vmfunc=%s ept_ve=%s mbec=%s\n",
		pv_yn(sec_allowed1 & SECONDARY_EXEC_ENABLE_EPT),
		pv_yn(sec_allowed1 & SECONDARY_EXEC_ENABLE_VPID),
		pv_yn(sec_allowed1 & SECONDARY_EXEC_UNRESTRICTED_GUEST),
		pv_yn(sec_allowed1 & SECONDARY_EXEC_ENABLE_VMFUNC),
		pv_yn(sec_allowed1 & SECONDARY_EXEC_EPT_VIOLATION_VE),
		pv_yn(sec_allowed1 & SECONDARY_EXEC_MODE_BASED_EPT_EXEC));
	pr_info("pv_probe: EPT_VPID_CAP=0x%llx\n", ept_vpid);
	pr_info("pv_probe:   execute_only=%s walk4=%s walk5=%s wb=%s uc=%s 2mb=%s 1gb=%s ad=%s\n",
		pv_yn(ept_vpid & VMX_EPT_EXECUTE_ONLY_BIT), pv_yn(ept_vpid & VMX_EPT_PAGE_WALK_4_BIT),
		pv_yn(ept_vpid & VMX_EPT_PAGE_WALK_5_BIT), pv_yn(ept_vpid & VMX_EPTP_WB_BIT),
		pv_yn(ept_vpid & VMX_EPTP_UC_BIT), pv_yn(ept_vpid & VMX_EPT_2MB_PAGE_BIT),
		pv_yn(ept_vpid & VMX_EPT_1GB_PAGE_BIT), pv_yn(ept_vpid & VMX_EPT_AD_BIT));
	pr_info("pv_probe:   invept=%s (single=%s all=%s) invvpid=%s (single=%s all=%s)\n",
		pv_yn(ept_vpid & VMX_EPT_INVEPT_BIT), pv_yn(ept_vpid & VMX_EPT_EXTENT_CONTEXT_BIT),
		pv_yn(ept_vpid & VMX_EPT_EXTENT_GLOBAL_BIT), pv_yn(vpid & VMX_VPID_INVVPID_BIT),
		pv_yn(vpid & VMX_VPID_EXTENT_SINGLE_CONTEXT_BIT), pv_yn(vpid & VMX_VPID_EXTENT_GLOBAL_CONTEXT_BIT));
	pr_info("pv_probe: CR4.VMXE already set on %d of %u online CPUs%s\n",
		atomic_read(&vmxe_cpus), num_online_cpus(),
		atomic_read(&vmxe_cpus) ? " (another hypervisor such as kvm_intel owns VMX)" : "");

	/* What procvisor cannot run without. */
	if (!(feat_ctl & FEAT_CTL_LOCKED) ||
	    !(feat_ctl & FEAT_CTL_VMX_ENABLED_OUTSIDE_SMX))
		ok = false;
	if (!(sec_allowed1 & SECONDARY_EXEC_ENABLE_EPT) || !(sec_allowed1 & SECONDARY_EXEC_ENABLE_VPID))
		ok = false;
	if (!(ept_vpid & VMX_EPT_PAGE_WALK_4_BIT) || !(ept_vpid & VMX_EPTP_WB_BIT) ||
	    !(ept_vpid & VMX_EPT_INVEPT_BIT) || !(ept_vpid & VMX_EPT_EXTENT_GLOBAL_BIT))
		ok = false;
	if (!(ept_vpid & VMX_EPT_EXECUTE_ONLY_BIT))
		ok = false;

	pr_info("pv_probe: verdict: %s\n", ok ?
		"OK, procvisor (including XoM) can run here" :
		"NOT OK, see the NO entries above (execute_only is required for XoM)");
	return 0;
}

static void __exit pv_probe_exit(void)
{
}

module_init(pv_probe_init);
module_exit(pv_probe_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("procvisor milestone 0: VMX/EPT capability probe");

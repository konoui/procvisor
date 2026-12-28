// SPDX-License-Identifier: GPL-2.0
/* VMCS helpers: control MSR adjustment, and fields all guests have in common. */
#include <linux/kernel.h>
#include <asm/cpu_entry_area.h>
#include <asm/desc.h>
#include <asm/msr.h>
#include <asm/msr-index.h>
#include <asm/segment.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>
#include <asm/vmx.h>

#include "pv.h"
#include "pv_regs.h"
#include "pv_vmx_ops.h"

static_assert(PV_VMCS_HOST_RSP == HOST_RSP);

/*
 * Allowed-0 bits (low half) must be 1, allowed-1 bits (high half) may be 1.
 * Fails if a bit in @required cannot be set. @msr is the plain one; the
 * IA32_VMX_TRUE_*_CTLS that replaces it, if there is one, is read instead.
 */
int pv_adjust_ctl(u32 msr, u32 want, u32 required, u32 *out)
{
	u64 v;
	u32 ctl;

	if (msr >= MSR_IA32_VMX_PINBASED_CTLS && msr <= MSR_IA32_VMX_ENTRY_CTLS &&
	    (pv_vmx_basic() & VMX_BASIC_TRUE_CTLS))
		msr += MSR_IA32_VMX_TRUE_PINBASED_CTLS - MSR_IA32_VMX_PINBASED_CTLS;
	pv_rdmsr(msr, v);
	ctl = (want | (u32)v) & (u32)(v >> 32);
	if ((ctl & required) != required) {
		pr_err(PV_NAME ": control MSR 0x%x lacks 0x%x\n", msr, required & ~ctl);
		return -EOPNOTSUPP;
	}
	*out = ctl;
	return 0;
}

static unsigned long pv_fixed_bits(unsigned long val, u32 msr0, u32 msr1)
{
	u64 f0, f1;

	pv_rdmsr(msr0, f0);
	pv_rdmsr(msr1, f1);
	return (val | f0) & f1;
}

/*
 * What is the same for every guest: all exceptions and MSR accesses exit, no
 * TSC offset, no LDT, no IDT, nothing pending. The guest cannot change
 * @cr0 and @cr4, which get the bits VMX requires, and reads them as they are
 * except for CR4.VMXE. VMCS current. The rest is up to the caller: execution
 * controls, segments, TR base and limit, GDTR, CR3, EFER, RIP, RSP, RFLAGS.
 */
int pv_vmcs_guest_const(unsigned long cr0, unsigned long cr4, u16 vpid, u64 eptp)
{
	int err = 0;

	cr0 = pv_fixed_bits(cr0, MSR_IA32_VMX_CR0_FIXED0, MSR_IA32_VMX_CR0_FIXED1);
	cr4 = pv_fixed_bits(cr4, MSR_IA32_VMX_CR4_FIXED0, MSR_IA32_VMX_CR4_FIXED1);
	err |= pv_vmwrite(GUEST_CR0, cr0);
	err |= pv_vmwrite(GUEST_CR4, cr4);
	err |= pv_vmwrite(CR0_GUEST_HOST_MASK, ~0UL);	/* any write exits */
	err |= pv_vmwrite(CR4_GUEST_HOST_MASK, ~0UL);
	err |= pv_vmwrite(CR0_READ_SHADOW, cr0);
	err |= pv_vmwrite(CR4_READ_SHADOW, cr4 & ~X86_CR4_VMXE);

	err |= pv_vmwrite(EXCEPTION_BITMAP, 0xffffffff);
	err |= pv_vmwrite(PAGE_FAULT_ERROR_CODE_MASK, 0);
	err |= pv_vmwrite(PAGE_FAULT_ERROR_CODE_MATCH, 0);
	err |= pv_vmwrite(CR3_TARGET_COUNT, 0);
	err |= pv_vmwrite(VM_EXIT_MSR_STORE_COUNT, 0);
	err |= pv_vmwrite(VM_EXIT_MSR_LOAD_COUNT, 0);
	err |= pv_vmwrite(VM_ENTRY_MSR_LOAD_COUNT, 0);
	err |= pv_vmwrite(VM_ENTRY_INTR_INFO_FIELD, 0);
	err |= pv_vmwrite(TSC_OFFSET, 0);
	err |= pv_vmwrite(VIRTUAL_PROCESSOR_ID, vpid);
	err |= pv_vmwrite(EPT_POINTER, eptp);
	err |= pv_vmwrite(MSR_BITMAP, pv_msr_bitmap());
	err |= pv_vmwrite(VMCS_LINK_POINTER, ~0ULL);

	err |= pv_vmwrite(GUEST_LDTR_SELECTOR, 0);
	err |= pv_vmwrite(GUEST_LDTR_BASE, 0);
	err |= pv_vmwrite(GUEST_LDTR_LIMIT, 0);
	err |= pv_vmwrite(GUEST_LDTR_AR_BYTES, 0x10000);	/* unusable */
	err |= pv_vmwrite(GUEST_TR_SELECTOR, 0x18);
	err |= pv_vmwrite(GUEST_TR_AR_BYTES, 0x008b);		/* busy 64-bit TSS */
	err |= pv_vmwrite(GUEST_IDTR_BASE, 0);
	err |= pv_vmwrite(GUEST_IDTR_LIMIT, 0);
	err |= pv_vmwrite(GUEST_DR7, 0x400);
	err |= pv_vmwrite(GUEST_IA32_DEBUGCTL, 0);
	err |= pv_vmwrite(GUEST_SYSENTER_CS, 0);
	err |= pv_vmwrite(GUEST_SYSENTER_ESP, 0);
	err |= pv_vmwrite(GUEST_SYSENTER_EIP, 0);
	err |= pv_vmwrite(GUEST_ACTIVITY_STATE, 0);
	err |= pv_vmwrite(GUEST_INTERRUPTIBILITY_INFO, 0);
	err |= pv_vmwrite(GUEST_PENDING_DBG_EXCEPTIONS, 0);
	return err ? -EIO : 0;
}

/* Host fields that are the same on every CPU. VMCS must be current. */
int pv_vmcs_host_const(void)
{
	u64 efer, cs;
	int err = 0;

	pv_rdmsr(MSR_EFER, efer);
	pv_rdmsr(MSR_IA32_SYSENTER_CS, cs);

	err |= pv_vmwrite(HOST_CR0, read_cr0());
	err |= pv_vmwrite(HOST_CS_SELECTOR, __KERNEL_CS);
	err |= pv_vmwrite(HOST_SS_SELECTOR, __KERNEL_DS);
	err |= pv_vmwrite(HOST_DS_SELECTOR, __KERNEL_DS);
	err |= pv_vmwrite(HOST_ES_SELECTOR, __KERNEL_DS);
	err |= pv_vmwrite(HOST_FS_SELECTOR, 0);
	err |= pv_vmwrite(HOST_GS_SELECTOR, 0);
	err |= pv_vmwrite(HOST_TR_SELECTOR, GDT_ENTRY_TSS * 8);
	err |= pv_vmwrite(HOST_IA32_SYSENTER_CS, cs);
	err |= pv_vmwrite(HOST_IA32_EFER, efer);
	err |= pv_vmwrite(HOST_RIP, (unsigned long)pv_vmexit);
	return err ? -EIO : 0;
}

/*
 * Host fields that differ per CPU (GDT, TSS, per-CPU GS base, SYSENTER
 * stack). Preemption off, VMCS current on this CPU.
 */
int pv_vmcs_host_percpu(void)
{
	struct desc_ptr gdt, idt;
	u64 gsbase, esp, eip;
	int err = 0;

	native_store_gdt(&gdt);
	store_idt(&idt);
	pv_rdmsr(MSR_GS_BASE, gsbase);
	pv_rdmsr(MSR_IA32_SYSENTER_ESP, esp);
	pv_rdmsr(MSR_IA32_SYSENTER_EIP, eip);

	err |= pv_vmwrite(HOST_GS_BASE, gsbase);
	err |= pv_vmwrite(HOST_TR_BASE,
			  (unsigned long)&get_cpu_entry_area(smp_processor_id())->tss.x86_tss);
	err |= pv_vmwrite(HOST_GDTR_BASE, gdt.address);
	err |= pv_vmwrite(HOST_IDTR_BASE, idt.address);
	err |= pv_vmwrite(HOST_IA32_SYSENTER_ESP, esp);
	err |= pv_vmwrite(HOST_IA32_SYSENTER_EIP, eip);
	return err ? -EIO : 0;
}

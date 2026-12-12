// SPDX-License-Identifier: GPL-2.0
/*
 * M2: run a tiny built-in guest on the calling thread and come back.
 *
 * Everything (VMCS, EPT, guest pages) is created for one ioctl and freed
 * afterwards. The run stays on one CPU with preemption disabled; interrupts
 * are enabled between VM exits so the host keeps servicing them. The
 * process's own memory is not mapped into the guest yet (that is M4).
 *
 * Guest-physical layout (8 pages, mapped 1:1 by guest paging, RWX in EPT):
 *   0x0000 PML4  0x1000 PDPT  0x2000 PD  0x3000 PT
 *   0x4000 code  0x5000 stack 0x6000 GDT/TSS scratch  0x7000 spare
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/preempt.h>
#include <linux/sched/signal.h>
#include <linux/smp.h>
#include <linux/timekeeping.h>
#include <asm/debugreg.h>
#include <asm/desc.h>
#include <asm/msr.h>
#include <asm/msr-index.h>
#include <asm/processor-flags.h>
#include <asm/segment.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>
#include <asm/vmx.h>

#include "pv.h"
#include "pv_regs.h"

static_assert(offsetof(struct pv_regs, rax) == PV_REG_RAX);
static_assert(offsetof(struct pv_regs, rbx) == PV_REG_RBX);
static_assert(offsetof(struct pv_regs, rdi) == PV_REG_RDI);
static_assert(offsetof(struct pv_regs, r15) == PV_REG_R15);

enum { G_PML4, G_PDPT, G_PD, G_PT, G_CODE, G_STACK, G_SCRATCH, G_SPARE, G_NR };
#define GPA(i)		((u64)(i) << PAGE_SHIFT)

#define PV_HC_PING	1
#define PV_HC_DONE	2
#define PV_TEST_VPID	1
#define PV_MAX_COUNT	10000000ULL

#define EPT_RWX		0x7ULL
#define EPT_MT_WB	(6ULL << 3)	/* leaf memory type: write-back */
#define EPTP_WB_4LVL	(6ULL | (3ULL << 3))

/* Guest: loop { rbx++; vmcall(PING) } rcx times, then vmcall(DONE). */
static const u8 pv_guest_code[] = {
	0x48, 0xff, 0xc3,		/* 0x00: inc  %rbx              */
	0xb8, 0x01, 0x00, 0x00, 0x00,	/* 0x03: mov  $PV_HC_PING, %eax */
	0x0f, 0x01, 0xc1,		/* 0x08: vmcall                 */
	0x48, 0xff, 0xc9,		/* 0x0b: dec  %rcx              */
	0x75, 0xf0,			/* 0x0e: jnz  0x00              */
	0xb8, 0x02, 0x00, 0x00, 0x00,	/* 0x10: mov  $PV_HC_DONE, %eax */
	0x0f, 0x01, 0xc1,		/* 0x15: vmcall                 */
	0xf4,				/* 0x18: hlt                    */
	0xeb, 0xfd,			/* 0x19: jmp  0x18              */
};

struct pv_vm {
	struct page *guest[G_NR];
	struct page *ept[4];		/* PML4, PDPT, PD, PT */
	struct page *vmcs;
	struct page *msr_bitmap;
	u64 eptp;
};

/* ---- VMX instruction helpers ------------------------------------------ */

static __always_inline int pv_vmwrite(unsigned long field, unsigned long val)
{
	asm goto("vmwrite %[val], %[field]\n\t"
		 "jbe %l[fail]"
		 : : [field] "r" (field), [val] "rm" (val) : "cc" : fail);
	return 0;
fail:
	return -EIO;
}

static __always_inline unsigned long pv_vmread(unsigned long field)
{
	unsigned long val;

	asm volatile("vmread %[field], %[val]"
		     : [val] "=rm" (val) : [field] "r" (field) : "cc");
	return val;
}

static int pv_vmclear(u64 pa)
{
	asm goto("vmclear %[pa]\n\t"
		 "jbe %l[fail]"
		 : : [pa] "m" (pa) : "cc", "memory" : fail);
	return 0;
fail:
	return -EIO;
}

static int pv_vmptrld(u64 pa)
{
	asm goto("vmptrld %[pa]\n\t"
		 "jbe %l[fail]"
		 : : [pa] "m" (pa) : "cc", "memory" : fail);
	return 0;
fail:
	return -EIO;
}

static void pv_invept_single(u64 eptp)
{
	struct { u64 eptp, reserved; } desc = { eptp, 0 };

	asm volatile("invept %0, %1"
		     : : "m" (desc), "r" ((u64)VMX_EPT_EXTENT_CONTEXT) : "cc", "memory");
}

static void pv_invvpid_single(u16 vpid)
{
	struct { u64 vpid : 16; u64 reserved : 48; u64 gva; } desc = { vpid, 0, 0 };

	asm volatile("invvpid %0, %1"
		     : : "m" (desc), "r" ((u64)VMX_VPID_EXTENT_SINGLE_CONTEXT) : "cc", "memory");
}

/* ---- guest memory ------------------------------------------------------ */

static void pv_vm_free(struct pv_vm *vm)
{
	int i;

	for (i = 0; i < G_NR; i++)
		if (vm->guest[i])
			__free_page(vm->guest[i]);
	for (i = 0; i < ARRAY_SIZE(vm->ept); i++)
		if (vm->ept[i])
			__free_page(vm->ept[i]);
	if (vm->vmcs)
		__free_page(vm->vmcs);
	if (vm->msr_bitmap)
		__free_page(vm->msr_bitmap);
}

static int pv_vm_alloc(struct pv_vm *vm)
{
	int i;

	for (i = 0; i < G_NR; i++)
		if (!(vm->guest[i] = alloc_page(GFP_KERNEL | __GFP_ZERO)))
			return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(vm->ept); i++)
		if (!(vm->ept[i] = alloc_page(GFP_KERNEL | __GFP_ZERO)))
			return -ENOMEM;
	if (!(vm->vmcs = alloc_page(GFP_KERNEL | __GFP_ZERO)))
		return -ENOMEM;
	if (!(vm->msr_bitmap = alloc_page(GFP_KERNEL | __GFP_ZERO)))
		return -ENOMEM;
	return 0;
}

static void pv_vm_build(struct pv_vm *vm)
{
	u64 *pml4 = page_address(vm->guest[G_PML4]);
	u64 *pdpt = page_address(vm->guest[G_PDPT]);
	u64 *pd = page_address(vm->guest[G_PD]);
	u64 *pt = page_address(vm->guest[G_PT]);
	u64 *e_pml4 = page_address(vm->ept[0]);
	u64 *e_pdpt = page_address(vm->ept[1]);
	u64 *e_pd = page_address(vm->ept[2]);
	u64 *e_pt = page_address(vm->ept[3]);
	int i;

	/* Guest paging: VA 0..32K -> GPA 0..32K, present + writable. */
	pml4[0] = GPA(G_PDPT) | 0x3;
	pdpt[0] = GPA(G_PD) | 0x3;
	pd[0] = GPA(G_PT) | 0x3;
	for (i = 0; i < G_NR; i++)
		pt[i] = GPA(i) | 0x3;

	memcpy(page_address(vm->guest[G_CODE]), pv_guest_code, sizeof(pv_guest_code));

	/* EPT: GPA 0..32K -> the guest pages, RWX, write-back. */
	e_pml4[0] = page_to_phys(vm->ept[1]) | EPT_RWX;
	e_pdpt[0] = page_to_phys(vm->ept[2]) | EPT_RWX;
	e_pd[0] = page_to_phys(vm->ept[3]) | EPT_RWX;
	for (i = 0; i < G_NR; i++)
		e_pt[i] = page_to_phys(vm->guest[i]) | EPT_RWX | EPT_MT_WB;
	vm->eptp = page_to_phys(vm->ept[0]) | EPTP_WB_4LVL;

	/* Every RDMSR/WRMSR exits. */
	memset(page_address(vm->msr_bitmap), 0xff, PAGE_SIZE);

	*(u32 *)page_address(vm->vmcs) = pv_vmx_revision();
}

/* ---- VMCS setup -------------------------------------------------------- */

static int pv_adjust_ctl(u32 msr, u32 want, u32 required, u32 *out)
{
	u64 v;
	u32 ctl;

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

static unsigned long pv_tss_base(const struct desc_ptr *gdt, u16 tr)
{
	const struct ldttss_desc *d = (void *)(gdt->address + (tr & ~7));

	return d->base0 | ((unsigned long)d->base1 << 16) |
	       ((unsigned long)d->base2 << 24) | ((unsigned long)d->base3 << 32);
}

static int pv_setup_controls(struct pv_vm *vm)
{
	u64 basic;
	bool true_ctls;
	u32 pin, cpu, sec, exit, entry;
	int err = 0;

	pv_rdmsr(MSR_IA32_VMX_BASIC, basic);
	true_ctls = basic & (1ULL << 55);

	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_PINBASED_CTLS : MSR_IA32_VMX_PINBASED_CTLS,
			     PIN_BASED_EXT_INTR_MASK | PIN_BASED_NMI_EXITING,
			     PIN_BASED_EXT_INTR_MASK | PIN_BASED_NMI_EXITING, &pin);
	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS,
			     CPU_BASED_HLT_EXITING | CPU_BASED_UNCOND_IO_EXITING |
			     CPU_BASED_USE_MSR_BITMAPS | CPU_BASED_MWAIT_EXITING |
			     CPU_BASED_MONITOR_EXITING | CPU_BASED_ACTIVATE_SECONDARY_CONTROLS,
			     CPU_BASED_HLT_EXITING | CPU_BASED_UNCOND_IO_EXITING |
			     CPU_BASED_USE_MSR_BITMAPS | CPU_BASED_ACTIVATE_SECONDARY_CONTROLS, &cpu);
	err |= pv_adjust_ctl(MSR_IA32_VMX_PROCBASED_CTLS2,
			     SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID,
			     SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID, &sec);
	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_EXIT_CTLS : MSR_IA32_VMX_EXIT_CTLS,
			     VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_EFER | VM_EXIT_SAVE_IA32_EFER,
			     VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_EFER, &exit);
	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_ENTRY_CTLS : MSR_IA32_VMX_ENTRY_CTLS,
			     VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_EFER,
			     VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_EFER, &entry);
	if (err)
		return -EOPNOTSUPP;

	err |= pv_vmwrite(PIN_BASED_VM_EXEC_CONTROL, pin);
	err |= pv_vmwrite(CPU_BASED_VM_EXEC_CONTROL, cpu);
	err |= pv_vmwrite(SECONDARY_VM_EXEC_CONTROL, sec);
	err |= pv_vmwrite(VM_EXIT_CONTROLS, exit);
	err |= pv_vmwrite(VM_ENTRY_CONTROLS, entry);

	err |= pv_vmwrite(EXCEPTION_BITMAP, 0xffffffff);	/* every guest exception exits */
	err |= pv_vmwrite(PAGE_FAULT_ERROR_CODE_MASK, 0);
	err |= pv_vmwrite(PAGE_FAULT_ERROR_CODE_MATCH, 0);
	err |= pv_vmwrite(CR3_TARGET_COUNT, 0);
	err |= pv_vmwrite(VM_EXIT_MSR_STORE_COUNT, 0);
	err |= pv_vmwrite(VM_EXIT_MSR_LOAD_COUNT, 0);
	err |= pv_vmwrite(VM_ENTRY_MSR_LOAD_COUNT, 0);
	err |= pv_vmwrite(VM_ENTRY_INTR_INFO_FIELD, 0);
	err |= pv_vmwrite(VM_ENTRY_EXCEPTION_ERROR_CODE, 0);
	err |= pv_vmwrite(VM_ENTRY_INSTRUCTION_LEN, 0);
	err |= pv_vmwrite(TSC_OFFSET, 0);
	err |= pv_vmwrite(VIRTUAL_PROCESSOR_ID, PV_TEST_VPID);
	err |= pv_vmwrite(EPT_POINTER, vm->eptp);
	err |= pv_vmwrite(MSR_BITMAP, page_to_phys(vm->msr_bitmap));
	err |= pv_vmwrite(VMCS_LINK_POINTER, ~0ULL);
	return err ? -EIO : 0;
}

static int pv_setup_host(void)
{
	struct desc_ptr gdt, idt;
	u64 efer, fsbase, gsbase, cs, esp, eip;
	u16 tr = native_store_tr();
	int err = 0;

	native_store_gdt(&gdt);
	store_idt(&idt);
	pv_rdmsr(MSR_EFER, efer);
	pv_rdmsr(MSR_FS_BASE, fsbase);
	pv_rdmsr(MSR_GS_BASE, gsbase);
	pv_rdmsr(MSR_IA32_SYSENTER_CS, cs);
	pv_rdmsr(MSR_IA32_SYSENTER_ESP, esp);
	pv_rdmsr(MSR_IA32_SYSENTER_EIP, eip);

	err |= pv_vmwrite(HOST_CR0, read_cr0());
	err |= pv_vmwrite(HOST_CR3, __read_cr3());
	err |= pv_vmwrite(HOST_CR4, cr4_read_shadow());
	err |= pv_vmwrite(HOST_CS_SELECTOR, __KERNEL_CS);
	err |= pv_vmwrite(HOST_SS_SELECTOR, __KERNEL_DS);
	err |= pv_vmwrite(HOST_DS_SELECTOR, __KERNEL_DS);
	err |= pv_vmwrite(HOST_ES_SELECTOR, __KERNEL_DS);
	err |= pv_vmwrite(HOST_FS_SELECTOR, 0);
	err |= pv_vmwrite(HOST_GS_SELECTOR, 0);
	err |= pv_vmwrite(HOST_TR_SELECTOR, tr);
	err |= pv_vmwrite(HOST_FS_BASE, fsbase);
	err |= pv_vmwrite(HOST_GS_BASE, gsbase);
	err |= pv_vmwrite(HOST_TR_BASE, pv_tss_base(&gdt, tr));
	err |= pv_vmwrite(HOST_GDTR_BASE, gdt.address);
	err |= pv_vmwrite(HOST_IDTR_BASE, idt.address);
	err |= pv_vmwrite(HOST_IA32_SYSENTER_CS, cs);
	err |= pv_vmwrite(HOST_IA32_SYSENTER_ESP, esp);
	err |= pv_vmwrite(HOST_IA32_SYSENTER_EIP, eip);
	err |= pv_vmwrite(HOST_IA32_EFER, efer);
	err |= pv_vmwrite(HOST_RIP, (unsigned long)pv_vmexit);
	return err ? -EIO : 0;
}

static int pv_setup_guest(void)
{
	unsigned long cr0, cr4;
	int err = 0;

	cr0 = pv_fixed_bits(X86_CR0_PE | X86_CR0_ET | X86_CR0_NE | X86_CR0_PG,
			    MSR_IA32_VMX_CR0_FIXED0, MSR_IA32_VMX_CR0_FIXED1);
	cr4 = pv_fixed_bits(X86_CR4_PAE | X86_CR4_VMXE,
			    MSR_IA32_VMX_CR4_FIXED0, MSR_IA32_VMX_CR4_FIXED1);

	err |= pv_vmwrite(GUEST_CR0, cr0);
	err |= pv_vmwrite(GUEST_CR3, GPA(G_PML4));
	err |= pv_vmwrite(GUEST_CR4, cr4);
	/* The guest may not change CR0/CR4; reads return these values. */
	err |= pv_vmwrite(CR0_GUEST_HOST_MASK, ~0UL);
	err |= pv_vmwrite(CR4_GUEST_HOST_MASK, ~0UL);
	err |= pv_vmwrite(CR0_READ_SHADOW, cr0);
	err |= pv_vmwrite(CR4_READ_SHADOW, cr4 & ~X86_CR4_VMXE);

	/* 64-bit code segment, flat data segments, busy 64-bit TSS. */
	err |= pv_vmwrite(GUEST_CS_SELECTOR, 0x08);
	err |= pv_vmwrite(GUEST_CS_BASE, 0);
	err |= pv_vmwrite(GUEST_CS_LIMIT, 0xffffffff);
	err |= pv_vmwrite(GUEST_CS_AR_BYTES, 0xa09b);
#define PV_DATA_SEG(seg)						\
	do {								\
		err |= pv_vmwrite(GUEST_##seg##_SELECTOR, 0x10);	\
		err |= pv_vmwrite(GUEST_##seg##_BASE, 0);		\
		err |= pv_vmwrite(GUEST_##seg##_LIMIT, 0xffffffff);	\
		err |= pv_vmwrite(GUEST_##seg##_AR_BYTES, 0xc093);	\
	} while (0)
	PV_DATA_SEG(SS);
	PV_DATA_SEG(DS);
	PV_DATA_SEG(ES);
	PV_DATA_SEG(FS);
	PV_DATA_SEG(GS);
#undef PV_DATA_SEG
	err |= pv_vmwrite(GUEST_LDTR_SELECTOR, 0);
	err |= pv_vmwrite(GUEST_LDTR_BASE, 0);
	err |= pv_vmwrite(GUEST_LDTR_LIMIT, 0);
	err |= pv_vmwrite(GUEST_LDTR_AR_BYTES, 0x10000);	/* unusable */
	err |= pv_vmwrite(GUEST_TR_SELECTOR, 0x18);
	err |= pv_vmwrite(GUEST_TR_BASE, GPA(G_SCRATCH) + 0x100);
	err |= pv_vmwrite(GUEST_TR_LIMIT, 0x67);
	err |= pv_vmwrite(GUEST_TR_AR_BYTES, 0x008b);
	err |= pv_vmwrite(GUEST_GDTR_BASE, GPA(G_SCRATCH));
	err |= pv_vmwrite(GUEST_GDTR_LIMIT, 0x1f);
	err |= pv_vmwrite(GUEST_IDTR_BASE, 0);
	err |= pv_vmwrite(GUEST_IDTR_LIMIT, 0);

	err |= pv_vmwrite(GUEST_RIP, GPA(G_CODE));
	err |= pv_vmwrite(GUEST_RSP, GPA(G_STACK) + PAGE_SIZE);
	err |= pv_vmwrite(GUEST_RFLAGS, X86_EFLAGS_FIXED);
	err |= pv_vmwrite(GUEST_DR7, 0x400);
	err |= pv_vmwrite(GUEST_IA32_DEBUGCTL, 0);
	err |= pv_vmwrite(GUEST_IA32_EFER, EFER_LME | EFER_LMA);
	err |= pv_vmwrite(GUEST_SYSENTER_CS, 0);
	err |= pv_vmwrite(GUEST_SYSENTER_ESP, 0);
	err |= pv_vmwrite(GUEST_SYSENTER_EIP, 0);
	err |= pv_vmwrite(GUEST_ACTIVITY_STATE, 0);
	err |= pv_vmwrite(GUEST_INTERRUPTIBILITY_INFO, 0);
	err |= pv_vmwrite(GUEST_PENDING_DBG_EXCEPTIONS, 0);
	return err ? -EIO : 0;
}

/* ---- run loop ---------------------------------------------------------- */

static void pv_record_exit(struct pv_test_run *r, u32 reason)
{
	r->exit_reason = reason;
	r->exit_qual = pv_vmread(EXIT_QUALIFICATION);
	r->guest_rip = pv_vmread(GUEST_RIP);
}

static void pv_run(struct pv_test_run *r)
{
	struct pv_regs regs = { .rcx = r->count };
	unsigned long host_cr3 = __read_cr3(), host_cr4 = cr4_read_shadow(), v;
	u64 limit = r->count * 4 + 100000, t0;
	unsigned int launched = 0;
	u32 reason;

	r->result = -EINPROGRESS;
	t0 = ktime_get_ns();
	for (;;) {
		local_irq_disable();
		/* The host CR3 (PCID) and CR4 can change between entries. */
		v = __read_cr3();
		if (v != host_cr3) {
			pv_vmwrite(HOST_CR3, v);
			host_cr3 = v;
		}
		v = cr4_read_shadow();
		if (v != host_cr4) {
			pv_vmwrite(HOST_CR4, v);
			host_cr4 = v;
		}

		if (pv_vmenter(&regs, launched)) {
			r->insn_error = pv_vmread(VM_INSTRUCTION_ERROR);
			local_irq_enable();
			r->result = -EIO;
			break;
		}
		launched = 1;
		r->exits++;
		reason = pv_vmread(VM_EXIT_REASON);

		/* An NMI that hit the guest must be handled right away, IRQs off. */
		if ((reason & 0xffff) == EXIT_REASON_EXCEPTION_NMI &&
		    (pv_vmread(VM_EXIT_INTR_INFO) & (INTR_INFO_VALID_MASK | INTR_INFO_INTR_TYPE_MASK)) ==
		    (INTR_INFO_VALID_MASK | INTR_TYPE_NMI_INTR)) {
			pv_do_nmi_irqoff();
			local_irq_enable();
			r->nmi_exits++;
			continue;
		}
		/* A pending external interrupt is delivered here (no ack on exit). */
		local_irq_enable();

		if (reason & VMX_EXIT_REASONS_FAILED_VMENTRY) {
			pv_record_exit(r, reason);
			r->result = -ENOEXEC;
			break;
		}

		switch (reason & 0xffff) {
		case EXIT_REASON_EXTERNAL_INTERRUPT:
			r->ext_intr_exits++;
			break;
		case EXIT_REASON_VMCALL:
			pv_vmwrite(GUEST_RIP, pv_vmread(GUEST_RIP) + pv_vmread(VM_EXIT_INSTRUCTION_LEN));
			if (regs.rax == PV_HC_PING) {
				r->pings++;
				break;
			}
			if (regs.rax == PV_HC_DONE) {
				r->result = 0;
				goto out;
			}
			pv_record_exit(r, reason);
			r->result = -EINVAL;
			goto out;
		default:
			pv_record_exit(r, reason);
			r->result = -EFAULT;
			goto out;
		}

		if (r->exits > limit) {
			pv_record_exit(r, reason);
			r->result = -E2BIG;
			break;
		}
		if (signal_pending(current)) {
			r->result = -EINTR;
			break;
		}
	}
out:
	r->elapsed_ns = ktime_get_ns() - t0;
	r->guest_rbx = regs.rbx;
}

static void pv_load_ldt(u16 sel)
{
	asm volatile("lldt %0" : : "rm" (sel));
}

static u16 pv_store_ldt(void)
{
	u16 sel;

	asm volatile("sldt %0" : "=rm" (sel));
	return sel;
}

long pv_test_run(struct pv_test_run *r)
{
	struct pv_vm vm = {};
	struct desc_ptr gdt, idt;
	u64 debugctl;
	u16 ds, es, fs, gs, ldt;
	int cpu, ret;
	u64 count = r->count;

	if (count < 1 || count > PV_MAX_COUNT)
		return -EINVAL;
	memset(r, 0, sizeof(*r));
	r->count = count;

	ret = pv_vm_alloc(&vm);
	if (ret)
		goto free;
	pv_vm_build(&vm);

	ret = pv_vmx_get();
	if (ret)
		goto free;

	preempt_disable();
	cpu = smp_processor_id();

	savesegment(ds, ds);
	savesegment(es, es);
	savesegment(fs, fs);
	savesegment(gs, gs);
	if (fs || gs) {
		/* Host FS/GS are restored with selector 0 (64-bit tasks use bases). */
		ret = -EOPNOTSUPP;
		goto unlock;
	}
	ldt = pv_store_ldt();
	native_store_gdt(&gdt);
	store_idt(&idt);
	debugctl = get_debugctlmsr();

	ret = pv_vmclear(page_to_phys(vm.vmcs));
	if (!ret)
		ret = pv_vmptrld(page_to_phys(vm.vmcs));
	if (ret) {
		pr_err(PV_NAME ": cpu%d: VMCLEAR/VMPTRLD failed\n", cpu);
		goto unlock;
	}
	pv_invept_single(vm.eptp);
	pv_invvpid_single(PV_TEST_VPID);

	ret = pv_setup_controls(&vm);
	if (!ret)
		ret = pv_setup_host();
	if (!ret)
		ret = pv_setup_guest();
	if (ret) {
		pr_err(PV_NAME ": cpu%d: VMCS setup failed: %d\n", cpu, ret);
	} else {
		pr_info(PV_NAME ": cpu%d: test run start, count=%llu\n", cpu, r->count);
		pv_run(r);
	}

	/* Leave nothing cached for a later VMCS/EPTP that reuses these pages. */
	pv_vmclear(page_to_phys(vm.vmcs));
	pv_invept_single(vm.eptp);
	pv_invvpid_single(PV_TEST_VPID);

	/* VM exit reset these: GDTR/IDTR limits, LDTR, DS/ES, DEBUGCTL, TSS limit. */
	native_load_gdt(&gdt);
	native_load_idt(&idt);
	if (ldt)
		pv_load_ldt(ldt);
	loadsegment(ds, ds);
	loadsegment(es, es);
	if (debugctl)
		update_debugctlmsr(debugctl);
	invalidate_tss_limit();

	if (!ret)
		pr_info(PV_NAME ": cpu%d: test run end: result=%d pings=%llu rbx=%llu exits=%llu "
			"intr=%llu nmi=%llu reason=0x%x qual=0x%llx rip=0x%llx insn_err=%u %lluns\n",
			cpu, r->result, r->pings, r->guest_rbx, r->exits, r->ext_intr_exits,
			r->nmi_exits, r->exit_reason, r->exit_qual, r->guest_rip, r->insn_error,
			r->elapsed_ns);
unlock:
	preempt_enable();
	pv_vmx_put();
free:
	pv_vm_free(&vm);
	return ret;
}

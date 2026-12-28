// SPDX-License-Identifier: GPL-2.0
/*
 * M2: run a tiny built-in guest on the calling thread and come back
 * (PV_IOC_TEST_RUN, kept as a smoke test of VM entry/exit).
 *
 * Everything (VMCS, EPT, guest pages) is created for one ioctl and freed
 * afterwards. The run stays on one CPU with preemption disabled; interrupts
 * are enabled between VM exits so the host keeps servicing them. The
 * process's own memory is not mapped into the guest yet (that is M4).
 *
 * Guest-physical layout (7 pages, mapped 1:1 by guest paging, RWX in EPT):
 *   0x0000 PML4  0x1000 PDPT  0x2000 PD  0x3000 PT
 *   0x4000 code  0x5000 stack 0x6000 GDT/TSS scratch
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
#include "pv_ept.h"
#include "pv_regs.h"
#include "pv_vmx_ops.h"

enum { G_PML4, G_PDPT, G_PD, G_PT, G_CODE, G_STACK, G_SCRATCH, G_NR };
#define GPA(i)		((u64)(i) << PAGE_SHIFT)

#define PV_HC_PING	1
#define PV_HC_DONE	2
#define PV_TEST_VPID	1
#define PV_MAX_COUNT	10000000ULL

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

struct pv_test_guest {
	struct page *mem[G_NR];
	struct pv_ept ept;
	struct page *vmcs;
};

/* ---- guest memory ------------------------------------------------------ */

static void pv_guest_free(struct pv_test_guest *g)
{
	int i;

	pv_ept_destroy(&g->ept);
	for (i = 0; i < G_NR; i++)
		if (g->mem[i])
			__free_page(g->mem[i]);
	if (g->vmcs)
		__free_page(g->vmcs);
}

/* On an error, too, pv_guest_free() has to follow. */
static int pv_guest_build(struct pv_test_guest *g)
{
	u64 *pt, *slot;
	int i, ret;

	g->vmcs = pv_vmcs_alloc();
	if (!g->vmcs)
		return -ENOMEM;
	ret = pv_ept_init(&g->ept);
	if (ret)
		return ret;
	/* EPT: GPA 0..28K -> the guest pages, RWX, write-back. */
	for (i = 0; i < G_NR; i++) {
		g->mem[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!g->mem[i])
			return -ENOMEM;
		slot = pv_ept_prepare(&g->ept, GPA(i));
		if (IS_ERR(slot))
			return PTR_ERR(slot);
		pv_ept_install(&g->ept, slot, page_to_phys(g->mem[i]) | PV_EPT_RWX | PV_EPT_MT_WB);
	}

	/* Guest paging: VA 0..28K -> GPA 0..28K, present + writable. */
	*(u64 *)page_address(g->mem[G_PML4]) = GPA(G_PDPT) | 0x3;
	*(u64 *)page_address(g->mem[G_PDPT]) = GPA(G_PD) | 0x3;
	*(u64 *)page_address(g->mem[G_PD]) = GPA(G_PT) | 0x3;
	pt = page_address(g->mem[G_PT]);
	for (i = 0; i < G_NR; i++)
		pt[i] = GPA(i) | 0x3;

	memcpy(page_address(g->mem[G_CODE]), pv_guest_code, sizeof(pv_guest_code));
	return 0;
}

/* ---- VMCS setup -------------------------------------------------------- */

static int pv_setup_controls(void)
{
	u32 pin, cpu, sec, exit, entry;
	int err = 0;

	err |= pv_adjust_ctl(MSR_IA32_VMX_PINBASED_CTLS,
			     PIN_BASED_EXT_INTR_MASK | PIN_BASED_NMI_EXITING,
			     PIN_BASED_EXT_INTR_MASK | PIN_BASED_NMI_EXITING, &pin);
	err |= pv_adjust_ctl(MSR_IA32_VMX_PROCBASED_CTLS,
			     CPU_BASED_HLT_EXITING | CPU_BASED_UNCOND_IO_EXITING |
			     CPU_BASED_USE_MSR_BITMAPS | CPU_BASED_MWAIT_EXITING |
			     CPU_BASED_MONITOR_EXITING | CPU_BASED_ACTIVATE_SECONDARY_CONTROLS,
			     CPU_BASED_HLT_EXITING | CPU_BASED_UNCOND_IO_EXITING |
			     CPU_BASED_USE_MSR_BITMAPS | CPU_BASED_ACTIVATE_SECONDARY_CONTROLS, &cpu);
	err |= pv_adjust_ctl(MSR_IA32_VMX_PROCBASED_CTLS2,
			     SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID,
			     SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID, &sec);
	err |= pv_adjust_ctl(MSR_IA32_VMX_EXIT_CTLS,
			     VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_EFER | VM_EXIT_SAVE_IA32_EFER,
			     VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_EFER, &exit);
	err |= pv_adjust_ctl(MSR_IA32_VMX_ENTRY_CTLS,
			     VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_EFER,
			     VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_EFER, &entry);
	if (err)
		return -EOPNOTSUPP;

	err |= pv_vmwrite(PIN_BASED_VM_EXEC_CONTROL, pin);
	err |= pv_vmwrite(CPU_BASED_VM_EXEC_CONTROL, cpu);
	err |= pv_vmwrite(SECONDARY_VM_EXEC_CONTROL, sec);
	err |= pv_vmwrite(VM_EXIT_CONTROLS, exit);
	err |= pv_vmwrite(VM_ENTRY_CONTROLS, entry);
	return err ? -EIO : 0;
}

static int pv_setup_guest(struct pv_test_guest *g)
{
	int err = 0;

	err |= pv_vmcs_guest_const(X86_CR0_PE | X86_CR0_ET | X86_CR0_NE | X86_CR0_PG,
				   X86_CR4_PAE | X86_CR4_VMXE, PV_TEST_VPID, g->ept.eptp);
	err |= pv_vmwrite(GUEST_CR3, GPA(G_PML4));

	/* 64-bit code segment, flat data segments, 64-bit TSS. */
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
	err |= pv_vmwrite(GUEST_TR_BASE, GPA(G_SCRATCH) + 0x100);
	err |= pv_vmwrite(GUEST_TR_LIMIT, 0x67);
	err |= pv_vmwrite(GUEST_GDTR_BASE, GPA(G_SCRATCH));
	err |= pv_vmwrite(GUEST_GDTR_LIMIT, 0x1f);

	err |= pv_vmwrite(GUEST_RIP, GPA(G_CODE));
	err |= pv_vmwrite(GUEST_RSP, GPA(G_STACK) + PAGE_SIZE);
	err |= pv_vmwrite(GUEST_RFLAGS, X86_EFLAGS_FIXED);
	err |= pv_vmwrite(GUEST_IA32_EFER, EFER_LME | EFER_LMA);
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
		if (pv_exit_is_nmi(reason, pv_vmread(VM_EXIT_INTR_INFO))) {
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

long pv_test_run(struct pv_test_run *r)
{
	struct pv_test_guest g = {};
	struct desc_ptr gdt, idt;
	u64 debugctl;
	u16 ds, es, fs, gs, ldt;
	int cpu, ret;
	u64 count = r->count;
	struct pv_loaded_vmcs lv = { .node = LIST_HEAD_INIT(lv.node), .cpu = -1 };
	bool moved;

	if (count < 1 || count > PV_MAX_COUNT)
		return -EINVAL;
	memset(r, 0, sizeof(*r));
	r->count = count;

	ret = pv_guest_build(&g);
	if (ret)
		goto free;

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

	lv.pa = page_to_phys(g.vmcs);
	local_irq_disable();
	ret = pv_vmclear(lv.pa) ?: pv_vmcs_activate(&lv, &moved);
	local_irq_enable();
	if (ret) {
		pr_err(PV_NAME ": cpu%d: cannot activate the VMCS: %d\n", cpu, ret);
		goto unlock;
	}
	pv_invept(VMX_EPT_EXTENT_CONTEXT, g.ept.eptp);
	pv_invvpid(VMX_VPID_EXTENT_SINGLE_CONTEXT, PV_TEST_VPID);

	ret = pv_setup_controls();
	if (!ret)
		ret = pv_vmcs_host_const();
	if (!ret)
		ret = pv_vmcs_host_percpu();
	if (!ret) {
		u64 fsbase;

		pv_rdmsr(MSR_FS_BASE, fsbase);
		ret = pv_vmwrite(HOST_FS_BASE, fsbase) ?: pv_vmwrite(HOST_CR3, __read_cr3()) ?:
		      pv_vmwrite(HOST_CR4, cr4_read_shadow());
	}
	if (!ret)
		ret = pv_setup_guest(&g);
	if (ret) {
		pr_err(PV_NAME ": cpu%d: VMCS setup failed: %d\n", cpu, ret);
	} else {
		pr_info(PV_NAME ": cpu%d: test run start, count=%llu\n", cpu, r->count);
		pv_run(r);
	}

	/* Leave nothing cached for a later VMCS/EPTP that reuses these pages. */
	pv_invept(VMX_EPT_EXTENT_CONTEXT, g.ept.eptp);
	pv_invvpid(VMX_VPID_EXTENT_SINGLE_CONTEXT, PV_TEST_VPID);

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
	pv_vmcs_release(&lv);
	pv_vmx_put();
free:
	pv_guest_free(&g);
	return ret;
}

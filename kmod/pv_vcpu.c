// SPDX-License-Identifier: GPL-2.0
/*
 * M3/M4: run the calling process's own code in VMX non-root, ring 3.
 *
 * One vCPU per thread. The memory side (EPT, guest page tables) belongs to
 * the pv_vm shared by the process's vCPUs, see pv_vm.c.
 *
 * System calls: the guest runs with EFER.SCE=0, so SYSCALL raises #UD, which
 * exits. PV_IOC_RUN returns to user space, which performs the call and runs
 * the guest again. For whole programs (PV_IOC_START, PV_IOC_RESUME) the module
 * decides about the call and user space only executes it, see pv_relay.c.
 *
 * Privilege: the guest runs at CPL3 and nothing runs at guest CPL0 (there is
 * no GDT, IDT or TSS in its memory). Privileged instructions raise #GP as
 * they do natively; like every exception, that exits and is reported.
 *
 * CPU: the VMCS stays active on the CPU where it last ran; if the thread
 * moved, it is VMCLEARed there first (pv_vmcs_release()). FPU: the guest has
 * its own FPU state (fpu_swap_kvm_fpstate(), as KVM does).
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/anon_inodes.h>
#include <linux/cpumask.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/idr.h>
#include <linux/mm.h>
#include <linux/mutex.h>
#include <linux/preempt.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task_stack.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/cpufeature.h>
#include <asm/debugreg.h>
#include <asm/desc.h>
#include <asm/fpu/api.h>
#include <asm/msr.h>
#include <asm/page.h>
#include <asm/pkru.h>
#include <asm/processor.h>
#include <asm/processor-flags.h>
#include <asm/special_insns.h>
#include <asm/tlbflush.h>
#include <asm/traps.h>
#include <uapi/asm/kvm.h>	/* UD_VECTOR, PF_VECTOR */
#include <asm/vmx.h>

#include "pv_vcpu.h"
#include "pv_vmx_ops.h"

/* ---- vCPU ---------------------------------------------------------------- */

#define PV_GUEST_RFLAGS_USER (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | X86_EFLAGS_ZF | \
			      X86_EFLAGS_SF | X86_EFLAGS_TF | X86_EFLAGS_DF | X86_EFLAGS_OF | \
			      X86_EFLAGS_AC | X86_EFLAGS_ID)

struct pv_exit_info {
	u32 reason;
	u32 intr_info;
	u32 intr_err;
	u32 insn_len;
	u64 qual;
	u64 gpa;
};

static DEFINE_IDA(pv_vpid_ida);

/* ---- setup ----------------------------------------------------------------- */

/* Controls and guest state that never change. VMCS current, IRQs off. */
static int pv_vcpu_setup_vmcs(struct pv_vcpu *v)
{
	bool true_ctls = pv_vmx_true_ctls();
	u32 pin, cpu, sec, exit, entry;
	unsigned long cr0, cr4;
	int err = 0;

	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_PINBASED_CTLS : MSR_IA32_VMX_PINBASED_CTLS,
			     PIN_BASED_EXT_INTR_MASK | PIN_BASED_NMI_EXITING,
			     PIN_BASED_EXT_INTR_MASK | PIN_BASED_NMI_EXITING, &pin);
	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS,
			     CPU_BASED_HLT_EXITING | CPU_BASED_INVLPG_EXITING |
			     CPU_BASED_MWAIT_EXITING | CPU_BASED_RDPMC_EXITING |
			     CPU_BASED_CR3_LOAD_EXITING | CPU_BASED_CR8_LOAD_EXITING |
			     CPU_BASED_CR8_STORE_EXITING | CPU_BASED_MOV_DR_EXITING |
			     CPU_BASED_UNCOND_IO_EXITING | CPU_BASED_USE_MSR_BITMAPS |
			     CPU_BASED_MONITOR_EXITING | CPU_BASED_ACTIVATE_SECONDARY_CONTROLS,
			     CPU_BASED_HLT_EXITING | CPU_BASED_CR3_LOAD_EXITING |
			     CPU_BASED_CR8_LOAD_EXITING | CPU_BASED_CR8_STORE_EXITING |
			     CPU_BASED_UNCOND_IO_EXITING | CPU_BASED_USE_MSR_BITMAPS |
			     CPU_BASED_ACTIVATE_SECONDARY_CONTROLS, &cpu);
	err |= pv_adjust_ctl(MSR_IA32_VMX_PROCBASED_CTLS2,
			     SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID |
			     SECONDARY_EXEC_DESC | SECONDARY_EXEC_ENABLE_RDTSCP |
			     SECONDARY_EXEC_WBINVD_EXITING | SECONDARY_EXEC_ENCLS_EXITING,
			     SECONDARY_EXEC_ENABLE_EPT | SECONDARY_EXEC_ENABLE_VPID, &sec);
	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_EXIT_CTLS : MSR_IA32_VMX_EXIT_CTLS,
			     VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_EFER,
			     VM_EXIT_HOST_ADDR_SPACE_SIZE | VM_EXIT_LOAD_IA32_EFER, &exit);
	err |= pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_ENTRY_CTLS : MSR_IA32_VMX_ENTRY_CTLS,
			     VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_EFER,
			     VM_ENTRY_IA32E_MODE | VM_ENTRY_LOAD_IA32_EFER, &entry);
	if (err)
		return -EOPNOTSUPP;

	err |= pv_vmwrite(PIN_BASED_VM_EXEC_CONTROL, pin);
	err |= pv_vmwrite(CPU_BASED_VM_EXEC_CONTROL, cpu);
	v->cpu_ctl = cpu;
	if (!pv_adjust_ctl(true_ctls ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS,
			   CPU_BASED_MONITOR_TRAP_FLAG, 0, &cpu))
		v->has_mtf = cpu & CPU_BASED_MONITOR_TRAP_FLAG;
	err |= pv_vmwrite(SECONDARY_VM_EXEC_CONTROL, sec);
	err |= pv_vmwrite(VM_EXIT_CONTROLS, exit);
	err |= pv_vmwrite(VM_ENTRY_CONTROLS, entry);
	if (sec & SECONDARY_EXEC_ENCLS_EXITING)
		err |= pv_vmwrite(ENCLS_EXITING_BITMAP, ~0ULL);

	err |= pv_vmwrite(EXCEPTION_BITMAP, 0xffffffff);	/* every exception exits */
	err |= pv_vmwrite(PAGE_FAULT_ERROR_CODE_MASK, 0);
	err |= pv_vmwrite(PAGE_FAULT_ERROR_CODE_MATCH, 0);
	err |= pv_vmwrite(CR3_TARGET_COUNT, 0);
	err |= pv_vmwrite(VM_EXIT_MSR_STORE_COUNT, 0);
	err |= pv_vmwrite(VM_EXIT_MSR_LOAD_COUNT, 0);
	err |= pv_vmwrite(VM_ENTRY_MSR_LOAD_COUNT, 0);
	err |= pv_vmwrite(VM_ENTRY_INTR_INFO_FIELD, 0);
	err |= pv_vmwrite(TSC_OFFSET, 0);
	err |= pv_vmwrite(VIRTUAL_PROCESSOR_ID, v->vpid);
	err |= pv_vmwrite(EPT_POINTER, v->vm->ept.eptp);
	err |= pv_vmwrite(MSR_BITMAP, page_to_phys(v->msr_bitmap));
	err |= pv_vmwrite(VMCS_LINK_POINTER, ~0ULL);

	/* Guest control registers: like a user process, minus SYSCALL and PKE. */
	cr0 = pv_fixed_bits(X86_CR0_PE | X86_CR0_MP | X86_CR0_ET | X86_CR0_NE |
			    X86_CR0_WP | X86_CR0_PG,
			    MSR_IA32_VMX_CR0_FIXED0, MSR_IA32_VMX_CR0_FIXED1);
	cr4 = X86_CR4_PAE | X86_CR4_OSFXSR | X86_CR4_OSXMMEXCPT | X86_CR4_VMXE;
	if (boot_cpu_has(X86_FEATURE_OSXSAVE))
		cr4 |= X86_CR4_OSXSAVE;
	if (boot_cpu_has(X86_FEATURE_FSGSBASE))
		cr4 |= X86_CR4_FSGSBASE;
	cr4 = pv_fixed_bits(cr4, MSR_IA32_VMX_CR4_FIXED0, MSR_IA32_VMX_CR4_FIXED1);
	err |= pv_vmwrite(GUEST_CR0, cr0);
	err |= pv_vmwrite(GUEST_CR3, PV_GPA_INTERNAL);
	err |= pv_vmwrite(GUEST_CR4, cr4);
	err |= pv_vmwrite(CR0_GUEST_HOST_MASK, ~0UL);	/* any write exits */
	err |= pv_vmwrite(CR4_GUEST_HOST_MASK, ~0UL);
	err |= pv_vmwrite(CR0_READ_SHADOW, cr0);
	err |= pv_vmwrite(CR4_READ_SHADOW, cr4 & ~X86_CR4_VMXE);
	err |= pv_vmwrite(GUEST_IA32_EFER, EFER_LME | EFER_LMA | EFER_NX);	/* no SCE */

	err |= pv_vmwrite(GUEST_CS_SELECTOR, __USER_CS);
	err |= pv_vmwrite(GUEST_CS_BASE, 0);
	err |= pv_vmwrite(GUEST_CS_LIMIT, 0xffffffff);
	err |= pv_vmwrite(GUEST_CS_AR_BYTES, 0xa0fb);	/* 64-bit code, DPL 3 */
#define PV_DATA_SEG(seg)						\
	do {								\
		err |= pv_vmwrite(GUEST_##seg##_SELECTOR, __USER_DS);	\
		err |= pv_vmwrite(GUEST_##seg##_LIMIT, 0xffffffff);	\
		err |= pv_vmwrite(GUEST_##seg##_AR_BYTES, 0xc0f3);	\
	} while (0)
	PV_DATA_SEG(SS);
	PV_DATA_SEG(DS);
	PV_DATA_SEG(ES);
	PV_DATA_SEG(FS);
	PV_DATA_SEG(GS);
#undef PV_DATA_SEG
	err |= pv_vmwrite(GUEST_SS_BASE, 0);
	err |= pv_vmwrite(GUEST_DS_BASE, 0);
	err |= pv_vmwrite(GUEST_ES_BASE, 0);
	err |= pv_vmwrite(GUEST_LDTR_SELECTOR, 0);
	err |= pv_vmwrite(GUEST_LDTR_BASE, 0);
	err |= pv_vmwrite(GUEST_LDTR_LIMIT, 0);
	err |= pv_vmwrite(GUEST_LDTR_AR_BYTES, 0x10000);	/* unusable */
	/* No GDT/IDT/TSS in guest memory: every exception exits before delivery. */
	err |= pv_vmwrite(GUEST_TR_SELECTOR, 0x18);
	err |= pv_vmwrite(GUEST_TR_BASE, 0);
	/*
	 * Limit 0: port I/O at CPL3 looks up the I/O bitmap in the TSS, which
	 * would otherwise be read from the process's own memory at address 0.
	 */
	err |= pv_vmwrite(GUEST_TR_LIMIT, 0);
	err |= pv_vmwrite(GUEST_TR_AR_BYTES, 0x008b);
	err |= pv_vmwrite(GUEST_GDTR_BASE, 0);
	err |= pv_vmwrite(GUEST_GDTR_LIMIT, 0);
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

	err |= pv_vmcs_host_const();
	return err ? -EIO : 0;
}

/* ---- entry ----------------------------------------------------------------- */

static int pv_vcpu_sync_vmcs(struct pv_vcpu *v, int cpu, bool moved)
{
	unsigned long cr3 = __read_cr3(), cr4 = cr4_read_shadow();
	int err = 0;

	if (moved || v->host_cpu != cpu) {
		err |= pv_vmcs_host_percpu();
		if (v->host_cpu >= 0 && v->host_cpu != cpu)
			v->stats.migrations++;
		v->host_cpu = cpu;
	}
	/* The host CR3 (PCID) and CR4 can change between entries. */
	if (moved || cr3 != v->host_cr3) {
		err |= pv_vmwrite(HOST_CR3, cr3);
		v->host_cr3 = cr3;
	}
	if (moved || cr4 != v->host_cr4) {
		err |= pv_vmwrite(HOST_CR4, cr4);
		v->host_cr4 = cr4;
	}
	if (v->dirty & PV_HAS_HOST_FS)
		err |= pv_vmwrite(HOST_FS_BASE, v->host_fs_base);
	if (v->dirty & PV_HAS_CTL)
		err |= pv_vmwrite(CPU_BASED_VM_EXEC_CONTROL, v->cpu_ctl |
				  (v->nr_open ? CPU_BASED_MONITOR_TRAP_FLAG : 0));
	if (v->dirty & PV_HAS_RIP)
		err |= pv_vmwrite(GUEST_RIP, v->rip);
	if (v->dirty & PV_HAS_RSP)
		err |= pv_vmwrite(GUEST_RSP, v->rsp);
	if (v->dirty & PV_HAS_RFLAGS)
		err |= pv_vmwrite(GUEST_RFLAGS, v->rflags);
	if (v->dirty & PV_HAS_FS)
		err |= pv_vmwrite(GUEST_FS_BASE, v->fs_base);
	if (v->dirty & PV_HAS_GS)
		err |= pv_vmwrite(GUEST_GS_BASE, v->gs_base);
	if (err)
		return -EIO;
	v->dirty = 0;
	return 0;
}

/* One VM entry and exit. Returns 0 with *ex filled, or a negative errno. */
static int pv_vcpu_enter(struct pv_vcpu *v, struct pv_exit_info *ex)
{
	bool moved;
	int cpu, ret;

	for (;;) {
		preempt_disable();
		cpu = smp_processor_id();
		if (READ_ONCE(v->lv.cpu) >= 0 && READ_ONCE(v->lv.cpu) != cpu) {
			/* The thread moved: VMCLEAR on the old CPU first. */
			preempt_enable();
			pv_vmcs_release(&v->lv);
			continue;
		}
		local_irq_disable();
		ret = pv_vmcs_activate(&v->lv, &moved);
		if (ret != -EAGAIN)
			break;
		/* This CPU is going offline; wait to be migrated away. */
		local_irq_enable();
		preempt_enable();
		if (signal_pending(current))
			return -EINTR;
		schedule_timeout_uninterruptible(1);
	}
	if (ret)
		goto out;

	if (!v->vmcs_ready) {
		ret = pv_vcpu_setup_vmcs(v);
		if (ret)
			goto out;
		v->vmcs_ready = true;
	}
	ret = pv_vcpu_sync_vmcs(v, cpu, moved);
	if (ret)
		goto out;

	if (!cpumask_test_cpu(cpu, v->vm->ept_used)) {	/* never cleared */
		cpumask_set_cpu(cpu, v->vm->ept_used);
		/*
		 * Pairs with smp_mb() in pv_vm_flush_tlb(): either the notifier
		 * sees this CPU in ept_used and INVEPTs here, or the guest sees
		 * its zap.
		 */
		smp_mb__after_atomic();
	}
	if (v->ept_flush) {
		pv_invept(VMX_EPT_EXTENT_CONTEXT, v->vm->ept.eptp);
		v->ept_flush = false;
	}
	if (test_thread_flag(TIF_NEED_FPU_LOAD))
		switch_fpu_return();

	if (pv_vmenter(&v->gpr, v->lv.launched)) {
		pr_err_ratelimited(PV_NAME ": VM%s failed: insn_error %lu\n",
				   v->lv.launched ? "RESUME" : "LAUNCH",
				   pv_vmread(VM_INSTRUCTION_ERROR));
		ret = -EIO;
		goto out;
	}
	v->lv.launched = true;
	/* VM exit set the TR limit to 0x67, cutting off the I/O bitmap. */
	invalidate_tss_limit();

	ex->reason = pv_vmread(VM_EXIT_REASON);
	ex->qual = pv_vmread(EXIT_QUALIFICATION);
	ex->intr_info = pv_vmread(VM_EXIT_INTR_INFO);
	ex->intr_err = pv_vmread(VM_EXIT_INTR_ERROR_CODE);
	ex->insn_len = pv_vmread(VM_EXIT_INSTRUCTION_LEN);
	ex->gpa = pv_vmread(GUEST_PHYSICAL_ADDRESS);
	v->rip = pv_vmread(GUEST_RIP);
	v->rsp = pv_vmread(GUEST_RSP);
	v->rflags = pv_vmread(GUEST_RFLAGS);

	/* An NMI that hit the guest must be handled now, before IRQs are on. */
	if ((ex->reason & 0xffff) == EXIT_REASON_EXCEPTION_NMI &&
	    (ex->intr_info & (INTR_INFO_VALID_MASK | INTR_INFO_INTR_TYPE_MASK)) ==
	    (INTR_INFO_VALID_MASK | INTR_TYPE_NMI_INTR))
		pv_do_nmi_irqoff();
out:
	/* A pending external interrupt is delivered here (not acked on exit). */
	local_irq_enable();
	preempt_enable();
	return ret;
}

/* ---- exits ----------------------------------------------------------------- */

static void pv_vcpu_cpuid(struct pv_vcpu *v)
{
	u32 leaf = v->gpr.rax, sub = v->gpr.rcx, a, b, c, d;

	cpuid_count(leaf, sub, &a, &b, &c, &d);
	if (leaf == 1)
		c &= ~BIT(5);			/* VMX */
	if (leaf == 7 && sub == 0)
		c &= ~BIT(4);			/* OSPKE: guest CR4.PKE is 0 */
	v->gpr.rax = a;
	v->gpr.rbx = b;
	v->gpr.rcx = c;
	v->gpr.rdx = d;
}

static void pv_vcpu_skip(struct pv_vcpu *v, unsigned int len)
{
	v->rip += len;
	v->dirty |= PV_HAS_RIP;
}

/*
 * 1 if the guest is at a SYSCALL, else 0. The host may not read execute-only
 * memory: force is needed to look at it. Neither way can read anything once
 * the process is being killed: -EINTR then, it is no invalid opcode.
 */
static int pv_vcpu_at_syscall(struct pv_vcpu *v)
{
	u8 insn[2];
	bool ok;

	if (pv_vm_is_xo(v->vm, v->rip) || pv_vm_is_xo(v->vm, v->rip + 1))
		ok = access_process_vm(current, v->rip, insn, sizeof(insn), FOLL_FORCE) ==
		     sizeof(insn);
	else
		ok = !copy_from_user(insn, (const void __user *)v->rip, sizeof(insn));
	if (!ok)
		return fatal_signal_pending(current) ? -EINTR : 0;
	return insn[0] == 0x0f && insn[1] == 0x05;
}

/*
 * PV_XOM_LOG: note the access, then make the page readable until the monitor
 * trap flag reports that one instruction has completed.
 */
static int pv_vcpu_log_code_read(struct pv_vcpu *v, u64 gpa, u64 va)
{
	pv_xom_record(v->rip, va);
	if (v->has_mtf && v->nr_open < ARRAY_SIZE(v->open_gpa)) {
		v->open_gpa[v->nr_open++] = gpa;
		v->dirty |= PV_HAS_CTL;
	}
	return pv_vm_fault(v->vm, gpa, va, PV_ACC_READ_CODE, &v->ept_flush);
}

/* Returns 1 to go back to user space (run filled in), 0 to continue, <0 on error. */
static int pv_vcpu_handle_exit(struct pv_vcpu *v, struct pv_exit_info *ex, struct pv_run *run)
{
	u32 basic = ex->reason & 0xffff;
	u64 va;
	enum pv_access acc;
	int ret;

	run->exit_reason = ex->reason;
	run->qual = ex->qual;
	if (ex->reason & VMX_EXIT_REASONS_FAILED_VMENTRY) {
		run->exit = PV_EXIT_FAILED_ENTRY;
		return 1;
	}
	switch (basic) {
	case EXIT_REASON_EXTERNAL_INTERRUPT:
		v->stats.intr_exits++;
		return 0;

	case EXIT_REASON_EXCEPTION_NMI: {
		u32 vector = ex->intr_info & INTR_INFO_VECTOR_MASK;

		if ((ex->intr_info & INTR_INFO_INTR_TYPE_MASK) == INTR_TYPE_NMI_INTR) {
			v->stats.nmi_exits++;
			return 0;
		}
		/* SYSCALL with EFER.SCE=0 is #UD at the instruction. */
		ret = vector == UD_VECTOR ? pv_vcpu_at_syscall(v) : 0;
		if (ret < 0)
			return ret;
		if (ret) {
			v->gpr.rcx = v->rip + 2;
			v->gpr.r11 = v->rflags;
			pv_vcpu_skip(v, 2);
			v->stats.syscalls++;
			run->exit = PV_EXIT_SYSCALL;
			return 1;
		}
		run->exit = PV_EXIT_EXCEPTION;
		run->vector = vector;
		if (ex->intr_info & INTR_INFO_DELIVER_CODE_MASK)
			run->error_code = ex->intr_err;
		if (vector == PF_VECTOR)
			run->addr = ex->qual;
		return 1;
	}

	case EXIT_REASON_VMCALL:
		pv_vcpu_skip(v, ex->insn_len);
		v->stats.hypercalls++;
		run->exit = PV_EXIT_HYPERCALL;
		return 1;

	case EXIT_REASON_CPUID:
		pv_vcpu_cpuid(v);
		pv_vcpu_skip(v, ex->insn_len);
		v->stats.cpuid_exits++;
		return 0;

	case EXIT_REASON_EPT_VIOLATION:
		run->gpa = ex->gpa;
		if (!pv_vm_gpa_to_va(v->vm, ex->gpa, &va)) {
			run->exit = PV_EXIT_MEMFAULT;	/* guest page tables: cannot happen */
			run->addr = ex->gpa;
			return 1;
		}
		run->addr = va;
		acc = ex->qual & EPT_VIOLATION_ACC_WRITE ? PV_ACC_WRITE :
		      ex->qual & EPT_VIOLATION_ACC_INSTR ? PV_ACC_FETCH : PV_ACC_READ;
		ret = pv_vm_fault(v->vm, ex->gpa, va, acc, &v->ept_flush);
		if (ret == -EACCES) {
			if (acc == PV_ACC_READ && v->vm->xom == PV_XOM_LOG)
				return pv_vcpu_log_code_read(v, ex->gpa, va);
			pv_xom_record(v->rip, va);
			run->exit = PV_EXIT_CODE_READ;
			return 1;
		}
		if (ret == -EFAULT) {
			run->exit = PV_EXIT_MEMFAULT;
			return 1;
		}
		return ret;

	case EXIT_REASON_MONITOR_TRAP_FLAG:
		while (v->nr_open)
			pv_vm_drop_page(v->vm, v->open_gpa[--v->nr_open]);
		v->dirty |= PV_HAS_CTL;
		return 0;

	default:
		run->exit = PV_EXIT_UNHANDLED;
		return 1;
	}
}

/* ---- ioctls ------------------------------------------------------------------ */

u64 pv_guest_rflags(u64 rflags)
{
	return (rflags & PV_GUEST_RFLAGS_USER) | X86_EFLAGS_FIXED | X86_EFLAGS_IF;
}

static void pv_regs_in(struct pv_vcpu *v, const struct pv_vcpu_regs *r)
{
	v->gpr = (struct pv_regs) {
		.rax = r->rax, .rcx = r->rcx, .rdx = r->rdx, .rbx = r->rbx,
		.rbp = r->rbp, .rsi = r->rsi, .rdi = r->rdi,
		.r8 = r->r8, .r9 = r->r9, .r10 = r->r10, .r11 = r->r11,
		.r12 = r->r12, .r13 = r->r13, .r14 = r->r14, .r15 = r->r15,
	};
	v->rip = r->rip;
	v->rsp = r->rsp;
	v->rflags = pv_guest_rflags(r->rflags);
	v->fs_base = r->fs_base;
	v->gs_base = r->gs_base;
	v->dirty |= PV_HAS_RIP | PV_HAS_RSP | PV_HAS_RFLAGS | PV_HAS_FS | PV_HAS_GS;
}

static void pv_regs_out(struct pv_vcpu *v, struct pv_vcpu_regs *r)
{
	*r = (struct pv_vcpu_regs) {
		.rax = v->gpr.rax, .rbx = v->gpr.rbx, .rcx = v->gpr.rcx, .rdx = v->gpr.rdx,
		.rsi = v->gpr.rsi, .rdi = v->gpr.rdi, .rbp = v->gpr.rbp, .rsp = v->rsp,
		.r8 = v->gpr.r8, .r9 = v->gpr.r9, .r10 = v->gpr.r10, .r11 = v->gpr.r11,
		.r12 = v->gpr.r12, .r13 = v->gpr.r13, .r14 = v->gpr.r14, .r15 = v->gpr.r15,
		.rip = v->rip, .rflags = v->rflags, .fs_base = v->fs_base, .gs_base = v->gs_base,
	};
}

static bool pv_canonical(u64 a)
{
	return __is_canonical_address(a, 48);
}

static u16 pv_sldt(void)
{
	u16 sel;

	asm volatile("sldt %0" : "=rm" (sel));
	return sel;
}

/* Run the guest until it needs something; *run says what. v->lock held. */
static long pv_vcpu_run_guest(struct pv_vcpu *v, struct pv_run *run)
{
	struct pv_exit_info ex;
	struct desc_ptr gdt;
	u64 debugctl;
	u32 pkru = 0;
	u16 ds, es, fs, gs;
	long ret;
	int r;

	/* Host state that VM exit clobbers, restored before returning to user. */
	savesegment(ds, ds);
	savesegment(es, es);
	savesegment(fs, fs);
	savesegment(gs, gs);
	if (fs || gs || pv_sldt())	/* 64-bit tasks use FS/GS bases, no LDT */
		return -EOPNOTSUPP;
	debugctl = get_debugctlmsr();
	pv_rdmsr(MSR_FS_BASE, v->host_fs_base);
	if (cpu_feature_enabled(X86_FEATURE_OSPKE))
		pkru = read_pkru();
	v->dirty |= PV_HAS_HOST_FS;

	v->stats.runs++;

	fpu_swap_kvm_fpstate(&v->gfpu, true);
	for (;;) {
		if (signal_pending(current)) {
			run->exit = PV_EXIT_INTR;
			ret = 0;
			break;
		}
		ret = pv_vcpu_enter(v, &ex);
		if (ret)
			break;
		v->stats.exits++;
		r = pv_vcpu_handle_exit(v, &ex, run);
		if (r) {
			ret = r < 0 ? r : 0;
			break;
		}
		cond_resched();
	}
	fpu_swap_kvm_fpstate(&v->gfpu, false);

	preempt_disable();
	native_store_gdt(&gdt);		/* VM exit left the limit at 0xffff */
	gdt.size = GDT_SIZE - 1;
	native_load_gdt(&gdt);
	loadsegment(ds, ds);
	loadsegment(es, es);
	if (debugctl)
		update_debugctlmsr(debugctl);
	if (cpu_feature_enabled(X86_FEATURE_OSPKE) && read_pkru() != pkru)
		write_pkru(pkru);
	preempt_enable();
	return ret;
}

static bool pv_regs_valid(const struct pv_vcpu_regs *r)
{
	return pv_canonical(r->rip) && pv_canonical(r->rsp) &&
	       pv_canonical(r->fs_base) && pv_canonical(r->gs_base);
}

static long pv_vcpu_run(struct pv_vcpu *v, struct pv_run __user *urun)
{
	struct pv_run run;
	long ret;

	if (current->mm != v->vm->mm)
		return -EPERM;
	if (copy_from_user(&run, urun, sizeof(run)))
		return -EFAULT;
	if (!pv_regs_valid(&run.regs))
		return -EINVAL;
	if (!mutex_trylock(&v->lock))
		return -EBUSY;
	if (v->managed) {
		ret = -EINVAL;
	} else {
		pv_regs_in(v, &run.regs);
		memset(&run, 0, sizeof(run));
		ret = pv_vcpu_run_guest(v, &run);
		pv_regs_out(v, &run.regs);
	}
	mutex_unlock(&v->lock);
	if (!ret && copy_to_user(urun, &run, sizeof(run)))
		ret = -EFAULT;
	return ret;
}

static long pv_vcpu_start(struct pv_vcpu *v, const struct pv_start __user *ustart)
{
	struct pv_start start;
	long ret = 0;

	if (current->mm != v->vm->mm)
		return -EPERM;
	if (copy_from_user(&start, ustart, sizeof(start)))
		return -EFAULT;
	if (!pv_regs_valid(&start.regs))
		return -EINVAL;
	if (!mutex_trylock(&v->lock))
		return -EBUSY;
	if (v->managed) {
		ret = -EINVAL;
	} else {
		pv_regs_in(v, &start.regs);
		ret = pv_vm_manage(v->vm);
		if (!ret)
			ret = pv_signal_init(v, NULL);
		if (!ret)
			ret = pv_vcpu_adopt(v);
		if (!ret) {
			v->first = true;
			v->fd = start.fd;
			v->managed = true;
		}
	}
	mutex_unlock(&v->lock);
	return ret;
}

/* The guest cannot go on: false if the process ends, like it natively would. */
static bool pv_vcpu_fault(struct pv_vcpu *v, const struct pv_run *run)
{
	int sig = SIGSEGV;

	if (run->exit == PV_EXIT_EXCEPTION) {
		switch (run->vector) {
		case DE_VECTOR: case MF_VECTOR: case XM_VECTOR: sig = SIGFPE; break;
		case DB_VECTOR: case BP_VECTOR: sig = SIGTRAP; break;
		case UD_VECTOR: sig = SIGILL; break;
		case AC_VECTOR: sig = SIGBUS; break;
		}
	}
	if (pv_signal_fault(v, sig, run))
		return true;
	pr_info_ratelimited(PV_NAME ": %s[%d]: guest stopped: exit %u vector %u reason %u addr 0x%llx rip 0x%llx rsp 0x%llx\n",
			    current->comm, task_pid_nr(current), run->exit, run->vector,
			    run->exit_reason, run->addr, v->rip, v->rsp);
	force_sig(sig);
	return false;
}

static void pv_vcpu_set_call(struct pt_regs *regs, const struct pv_call *call)
{
	regs->di = call->arg[0];
	regs->si = call->arg[1];
	regs->dx = call->arg[2];
	regs->r10 = call->arg[3];
	regs->r8 = call->arg[4];
	regs->r9 = call->arg[5];
}

int pv_vcpu_adopt(struct pv_vcpu *v)
{
	v->task = current;
	return xa_insert(&v->vm->threads, task_pid_nr(current), v, GFP_KERNEL_ACCOUNT);
}

static void pv_vcpu_exit(struct pv_vcpu *v)
{
	xa_erase(&v->vm->threads, task_pid_nr(current));
	v->task = NULL;
	if (v->first)
		pv_signal_free(v);	/* the fd still refers to the rest */
	else
		pv_vcpu_free(v);
}

/* See PV_IOC_RESUME in pv_ioctl.h: returns with the next system call to make. */
static long pv_vcpu_resume(struct pv_vcpu *v, long result)
{
	struct pt_regs *regs = current_pt_regs();
	struct pv_call call;
	bool cancelled;
	struct pv_run run;
	long ret;

	if (!READ_ONCE(v->managed))
		return -EINVAL;
	if (current->mm != v->vm->mm) {
		/* A forked child, still with its parent's vCPU. */
		ret = pv_fork_child(v, regs->r12, &call);
		if (ret == -ERESTARTNOINTR)
			return ret;
		if (ret) {
			pr_info_ratelimited(PV_NAME ": %s[%d]: cannot set up the child: %ld\n",
					    current->comm, task_pid_nr(current), ret);
			force_sig(SIGKILL);
			return -ERESTARTNOINTR;
		}
		pv_vcpu_set_call(regs, &call);
		return call.nr;
	}
	/* All threads come with the fd of the first one. */
	if (v->task != current) {
		struct pv_vcpu *first = v;

		v = xa_load(&first->vm->threads, task_pid_nr(current));
		if (!v)
			v = pv_thread_child(first, regs->r12);
		if (IS_ERR(v)) {
			pr_info_ratelimited(PV_NAME ": %s[%d]: cannot set up the thread: %ld\n",
					    current->comm, task_pid_nr(current), PTR_ERR(v));
			force_sig(SIGKILL);
			return -ERESTARTNOINTR;
		}
	}
	if (!mutex_trylock(&v->lock))
		return -EBUSY;
	cancelled = pv_signal_resume(v, regs);
	if (v->pending != PV_PENDING_NONE) {
		/* EINTR only if a handler is going to run, else once more. */
		if (result == -EINTR && pv_relay_repeatable(v))
			result = -ERESTARTNOHAND;
		if (cancelled || (result <= -ERESTARTSYS && result >= -ERESTART_RESTARTBLOCK)) {
			if (pv_relay_interrupted(v, result, cancelled)) {
				call = v->call;
				goto make_call;
			}
		} else if (pv_relay_end(v, result, &call)) {
			goto make_call;
		}
		if (v->map_ticket) {
			pv_map_unlock(v->vm, v->map_ticket);
			v->map_ticket = 0;
		}
	}
	for (;;) {
		if (pv_signal_deliver(v)) {
			ret = -ERESTARTNOINTR;	/* the kernel's turn: kill or stop us */
			goto unlock;
		}
		if (v->sig.resume_block) {	/* nanosleep() etc. go on where they were */
			v->sig.resume_block = false;
			call = (struct pv_call) { .nr = __NR_restart_syscall };
			v->pending = PV_PENDING_RESULT;
			break;
		}
		memset(&run, 0, sizeof(run));
		ret = pv_vcpu_run_guest(v, &run);
		if (ret == -EINTR || (!ret && run.exit == PV_EXIT_INTR)) {
			/* Deliver the signal, then come back; @result is not used again. */
			ret = -ERESTARTNOINTR;
			goto unlock;
		}
		if (ret)
			goto unlock;
		if (run.exit != PV_EXIT_SYSCALL) {
			if (pv_vcpu_fault(v, &run))
				continue;
			ret = -ERESTARTNOINTR;
			goto unlock;
		}
		if (pv_relay_begin(v, &call))
			break;
	}
make_call:
	v->call = call;
	pv_vcpu_set_call(regs, &call);
	regs->r12 = v->fork_id;		/* a child starts with a copy of this */
	ret = call.nr;			/* ends up in rax */
unlock:
	mutex_unlock(&v->lock);
	if (ret == __NR_exit)
		pv_vcpu_exit(v);	/* this thread does not come back */
	return ret;
}

static long pv_vcpu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pv_vcpu *v = file->private_data;
	struct pv_vcpu_stats st;

	switch (cmd) {
	case PV_IOC_RUN:
		return pv_vcpu_run(v, (struct pv_run __user *)arg);
	case PV_IOC_START:
		return pv_vcpu_start(v, (struct pv_start __user *)arg);
	case PV_IOC_RESUME:
		return pv_vcpu_resume(v, arg);
	case PV_IOC_VCPU_STATS:
		mutex_lock(&v->lock);
		st = v->stats;
		mutex_unlock(&v->lock);
		return copy_to_user((void __user *)arg, &st, sizeof(st)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

void pv_vcpu_free(struct pv_vcpu *v)
{
	pv_signal_free(v);
	if (v->lv.pa)
		pv_vmcs_release(&v->lv);
	if (v->vmcs)
		__free_page(v->vmcs);
	if (v->msr_bitmap)
		__free_page(v->msr_bitmap);
	if (v->vpid > 0)
		ida_free(&pv_vpid_ida, v->vpid);
	if (v->gfpu_ok)
		fpu_free_guest_fpstate(&v->gfpu);
	pv_vm_put(v->vm);	/* last: keeps VMX on until the VMCS is clear */
	kfree(v);
}

static int pv_vcpu_release(struct inode *inode, struct file *file)
{
	struct pv_vcpu *first = file->private_data, *v;
	unsigned long pid;

	/* The process has ended or called exec: no thread uses its vCPU any more. */
	if (first->managed) {
		xa_for_each(&first->vm->threads, pid, v) {
			xa_erase(&first->vm->threads, pid);
			if (v != first)
				pv_vcpu_free(v);
		}
	}
	pv_vcpu_free(first);
	return 0;
}

static const struct file_operations pv_vcpu_fops = {
	.owner = THIS_MODULE,
	.release = pv_vcpu_release,
	.unlocked_ioctl = pv_vcpu_ioctl,
	.llseek = noop_llseek,
};

/* Takes its own reference to @vm. */
struct pv_vcpu *pv_vcpu_new(struct pv_vm *vm)
{
	struct pv_vcpu *v;
	int ret;

	v = kzalloc(sizeof(*v), GFP_KERNEL_ACCOUNT);
	if (!v)
		return ERR_PTR(-ENOMEM);
	pv_vm_get(vm);
	v->vm = vm;
	mutex_init(&v->lock);
	INIT_LIST_HEAD(&v->lv.node);
	v->lv.cpu = -1;
	v->host_cpu = -1;

	ret = -ENOMEM;
	v->vmcs = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	v->msr_bitmap = alloc_page(GFP_KERNEL_ACCOUNT);
	if (!v->vmcs || !v->msr_bitmap)
		goto fail;
	*(u32 *)page_address(v->vmcs) = pv_vmx_revision();
	memset(page_address(v->msr_bitmap), 0xff, PAGE_SIZE);	/* every MSR access exits */

	ret = ida_alloc_range(&pv_vpid_ida, 2, 0xffff, GFP_KERNEL);	/* 1: test run */
	if (ret < 0)
		goto fail;
	v->vpid = ret;

	ret = -ENOMEM;
	if (!fpu_alloc_guest_fpstate(&v->gfpu))
		goto fail;
	v->gfpu_ok = true;
	v->lv.pa = page_to_phys(v->vmcs);
	return v;
fail:
	pv_vcpu_free(v);
	return ERR_PTR(ret);
}

int pv_vcpu_getfd(struct pv_vcpu *v)
{
	return anon_inode_getfd("procvisor-vcpu", &pv_vcpu_fops, v, O_RDWR | O_CLOEXEC);
}

long pv_vcpu_create(struct pv_vm *vm)
{
	struct pv_vcpu *v = pv_vcpu_new(vm);
	int fd;

	if (IS_ERR(v))
		return PTR_ERR(v);
	fd = pv_vcpu_getfd(v);
	if (fd < 0)
		pv_vcpu_free(v);
	return fd;
}

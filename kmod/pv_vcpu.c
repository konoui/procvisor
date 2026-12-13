// SPDX-License-Identifier: GPL-2.0
/*
 * M3/M4: run the calling process's own code in VMX non-root, ring 3.
 *
 * Memory: the guest page table, built here and kept out of the guest's reach,
 * maps the process's virtual addresses 1:1 (guest VA == process VA) but onto
 * guest-physical addresses chosen per 512 GiB slot: MAXPHYADDR is 46 on the
 * target, so only 127 of the 256 user slots fit. They are picked when the
 * vCPU is created from the process's layout (low addresses, binary and heap,
 * stack, then as much of the mmap area as fits). The EPT starts empty; on an
 * EPT violation the page behind that VA is looked up and mapped with the
 * VMA's permissions, writable only if it was looked up for write (so COW and
 * dirty tracking keep working). No page reference is kept: an mmu_notifier on
 * the process's mm zaps the leaves and INVEPTs before the kernel changes or
 * frees a page, and the fault path retries if an invalidation ran meanwhile
 * (mmu_seq; the same protocol as KVM).
 *
 * System calls: the guest runs with EFER.SCE=0, so SYSCALL raises #UD, which
 * exits; PV_IOC_RUN returns to user space, which performs the call and runs
 * the guest again.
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
#include <linux/mmu_notifier.h>
#include <linux/mutex.h>
#include <linux/preempt.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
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

#include "pv.h"
#include "pv_ept.h"
#include "pv_regs.h"
#include "pv_vmx_ops.h"

/* ---- guest-physical layout --------------------------------------------- */

#define PV_SLOT_SHIFT		39				/* one PML4 entry: 512 GiB */
#define PV_MIN_PHYS_BITS	46
#define PV_GPA_SLOTS		(1U << (PV_MIN_PHYS_BITS - PV_SLOT_SHIFT))	/* 128 */
#define PV_USER_SLOTS		(PV_GPA_SLOTS - 1)
#define PV_VA_SLOTS		256				/* user half of the PML4 */
#define PV_GPA_INTERNAL		((u64)PV_USER_SLOTS << PV_SLOT_SHIFT)	/* guest page tables */
#define PV_GPT_PAGES		(1 + PV_USER_SLOTS)
#define PV_NO_SLOT		0xffff	/* VA slot 255 (the stack) is a valid value */

#define PV_PTE_P	BIT_ULL(0)
#define PV_PTE_RW	BIT_ULL(1)
#define PV_PTE_US	BIT_ULL(2)
#define PV_PTE_PS	BIT_ULL(7)

/* ---- vCPU ---------------------------------------------------------------- */

#define PV_HAS_RIP	BIT(0)
#define PV_HAS_RSP	BIT(1)
#define PV_HAS_RFLAGS	BIT(2)
#define PV_HAS_FS	BIT(3)
#define PV_HAS_GS	BIT(4)
#define PV_HAS_HOST_FS	BIT(5)
#define PV_DIRTY_ALL	(PV_HAS_RIP | PV_HAS_RSP | PV_HAS_RFLAGS | PV_HAS_FS | PV_HAS_GS | PV_HAS_HOST_FS)

#define PV_GUEST_RFLAGS_USER (X86_EFLAGS_CF | X86_EFLAGS_PF | X86_EFLAGS_AF | X86_EFLAGS_ZF | \
			      X86_EFLAGS_SF | X86_EFLAGS_TF | X86_EFLAGS_DF | X86_EFLAGS_OF | \
			      X86_EFLAGS_AC | X86_EFLAGS_ID)

struct pv_vcpu {
	struct mm_struct *mm;		/* mmgrab()ed; RUN only from a task of this mm */
	struct mutex lock;		/* one RUN or FLUSH at a time */
	struct pv_loaded_vmcs lv;
	struct page *vmcs, *msr_bitmap;
	struct page *gpt[PV_GPT_PAGES];
	struct pv_ept ept;		/* leaves: under mmu_lock */
	spinlock_t mmu_lock;
	struct mmu_notifier mn;
	bool mn_registered;
	bool mm_dead;			/* ->release ran */
	unsigned long mmu_seq;		/* bumped at the end of every invalidation */
	int mmu_in_progress;		/* invalidations between start and end ... */
	u64 inv_start, inv_end;		/* ... and the union of their ranges */
	u16 slot_va[PV_GPA_SLOTS];	/* GPA slot -> VA slot (PML4 index), PV_NO_SLOT */
	u16 va_slot[PV_VA_SLOTS];	/* VA slot -> GPA slot, PV_NO_SLOT */
	unsigned int nr_slots;
	struct fpu_guest gfpu;
	bool gfpu_ok;
	cpumask_var_t ept_used;		/* CPUs that may cache translations of this EPTP */
	cpumask_var_t ept_stale;	/* ... and must INVEPT before the next entry */
	int vpid;
	bool vmcs_ready;		/* controls and constant guest state written */
	int host_cpu;			/* CPU whose per-CPU host state is in the VMCS */
	unsigned long host_cr3, host_cr4;
	u64 host_fs_base;

	/* Guest registers; rip..gs_base are cached VMCS fields (dirty = newer here). */
	struct pv_regs gpr;
	u64 rip, rsp, rflags, fs_base, gs_base;
	unsigned int dirty;

	struct pv_vcpu_stats stats;
};

struct pv_exit_info {
	u32 reason;
	u32 intr_info;
	u32 intr_err;
	u32 insn_len;
	u64 qual;
	u64 gpa;
};

static DEFINE_IDA(pv_vpid_ida);

static bool pv_gpa_to_va(struct pv_vcpu *v, u64 gpa, u64 *va)
{
	u64 slot = gpa >> PV_SLOT_SHIFT;

	if (slot >= PV_USER_SLOTS || v->slot_va[slot] == PV_NO_SLOT)
		return false;
	*va = ((u64)v->slot_va[slot] << PV_SLOT_SHIFT) | (gpa & ((1ULL << PV_SLOT_SHIFT) - 1));
	return true;
}

/* Give VA slots [first, last] a GPA slot each, nearest to @last first if @down. */
static void pv_assign_slots(struct pv_vcpu *v, long first, long last, bool down)
{
	long i, n = last - first + 1;

	for (; n > 0; n--) {
		i = down ? first + n - 1 : last - n + 1;
		if (i < 0 || i >= PV_VA_SLOTS || v->va_slot[i] != PV_NO_SLOT)
			continue;
		if (v->nr_slots >= PV_USER_SLOTS)
			return;
		v->va_slot[i] = v->nr_slots;
		v->slot_va[v->nr_slots] = i;
		v->nr_slots++;
	}
}

static void pv_choose_slots(struct pv_vcpu *v, struct mm_struct *mm)
{
#define S(addr) ((long)((addr) >> PV_SLOT_SHIFT))
	int i;

	for (i = 0; i < PV_GPA_SLOTS; i++)
		v->slot_va[i] = PV_NO_SLOT;
	for (i = 0; i < PV_VA_SLOTS; i++)
		v->va_slot[i] = PV_NO_SLOT;
	pv_assign_slots(v, 0, 7, false);					/* low 4 TiB */
	pv_assign_slots(v, S(mm->start_code), S(mm->brk) + 8, false);	/* binary, heap */
	pv_assign_slots(v, S(mm->start_stack) - 1, S(mm->start_stack), true);
	pv_assign_slots(v, 0, S(mm->mmap_base), true);			/* mmap grows down */
#undef S
}

/* ---- setup ----------------------------------------------------------------- */

static int pv_vcpu_build_memory(struct pv_vcpu *v)
{
	u64 *pml4;
	int i, k, j;

	pv_choose_slots(v, current->mm);
	for (i = 0; i < PV_GPT_PAGES; i++) {
		v->gpt[i] = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
		if (!v->gpt[i])
			return -ENOMEM;
	}

	pml4 = page_address(v->gpt[0]);
	for (k = 0; k < (int)v->nr_slots; k++) {
		u64 *pdpt = page_address(v->gpt[1 + k]);
		u64 gpa = (u64)k << PV_SLOT_SHIFT;

		pml4[v->slot_va[k]] = (PV_GPA_INTERNAL + (u64)(1 + k) * PAGE_SIZE) |
				      PV_PTE_P | PV_PTE_RW | PV_PTE_US;
		for (j = 0; j < 512; j++)
			pdpt[j] = (gpa + (u64)j * SZ_1G) | PV_PTE_P | PV_PTE_RW |
				  PV_PTE_US | PV_PTE_PS;
	}

	/* The page tables are reachable through the EPT but not through themselves. */
	for (i = 0; i < PV_GPT_PAGES; i++) {
		u64 *slot = pv_ept_prepare(&v->ept, PV_GPA_INTERNAL + (u64)i * PAGE_SIZE);

		if (IS_ERR(slot))
			return PTR_ERR(slot);
		pv_ept_install(&v->ept, slot,
			       page_to_phys(v->gpt[i]) | PV_EPT_R | PV_EPT_W | PV_EPT_MT_WB);
	}
	return 0;
}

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
	err |= pv_vmwrite(EPT_POINTER, v->ept.eptp);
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

	cpumask_set_cpu(cpu, v->ept_used);
	/*
	 * Pairs with smp_mb() in pv_vcpu_flush_tlb(): either the notifier sees
	 * this CPU in ept_used and INVEPTs here, or the guest sees its zap.
	 */
	smp_mb__after_atomic();
	if (cpumask_test_and_clear_cpu(cpu, v->ept_stale))
		pv_invept(VMX_EPT_EXTENT_CONTEXT, v->ept.eptp);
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

/* Drop leaves for [start, end) of the process's VA. mmu_lock held. */
static unsigned long pv_vcpu_zap_va(struct pv_vcpu *v, u64 start, u64 end)
{
	unsigned long n = 0, slot;

	for (slot = start >> PV_SLOT_SHIFT;
	     slot < PV_VA_SLOTS && ((u64)slot << PV_SLOT_SHIFT) < end; slot++) {
		u64 base = (u64)slot << PV_SLOT_SHIFT;
		u64 lo = max(start, base), hi = min(end, base + (1ULL << PV_SLOT_SHIFT));
		u64 gpa;

		if (v->va_slot[slot] == PV_NO_SLOT)
			continue;
		gpa = (u64)v->va_slot[slot] << PV_SLOT_SHIFT;
		n += pv_ept_zap(&v->ept, gpa + (lo - base), gpa + (hi - base));
	}
	return n;
}

/*
 * After a zap: no CPU may keep translations into the zapped pages when this
 * returns. A CPU in guest mode takes the IPI as a VM exit; one about to enter
 * takes it right after entry. IRQs on, no sleeping.
 */
static void pv_vcpu_flush_tlb(struct pv_vcpu *v)
{
	smp_mb();	/* see pv_vcpu_enter() */
	pv_invept_on_cpus(v->ept_used, v->ept.eptp);
}

static int pv_mn_invalidate_range_start(struct mmu_notifier *mn,
					const struct mmu_notifier_range *range)
{
	struct pv_vcpu *v = container_of(mn, struct pv_vcpu, mn);
	unsigned long n;

	spin_lock(&v->mmu_lock);
	if (!v->mmu_in_progress++) {
		v->inv_start = range->start;
		v->inv_end = range->end;
	} else {
		v->inv_start = min_t(u64, v->inv_start, range->start);
		v->inv_end = max_t(u64, v->inv_end, range->end);
	}
	n = pv_vcpu_zap_va(v, range->start, range->end);
	if (n) {
		v->stats.invalidations++;
		v->stats.zapped_pages += n;
	}
	spin_unlock(&v->mmu_lock);

	if (n)
		pv_vcpu_flush_tlb(v);
	return 0;
}

static void pv_mn_invalidate_range_end(struct mmu_notifier *mn,
				       const struct mmu_notifier_range *range)
{
	struct pv_vcpu *v = container_of(mn, struct pv_vcpu, mn);

	spin_lock(&v->mmu_lock);
	/* A fault that looked the page up before this point must retry. */
	v->mmu_seq++;
	WARN_ON_ONCE(--v->mmu_in_progress < 0);
	spin_unlock(&v->mmu_lock);
}

/* The mm is going away (exit_mmap) or the notifier is being unregistered. */
static void pv_mn_release(struct mmu_notifier *mn, struct mm_struct *mm)
{
	struct pv_vcpu *v = container_of(mn, struct pv_vcpu, mn);
	unsigned long n;

	spin_lock(&v->mmu_lock);
	v->mm_dead = true;
	n = pv_vcpu_zap_va(v, 0, ~0ULL);
	v->stats.zapped_pages += n;
	spin_unlock(&v->mmu_lock);
	if (n)
		pv_vcpu_flush_tlb(v);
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
 */
static int pv_vcpu_ept_fault(struct pv_vcpu *v, u64 gpa, u64 va, bool write, bool fetch)
{
	struct mm_struct *mm = v->mm;
	struct vm_area_struct *vma;
	struct page *page = NULL;
	unsigned long flags, seq;
	bool writable = false, pfnmap, fix_tlb = false;
	u64 *slot, perm, need, cur, pa, mt = PV_EPT_MT_WB;
	long n = 1;
	int ret = 0;

	slot = pv_ept_prepare(&v->ept, gpa);
	if (IS_ERR(slot))
		return PTR_ERR(slot);

	seq = READ_ONCE(v->mmu_seq);
	smp_rmb();	/* read the sequence before looking the page up */

	mmap_read_lock(mm);
	vma = find_vma(mm, va);
	if (!vma || va < vma->vm_start) {
		mmap_read_unlock(mm);
		return -EFAULT;
	}
	flags = vma->vm_flags;
	if ((write && !(flags & VM_WRITE)) || (fetch && !(flags & VM_EXEC)) ||
	    (!write && !fetch && !(flags & VM_READ))) {
		mmap_read_unlock(mm);
		return -EFAULT;
	}
	pfnmap = flags & (VM_IO | VM_PFNMAP);
	va &= PAGE_MASK;
	if (pfnmap) {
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
	if (n != 1)
		return n == -ENOMEM ? -ENOMEM : -EFAULT;
	if (!pfnmap)
		pa = page_to_phys(page);
	else if (!pfn_valid(pa >> PAGE_SHIFT))
		mt = PV_EPT_MT_UC;	/* device memory */

	perm = PV_EPT_R;
	if (writable && (flags & VM_WRITE))
		perm |= PV_EPT_W;
	if (flags & VM_EXEC)
		perm |= PV_EPT_X;
	need = write ? PV_EPT_W : fetch ? PV_EPT_X : PV_EPT_R;

	spin_lock(&v->mmu_lock);
	if (v->mm_dead || v->mmu_seq != seq ||
	    (v->mmu_in_progress && va < v->inv_end && va + PAGE_SIZE > v->inv_start)) {
		v->stats.fault_retries++;	/* the page may be stale: refault */
	} else {
		cur = READ_ONCE(*slot);
		if ((cur & need) && (cur & PV_EPT_ADDR_MASK) == pa) {
			v->stats.spurious_faults++;
			fix_tlb = true;
		} else {
			fix_tlb = pv_ept_install(&v->ept, slot, pa | perm | mt);
			v->stats.ept_faults++;
			if (pfnmap)
				v->stats.pfnmap_faults++;
		}
	}
	spin_unlock(&v->mmu_lock);

	if (page)
		put_page(page);		/* the notifier keeps the mapping valid from here */
	if (fix_tlb)
		cpumask_copy(v->ept_stale, v->ept_used);
	return 0;
}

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

/* Returns 1 to go back to user space (run filled in), 0 to continue, <0 on error. */
static int pv_vcpu_handle_exit(struct pv_vcpu *v, struct pv_exit_info *ex, struct pv_run *run)
{
	u32 basic = ex->reason & 0xffff;
	u64 va;
	u8 insn[2];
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
		if (vector == UD_VECTOR &&
		    !copy_from_user(insn, (const void __user *)v->rip, sizeof(insn)) &&
		    insn[0] == 0x0f && insn[1] == 0x05) {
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
		if (!pv_gpa_to_va(v, ex->gpa, &va)) {
			run->exit = PV_EXIT_MEMFAULT;	/* guest page tables: cannot happen */
			run->addr = ex->gpa;
			return 1;
		}
		run->addr = va;
		ret = pv_vcpu_ept_fault(v, ex->gpa, va, ex->qual & EPT_VIOLATION_ACC_WRITE,
					ex->qual & EPT_VIOLATION_ACC_INSTR);
		if (ret == -EFAULT) {
			run->exit = PV_EXIT_MEMFAULT;
			return 1;
		}
		return ret;

	default:
		run->exit = PV_EXIT_UNHANDLED;
		return 1;
	}
}

/* ---- ioctls ------------------------------------------------------------------ */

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
	v->rflags = (r->rflags & PV_GUEST_RFLAGS_USER) | X86_EFLAGS_FIXED | X86_EFLAGS_IF;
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

static long pv_vcpu_run(struct pv_vcpu *v, struct pv_run __user *urun)
{
	struct pv_run run;
	struct pv_exit_info ex;
	struct desc_ptr gdt;
	u64 debugctl;
	u32 pkru = 0;
	u16 ds, es, fs, gs;
	long ret;
	int r;

	if (current->mm != v->mm)
		return -EPERM;
	if (copy_from_user(&run, urun, sizeof(run)))
		return -EFAULT;
	if (!pv_canonical(run.regs.rip) || !pv_canonical(run.regs.rsp) ||
	    !pv_canonical(run.regs.fs_base) || !pv_canonical(run.regs.gs_base))
		return -EINVAL;
	if (!mutex_trylock(&v->lock))
		return -EBUSY;

	/* Host state that VM exit clobbers, restored before returning to user. */
	savesegment(ds, ds);
	savesegment(es, es);
	savesegment(fs, fs);
	savesegment(gs, gs);
	if (fs || gs || pv_sldt()) {	/* 64-bit tasks use FS/GS bases, no LDT */
		ret = -EOPNOTSUPP;
		goto unlock;
	}
	debugctl = get_debugctlmsr();
	pv_rdmsr(MSR_FS_BASE, v->host_fs_base);
	if (cpu_feature_enabled(X86_FEATURE_OSPKE))
		pkru = read_pkru();
	v->dirty |= PV_HAS_HOST_FS;

	pv_regs_in(v, &run.regs);
	memset(&run, 0, sizeof(run));	/* regs are filled in again on the way out */
	v->stats.runs++;

	fpu_swap_kvm_fpstate(&v->gfpu, true);
	for (;;) {
		if (signal_pending(current)) {
			run.exit = PV_EXIT_INTR;
			ret = 0;
			break;
		}
		ret = pv_vcpu_enter(v, &ex);
		if (ret)
			break;
		v->stats.exits++;
		r = pv_vcpu_handle_exit(v, &ex, &run);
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

	pv_regs_out(v, &run.regs);
unlock:
	mutex_unlock(&v->lock);
	if (!ret && copy_to_user(urun, &run, sizeof(run)))
		ret = -EFAULT;
	return ret;
}

static long pv_vcpu_flush(struct pv_vcpu *v)
{
	if (current->mm != v->mm)
		return -EPERM;
	mutex_lock(&v->lock);
	spin_lock(&v->mmu_lock);
	pv_ept_zap(&v->ept, 0, PV_GPA_INTERNAL);
	spin_unlock(&v->mmu_lock);
	pv_vcpu_flush_tlb(v);
	mutex_unlock(&v->lock);
	return 0;
}

static long pv_vcpu_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pv_vcpu *v = file->private_data;
	struct pv_vcpu_stats st;

	switch (cmd) {
	case PV_IOC_RUN:
		return pv_vcpu_run(v, (struct pv_run __user *)arg);
	case PV_IOC_FLUSH:
		return pv_vcpu_flush(v);
	case PV_IOC_VCPU_STATS:
		mutex_lock(&v->lock);
		spin_lock(&v->mmu_lock);
		st = v->stats;
		st.mapped_pages = v->ept.mapped - PV_GPT_PAGES;	/* minus guest page tables */
		st.ept_tables = v->ept.tables;
		spin_unlock(&v->mmu_lock);
		mutex_unlock(&v->lock);
		return copy_to_user((void __user *)arg, &st, sizeof(st)) ? -EFAULT : 0;
	default:
		return -ENOTTY;
	}
}

static void pv_vcpu_free(struct pv_vcpu *v)
{
	int i;

	if (v->mn_registered)		/* waits for running callbacks; calls ->release */
		mmu_notifier_unregister(&v->mn, v->mm);
	if (v->lv.pa)
		pv_vmcs_release(&v->lv);
	/* No CPU may keep translations into pages we are about to free. */
	if (v->ept.root && cpumask_available(v->ept_used))
		pv_invept_on_cpus(v->ept_used, v->ept.eptp);
	pv_ept_destroy(&v->ept);
	for (i = 0; i < PV_GPT_PAGES; i++)
		if (v->gpt[i])
			__free_page(v->gpt[i]);
	if (v->vmcs)
		__free_page(v->vmcs);
	if (v->msr_bitmap)
		__free_page(v->msr_bitmap);
	free_cpumask_var(v->ept_used);
	free_cpumask_var(v->ept_stale);
	if (v->vpid > 0)
		ida_free(&pv_vpid_ida, v->vpid);
	if (v->gfpu_ok)
		fpu_free_guest_fpstate(&v->gfpu);
	if (v->mm)
		mmdrop(v->mm);
	kfree(v);
}

static int pv_vcpu_release(struct inode *inode, struct file *file)
{
	pv_vcpu_free(file->private_data);
	pv_vmx_put();
	return 0;
}

static const struct file_operations pv_vcpu_fops = {
	.owner = THIS_MODULE,
	.release = pv_vcpu_release,
	.unlocked_ioctl = pv_vcpu_ioctl,
	.llseek = noop_llseek,
};

long pv_vcpu_create(void)
{
	struct pv_vcpu *v;
	int ret, fd;

	if (boot_cpu_data.x86_phys_bits < PV_MIN_PHYS_BITS || !boot_cpu_has(X86_FEATURE_GBPAGES))
		return -EOPNOTSUPP;
	ret = pv_vmx_get();
	if (ret)
		return ret;

	v = kzalloc(sizeof(*v), GFP_KERNEL_ACCOUNT);
	if (!v) {
		pv_vmx_put();
		return -ENOMEM;
	}
	mutex_init(&v->lock);
	spin_lock_init(&v->mmu_lock);
	INIT_LIST_HEAD(&v->lv.node);
	v->lv.cpu = -1;
	v->host_cpu = -1;

	ret = -ENOMEM;
	if (!zalloc_cpumask_var(&v->ept_used, GFP_KERNEL_ACCOUNT) ||
	    !zalloc_cpumask_var(&v->ept_stale, GFP_KERNEL_ACCOUNT))
		goto fail;
	v->vmcs = alloc_page(GFP_KERNEL_ACCOUNT | __GFP_ZERO);
	v->msr_bitmap = alloc_page(GFP_KERNEL_ACCOUNT);
	if (!v->vmcs || !v->msr_bitmap)
		goto fail;
	*(u32 *)page_address(v->vmcs) = pv_vmx_revision();
	memset(page_address(v->msr_bitmap), 0xff, PAGE_SIZE);	/* every MSR access exits */

	ret = pv_ept_init(&v->ept);
	if (ret)
		goto fail;
	ret = pv_vcpu_build_memory(v);
	if (ret)
		goto fail;

	ret = ida_alloc_range(&pv_vpid_ida, 2, 0xffff, GFP_KERNEL);	/* 1: test run */
	if (ret < 0)
		goto fail;
	v->vpid = ret;

	ret = -ENOMEM;
	if (!fpu_alloc_guest_fpstate(&v->gfpu))
		goto fail;
	v->gfpu_ok = true;

	v->mm = current->mm;
	mmgrab(v->mm);
	v->lv.pa = page_to_phys(v->vmcs);
	v->mn.ops = &pv_mn_ops;
	ret = mmu_notifier_register(&v->mn, v->mm);
	if (ret)
		goto fail;
	v->mn_registered = true;

	fd = anon_inode_getfd("procvisor-vcpu", &pv_vcpu_fops, v, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		ret = fd;
		goto fail;
	}
	return fd;
fail:
	pv_vcpu_free(v);
	pv_vmx_put();
	return ret;
}

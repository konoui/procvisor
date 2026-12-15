// SPDX-License-Identifier: GPL-2.0
/* procvisor: /dev/procvisor and module entry points. */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/capability.h>
#include <linux/uaccess.h>

#include "pv.h"
#include "pv_vm.h"

static long pv_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pv_status st;
	struct pv_test_run tr;
	long ret;

	if (!capable(CAP_SYS_ADMIN))
		return -EPERM;

	switch (cmd) {
	case PV_IOC_VMX_ENABLE:
		return pv_vmx_enable();
	case PV_IOC_VMX_DISABLE:
		return pv_vmx_disable();
	case PV_IOC_STATUS:
		pv_vmx_status(&st);
		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;
	case PV_IOC_CREATE_VM:
		return pv_vm_create();
	case PV_IOC_XOM_LOG:
		return pv_xom_read_log((struct pv_xom_log __user *)arg);
	case PV_IOC_TEST_RUN:
		if (copy_from_user(&tr, (void __user *)arg, sizeof(tr)))
			return -EFAULT;
		ret = pv_test_run(&tr);
		if (ret)
			return ret;
		if (copy_to_user((void __user *)arg, &tr, sizeof(tr)))
			return -EFAULT;
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations pv_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = pv_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice pv_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = PV_NAME,
	.fops = &pv_fops,
};

static int __init pv_init(void)
{
	int ret;

	ret = pv_vmx_init();
	if (ret) {
		pr_err(PV_NAME ": VMX init failed: %d\n", ret);
		return ret;
	}

	ret = pv_xom_init();
	if (ret) {
		pv_vmx_exit();
		return ret;
	}

	ret = pv_proc_init();
	if (ret) {
		pv_xom_exit();
		pv_vmx_exit();
		return ret;
	}

	ret = misc_register(&pv_misc);
	if (ret) {
		pv_proc_exit();
		pv_xom_exit();
		pv_vmx_exit();
		return ret;
	}

	pr_info(PV_NAME ": loaded\n");
	return 0;
}

static void __exit pv_exit(void)
{
	misc_deregister(&pv_misc);
	pv_proc_exit();
	pv_xom_exit();
	pv_vmx_exit();
	pr_info(PV_NAME ": unloaded\n");
}

module_init(pv_init);
module_exit(pv_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("procvisor: process-level thin hypervisor");

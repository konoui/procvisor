# Out-of-tree build for the running kernel (run on the x86 target, not on macOS).
#
# PV_MODNAME: name of the procvisor module. On recent kernels (7.0 confirmed)
# cr4_update_irqsoff() and cpu_emergency_{,un}register_virt_callback() are
# exported only to modules named kvm, kvm-amd or kvm-intel, so procvisor is
# built as "kvm-intel" by default. It cannot be loaded together with the real
# kvm_intel. On kernels without that restriction, PV_MODNAME=pv also works.
PV_MODNAME ?= kvm-intel

obj-m := pv_probe.o $(PV_MODNAME).o
$(PV_MODNAME)-y := pv_main.o pv_vmx.o pv_vmcs.o pv_testrun.o pv_vm.o pv_vcpu.o pv_relay.o pv_proc.o pv_signal.o pv_xom.o pv_ept.o pv_vmenter.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) PV_MODNAME=$(PV_MODNAME) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) PV_MODNAME=$(PV_MODNAME) clean

.PHONY: all clean

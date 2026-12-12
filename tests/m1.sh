#!/bin/bash
# M1: per-CPU VMXON/VMXOFF. Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
NCPU=$(nproc)

# CR4.VMXE must be clear on every CPU once procvisor has let go.
vmxe_clear() {
	dmesg -C
	insmod kmod/pv_probe.ko
	rmmod pv_probe
	dmesg | grep 'pv_probe: CR4.VMXE'
	dmesg | grep -q 'pv_probe: CR4.VMXE already set on 0 of'
}

step build
make -C kmod
make -C tools
vmxe_clear

step load
insmod $KO
$PVCTL expect 0 "$NCPU"

step on-off
$PVCTL on
$PVCTL expect "$NCPU" "$NCPU"
$PVCTL off
$PVCTL expect 0 "$NCPU"
vmxe_clear

step cycle
$PVCTL cycle 1000

if [ "$NCPU" -ge 2 ] && [ -w /sys/devices/system/cpu/cpu1/online ]; then
	step hotplug
	$PVCTL on
	echo 0 > /sys/devices/system/cpu/cpu1/online
	$PVCTL expect $((NCPU - 1)) $((NCPU - 1))
	echo 1 > /sys/devices/system/cpu/cpu1/online
	$PVCTL expect "$NCPU" "$NCPU"
	$PVCTL off
	$PVCTL expect 0 "$NCPU"
fi

step rmmod-while-on
$PVCTL on
rmmod $MOD
vmxe_clear

step reload
insmod $KO
$PVCTL cycle 10
rmmod $MOD
vmxe_clear

step done
dmesg | grep -e procvisor -e pv_probe | tail -n 20 || true

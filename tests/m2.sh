#!/bin/bash
# M2: enter a built-in guest from the calling thread and come back via VMCALL.
# Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
NCPU=$(nproc)

vmxe_clear() {
	dmesg -C
	insmod kmod/pv_probe.ko
	rmmod pv_probe
	dmesg | grep -q 'pv_probe: CR4.VMXE already set on 0 of'
}

step build
make -C kmod
make -C tools

step load
insmod $KO

step refuse-when-off
if $PVCTL testrun 1; then echo "testrun must fail while VMX is off"; false; fi

step on
$PVCTL on
$PVCTL expect "$NCPU" "$NCPU"

step testrun-1
$PVCTL testrun 1

step testrun-1000
$PVCTL testrun 1000

step testrun-100000
$PVCTL testrun 100000

step testrun-each-cpu
for c in $(seq 0 $((NCPU - 1))); do
	taskset -c "$c" $PVCTL testrun 10000
done

step testrun-parallel
pids=()
for c in $(seq 0 $((NCPU - 1))); do
	taskset -c "$c" $PVCTL testrun 20000 & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done

step off-and-unload
$PVCTL off
rmmod $MOD
vmxe_clear

step done
dmesg | grep -e procvisor | tail -n 20 || true

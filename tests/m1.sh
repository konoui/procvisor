#!/bin/bash
# M1: per-CPU VMXON/VMXOFF. Runs as root on the target, from the repo root.
set -Eeuo pipefail
. tests/lib.sh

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

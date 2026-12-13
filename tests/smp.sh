#!/bin/bash
# Several vCPUs of one process on one VM. Runs as root on the target, from the
# repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
T=tools/smp_test
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel

step build
make -C kmod
make -C tools

step load
if grep -q "^$MOD " /proc/modules; then rmmod $MOD; fi
insmod $KO
$PVCTL on

step smp-all
timeout 120 $T all

step smp-parallel
timeout 120 $T all > /tmp/smp-a.log 2>&1 & a=$!
timeout 120 $T all > /tmp/smp-b.log 2>&1 & b=$!
wait $a || { cat /tmp/smp-a.log; false; }
wait $b || { cat /tmp/smp-b.log; false; }
grep -h PV_SMP /tmp/smp-a.log /tmp/smp-b.log

step smp-kill
for i in 1 2 3 4 5; do
	$T spin & p=$!
	sleep 0.5
	kill -9 $p
	wait $p 2>/dev/null || true
done

step off-and-unload
$PVCTL off
rmmod $MOD

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup'; then
	false
fi

step done

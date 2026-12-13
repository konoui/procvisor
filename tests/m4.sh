#!/bin/bash
# M4: EPT follows the process's page tables through an mmu_notifier; no page
# is pinned. Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
# Free memory including the per-CPU free lists, which MemFree leaves out and
# which hold 100+ MiB right after a large process exits.
free_mb() {
	sync; echo 3 > /proc/sys/vm/drop_caches; sleep 1
	local free pcp
	free=$(awk '/^MemFree/ { print $2 }' /proc/meminfo)
	pcp=$(awk '$1 == "count:" { n += $2 } END { print n * 4 }' /proc/zoneinfo)
	echo "MemFree $((free / 1024)) MiB + pcp $((pcp / 1024)) MiB" >&2
	echo $(((free + pcp) / 1024))
}

step build
make -C kmod
make -C tools

step load
if grep -q "^$MOD " /proc/modules; then rmmod $MOD; fi
insmod $KO
$PVCTL on

step m3-regression
tools/m3_test all

step m4-all
timeout 120 tools/m4_test all

step m4-parallel
timeout 120 tools/m4_test all > /tmp/m4-a.log 2>&1 & a=$!
timeout 120 tools/m4_test all > /tmp/m4-b.log 2>&1 & b=$!
wait $a || { cat /tmp/m4-a.log; false; }
wait $b || { cat /tmp/m4-b.log; false; }
grep -h PV_M4 /tmp/m4-a.log /tmp/m4-b.log

step no-page-leak
before=$(free_mb)
for i in 1 2 3 4; do timeout 120 tools/m4_test touch 1024; done
for i in $(seq 1 100); do tools/m3_test quick; done
after=$(free_mb)
echo "free before $before MiB, after 4 x 1 GiB and 100 vCPUs $after MiB"
[ $((before - after)) -lt 40 ]

step kill-during-race
for i in 1 2 3 4 5; do
	tools/m4_test race 10 > /dev/null 2>&1 & p=$!
	sleep 0.7
	kill -9 $p
	wait $p 2>/dev/null || true
done

step hotplug-during-race
timeout 60 tools/m4_test race 8 > /tmp/m4-hp.log 2>&1 & p=$!
for i in 1 2 3 4 5; do
	echo 0 > /sys/devices/system/cpu/cpu1/online; sleep 0.5
	echo 1 > /sys/devices/system/cpu/cpu1/online; sleep 0.5
done
wait $p || { cat /tmp/m4-hp.log; false; }
cat /tmp/m4-hp.log
$PVCTL expect "$(nproc)" "$(nproc)"

step off-and-unload
$PVCTL off
rmmod $MOD

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|bad page|Bad page'; then
	false
fi

step done

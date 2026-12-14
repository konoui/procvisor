#!/bin/bash
# Code shuffling and execute-only memory against a vulnerable program, see
# demo/. Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

step build
make -C kmod
make -C tools
make -C runtime
make -C demo

step load
dmesg -C
insmod kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
tools/pvctl on

step refused
rc=0; runtime/pv-run --shuffle /usr/sbin/ldconfig.real -p || rc=$?; [ $rc = 126 ]
rc=0; runtime/pv-run --shuffle /bin/true || rc=$?; [ $rc = 126 ]

step attacks
python3 demo/attack.py "${RUNS:-100}"

step off-and-unload
tools/pvctl off
rmmod kvm_intel

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup'; then
	false
fi
step done

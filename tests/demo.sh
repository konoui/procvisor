#!/bin/bash
# Code shuffling and execute-only memory against a vulnerable program, see
# demo/. Runs as root on the target, from the repo root.
set -Eeuo pipefail
. tests/lib.sh

step build
make -C kmod
make -C tools
make -C runtime
make -C demo

step load
dmesg -C
insmod $KO
$PVCTL on

step refused
rc=0; runtime/pv-run --shuffle /usr/sbin/ldconfig.real -p || rc=$?; [ $rc = 126 ]
rc=0; runtime/pv-run --shuffle /bin/true || rc=$?; [ $rc = 126 ]

step attacks
python3 demo/attack.py "${RUNS:-100}"

step off-and-unload
$PVCTL off
rmmod $MOD

dmesg_clean
step done

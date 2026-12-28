#!/bin/bash
# M3: the process's own code runs in a vCPU; system calls are relayed.
# Runs as root on the target, from the repo root.
set -Eeuo pipefail
. tests/lib.sh

T=tools/m3_test

step build
make -C kmod
make -C tools

step load
lsmod | grep -q "^$MOD " && rmmod $MOD
insmod $KO
$PVCTL on

step m2-smoke
$PVCTL testrun 1000

step m3-all
$T all

step m3-exit
rc=0; $T exit 7 || rc=$?
echo "exit status $rc"; [ "$rc" = 7 ]

step m3-parallel
$T all > /tmp/m3-a.log 2>&1 & a=$!
$T all > /tmp/m3-b.log 2>&1 & b=$!
wait $a; wait $b
grep -h -e PV_M3 -e FAIL /tmp/m3-a.log /tmp/m3-b.log

step m3-kill
$T spin & p=$!
sleep 1
kill -9 $p
wait $p 2>/dev/null || true

step m3-churn
for i in $(seq 1 50); do $T quick; done

step busy-while-vcpu
$T spin & p=$!
sleep 0.5
if $PVCTL off; then echo "off must fail while a vCPU exists"; kill -9 $p; false; fi
kill -9 $p; wait $p 2>/dev/null || true

step off-and-unload
$PVCTL off
rmmod $MOD

dmesg_clean

step done

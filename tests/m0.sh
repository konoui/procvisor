#!/bin/bash
# M0: VMX/EPT capability report. Runs as root on the target, from the repo root.
set -euo pipefail
make -C kmod
insmod kmod/pv_probe.ko
dmesg | grep pv_probe
rmmod pv_probe
dmesg | grep -q 'pv_probe: verdict: OK'

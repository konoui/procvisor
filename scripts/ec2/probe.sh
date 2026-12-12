#!/bin/bash
# Copy kmod/ to the instance, build pv_probe and print its report.
# Usage: scripts/ec2/probe.sh ubuntu@<host>
set -euo pipefail
HOST=${1:?usage: probe.sh user@host}
ROOT=$(cd "$(dirname "$0")/../.." && pwd)

rsync -az --delete --exclude '*.o' --exclude '*.ko' "$ROOT/kmod/" "$HOST:procvisor/kmod/"
ssh "$HOST" 'set -e
  cd procvisor/kmod && make
  sudo rmmod pv_probe 2>/dev/null || true
  sudo insmod pv_probe.ko
  sudo dmesg | grep pv_probe | tail -n 20
  sudo rmmod pv_probe'

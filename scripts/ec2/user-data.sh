#!/bin/bash
# cloud-init user data for a procvisor dev instance (Ubuntu 24.04).
set -euxo pipefail

# procvisor does its own VMXON: keep KVM from owning VMX.
cat > /etc/modprobe.d/procvisor-no-kvm.conf <<'CONF'
blacklist kvm_intel
blacklist kvm
CONF
modprobe -r kvm_intel kvm || true

apt-get update
DEBIAN_FRONTEND=noninteractive apt-get install -y \
  build-essential "linux-headers-$(uname -r)" msr-tools gdb rsync

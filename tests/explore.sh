#!/bin/bash
# Survey the target kernel for ways to get execute-only guest memory. Read-only.
set -uo pipefail
H=/usr/src/linux-headers-$(uname -r)
for f in "$H/include/uapi/linux/kvm.h" /usr/include/linux/kvm.h; do
	[ -f "$f" ] || continue
	echo "== $f"
	grep -n -E 'MEMORY_ATTRIBUTE|KVM_MEM_READONLY|KVM_MEM_[A-Z_]+|CAP_MEMORY_ATTRIBUTES|EXEC|NO_READ|_RWX' "$f" | head -n 40
done
echo "== kvm exports mentioning attributes"
grep -E 'memory_attributes|mem_attr' "$H/Module.symvers" | head

# Common to the tests, which source it from the repo root after "set -Eeuo pipefail".
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
RUN=$PWD/runtime/pv-run
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
NCPU=$(nproc)

fails=0
check() { # NAME OK DETAIL
	printf 'PV_CHECK %-24s %s %s\n' "$1" "$([ "$2" = 1 ] && echo 'ok  ' || echo FAIL)" "$3"
	[ "$2" = 1 ] || fails=$((fails + 1))
}

XOM_MODES="off enforce"
same() { # NAME CMD...: as without pv-run, in each of $XOM_MODES
	local name=$1 m a b ok; shift
	for m in $XOM_MODES; do
		a=0 b=0 ok=0
		"$@" < /etc/services > /tmp/pv-a.out 2>&1 || a=$?
		timeout 60 "$RUN" --xom=$m "$@" < /etc/services > /tmp/pv-b.out 2>&1 || b=$?
		[ $a = $b ] && cmp -s /tmp/pv-a.out /tmp/pv-b.out && ok=1
		check "$name-$m" $ok "status $b, natively $a, $(stat -c %s /tmp/pv-b.out) bytes"
		[ $ok = 1 ] || diff /tmp/pv-a.out /tmp/pv-b.out | head -5 || true
	done
}

# CR4.VMXE must be clear on every CPU once procvisor has let go.
vmxe_clear() {
	dmesg -C
	insmod kmod/pv_probe.ko
	rmmod pv_probe
	dmesg | grep 'pv_probe: CR4.VMXE'
	dmesg | grep -q 'pv_probe: CR4.VMXE already set on 0 of'
}

dmesg_clean() { # [PATTERN]: what else must not be there
	step dmesg-clean
	if dmesg | grep -E -e "WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup${1:+|$1}"; then
		false
	fi
}

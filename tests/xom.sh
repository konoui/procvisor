#!/bin/bash
# Execute-only memory: programs that do not read their code run unchanged with
# --xom=enforce, reading code ends the program, and --xom=log lists the reads.
# Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
RUN=$PWD/runtime/pv-run
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
export LC_ALL=C

fails=0
check() { # NAME OK DETAIL
	printf 'PV_CHECK %-24s %s %s\n' "$1" "$([ "$2" = 1 ] && echo 'ok  ' || echo FAIL)" "$3"
	[ "$2" = 1 ] || fails=$((fails + 1))
}

same() { # NAME CMD...: as without pv-run
	local name=$1 a=0 b=0 ok=0; shift
	"$@" < /etc/services > /tmp/xom-a.out 2>&1 || a=$?
	timeout 60 "$RUN" --xom=enforce "$@" < /etc/services > /tmp/xom-b.out 2>&1 || b=$?
	[ $a = $b ] && cmp -s /tmp/xom-a.out /tmp/xom-b.out && ok=1
	check "$name" $ok "status $b, natively $a"
}

ends() { # NAME MODE ARG STATUS [PATTERN]: xom_test ARG; PATTERN is for dmesg
	local rc=0 ok=0
	dmesg -C
	timeout 60 "$RUN" --xom="$2" tools/xom_test "$3" > /dev/null 2>&1 || rc=$?
	[ $rc = "$4" ] && { [ -z "${5:-}" ] || dmesg | grep -q "guest stopped: $5 "; } && ok=1
	check "$1" $ok "status $rc"
}

step build
make -C kmod
make -C tools
make -C runtime

step load
dmesg -C
insmod $KO
$PVCTL on

step basics
for m in log enforce; do
	"$RUN" --xom=$m tools/xom_test all || fails=$((fails + 1))
done

step violations
ends read-code            enforce read       139 "exit 8"
ends write-code           enforce write      139 "exit 8"
ends read-own-mmap        enforce read-mmap  139 "exit 8"
ends exec-after-prot-none enforce exec-none  139 "exit 4"
ends exec-after-mremap    enforce exec-moved 139 "exit 4"
# Fetches fail right at the address that was called.
ends exec-vdso            enforce exec-vdso  139 'exit 4 .*addr \(0x[0-9a-f]*000\) rip \1'
ends exec-relay-loop      enforce exec-loop  139 'exit 4 .*addr \(0x[0-9a-f]*000\) rip \1'
ends write-code-log       log     write      139 "exit 8"
$PVCTL xomlog > /dev/null
ends read-code-log        log     read       0
$PVCTL xomlog > /tmp/xom.log
n=$(grep -c '^xom_test 1 xom_test+.* reads xom_test+' /tmp/xom.log || true)
check log-lists-the-reads $([ "$n" = 8 ] && echo 1 || echo 0) "$n of 8 bytes"

step programs
same true /bin/true
same ls ls -l /usr/bin
same sort sort -r
same awk awk '{ n += length($0) } END { print n }'
same gzip gzip -9nc
same static-ldconfig /usr/sbin/ldconfig.real -p
same perl perl -e 'print join(",", map { $_ * 2 } 1 .. 9), sprintf("%.3f", sin(1)), "\n"'
same python python3 -c 'import math, json, re, zlib; print(math.sin(1), json.dumps([1]), re.sub("a+", "b", "caat"), zlib.crc32(b"x"))'
same ctypes python3 -c 'import ctypes; F = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int); print(F(lambda x: x + 1)(41))'

step known-to-read-code
# libcrypto's assembler keeps constant tables in .text.
rc=0; "$RUN" --xom=enforce sha256sum /etc/services > /dev/null 2>&1 || rc=$?
echo "sha256sum with enforce: status $rc"
$PVCTL xomlog | awk '{ split($3, a, "+"); split($5, b, "+"); print a[1], "reads", b[1] }' | sort | uniq -c

step off-and-unload
$PVCTL off
rmmod $MOD

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup'; then
	false
fi

echo "PV_XOM $([ $fails = 0 ] && echo ok || echo FAIL) ($fails failures)"
step done
[ $fails = 0 ]

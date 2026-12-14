#!/bin/bash
# pv-run: ordinary programs inside the VM, and a program that attacks the
# host side. Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
RUN=$PWD/runtime/pv-run
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
export LC_ALL=C

# same NAME CMD...: same output and exit status as without pv-run.
fails=0
same() {
	local name=$1 a=0 b=0; shift
	"$@" < /etc/services > /tmp/run-a.out 2> /tmp/run-a.err || a=$?
	timeout 60 "$RUN" "$@" < /etc/services > /tmp/run-b.out 2> /tmp/run-b.err || b=$?
	if [ $a = $b ] && cmp -s /tmp/run-a.out /tmp/run-b.out && cmp -s /tmp/run-a.err /tmp/run-b.err; then
		printf 'PV_CHECK %-24s ok   status %d, %d bytes\n' "$name" $b "$(stat -c %s /tmp/run-b.out)"
	else
		printf 'PV_CHECK %-24s FAIL status %d, natively %d\n' "$name" $b $a
		diff <(head -c 2000 /tmp/run-a.out) <(head -c 2000 /tmp/run-b.out) | head -5 || true
		head -5 /tmp/run-b.err
		fails=$((fails + 1))
	fi
}

# dies NAME STATUS ARG [PATTERN]: rt_test ARG ends with that status; PATTERN
# must be in what the module says about it.
dies() {
	local rc=0
	timeout 60 "$RUN" tools/rt_test "$3" > /dev/null 2>&1 || rc=$?
	dmesg | grep 'rt_test.*guest stopped' | tail -1 > /tmp/run.out
	if [ $rc = "$2" ] && grep -q -e "${4:-guest stopped}" /tmp/run.out; then
		printf 'PV_CHECK %-24s ok   status %d\n' "$1" $rc
	else
		printf 'PV_CHECK %-24s FAIL status %d, want %d\n' "$1" $rc "$2"; cat /tmp/run.out
		fails=$((fails + 1))
	fi
}

step build
make -C kmod
make -C tools
make -C runtime

step load
if grep -q "^$MOD " /proc/modules; then rmmod $MOD; fi
insmod $KO
$PVCTL on

step programs
same true /bin/true
same false false
same echo echo hello "a b" ''
same env env -i FOO=bar
same cat-stdin cat
same ls ls -l /usr/bin
same find find /etc -name '*.conf'
same sort sort -r
same grep grep -rn tcp /etc/services /etc/protocols
same awk awk '{ n += length($0) } END { print n }'
same sed sed -n 's/tcp/TCP/p'
same sha256 sha256sum /usr/bin/python3 /usr/lib/x86_64-linux-gnu/libc.so.6
same gzip gzip -9nc
same static-ldconfig /usr/sbin/ldconfig.real -p
same missing-file cat /nonexistent
same python python3 -c 'import sys, math, json, hashlib
print(sys.argv, math.sin(1), json.dumps({"a": [1, 2]}))
print(hashlib.sha256(b"x" * 10**7).hexdigest(), sum(i * i for i in range(10**6)))
open("/tmp/run-py", "w").write("ok"); print(open("/tmp/run-py").read()); sys.exit(3)' arg
same cmdline cat /proc/self/cmdline /proc/self/comm
same perl perl -e 'my %h; $h{$_ % 97}++ for 1..200000; print join(",", map { $h{$_} } sort keys %h), "\n"'

step attack
timeout 60 "$RUN" tools/rt_test all || fails=$((fails + 1))
timeout 60 "$RUN" tools/rt_test_static all | grep -e FAIL -e PV_RT || fails=$((fails + 1))

step crashes
dies write-relay-loop 139 write "exit 4 "
dies null-pointer 139 null
dies illegal-instruction 132 ud2
dies divide-by-zero 136 div
dies stack-overflow 139 stack

step signals
"$RUN" tools/rt_test spin & p=$!
sleep 0.5; kill -STOP $p; sleep 0.2; grep State /proc/$p/status; kill -CONT $p
sleep 0.5; kill -INT $p; kill -TERM $p
rc=0; wait $p || rc=$?
echo "killed: status $rc"; [ $rc = 143 ] || [ $rc = 130 ]

# Stopped and continued inside a relayed system call: the kernel restarts it.
t0=$(date +%s%N)
"$RUN" /usr/bin/sleep 1 & p=$!
sleep 0.3; kill -STOP $p; sleep 0.2; kill -CONT $p
wait $p
ms=$((($(date +%s%N) - t0) / 1000000))
echo "sleep 1 took $ms ms"; [ $ms -ge 1000 ] && [ $ms -lt 1500 ]

step errors
rc=0; "$RUN" no-such-program || rc=$?; [ $rc = 127 ]
rc=0; "$RUN" /etc/passwd || rc=$?; [ $rc = 126 ]

step speed
t0=$(date +%s%N); for i in $(seq 20); do /bin/true; done
t1=$(date +%s%N); for i in $(seq 20); do "$RUN" /bin/true; done
t2=$(date +%s%N)
echo "PV_PERF start and exit of true: native $(((t1 - t0) / 20000)) us, pv-run $(((t2 - t1) / 20000)) us"

step off-and-unload
$PVCTL off
rmmod $MOD

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup'; then
	false
fi

echo "PV_RUN $([ $fails = 0 ] && echo ok || echo FAIL) ($fails failures)"
step done
[ $fails = 0 ]

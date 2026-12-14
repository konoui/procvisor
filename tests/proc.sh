#!/bin/bash
# Processes started by a program in the VM are in a VM, too: fork, exec, shells.
# Runs as root on the target, from the repo root.
set -Eeuo pipefail
STEP=init
trap 'echo "PV_FAIL step=$STEP line=$LINENO"' ERR
step() { STEP=$1; echo "PV_STEP $1"; }

PVCTL=tools/pvctl
RUN=$PWD/runtime/pv-run
TEST=$PWD/tools/proc_test
KO=kmod/kvm-intel.ko   # see PV_MODNAME in kmod/Makefile
MOD=kvm_intel
export LC_ALL=C TEST

fails=0
check() { # NAME OK DETAIL
	printf 'PV_CHECK %-24s %s %s\n' "$1" "$([ "$2" = 1 ] && echo 'ok  ' || echo FAIL)" "$3"
	[ "$2" = 1 ] || fails=$((fails + 1))
}

same() { # NAME CMD...: as without pv-run, with and without XoM
	local name=$1 m a b ok; shift
	for m in off enforce; do
		a=0 b=0 ok=0
		"$@" < /etc/services > /tmp/proc-a.out 2>&1 || a=$?
		timeout 60 "$RUN" --xom=$m "$@" < /etc/services > /tmp/proc-b.out 2>&1 || b=$?
		[ $a = $b ] && cmp -s /tmp/proc-a.out /tmp/proc-b.out && ok=1
		check "$name-$m" $ok "status $b, natively $a, $(stat -c %s /tmp/proc-b.out) bytes"
		[ $ok = 1 ] || diff /tmp/proc-a.out /tmp/proc-b.out | head -5 || true
	done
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
for m in off enforce; do
	timeout 120 "$RUN" --xom=$m tools/proc_test all || fails=$((fails + 1))
done

step identity
cat > /tmp/pv_script << EOF
#!$TEST ident
EOF
chmod +x /tmp/pv_script
same ident sh -c '"$TEST" ident a "b c" ""; exec "$TEST" ident'
same script sh -c '/tmp/pv_script x; cd /tmp; ./pv_script y; PATH=/tmp:$PATH pv_script z'

step programs
same pipeline sh -c 'ls /usr/bin | sort -r | head -5; echo $?'
same substitution bash -c 'for i in $(seq 20); do echo "$i: $(echo $((i * i)) | tr 0-9 a-j)"; done'
same background bash -c 'for i in 1 2 3; do (sleep 0.$i; echo $i) & done; wait; echo done'
same dash-wait dash -c 'for i in 1 2 3; do (sleep 0.$i; echo $i) & done; wait; echo done'
same find-exec sh -c 'find /etc -maxdepth 1 -name "*.conf" -exec wc -c {} \; | sort'
same xargs sh -c 'seq 200 | xargs -n 10 -P 4 echo | sort'
same gcc sh -c 'cd /tmp; echo "int main(void) { return 7; }" > pv_c.c; gcc -O2 -o pv_c pv_c.c && ./pv_c; echo $?'
same make sh -c 'cd /tmp; printf "a: b\n\t@echo a; cat b | wc -c\nb:\n\t@seq 9 > b\n" > pv_mk; make -B -f pv_mk'
same tar sh -c 'tar czf - /etc/ssh 2> /dev/null | tar tzf - | sort'
same python-subprocess python3 -c 'import subprocess as s; print(s.run("echo $((6*7)); exit 5", shell=True, capture_output=True)); print(s.check_output(["wc", "-c", "/etc/services"]))'
same perl-system perl -e 'print `echo hi`; system("exit 2"); print $? >> 8, "\n"'
same apt-cache apt-cache show bash
same not-found sh -c 'no-such-command; echo $?; /etc/passwd; echo $?'

step everything-inside
# One VM per process: ask each process of a tree.
n=$("$RUN" --xom=enforce bash -c '
	for i in 1 2 3 4; do (bash -c "$TEST inside xom && echo in" | cat) & done; wait' | grep -c '^in$')
check process-tree $([ "$n" = 4 ] && echo 1 || echo 0) "$n of 4"
rc=0; "$TEST" inside || rc=$?
check not-the-host $([ $rc = 1 ] && echo 1 || echo 0) "natively status $rc"
rc=0; "$RUN" --xom=enforce sh -c 'tools/xom_test read' > /dev/null 2>&1 || rc=$?
check read-code-in-child $([ $rc = 139 ] && echo 1 || echo 0) "status $rc"

step speed
t0=$(date +%s%N); bash -c 'for i in $(seq 100); do (:); done'
t1=$(date +%s%N); "$RUN" bash -c 'for i in $(seq 100); do (:); done'
t2=$(date +%s%N); bash -c 'for i in $(seq 100); do /bin/true; done'
t3=$(date +%s%N); "$RUN" bash -c 'for i in $(seq 100); do /bin/true; done'
t4=$(date +%s%N)
echo "PV_PERF fork: native $(((t1 - t0) / 100000)) us, pv-run $(((t2 - t1) / 100000)) us"
echo "PV_PERF fork and exec: native $(((t3 - t2) / 100000)) us, pv-run $(((t4 - t3) / 100000)) us"

step off-and-unload
$PVCTL off
rmmod $MOD

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup|cannot set up the child'; then
	false
fi

echo "PV_PROCESSES $([ $fails = 0 ] && echo ok || echo FAIL) ($fails failures)"
step done
[ $fails = 0 ]

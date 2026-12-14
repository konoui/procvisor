#!/bin/bash
# Signal handlers run in the VM. Runs as root on the target, from the repo root.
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

same() { # NAME CMD...: as without pv-run, with and without XoM
	local name=$1 m a b ok; shift
	for m in off enforce; do
		a=0 b=0 ok=0
		"$@" < /etc/services > /tmp/sig-a.out 2>&1 || a=$?
		timeout 60 "$RUN" --xom=$m "$@" < /etc/services > /tmp/sig-b.out 2>&1 || b=$?
		[ $a = $b ] && cmp -s /tmp/sig-a.out /tmp/sig-b.out && ok=1
		check "$name-$m" $ok "status $b, natively $a, $(stat -c %s /tmp/sig-b.out) bytes"
		[ $ok = 1 ] || diff /tmp/sig-a.out /tmp/sig-b.out | head -5 || true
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

step the-test-itself
timeout 60 tools/sig_test native > /tmp/sig.out || { cat /tmp/sig.out; false; }

step basics
for m in off log enforce; do
	timeout 60 "$RUN" --xom=$m tools/sig_test || fails=$((fails + 1))
done

step not-survivable
for t in xom forge; do
	rc=0; timeout 10 "$RUN" --xom=enforce tools/sig_test $t > /dev/null 2>&1 || rc=$?
	check $t $([ $rc = 139 ] && echo 1 || echo 0) "status $rc"
done

step programs
same trap-dash dash -c 'trap "echo usr1" USR1; kill -USR1 $$; trap "echo bye" EXIT; echo end'
same trap-bash bash -c 'trap "echo term; exit 7" TERM; (sleep 0.2; kill -TERM $$) & while :; do sleep 0.05; done'
same wait-dash dash -c '(sleep 0.2; exit 4) & wait $!; echo $?'
same timeout timeout 0.3 sleep 5
same timeout-trap timeout 0.3 bash -c 'trap "echo got it; exit 3" TERM; while :; do sleep 0.05; done'
same python-alarm python3 -c '
import signal, time
signal.signal(signal.SIGALRM, lambda s, f: print("alarm", s))
signal.setitimer(signal.ITIMER_REAL, 0.1, 0.1)
t = time.time()
while time.time() < t + 0.35: sum(range(1000))
signal.setitimer(signal.ITIMER_REAL, 0)
try: signal.raise_signal(signal.SIGINT)
except KeyboardInterrupt: print("interrupted")'
same perl-alarm perl -e '$SIG{ALRM} = sub { die "alarm\n" }; alarm 1; eval { select(undef, undef, undef, 5) }; print $@'
same xz sh -c 'xz -T1 -c | xz -dc'
same sigpipe bash -c 'yes | head -2; echo ${PIPESTATUS[0]}'

step orphans
# The parent ends while the child is still being set up with its vCPU.
for i in $(seq 100); do
	"$RUN" dash -c 'trap : USR1; (kill -USR1 $$; :) & (:) & exit 0' 2> /dev/null
done

step speed
"$RUN" python3 -c '
import os, signal, time
signal.signal(signal.SIGUSR1, lambda s, f: None)
def run(f, n=20000):
    t = time.perf_counter()
    for i in range(n): f()
    return (time.perf_counter() - t) / n * 1e6
pid = os.getpid()
signal.pthread_sigmask(signal.SIG_BLOCK, [signal.SIGUSR2])
a = run(lambda: os.kill(pid, 0)); b = run(lambda: os.kill(pid, signal.SIGUSR1))
print("PV_PERF kill %.1f us, with a handler %.1f us" % (a, b))'

step off-and-unload
$PVCTL off
rmmod $MOD

step dmesg-clean
if dmesg | grep -E -e 'WARNING|BUG:|Oops|general protection|refcount_t|[Bb]ad page|lockup|cannot set up the child'; then
	false
fi

echo "PV_SIGNALS $([ $fails = 0 ] && echo ok || echo FAIL) ($fails failures)"
step done
[ $fails = 0 ]

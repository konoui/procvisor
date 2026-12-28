#!/bin/bash
# Threads run in the VM. Runs as root on the target, from the repo root.
set -Eeuo pipefail
. tests/lib.sh

export LC_ALL=C

step build
make -C kmod
make -C tools
make -C runtime

step load
dmesg -C
insmod $KO
$PVCTL on

step the-test-itself
timeout 60 tools/thr_test native > /tmp/thr.out || { cat /tmp/thr.out; false; }

step basics
for m in off log enforce; do
	timeout 100 "$RUN" --xom=$m tools/thr_test || fails=$((fails + 1))
done

step ends
ends() { # MODE STATUS
	local rc=0
	timeout 20 "$RUN" --xom=enforce tools/thr_test $1 > /dev/null 2>&1 || rc=$?
	[ $rc = $2 ]
}
for t in "xom 139" "crash 139" "leader 5" "exec 6" "execs 6"; do
	n=0
	echo "pv-case end-${t% *}" > /dev/kmsg
	for i in $(seq 20); do if ends $t; then n=$((n + 1)); fi; done
	check "end-${t% *}" $([ $n = 20 ] && echo 1 || echo 0) "$n of 20 with status ${t#* }"
done
for sig in TERM KILL; do
	n=0
	echo "pv-case killed-$sig" > /dev/kmsg
	for i in $(seq 10); do
		"$RUN" tools/thr_test spin & p=$!
		sleep 0.1; kill -STOP $p; kill -CONT $p; kill -$sig $p
		rc=0; wait $p 2> /dev/null || rc=$?
		if [ $rc = $((128 + $(kill -l $sig))) ]; then n=$((n + 1)); fi
	done
	check "killed-$sig" $([ $n = 10 ] && echo 1 || echo 0) "$n of 10"
done

step programs
head -c 30000000 /usr/lib/x86_64-linux-gnu/libLLVM*.so* /usr/bin/python3 /usr/bin/gcc 2> /dev/null | head -c 30000000 > /tmp/thr-data || true
same xz-threads sh -c 'xz -0 -T4 --block-size=1MiB -c /tmp/thr-data | cksum'
same sort-parallel sh -c 'od -An -v -tx1 /tmp/thr-data | head -300000 | sort --parallel=4 -S 50M | cksum'
same python-pool python3 -c '
from concurrent.futures import ThreadPoolExecutor
import threading, queue, subprocess, zlib
with ThreadPoolExecutor(8) as p:
    print(sum(p.map(lambda i: zlib.crc32(bytes(100000) + str(i).encode()), range(400))))
    print(list(p.map(lambda i: subprocess.run(["echo", str(i)], capture_output=True).stdout, range(12))))'
same python-server python3 -c '
import socket, socketserver, threading
class H(socketserver.StreamRequestHandler):
    def handle(self): self.wfile.write(self.rfile.readline().upper())
s = socketserver.ThreadingTCPServer(("127.0.0.1", 0), H)
threading.Thread(target=s.serve_forever, daemon=True).start()
out = []
def get(n):
    for i in range(20):
        with socket.create_connection(s.server_address) as c:
            c.sendall(b"hello %d %d\n" % (n, i)); out.append(c.makefile().readline())
ts = [threading.Thread(target=get, args=(n,)) for n in range(6)]
[t.start() for t in ts]; [t.join() for t in ts]
print(len(out), len(set(out))); s.shutdown()'
same git sh -c 'd=$(mktemp -d); cd $d; git init -q . 2> /dev/null; cp -r /etc/ssh /etc/apt . ; git add . ; git -c user.name=a -c user.email=a@b commit -qm x; git gc -q; git fsck 2>&1 | head -3; git ls-files -s | cksum'

step speed
for w in "" "$RUN"; do
	for n in 1 2; do
		t0=$(date +%s%N); $w xz -1 -T$n --block-size=1MiB -c /tmp/thr-data > /dev/null
		echo "PV_PERF xz -T$n ${w:+under }${w##*/}: $((($(date +%s%N) - t0) / 1000000)) ms"
	done
done

step off-and-unload
$PVCTL off
rmmod $MOD

dmesg_clean 'cannot set up the'

echo "PV_THREADS $([ $fails = 0 ] && echo ok || echo FAIL) ($fails failures)"
step done
[ $fails = 0 ]

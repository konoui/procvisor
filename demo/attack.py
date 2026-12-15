#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Attack demo/target, with and without code shuffling and execute-only memory.

The attacker has the program file and talks to the process through its pipes
only. To count as a success, the goal function must have run.
"""
import collections
import resource
import struct
import subprocess
import sys
import threading

RUN, TARGET = "runtime/pv-run", "demo/target"
SECRET, ADMIN = 0x5EC2E75EC2E7, 0xAD314AD314AD


class Elf:
    """What the attacker learns from the file."""

    def __init__(self, path):
        d = self.data = open(path, "rb").read()
        shoff, = struct.unpack_from("<Q", d, 40)
        num, = struct.unpack_from("<H", d, 60)
        sh = [struct.unpack_from("<IIQQQQIIQQ", d, shoff + 64 * i) for i in range(num)]
        self.sym, self.size, self.relocs = {}, {}, set()
        for s in sh:
            if s[1] == 1 and s[2] & 4:
                self.text, self.text_off, self.text_len, text = s[3], s[4], s[5], sh.index(s)
        for s in sh:
            if s[1] == 2:
                strs = sh[s[6]][4]
                for o in range(s[4], s[4] + s[5], 24):
                    name, _, _, _, value, size = struct.unpack_from("<IBBHQQ", d, o)
                    n = d[strs + name:d.index(b"\0", strs + name)].decode()
                    self.sym[n], self.size[n] = value, size
            if s[1] == 4 and not s[2] & 2 and s[7] == text:
                for o in range(s[4], s[4] + s[5], 24):
                    self.relocs.add(struct.unpack_from("<Q", d, o)[0])

    def code(self, name):
        o = self.text_off + self.sym[name] - self.text
        assert not any(self.sym[name] <= r < self.sym[name] + self.size[name]
                       for r in self.relocs)
        return self.data[o:o + self.size[name]]


class Gone(Exception):
    pass


class Target:
    def __init__(self, options):
        self.p = subprocess.Popen([RUN, *options, TARGET], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        # A wrong guess can land anywhere, e.g. in a read of an empty pipe.
        self.timer = threading.Timer(10, self.p.kill)
        self.timer.start()

    def ask(self, op, a=0, b=0):
        try:
            self.p.stdin.write(struct.pack("<QQQ", ord(op), a, b))
            self.p.stdin.flush()
        except BrokenPipeError:
            raise Gone
        head = self.p.stdout.read(16)
        if len(head) != 16:
            raise Gone
        status, n = struct.unpack("<qQ", head)
        return status, self.p.stdout.read(n)

    def call(self, state, func):
        self.ask("W", state, func)
        return self.ask("C", 0)[0]

    def end(self):
        self.timer.cancel()
        try:
            self.p.stdin.close()
        except BrokenPipeError:
            pass
        self.p.stdout.close()
        return self.p.wait()


def by_file(t, elf, state, base):
    return t.call(state, base + elf.sym["secret_action"]) == SECRET


def by_reading(op):
    def attack(t, elf, state, base):
        code = b""
        while len(code) < elf.text_len:
            status, part = t.ask(op, base + elf.text + len(code),
                                 min(4096, elf.text_len - len(code)))
            if status < 0:
                return False
            code += part
        at = code.find(elf.code("secret_action"))
        return at >= 0 and t.call(state, base + elf.text + at) == SECRET
    return attack


def by_pointer(t, elf, state, base):
    admin, = struct.unpack("<Q", t.ask("R", state + 8, 8)[1])
    return t.call(state, admin) == ADMIN


ATTACKS = [("file layout", by_file), ("read code", by_reading("R")),
           ("write(2) code", by_reading("K")), ("data pointer", by_pointer)]
CONFIGS = [("none", []), ("shuffle", ["--shuffle"]), ("xom", ["--xom=enforce"]),
           ("both", ["--shuffle", "--xom=enforce"])]
# Expected: every time (1) or (almost) never (0).
EXPECT = {"none": (1, 1, 1, 1), "shuffle": (0, 1, 1, 1), "xom": (1, 0, 0, 1),
          "both": (0, 0, 0, 1)}


def main():
    runs = int(sys.argv[1]) if len(sys.argv) > 1 else 100
    resource.setrlimit(resource.RLIMIT_CORE, (1, 1))    # not even through a pipe
    elf, bad = Elf(TARGET), 0
    print("%-9s" % "", *("%-15s" % name for name, _ in ATTACKS))
    for config, options in CONFIGS:
        row = []
        for i, (name, attack) in enumerate(ATTACKS):
            wins, ends = 0, collections.Counter()
            for _ in range(runs):
                t = Target(options)
                won = False
                try:
                    if t.ask("C", 42)[0] != 42:
                        raise SystemExit("the target does not work")
                    state, = struct.unpack("<Q", t.ask("L")[1])
                    won = attack(t, elf, state, state - elf.sym["state"])
                except Gone:
                    pass
                ends[t.end()] += 1
                wins += won
            # A wrong guess hits the right function once in about 1000 times.
            ok = wins == runs if EXPECT[config][i] else wins <= max(1, runs // 50)
            bad += not ok
            row.append("%3d/%d%s" % (wins, runs, "" if ok else " BAD"))
            print("  #", config, "|", name, "| exit statuses", dict(ends), file=sys.stderr)
        print("%-9s" % config, *("%-15s" % c for c in row), flush=True)
    print("PV_DEMO", "FAIL" if bad else "ok", "(%d failures)" % bad)
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())

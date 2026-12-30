#!/usr/bin/env python3
"""stop-tools.py - which hart a stop is of, in what the gdb stub and the monitor tell.

    stop-tools.py UAM_RUN

Two RV32 harts (rv32-ref -o cpus=2): the first spins, the second ends the run (as in
stop-hart.sh: in a fetch fault loop, or by another tool's pc hook). The gdb stub's stop reply
names the second's thread, and it is the current one from then on, whichever was resumed; the
monitor's "ended" event and `wait` give the second's name and pc, and after a snapshot
brought the machine back, no longer. With the first hart ending the run
it is the first, and on a machine of one hart the replies are as they always were.
"""
import os
import random
import re
import select
import socket
import struct
import subprocess
import sys
import tempfile
import time

runner = sys.argv[1]
tmp = tempfile.TemporaryDirectory(prefix="stop-tools.")
fails = 0
HEAD = [0xF14022F3, 0x00029463, 0x0000006F]    # hart 0 spins at 0x80000008
FIRST = [0xF14022F3, 0x00028463, 0x0000006F]   # hart 1 does
LOOP = [0x400002B7, 0x30529073, 0x00028067]    # a fetch fault loop at 0x40000000
NOWHERE = 0x40000000


def check(cond, what, detail=""):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what + ("" if cond else " (%s)" % (detail,)))
    fails += not cond


def image(name, words):
    path = os.path.join(tmp.name, name)
    with open(path, "wb") as f:
        f.write(struct.pack("<%dI" % len(words), *words))
    return path


class Rsp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port))
        self.s.settimeout(30)
        self.buf = b""

    def _byte(self):
        while not self.buf:
            d = self.s.recv(4096)
            if not d:
                raise EOFError
            self.buf += d
        b, self.buf = self.buf[:1], self.buf[1:]
        return b

    def cmd(self, data):
        self.s.sendall(b"$%s#%02x" % (data.encode(), sum(data.encode()) & 0xFF))
        while self._byte() != b"$":
            pass
        body = b""
        while True:
            b = self._byte()
            if b == b"#":
                break
            body += b
        self._byte(), self._byte()
        self.s.sendall(b"+")
        return body.decode()


def gdb(img, cpus, extra, jit):
    """Resume the machine from its first thread; the stop reply, the pc and the threads'."""
    for _ in range(20):
        port = random.randrange(20000, 32000)
        p = subprocess.Popen([runner, "-b", "rv32-ref", "-o", "cpus=%d" % cpus, *jit, "--gdb",
                              str(port), "-n", "100000", *extra, img], stdin=subprocess.DEVNULL,
                             stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        want = re.compile(rb"localhost:%d(?!\d)" % port)
        while not want.search(err) and time.time() < end:
            r, _, _ = select.select([p.stderr], [], [], max(0, end - time.time()))
            d = os.read(p.stderr.fileno(), 4096) if r else b""
            if not d:
                break
            err += d
        if want.search(err):
            break
        p.kill()
        _, rest = p.communicate()
        if b"cannot listen" not in err + rest:
            sys.exit("the runner did not open its stub: " + (err + rest).decode()[-300:])
    else:
        sys.exit("no free port for the stub")
    try:
        g = Rsp(port)
        g.cmd("?")
        stop = g.cmd("c")
        pc = int.from_bytes(bytes.fromhex(g.cmd("p20")), "little")
        g.s.sendall(b"$k#6b")
        return stop, pc
    finally:
        try:
            p.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()
            p.communicate()


class Mon:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(30)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self.events = []
        self.f.readline()

    def cmd(self, line):
        self.f.write("#t %s\n" % line)
        self.f.flush()
        out = []
        while True:
            l = self.f.readline()
            if not l:
                return False, out
            l = l.rstrip("\n")
            if l.startswith("! "):
                self.events.append(l)
            elif l.startswith("#t "):
                return l[3:] == "ok", dict(o.split(": ", 1) for o in out if ": " in o)
            else:
                out.append(l)


def monitor(img, cpus, jit, ask):
    path = os.path.join(tmp.name, "m%d.sock" % time.monotonic_ns())
    p = subprocess.Popen([runner, "-b", "rv32-ref", "-o", "cpus=%d" % cpus, *jit, "-n", "100000",
                          "--monitor", "unix:" + path, "--monitor-wait", "--monitor-hold", img],
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    try:
        for _ in range(3000):
            if os.path.exists(path) or p.poll() is not None:
                break
            time.sleep(0.01)
        m = Mon(path)
        ask(m)
        m.cmd("quit")
    finally:
        try:
            p.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            p.kill()
            p.communicate()


second, first, one = image("second", HEAD + LOOP), image("first", FIRST + LOOP), image("one", LOOP)
for jit in ([], ["--jit"]):
    how = "jit" if jit else "interp"
    got = gdb(second, 2, [], jit)
    check(got == ("T06thread:2;", NOWHERE), how + ": gdb: a fault loop on the second hart", got)
    got = gdb(second, 2, ["--on", "pc=0x80000010,stop"], jit)
    check(got == ("T05thread:2;", 0x80000010), how + ": gdb: another tool's hook on the second hart", got)
    got = gdb(first, 2, [], jit)
    check(got == ("T06thread:1;", NOWHERE), how + ": gdb: the first hart's own", got)
    got = gdb(one, 1, [], jit)
    check(got == ("T06", NOWHERE), how + ": gdb: a machine of one hart, as ever", got)

    def two(m):
        m.cmd("snap save start")
        m.cmd("cont")
        ok, w = m.cmd("wait")
        check(ok and w.get("state") == "ended" and w.get("pc") == "0x40000000",
              how + ": monitor: wait gives the second hart's pc", w)
        m.cmd("status")   # the event is behind the reply to wait
        ended = [e for e in m.events if e.startswith("! ended")]
        check(ended and "hart=hart1" in ended[-1] and "pc=0x40000000" in ended[-1],
              how + ": monitor: the ended event names the second hart", m.events)
        ok, _ = m.cmd("snap load start")
        m.cmd("status")
        back = [e for e in m.events if e.startswith("! stopped")]
        check(ok and back and "hart=hart0 pc=0x80000000" in back[-1],
              how + ": monitor: a snapshot loaded: no hart's stop", m.events)

    def alone(m):
        m.cmd("cont")
        _, w = m.cmd("wait")
        m.cmd("status")
        ended = [e for e in m.events if e.startswith("! ended")]
        check(w.get("pc") == "0x40000000" and ended and "hart=" not in ended[-1],
              how + ": monitor: a machine of one hart, as ever", (w, ended))

    monitor(second, 2, jit, two)
    monitor(one, 1, jit, alone)
sys.exit(1 if fails else 0)

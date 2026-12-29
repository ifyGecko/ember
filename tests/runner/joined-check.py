#!/usr/bin/env python3
"""joined-check.py UAM_TEST_RUN UAM_MON JOBS MAILBOX FUZZTARGET JOBS_SPU - what looks into a run,
on a machine of a 64-bit PowerPC hart and two SPUs (ppc64-spu-test).

A breakpoint, history and memory by hart= and space=, on harts whose pcs are of different
programs; the monitor on either; a gdb stub per ISA; coverage on one hart; a run recorded and
replayed; two such machines on one board, by turns and on threads, and one refused on threads;
the board's options refused where they are wrong.
"""
import os
import random
import re
import select
import socket
import subprocess
import sys
import tempfile
import time

run, mon, jobs, mailbox, fuzztarget, jobs_spu = sys.argv[1:7]
BOARD = ["-b", "ppc64-spu-test", "-o", "delay=40"]
fails = 0


def check(cond, what, said=""):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what + ("" if cond else ": " + str(said)[-600:]))
    fails += not cond


def uam(*args, typed=""):
    return subprocess.run([run, *BOARD, *args], input=typed, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, timeout=100)


def digests(r):
    return re.findall(r"(?:\w+: )?state digest [0-9a-f]{16}", r.stderr)


def options(jit, how):
    r = uam(*jit, "--break", "0x80,hart=spu1", jobs)
    check(r.returncode == 127 and re.search(r"breakpoint at 0x80\b", r.stderr), how + ": --break on one SPU",
          r.stderr)
    r = uam(*jit, "--log-pc", "0x80,hart=spu0", "--history", "8", "--dump-mem", "0x80+16,space=ls0", jobs)
    check(r.returncode == 0 and re.search(r"spu0\b.*0x80\b|0x80\b.*spu0\b", r.stderr), how + ": --log-pc", r.stderr)
    maps = []
    with tempfile.TemporaryDirectory(prefix="joined.") as tmp:
        for hart, rng in (("hart0", "0-0x10000"), ("spu0", "0-0x3ffff"), ("spu1", "0-0x3ffff")):
            out = os.path.join(tmp, hart)
            r = uam(*jit, "--cov-blocks", "--cov-range", "%s,hart=%s" % (rng, hart), "--cov-out", out, jobs)
            maps.append(open(out, "rb").read() if r.returncode == 0 else b"")
            check(any(maps[-1]), how + ": coverage of %s alone" % hart, r.stderr)
    check(len(set(maps)) == 3, how + ": each its own")
    return maps


def monitor(jit, how):
    with tempfile.TemporaryDirectory(prefix="joined.") as tmp:
        sock = os.path.join(tmp, "m")
        p = subprocess.Popen([run, *BOARD, *jit, "--monitor", "unix:" + sock, "--monitor-wait", jobs],
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            for _ in range(500):
                if os.path.exists(sock):
                    break
                time.sleep(0.02)

            def m(cmds):
                q = subprocess.run([mon, sock, "-c", cmds], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   text=True, timeout=60)
                return q.returncode, q.stdout
            rc, out = m("hart")
            check(rc == 0 and all(h in out for h in ("hart0", "spu0", "spu1")), how + ": the monitor's harts", out)
            rc, out = m("break add 0x80 hart=spu1; cont; wait; status")
            check(rc == 0 and "spu1" in out and "0x80" in out, how + ": its breakpoint on an SPU", out)
            rc, out = m("hart spu1; regs; cpustate; x 0x80 16")
            check(rc == 0 and "mbox=" in out, how + ": an SPU's registers and state", out)
            rc, own = m("x 0x80 16 space=ls1")
            rc2, seen = m("x 0xe0100080 16 space=bus")
            data = [re.sub(r"^\S+\s*", "", t.strip()) for t in (own, seen)]
            check(rc == rc2 == 0 and data[0] == data[1] != "", how + ": a local store from both sides", (own, seen))
            rc, out = m("hart hart0; reg r3; bricks; lines")
            check(rc == 0 and "mfc1" in out and "spu-irq" in out, how + ": its bricks and lines", out)
            m("quit")
            p.wait(timeout=30)
        finally:
            p.kill()
            p.wait()


class Rsp:
    """A client of one gdb stub, over the remote protocol."""

    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port))
        self.buf = b""

    def fill(self, secs):
        if not select.select([self.s], [], [], secs)[0]:
            return False
        d = self.s.recv(4096)
        self.buf += d
        return d != b""

    def reply(self):
        while True:
            m = re.search(rb"\$([^#]*)#..", self.buf, re.S)
            if m:
                self.buf = self.buf[m.end():]
                self.s.sendall(b"+")
                return m.group(1).decode()
            if not self.fill(60):
                return "(nothing)"

    def send(self, data):
        self.s.sendall(b"$%s#%02x" % (data.encode(), sum(data.encode()) & 0xFF))

    def cmd(self, data):
        self.send(data)
        return self.reply()

    def quiet(self):
        while self.fill(0.4):
            pass
        return b"$" not in self.buf


def gdb(jit, how):
    for _ in range(20):   # a port somebody holds: another
        port = random.randrange(20000, 31000)
        p = subprocess.Popen([run, *BOARD, *jit, "--gdb", str(port), jobs], stdin=subprocess.DEVNULL,
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        while b"localhost:%d" % (port + 1) not in err and time.time() < end:
            d = os.read(p.stderr.fileno(), 4096)
            if not d:
                break
            err += d
        if b"localhost:%d" % (port + 1) in err:
            break
        p.kill()
        p.communicate()
    else:
        return check(False, how + ": gdb's stubs", err)
    try:
        a, b = Rsp(port), Rsp(port + 1)
        ta, tb = a.cmd("qfThreadInfo"), b.cmd("qfThreadInfo")
        check(ta == "m1" and tb == "m2,3", how + ": gdb: the PowerPC hart's stub and the SPUs'", (ta, tb))
        xa, xb = (s.cmd("qXfer:features:read:target.xml:0,fff") for s in (a, b))
        check("powerpc" in xa and "spu" in xb, how + ": gdb: each its own architecture", (xa, xb))
        check(b.cmd("Z0,80,4") == "OK", how + ": gdb: a breakpoint in the SPUs' program")
        a.send("c")
        check(a.quiet(), how + ": gdb: one client's continue runs nothing")
        b.send("c")
        r = b.reply()
        check(re.match(r"T05swbreak:;thread:[23];", r) and a.quiet(), how + ": gdb: hit, the other hears nothing", r)
        own = b.cmd("m80,10")   # (the other client's hart runs, as far as that client knows)
        check(len(own) == 32 and bytes.fromhex(own) in open(jobs_spu, "rb").read(),
              how + ": gdb: the program in the local store", own)
        check(b.cmd("z0,80,4") == "OK", how + ": gdb: the breakpoint removed")
        b.send("c")
        ra, rb = a.reply(), b.reply()
        check(ra == rb == "W00", how + ": gdb: the run's end reaches both", (ra, rb))
        p.communicate(timeout=60)
    finally:
        p.kill()


def record(jit, how, *more):
    with tempfile.TemporaryDirectory(prefix="joined.") as tmp:
        log = os.path.join(tmp, "log")
        a = uam(*more, "--record", log, "--state-digest", "--max-time", "20ms", fuzztarget, typed="hello")
        b = uam(*jit, *more, "--replay", log, "--state-digest", fuzztarget)
        check(a.returncode == b.returncode and " 0 entries" not in b.stderr and digests(a) == digests(b) != [] and a.stdout == b.stdout and
              "every machine's state digest agrees" in b.stderr,
              how + ": recorded and replayed " + " ".join(more), a.stderr + b.stderr)


def twice(jit, how):
    ref = None
    with tempfile.TemporaryDirectory(prefix="joined.") as tmp:
        for threads in ([], ["--threads=2"]):
            con = [os.path.join(tmp, m) for m in "ab"]
            r = uam("-o", "twice=1", *jit, *threads, "--image", "a=" + jobs, "--image", "b=" + mailbox,
                    "--console", "a/file:" + con[0], "--console", "b/file:" + con[1],
                    "--max-time", "500us", "--state-digest")
            got = (digests(r), [open(c).read() for c in con])
            check(len(got[0]) == 3 and (ref is None or got == ref),
                  how + ": two machines " + ("on two threads" if threads else "by turns"), (ref, got, r.stderr))
            ref = got


ref = None
for jit in ([], ["--jit"]):
    how = "jit" if jit else "interp"
    maps = options(jit, how)
    check(ref is None or ref == maps, how + ": the same coverage")
    ref = maps
    monitor(jit, how)
    gdb(jit, how)
    record(jit, how)
    record(jit, how, "-o", "clock=unit")
    twice(jit, how)

r = uam("--threads", jobs)
check(r.returncode == 2 and "has one machine" in r.stderr, "refused: one machine on threads", r.stderr)
for o in ("spus=9", "spus=0", "cpus=0", "cpus=9", "clock=x", "twice=2", "model=x", "delay=x"):
    r = uam("-o", o, "-n", "10", jobs)
    check(r.returncode == 2 and r.stderr != "", "refused: -o " + o, r.stderr)
sys.exit(1 if fails else 0)

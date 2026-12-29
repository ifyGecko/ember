#!/usr/bin/env python3
"""spu-gdb-check.py RUNNER SELFTEST_ELF SMPTEST_ELF - the gdb stub on spu-ref, at the protocol.

No gdb knows the SPU, so this speaks the remote protocol itself: the target description
(128 registers of 128 bits, the 32-bit ones), registers read and written whole and as
their preferred words, memory, software breakpoints, a step, and four SPUs as threads,
each with a local store of its own.
"""
import os
import random
import re
import select
import socket
import struct
import subprocess
import sys
import time

runner, selftest, smptest = sys.argv[1:4]
fails = 0
PC, SRR0, FPSCR, S0 = 128, 129, 130, 131   # after r0 to r127


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


def symbols(path):
    """The ELF32 big-endian file's symbols."""
    d = open(path, "rb").read()
    shoff, = struct.unpack_from(">I", d, 32)
    entsize, num = struct.unpack_from(">HH", d, 46)
    sh = [struct.unpack_from(">10I", d, shoff + i * entsize) for i in range(num)]
    out = {}
    for s in sh:
        if s[1] != 2:   # SHT_SYMTAB
            continue
        names = sh[s[6]][4]
        for o in range(s[4], s[4] + s[5], 16):
            name, value = struct.unpack_from(">II", d, o)
            out[d[names + name:d.index(b"\0", names + name)].decode()] = value
    return out


class Rsp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=60)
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
        while (b := self._byte()) != b"#":
            body += b
        self._byte(), self._byte()
        self.s.sendall(b"+")
        return body.decode()


def launch(args):
    """The runner with its stub on a free port below the ephemeral range."""
    for _ in range(20):
        port = random.randrange(20000, 32000)
        p = subprocess.Popen([runner, "-b", "spu-ref", "--gdb", str(port)] + args,
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        while b"localhost:%d" % port not in err and time.time() < end:
            r, _, _ = select.select([p.stderr], [], [], max(0, end - time.time()))
            d = os.read(p.stderr.fileno(), 4096) if r else b""
            if not d:
                break
            err += d
        if b"localhost:%d" % port in err:
            return p, port
        p.kill()
        err += p.communicate()[1]
        if b"cannot listen" not in err:
            sys.exit("the runner did not open its stub: " + err.decode()[-300:])
    sys.exit("no free port for the stub")


def description(r):
    xml, off = "", 0
    while True:
        part = r.cmd("qXfer:features:read:target.xml:%x,400" % off)
        xml += part[1:]
        off += len(part) - 1
        if part[0] != "m":
            return xml


for jit in ([], ["--jit"]):
    how = "jit" if jit else "interp"
    sym = symbols(selftest)
    proc, port = launch(jit + [selftest])
    try:
        r = Rsp(port)
        xml = description(r)
        regs = re.findall(r'<reg name="(\w+)" bitsize="(\d+)"', xml)
        check(regs[:128] == [("r%d" % i, "128") for i in range(128)], how + ": r0 to r127 of 128 bits")
        check([n for n, _ in regs[128:131]] == ["pc", "srr0", "fpscr"] and
              regs[131:] == [("s%d" % i, "32") for i in range(128)], how + ": pc, srr0, fpscr, s0 to s127")
        check("<architecture>" not in xml, how + ": no architecture is named")
        check(r.cmd("p%x" % PC) == "%08x" % sym["_start"], how + ": pc is the entry")
        check(r.cmd("p1") == "0003ffd00003ffd00000000000000000", how + ": r1 as the ABI starts it")
        check(r.cmd("p%x" % (S0 + 1)) == "0003ffd0", how + ": s1 is its preferred word")
        value = "00112233445566778899aabbccddeeff"
        check(r.cmd("P50=" + value) == "OK" and r.cmd("p50") == value, how + ": r80 written whole")
        check(r.cmd("P%x=deadbeef" % (S0 + 80)) == "OK" and r.cmd("p50") == "deadbeef" + value[8:],
              how + ": s80 written, the rest of r80 kept")
        check(r.cmd("m%x,10" % sym["operands"]) == "800102037ffffffffffe040512345678", how + ": memory read")
        check(r.cmd("M%x,4:a5a55a5a" % sym["scratch"]) == "OK" and
              r.cmd("m%x,8" % sym["scratch"]) == "a5a55a5a00000000", how + ": memory written")

        check(r.cmd("Z0,%x,4" % sym["check"]) == "OK", how + ": a breakpoint")
        for i in range(3):
            stop = r.cmd("c")
            check(stop.startswith("T05") and r.cmd("p%x" % PC) == "%08x" % sym["check"] and
                  r.cmd("p48") == ("%08x" % i) * 4, how + ": stopped there, %d checks done" % i)
        before = r.cmd("p46")
        check(r.cmd("s").startswith("T05") and r.cmd("p%x" % PC) == "%08x" % (sym["check"] + 4) and
              r.cmd("p46") == before, how + ": a step is one instruction")
        check(r.cmd("s").startswith("T05") and r.cmd("p46")[:8] == "%08x" % (int(before[:8], 16) + 16),
              how + ": and the next")
        check(r.cmd("z0,%x,4" % sym["check"]) == "OK" and r.cmd("c") == "W00", how + ": the program ends, status 0")
        out, _ = proc.communicate(timeout=60)
        check(out == b"selftest: ok\n", how + ": and passed")
    finally:
        proc.kill()

    proc, port = launch(jit + ["-o", "cpus=4", "--image", "spu=" + smptest, smptest])
    try:
        r = Rsp(port)
        check(r.cmd("qfThreadInfo") == "m1,2,3,4", how + ": four SPUs are four threads")
        check(all(r.cmd("Hg%d" % t) == "OK" and r.cmd("p%x" % (S0 + 3)) == "%08x" % (t - 1) for t in range(1, 5)),
              how + ": each with its registers (r3 is its number)")
        r.cmd("Hg2")
        r.cmd("M1000,4:01020304")
        here = r.cmd("m1000,4")
        r.cmd("Hg3")
        check(here == "01020304" and r.cmd("m1000,4") == "00000000", how + ": each with a local store of its own")
        check(r.cmd("c") == "W00", how + ": they end")
    finally:
        proc.kill()

sys.exit(1 if fails else 0)

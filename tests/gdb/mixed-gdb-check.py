#!/usr/bin/env python3
"""mixed-gdb-check.py - a gdb stub per ISA, on a machine of two, over the remote protocol.

    mixed-gdb-check.py RUNNER RV_ELF MIPS_ELF

Runs rv32-mips-test (an RV32 hart and a big-endian MIPS32 hart, tests/mixed) under --gdb:
the runner opens a stub for the RV32 hart on PORT and one for the MIPS32 hart on PORT+1,
and names them. Each stub serves its own ISA: its thread list, target description and
register byte order. The machine runs only while both clients let it; a breakpoint stops
it for the client of the hart that hit it alone; the run's end reaches both (W00).
"""
import os
import re
import select
import socket
import subprocess
import sys
import time

runner, rv_elf, mips_elf = sys.argv[1:4]
fails = 0


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


def symbol(elf, name):
    out = subprocess.run([os.environ.get("READELF", "readelf"), "-sW", elf],
                         capture_output=True, text=True, check=True).stdout
    for line in out.splitlines():
        f = line.split()
        if len(f) >= 8 and f[7] == name:
            return int(f[1], 16)
    sys.exit("no symbol %s in %s" % (name, elf))


class Rsp:
    def __init__(self, port):
        for _ in range(200):
            try:
                self.s = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.05)
        else:
            sys.exit("cannot connect to the stub on port %d" % port)
        self.buf = b""

    def _byte(self):
        while not self.buf:
            d = self.s.recv(4096)
            if not d:
                raise EOFError
            self.buf += d
        b, self.buf = self.buf[:1], self.buf[1:]
        return b

    def send(self, data):
        cs = sum(data.encode()) & 0xFF
        self.s.sendall(b"$%s#%02x" % (data.encode(), cs))

    def reply(self):
        while True:   # skip acks up to the reply
            if self._byte() == b"$":
                break
        body = b""
        while True:
            b = self._byte()
            if b == b"#":
                break
            body += b
        self._byte(), self._byte()
        self.s.sendall(b"+")
        return body.decode()

    def cmd(self, data):
        self.send(data)
        return self.reply()

    def quiet(self, secs=0.5):
        """Nothing but acks arrives for secs."""
        end = time.time() + secs
        while time.time() < end:
            if self.buf.strip(b"+"):
                return False
            r, _, _ = select.select([self.s], [], [], end - time.time())
            if r:
                d = self.s.recv(4096)
                if not d:
                    return False
                self.buf += d
        return not self.buf.strip(b"+")


rv_main, mips_main = symbol(rv_elf, "main"), symbol(mips_elf, "main")
port = 40000 + (int(time.time() * 1000) % 20000)
proc = subprocess.Popen([runner, "-b", "rv32-mips-test", "--image", "mips=" + mips_elf,
                         "--gdb", str(port), rv_elf],
                        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
try:
    a = Rsp(port)        # the RV32 hart's stub
    b = Rsp(port + 1)    # the MIPS32 hart's
    check(a.cmd("qfThreadInfo") == "m1" and b.cmd("qfThreadInfo") == "m2",
          "a thread each: the RV32 hart is thread 1, the MIPS32 hart thread 2")
    check(a.cmd("?") == "T05thread:1;" and b.cmd("?") == "T05thread:2;", "each stopped in its own")
    check(a.cmd("Hg2") == "E01" and b.cmd("T1") == "E01", "neither serves the other's hart")
    xa, xb = a.cmd("qXfer:features:read:target.xml:0,fff"), b.cmd("qXfer:features:read:target.xml:0,fff")
    check("riscv" in xa and "mips" in xb, "each describes its own ISA")
    check(a.cmd("p20") == "00000100", "RV32 pc 0x10000, little-endian (%s)" % a.cmd("p20"))
    check(b.cmd("p25") == "80020000", "MIPS32 pc 0x80020000, big-endian (%s)" % b.cmd("p25"))

    check(a.cmd("Z0,%x,1" % rv_main) == "OK" and b.cmd("Z0,%x,1" % mips_main) == "OK",
          "a breakpoint on each main (0x%x, 0x%x)" % (rv_main, mips_main))
    a.send("c")
    check(a.quiet(), "one client's continue does not run the machine")
    b.send("c")
    check(a.reply() == "T05swbreak:;thread:1;", "the RV32 hart reaches its main first")
    check(b.quiet(), "the MIPS32 client hears nothing of it")
    check(a.cmd("z0,%x,1" % rv_main) == "OK", "RV32 breakpoint removed")
    a.send("c")
    check(b.reply() == "T05swbreak:;thread:2;", "the MIPS32 hart reaches its main")
    check(a.quiet(), "the RV32 client hears nothing of it")
    check(b.cmd("p25") == "%08x" % mips_main, "the MIPS32 pc is main")
    check(b.cmd("z0,%x,1" % mips_main) == "OK", "MIPS32 breakpoint removed")
    b.send("c")
    check(a.reply() == "W00" and b.reply() == "W00", "the end of the run reaches both")
finally:
    try:
        out, err = proc.communicate(timeout=60)
    except subprocess.TimeoutExpired:
        proc.kill()
        out, err = proc.communicate()
check(b"PASS" in out, "the RV32 hart saw the MIPS32 hart's answers")
e = err.decode()
check(re.search(r"localhost:%d for the rv32imac harts \(hart0\)" % port, e)
      and re.search(r"localhost:%d for the mips32 big-endian harts \(hart1\)" % (port + 1), e),
      "the runner names each stub's ISA and harts")
sys.exit(1 if fails else 0)

#!/usr/bin/env python3
"""world-gdb-check.py - a gdb stub per machine on a board of several (REDESIGN 21.6).

    world-gdb-check.py TEST_RUNNER PAIR_A_ELF PAIR_B_ELF MIPS_PAIR_ELF|-

pair-test under --gdb a/PORT --gdb b/PORT+1, over the remote protocol:
  start      each stub serves its machine's hart (thread 1), both stopped at the start
  rule       the world runs only when every attached client has let it go on
  break      a breakpoint in b stops the world: b's client hears its breakpoint, a's a stop
             of its own thread (T00, all-stop); then one in a (its trap handler), the same
             the other way round
  step       a step of b runs the world until b has retired one instruction: b hears T05,
             a T00; b's pc moved on
  detach     a's client detaches: its machine runs free, b's client alone holds the world;
             b goes on and hears the run's end (W00) when a ends it
  ctrl-c     consoletest (busy) beside echotest (asleep): a Ctrl-C from b's client stops the
             world, b hears T02, a T00
  kill       a kill from one client ends the run for all: the other hears X09, exit 130
rv32-mips-pair-test (with MIPS_PAIR_ELF): a breakpoint on each machine's main, each stub its
own ISA's registers, both stopped at each stop, the end W00 to both.
"""
import os
import random
import re
import select
import socket
import subprocess
import sys
import time

runner, a_elf, b_elf, mips_elf = sys.argv[1:5]
echo_elf = os.path.join(os.path.dirname(a_elf), "echotest.elf")
cons_elf = os.path.join(os.path.dirname(a_elf), "consoletest.elf")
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

    def send(self, data):
        cs = sum(data.encode()) & 0xFF
        self.s.sendall(b"$%s#%02x" % (data.encode(), cs))

    def reply(self):
        while True:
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


def replies(x, y):
    """Both clients' stop replies, in whichever order the stubs send them (each waits for its
    client's acknowledgement before the next)."""
    got = {}
    while len(got) < 2:
        pending = [c for c in (x, y) if c not in got]
        ready = [c for c in pending if b"$" in c.buf]
        if ready:
            got[ready[0]] = ready[0].reply()
            continue
        r, _, _ = select.select([c.s for c in pending], [], [], 30)
        if not r:
            raise TimeoutError("no stop reply")
        for c in pending:
            if c.s in r:
                d = c.s.recv(4096)
                if not d:
                    raise EOFError
                c.buf += d
    return got[x], got[y]


def le32(hexs):
    return int.from_bytes(bytes.fromhex(hexs), "little")


def launch(args_for, n):
    """Start the runner with its stubs on PORT..PORT+n-1 and wait until it says each one
    listens ("waiting for gdb on localhost:PORT"): a client then reaches this runner's stub
    and no other. PORT is picked at random below the host's ephemeral range, where parallel
    runs of the tests and other programs' client sockets rarely are; a port some other
    process holds makes the runner exit ("cannot listen"), and the next try picks another.
    Returns the process, PORT and what the runner wrote to stderr so far."""
    for _ in range(20):
        port = random.randrange(20000, 32000 - n)
        p = subprocess.Popen(args_for(port), stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        want = [re.compile(rb"localhost:%d(?!\d)" % (port + i)) for i in range(n)]
        while not all(w.search(err) for w in want) and time.time() < end:
            r, _, _ = select.select([p.stderr], [], [], max(0, end - time.time()))
            d = os.read(p.stderr.fileno(), 4096) if r else b""
            if not d:
                break
            err += d
        if all(w.search(err) for w in want):
            return p, port, err
        p.kill()
        _, rest = p.communicate()
        err += rest
        if b"cannot listen" not in err:
            sys.exit("the runner did not open its stubs: " + err.decode()[-300:])
    sys.exit("no free ports for the stubs")


def start(board, images, names):
    args = [runner, "-b", board]
    for nm, img in images:
        args += ["--image", "%s=%s" % (nm, img), "--console", nm + "/null"]
    gdb = lambda port: sum((["--gdb", "%s/%d" % (nm, port + i)] for i, nm in enumerate(names)), [])
    p, port, early = launch(lambda port: args + gdb(port), len(names))
    p.early = early
    return p, [Rsp(port + i) for i in range(len(names))]


def end(p, what, rc):
    try:
        _, err = p.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()
        _, err = p.communicate()
    err = p.early + err
    check(p.returncode == rc, "%s: exit %s (want %d) %s" % (what, p.returncode, rc,
                                                            err.decode()[-300:] if p.returncode != rc else ""))


b_main = symbol(b_elf, "main")
a_trap = symbol(a_elf, "trap_handler")

# ---- pair-test: start, rule, break, step, detach ----
p, (a, b) = start("pair-test", [("a", a_elf), ("b", b_elf)], ["a", "b"])
try:
    check(a.cmd("qfThreadInfo") == "m1" and b.cmd("qfThreadInfo") == "m1",
          "each stub serves its machine's hart as thread 1")
    check(a.cmd("?") == "T05thread:1;" and b.cmd("?") == "T05thread:1;", "both stopped at the start")
    check(le32(a.cmd("p20")) == 0x80000000 and le32(b.cmd("p20")) == 0x80000000,
          "each at its reset pc")
    check(b.cmd("Z0,%x,4" % b_main) == "OK", "a breakpoint on b's main (0x%x)" % b_main)
    a.send("c")
    check(a.quiet(), "one client's continue does not run the world")
    b.send("c")
    rb, ra = replies(b, a)
    check(rb == "T05swbreak:;thread:1;" and ra == "T00thread:1;",
          "b's breakpoint stops the world: b hears it (%s), a a stop of its own (%s)" % (rb, ra))
    check(le32(b.cmd("p20")) == b_main, "b stands at its main")
    check(b.cmd("z0,%x,4" % b_main) == "OK", "b's breakpoint removed")

    # step b
    a.send("c")
    b.send("s")
    rb, ra = replies(b, a)
    pc = le32(b.cmd("p20"))
    check(rb == "T05thread:1;" and ra == "T00thread:1;" and pc != b_main,
          "a step of b: b hears T05 (%s), a T00 (%s), b moved on (0x%x)" % (rb, ra, pc))

    # break in a
    check(a.cmd("Z0,%x,4" % a_trap) == "OK", "a breakpoint on a's trap handler (0x%x)" % a_trap)
    b.send("c")
    a.send("c")
    ra, rb = replies(a, b)
    check(ra == "T05swbreak:;thread:1;" and rb == "T00thread:1;",
          "a's breakpoint stops the world: a hears it (%s), b T00 (%s)" % (ra, rb))
    check(le32(a.cmd("p20")) == a_trap, "a stands at its trap handler")
    check(a.cmd("z0,%x,4" % a_trap) == "OK", "a's breakpoint removed")

    # detach a: b alone holds the world
    check(a.cmd("D") == "OK", "a's client detaches")
    b.send("c")
    rb = b.reply()
    check(rb == "W00", "with a let go, b goes on to the run's end: W00 (%s)" % rb)
finally:
    end(p, "pair-test", 0)

# ---- ctrl-c while one machine waits ----
p, (a, b) = start("pair-test", [("a", cons_elf), ("b", echo_elf)], ["a", "b"])
try:
    a.send("c")
    b.send("c")
    time.sleep(0.3)
    check(a.quiet(0.1) and b.quiet(0.1), "the world runs (a busy, b asleep)")
    b.s.sendall(b"\x03")
    rb, ra = replies(b, a)
    check(rb == "T02thread:1;" and ra == "T00thread:1;",
          "b's Ctrl-C stops the world: b T02 (%s), a T00 (%s)" % (rb, ra))
    a.send("c")
    b.send("c")
    time.sleep(0.2)
    a.s.sendall(b"\x03")
    ra, rb = replies(a, b)
    check(ra == "T02thread:1;" and rb == "T00thread:1;", "and a's: a T02, b T00")
    a.send("k")   # b's client holds its machine stopped: it hears nothing more
finally:
    end(p, "ctrl-c (killed)", 130)

# ---- kill while the other client waits ----
p, (a, b) = start("pair-test", [("a", a_elf), ("b", b_elf)], ["a", "b"])
try:
    b.send("c")
    check(b.quiet(0.3), "b's continue alone does not run the world")
    a.send("k")
    rb = b.reply()
    check(rb == "X09", "a kill ends the run for all: the other hears X09 (%s)" % rb)
finally:
    end(p, "kill", 130)

# ---- rv32-mips-pair-test ----
if mips_elf != "-":
    rv_main, mips_main = symbol(a_elf, "main"), symbol(mips_elf, "main")
    p, (r, m) = start("rv32-mips-pair-test", [("rv", a_elf), ("mips", mips_elf)], ["rv", "mips"])
    try:
        xr = r.cmd("qXfer:features:read:target.xml:0,fff")
        xm = m.cmd("qXfer:features:read:target.xml:0,fff")
        check("riscv" in xr and "mips" in xm, "each stub describes its machine's ISA")
        check(r.cmd("Z0,%x,4" % rv_main) == "OK" and m.cmd("Z0,%x,4" % mips_main) == "OK",
              "a breakpoint on each main (0x%x, 0x%x)" % (rv_main, mips_main))
        seen = set()
        for _ in range(2):
            r.send("c")
            m.send("c")
            rr, rm = replies(r, m)
            if rr.startswith("T05swbreak"):
                check(rm == "T00thread:1;" and le32(r.cmd("p20")) == rv_main,
                      "rv's breakpoint: rv at main, mips told T00 (%s)" % rm)
                seen.add("rv")
            elif rm.startswith("T05swbreak"):
                pc = int(m.cmd("p25"), 16)   # big-endian MIPS32
                check(rr == "T00thread:1;" and pc == mips_main,
                      "mips's breakpoint: mips at main (0x%x), rv told T00 (%s)" % (pc, rr))
                seen.add("mips")
            else:
                check(False, "a breakpoint stop (%s, %s)" % (rr, rm))
        check(seen == {"rv", "mips"}, "both breakpoints hit, one stop each")
        r.cmd("z0,%x,4" % rv_main)
        m.cmd("z0,%x,4" % mips_main)
        r.send("c")
        m.send("c")
        rr, rm = replies(r, m)
        check(rr == "W00" and rm == "W00", "the run's end reaches both (%s, %s)" % (rr, rm))
    finally:
        end(p, "rv32-mips-pair-test", 0)

print("world-gdb-check: %s" % ("PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)

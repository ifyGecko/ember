#!/usr/bin/env python3
"""monitor-domain-check.py - reset domains in the monitor.

    monitor-domain-check.py UAM_TEST_RUN DOMAINTEST_ELF

On rv32-domain-test (-o cpus=2: domain "blk" holds hart1 and latch1, "sub" inside it
latch2), after the firmware's own run: "bricks" lists each domain with what it is under and
its members; "reset DOMAIN" resets what the domain holds and nothing else, the hooks' way
(reason: reset), with the machine prefix too; "reset" of a brick that is no domain, or of
no brick, is refused.
"""
import os
import socket
import subprocess
import sys
import tempfile
import time

runner, fw = sys.argv[1:3]
fails = 0
tmp = tempfile.mkdtemp(prefix="monitor-domain.")


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


class Mon:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(20)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self.f.readline()   # hello

    def cmd(self, line):
        """Send line; return (ok, output lines, error)."""
        self.f.write("#t %s\n" % line)
        self.f.flush()
        out = []
        while True:
            l = self.f.readline()
            if not l:
                return None, out, "closed"
            l = l.rstrip("\n")
            if l.startswith("! "):
                continue
            if l.startswith("#t "):
                rest = l[3:]
                return rest == "ok", out, rest[7:] if rest.startswith("error: ") else None
            out.append(l)


def fields(lines):
    return dict(l.split(": ", 1) for l in lines if ": " in l)


def dev(m, name):
    ok, out, _ = m.cmd("dev " + name)
    return " ".join(out) if ok else ""


for jit in ([], ["--jit"]):
    name = "jit" if jit else "interp"
    path = os.path.join(tmp, "m%d.sock" % time.monotonic_ns())
    p = subprocess.Popen([runner, "-b", "rv32-domain-test", "-o", "cpus=2", "--monitor",
                          "unix:" + path, "--monitor-wait", "--monitor-hold"] + jit + [fw],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    for _ in range(500):
        if os.path.exists(path):
            break
        time.sleep(0.01)
    m = Mon(path)

    ok, out, _ = m.cmd("bricks")
    check(ok and "machine reset-domain blk under=machine members=hart1,latch1,sub describe" in out
          and "machine reset-domain sub under=blk members=latch2 describe" in out,
          "%s: bricks lists the domains (%s)" % (name, [l for l in out if "domain" in l]))
    ok, out, _ = m.cmd("bricks main/sub")
    check(ok and out == ["machine reset-domain sub under=blk members=latch2 describe"],
          "%s: bricks main/sub (%s)" % (name, out))

    m.cmd("cont")
    ok, out, _ = m.cmd("wait")
    st = fields(out)
    check(st.get("state") == "ended", "%s: the firmware's run ends (%s)" % (name, st))
    check("domain_resets=0" in dev(m, "latch0") and "value=0x0 domain_resets=1" in dev(m, "latch1")
          and "value=0x0 domain_resets=2" in dev(m, "latch2"),
          "%s: the guest's pulses reached the members (%s)" % (name, dev(m, "latch2")))

    ok, out, _ = m.cmd("reg pc hart=hart0")
    pc0 = fields(out).get("pc")
    ok, out, _ = m.cmd("reset sub hart=hart1")
    pc1 = fields(out).get("pc")
    check(ok and "domain_resets=3" in dev(m, "latch2") and "domain_resets=1" in dev(m, "latch1"),
          "%s: reset sub resets latch2 alone (%s)" % (name, dev(m, "latch2")))
    ok, out, _ = m.cmd("reset main/blk hart=hart1")
    check(ok and fields(out).get("pc") == "0x80000000" and pc1 != "0x80000000",
          "%s: reset main/blk starts hart1 again (%s, was %s)" % (name, out, pc1))
    ok, out, _ = m.cmd("reg pc hart=hart0")
    check(fields(out).get("pc") == pc0, "%s: hart0 is not reset (%s)" % (name, out))
    ok, out, _ = m.cmd("status")
    check(fields(out).get("reason") == "reset", "%s: stopped by the reset (%s)" % (name, fields(out)))
    check("domain_resets=2" in dev(m, "latch1") and "domain_resets=4" in dev(m, "latch2")
          and "domain_resets=0" in dev(m, "latch0"),
          "%s: reset blk resets latch1 and latch2, not latch0" % name)
    ok, _, err = m.cmd("reset latch0")
    check(ok is False and "latch0 is a test,latch, not a reset domain" in err,
          "%s: reset of a device is refused (%s)" % (name, err))
    ok, _, err = m.cmd("reset nope")
    check(ok is False and 'no brick "nope"' in err, "%s: reset of no brick (%s)" % (name, err))
    ok, _, _ = m.cmd("reset system")
    check(ok and "domain_resets=4 system_resets=3" in dev(m, "latch2"),
          "%s: a system reset still reaches every brick (%s)" % (name, dev(m, "latch2")))
    m.cmd("quit")
    try:
        p.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()
        p.communicate()
    check(p.returncode == 0, "%s: quit (%s)" % (name, p.returncode))

print("monitor-domain-check: %s" % ("ok" if not fails else "%d failed" % fails))
sys.exit(1 if fails else 0)

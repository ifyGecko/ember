#!/usr/bin/env python3
"""spu-tools-check.py UAM_RUN UAM_MON SELFTEST_ELF FUZZTARGET_ELF - what looks into a run, on an SPU.

Channels in --trace sysreg by their numbers; the monitor's registers, memory and
breakpoints; the state dump; the ELF's symbols; spu-ref's options refused where they are wrong.
"""
import os
import re
import subprocess
import sys
import tempfile
import time

run, mon, selftest, fuzztarget = sys.argv[1:5]
fails = 0


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    fails += not cond


def uam(*args):
    return subprocess.run([run, "-b", "spu-ref", *args], stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, timeout=60)


ref = None
for jit in ([], ["--jit"]):
    how = "jit" if jit else "interp"
    r = uam(*jit, "--trace", "sysreg", selftest)
    first = {(k, int(ch, 16)) for k, ch in re.findall(r"sysreg: first (read|write) (0x[0-9a-f]+)", r.stderr)}
    want = {("write", c) for c in (1, 2, 7, 14, 28, 30)} | {("read", c) for c in (0, 3, 8, 11, 13, 15)}
    check(r.returncode == 0 and want <= first, how + ": --trace sysreg names the channels %s" % sorted(want - first))
    lines = [l for l in r.stderr.splitlines() if l.startswith("sysreg:")]
    check(ref is None or lines == ref, how + ": the same accesses")
    ref = lines

    r = uam(*jit, "--dump-state", selftest)
    check(re.search(r"pc=[0-9a-f]{5} srr0=\w+ ie=[01] .*\nevents=.* dec=.* mbox=", r.stderr) is not None and
          len(re.findall(r"\br\d+=[0-9a-f]{32}\b", r.stderr)) == 128, how + ": the state dump")

    r = uam(*jit, "--backtrace", "--break", "parse", fuzztarget)
    hit = re.search(r"breakpoint at (0x[0-9a-f]+)", r.stderr)
    check(hit is not None and "<parse> called, returns to" in r.stderr and "<fuzz_iteration+" in r.stderr,
          how + ": a breakpoint and calls by the ELF's symbols")
    parse = hit.group(1) if hit else "0"

    with tempfile.TemporaryDirectory(prefix="spu-tools.") as tmp:
        sock = os.path.join(tmp, "m")
        p = subprocess.Popen([run, "-b", "spu-ref", *jit, "--backtrace", "--monitor", "unix:" + sock, "--monitor-wait", fuzztarget],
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
            rc, out = m("regs; cpustate; x 0x80 16")
            check(rc == 0 and "0003ffd0" in out, how + ": the monitor's regs, cpustate and x")
            rc, out = m("break add %s; cont; wait; status; bt" % parse)
            check(rc == 0 and parse in out and "parse" in out, how + ": its breakpoint and backtrace")
            rc, out = m("reg s80 0x1234; reg s80")
            check(rc == 0 and "1234" in out, how + ": a register written")
            m("quit")
            p.wait(timeout=30)
        finally:
            p.kill()

for args, what in ((["-o", "cpus=9"], "more SPUs than eight"), (["-o", "cpus=0"], "none"),
                   (["-o", "dfcmp=2"], "dfcmp=2"), (["-o", "clock=x"], "an unknown clock"),
                   (["-o", "model=x"], "an unknown option"), (["--ram", "0x30001"], "a local store of no such size")):
    r = uam(*args, "-n", "10", selftest)
    check(r.returncode == 2 and r.stderr != "", "refused: %s (%d: %s)" % (what, r.returncode, r.stderr.strip()[:90]))
sys.exit(1 if fails else 0)

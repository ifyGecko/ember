#!/usr/bin/env python3
"""world-monitor-check.py - one monitor over a board of several machines (REDESIGN 21.6).

    world-monitor-check.py TEST_RUNNER PAIR_A_ELF PAIR_B_ELF ECHO_ELF CONSOLE_ELF

pair-test (tests/firmware/pairtest.c) under --monitor --monitor-wait:
  names      a command acting in a machine names it (hart=MACHINE/HART, space=..., a first
             MACHINE/NAME) or acts in the client's selected hart's machine; naming none, or
             a machine not there, is refused with the machines; the names lines and reset
             answer carry their machine (a cross wire's far end is of another)
  break      a breakpoint in b stops the world (all-stop): the reason names b, a stands
             within the lookahead of b's time, status gives each machine's time
  step       "step N" runs b N instructions on, the others keeping time
  snapshot   snap save at the breakpoint, the run to its end, snap load, the same run again:
             the same end, machine times, counts and pcs
  stop       a stop while the other machine waits (consoletest busy, echotest asleep), and
             one while every machine waits for host input (both asleep, b's console a pipe)
  slot       "slot MACHINE/NAME ..." of a busy machine and of one asleep, which it wakes;
             recorded (ended by SIGINT), and replayed on one thread and on two
  medium     "medium MACHINE/DEVICE.DRIVE ..." the same, in the same recording
  event      "event /STREAM ..." acts in the machine that took the stream, asleep beside a busy
             one, recorded and replayed on one thread and on two; with both asleep and nothing
             to wake them the world waits for the monitor's client
"""
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time

runner, a_elf, b_elf, echo_elf, cons_elf = sys.argv[1:6]
fails = 0
tmp = tempfile.mkdtemp(prefix="world-monitor.")
signal.signal(signal.SIGTERM, lambda signum, frame: sys.exit(1))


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


class Mon:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(20)
        for _ in range(200):
            try:
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.02)
        else:
            sys.exit("cannot connect to the monitor at " + path)
        self.f = self.s.makefile("rb")
        self.events = []
        self.line()   # ! hello

    def line(self):
        return self.f.readline().decode().rstrip("\n")

    def cmd(self, text):
        """The reply: (ok, lines, fields); events in between are kept."""
        self.s.sendall((text + "\n").encode())
        lines, fields = [], {}
        while True:
            ln = self.line()
            if ln.startswith("! "):
                self.events.append(ln)
                continue
            if ln == "ok":
                return True, lines, fields
            if ln.startswith("error: "):
                return False, [ln[7:]], fields
            if ln == "" :
                return False, ["(closed)"], fields
            k, sep, v = ln.partition(": ")
            if sep and " " not in k:
                fields[k] = v
            lines.append(ln)


def start(a, b, *extra, stdin=subprocess.DEVNULL):
    path = os.path.join(tmp, "m%d.sock" % time.monotonic_ns())
    p = subprocess.Popen([runner, "-b", "pair-test", "--image", "a=" + a, "--image", "b=" + b,
                          "--console", "a/file:" + os.path.join(tmp, "a.txt"),
                          "--monitor", "unix:" + path, "--monitor-wait", "--monitor-hold"] + list(extra),
                         stdin=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    return p, Mon(path)


def machines(status_lines):
    """{machine: 'time=... icount=... [state]'} and {MACHINE/HART: 'pc=... icount=...'}."""
    ms, hs = {}, {}
    for ln in status_lines:
        if ln.startswith("  "):
            name, _, rest = ln.strip().partition(" ")
            hs[name] = rest
        elif " time=" in ln:
            name, _, rest = ln.partition(" ")
            ms[name] = rest
    return ms, hs


def finish(p, m, what):
    try:
        m.cmd("quit")
    except OSError:
        pass
    try:
        _, err = p.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()
        _, err = p.communicate()
        check(False, what + ": the run ends at quit")
    return err.decode()


try:
    b_main = symbol(b_elf, "main")
    # ---- names ----
    p, m = start(a_elf, b_elf)
    ok, lines, _ = m.cmd("regs")
    check(not ok and "machines: a, b" in lines[0], "regs with no machine refused, machines listed")
    ok, lines, _ = m.cmd("regs hart=c/hart0")
    check(not ok and "names no machine" in lines[0], "a machine not there refused")
    ok, lines, _ = m.cmd("x 0x80000000 4 w4 hart=a/hart0 space=b/main")
    check(not ok and "two machines" in lines[0], "two machines in one command refused")
    ok, lines, f = m.cmd("reg pc hart=a/hart0")
    check(ok and lines and "0x80000000" in lines[-1], "reg pc hart=a/hart0 (%s)" % lines)
    ok, lines, _ = m.cmd("dev b/uart0")
    check(ok and lines, "dev b/uart0: a first argument MACHINE/NAME")
    ok, lines, f = m.cmd("hart b/hart0")
    check(ok and f.get("hart") == "b/hart0", "hart b/hart0 selects b's hart")
    ok, lines, _ = m.cmd("regs")
    check(ok and any(ln.startswith("pc:") for ln in lines), "regs acts in the selected machine")
    ok, lines, _ = m.cmd("lines b/bell")
    check(ok and "b/bell:ring out 0 -> a/bell:in" in lines
          and "b/bell:in in 0 <- a/bell:ring" in lines,
          "lines b/bell names each end with its machine, the cross wire's far end a's (%s)"
          % lines)
    ok, lines, f = m.cmd("reset hart=b/hart0")
    check(ok and f.get("hart") == "b/hart0" and f.get("pc") == "0x80000000",
          "reset answers the hart with its machine (%s)" % f)
    ok, lines, _ = m.cmd("until 0x80000000")
    check(not ok and "several machines" in lines[0], "until refused on a world")
    ok, lines, f = m.cmd("status")
    ms, _ = machines(lines)
    check(ok and f.get("state") == "stopped" and set(ms) == {"a", "b"},
          "status: stopped, each machine (%s)" % ms)

    # ---- break ----
    ok, lines, f = m.cmd("break add 0x%x hart=b/hart0" % b_main)
    check(ok and f.get("id") == "1", "break add in b (0x%x)" % b_main)
    m.cmd("cont")
    ok, lines, f = m.cmd("wait")
    check(ok and f.get("state") == "stopped" and f.get("reason") == "b: break 1"
          and f.get("machine") == "b" and int(f.get("pc", "0"), 16) == b_main,
          "the world stops at b's breakpoint (%s)" % f)
    ok, lines, f = m.cmd("status")
    ms, hs = machines(lines)
    ta = int(ms["a"].split()[0][5:])
    tb = int(ms["b"].split()[0][5:])
    check(ok and abs(ta - tb) <= 21_000_000, "a stands near b's time (a %d, b %d)" % (ta, tb))
    ok, _, f = m.cmd("x 0x%x 4 w4" % b_main)
    check(ok, "b's memory read at the stop (the client's hart b/hart0)")

    # ---- snapshot, step, the run to the end, and again ----
    snap = os.path.join(tmp, "w.snap")
    ok, _, f = m.cmd("snap save s1 " + snap)
    check(ok and f.get("digest") and os.path.exists(snap), "snap save at the stop (%s)" % f)
    ok, _, _ = m.cmd("break del all")
    b_icount = int(hs["b/hart0"].split()[1][7:])

    def tail(tag):
        ok, _, f = m.cmd("step 10")
        okst, lines, _ = m.cmd("status")
        ms, hs = machines(lines)
        got = int(hs["b/hart0"].split()[1][7:])
        check(ok and f.get("reason") == "step" and got == b_icount + 10,
              "%s: step 10 runs b 10 instructions on (%d -> %d)" % (tag, b_icount, got))
        m.cmd("cont")
        ok, _, f = m.cmd("wait")
        okst, lines, sf = m.cmd("status")
        return f, machines(lines), sf

    f1, st1, sf1 = tail("first")
    check(f1.get("state") == "ended" and f1.get("machine") == "a",
          "the run ends at a's stop (%s)" % f1)
    ok, _, f = m.cmd("cont")
    check(not ok, "cont after the end refused")
    ok, _, f = m.cmd("snap load " + snap)
    check(ok, "snap load from the file brings the world back")
    ok, _, f = m.cmd("status")
    check(f.get("state") == "stopped", "stopped after the load (%s)" % f.get("state"))
    f2, st2, sf2 = tail("again")
    check(f1 == f2 and st1 == st2, "the same end, times, counts and pcs after the load "
          "(%s / %s)" % (st1, st2))
    err = finish(p, m, "pair")
    check(p.returncode == 0, "quit: exit 0 (%d) %s" % (p.returncode, err[-300:]))

    # ---- stop while the other machine waits ----
    p, m = start(cons_elf, echo_elf, "--console", "b/null")
    m.cmd("cont")
    time.sleep(0.3)
    ok, _, f = m.cmd("stop")
    check(ok and f.get("reason") == "monitor", "stop while b waits (%s)" % f)
    ok, lines, f = m.cmd("status")
    ms, _ = machines(lines)
    check("waiting" in ms.get("b", "") and "waiting" not in ms.get("a", "waiting"),
          "b waits, a runs (%s)" % ms)
    ok, _, f = m.cmd("cont")
    time.sleep(0.2)
    ok, _, f = m.cmd("stop")
    check(ok and f.get("reason") == "monitor", "stop again after cont")
    err = finish(p, m, "busy")
    check(p.returncode == 0, "quit: exit 0 (%d)" % p.returncode)

    # ---- stop while every machine waits for host input ----
    rfd, wfd = os.pipe()
    p, m = start(echo_elf, echo_elf, "--console", "b/stdio", stdin=rfd)
    os.close(rfd)
    m.cmd("cont")
    time.sleep(0.3)
    ok, _, f = m.cmd("stop")
    check(ok and f.get("reason") == "monitor", "stop while both wait for host input (%s)" % f)
    m.cmd("cont")
    os.write(wfd, b"hiq")
    ok, _, f = m.cmd("wait")
    check(ok and f.get("state") == "ended" and f.get("machine") == "b",
          "b's input wakes it, its 'q' ends the run (%s)" % f)
    os.close(wfd)
    err = finish(p, m, "input")
    check(p.returncode == 0, "exit 0 (%d) %s" % (p.returncode, err[-300:]))

    # ---- slots, recorded ----
    log = os.path.join(tmp, "w.log")
    slots = ["-o", "a/slot=1", "-o", "b/slot=1", "-o", "a/disk=1", "-o", "b/disk=1", "--console", "b/null", "--trace",
             "slot,machine=a", "--trace", "slot,machine=b"]
    p, m = start(cons_elf, echo_elf, *slots, "--record", log)
    ok, lines, _ = m.cmd("slot")
    check(not ok and "machines: a, b" in lines[0], "slot names its machine (%s)" % lines)
    m.cmd("cont")
    time.sleep(0.2)
    ticks = []
    for name, card in (("b", "card2"), ("a", "-"), ("b", "-"), ("a", "card2"), ("b", "card2")):
        ok, lines, f = m.cmd("slot %s/slot0 %s" % (name, card))
        ticks.append(f.get("tick"))
        check(ok and f.get("tick"), "slot %s/slot0 %s: %s" % (name, card, lines))
        time.sleep(0.05)
        ok, lines, _ = m.cmd("slot %s/slot0" % name)
        check(ok and lines and lines[0].startswith("slot0 in=%s " % card)
              and "asked=" not in lines[0], "made (%s)" % lines)
    ok, lines, _ = m.cmd("medium")
    check(not ok and "machines: a, b" in lines[0], "medium names its machine (%s)" % lines)
    drives = []
    for name, store in (("b", "b.blue"), ("a", "-"), ("b", "-"), ("a", "a.red")):
        ok, lines, f = m.cmd("medium %s/disk0.a %s" % (name, store))
        drives.append(f.get("tick"))
        check(ok and f.get("tick"), "medium %s/disk0.a %s: %s" % (name, store, lines))
        time.sleep(0.05)
        ok, lines, _ = m.cmd("medium %s/disk0.a" % name)
        check(ok and lines and lines[0] == "disk0.a in=%s media=%s.red,%s.blue waiting=0"
              % (store, name, name), "made (%s)" % lines)
    check("wake" in drives, "one asked of a drive of a machine asleep (%s)" % drives)
    p.send_signal(signal.SIGINT)   # ends the recording at a bound of the world's time
    err = p.communicate(timeout=60)[1].decode()
    made = sorted(ln for ln in err.splitlines() if ": slot: " in ln)
    check(len(made) == 5 and "recorded 9 entries" in err, "nine changes recorded (%s): %s"
          % (ticks, err[-600:]))
    check("wake" in ticks, "one asked of a machine asleep (%s)" % ticks)
    for how in ([], ["--jit"], ["--threads=2"], ["--threads=2", "--jit"]):
        r = subprocess.run([runner, "-b", "pair-test", "--image", "a=" + cons_elf, "--image",
                            "b=" + echo_elf, "--console", "a/file:" + os.path.join(tmp, "a.txt")]
                           + slots + how + ["--replay", log], stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=60)
        again = sorted(ln for ln in r.stderr.splitlines() if ": slot: " in ln)
        check(r.returncode == 124 and "digest agrees" in r.stderr and again == made,
              "replayed %s, exit %d: %s" % (how, r.returncode, r.stderr[-300:]))

    # ---- events, recorded ----
    log = os.path.join(tmp, "e.log")
    keys = ["-o", "b/kbd=1", "--input", "tool", "--console", "b/null"]
    p, m = start(cons_elf, echo_elf, *keys, "--record", log)
    ok, lines, _ = m.cmd('event "press a"')
    check(not ok and "name the machine" in lines[0], "event without a stream (%s)" % lines)
    ok, lines, _ = m.cmd('event /nix "press a"')
    check(not ok, "event of no stream (%s)" % lines)
    ok, lines, _ = m.cmd("event /input")
    check(not ok and "event [/STREAM] LINE" in lines[0], "event with no line (%s)" % lines)
    m.cmd("cont")
    time.sleep(0.2)
    when = []
    for line in ("press a", "move 1 2", "press b"):
        ok, lines, f = m.cmd('event /input "%s"' % line)
        when.append(f.get("tick"))
        check(ok and f.get("tick"), "event /input %s (%s)" % (line, lines))
        time.sleep(0.05)
    m.cmd("hart b/hart0")
    ok, lines, _ = m.cmd("event")
    check(ok and len(lines) == 1 and lines[0].startswith("/input input-tool by ")
          and "to come" not in lines[0], "all in (%s)" % lines)
    check("later" in when, "one entered while its machine sleeps (%s)" % when)
    p.send_signal(signal.SIGINT)
    err = p.communicate(timeout=60)[1].decode()
    check("recorded 3 entries" in err, "three entries recorded: %s" % err[-600:])
    for how in ([], ["--jit"], ["--threads=2"], ["--threads=2", "--jit"]):
        r = subprocess.run([runner, "-b", "pair-test", "--image", "a=" + cons_elf, "--image",
                            "b=" + echo_elf, "--console", "a/file:" + os.path.join(tmp, "a.txt")]
                           + keys + how + ["--replay", log], stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=60)
        check(r.returncode == 124 and "digest agrees" in r.stderr,
              "events replayed %s, exit %d: %s" % (how, r.returncode, r.stderr[-300:]))
    both = ["-o", "b/kbd=1", "--input", "tool", "--console", "b/null"]
    p, m = start(echo_elf, echo_elf, *both)
    m.cmd("cont")
    time.sleep(0.3)
    ok, _, f = m.cmd("status")
    check(ok and f.get("state") == "running", "both asleep: the world waits (%s)" % f)
    ok, lines, _ = m.cmd('event /input "press a"')
    check(ok, "event while both sleep (%s)" % lines)
    time.sleep(0.1)
    m.cmd("hart b/hart0")
    ok, lines, _ = m.cmd("event")
    check(ok and "to come" not in lines[0], "it came in (%s)" % lines)
    finish(p, m, "event")
finally:
    shutil.rmtree(tmp, ignore_errors=True)

print("world-monitor-check: %s" % ("PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)

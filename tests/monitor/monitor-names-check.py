#!/usr/bin/env python3
"""monitor-names-check.py - hart= and space= in the monitor's commands.

    monitor-names-check.py UAM_TEST_RUN RV_ELF MIPS_ELF

On rv32-mips-test (hart0 an RV32 from RV_ELF, hart1 a big-endian MIPS32 from MIPS_ELF, one
space "bus"; the MIPS code is at 0x80020000, kseg0 of physical 0x20000), checks: "hart"
shows and selects a hart, by name and with the machine's name; "cpu" is refused, naming
"hart"; registers, cpustate, history and the memory commands act on the selected hart or on
the one hart= names, memory also through space=; a breakpoint and "until" on one hart; guards
and watches, mmio-rule and trace with their selectors as items of their lists; "map
space="; "bricks", "lines", "dev" and "irq" through the resolver; status and the events
name harts; --monitor-log replays the hart a command was for; the errors list what there is.
"""
import os
import socket
import subprocess
import sys
import tempfile
import time

runner, rv, mips = sys.argv[1:4]
MAIN = "0x80020020"
fails = 0
tmp = tempfile.mkdtemp(prefix="monitor-names.")
BASE = [runner, "-b", "rv32-mips-test", "--image", "mips=" + mips]


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


def start(*extra):
    path = os.path.join(tmp, "m%d.sock" % time.monotonic_ns())
    p = subprocess.Popen(BASE + ["--monitor", "unix:" + path, "--monitor-wait"] + list(extra) + [rv],
                         stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    for _ in range(500):
        if os.path.exists(path):
            break
        time.sleep(0.01)
    return p, path


class Mon:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.settimeout(20)
        self.s.connect(path)
        self.f = self.s.makefile("rw")
        self.events = []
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
                self.events.append(l)
            elif l.startswith("#t "):
                rest = l[3:]
                return rest == "ok", out, rest[7:] if rest.startswith("error: ") else None
            else:
                out.append(l)


def fields(lines):
    return dict(l.split(": ", 1) for l in lines if ": " in l)


def finish(p):
    try:
        out, err = p.communicate(timeout=30)
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
        return None, out, err
    return p.returncode, out, err


for jit in ([], ["--jit"]):
    name = "jit" if jit else "interp"
    p, path = start(*jit, "-n", "400000")
    m = Mon(path)

    # ---- selecting a hart ---------------------------------------------------------------
    ok, out, _ = m.cmd("status")
    st = fields(out)
    check(ok and st.get("harts") == "hart0 hart1" and out[0].startswith("hart0 pc=0x10000 ")
          and out[1].startswith("hart1 pc=0x80020000 "), "%s: status names the harts (%s)" % (name, out))
    ok, out, _ = m.cmd("hart")
    check(ok and fields(out) == {"hart": "hart0", "harts": "hart0 hart1"},
          "%s: hart shows the selection (%s)" % (name, out))
    ok, out, _ = m.cmd("hart main/hart1")
    check(ok and fields(out).get("hart") == "hart1", "%s: hart main/hart1 selects it" % name)
    ok, out, _ = m.cmd("reg r29")
    check(ok and "r29" in fields(out), "%s: reg on the selected hart (the MIPS)" % name)
    ok, _, err = m.cmd("reg a0")
    check(ok is False and "no register 'a0' (registers: r0 r1" in err,
          "%s: a register of the other ISA is refused, listing the hart's" % name)
    ok, out, _ = m.cmd("reg a0 hart=hart0")
    check(ok and "a0" in fields(out), "%s: reg a0 hart=hart0 (the RV32)" % name)
    ok, _, err = m.cmd("cpu 1")
    check(ok is False and "hart [NAME]" in err and "(harts: hart0 hart1)" in err,
          "%s: cpu is refused, naming hart (%s)" % (name, err))
    ok, _, err = m.cmd("hart hart7")
    check(ok is False and 'no brick "hart7" in machine main (harts: hart0 hart1)' in err,
          "%s: an unknown hart lists the harts (%s)" % (name, err))
    ok, _, err = m.cmd("regs hart=uart0")
    check(ok is False and "uart0 of main is a device, not a hart" in err,
          "%s: hart= of a device (%s)" % (name, err))
    ok, _, err = m.cmd("regs space=bus")
    check(ok is False and "this takes hart=, not space=" in err, "%s: regs takes no space= (%s)"
          % (name, err))
    ok, _, err = m.cmd("x 0 4 hart=hart0 hart=hart1")
    check(ok is False and "hart= given twice" in err, "%s: a selector given twice (%s)" % (name, err))
    ok, out, _ = m.cmd("cpustate hart=hart1")
    check(ok and out and "endian=big" in out[0], "%s: cpustate hart=hart1 (%s)" % (name, out[:1]))
    m.cmd("hart hart0")

    # ---- a breakpoint and until on one hart ----------------------------------------------
    ok, out, _ = m.cmd("break add %s hart=hart1" % MAIN)
    ok2, out2, _ = m.cmd("break list")
    check(ok and out2 == ["1 pc=%s hart=hart1 hits=0" % MAIN], "%s: break list (%s)" % (name, out2))
    m.cmd("cont")
    ok, out, _ = m.cmd("wait")
    ok2, out2, _ = m.cmd("reg pc hart=hart1")
    check(fields(out).get("reason") == "break 1" and fields(out2).get("pc") == "0x80020020",
          "%s: the breakpoint on hart1 stops there (%s)" % (name, fields(out)))
    m.cmd("break del all")
    ok, out, _ = m.cmd("until 0x8002003c hart=hart1")
    ok2, out2, _ = m.cmd("reg pc hart=hart1")
    check(fields(out).get("reason") == "until" and fields(out2).get("pc") == "0x8002003c",
          "%s: until hart=hart1 (%s)" % (name, fields(out)))

    # ---- memory ------------------------------------------------------------------------
    ok, out, _ = m.cmd("x %s 8 w4 hart=hart1" % MAIN)
    check(ok and out == ["0000000080020020: 0x27bdfff0 0x40047801"],
          "%s: x through hart1 (kseg0, big endian words) (%s)" % (name, out))
    ok, out, _ = m.cmd("x %s 4" % MAIN)
    check(ok is False or out != ["0000000080020020: 27 bd ff f0"],
          "%s: the same address through hart0 is not the MIPS code" % name)
    ok, out, _ = m.cmd("x 0x20020 4 space=bus")
    ok2, out2, _ = m.cmd("x p:0x20020 4 space=bus")
    check(ok and ok2 and out[0].startswith("0000000000020020: 27 bd ff f0") and out == out2,
          "%s: x in space bus (through its first hart; physically) (%s)" % (name, out))
    ok, _, _ = m.cmd("write p:0x80000 w4 0x11223344 hart=hart1")
    ok2, out2, _ = m.cmd("x p:0x80000 4 space=bus")
    check(ok and ok2 and out2[0].startswith("0000000000080000: 11 22 33 44"),
          "%s: write w4 hart=hart1 in its byte order (%s)" % (name, out2))
    ok3, out3, _ = m.cmd("x 0x80020020 4 space=bus hart=hart1")
    check(ok3 and out3[0].startswith("0000000080020020: 27 bd ff f0"),
          "%s: hart= and space= together (%s)" % (name, out3))
    dumped = os.path.join(tmp, "d-%s.bin" % name)
    ok, out, _ = m.cmd("dump %s+8=%s hart=hart1" % (MAIN, dumped))
    with open(dumped, "rb") as f:
        check(ok and f.read() == bytes.fromhex("27bdfff040047801"), "%s: dump hart=hart1" % name)
    ok, _, err = m.cmd("x 0 4 space=nope")
    check(ok is False and "(spaces: bus)" in err, "%s: an unknown space lists the spaces" % name)

    # ---- map, bricks, lines, dev, irq -----------------------------------------------------
    ok, out, _ = m.cmd("map space=bus")
    check(ok and any(l.endswith(" uart0") for l in out), "%s: map space=bus (%s)" % (name, out[:2]))
    ok, _, err = m.cmd("map hart=hart0")
    check(ok is False and "this takes space=, not hart=" in err, "%s: map takes no hart=" % name)
    ok, out, _ = m.cmd("bricks main/hart1")
    check(ok and out == ["hart mips32 hart1"], "%s: bricks main/hart1 (%s)" % (name, out))
    ok, out, _ = m.cmd("lines main/hart1")
    check(ok and out and all(l.startswith("hart1:") for l in out), "%s: lines main/hart1" % name)
    ok, out, _ = m.cmd("dev main/uart0")
    check(ok and fields(out).get("type"), "%s: dev main/uart0" % name)
    ok, _, err = m.cmd("dev b/uart0")
    check(ok is False and 'no machine "b" (machines: main)' in err, "%s: dev b/uart0 (%s)" % (name, err))
    ok, out, _ = m.cmd("irq main/hart1:hw4 1")
    ok2, _, _ = m.cmd("irq hart1:hw4 0")
    check(ok and fields(out).get("line") == "hart1:hw4" and ok2, "%s: irq main/hart1:hw4" % name)

    # ---- history, guards, watches, trace, mmio-rule, rules --------------------------------
    ok, out, _ = m.cmd("history on 4 hart=hart1")
    m.cmd("step 100")
    ok, out, _ = m.cmd("history hart=hart1")
    ok2, _, err = m.cmd("history")
    check(ok and len(out) == 5 and out[0].startswith("hart1: the last 4 events") and ok2 is False
          and "none is kept for hart0" in err, "%s: history on hart1 alone (%s)" % (name, err))
    ok, out, _ = m.cmd("guard add p:0x100000+4:w,space=bus")
    ok2, out2, _ = m.cmd("watch add 0x100000+4,space=bus")
    ok3, out3, _ = m.cmd("guard list")
    check(ok and ok2 and out3 == ["1 p:0x100000+4:w,space=bus hits=0"],
          "%s: guard and watch with space= (%s)" % (name, out3))
    ok, _, err = m.cmd("guard add 0x100000+4,hart=hart1")
    check(ok is False and "this takes space=, not hart=" in err, "%s: guard takes no hart=" % name)
    m.cmd("guard del all")
    m.cmd("watch del all")
    ok, out, _ = m.cmd("trace on blocks,hart=hart1")
    check(ok and fields(out).get("hart") == "hart1" and fields(out).get("traces") == "blocks",
          "%s: trace on blocks,hart=hart1 (%s)" % (name, out))
    m.cmd("step 50")
    ok, out, _ = m.cmd("trace off blocks")
    ok, out, _ = m.cmd("mmio-rule 0x200000=fixed:0x5,space=bus")
    check(ok and fields(out).get("rule") == "mon-rule0-0x200000", "%s: mmio-rule space=bus" % name)
    ok, out, _ = m.cmd("rule add pc=0x8002003c,hart=hart1,count=1,name=mips,stop")
    m.cmd("cont")
    ok, out, _ = m.cmd("wait")
    check(fields(out).get("reason") == "rule mips", "%s: a rule with hart= (%s)" % (name, fields(out)))
    ok, out, _ = m.cmd("reset hart=hart1")
    check(ok and fields(out) == {"hart": "hart1", "pc": "0x80020000"}, "%s: reset hart=hart1 (%s)"
          % (name, out))
    m.cmd("quit")
    rc, _, err = finish(p)
    check(rc == 0, "%s: quit (%s)" % (name, rc))
    blocks = [l for l in err.decode().splitlines() if l.startswith("blk ")]
    check(blocks and all(l.endswith(" hart=hart1") for l in blocks),
          "%s: the block trace is hart1's alone (%d lines)" % (name, len(blocks)))

# ---- --monitor-log keeps the hart -------------------------------------------------------
log = os.path.join(tmp, "s.log")
p, path = start("--monitor-log", log, "-d", "-n", "20000")
m = Mon(path)
m.cmd("hart hart1")
m.cmd("reg r8 0x4242")
m.cmd("hart hart0")
m.cmd("reg s1 0x99")
m.cmd("cont")
rc1, _, err1 = finish(p)
with open(log) as f:
    logged = [l.split(" ", 1)[1].rstrip("\n") for l in f if l.startswith("@")]
check(logged == ["hart hart1", "reg r8 0x4242", "hart hart0", "reg s1 0x99"],
      "the log names the hart (%s)" % logged)
r = subprocess.run(BASE + ["--monitor-script", log, "-d", "-n", "20000", rv], capture_output=True,
                   timeout=60)
keep = lambda e: [l for l in e.decode().splitlines() if not l.startswith("uam-run: monitor")]
check(r.returncode == rc1 and keep(r.stderr) == keep(err1), "the replay is the same run")

print("monitor-names-check: %s" % ("ok" if not fails else "%d failed" % fails))
sys.exit(1 if fails else 0)

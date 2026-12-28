#!/usr/bin/env python3
"""ppc64-gdb-check.py - gdb itself on the 64-bit PowerPC board.

    ppc64-gdb-check.py RUNNER SELFTEST VECTEST

Runs the self-test under --gdb with gdb-multiarch (or the gdb named by GDB) as the client,
driven by gdb's own Python, and checks that gdb takes the target description (64-bit
big-endian PowerPC, its registers under gdb's numbers); breakpoints by name on a function
called locally and at an address; the backtrace; registers and memory read and written, the
guest going on with what was written; single steps through mtmsrd and rfid into 32-bit mode
and back, with the pc, the MSR and a 64-bit GPR intact; a watchpoint; and the run ending with
the guest's own verdict. With the vector facility on, the vector registers, the VSCR and
VRSAVE are read and written by gdb and by the guest's code. Both backends. Exit status 77
without a gdb that knows the architecture and has Python.
"""
import os
import random
import re
import select
import shutil
import subprocess
import sys
import tempfile
import time

runner, selftest, vectest = sys.argv[1:4]
gdb = os.environ.get("GDB") or shutil.which("gdb-multiarch") or shutil.which("gdb")
if gdb is None or "ok ppc64" not in subprocess.run(
        [gdb, "-nx", "-batch", "-ex", "set architecture powerpc:common64", "-ex", "python print('ok ppc64')"],
        stdin=subprocess.DEVNULL, capture_output=True, text=True).stdout:
    print("no gdb with Python and powerpc:common64")
    sys.exit(77)

COMMON = r'''
import gdb
def x(c): return gdb.execute(c, to_string=True)
def check(ok, what): print(("[ ok ] " if ok else "[FAIL] ") + what)
M = (1 << 64) - 1
def reg(n): return int(gdb.parse_and_eval("(unsigned long long)$" + n)) & M
def mem(a): return int.from_bytes(gdb.selected_inferior().read_memory(a, 8).tobytes(), "big")
def insn(a): return int.from_bytes(gdb.selected_inferior().read_memory(a, 4).tobytes(), "big")
def is_op(w, xo): return w >> 26 == 31 and (w >> 1 & 0x3FF) == xo
SF = 1 << 63
x("set confirm off"); x("set pagination off")
x("target remote localhost:%s" % PORT)
'''

# mtmsrd is 31/178, rfid 19/18; t_mode32's first two mtmsrd go to 32-bit mode and back.
SELFTEST = COMMON + r'''
check("powerpc:common64" in x("show architecture") and "big endian" in x("show endian"),
      "gdb took the description: " + x("show architecture").strip())
check(reg("pc") == 0x3000 and reg("msr") >> 60 == 9, "at the entry point, MSR[SF] and MSR[HV]")

bp = gdb.Breakpoint("run")
x("continue")
f = gdb.newest_frame()
check(f.name() == "run" and f.older().name() == "main", "a breakpoint on a function by its name: %s" % f.name())
check(reg("lr") == f.older().pc(), "lr is the caller's pc")
bp.delete()

# registers and memory, written and read back, each its own
keep = reg("r20"), reg("r21")
x("set $r20 = 0xfedcba9876543210"); x("set $r21 = 0x0123456789abcdef")
check(reg("r20") == 0xfedcba9876543210 and reg("r21") == 0x0123456789abcdef, "64-bit GPRs")
x("set $f7 = 1.5"); check(float(gdb.parse_and_eval("$f7")) == 1.5, "an FPR")
cr, xer = reg("cr"), reg("xer")
x("set $cr = 0x12345678"); check(reg("cr") == 0x12345678, "the CR"); x("set $cr = %d" % cr)
x("set $xer = 0xe000007f"); check(reg("xer") == 0xe000007f, "the XER"); x("set $xer = %d" % xer)
ctr = reg("ctr"); x("set $ctr = 0x8000000000000001"); check(reg("ctr") == 0x8000000000000001, "the CTR")
x("set $ctr = %d" % ctr)
x("set $r20 = %d" % keep[0]); x("set $r21 = %d" % keep[1])
HIGH = 0x100800000                         # RAM above 4 GiB, which nothing uses
x("set {unsigned long}0x%x = 0x1122334455667788" % HIGH)
check(mem(HIGH) == 0x1122334455667788 and insn(HIGH + 4) == 0x55667788, "memory above 4 GiB, big-endian")

# single steps through a change of the computation mode
def to_op(fn, test):
    """Run into fn and on to its first instruction for which test(word) holds."""
    b = gdb.Breakpoint(fn); x("continue"); b.delete()
    a = reg("pc")
    while not test(insn(a)):
        a += 4
    b = gdb.Breakpoint("*0x%x" % a); x("continue"); b.delete()
    check(reg("pc") == a, "a breakpoint at an address, 0x%x" % a)
    return a
a = to_op("t_rfid", lambda w: w == 0x4C000024)
x("stepi")
check(not reg("msr") & SF and reg("pc") == a + 4, "a step through rfid to 32-bit mode")
x("stepi")                                 # the mfmsr there
while insn(reg("pc")) != 0x44000002:
    x("stepi")
x("stepi")
check(reg("pc") == 0xC00 and reg("msr") & SF, "sc is taken in 64-bit mode: pc 0x%x" % reg("pc"))
a = to_op("t_mode32", lambda w: is_op(w, 178))
keep = reg("r22"); x("set $r22 = 0xaaaabbbbccccdddd")
before = reg("msr")
x("stepi")
check(reg("pc") == a + 4 and before & SF and reg("msr") == before & ~SF, "a step through mtmsrd to 32-bit mode")
check(reg("r22") == 0xaaaabbbbccccdddd, "a GPR's high half in 32-bit mode")
x("set $r22 = %d" % keep)
n = 0
while not reg("msr") & SF and n < 5000:
    x("stepi"); n += 1
check(reg("msr") == before and is_op(insn(reg("pc") - 4), 178), "%d steps in 32-bit mode, then the step back" % n)

w = gdb.Breakpoint("n_pass", gdb.BP_WATCHPOINT)
v = int(gdb.parse_and_eval("n_pass"))
x("continue")
check(int(gdb.parse_and_eval("n_pass")) == v + 1, "a watchpoint: the next check passed")
w.delete()
x("detach")
'''

VECTEST = COMMON + r'''
gdb.Breakpoint("t_logic"); x("continue")
def vr(n):
    return sum((int(gdb.parse_and_eval("$vr%d.v4_int32[%d]" % (n, i))) & 0xFFFFFFFF) << (96 - 32 * i)
               for i in range(4))
def set_vr(n, v):
    for i in range(4):
        x("set $vr%d.v4_int32[%d] = 0x%x" % (n, i, v >> (96 - 32 * i) & 0xFFFFFFFF))
A, B = 0x00112233445566778899aabbccddeeff, 0x0123456789abcdeffedcba9876543210
set_vr(1, A); set_vr(31, B)
check(vr(1) == A and vr(31) == B, "vector registers written and read")
check(int(gdb.parse_and_eval("$vr1.v16_int8[1]")) == 0x11, "element 1 is the second byte")
x("set $vscr = 0x10001"); check(reg("vscr") == 0x10001, "the VSCR"); x("set $vscr = 0")
x("set $vrsave = 0x80000001"); check(reg("vrsave") & 0xFFFFFFFF == 0x80000001, "VRSAVE")
# vxor v2,v1,v31 in place of the next instruction, stepped, with MSR[VEC] on
msr, pc, word = reg("msr"), reg("pc"), insn(reg("pc"))
x("set $msr = $msr | 0x2000000")
x("set {unsigned int}$pc = 0x%x" % (4 << 26 | 2 << 21 | 1 << 16 | 31 << 11 | 1220))
x("stepi")
check(reg("pc") == pc + 4 and vr(2) == A ^ B, "the guest computes with what gdb wrote")
x("set {unsigned int}%d = 0x%x" % (pc, word)); x("set $pc = %d" % pc); x("set $msr = %d" % msr)
x("detach")
'''

fails = 0


def session(what, image, script, args):
    """The runner under --gdb with gdb on it; the guest runs on when gdb leaves."""
    global fails
    for _ in range(20):
        port = random.randrange(20000, 32000)
        p = subprocess.Popen([runner, "-b", "ppc64-ref", "--gdb", str(port), *args, image],
                             stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        while b"localhost:%d" % port not in err and time.time() < end:
            r, _, _ = select.select([p.stderr], [], [], max(0, end - time.time()))
            d = os.read(p.stderr.fileno(), 4096) if r else b""
            if not d:
                break
            err += d
        if b"localhost:%d" % port in err:
            break
        p.kill()
        err += p.communicate()[1]
        if b"cannot listen" not in err:
            sys.exit("the runner did not open its stub: " + err.decode()[-300:])
    else:
        sys.exit("no free port for the stub")
    with tempfile.NamedTemporaryFile("w", suffix=".py") as f:
        f.write("PORT = %d\n" % port + script)
        f.flush()
        g = subprocess.run([gdb, "-nx", "-batch", "-x", f.name, image], stdin=subprocess.DEVNULL,
                           capture_output=True, text=True, timeout=300)
    try:
        out, err = p.communicate(timeout=120)
    except subprocess.TimeoutExpired:
        p.kill()
        out, err = p.communicate()
    want = script.count("check(") - COMMON.count("check(") + (1 if "to_op" in script else 0)
    got = re.findall(r"^\[(?: ok |FAIL)\] .*$", g.stdout, re.M)
    print("%s:" % what)
    print("\n".join(got))
    fails += sum(1 for s in got if s.startswith("[FAIL]"))
    if len(got) != want or p.returncode != 0 or b"SELFTEST PASS" not in out:
        fails += 1
        print("[FAIL] %d of %d checks; the runner ended with %s\n%s%s%s" % (
            len(got), want, p.returncode, g.stderr[-1500:], out.decode()[-500:], err.decode()[-500:]))


for mode in ([], ["--jit"]):
    name = "JIT" if mode else "interpreter"
    session("self-test, " + name, selftest, SELFTEST, mode)
    session("vectors, " + name, vectest, VECTEST, ["-o", "altivec=1"] + mode)
sys.exit(1 if fails else 0)

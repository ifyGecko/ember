#!/usr/bin/env python3
"""calls-run.py - calls answered by an instrument, end to end (uam/calls.h, REDESIGN 26.3) on
rv32-test -o calls=1 with tests/firmware/callstest.c.

    calls-run.py UAM_TEST_RUN UAM_MON CALLSTEST.ELF

  run       the guest's checks, the same digest on the JIT; the exceptions counted are the
            declined calls and no others
  trace     --trace call: a line a call, who answered; none otherwise, and not in "all"
  record    recorded, replayed on both backends; refused without the instrument
  snapshot  refused without the instrument
  host      a handler that consults the host (-o calls=host): --record, --replay and fuzzing
            refused before the run, exit 2, naming it; a plain run and a snapshot are not
  fuzz      an answered call is no crash of the class trap, a declined one is
  gdb       a breakpoint at a call, and a step over it: behind it if answered, in the guest's
            vector if declined
  monitor   the same
"""
import os
import random
import re
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import time

runner, mon, elf = sys.argv[1:4]
fails = 0
tmp = tempfile.mkdtemp()


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


def run(*args, calls="1"):
    p = subprocess.run([runner, "-b", "rv32-test", "-o", "calls=" + calls] + list(args) + [elf],
                       stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=120)
    return p.returncode, p.stdout, p.stderr


def digest(err):
    m = re.search(r"^uam-run: state digest ([0-9a-f]+)$", err, re.M)
    return m and m.group(1)


rc, out, err = run("--state-digest", "--trace", "call,exc")
want = digest(err)
plain = run("--state-digest")
check(rc == 0 and "calls: PASS" in out, "the guest's checks: exit %d %s" % (rc, out[-120:]))
check(want and digest(plain[2]) == want, "the trace changes nothing")
rc2, out2, err2 = run("--state-digest", "--jit")
check(rc2 == 0 and out2 == out and digest(err2) == want, "the JIT: the same digest")
calls = re.findall(r"^call: (\w+) number=(\d+) pc=0x([0-9a-f]+) (answered by calls0|declined|"
                   r"not offered) icount=(\d+)$", err, re.M)
answered = [c for c in calls if c[3].startswith("answered")]
declined = [c for c in calls if c[3] == "declined"]
excs = re.findall(r"^exc: kind=\d+ \(trap\)", err, re.M)
check(len(declined) == 80 and len(answered) > 800 and len(excs) == len(declined),
      "the trace: %d answered, %d declined, %d exceptions" % (len(answered), len(declined), len(excs)))
check({c[0] for c in calls} == {"system", "break"}, "both classes offered")
check("call:" not in run("--trace", "all")[2] and "call:" not in plain[2], "opt-in, not in all")
rc3, _, err3 = run("--trace", "call", calls="0")
check("call: system number=0" in err3 and "not offered icount" in err3 and "answered" not in err3,
      "the trace with no instrument")

log, snap = os.path.join(tmp, "c.log"), os.path.join(tmp, "c.snap")
rc, _, err = run("--record", log, "--state-digest")
check(rc == 0 and digest(err) == want, "recorded")
for back in ([], ["--jit"]):
    rc, _, err = run("--replay", log, "--state-digest", *back)
    check(rc == 0 and digest(err) == want and "every machine's state digest agrees" in err,
          "replayed %s: %s" % (back, err[-200:]))
rc, _, err = run("--replay", log, calls="0")
check(rc == 2 and "refused" in err, "a replay without it refused: %d %s" % (rc, err[-200:]))
rc, _, err = run("-n", "9000", "--save-snapshot", snap)
rc, _, err = run("--load-snapshot", snap, calls="0")
check(rc == 2 and "callsrv" in err, "a snapshot without it refused: %d %s" % (rc, err[-200:]))

named = "main/calls0 (calls-host)"
seeds = os.path.join(tmp, "in")
os.mkdir(seeds)
with open(os.path.join(seeds, "1"), "w") as f:
    f.write("abcd")
hlog = os.path.join(tmp, "h.log")
for what, args in (("--record", ["--record", hlog]), ("--replay", ["--replay", log]),
                   ("fuzzing", ["--fuzz-begin", "0x" + answered[3][2], "--fuzz-replay", seeds,
                                "--fuzz-input", "mem:0x80f00000,max=4"])):
    rc, out, err = run(*args, calls="host")
    check(rc == 2 and named in err and "is nondeterministic, and determinism is needed" in err
          and "calls:" not in out, "a host handler, %s refused: %d %s" % (what, rc, err[-300:]))
rc, out, err = run("--state-digest", calls="host")
check(rc == 0 and "calls: PASS" in out, "a host handler runs")
rc, _, err = run("-n", "9000", "--save-snapshot", snap, calls="host")
check(rc in (0, 124) and os.path.exists(snap), "and is snapshotted: %d %s" % (rc, err[-200:]))

# a few calls behind work()'s first declined one there is no other
after = [c for c in calls if int(c[4]) > int(declined[0][4])]
for what, begin, end, crash in (("answered", after[0][2], None, False), ("declined", declined[0][2], None, True)):
    rc, out, err = run("--fuzz-begin", "0x" + begin, "--fuzz-end", "0x" + after[6][2], "--fuzz-replay",
                       seeds, "--fuzz-input", "mem:0x80f00000,max=4", "--fuzz-crash-exc", "trap")
    got = "crash" in out + err and "trap" in out + err
    check(got == crash, "fuzzing: %s calls are%s crashes of the class trap: %s"
          % (what, "" if crash else " no", (out + err)[-300:]))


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

    def pc(self):
        return int.from_bytes(bytes.fromhex(self.cmd("p20")), "little")


def gdb_launch(extra):
    for _ in range(20):
        port = random.randrange(20000, 32000)
        p = subprocess.Popen([runner, "-b", "rv32-test", "-o", "calls=1", "--gdb", str(port)] + extra
                             + [elf], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        want_ = re.compile(rb"localhost:%d(?!\d)" % port)
        while not want_.search(err) and time.time() < end:
            r, _, _ = select.select([p.stderr], [], [], max(0, end - time.time()))
            d = os.read(p.stderr.fileno(), 4096) if r else b""
            if not d:
                break
            err += d
        if want_.search(err):
            return p, port
        p.kill()
        _, rest = p.communicate()
        if b"cannot listen" not in err + rest:
            sys.exit("the runner did not open its stub: " + (err + rest).decode()[-300:])
    sys.exit("no free port for the stub")


yes, no = int(answered[0][2], 16), int(declined[0][2], 16)
for back in ([], ["--jit"]):
    p, port = gdb_launch(back)
    g = Rsp(port)
    g.cmd("?")
    g.cmd("Z0,%x,2" % yes)
    g.cmd("c")
    at = g.pc()
    g.cmd("s")
    check(at == yes and g.pc() == yes + 4, "gdb %s: a step over an answered call: 0x%x to 0x%x"
          % (back, at, g.pc()))
    g.cmd("z0,%x,2" % yes)
    g.cmd("Z0,%x,2" % (yes + 4))
    g.cmd("Z0,%x,2" % no)
    g.cmd("c")
    first = g.pc()
    g.cmd("z0,%x,2" % (yes + 4))
    g.cmd("c")
    at = g.pc()
    g.cmd("s")
    check(first in (yes + 4, no) and at == no and g.pc() not in (no, no + 4),
          "gdb %s: a declined call goes to the guest's vector: 0x%x to 0x%x" % (back, at, g.pc()))
    g.cmd("z0,%x,2" % no)
    r = g.cmd("c")
    out, _ = p.communicate(timeout=60)
    check(r.startswith("W00") and b"calls: PASS" in out, "gdb %s: the run ends well (%s)" % (back, r))

sock = os.path.join(tmp, "mon.sock")
p = subprocess.Popen([runner, "-b", "rv32-test", "-o", "calls=1", "--monitor", "unix:" + sock,
                      "--monitor-wait", elf], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                     stderr=subprocess.PIPE)
end = time.time() + 60
while not os.path.exists(sock) and time.time() < end:
    time.sleep(0.02)
m = subprocess.run([mon, "unix:" + sock, "-c", "break add 0x%x; cont; wait; step; status; "
                    "trace on call; trace; cont" % yes], capture_output=True, text=True, timeout=60)
said = m.stdout + m.stderr
check("0x%x" % (yes + 4) in said, "monitor: a step over an answered call: %s" % said[-600:])
check(re.search(r"\bcall\b", said) is not None, "monitor: trace on call")
p.kill()
p.communicate()
shutil.rmtree(tmp)
sys.exit(fails != 0)

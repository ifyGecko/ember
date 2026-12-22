#!/usr/bin/env python3
"""record-tools.py - the tools that write, end to end, while recording and during a replay
(uam/record.h, REDESIGN 23.13, stage B2).

    record-tools.py UAM_TEST_RUN UAM_MON ECHOTEST.ELF

rv32-test with echotest.elf (asleep until console input wakes it; 'q' ends it, status 0):
  gdb record      --record under --gdb: a memory write from the client is refused (an error
                  reply, a line naming the recorder), a read is free; the run goes on, the
                  console's input recorded, exit 0
  gdb replay      --replay under --gdb: the write goes ahead and ends the replay as diverged
                  ("by gdb"), exit 133
  monitor record  --record under --monitor: "write" refused (naming the recorder), "x" free;
                  the recording replays and agrees
  monitor replay  --replay under --monitor: "write" ends the replay as diverged, exit 133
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

runner, mon, elf = sys.argv[1:4]
fails = 0
tmp = tempfile.mkdtemp()


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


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

    def cmd(self, data):
        self.send(data)
        return self.reply()


def launch(extra, stdin):
    """The runner under --gdb PORT (a free one: a port held elsewhere makes it exit, "cannot
    listen", and another is tried), once it says the stub listens."""
    for _ in range(20):
        port = random.randrange(20000, 32000)
        p = subprocess.Popen([runner, "-b", "rv32-test", "--gdb", str(port), "--state-digest"]
                             + extra + [elf], stdin=stdin, stdout=subprocess.PIPE,
                             stderr=subprocess.PIPE)
        err, end = b"", time.time() + 60
        want = re.compile(rb"localhost:%d(?!\d)" % port)
        while not want.search(err) and time.time() < end:
            r, _, _ = select.select([p.stderr], [], [], max(0, end - time.time()))
            d = os.read(p.stderr.fileno(), 4096) if r else b""
            if not d:
                break
            err += d
        if want.search(err):
            return p, port, err
        p.kill()
        _, rest = p.communicate()
        err += rest
        if b"cannot listen" not in err:
            sys.exit("the runner did not open its stub: " + err.decode()[-300:])
    sys.exit("no free port for the stub")


def finish(p, err, stdin_bytes=None):
    out, rest = p.communicate(stdin_bytes, timeout=60)
    return p.returncode, out, (err + rest).decode()


log = os.path.join(tmp, "g.log")

# gdb record
p, port, err = launch(["--record", log], subprocess.PIPE)
g = Rsp(port)
g.cmd("?")
r = g.cmd("M80001000,4:07000000")
check(r.startswith("E"), "gdb record: a memory write refused (%s)" % r)
r = g.cmd("m80001000,4")
check(re.fullmatch(r"[0-9a-f]{8}", r) is not None, "gdb record: a read is free (%s)" % r)
g.send("c")
time.sleep(0.3)
p.stdin.write(b"ab")
p.stdin.flush()
time.sleep(0.3)
p.stdin.write(b"q")
p.stdin.flush()
r = g.reply()
check(r.startswith("W00"), "gdb record: the run's end reaches the client (%s)" % r)
rc, out, err = finish(p, err)
check(rc == 0 and "recorded 2 entries" in err and "recorder" in err,
      "gdb record: exit %d, the write's refusal named, the input recorded: %s" % (rc, err[-400:]))
check(b"echo: 3 bytes" in out, "gdb record: the console: %r" % out[-80:])

# gdb replay
p, port, err = launch(["--replay", log], subprocess.DEVNULL)
g = Rsp(port)
g.cmd("?")
r = g.cmd("M80001000,4:07000000")
check(r == "OK", "gdb replay: the write goes ahead (%s)" % r)
r = g.cmd("c")
check(r.startswith("W") or r.startswith("T") or r.startswith("S"),
      "gdb replay: the run's end reaches the client (%s)" % r)
if not r.startswith("W"):
    g.send("k")
rc, out, err = finish(p, err)
check(rc == 133 and "diverged" in err and "by gdb" in err,
      "gdb replay: the replay diverged, exit %d: %s" % (rc, err[-400:]))


def mon_launch(extra, stdin):
    sock = os.path.join(tmp, "mon.sock")
    if os.path.exists(sock):
        os.unlink(sock)
    p = subprocess.Popen([runner, "-b", "rv32-test", "--monitor", "unix:" + sock,
                          "--monitor-wait", "--state-digest"] + extra + [elf], stdin=stdin,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    end = time.time() + 60
    while not os.path.exists(sock) and time.time() < end:
        time.sleep(0.02)
    return p, sock


def mon_cmd(sock, cmds):
    m = subprocess.run([mon, "unix:" + sock, "-c", cmds], capture_output=True, text=True,
                       timeout=60)
    return m.returncode, m.stdout + m.stderr


mlog = os.path.join(tmp, "m.log")

# monitor record
p, sock = mon_launch(["--record", mlog], subprocess.PIPE)
mrc, mout = mon_cmd(sock, "write 0x80001000 w4 7")
check(mrc != 0 and "refused" in mout and "/recorder" in mout,
      "monitor record: write refused: %s" % mout.strip()[-200:])
mrc, mout = mon_cmd(sock, "x 0x80001000 4; cont")
check(mrc == 0, "monitor record: a read is free, the run goes on: %s" % mout.strip()[-200:])
time.sleep(0.3)
p.stdin.write(b"ab")
p.stdin.flush()
time.sleep(0.3)
rc, out, err = finish(p, b"", b"q")
check(rc == 0 and "recorded 2 entries" in err, "monitor record: exit %d: %s" % (rc, err[-300:]))
r = subprocess.run([runner, "-b", "rv32-test", "--replay", mlog, elf], stdin=subprocess.DEVNULL,
                   capture_output=True, text=True, timeout=60)
check(r.returncode == 0 and "every machine's state digest agrees" in r.stderr,
      "monitor record: the recording replays and agrees: %s" % r.stderr[-300:])

# monitor replay
p, sock = mon_launch(["--replay", mlog], subprocess.DEVNULL)
mrc, mout = mon_cmd(sock, "write 0x80001000 w4 7; cont")
rc, out, err = finish(p, b"")
check(rc == 133 and "diverged" in err and "by the monitor" in err,
      "monitor replay: the write ended the replay as diverged, exit %d: %s" % (rc, err[-300:]))

for f in os.listdir(tmp):
    os.unlink(os.path.join(tmp, f))
os.rmdir(tmp)
print("record-tools: %s" % ("PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)

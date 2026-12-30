#!/usr/bin/env python3
"""record-tools.py - the tools that write, end to end, while recording and during a replay
(uam/record.h, REDESIGN 23.13, stage B2).

    record-tools.py UAM_TEST_RUN UAM_MON ECHOTEST.ELF KBDTEST.ELF

rv32-test with echotest.elf (asleep until console input wakes it; 'q' ends it, status 0):
  gdb record      --record under --gdb: a memory write from the client is refused (an error
                  reply, a line naming the recorder), a read is free; the run goes on, the
                  console's input recorded, exit 0
  gdb replay      --replay under --gdb: the write goes ahead and ends the replay as diverged
                  ("by gdb"), exit 133
  monitor record  --record under --monitor: "write" refused (naming the recorder), "x" free;
                  the recording replays and agrees
  monitor replay  --replay under --monitor: "write" ends the replay as diverged, exit 133
  slot            the same guest with a slot (-o slot=1) changed with the monitor's "slot",
                  stopped and asleep, recorded: a change is input, taken and logged; "slot"
                  lists; the recording replays on the interpreter and the JIT, and from a
                  snapshot saved between the changes; the same commands without a recorder
                  change the same at the same ticks; what the command refuses
  medium          the same guest with a disk (-o disk=1) whose medium is changed with "medium",
                  stopped and asleep: the same in all of that
  slot replay     "slot" during a replay ends it as diverged (exit 133) and is made; one that
                  names nothing leaves the replay alone
  event           kbdtest.elf with --input tool: keys and the pointer entered with "event", stopped
                  and running, recorded; the recording replays on the interpreter and the JIT;
                  what the command refuses; "event" during a replay ends it as diverged; on a
                  scripted stream refused while recording and taken without; a guest asleep with
                  nothing else to wake it is waited for while the monitor is there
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

runner, mon, elf, kbd = sys.argv[1:5]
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


def mon_launch(extra, stdin, image=None):
    sock = os.path.join(tmp, "mon.sock")
    if os.path.exists(sock):
        os.unlink(sock)
    p = subprocess.Popen([runner, "-b", "rv32-test", "--monitor", "unix:" + sock,
                          "--monitor-wait", "--state-digest"] + extra + [image or elf], stdin=stdin,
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

# slot
slog, snap = os.path.join(tmp, "s.log"), os.path.join(tmp, "s.snap")
opts = ["-o", "slot=1", "--trace", "slot"]


def slot_session(extra):
    """The changes of one session: the runner's exit status, what it said, the changes' lines."""
    q, at = mon_launch(opts + extra, subprocess.PIPE)
    status, said = mon_cmd(at, "slot; slot slot0 card2; slot slot0; break list")
    check(status == 0 and "slot0 in=card occupants=card,card2" in said and "tick: 1" in said
          and "asked=card2@1" in said, "slot, stopped%s: %s" % (extra[:1], said.strip()[-300:]))
    for cmd, want in (("slot slot0 nix", "nix is not one of slot0's occupants"),
                      ("slot nix -", "nix"), ("slot plic -", "plic is no slot of machine main"),
                      ("slot slot0 - -", "slot [[MACHINE/]NAME [OCCUPANT|-]]")):
        status, said = mon_cmd(at, cmd)
        check(status != 0 and want in said, "refused, %s: %s" % (cmd, said.strip()[-200:]))
    mon_cmd(at, "cont")
    time.sleep(0.3)   # asleep by then: the change wakes the wait, not the guest
    status, said = mon_cmd(at, "slot slot0 -")
    check(status == 0 and "tick: " in said, "slot, asleep: %s" % said.strip()[-200:])
    time.sleep(0.1)
    status, said = mon_cmd(at, "slot")
    check("slot0 in=- " in said, "taken out: %s" % said.strip()[-200:])
    status, said = mon_cmd(at, "stop; snap save s %s; cont" % snap)
    check(status == 0, "a snapshot: %s" % said.strip()[-300:])
    time.sleep(0.1)
    mon_cmd(at, "slot slot0 card")
    time.sleep(0.1)
    code, _, said = finish(q, b"", b"q")
    return code, said, [ln for ln in said.splitlines() if ln.startswith("slot: ")]


rc, err, lines = slot_session(["--record", slog])
check(rc == 0 and "recorded 4 entries" in err and len(lines) == 3,
      "slot record: exit %d, three changes and a byte recorded: %s" % (rc, err[-400:]))
for how in ([], ["--jit"], ["--load-snapshot", snap], ["--load-snapshot", snap, "--jit"]):
    r = subprocess.run([runner, "-b", "rv32-test"] + opts + how + ["--replay", slog]
                       + ([] if snap in how else [elf]), stdin=subprocess.DEVNULL,
                       capture_output=True, text=True, timeout=60)
    got = [ln for ln in r.stderr.splitlines() if ln.startswith("slot: ")]
    check(r.returncode == 0 and "every machine's state digest agrees" in r.stderr
          and got == lines[-len(got):] and len(got) == (1 if snap in how else 3),
          "slot replay %s: the changes at their ticks: %s %s" % (how, got, r.stderr[-400:]))
rc, err, plain = slot_session([])
check(rc == 0 and plain == lines, "slot, not recorded: the same changes: %s" % plain)

# medium
dopts = ["-o", "disk=1", "--state-digest"]


def digest_of(said):
    m = re.search(r"uam-run: state digest ([0-9a-f]{16})", said)
    return m and m.group(1)


def medium_session(extra):
    q, at = mon_launch(dopts + extra, subprocess.PIPE)
    status, said = mon_cmd(at, "medium; medium disk0.a blue; medium disk0.a")
    check(status == 0 and "disk0.a in=red media=red,blue waiting=0" in said and "tick: 1" in said
          and "asked=blue@1" in said, "medium, stopped%s: %s" % (extra[:1], said.strip()[-300:]))
    for cmd, want in (("medium disk0.a nix", "nix is not one of disk0.a's media"),
                      ("medium nix -", "nix is no drive of machine main"),
                      ("medium other/disk0.a -", "other/disk0.a is no drive of machine main"),
                      ("medium disk0.a - -", "medium [[MACHINE/]DEVICE.DRIVE [STORE|-]]")):
        status, said = mon_cmd(at, cmd)
        check(status != 0 and want in said, "refused, %s: %s" % (cmd, said.strip()[-200:]))
    mon_cmd(at, "cont")
    time.sleep(0.3)
    status, said = mon_cmd(at, "medium main/disk0.a -")
    check(status == 0 and "tick: " in said, "medium, asleep: %s" % said.strip()[-200:])
    time.sleep(0.1)
    status, said = mon_cmd(at, "medium")
    check("disk0.a in=- media=" in said, "taken out: %s" % said.strip()[-200:])
    code, _, said = finish(q, b"", b"q")
    return code, said


mrec = os.path.join(tmp, "d.log")
rc, err = medium_session(["--record", mrec])
check(rc == 0 and "recorded 3 entries" in err, "medium record: exit %d, two changes and a byte: %s"
      % (rc, err[-400:]))
for how in ([], ["--jit"]):
    r = subprocess.run([runner, "-b", "rv32-test"] + dopts + how + ["--replay", mrec, elf],
                       stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=60)
    check(r.returncode == 0 and "every machine's state digest agrees" in r.stderr
          and digest_of(r.stderr) == digest_of(err),
          "medium replay %s: %s" % (how, r.stderr[-400:]))

# slot replay
p, sock = mon_launch(opts + ["--replay", slog], subprocess.DEVNULL)
mrc, mout = mon_cmd(sock, "slot slot0 nix")
check(mrc != 0, "slot replay: no such occupant")
rc, out, err = (mon_cmd(sock, "cont"), *finish(p, b"")[1:])
check(p.returncode == 0 and "digest agrees" in err, "slot replay: which ends no replay: %s"
      % err[-300:])
p, sock = mon_launch(opts + ["--replay", slog], subprocess.DEVNULL)
mrc, mout = mon_cmd(sock, "slot slot0 -; cont")
rc, out, err = finish(p, b"")
check(rc == 133 and "diverged" in err and "slot by the monitor" in err
      and "slot: slot0: card out at tick 1 " in err,
      "slot replay: the change ended the replay and was made, exit %d: %s" % (rc, err[-400:]))

# event
elog = os.path.join(tmp, "e.log")
kopts = ["-o", "kbd=1", "--console", "stdout"]
tool = kopts + ["--input", "tool"]


def keys_of(out):
    return re.findall(r"[ka]:[0-9a-f]{2}", out.decode())


p, sock = mon_launch(tool + ["--record", elog], subprocess.DEVNULL, kbd)
mrc, mout = mon_cmd(sock, "event")
check(mrc == 0 and "/input input-tool by " in mout, "event lists: %s" % mout.strip()[-200:])
for cmd, want in (('event "push b"', "expected down, up, press"), ('event "wait 5"', "expected down"),
                  ('event "press nokey"', "nokey"), ("event /nix 'x'", "/nix is no input stream"),
                  ("event /input", "event [/STREAM] LINE"), ('event "device 1"', "event [/STREAM] LINE"),
                  ('event "press a" "move 1"', "move")):
    mrc, mout = mon_cmd(sock, cmd)
    check(mrc != 0 and want in mout, "refused, %s: %s" % (cmd, mout.strip()[-200:]))
mrc, mout = mon_cmd(sock, "event")
check("to come" not in mout, "nothing entered of a refused line: %s" % mout.strip()[-200:])
mon_cmd(sock, "cont")
time.sleep(0.3)   # past the guest's setting up of its mouse
mrc, mout = mon_cmd(sock, 'stop; status; event "press a" "type Hi"')
check(mrc == 0 and re.search(r"tick: \d+", mout), "event, stopped: %s" % mout.strip()[-300:])
mrc, mout = mon_cmd(sock, "event")
check("8 events to come" in mout,
      "asked for, not in: %s" % mout.strip()[-200:])
mon_cmd(sock, "cont")
time.sleep(0.2)
mrc, mout = mon_cmd(sock, 'event /input "button 0 down" "move 10 -3" "button 0 up"')
check(mrc == 0 and re.search(r"tick: \d+", mout), "event, running: %s" % mout.strip()[-200:])
time.sleep(0.2)
mon_cmd(sock, 'event "press escape"')
rc, out, err = finish(p, b"")
keys = keys_of(out)
check(rc == 0 and "recorded 3 entries" in err and keys[1:9] == ["k:1e", "k:9e", "k:2a", "k:23",
      "k:a3", "k:aa", "k:17", "k:97"] and "a:09" in keys and keys[-1] == "k:01",
      "event: three entries recorded, exit %d: %s %s" % (rc, keys, err[-300:]))
for how in ([], ["--jit"]):
    r = subprocess.run([runner, "-b", "rv32-test"] + tool + how + ["--replay", elog, kbd],
                       stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
    check(r.returncode == 0 and b"every machine's state digest agrees" in r.stderr
          and r.stdout == out, "event replay %s: %s" % (how, r.stderr[-400:]))
r = subprocess.run([runner, "-b", "rv32-test"] + kopts + ["--replay", elog, kbd],
                   stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
check(r.returncode == 2 and b"/input" in r.stderr, "event replay without the stream refused: %s"
      % r.stderr[-300:])

p, sock = mon_launch(tool + ["--replay", elog], subprocess.DEVNULL, kbd)
mrc, mout = mon_cmd(sock, 'event "push b"')
check(mrc != 0, "event replay: a line that is none leaves the replay alone")
mrc, mout = mon_cmd(sock, 'cont; stop; event "press escape"; cont')
rc, out, err = finish(p, b"")
check(rc == 133 and "diverged" in err and "event by the monitor" in err,
      "event replay: the entry ended the replay, exit %d: %s" % (rc, err[-400:]))

# A session kept as a monitor script is the session again.
mlog = os.path.join(tmp, "e.mon")
p, sock = mon_launch(tool + ["--monitor-log", mlog], subprocess.DEVNULL, kbd)
mon_cmd(sock, "cont")
time.sleep(0.3)
mrc, mout = mon_cmd(sock, 'stop; event "press a" "click 0"; cont')
check(mrc == 0, "event, logged: %s" % mout.strip()[-200:])
time.sleep(0.1)
mon_cmd(sock, 'stop; event "press escape"; cont')
rc, out, err = finish(p, b"")
r = subprocess.run([runner, "-b", "rv32-test", "--state-digest"] + tool + ["--monitor-script", mlog, kbd],
                   stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
check(rc == 0 and r.returncode == 0 and r.stdout == out
      and digest_of(r.stderr.decode()) == digest_of(err),
      "event, from a monitor script: the same run: %s" % r.stderr[-300:])

script = os.path.join(tmp, "keys.txt")
with open(script, "w") as f:
    f.write("expect kbd: ready\npress b\n")
for rec in ([], ["--record", os.path.join(tmp, "x.log")]):
    p, sock = mon_launch(kopts + ["--input", script] + rec, subprocess.DEVNULL, kbd)
    mon_cmd(sock, "cont")
    time.sleep(0.3)
    mrc, mout = mon_cmd(sock, 'event "press escape"')
    if rec:
        check(mrc != 0 and "/input: a script feeds it, which the log names and does not record; "
              "record with --input tool" in mout, "event on a script, recorded: %s"
              % mout.strip()[-300:])
        mon_cmd(sock, "quit")
    else:
        check(mrc == 0, "event on a script: %s" % mout.strip()[-200:])
    rc, out, err = finish(p, b"")
    check(rec or (rc == 0 and keys_of(out)[-3:] == ["k:30", "k:b0", "k:01"]),
          "event on a script: both, exit %d: %s" % (rc, keys_of(out)))

# A guest asleep that nothing will wake: the end of a run with no tool about; with a monitor,
# whose client may enter something, a wait.
asleep = ["-o", "kbd=1", "--console", "null", "--input", "tool"]
r = subprocess.run([runner, "-b", "rv32-test"] + asleep + [elf], stdin=subprocess.DEVNULL,
                   capture_output=True, timeout=60)
dead = r.returncode
check(dead not in (0, 1, 2), "asleep, no monitor: the run ends (exit %d): %s" % (dead, r.stderr[-200:]))
p, sock = mon_launch(asleep, subprocess.DEVNULL)
mon_cmd(sock, "cont")
time.sleep(0.4)
check(p.poll() is None, "asleep, a monitor: it waits (exit %s)" % p.poll())
mrc, mout = mon_cmd(sock, 'event "press a"; status')
check(mrc == 0 and "tick: " in mout, "event, asleep: %s" % mout.strip()[-300:])
time.sleep(0.2)
mrc, mout = mon_cmd(sock, "event; quit")
check(mrc == 0 and "to come" not in mout, "and it came in: %s" % mout.strip()[-200:])
finish(p, b"")

for f in os.listdir(tmp):
    os.unlink(os.path.join(tmp, f))
os.rmdir(tmp)
print("record-tools: %s" % ("PASS" if not fails else "%d FAILED" % fails))
sys.exit(1 if fails else 0)

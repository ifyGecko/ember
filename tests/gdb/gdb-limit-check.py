#!/usr/bin/env python3
"""gdb-limit-check.py - the instruction budget (-n N) under the gdb stub.

    gdb-limit-check.py RUNNER BOARD IMAGE SLACK [ARG...]

A client continues until the budget is spent (the stop reply T0e) and detaches: the run
stops there with the instruction limit (exit 124), after N to N+SLACK instructions (the
rest of an instruction group: a delay slot), on one hart and on four, whether the budget
was spent exactly or a group carried the run past it. It never runs on without a bound.
"""
import os
import random
import re
import select
import socket
import subprocess
import sys
import time

runner, board, image, slack = sys.argv[1:5]
slack = int(slack)
extra = sys.argv[5:]
fails = 0


def check(cond, what):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what)
    if not cond:
        fails += 1


class Rsp:
    def __init__(self, port):
        for _ in range(100):
            try:
                self.s = socket.create_connection(("127.0.0.1", port))
                break
            except OSError:
                time.sleep(0.05)
        else:
            sys.exit("cannot connect to the stub")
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
        cs = sum(data.encode()) & 0xFF
        self.s.sendall(b"$%s#%02x" % (data.encode(), cs))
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


def launch(args_for):
    """Start the runner with its stub on a random PORT and wait until it listens (another
    process holding the port makes the runner exit: the next try picks another)."""
    for _ in range(20):
        port = random.randrange(20000, 32000)
        p = subprocess.Popen(args_for(port), stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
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


for cpus in (1, 4):
    for n in (1001, 1002, 1005):
        what = "%s cpus=%d -n %d" % (board, cpus, n)
        proc, port, err = launch(lambda port: [runner, "-b", board, "-o", "cpus=%d" % cpus,
                                               "-n", str(n), "--gdb", str(port)] + extra + [image])
        try:
            r = Rsp(port)
            stop = r.cmd("c")
            check(stop == "T0e", "%s: the budget spent (%s)" % (what, stop))
            check(r.cmd("D") == "OK", "%s: detached" % what)
            try:
                _, rest = proc.communicate(timeout=20)
            except subprocess.TimeoutExpired:
                proc.kill()
                _, rest = proc.communicate()
                check(False, "%s: the run went on past its budget after the detach" % what)
                continue
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.communicate()
        err += rest
        m = re.search(rb"instruction limit reached .* after (\d+) instructions", err)
        k = int(m.group(1)) if m else -1
        check(proc.returncode == 124 and n <= k <= n + slack,
              "%s: exit %d after %d instructions (expected 124, %d to %d)"
              % (what, proc.returncode, k, n, n + slack))
sys.exit(1 if fails else 0)

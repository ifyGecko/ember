#!/usr/bin/env python3
"""brain-who.py - what fuzz/tools/fuzz_brain.py makes of a crash's group, against a stand-in
for ember whose harts crash as this script says.

Every input beginning with 'A' crashes with one reason and one status: 8 bytes or more on
"b0", a hart of group 1, fewer on "a0", of group 0. So the two are one crash but for the
group. The brain must save both, group 1's under _g1; it must not minimize group 1's crash
into group 0's (8 bytes stay). A WHO longer
than this version's is understood by its first fields, and a WHO of another id is of no crash.
"""
import importlib.util
import os
import re
import socket
import struct
import subprocess
import sys
import tempfile

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("fake_brain", os.path.join(here, "fake_brain.py"))
fb = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(fb)

fails = 0
MAP = 256


def check(cond, what, detail=""):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what + ("" if cond else " (%s)" % (detail,)))
    fails += not cond


def who(ident, group, index, name, isa):
    return (struct.pack(">QBBB", ident, group, index, len(name)) + name + struct.pack(">B", len(isa))
            + isa + b"what a later version adds")


def serve(c, asked, wrong_id):
    """ember's side until the brain's BYE; wrong_id: every WHO is of an id nobody sent."""
    c.sendall(b"UAMF")
    fb.send_frame(c, fb.HELLO, struct.pack(">HHIH", 2, fb.FLAG_SCHEME | fb.FLAG_BLOCK | 2 << 8 | fb.FLAG_HAVOC
                                          | fb.FLAG_STAGES, MAP, 4) + b"none")
    fb.send_frame(c, fb.COVERAGE, struct.pack(">QBI", 0, 1, MAP) + bytes(MAP))
    known = set()
    while True:
        t, p = fb.recv_frame(c)
        if t == fb.BYE:
            fb.send_frame(c, fb.BYE)
            return
        if t == fb.OPTIONS:
            asked.append(struct.unpack(">I", p[:4])[0])
        elif t == fb.MUTATOR:
            fb.send_frame(c, fb.MUTATOR_INFO, struct.pack(">BHH", 0, 0, 1)
                          + struct.pack(">BHHB", 1, 1, 1, 3) + b"ONE")
        elif t in (fb.HAVOC, fb.STAGE):
            first = p[:8]
            if t == fb.STAGE and p[12] == fb.STAGE_I2S:
                fb.send_frame(c, fb.STAGE_RESULT, first + struct.pack(">BIIIH", 1, 0, 0, 0, 0))
            fb.send_frame(c, fb.HAVOC_DONE, first + struct.pack(">BI7IIHII", 0, 1, 1, 0, 0, 0, 0, 0, 0,
                                                               0, 0, 0, 0))
        elif t in (fb.INPUT, fb.PROBE_INPUT):
            ident, n = struct.unpack(">QI", p[:12])
            data = p[12:12 + n]
            crash = data[:1] == b"A"
            group = int(len(data) >= 8)
            novel = crash and group not in known
            if crash and t == fb.INPUT:
                known.add(group)
            fb.send_frame(c, fb.JUDGE, struct.pack(">QIIQB", ident, 0, 0, 1, novel))
            if crash:
                name = b"b0" if group else b"a0"
                fb.send_frame(c, 22, who(ident + (1000 if wrong_id else 0), group, group, name, b"isa" + name[:1]))
                fb.send_frame(c, fb.CRASH, struct.pack(">QBQ", ident, fb.FAULT, 0x40))
            else:
                fb.send_frame(c, fb.SPARSE, struct.pack(">QBQII", ident, 0, 10, MAP, 0))


for wrong_id in (False, True):
    with tempfile.TemporaryDirectory(prefix="brain-who.") as tmp:
        os.mkdir(os.path.join(tmp, "seeds"))
        for name, data in (("a", b"hello"), ("b", b"A" + b"x" * 30), ("c", b"Ayy")):
            with open(os.path.join(tmp, "seeds", name), "wb") as f:
                f.write(data)
        for _ in range(20):
            srv = socket.socket()
            srv.bind(("127.0.0.1", 0))
            port = srv.getsockname()[1]
            srv.close()
            brain = subprocess.Popen(
                [sys.executable, "-B", os.path.join(here, "../../fuzz/tools/fuzz_brain.py"), "--listen",
                 "127.0.0.1:%d" % port, "--seeds", os.path.join(tmp, "seeds"), "--out", os.path.join(tmp, "out"),
                 "--iters", "60", "--seed-rng", "1", "--minimize-share", "1"],
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            c = None
            while brain.poll() is None and c is None:
                try:
                    c = socket.create_connection(("127.0.0.1", port), timeout=1)
                except OSError:
                    continue
            if c:
                break
            brain.communicate()
        asked = []
        c.settimeout(60)
        try:
            serve(c, asked, wrong_id)
        except (EOFError, OSError) as e:
            check(False, "the session", e)
        c.close()
        log = brain.communicate(timeout=60)[0]
        crashes = os.path.join(tmp, "out", "crashes")
        got = {}
        for n in sorted(os.listdir(crashes)) if os.path.isdir(crashes) else []:
            if not n.endswith(".info"):
                with open(os.path.join(crashes, n), "rb") as f, \
                        open(os.path.join(crashes, n + ".info"), encoding="utf-8") as i:
                    got[re.sub(r"_[0-9a-f]{12}$", "", n)] = (
                        len(f.read()), dict(l.split("=", 1) for l in i.read().splitlines() if "=" in l))
        names = {k: (v[0], v[1].get("group"), v[1].get("hart"), v[1].get("isa"), v[1].get("sig"))
                 for k, v in got.items()}
        check(brain.returncode == 0 and asked and all(o & 8 for o in asked), "the brain asks for WHO",
              (brain.returncode, asked, log[-800:]))
        if wrong_id:
            check(names and all(k == "crash_r1_s64" and v[1:4] == (None,) * 3 for k, v in names.items()),
                  "a WHO of another id is of no crash", (names, log[-800:]))
        else:
            check(set(names) == {"crash_r1_s64_g1", "crash_r1_s64"}
                  and names["crash_r1_s64_g1"] == (8, "1", "b0", "isab", "r1/s64/g1")
                  and names["crash_r1_s64"][0] < 8   # found by a cut of the other
                  and names["crash_r1_s64"][1:] == ("0", "a0", "isaa", "r1/s64"),
                  "two groups, two crashes, each minimized in its own", (names, log[-1500:]))
            check("(unique=2)" in log, "and counted as two", log[-600:])
sys.exit(1 if fails else 0)

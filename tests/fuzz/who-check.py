#!/usr/bin/env python3
"""who-check.py RUN BOARD FIRMWARE HARTS [OPTION...] - whose crash it is, on the wire and in
what the brain keeps (docs/fuzz-formats.md "WHO").

FIRMWARE is a build whose fuzz target has the planted bugs of tests/fuzz/fuzztarget.h; HARTS
is `one` or, for a machine of a 64-bit PowerPC hart and SPUs that parse the input, `spu`; with
--cov-by hart among the OPTIONs `each`: every hart's group is its index.
OPTIONs go to RUN. A scripted brain, over the interpreter and the JIT:
  - with OPTIONS bit 3 a crash's CRASH, and a crash's FIND of a HAVOC batch and of a STAGE,
    come right behind a WHO with their id, group, hart index, hart name and ISA; an answer, a
    timeout and a rejected frame have none; a CRASH's WHO comes after JUDGE and CMPS;
  - without the bit there is none, and the frames are the same bytes otherwise;
  - on a machine of one hart the bit changes no byte.
Then sessions of fuzz/tools/fuzz_brain.py on one seed per planted bug: every crash is saved
under a name with _gN where its group is above 0, with group=, hart= and isa= in the .info (on
one hart: neither), the hart is in the log, and each minimized input still crashes in the
group it was found in (minimized to the triple). Last, the skills' scripts that read replay
lines read these.
"""
import importlib.util
import os
import re
import struct
import subprocess
import sys
import tempfile

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("fake_brain", os.path.join(here, "fake_brain.py"))
fb = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(fb)

run, board, fw, harts = sys.argv[1:5]
extra = sys.argv[5:]
each = harts == "each"
many = harts == "spu" or each
WHO, OPT_WHO = 22, 8
BASE = fb.OPT_SPARSE | fb.OPT_CMP_LOG | fb.OPT_JUDGE
SPU = (1, "spu", "spu")          # group, the start of the hart's name, the ISA
MAIN = (0, "hart0", "ppc64")
MAGIC = b"Mabc" + struct.pack("<I", fb.FUZZ_MAGIC)
fails = 0


def check(cond, what, detail=""):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what + ("" if cond else " (%s)" % (detail,)))
    fails += not cond


def parse_who(p):
    """(id, group, index, name, isa, exact layout)"""
    ident, group, index, n = struct.unpack(">QBBB", p[:11])
    k = p[11 + n]
    return (ident, group, index, p[11:11 + n].decode(), p[12 + n:12 + n + k].decode(),
            len(p) == 12 + n + k)


def is_who(p, ident, want):
    w = parse_who(p)
    return (w[0] == ident and w[1] == (w[2] if each else want[0]) and w[3].startswith(want[1]) and w[4] == want[2]
            and w[5] and (w[2] == 0) == (want[0] == 0))


def talk(options, jit):
    """One session; the frames ember sent after its HELLO and INIT, as (type, payload)."""
    got = []

    def script(c):
        assert fb.recv_exact(c, 4)
        got.append(fb.recv_frame(c))
        got.append(fb.recv_frame(c))
        fb.send_frame(c, fb.OPTIONS, struct.pack(">I", options))
        fb.send_frame(c, fb.MUTATOR, fb.mutator(stack=(1, 2), hangs=2))
        got.append(fb.recv_frame(c))
        # a batch before any INPUT has shown the crash: its FINDs carry the crash
        entry = b"FUZ!" + b"x" * 40
        fb.send_frame(c, fb.CORPUS, struct.pack(">II", 1, len(entry)) + entry)
        near = MAGIC[:7] + bytes([MAGIC[7] ^ 1])
        fb.send_frame(c, fb.CORPUS, struct.pack(">II", 2, len(near)) + near)
        fb.send_frame(c, fb.HAVOC, struct.pack(">QIIQI", 100, 1, 48, 7, 0))
        fb.send_frame(c, fb.STAGE, struct.pack(">QIBII", 1000, 2, fb.STAGE_I2S, 64, 0))
        done = 0
        while done < 2:
            f = fb.recv_frame(c)
            if f[0] != fb.PROGRESS:
                got.append(f)
            done += f[0] == fb.HAVOC_DONE
        for ident, kind, data in ((1, fb.INPUT, b"hello"), (2, fb.CMP_INPUT, b"FUZ!"),
                                  (3, fb.INPUT, b"FUZ?"), (4, fb.PROBE_INPUT, MAGIC),
                                  (5, fb.INPUT, b"Lx")):
            fb.send_frame(c, kind, struct.pack(">QI", ident, len(data)) + data)
        fb.send_frame(c, fb.INPUT, b"short")
        ends = 0
        while ends < 6:
            f = fb.recv_frame(c)
            if f[0] == fb.PROGRESS:
                continue
            got.append(f)
            ends += f[0] in (fb.SPARSE, fb.CRASH)
        fb.send_frame(c, fb.BYE)

    rc, err = fb.session(run, board, fw, extra + jit + ["--cov-blocks", "--fuzz-begin",
                                                        hex(fb.sym(fw, "fuzz_iteration"))], script)
    check(rc == 0 and not fb.failures, "a session", (rc, fb.failures, err[-400:]))
    fb.failures.clear()
    return got


for jit in ([], ["--jit"]):
    how = "jit" if jit else "interp"
    without, with_ = talk(BASE, jit), talk(BASE | OPT_WHO, jit)
    check(not [f for f in without if f[0] == WHO], how + ": no WHO unless asked")
    check([f for f in with_ if f[0] != WHO] == without, how + ": the other frames are the same bytes",
          (len(with_), len(without)))
    whos = [i for i, f in enumerate(with_) if f[0] == WHO]
    if not many:
        check(not whos, how + ": one hart: no WHO, asked or not")
        continue
    crashes = [i for i, f in enumerate(with_)
               if f[0] == fb.CRASH and f[1][8] in (fb.FAULT, fb.ORACLE)
               or f[0] == fb.FIND and f[1][8] in (fb.FAULT, fb.ORACLE)]
    check(whos == [i - 1 for i in crashes], how + ": a WHO right before each crash and nowhere else",
          (whos, crashes))
    of = {}
    for i in crashes:
        ident = struct.unpack(">Q", with_[i][1][:8])[0]
        want = MAIN if with_[i][1][8] == fb.ORACLE else SPU
        ok = with_[i - 1][0] == WHO and is_who(with_[i - 1][1], ident, want)
        of.setdefault((with_[i][0], ident // 100), []).append(ok)
        if not ok:
            print("       %s behind %s" % (with_[i][1][:17].hex(), with_[i - 1]))
    check(all(all(v) for v in of.values()), how + ": each names its id, group, hart and ISA", of)
    check((fb.FIND, 1) in of, how + ": a FIND of a HAVOC batch among them", of)
    check(any(t == fb.FIND and k >= 10 for t, k in of), how + ": and one of a STAGE", of)
    check(len(of.get((fb.CRASH, 0), [])) == 3, how + ": and three CRASHes", of)
    at = [f[0] for f in with_]
    k = at.index(fb.CMPS)
    check(at[k:k + 4] == [fb.CMPS, fb.JUDGE, WHO, fb.CRASH], how + ": CMPS, JUDGE, WHO, CRASH", at)

# ---- the brain ---------------------------------------------------------------------------
with tempfile.TemporaryDirectory(prefix="who.") as tmp:
    seeds = os.path.join(tmp, "seeds")
    os.mkdir(seeds)
    for name, data in (("a", b"hello"), ("b", b"FUZ!xyzzy"), ("c", b"FUZ?xyzzy"), ("d", MAGIC + b"xyz")):
        with open(os.path.join(seeds, name), "wb") as f:
            f.write(data)
    out = os.path.join(tmp, "out")
    brain = None
    for _ in range(20):
        srv = fb.socket.socket()
        srv.bind(("127.0.0.1", 0))
        port = srv.getsockname()[1]
        srv.close()
        brain = subprocess.Popen([sys.executable, "-B", os.path.join(here, "../../fuzz/tools/fuzz_brain.py"),
                                  "--listen", "127.0.0.1:%d" % port, "--seeds", seeds, "--out", out,
                                  "--iters", "3000", "--seed-rng", "1", "--minimize-share", "1"],
                                 stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 stderr=subprocess.STDOUT, text=True)
        args = ["-b", board, *extra, "--cov-blocks", "--fuzz-begin", hex(fb.sym(fw, "fuzz_iteration")),
                "--fuzz-crash-pc", hex(fb.sym(fw, "fuzz_panic")), "--fuzz-input", "uart0",
                "--fuzz-iter-insns", "200000"]
        r = subprocess.run([run, *args, "--fuzz-net", "127.0.0.1:%d" % port, fw],
                           stdin=subprocess.DEVNULL, capture_output=True, text=True)
        if r.returncode and brain.poll() is not None:
            brain.communicate()
            continue   # the port was taken in between
        break
    try:
        log = brain.communicate(timeout=120)[0]
    except subprocess.TimeoutExpired:
        brain.kill()
        log = brain.communicate()[0]
    check(r.returncode == 0 and brain.returncode == 0, "a brain's session", log[-600:] + r.stderr[-400:])
    where = os.path.join(out, "crashes")
    names = sorted(n for n in os.listdir(where) if not n.endswith(".info"))
    minimized, seen = 0, set()
    for n in names:
        text = open(os.path.join(where, n + ".info"), encoding="utf-8").read()
        info = dict(l.split("=", 1) for l in text.splitlines() if "=" in l)
        name = re.fullmatch(r"crash_r(\d+)_s(\d+)(?:_g(\d+))?_[0-9a-f]{12}", n)
        if not many:
            check(name and not name.group(3) and not {"group", "hart", "isa"} & set(info),
                  "one hart: %s and its .info name no hart" % n, text)
            continue
        want = MAIN if info["reason_name"] == "ORACLE" else SPU
        g = int(info.get("group", -1))
        if each:   # hart0, spu0, spu1 in the order placed
            want = (int(info["hart"][3:]) + 1,) + want[1:] if want is SPU else want
        check(name and name.group(3) == (str(g) if g else None) and g == want[0]
              and info.get("hart", "").startswith(want[1]) and info.get("isa") == want[2]
              and info["sig"] == "r%s/s%s%s" % (name.group(1), name.group(2), "/g%d" % g if g else ""),
              "%s: its .info names its hart" % n, text)
        rep = subprocess.run([run, *args, "--fuzz-replay", os.path.join(where, n), fw],
                             stdin=subprocess.DEVNULL, capture_output=True, text=True).stdout
        m = re.search(r" pc=0x([0-9a-f]+).* hart=(\S+) \((\S+)\)( group=\d+)?$", rep, re.M)
        check(m and int(m.group(1), 16) == int(name.group(2)) and m.group(3) == info["isa"]
              and m.group(2) == info["hart"]
              and (m.group(4) or "") == (" group=%d" % g if each else ""), "%s: it replays on that hart" % n, rep)
        seen.add((info["reason"], info["status"], g))
        minimized += info["minimized"] == "yes"
    # the skills' readers of replay lines, with one of every kind
    with open(os.path.join(seeds, "e"), "wb") as f:
        f.write(b"Lx")
    rep = subprocess.run([run, *args, "--fuzz-replay", seeds, fw], stdin=subprocess.DEVNULL,
                         capture_output=True, text=True).stdout
    lines = re.findall(r"replay: .*", rep)
    crash = [l for l in lines if ": crash-" in l and "(spu)" in l]
    skills = os.path.join(here, "..", "..", "skills")
    for path in ("ember-fuzz-triage/scripts/triage.py", "ember-fuzz-triage/scripts/minimize.py"):
        s = importlib.util.spec_from_file_location("reader", os.path.join(skills, path))
        reader = importlib.util.module_from_spec(s)
        s.loader.exec_module(reader)
        check(len(lines) == 5 and all(reader.RE_REPLAY.search(l) for l in lines),
              "%s reads the lines" % path, lines)
        if each and crash and "minimize" in path:
            def sig(l):
                m = reader.RE_REPLAY.search(l)
                return reader.signature(m.group(2), m.group(3), m.group(7) or m.group(6))
            other = re.sub(r"group=(\d+)", lambda m: "group=%d" % (3 - int(m.group(1))), crash[0])
            check(sig(crash[0]) != sig(other), "minimize.py holds an input to its group", crash[0])
    with open(os.path.join(tmp, "rep"), "w", encoding="utf-8") as f:
        f.write(rep)
    text = subprocess.run([sys.executable, "-B", os.path.join(skills, "ember-fuzz/scripts/replay_summary.py"),
                           os.path.join(tmp, "rep")], capture_output=True, text=True).stdout
    check("5 inputs" in text and "not understood" not in text and ("(spu)" in text) == (many and not each)
          and (re.search(r"group=[12]\b", text) is not None) == each,
          "replay_summary.py reads the lines", text)
    if many:
        check(len(seen) >= 3 and minimized >= 2, "the planted bugs, minimized", (seen, minimized, log[-800:]))
        check(re.search(r"CRASH \w+ status=\S+ hart=spu\d \(spu\)", log), "the log names the hart", log[-800:])
    else:
        check(names and "hart=" not in log, "one hart: saved, and no hart in the log", log[-400:])
sys.exit(1 if fails else 0)

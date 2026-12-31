#!/usr/bin/env python3
"""cov-by-check.py RUN BOARD FIRMWARE GROUPS BEGIN ROUTE [OPTION...] - --cov-by on a machine of several
harts, end to end (docs/fuzz-formats.md "Groups of harts").

GROUPS names the harts and the group each is in by ISA, in the order placed: "hart0=0,spu0=1".
BEGIN is the symbol an iteration begins at, on the first hart, ROUTE its --fuzz-input; during it
every hart runs. OPTIONs go to RUN.
  - By ISA is the default. Each grouping's map is the same on the interpreter, the JIT and in a
    second run; shared is what a machine told nothing of groups counts.
  - A map turned back into pcs: the buckets of an input are those the documented formula gives
    for the blocks each hart ran (-t blocks), in its group. A block that goes on where the one
    before was cut does not count, and a trace does not say which those are: a bucket may be
    missing only for a block that follows the one before it in memory.
  - --cov-ngram 1 keeps no history: a block's bucket is its pc's in its group, whatever ran
    before it.
  - A plain run (--cov-blocks) counts by the groups fuzzing does.
  - A begin snapshot shared under one grouping is not used under another.
  - The frontier tool's --hart counts what that hart ran and nothing of the others'.
  - What is refused, and with which line.
"""
import os
import re
import subprocess
import sys
import tempfile

here = os.path.dirname(os.path.abspath(__file__))
run, board, fw, spec, begin, route = sys.argv[1:7]
extra = sys.argv[7:]
harts = [h.split("=")[0] for h in spec.split(",")]
by_isa = {h.split("=")[0]: int(h.split("=")[1]) for h in spec.split(",")}
group = {"isa": by_isa, "hart": {h: i for i, h in enumerate(harts)}, "shared": {h: 0 for h in harts}}
M64 = (1 << 64) - 1
fails = 0


def check(cond, what, detail=""):
    global fails
    print(("[ ok ] " if cond else "[FAIL] ") + what + ("" if cond else " (%s)" % (detail,)))
    fails += not cond


def sym(name):
    r = subprocess.run(["sh", os.path.join(here, "elf-sym.sh"), fw, name], capture_output=True,
                       text=True, check=True)
    return hex(int(r.stdout, 16))


def ember(*args):
    return subprocess.run([run, "-b", board, *extra, *args, fw],
                          stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace")


def bucket_a(pc, g, mask):
    v = pc ^ (g * 0xD6E8FEB86659FD93 & M64)
    v ^= v >> 33
    v = v * 0xff51afd7ed558ccd & M64
    return (v ^ v >> 33) & mask


with tempfile.TemporaryDirectory(prefix="cov-by.") as tmp:
    inp = os.path.join(tmp, "in")
    with open(inp, "wb") as f:
        f.write(b"hello world")
    fuzz = ["-n", "10000000", "--fuzz-begin", sym(begin) + ",hart=" + harts[0], "--fuzz-input", route, "--fuzz-iter-insns",
            "20000", "--fuzz-crash-exc", "none", "--fuzz-replay", inp]

    def cov(how, *args):
        """(the exit status, the map, stderr) of one run."""
        out = os.path.join(tmp, "map")
        if os.path.exists(out):
            os.unlink(out)
        r = ember(*how, *args, "--cov-out", out)
        return r.returncode, open(out, "rb").read() if os.path.exists(out) else b"", r.stderr

    def expected(trace, by, got, ngram):
        """(the buckets of the last input's blocks, those no cut explains the lack of): each hart
        has its own history, of one block for N = 2, of none for N = 1. got: the buckets set."""
        last, want, lacking = {}, set(), set()
        for line in open(trace, encoding="utf-8", errors="replace"):
            if line.startswith("trace: input "):
                last, want, lacking = {}, set(), set()
            m = re.match(r"blk (0x[0-9a-f]+) icount=(\d+)(?: hart=(\S+))?", line)
            if not m:
                continue
            h, pc, n = m.group(3) or harts[0], int(m.group(1), 16), int(m.group(2))
            before, n0, prev = last.get(h, (None, 0, 0))
            a = bucket_a(pc, group[by][h], mask)
            i = (a ^ prev) & mask
            if i in got or before is None or not 0 <= pc - before <= 4 * (n - n0):
                want.add(i)
                lacking |= {i} - got
                prev = a >> 1 if ngram == 2 else 0
            last[h] = (pc, n, prev)
        return want, lacking

    maps, maps1 = {}, {}
    for by, ngram in ((b, n) for n in (2, 1) for b in ("isa", "hart", "shared")):
        opts = ["--cov-by", by] + ([] if ngram == 2 else ["--cov-ngram", "1"])
        what = "by %s, N = %d" % (by, ngram)
        trace = os.path.join(tmp, "trace")
        rc, m, err = cov(fuzz, *opts, "--cov-irq", "follow", "-t", "blocks", "--trace-file", trace)
        mask = len(m) - 1
        got = {i for i, v in enumerate(m) if v}
        want, lacking = expected(trace, by, got, ngram)
        ran = {l.split("hart=")[1].strip() for l in open(trace) if "hart=" in l}
        check(ran == set(harts[1:]), "every hart ran", ran)
        check(got and got == want and not lacking, "%s: the map is the formula's for the traced blocks" % what,
              (rc, len(got), len(want), len(got ^ want), lacking, err[-300:]))
        status, m0, _ = cov(fuzz, *opts)
        (maps if ngram == 2 else maps1)[by] = m0
        check(status in (0, 23) and any(m0), "%s: an input that ran to its end or budget" % what, status)
        for jit in ([], ["--jit"], ["--jit", "--no-chain"]):
            rc, m, err = cov(fuzz, *opts, *jit)
            check(rc == status and m == m0, "%s %s: the same map" % (what, " ".join(jit)), (rc, err[-300:]))
    check(cov(fuzz)[1] == maps["isa"], "by ISA is the default")
    one = len(set(by_isa.values())) == 1
    check((maps["shared"] == maps["isa"]) == one and maps["hart"] != maps["isa"],
          "the groupings differ where their groups do")

    check(all(maps1[by] != maps[by] for by in maps), "N = 1 is not N = 2")

    # a plain run
    plain = ["--cov-blocks", "-n", "300000"]
    p1 = cov(plain, "--cov-ngram", "1")[1]
    check(any(p1) and p1 != cov(plain)[1] and cov(plain, "--cov-ngram", "1", "--jit")[1] == p1,
          "a plain run with N = 1 is not one with N = 2")
    p = {by: cov(plain, "--cov-by", by)[1] for by in ("isa", "hart", "shared")}
    check(any(p["isa"]) and cov(plain)[1] == p["isa"] and (p["shared"] == p["isa"]) == one
          and p["hart"] != p["shared"] and cov(plain, "--cov-by", "hart", "--jit")[1] == p["hart"],
          "a plain run counts by group")

    # a shared begin snapshot
    snap = os.path.join(tmp, "begin.snap")
    shared = ["--fuzz-snapshot", snap]
    said = [cov(fuzz, *shared, "--cov-by", by) for by in ("hart", "hart", "shared")]
    check([("no boot" in s[2], "booting and replacing" in s[2]) for s in said]
          == [(False, False), (True, False), (False, True)],
          "a begin snapshot is used under the grouping it was made under alone", [s[2][-300:] for s in said])
    check(said[0][1] == said[1][1] == maps["hart"] and said[2][1] == maps["shared"],
          "and the maps are those of a boot")

    # the frontier tool reads pcs, not buckets: one hart's
    sys.dont_write_bytecode = True
    sys.path.insert(0, os.path.join(here, "../../fuzz/tools"))
    import fuzz_frontier
    corpus = os.path.join(tmp, "corpus")
    os.mkdir(corpus)
    os.link(inp, os.path.join(corpus, "a"))
    ran = {}
    for h in [None] + harts:
        t = os.path.join(tmp, "one")
        fuzz_frontier.run_replay([run, "-b", board, *extra, *fuzz[:-2]], corpus, fw, [], t, h)
        ran[h] = fuzz_frontier.parse_trace(t, 1)[1][1]
    check(all(ran.values()) and ran[None] == set().union(*(ran[h] for h in harts))
          and ran[harts[0]] != ran[None], "the frontier's --hart is that hart's blocks",
          {h: len(v) for h, v in ran.items()})

    # refusals
    for args, line in (
            (fuzz + ["--cov-by", "core"], "--cov-by: expected isa, hart or shared"),
            (["--cov-by", "hart"], "--cov-by needs coverage (fuzzing, --cov-blocks or --cov-sites)"),
            (fuzz + ["--cov-by", "hart", "--cov-range", "0-0x100000,hart=" + harts[1]],
             "--cov-by: coverage is on %s alone (--cov-range ...,hart=)" % harts[1])):
        r = ember(*args)
        check(r.returncode == 2 and line in r.stderr, "refused: " + line, (r.returncode, r.stderr[-300:]))
sys.exit(1 if fails else 0)

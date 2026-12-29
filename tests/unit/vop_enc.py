#!/usr/bin/env python3
"""The V ops' instruction encodings against a disassembler.

  vop_enc.py x86|a64 LISTER OBJDUMP...

LISTER (vop_enc_x86.c, vop_enc_a64.c) writes a line per encoding of the code generator's
tables: the bytes in hex, a tab, the instruction they are meant to be. The first OBJDUMP that
knows the architecture (GNU's) reads the bytes back; every instruction must start where the
line before it ended and read as its line says. Exit 77 without such a disassembler.
"""
import re
import subprocess
import sys
import tempfile

ARCH = {
    "x86": ["-m", "i386:x86-64", "-M", "intel"],
    "a64": ["-m", "aarch64"],
}


def norm(text):
    text = re.sub(r"\s*(//|<).*", "", text)          # objdump's comments
    return re.sub(r"\s+", " ", text.strip()).replace(", ", ",").rstrip(",")


def main():
    arch, lister, dumps = sys.argv[1], sys.argv[2], sys.argv[3:]
    lines = subprocess.run([lister], check=True, capture_output=True, text=True).stdout.splitlines()
    want, blob = {}, b""
    for l in lines:
        code, text = l.split("\t")
        want[len(blob)] = text
        blob += bytes.fromhex(code)
    if len(want) < 100:
        sys.exit("vop_enc: only %d encodings listed" % len(want))
    with tempfile.NamedTemporaryFile(suffix=".bin") as f:
        f.write(blob)
        f.flush()
        for d in dumps:
            try:
                r = subprocess.run([d, "-D", "-b", "binary", *ARCH[arch], "--no-show-raw-insn", f.name],
                                   capture_output=True, text=True)
            except FileNotFoundError:
                continue
            if r.returncode == 0:
                break
        else:
            print("vop_enc: no disassembler for", arch)
            sys.exit(77)
    got = {}
    for l in r.stdout.splitlines():
        m = re.match(r"\s*([0-9a-f]+):\s+(.*)", l)
        if m:
            got[int(m.group(1), 16)] = norm(m.group(2))
    ends = sorted(want)[1:] + [len(blob)]
    bad = 0
    for at, end in zip(sorted(want), ends):
        read = "; ".join(got[k] for k in range(at, end) if k in got)
        if at not in got or read != "; ".join(norm(t) for t in want[at].split("; ")):
            bad += 1
            if bad <= 20:
                print("FAIL %s: meant '%s', reads '%s'" % (blob[at:end].hex(), want[at], read))
    print("vop_enc: %s: %d encodings, %d wrong" % (arch, len(want), bad))
    sys.exit(1 if bad else 0)


main()

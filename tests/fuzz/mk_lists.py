#!/usr/bin/env python3
"""mk_lists.py ELF OUTDIR [--no-bases] [--bad-orig] - test site lists and boundary files.

Writes OUTDIR/sites.uams (a site list: a site at every function symbol, in the alternate
state with 2 bytes checked in an ARM Thumb function (bit 0 of the symbol) and 4 bytes
otherwise, at a 64-bit PowerPC function's local entry point, orig[] taken from the image, module 0 named after the file, with the module base
table unless --no-bases), OUTDIR/begin.uamb (one BEGIN marker at fuzz_iteration) and
OUTDIR/paired.uamb (BEGIN at fuzz_iteration, END markers at fuzz_panic and trap_handler, any
depth). --bad-orig corrupts the first site's orig[] (for --cov-strict).

Written from docs/fuzz-formats.md alone, apart from fuzz/tools' generators.
"""
import os
import struct
import sys


def read_elf(data):
    """([(vaddr, file offset, size)], {function: the pc every call of it reaches})"""
    if data[:4] != b"\x7fELF" or data[4] not in (1, 2):
        sys.exit("mk_lists.py: not an ELF")
    e = "<" if data[5] == 1 else ">"
    wide = data[4] == 2
    phoff, shoff, flags = struct.unpack_from(e + ("QQI" if wide else "III"), data, 32 if wide else 28)
    phentsize, phnum, shentsize, shnum = struct.unpack_from(e + "HHHH", data, 54 if wide else 42)
    machine, = struct.unpack_from(e + "H", data, 18)
    segs = []
    for i in range(phnum):
        at = phoff + i * phentsize
        if wide:
            p_type, _f, p_off, p_vaddr, _p, p_filesz, _m, _a = struct.unpack_from(e + "2I6Q", data, at)
        else:
            p_type, p_off, p_vaddr, _p, p_filesz, _m, _f, _a = struct.unpack_from(e + "8I", data, at)
        if p_type == 1:
            segs.append((p_vaddr, p_off, p_filesz))
    secs = [struct.unpack_from(e + ("2I4Q2I2Q" if wide else "10I"), data, shoff + i * shentsize)
            for i in range(shnum)]
    syms = {}
    for s in secs:
        if s[1] != 2:   # SHT_SYMTAB
            continue
        strtab = secs[s[6]]
        for at in range(s[4], s[4] + s[5], 24 if wide else 16):
            if wide:
                name_off, info, other, _ndx, value, _size = struct.unpack_from(e + "IBBHQQ", data, at)
            else:
                name_off, value, _size, info, other, _ndx = struct.unpack_from(e + "IIIBBH", data, at)
            if info & 0xF == 2:   # STT_FUNC
                start = strtab[4] + name_off
                name = data[start:data.index(b"\0", start)].decode()
                if machine == 21 and flags & 3 == 2 and other >> 5 >= 2:
                    value += 1 << (other >> 5)   # PowerPC ELFv2: the local entry point
                syms[name] = value
    return segs, syms


def file_bytes(data, segs, addr, n):
    for vaddr, off, size in segs:
        if vaddr <= addr and addr + n <= vaddr + size:
            return data[off + addr - vaddr: off + addr - vaddr + n]
    return None


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    flags = {a for a in sys.argv[1:] if a.startswith("--")}
    elf, out = args
    data = open(elf, "rb").read()
    segs, syms = read_elf(data)
    base = min(v for v, _o, _s in segs)
    # An ARM Thumb function (bit 0 of its symbol) gets an alternate-state site at its even
    # address, checking 2 bytes; everything else 4.
    sites = sorted(set(syms.values()))
    records = []
    for value in sites:
        addr, n, alt = value & ~1, 2 if value & 1 else 4, value & 1
        orig = file_bytes(data, segs, addr, n)
        if orig is not None:
            records.append((addr - base, n, alt, orig + b"\0" * (4 - n)))
    if "--bad-orig" in flags:
        off, n, alt, orig = records[0]
        records[0] = (off, n, alt, bytes(b ^ 0xFF for b in orig[:n]) + orig[n:])
    name = os.path.basename(elf).encode() + b"\0"
    with_bases = "--no-bases" not in flags
    mod_off = 24 + 16 * len(records)
    hdr = b"UAMS" + struct.pack("<IIBBHII", 1, len(records), 1 if with_bases else 0, 1, 0,
                                mod_off, len(name))
    body = b"".join(struct.pack("<QBBBB", off, 0, n, alt, 0) + orig for off, n, alt, orig in records)
    blob = hdr + body + name
    if with_bases:
        blob += b"\0" * ((-len(blob)) % 8) + struct.pack("<Q", base)
    open(os.path.join(out, "sites.uams"), "wb").write(blob)

    def marker(value, kind):
        return struct.pack("<QBBB5x", (value & ~1) - base, kind, 0, value & 1)

    begin = marker(syms["fuzz_iteration"], 0)
    open(os.path.join(out, "begin.uamb"), "wb").write(b"UAMB" + struct.pack("<III", 1, 1, 0) + begin)
    ends = [marker(syms[n], 1) for n in ("fuzz_panic", "trap_handler")]
    paired = b"UAMB" + struct.pack("<III", 1, 1 + len(ends), 0) + begin + b"".join(ends)
    open(os.path.join(out, "paired.uamb"), "wb").write(paired)
    print(len(records))


main()

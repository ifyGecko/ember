#!/usr/bin/env python3
"""
image_resolve.py -- name/address resolution and raw-image options shared by
ember's site-list and boundary-file generators (gen_sites.py,
gen_boundaries.py). Imported, not run.

Both generators resolve a user-supplied token (a function name or an
address) to a rizin function entry with resolve_to_offset(), so the same
name lands on the same site in both tools.

It also holds the raw-image support both share (Image, add_image_args,
load_symbols): the --raw/--base/--arch/--bits/--endian/--cpu options and
the --symbols file that names functions in an image without symbols.

`all_fns` is a list of dicts, each at least {"offset": int, "name": str}.
Optional "size" / "maxbound" (from aflj) bound address lookups: an address
past the end of the function below it is rejected instead of silently
landing in whatever function happens to come last.
"""

import os
import struct
import sys


class NotFound(ValueError):
    """The token names no function (as opposed to an ambiguous name). Lets
    multi-module callers try the next module."""


def parse_int_maybe(tok):
    """Try to parse `tok` as an integer (hex with 0x prefix, plain hex of
    >=4 chars, or decimal). Return int on success, None on failure.

    The >=4-char heuristic for unprefixed hex avoids treating short
    identifiers like 'fd' as addresses. Note that resolve_to_offset only
    reaches this for unprefixed tokens AFTER name resolution has failed,
    so a function actually named e.g. 'cafe' resolves as a symbol; use a
    '0x' prefix to force address interpretation."""
    s = tok.strip()
    try:
        if s.startswith(("0x", "0X")):
            return int(s, 16)
        if s.isdigit():
            return int(s)
        if len(s) >= 4 and all(c in "0123456789abcdefABCDEF" for c in s):
            return int(s, 16)
    except ValueError:
        pass
    return None


def _resolve_name(token, all_fns):
    """Return (offset, fn) for a name match, or None. Tries exact, then the
    common rizin prefixes, then a last-dotted-segment suffix match. Raises
    ValueError only for an ambiguous suffix match."""
    # exact name match
    for f in all_fns:
        if f["name"] == token:
            return int(f["offset"]), f
    # common-prefix tries
    for prefix in ("dbg.", "sym.", "fcn.", "sym.imp."):
        candidate = prefix + token
        for f in all_fns:
            if f["name"] == candidate:
                return int(f["offset"]), f
    # last-segment suffix match (e.g. user said 'main', match 'dbg.main')
    matches = [f for f in all_fns if f["name"].rsplit(".", 1)[-1] == token]
    if len(matches) == 1:
        return int(matches[0]["offset"]), matches[0]
    if len(matches) > 1:
        names = ", ".join(m["name"] for m in matches)
        raise ValueError(f"ambiguous symbol '{token}': matches {names}")
    return None


def _fn_end(f):
    """Exclusive end of f's code, or None if aflj gave no size."""
    ends = []
    size = int(f.get("size") or 0)
    if size > 0:
        ends.append(int(f["offset"]) + size)
    maxbound = int(f.get("maxbound") or 0)
    if maxbound > int(f["offset"]):
        ends.append(maxbound)   # split functions (.cold parts) reach further
    return max(ends) if ends else None


def _resolve_addr(addr, token, all_fns):
    """Return (offset, fn) for an address, resolving an in-function address
    to the enclosing function's entry (with a stderr note). Raises NotFound
    if the address is not within any known function -- below the first one,
    or past the end of the one below it (when its size is known)."""
    for f in all_fns:
        if int(f["offset"]) == addr:
            return int(f["offset"]), f
    # not a function entry -- find enclosing function by largest offset <= addr
    best = None
    for f in all_fns:
        o = int(f["offset"])
        if o <= addr and (best is None or o > int(best["offset"])):
            best = f
    if best is not None:
        end = _fn_end(best)
        if end is not None and addr >= end:
            raise NotFound(f"address {token} is not within any known function "
                           f"(past the end of {best['name']}, "
                           f"0x{int(best['offset']):x}-0x{end:x})")
        print(f"note: address 0x{addr:x} not a function entry; "
              f"using enclosing fn {best['name']} at 0x{int(best['offset']):x}",
              file=sys.stderr)
        return int(best["offset"]), best
    raise NotFound(f"address {token} not within any known function")


def resolve_to_offset(token, all_fns):
    """Resolve a user-supplied symbol-or-address token to a function entry
    offset and its rizin function dict.

    Accepts:
      - Exact rizin function name from aflj ('dbg.main', 'sym.classify').
      - Bare name: tries 'dbg.', 'sym.', 'fcn.', 'sym.imp.' prefixes,
        then a suffix match against the last dotted segment of every
        function name.
      - hex address ('0x401234'), plain-hex address ('401234'), decimal.
        Addresses inside a function (not at entry) resolve to the
        enclosing function's entry, with a note printed to stderr.

    Resolution order: a '0x'-prefixed or decimal token is treated as an
    address first; every other token is resolved as a NAME first and only
    falls back to plain-hex address interpretation when no name matches.
    That way a function literally named 'beef'/'cafe' resolves as a symbol;
    use a '0x' prefix to force the address reading.

    Raises NotFound (a ValueError) if unresolvable, ValueError if a suffix
    match is ambiguous.
    """
    s = token.strip()
    # Explicit address forms bind as addresses first.
    if s.startswith(("0x", "0X")) or s.isdigit():
        addr = parse_int_maybe(s)
        if addr is not None:
            return _resolve_addr(addr, token, all_fns)

    # Otherwise prefer a name match; fall back to a plain-hex address.
    hit = _resolve_name(token, all_fns)
    if hit is not None:
        return hit

    addr = parse_int_maybe(s)
    if addr is not None:
        return _resolve_addr(addr, token, all_fns)

    raise NotFound(f"could not resolve '{token}' to any function")


# ---- raw images (boot ROMs, RTOS blobs, flash dumps) ----------------------

class Image:
    """How to open the positional binary in rizin, and what to tell the
    generators about it that rizin can't know for a raw image.

    For an ELF (raw=False) only the optional symbols apply. For a raw image
    every fact rizin would read from ELF headers comes from the command line
    instead: --base is where the image is loaded (and module 0's link base
    in the site list), --arch/--bits/--endian (and optionally --cpu) pick
    the disassembler."""

    def __init__(self, raw=False, base=None, arch=None, bits=None,
                 endian=None, symbols=None, cpu=None):
        self.raw, self.base, self.arch = raw, base, arch
        self.bits, self.endian, self.cpu = bits, endian, cpu
        self.symbols = symbols or {}          # addr -> name (no rizin prefix)

    def rizin_flags(self):
        """rizin command-line flags that load the image."""
        if not self.raw:
            return []
        flags = ["-m", "0x%x" % self.base, "-a", self.arch, "-b", str(self.bits),
                 "-E", self.endian]
        if self.cpu:
            flags += ["-e", "asm.cpu=" + self.cpu]
        return flags

    def info(self):
        """The ij-like facts for a raw image (None for an ELF)."""
        if not self.raw:
            return None
        return {"arch": self.arch, "bits": self.bits,
                "endian": "BE" if self.endian == "big" else "LE",
                "baddr": self.base}

    def name_functions(self, fns):
        """Rename analysed functions that start at a --symbols address to
        sym.NAME (in place); returns fns."""
        for f in fns:
            name = self.symbols.get(int(f.get("offset", -1)))
            if name:
                f["name"] = "sym." + name
        return fns


def add_image_args(ap):
    """The raw-image / symbols options, shared by both generators."""
    g = ap.add_argument_group(
        "raw images",
        "Analyse a raw binary (boot ROM, RTOS image, flash dump) instead of "
        "an ELF. rizin is given -m BASE -a ARCH -b BITS -E ENDIAN; BASE is "
        "also module 0's link base in the site list, so offsets are "
        "address - BASE.")
    g.add_argument("--raw", action="store_true",
                   help="the binary is a raw image (needs --base, --arch, "
                        "--bits, --endian)")
    g.add_argument("--base", type=lambda s: int(s, 0), metavar="ADDR",
                   help="load address of the raw image (e.g. 0x80010000)")
    g.add_argument("--arch", metavar="ARCH",
                   help="rizin arch name: mips, arm, riscv, ppc, x86, avr, "
                        "xtensa, 8051, z80, 6502, pic, ... (rz-asm -L)")
    g.add_argument("--bits", type=int, choices=[8, 16, 32, 64])
    g.add_argument("--endian", choices=["big", "little"])
    g.add_argument("--cpu", metavar="CPU",
                   help="rizin asm.cpu for the raw image, where the arch has "
                        "variants (e.g. pic: pic18, midrange, baseline)")
    g.add_argument("--symbols", metavar="FILE",
                   help="name functions from FILE: `nm` output (ADDR TYPE "
                        "NAME; text symbols only), ADDR NAME or NAME ADDR "
                        "lines, or a Ghidra symbol-table CSV export (Name and "
                        "Location columns). Names become sym.NAME, for "
                        "--root, --cutoff and marker names. Works for ELFs too")


def image_from_args(ap, args):
    """Validate the raw-image options and build the Image (or ap.error)."""
    raw_opts = {"--base": args.base, "--arch": args.arch, "--bits": args.bits,
                "--endian": args.endian}
    if args.raw:
        missing = [k for k, v in raw_opts.items() if v is None]
        if missing:
            ap.error("--raw needs " + ", ".join(missing))
    else:
        given = [k for k, v in raw_opts.items() if v is not None]
        if args.cpu is not None:
            given.append("--cpu")
        if given:
            ap.error(", ".join(given) + " need --raw")
    syms = load_symbols(args.symbols) if args.symbols else {}
    if args.raw and syms:
        # Only addresses inside the image can be functions of it.
        try:
            end = args.base + os.path.getsize(args.binary)
        except OSError:
            end = None
        if end is not None:
            syms = {a: n for a, n in syms.items() if args.base <= a < end}
            if not syms:
                sys.exit(f"error: --symbols {args.symbols}: no symbol falls inside "
                         f"the image (0x{args.base:x}-0x{end:x}); is --base right?")
    return Image(args.raw, args.base, args.arch, args.bits, args.endian, syms,
                 args.cpu)


# nm symbol types that name code.
_NM_CODE_TYPES = set("TtWw")


def _parse_addr(tok):
    tok = tok.strip()
    if ":" in tok:                      # Ghidra "ram:80010000"
        space, tok = tok.rsplit(":", 1)
        if space.upper() == "EXTERNAL":  # imports: no address in the image
            raise ValueError(tok)
    if tok.lower().startswith("0x"):
        tok = tok[2:]
    return int(tok, 16)


def load_symbols(path):
    """Parse a symbols file into {addr: name}. Formats (detected per file):
      - Ghidra symbol-table CSV export: a header row with a Name column and
        a Location / Address / Entry Point column (with a Type column, only
        Function rows are kept);
      - `nm` output: ADDR TYPE NAME (only code types T t W w are kept;
        undefined symbols, which have no address, are skipped);
      - ADDR NAME or NAME ADDR per line.
    Where several names share an address the first one not starting with
    '_' wins (else the first). Blank lines and '#' comments are skipped."""
    import csv

    try:
        lines = open(path, encoding="utf-8", errors="replace").read().splitlines()
    except OSError as e:
        sys.exit(f"error: --symbols {path}: {e}")
    body = [l for l in lines if l.strip() and not l.lstrip().startswith("#")]
    pairs = []
    if body and "," in body[0]:
        rows = list(csv.reader(body))
        head = [c.strip().lower() for c in rows[0]]
        try:
            ni = head.index("name")
            ai = next(head.index(c) for c in ("location", "address", "entry point",
                                              "entry", "addr") if c in head)
        except (ValueError, StopIteration):
            sys.exit(f"error: --symbols {path}: CSV needs Name and Location "
                     f"(or Address) columns, got {rows[0]}")
        # Ghidra's symbol table lists data labels too; with a Type column,
        # only functions may become sites' functions.
        ti = head.index("type") if "type" in head else None
        for r in rows[1:]:
            if ti is not None and (len(r) <= ti or r[ti].strip().lower() != "function"):
                continue
            if len(r) > max(ni, ai):
                try:
                    pairs.append((_parse_addr(r[ai]), r[ni].strip()))
                except ValueError:
                    pass                 # External/no-address rows
    else:
        for l in body:
            f = l.split()
            try:
                if len(f) >= 3 and len(f[1]) == 1:
                    if f[1] in _NM_CODE_TYPES:
                        pairs.append((_parse_addr(f[0]), f[2]))
                elif len(f) == 2 and len(f[0]) == 1 and f[0].isalpha():
                    continue              # nm: undefined (U, w, v): no address
                elif len(f) == 2:
                    try:
                        pairs.append((_parse_addr(f[0]), f[1]))
                    except ValueError:
                        pairs.append((_parse_addr(f[1]), f[0]))
            except ValueError:
                sys.exit(f"error: --symbols {path}: cannot parse line {l!r}")
    out = {}
    for addr, name in pairs:
        if not name:
            continue
        cur = out.get(addr)
        if cur is None or (cur.startswith("_") and not name.startswith("_")):
            out[addr] = name
    if not out:
        sys.exit(f"error: --symbols {path}: no code symbols found")
    return out


# ---- which functions get sites: those at a function symbol ---------------

def ppc64_local_entry(machine, e_flags, st_other):
    """How far past its symbol a 64-bit PowerPC function's local entry point is (st_other,
    ELFv2 images only; 0 elsewhere). Every call reaches the local entry and only one through
    a pointer runs the instructions before it, so that is where the runner, a hook by name
    (uam/loader.h) and the lists take the function to start."""
    n = st_other >> 5
    return 1 << n if machine == 21 and e_flags & 3 == 2 and 2 <= n <= 6 else 0


def elf_code_entries(data):
    """(e_machine, entries, compressed) of an ELF, or None if `data` is not
    one. `entries`: the addresses of its function symbols (STT_FUNC /
    STT_GNU_IFUNC in an executable section) and of its entry point, with
    the state bit of ARM Thumb and MIPS16e/microMIPS addresses cleared and
    64-bit PowerPC functions at their local entry (ppc64_local_entry).
    Both generators (and their Ghidra ports) give sites only to functions
    that start at one of these (or at a --symbols address), so which
    functions have sites does not depend on the analyser. `compressed`: the
    MIPS16e/microMIPS function entries (st_other), a subset."""
    if len(data) < 52 or data[:4] != b"\x7fELF":
        return None
    cls, enc = struct.unpack_from("BB", data, 4)
    e = "<" if enc == 1 else ">"
    eflags = 0
    if cls == 1:
        machine, = struct.unpack_from(e + "H", data, 18)
        entry, = struct.unpack_from(e + "I", data, 24)
        shoff, = struct.unpack_from(e + "I", data, 32)
        shentsize, shnum = struct.unpack_from(e + "HH", data, 46)
        sh_fmt, sym_fmt, sym_size = e + "IIIIIIIIII", e + "IIIBBH", 16
    elif cls == 2 and len(data) >= 64:
        machine, = struct.unpack_from(e + "H", data, 18)
        entry, = struct.unpack_from(e + "Q", data, 24)
        shoff, = struct.unpack_from(e + "Q", data, 40)
        eflags, = struct.unpack_from(e + "I", data, 48)
        shentsize, shnum = struct.unpack_from(e + "HH", data, 58)
        sh_fmt, sym_fmt, sym_size = e + "IIQQQQIIQQ", e + "IBBHQQ", 24
    else:
        return None
    mask = ~1 if machine in (8, 40) else ~0     # EM_MIPS, EM_ARM
    secs = []                                   # (type, flags, addr, size, offset, link, entsize)
    for i in range(shnum):
        at = shoff + i * shentsize
        if at + struct.calcsize(sh_fmt) > len(data):
            break
        _n, typ, flags, addr, off, size, link, _i, _a, ent = struct.unpack_from(sh_fmt, data, at)
        secs.append((typ, flags, addr, size, off, link, ent))
    out, compressed = set(), set()
    tabs = [s for s in secs if s[0] == 2] or [s for s in secs if s[0] == 11]   # SYMTAB, else DYNSYM
    for _t, _f, _a, size, off, _l, _e in tabs:
        for at in range(off, min(off + size, len(data)) - sym_size + 1, sym_size):
            if cls == 1:
                _n, value, _s, info, other, shndx = struct.unpack_from(sym_fmt, data, at)
            else:
                _n, info, other, shndx, value, _s = struct.unpack_from(sym_fmt, data, at)
            if (info & 0xf) in (2, 10) and 0 < shndx < len(secs) and secs[shndx][1] & 4:
                out.add((value & mask) + ppc64_local_entry(machine, eflags, other))
                # STO_MIPS16; STO_MICROMIPS, alone or with STO_MIPS_PIC
                if machine == 8 and ((other & 0xf0) == 0xf0 or (other & 0xc0) == 0x80):
                    compressed.add(value & mask)
    for typ, flags, addr, size, _o, _l, _e in secs:
        if flags & 4 and addr <= (entry & mask) < addr + size:
            out.add(entry & mask)
            break
    return machine, out, compressed


def elf_layout(data):
    """(loads, code) of an ELF, or None if `data` is not one. `loads`: its
    PT_LOAD segments as (file offset, address, file size), in program-header
    order. `code`: the address ranges (start, end) that hold instructions --
    the allocated SHF_EXECINSTR sections when the ELF has section headers
    that name any, else the executable PT_LOAD segments; None when the ELF
    names neither. Both generators (and their Ghidra ports) put a site only
    on an instruction inside `code`: bytes an analyser disassembled anywhere
    else (a jump table in .rodata) are data."""
    if len(data) < 52 or data[:4] != b"\x7fELF":
        return None
    cls, enc = struct.unpack_from("BB", data, 4)
    e = "<" if enc == 1 else ">"
    if cls == 1:
        phoff, shoff = struct.unpack_from(e + "II", data, 28)
        phentsize, phnum, shentsize, shnum = struct.unpack_from(e + "HHHH", data, 42)
        ph_fmt, sh_fmt = e + "IIIIIIII", e + "IIIIIIIIII"
    elif cls == 2 and len(data) >= 64:
        phoff, shoff = struct.unpack_from(e + "QQ", data, 32)
        phentsize, phnum, shentsize, shnum = struct.unpack_from(e + "HHHH", data, 54)
        ph_fmt, sh_fmt = e + "IIQQQQQQ", e + "IIQQQQIIQQ"
    else:
        return None
    loads, exec_segs = [], []
    for i in range(phnum):
        at = phoff + i * phentsize
        if at + struct.calcsize(ph_fmt) > len(data):
            break
        if cls == 1:
            typ, off, vaddr, _p, filesz, memsz, flags, _a = struct.unpack_from(ph_fmt, data, at)
        else:
            typ, flags, off, vaddr, _p, filesz, memsz, _a = struct.unpack_from(ph_fmt, data, at)
        if typ != 1:                            # PT_LOAD
            continue
        loads.append((off, vaddr, filesz))
        if flags & 1 and memsz:                 # PF_X
            exec_segs.append((vaddr, vaddr + memsz))
    exec_secs = []
    for i in range(shnum):
        at = shoff + i * shentsize
        if at + struct.calcsize(sh_fmt) > len(data):
            break
        _n, _t, flags, addr, _o, size = struct.unpack_from(sh_fmt, data, at)[:6]
        if flags & 2 and flags & 4 and size:    # SHF_ALLOC, SHF_EXECINSTR
            exec_secs.append((addr, addr + size))
    return loads, (exec_secs or exec_segs or None)


def in_ranges(ranges, addr):
    """True if `addr` is inside one of the (start, end) `ranges`; None means
    no restriction."""
    if ranges is None:
        return True
    for start, end in ranges:
        if start <= addr < end:
            return True
    return False


def symbol_entries(path, image=None):
    """(e_machine, entries, compressed) of the image at `path`: the function
    entries that get sites -- an ELF's function symbols and entry point
    (elf_code_entries) and every --symbols address of `image` -- and the
    MIPS16e/microMIPS ones among them. e_machine is None for a raw image."""
    machine, out, compressed = None, set(), set()
    if image is None or not image.raw:
        try:
            with open(path, "rb") as f:
                found = elf_code_entries(f.read())
        except OSError as e:
            sys.exit(f"error: {path}: {e}")
        if found is not None:
            machine, out, compressed = found
    if image is not None:
        out |= set(image.symbols)
    return machine, out, compressed


def code_ranges(path, image=None):
    """The address ranges of the image at `path` that hold instructions
    (elf_layout), or None for no restriction: a raw image, which is code
    wherever the analyser finds a function, or an ELF that names none."""
    if image is not None and image.raw:
        return None
    try:
        with open(path, "rb") as f:
            found = elf_layout(f.read())
    except OSError as e:
        sys.exit(f"error: {path}: {e}")
    return found[1] if found is not None else None

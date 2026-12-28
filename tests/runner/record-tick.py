#!/usr/bin/env python3
"""record-tick.py - a recorded console entry on the very tick a message is delivered
(uam/record.h, uam/link.h; REDESIGN 25.13, S0), through uam-run.

    record-tick.py UAM_TEST_RUN LINKTEST.ELF ECHOTEST.ELF

pair-test: machine a sends one word to b's msg0 and polls on; b echoes its console, fed from
stdin. The run is recorded, the message's tick read from -t link, and the log's one entry
moved to that tick. Replayed, interpreter and JIT, the run must reach the log's end with the
message handed over and every byte echoed. Its digests are not the log's, which is of another
run (exit 133): progress and content are asked for, not agreement.
"""
import os
import re
import struct
import subprocess
import sys
import tempfile

run, link_elf, echo_elf = sys.argv[1:4]
TEXT = b'abc\n'
TICK_PS = 10000            # pair-test's machines run at 100 MHz
bad = 0


def check(ok, what, detail=''):
    global bad
    print(('ok: ' if ok else 'FAIL: ') + what + ('' if ok else ': ' + detail))
    bad |= not ok


def go(*args, stdin=b''):
    cmd = [run, '-b', 'pair-test', '--image', 'a=' + link_elf, '--image', 'b=' + echo_elf]
    for m, role in (('a', '01'), ('b', '02')):
        cmd += ['-o', f'{m}/net0.bus=wire', '-o', f'{m}/net0.latency=50us']
        cmd += ['-o', f'{m}/net0.mac=02:00:00:64:08:{role}']
    cmd += ['--console', 'a/null', '--console', 'b/stdio', '-t', 'link,machine=b',
            '--max-time', '3ms', *args]
    try:
        p = subprocess.run(cmd, input=stdin, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                           timeout=60)
    except subprocess.TimeoutExpired:
        return None, b'', 'no end within 60 s'
    return p.returncode, p.stdout, p.stderr.decode(errors='replace')


def arrivals(err):
    return [int(t) for t in re.findall(r'^b: link msg0 rx .* at=(\d+) ', err, re.M)]


with tempfile.TemporaryDirectory() as tmp:
    log, moved = os.path.join(tmp, 'r.log'), os.path.join(tmp, 'moved.log')
    rc, console, err = go('--record', log, stdin=TEXT)
    at = arrivals(err)
    check(rc == 124 and len(at) == 1 and at[0] % TICK_PS == 0 and b'<a>1' in console,
          'recorded: one message, the console echoed', f'exit {rc}: {err}')
    if bad:
        sys.exit(1)

    with open(log, 'rb') as f:
        data = bytearray(f.read())
    # an entry: u8 1, u64 time, u32 stream, u32 length, the bytes
    tail = struct.pack('<I', len(TEXT)) + TEXT
    entry = data.find(tail) - 13
    check(data.count(tail) == 1 and data[entry] == 1, 'the log holds one entry', data.hex())

    # the closing record ends with each source's place: its entries, and the hash over them
    def place(time):
        h = 0xcbf29ce484222325
        for v in (time, len(TEXT), *TEXT):
            h = (h ^ v) * 0x100000001b3 & (1 << 64) - 1
        return struct.pack('<QQ', 1, h)
    was = struct.unpack_from('<Q', data, entry + 1)[0]
    end = data.rfind(place(was))
    check(end > entry, 'the closing record holds the entry\'s place', data.hex())
    if bad:
        sys.exit(1)
    struct.pack_into('<Q', data, entry + 1, at[0] // TICK_PS)
    data[end:end + 16] = place(at[0] // TICK_PS)
    with open(moved, 'wb') as f:
        f.write(data)

    for jit in ([], ['--jit']):
        rc, out, err = go('--replay', moved, *jit)
        check(rc == 133 and arrivals(err) == at and out == console
              and 'world time 3000000000' in err,
              'the entry on the delivery\'s tick: both taken' + (' (--jit)' if jit else ''),
              f'exit {rc}: {out!r} {err}')
sys.exit(bad)

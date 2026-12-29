#!/usr/bin/env python3
"""floppy-run.py - floppies changed under a guest, through uam-run (uam/dev/fdc.h on uam/media.h;
REDESIGN 25.13, S6b).

    floppy-run.py UAM_TEST_RUN BIOSROM FLOPPY.BIN

x86_64-test boots a floppy whose boot sector (firmware-x86/floppy.asm) waits for the drive's
disk-change flag and, of each disk it then finds, prints the letter in sector 2 and counts
sector 3 up on the disk; "-" where the drive was empty first. The disk with its second count ends
the run. The changes are the run's own (--medium), or come from outside it (the monitor's
`medium`): the same output and state on the interpreter and the JIT, split by a snapshot around
every change, recorded and replayed, and from a snapshot in the middle of the recording; what a
replay refuses; the image files unchanged but with floppy-mode=rw.
"""
import os
import re
import subprocess
import sys
import tempfile

run, rom, boot = sys.argv[1:4]
bad = 0


def check(ok, what, detail=''):
    global bad
    print(('ok: ' if ok else 'FAIL: ') + what + ('' if ok else ': ' + detail[-600:]))
    bad |= not ok


with open(boot, 'rb') as f:
    BOOT = f.read()


def image(letter, sectors):
    return BOOT + letter * 512 + b'0' * 512 + bytes((sectors - 3) * 512)


def counted(img, n):
    return img[:1024] + bytes([n]) + img[1025:]


with tempfile.TemporaryDirectory() as tmp:
    a, b, hd = (os.path.join(tmp, n) for n in ('a.img', 'b.img', 'hd.img'))
    A, B = image(b'A', 2880), image(b'B', 1440)      # (18 sectors a track, and 9)

    def put(path, data):
        with open(path, 'wb') as f:
            f.write(data)

    def get(path):
        with open(path, 'rb') as f:
            return f.read()

    put(a, A)
    put(b, B)
    put(hd, b''.join(bytes([n]) * 512 for n in range(128)))
    DISKS = ('-o', 'floppy=' + a, '-o', 'floppy-spare=' + b)

    class Run:
        def __init__(self, *args, disks=DISKS):
            p = subprocess.run([run, '-b', 'x86_64-test', '--image', 'bios=' + rom, *disks,
                                '-o', 'ide0=' + hd, '-o', 'lpt=1', '-n', '2000000', '--state-digest',
                                *args], stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
            self.rc, self.err = p.returncode, p.stderr.decode(errors='replace')
            self.out = p.stdout.decode(errors='replace')
            d = re.search(r'state digest ([0-9a-f]{16})', self.err)
            self.digest = d and d.group(1)

        def said(self):
            return f'exit {self.rc}, {self.out!r}: {self.err}'

    OWN = [x for c in ('=@50000', '=floppy-spare@60000', '=floppy@80000', '=floppy-spare@100000')
           for x in ('--medium', 'fdc.a' + c)]
    WANT = 'BIOS OK\n-B1A1B2\n'
    first = Run(*OWN)
    check(first.rc == 0 and first.out == WANT, 'the run changes the disks', first.said())
    r = Run('--jit', *OWN)
    check(r.rc == 0 and r.out == WANT and r.digest == first.digest, 'the same (--jit)', r.said())
    snap = os.path.join(tmp, 's.snap')
    for n in (49999, 50000, 50003, 55000, 59999, 60001, 60500, 61500, 80001, 80700, 100001):
        s = Run(*OWN, '-n', str(n), '--save-snapshot', snap)
        r = Run(*OWN, '--jit', '--load-snapshot', snap)
        check(s.rc == 124 and r.rc == 0 and s.out + r.out == WANT and r.digest == first.digest,
              f'split at instruction {n}', s.said() + r.said())
    log = os.path.join(tmp, 'r.log')
    r = Run(*OWN, '--record', log)
    check(r.rc == 0 and r.digest == first.digest and 'recorded 0 entries' in r.err,
          "recorded: the run's own changes are no entries", r.said())
    for jit in ([], ['--jit']):
        r = Run(*OWN, *jit, '--replay', log)
        check(r.rc == 0 and r.out == WANT and r.digest == first.digest and 'digest agrees' in r.err,
              'replayed' + ''.join(jit), r.said())

    # From outside.
    mon, mid = os.path.join(tmp, 'mon'), os.path.join(tmp, 'mid.snap')
    put(mon, f'''@50000 medium
@50000 medium fdc.a -
@60000 medium fdc.a floppy-spare
@70000 snap save mid {mid}
@80000 medium fdc.a floppy
@100000 medium fdc.a floppy-spare
@100100 medium fdc.b floppy
'''.encode())
    rec = Run('--monitor-script', mon, '--record', log)
    check(rec.rc == 0 and rec.out == WANT and 'recorded 4 entries' in rec.err,
          'changed from outside, recorded', rec.said())
    check('fdc.a in=floppy media=floppy,floppy-spare waiting=0' in rec.err and 'fdc.b in=- ' in rec.err
          and "floppy is not one of fdc.b's media" in rec.err, 'the drives listed', rec.said())
    for jit in ([], ['--jit']):
        for frm, out in (([], WANT), (['--load-snapshot', mid], 'A1B2\n')):
            r = Run(*jit, *frm, '--replay', log)
            check(r.rc == 0 and r.out == out and r.digest == rec.digest and 'digest agrees' in r.err,
                  'replayed' + ' '.join(['', *jit, *frm[:1]]), r.said())
    check(get(a) == A and get(b) == B, 'the image files are as they were')
    put(b, counted(B, ord('5')))
    r = Run('--replay', log)
    check(r.rc == 2 and "the store /floppy-spare's image differs from the log's" in r.err,
          'refused: replaying with another spare disk', r.said())
    put(b, B)
    r = Run('--replay', log, disks=DISKS[:2])
    check(r.rc == 2, 'refused: replaying without it', r.said())

    # Written through.
    RW = (*DISKS, '-o', 'floppy-mode=rw', '-o', 'floppy-spare-mode=rw')
    r = Run(*OWN, disks=RW)
    check(r.rc == 0 and r.out == WANT and get(a) == counted(A, ord('1'))
          and get(b) == counted(B, ord('2')), 'written through, each disk its own', r.said())
    put(a, A)
    put(b, B)
    r = Run(*OWN, '--record', log + '2', disks=RW)
    check(r.rc == 2 and 'the store /floppy (blockdev-file), taken by main/fdc, writes through' in r.err
          and get(a) == A, 'refused: recording disks written through', r.said())
    r = Run(*OWN, disks=(*DISKS, '-o', 'floppy-spare-mode=ro'))
    check(r.rc == 1 and r.out == 'BIOS OK\n-B', 'a read-only disk is write-protected', r.said())
    r = Run(disks=('-o', 'floppy=' + hd))
    check(r.rc == 2 and 'fdc: declaring floppy for drive 0: no floppy has its size' in r.err,
          'refused: an image of no floppy size', r.said())
sys.exit(bad)

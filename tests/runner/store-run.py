#!/usr/bin/env python3
"""store-run.py - a guest that writes its disk, through uam-run (uam/blockdev.h, uam/record.h;
REDESIGN 25.6, 25.9).

    store-run.py UAM_TEST_RUN BIOSROM

x86_64-test boots a floppy whose boot sector writes sector 5 of the IDE disk, reads it back
and ends the run (status 0) if it holds what was written. A disk opened with no mode is volatile: the
image file is as it was, on the interpreter and on the JIT; ide0-mode=rw writes
it to the file. Recorded and replayed with the volatile disk, the replay agrees; it is refused
(exit 2, nothing run) with another image, with the disk in another mode, without the disk, and,
as the recording is, with a disk written through. So is a recording of a board whose flash
device writes its image file.
"""
import os
import subprocess
import sys
import tempfile

run, rom = sys.argv[1:3]
SECTOR = 5
bad = 0


def check(ok, what, detail=''):
    global bad
    print(('ok: ' if ok else 'FAIL: ') + what + ('' if ok else ': ' + detail))
    bad |= not ok


def command(cmd):
    """One sector, SECTOR, of device 0; the command; until the device wants data moved."""
    return bytes([
        0xBA, 0xF6, 0x01, 0xB0, 0xE0, 0xEE,      # mov dx, 1F6h; mov al, E0h; out dx, al
        0xBA, 0xF2, 0x01, 0xB0, 0x01, 0xEE,      # the count: 1
        0x42, 0xB0, SECTOR, 0xEE,                # the sector, 24 bits
        0x42, 0x30, 0xC0, 0xEE, 0x42, 0xEE,
        0xBA, 0xF7, 0x01, 0xB0, cmd, 0xEE,
        0xEC, 0xA8, 0x08, 0x74, 0xFB])           # in al, dx; test al, 8; jz back


BOOT = bytes([0xFA]) + command(0x30) + bytes([   # cli; WRITE SECTORS
    0xB9, 0x00, 0x01, 0xBA, 0xF0, 0x01,          # mov cx, 256; mov dx, 1F0h
    0xB8, 0x5A, 0xA5, 0xEF, 0xE2, 0xFD,          # mov ax, A55Ah; out dx, ax; loop back
    0xBA, 0xF7, 0x01, 0xEC, 0xA8, 0x80, 0x75, 0xFB,    # until it is not busy
]) + command(0x20) + bytes([                     # READ SECTORS
    0xBA, 0xF0, 0x01, 0xED,                      # mov dx, 1F0h; in ax, dx
    0x3D, 0x5A, 0xA5, 0x75, 0x0B,                # cmp ax, A55Ah; jne hang
    0x66, 0xB8, 0x55, 0x55, 0x00, 0x00,          # mov eax, 5555h
    0xBA, 0x00, 0x07, 0x66, 0xEF,                # out 700h, eax: the run ends, status 0
    0xF4, 0xEB, 0xFD])                           # hang: hlt; jmp hang

with tempfile.TemporaryDirectory() as tmp:
    fd, hd = os.path.join(tmp, 'fd.img'), os.path.join(tmp, 'hd.img')
    with open(fd, 'wb') as f:
        f.write(BOOT + bytes(510 - len(BOOT)) + b'\x55\xAA' + bytes(1474560 - 512))
    image = b''.join(bytes([n]) * 512 for n in range(128))
    written = image[:SECTOR * 512] + b'\x5A\xA5' * 256 + image[(SECTOR + 1) * 512:]

    def put(data=image):
        with open(hd, 'wb') as f:
            f.write(data)

    def disk():
        with open(hd, 'rb') as f:
            return f.read()

    def go(*args, disk_opts=('-o', 'ide0=' + hd)):
        p = subprocess.run([run, '-b', 'x86_64-test', '--image', 'bios=' + rom, '-o',
                            'floppy=' + fd, *disk_opts, '-n', '2000000', *args],
                           stdin=subprocess.DEVNULL, capture_output=True, timeout=60)
        return p.returncode, p.stderr.decode(errors='replace')

    RW = ('-o', 'ide0=' + hd, '-o', 'ide0-mode=rw')
    for jit in ([], ['--jit']):
        how = ' (--jit)' if jit else ''
        put()
        rc, err = go(*jit)
        check(rc == 0 and disk() == image, 'by default the write stays in memory' + how,
              f'exit {rc}, the file {"kept" if disk() == image else "changed"}: {err}')
        rc, err = go(*jit, disk_opts=RW)
        check(rc == 0 and disk() == written, 'ide0-mode=rw: the write reaches the file' + how,
              f'exit {rc}: {err}')

    put()
    log, no = os.path.join(tmp, 'r.log'), os.path.join(tmp, 'no.log')
    rc, err = go('--record', log)
    check(rc == 0 and os.path.exists(log) and disk() == image, 'recorded', f'exit {rc}: {err}')
    for jit in ([], ['--jit']):
        rc, err = go('--replay', log, *jit)
        check(rc == 0 and disk() == image, 'replayed' + (' (--jit)' if jit else ''),
              f'exit {rc}: {err}')

    THROUGH = ('writes through to its host file: a replay would start from what the recording '
               'left there; open it volatile (the default)')
    rc, err = go('--record', no, disk_opts=RW)
    check(rc == 2 and 'the store /ide0 ' in err and THROUGH in err and not os.path.exists(no)
          and disk() == image, 'refused: recording a disk written through', f'exit {rc}: {err}')
    rc, err = go('--replay', log, disk_opts=RW)
    check(rc == 2 and 'the store /ide0 ' in err and THROUGH in err and disk() == image,
          'refused: replaying on a disk written through', f'exit {rc}: {err}')
    rc, err = go('--replay', log, disk_opts=('-o', 'ide0=' + hd, '-o', 'ide0-mode=ro'))
    check(rc == 2 and 'the store /ide0 is volatile in the log, read-only in the world' in err,
          'refused: replaying on a read-only disk', f'exit {rc}: {err}')
    put(written)
    rc, err = go('--replay', log)
    check(rc == 2 and "the store /ide0's image differs from the log's (digest 0x" in err,
          'refused: replaying on another image', f'exit {rc}: {err}')
    put(image + bytes(512))
    rc, err = go('--replay', log)
    check(rc == 2 and 'the store /ide0 has 128 sectors of 512 bytes in the log, 129 of 512 in '
          'the world' in err, 'refused: replaying on a larger image', f'exit {rc}: {err}')

    # a flash that writes its file (x86_64-ref -o persist=1) is no store: the device says so
    flash = os.path.join(tmp, 'flash.bin')
    with open(rom, 'rb') as f:
        code = f.read()
    with open(flash, 'wb') as f:
        f.write(code.rjust(65536, b'\xFF'))
    for opts, want in ((['-o', 'persist=1'], 2), ([], 124)):
        p = subprocess.run([run, '-b', 'x86_64-ref', '--image', 'flash=' + flash, '-n', '100',
                            '--record', no, *opts], stdin=subprocess.DEVNULL,
                           capture_output=True, timeout=60)
        err = p.stderr.decode(errors='replace')
        said = 'the flash main/flash writes through to its host file: a replay would' in err
        check(p.returncode == want and said == bool(opts) and os.path.exists(no) != bool(opts),
              'refused: recording a flash that writes its file' if opts
              else 'the same flash without its file: recorded', f'exit {p.returncode}: {err}')
sys.exit(bad)

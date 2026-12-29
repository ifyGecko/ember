#!/usr/bin/env python3
"""store-run.py - a guest that writes its disk, through uam-run (uam/blockdev.h, uam/record.h;
REDESIGN 25.6, 25.9).

    store-run.py UAM_TEST_RUN BIOSROM

x86_64-test boots a floppy whose boot sector writes sector 5 of the IDE disk, reads it back
and ends the run (status 0) if it holds what was written. A disk opened with no mode is volatile: the
image file is as it was, on the interpreter and on the JIT; ide0-mode=rw writes
it to the file. Recorded and replayed with the volatile disk, the replay agrees; it is refused
(exit 2, nothing run) with another image, with the disk in another mode, without the disk, and,
as the recording is, with a disk written through. The boot flash's image (x86_64-ref) is a store
too: a guest that programs and erases it changes the file with persist=1 alone, at once, and then
a recording and a replay are refused; a replay on another image is refused; one that is no whole
number of sectors, or not the flash's size, is not written through.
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

    def put(data=image, path=hd):
        with open(path, 'wb') as f:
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

    # The boot flash. The guest, at 4 GiB - 64 KiB, enters protected mode with flat segments,
    # copies its code to memory (the flash answers with its status while it is written), erases
    # the image's second 4 KiB block, programs two bytes, one the last of its sector, and reads
    # one back.
    flash = os.path.join(tmp, 'flash.bin')
    BASE = 0x100000000 - 0x10000

    def poke(at, v):
        return bytes([0xC6, 0x05]) + (BASE + at).to_bytes(4, 'little') + bytes([v])

    copy32 = (bytes([0x66, 0xB8, 0x08, 0x00, 0x8E, 0xD8, 0x8E, 0xC0, 0xFC])   # ds = es = 8; cld
              + bytes([0xBE]) + (BASE + 0xF300).to_bytes(4, 'little')      # mov esi, F300h
              + bytes([0xBF, 0x00, 0x80, 0x00, 0x00, 0xB9, 0x80, 0x00, 0x00, 0x00])  # 8000h, 128
              + bytes([0xF3, 0xA4, 0xB8, 0x00, 0x80, 0x00, 0x00, 0xFF, 0xE0]))   # rep movsb; jmp
    code32 = (poke(0x1000, 0x20) + poke(0x1000, 0xD0)                      # erase
              + poke(0x1005, 0x40) + poke(0x1005, 0x5A)                    # program
              + poke(0x11FF, 0x40) + poke(0x11FF, 0x3C) + poke(0x1000, 0xFF)
              + bytes([0xA0]) + (BASE + 0x1005).to_bytes(4, 'little')      # mov al, [..]
              + bytes([0x3C, 0x5A, 0x75, 0xFE, 0xEB, 0xFE]))               # cmp al, 5Ah; hang
    GDT = 0xF100
    code16 = (bytes([0xFA, 0x2E, 0x66, 0x0F, 0x01, 0x16, 0x20, 0xF1])      # cli; o32 lgdt [cs:F120h]
              + bytes([0x0F, 0x20, 0xC0, 0x0C, 0x01, 0x0F, 0x22, 0xC0])    # cr0.PE
              + bytes([0x66, 0xEA]) + (BASE + 0xF200).to_bytes(4, 'little') + bytes([0x10, 0x00]))
    rom64 = bytearray(b'\xEE' * 0xF000 + b'\xFF' * 0x1000)
    rom64[0xF000:0xF000 + len(code16)] = code16
    rom64[GDT:GDT + 24] = (bytes(8) + bytes.fromhex('ffff00000093cf00')
                           + bytes.fromhex('ffff0000009bcf00'))
    rom64[GDT + 0x20:GDT + 0x26] = (23).to_bytes(2, 'little') + (BASE + GDT).to_bytes(4, 'little')
    rom64[0xF200:0xF200 + len(copy32)] = copy32
    rom64[0xF300:0xF300 + len(code32)] = code32
    rom64[0xFFF0:0xFFF3] = bytes([0xE9]) + (0xF000 - 0xFFF3 & 0xFFFF).to_bytes(2, 'little')
    rom64 = bytes(rom64)
    done = bytearray(rom64)
    done[0x1000:0x2000] = b'\xFF' * 0x1000
    done[0x1005], done[0x11FF] = 0x5A, 0x3C

    def ref(*args):
        p = subprocess.run([run, '-b', 'x86_64-ref', '--image', 'flash=' + flash, '-n', '1000',
                            '--state-digest', *args], stdin=subprocess.DEVNULL, capture_output=True,
                           timeout=60)
        return p.returncode, p.stderr.decode(errors='replace')

    def flash_is(want):
        with open(flash, 'rb') as f:
            return f.read() == bytes(want)

    def digest_in(err):
        return [x for x in err.split('\n') if x.startswith('uam-run: state digest')]

    for jit in ([], ['--jit']):
        how = ' (--jit)' if jit else ''
        put(rom64, flash)
        rc, err = ref(*jit)
        plain = digest_in(err)
        check(rc == 124 and flash_is(rom64), 'by default the flash file is only read' + how,
              f'exit {rc}: {err}')
        rc, err = ref('-o', 'persist=1', *jit)
        check(rc == 124 and flash_is(done) and digest_in(err) == plain and plain,
              'persist=1: the programs and the erase reach the file, the guest sees the same' + how,
              f'exit {rc}: {err}')
    put(rom64, flash)
    rc, err = ref('--record', log)
    check(rc == 124 and flash_is(rom64), 'the same flash without persist: recorded', f'exit {rc}: {err}')
    rc, err = ref('--replay', log)
    check(rc == 124 and flash_is(rom64) and digest_in(err) == plain, 'and replayed', f'exit {rc}: {err}')
    for how in ('--record', no), ('--replay', log):
        rc, err = ref('-o', 'persist=1', *how)
        check(rc == 2 and 'the store /flash (blockdev-file), taken by main/flash, ' in err
              and THROUGH in err and not os.path.exists(no) and flash_is(rom64),
              f'refused: {how[0]} with persist=1', f'exit {rc}: {err}')
    put(done, flash)
    rc, err = ref('--replay', log)
    check(rc == 2 and "the store /flash's image differs from the log's (digest 0x" in err,
          'refused: replaying on another flash image', f'exit {rc}: {err}')
    for size, line in ((0x10000 + 7, 'is no whole number of sectors, so it cannot be written through'),
                       (0x10000 + 512, 'is smaller than the flash, so it cannot be written through')):
        put(rom64.ljust(size, b'\xFF'), flash)
        rc, err = ref('-o', 'persist=1')
        check(rc == 2 and 'flash: the store /flash: its image ' + line in err,
              f'refused: persist=1 on an image of {size} bytes', f'exit {rc}: {err}')
        rc, err = ref()
        check(rc != 2, 'which is read all the same', f'exit {rc}: {err}')
sys.exit(bad)

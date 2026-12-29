/*
 * disk.h - A device that keeps sectors, over the media base (uam/media.h; disk.c). ember's tests
 * only: rv32-test -o disk=1, tests/unit/test_media.c, tests/bench/regbench.c.
 *
 * "test,disk": one drive "a" of sectors of 512 bytes, and a window of four sectors that
 * requests read into and write from. Registers (32-bit):
 *   0x00 SECTOR  the first sector of the next request
 *   0x04 COUNT   how many: 1 after a reset
 *   0x08 CMD     write: bits 0-1: 1 read, 2 write, 3 drop every request waiting; bits 4-5:
 *                the first window sector, w. Requests wait in line, up to 8
 *   0x0C STATUS  bit 0 DONE: a request ended; bit 1 CHANGED: the medium changed; writing 1
 *                clears each. Read only: bit 2: a medium is in, bits 8-15: the requests waiting
 *   0x10 CTRL    bit 0: interrupts
 *   0x14 MEDIUM  write k: the k-th medium in (from 1; 0: none) DELAY ticks after the write
 *                (uam_media_request); reads what is in
 *   0x18 DELAY   ticks
 *   0x1C CHANGES the changes of medium since the reset
 *   0x20 SIZE    read only: the sectors of what is in, 0: nothing is
 *   0x30 RESULT  read only, a word for each w: how the last request of that window sector
 *   ... 0x3C     went: 0 none, or waiting; 1 well; 2 the drive was empty or its medium taken
 *                out; 3 refused (beyond the medium, beyond the window, too many)
 *   0x800 WINDOW 2048 bytes, any access size
 * A write takes its data from the window as it is asked for. Line end: output "irq" (DONE or
 * CHANGED while interrupts are on). The detach op drops the requests waiting; the media and what
 * is in stay.
 */
#ifndef UAM_TEST_DISK_H
#define UAM_TEST_DISK_H

#include "uam/machine.h"
#include "uam/media.h"

#define TEST_DISK_SIZE    0x1000u
#define TEST_DISK_SECTOR  512u
#define TEST_DISK_WINDOW  4u       /* sectors */

enum {
    TEST_DISK_SECTOR_NO = 0x00, TEST_DISK_COUNT = 0x04, TEST_DISK_CMD = 0x08,
    TEST_DISK_STATUS = 0x0C, TEST_DISK_CTRL = 0x10, TEST_DISK_MEDIUM = 0x14,
    TEST_DISK_DELAY = 0x18, TEST_DISK_CHANGES = 0x1C, TEST_DISK_SECTORS = 0x20,
    TEST_DISK_RESULT = 0x30, TEST_DISK_DATA = 0x800,
};
enum { TEST_DISK_READ = 1, TEST_DISK_WRITE = 2, TEST_DISK_CANCEL = 3 };
enum { TEST_DISK_DONE = 1u << 0, TEST_DISK_CHANGED = 1u << 1, TEST_DISK_IN = 1u << 2 };

/* Neither mapped nor wired, its drive without a medium: the caller's to do. A request takes
 * per_request + per_sector * COUNT ticks. NULL, logged. */
uam_device *test_disk_create(uam_machine *m, const char *name, uint64_t per_request,
                             uint64_t per_sector);
uam_media  *test_disk_drive(uam_device *disk);
/* Requests go to the store by calls of its own and not through the media base, as a controller
 * without it does, a read into a buffer and on from there to where it belongs (as one that
 * masters the bus or has a DMA channel), or, `straight`, into the window at once: what the base
 * costs is measured against them (regbench). For a disk without latency. */
void        test_disk_direct(uam_device *disk, bool straight);

/* A disk "disk0" whose drive has two media, stores in host memory: PREFIXred, 64 sectors, in at
 * power-on, and PREFIXblue, 40 sectors. */
uam_device *test_disk_add(uam_machine *m, const char *prefix);

#endif /* UAM_TEST_DISK_H */

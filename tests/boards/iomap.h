/*
 * iomap.h - A table of pages that translates a device's addresses (iomap.c), an example of the
 * offering end of uam/dma_map.h. ember's tests only: spu-mfc-test -o map=1, the determinism
 * tester's world "maps", tests/unit/test_dma_map.c and test_spu_mfc.c.
 *
 * "test,iomap" offers "dma-map" to any number of devices, whose addresses are one space to it:
 * the stream does not count. A page is 4 KiB, and an answer holds to its end. It has room for
 * TEST_IOMAP_PAGES pages, none after a reset. A miss's code is TEST_IOMAP_NONE, no such page, or
 * TEST_IOMAP_READ_ONLY, a write to one that is read only.
 *
 * Registers (32-bit, big-endian):
 *   0x00 PAGE_HI, 0x04 PAGE_LO     a page's address as a device gives it
 *   0x08 FRAME_HI, 0x0C FRAME_LO   where it lies
 *   0x10 SET     a write carries out the four above: 0 the page is taken out, 1 it is put in
 *                read only, 3 it is put in; one that is there already is changed. Reads 1 when
 *                there was no room for the last, else 0
 *   0x14 COUNT   read only: the pages in it
 * The low 12 bits of the addresses do not count.
 */
#ifndef UAM_TEST_IOMAP_H
#define UAM_TEST_IOMAP_H

#include "uam/machine.h"

#define TEST_IOMAP_SIZE  0x100u
#define TEST_IOMAP_PAGE  0x1000u
#define TEST_IOMAP_PAGES 64u

enum {
    TEST_IOMAP_PAGE_HI = 0x00, TEST_IOMAP_PAGE_LO = 0x04, TEST_IOMAP_FRAME_HI = 0x08,
    TEST_IOMAP_FRAME_LO = 0x0C, TEST_IOMAP_SET = 0x10, TEST_IOMAP_COUNT = 0x14,
};
enum { TEST_IOMAP_NONE = 1, TEST_IOMAP_READ_ONLY = 2 };                        /* codes */
enum { TEST_IOMAP_OUT = 0, TEST_IOMAP_READ = 1, TEST_IOMAP_WRITE = 3 };        /* SET */

/* Not mapped: the caller's to do. NULL, logged. */
uam_device *test_iomap_create(uam_machine *m, const char *name);
/* What the registers do, for a program: false when there is no room. */
bool        test_iomap_set(uam_device *iomap, uint64_t page, uint64_t frame, unsigned how);

#endif /* UAM_TEST_IOMAP_H */

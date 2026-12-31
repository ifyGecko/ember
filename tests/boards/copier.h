/*
 * copier.h - A device that copies memory, both addresses translated by whoever answers its need
 * "map" (uam/dma_map.h). ember's tests only: view_test.c, the determinism tester's world "views".
 *
 * "test,copier" reads LEN bytes at SRC, then writes them at DST, DELAY units of its clock after a
 * write to GO (0: at once), all of it at that moment. Both ranges are asked for whole before
 * their data moves, so a miss at DST leaves nothing written.
 *
 * Registers (32-bit, big-endian):
 *   0x00 SRC, 0x04 DST, 0x08 LEN   1 to TEST_COPIER_MAX bytes
 *   0x0C DELAY      fixed when it is created; read only
 *   0x10 GO         a write starts; ignored while it is busy
 *   0x14 STATUS     read only: TEST_COPIER_BUSY, _DONE, _MISS (SRC or DST was not mapped), _ERROR
 *   0x18 MISS_AT, 0x1C MISS_CODE   the last miss's address, and the answerer's code
 *   0x20 COUNT      copies done
 */
#ifndef UAM_TEST_COPIER_H
#define UAM_TEST_COPIER_H

#include "uam/machine.h"

#define TEST_COPIER_SIZE 0x40u
#define TEST_COPIER_MAX  0x4000u

enum { TEST_COPIER_BUSY = 1, TEST_COPIER_DONE = 2, TEST_COPIER_MISS = 3, TEST_COPIER_ERROR = 4 };

/* Not mapped, "map" not joined: the caller's to do. NULL, logged. */
uam_device *test_copier_create(uam_machine *m, const char *name, uint32_t delay);

#endif /* UAM_TEST_COPIER_H */

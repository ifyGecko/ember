/*
 * stamp.h - A cycle-stamping test device (stamp.c): it logs the time and the kind of every
 * access a master makes of it, so that a test can read at which cycle of an instruction
 * each access was made (bus timing, REDESIGN 23.6 and 23.19 T3). ember's tests only
 * (test_bus_probe_6502, 6502-test).
 *
 * Every byte offset of its window (TEST_STAMP_SIZE bytes) answers:
 *   read   the low bits of the access's time (uam_device_now: ticks of the device's clock,
 *          a hart's cycles when the board puts it on the hart's clock), as wide as the read
 *   write  ignored, but at TEST_STAMP_LINE, whose bit 0 is the level of the output line
 *          "irq" from the access's time on
 * and is logged: the time, read or write, the offset, the value read or written. The log
 * holds the first TEST_STAMP_LOG accesses since reset and counts the rest. A debugger's
 * peek reads the line's level and logs nothing. The log, its count and the line are saved
 * in snapshots: a run cut by a snapshot and restored logs what the whole run logs.
 */
#ifndef UAM_TEST_STAMP_H
#define UAM_TEST_STAMP_H

#include "uam/machine.h"

#define TEST_STAMP_SIZE 0x40u
#define TEST_STAMP_LINE 0x3Fu
#define TEST_STAMP_LOG  4096u

typedef struct test_stamp_entry {
    uint64_t time;
    uint64_t value;
    uint16_t off;
    bool     write;
} test_stamp_entry;

/* The device, placed in m as `name` (not mapped: the caller maps it, at most
 * TEST_STAMP_SIZE bytes). NULL, logged. */
uam_device *test_stamp_create(uam_machine *m, const char *name);

/* The accesses logged since reset (at most TEST_STAMP_LOG; *n their number) and how many
 * were made in all. */
const test_stamp_entry *test_stamp_log(const uam_device *dev, size_t *n, uint64_t *total);

/* Forget the log (the line keeps its level). */
void test_stamp_clear(uam_device *dev);

#endif /* UAM_TEST_STAMP_H */

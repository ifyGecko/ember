/*
 * busram.h - A logging memory test device (busram.c): a window of memory that a master
 * reads and writes as RAM, every access logged with its time, so that a test sees every
 * data access a processor makes in it, at its cycle, with the value it carried (bus
 * timing's differential test, REDESIGN 23.6; test_bus_6502). ember's tests only.
 *
 *   read, write   as RAM; logged: the time (uam_device_now: the device's clock, a hart's
 *                 cycles when the test puts it on the hart's clock), the bus address (the
 *                 window's base, given at creation, plus the offset), the value, the kind
 *   the line      a write at the line address (test_busram_set_line_at; none by default)
 *                 sets the output "irq" to its bit 0; a timer of the device raises it at
 *                 a cycle (test_busram_raise_at) or every `period` cycles from a phase
 *                 (test_busram_set_period); the guest lowers it by writing 0 there
 *   sync          counts the calls whose time is before the last one's (a time going
 *                 backwards: test_busram_backwards), and changes nothing else
 * The memory, the log (its first TEST_BUSRAM_LOG accesses and the count), the line and
 * the timer are saved in snapshots; the backwards count is not state.
 */
#ifndef UAM_TEST_BUSRAM_H
#define UAM_TEST_BUSRAM_H

#include "uam/machine.h"

#define TEST_BUSRAM_LOG 16384u

typedef struct test_busram_entry {
    uint64_t time;
    uint32_t addr;
    uint8_t  value;
    bool     write;
} test_busram_entry;

/* The device, placed in m as `name`, its window `size` bytes for bus address `base`
 * (not mapped: the caller maps it there). NULL, logged. */
uam_device *test_busram_create(uam_machine *m, const char *name, uint32_t base, uint32_t size);

/* Its memory (size bytes), to fill or read without logging. */
uint8_t *test_busram_bytes(uam_device *dev);
/* The accesses logged since the last clear (at most TEST_BUSRAM_LOG; *n their number), and
 * how many were made in all. */
const test_busram_entry *test_busram_log(const uam_device *dev, size_t *n, uint64_t *total);
void test_busram_clear(uam_device *dev);

/* The line: the address whose writes drive it (outside the window: none); a raise at the
 * device's clock count `when` (one timer: replaces a pending raise and stops a period); a
 * raise every `period` counts from `first` (0: none). */
void test_busram_set_line_at(uam_device *dev, uint32_t addr);
void test_busram_raise_at(uam_device *dev, uint64_t when);
void test_busram_set_period(uam_device *dev, uint64_t first, uint64_t period);
bool test_busram_line(const uam_device *dev);
uint64_t test_busram_backwards(const uam_device *dev);
uint64_t test_busram_syncs(const uam_device *dev);

#endif /* UAM_TEST_BUSRAM_H */

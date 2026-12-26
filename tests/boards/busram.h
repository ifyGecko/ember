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
 *   stalls        every access (each read, each write) stalls the master some cycles
 *                 (test_busram_set_stall; none by default)
 *   steals        a DMA-like master on the bus (test_busram_set_dma; none by default): a
 *                 write at its address steals the value's cycles (at most `max`) from a
 *                 hart from the cycle after the write; its timer steals `cycles` from a
 *                 cycle on, once or every `period` (test_busram_dma_every)
 * The memory, the log (its first TEST_BUSRAM_LOG accesses and the count), the line and
 * the timer are saved in snapshots, and the steal timer where steals are set; the
 * backwards count is not state. Stalls and steals are declared to the limit rule
 * (uam_device_max_stall: the stall plus the largest steal), so both are set before sealing.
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
/* The same, served in register units of `unit` bytes (uam_device_ops impl_min and impl_max:
 * 1, a byte at a time; 4, four bytes only, a write of fewer read first to merge; anything
 * else as test_busram_create, any width of 1 to 8): each unit is one call into the device,
 * one access of its, which stalls (REDESIGN 23.18, an access the bus serves in pieces). */
uam_device *test_busram_create_units(uam_machine *m, const char *name, uint32_t base, uint32_t size,
                                     unsigned unit);

/* Its memory (size bytes), to fill or read without logging. */
uint8_t *test_busram_bytes(uam_device *dev);
/* The accesses logged since the last clear (at most TEST_BUSRAM_LOG; *n their number), and
 * how many were made in all. */
const test_busram_entry *test_busram_log(const uam_device *dev, size_t *n, uint64_t *total);
void test_busram_clear(uam_device *dev);
/* Called at each byte logged (after it is), to see the run's state at the access (NULL: none). */
void test_busram_set_observer(uam_device *dev, void (*fn)(void *ctx, uam_device *dev), void *ctx);

/* The line: the address whose writes drive it (outside the window: none); a raise at the
 * device's clock count `when` (one timer: replaces a pending raise and stops a period); a
 * raise every `period` counts from `first` (0: none). */
void test_busram_set_line_at(uam_device *dev, uint32_t addr);
void test_busram_raise_at(uam_device *dev, uint64_t when);
void test_busram_set_period(uam_device *dev, uint64_t first, uint64_t period);
bool test_busram_line(const uam_device *dev);
uint64_t test_busram_backwards(const uam_device *dev);
uint64_t test_busram_syncs(const uam_device *dev);

/* Stalls and steals (REDESIGN 23.4), before sealing: each access stalls `cycles`; a write
 * at `addr` steals its value's cycles (at most `max`) from `hart` from the cycle after it.
 * The steal timer (after sealing: steals are armed on a sealed machine): `cycles` from
 * `first` on, and every `period` after (0: once; cycles 0: none). How many steals armed. */
uam_status test_busram_set_stall(uam_device *dev, uint64_t cycles);
uam_status test_busram_set_dma(uam_device *dev, uam_hart *hart, uint32_t addr, uint64_t max);
void test_busram_dma_every(uam_device *dev, uint64_t first, uint64_t period, uint64_t cycles);
uint64_t test_busram_dmas(const uam_device *dev);

#endif /* UAM_TEST_BUSRAM_H */

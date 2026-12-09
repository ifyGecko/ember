/*
 * mixed.h - The mailbox the two harts of rv32-mips-test share, at physical 0x1000.
 *
 * Words, each written by one hart in its own byte order: the RISC-V hart (little-endian)
 * writes RV_WORD to rv; the MIPS hart (big-endian) waits for it, then writes MIPS_WORD to
 * answer, what it read from rv to seen, its EBase.CPUNum to id, and 1 to done, last. The
 * RISC-V hart waits for done and checks each: a word the other hart wrote reads
 * byte-swapped, and the word the MIPS hart read back from rv and wrote again reads as
 * RV_WORD.
 */
#ifndef MIXED_H
#define MIXED_H

#include <stdint.h>

#define MAILBOX_PHYS 0x1000u
#define RV_WORD      0x11223344u
#define MIPS_WORD    0x55667788u

struct mailbox {
    uint32_t rv, answer, seen, id, done;
};

/* Busy work, so that each hart runs a while before and between its steps. */
static inline void spin(unsigned n)
{
    for (volatile unsigned i = 0; i < n; i++)
        ;
}

#endif /* MIXED_H */

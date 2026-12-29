/*
 * spi_dev.h - A controller and a memory for the SPI bus (uam/spi.h), and a bus with both and
 * a slot at one of its positions (spi_dev.c). ember's tests only: rv32-test -o spi=1,
 * tests/unit/test_spi.c, tests/bench/regbench.c.
 *
 * "test,spi-ctl": sends and takes one word at a time. Registers (32-bit):
 *   0x00 DATA    write: the word to send; it and what came back are exchanged TIME ticks of
 *                the machine's clock after the write (TIME 0: inside it). Ignored while a
 *                word is under way. Reads as what the last word brought back
 *   0x04 CTRL    bits 0-5: the bits of a word, bits 8-9: the mode, bit 16: interrupts; 8
 *                bits, mode 0 after a reset
 *   0x08 SELECT  bits 0-3 drive the outputs "select0" to "select3", at once; 0 after a reset
 *   0x0C STATUS  bit 0 BUSY: a word is under way; bit 1 DONE: one ended, writing 1 clears it
 *   0x10 TIME    ticks a word takes; 100 after a reset
 * Line ends: outputs "irq" (DONE while interrupts are on), "select0" to "select3". Port ends:
 * "bus" needs a uam_port_spi_bus, optional: with none a word brings back ones.
 *
 * "test,spi-mem": 256 bytes behind a command set of its own. From its select going up it
 * takes a command byte, an address byte, then data: after TEST_SPI_READ it sends the bytes
 * from the address on, after TEST_SPI_WRITE it stores each byte it is sent and sends the one
 * that stood there; the address wraps. A word is taken as bytes, the highest first. After
 * another command, a word that is no whole number of bytes, or one in mode 1 or 2, it takes
 * nothing until its select changes. It sends ones where it has nothing to send. The contents,
 * at first byte i = seed + 7 * i, survive a reset and time out of a slot; what it was in the
 * middle of does not. Port end: "spi" offers a uam_port_spi_target.
 */
#ifndef UAM_TEST_SPI_DEV_H
#define UAM_TEST_SPI_DEV_H

#include "uam/machine.h"
#include "uam/slot.h"
#include "uam/spi.h"

#define TEST_SPICTL_SIZE    0x100u
#define TEST_SPICTL_SELECTS 4u
#define TEST_SPIMEM_BYTES   256u

enum {
    TEST_SPICTL_DATA = 0x00, TEST_SPICTL_CTRL = 0x04, TEST_SPICTL_SELECT = 0x08,
    TEST_SPICTL_STATUS = 0x0C, TEST_SPICTL_TIME = 0x10,
};
enum { TEST_SPI_BUSY = 1u << 0, TEST_SPI_DONE = 1u << 1 };
#define TEST_SPI_CTRL(bits, mode, irq) \
    ((uint32_t)(bits) | (uint32_t)(mode) << 8 | (uint32_t)(irq) << 16)
enum { TEST_SPI_READ = 0x90, TEST_SPI_WRITE = 0xA0 };

/* Neither mapped, joined nor wired: the caller's to do. NULL, logged. */
uam_device *test_spictl_create(uam_machine *m, const char *name);
uam_device *test_spimem_create(uam_machine *m, const char *name, uint8_t seed);
/* The memory's bytes, TEST_SPIMEM_BYTES of them. */
uint8_t    *test_spimem_bytes(uam_device *mem);
/* The controller talks to mem itself, by calls the compiler sees, and to no bus: what the
 * bus costs is measured against it (regbench). Its select0 is mem's. */
void        test_spictl_builtin(uam_device *ctl, uam_device *mem);

/* A bus "spi0" of four positions and its controller "spictl" (joined, not mapped), whose
 * outputs select0, select1 and select3 drive the bus's of those names: at t0 a memory "smem0",
 * at t1 a slot "spislot" with the memories "smem1" (in at power-on) and "smem2", at t2 a memory
 * "smem3" with the contents of smem0 but for bit 7, which it has clear: with both selected a
 * read is the AND. Position 3 is open. select2 is left for the caller to wire, from a pin of
 * another device. The slot, or NULL, logged. */
uam_slot   *test_spi_add(uam_machine *m);

#endif /* UAM_TEST_SPI_DEV_H */

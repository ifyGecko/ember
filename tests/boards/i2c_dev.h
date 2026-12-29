/*
 * i2c_dev.h - A controller and a memory for the I2C bus (uam/i2c.h), and a bus with both and
 * a slot at one of its positions (i2c_dev.c). ember's tests only: rv32-test -o i2c=1,
 * tests/unit/test_i2c.c, tests/bench/regbench.c.
 *
 * "test,i2c-ctl": runs one command at a time on the bus. Registers (32-bit):
 *   0x00 ADDR    bits 0-6: the address, bit 7: the direction (1: read), of the next START
 *   0x04 DATA    the byte the next WRITE sends; reads as what the last READ brought
 *   0x08 CMD     write: the steps of a command, made in this order TIME ticks of the
 *                machine's clock after the write (TIME 0: inside it): bit 0 START, bit 1
 *                WRITE, bit 2 READ, bit 3 STOP; bit 4 LAST: the READ is not acknowledged.
 *                A WRITE after a START that was not acknowledged is made all the same.
 *                Ignored while a command runs. Reads as the command last taken
 *   0x0C STATUS  bit 0 BUSY: a command runs; bit 1 DONE: one ended, writing 1 clears it;
 *                bit 2 NACK: its last START or WRITE was not acknowledged
 *   0x10 CTRL    bit 0: interrupts
 *   0x14 TIME    ticks a command takes; 100 after a reset
 * Line ends: output "irq" (DONE while interrupts are on). Port ends: "bus" needs a
 * uam_port_i2c_bus, optional: with none nothing is acknowledged and a READ brings 0xFF.
 *
 * "test,i2c-mem": 256 bytes behind an address of 7 bits. The first byte written after a
 * start for writing sets the pointer, each further one is stored where it stands and moves
 * it on (0xFF to 0x00). A read sends the byte at the pointer and moves it on; after one that
 * was not acknowledged it sends 0xFF until the next start. The last 16 bytes are read-only:
 * writing one is not acknowledged and changes and moves nothing. The contents, at first
 * byte i = seed + 7 * i, survive a reset and time out of a slot; the pointer does not. Port
 * end: "i2c" offers a uam_port_i2c_target.
 */
#ifndef UAM_TEST_I2C_DEV_H
#define UAM_TEST_I2C_DEV_H

#include "uam/i2c.h"
#include "uam/machine.h"
#include "uam/slot.h"

#define TEST_I2CCTL_SIZE  0x100u
#define TEST_I2CMEM_BYTES 256u
#define TEST_I2CMEM_RO    0xF0u     /* read-only from here on */

enum {
    TEST_I2CCTL_ADDR = 0x00, TEST_I2CCTL_DATA = 0x04, TEST_I2CCTL_CMD = 0x08,
    TEST_I2CCTL_STATUS = 0x0C, TEST_I2CCTL_CTRL = 0x10, TEST_I2CCTL_TIME = 0x14,
};
enum {
    TEST_I2C_START = 1u << 0, TEST_I2C_WRITE = 1u << 1, TEST_I2C_READ = 1u << 2,
    TEST_I2C_STOP = 1u << 3, TEST_I2C_LAST = 1u << 4,
};
enum { TEST_I2C_BUSY = 1u << 0, TEST_I2C_DONE = 1u << 1, TEST_I2C_NACK = 1u << 2 };

/* Neither mapped nor joined: the caller's to do. NULL, logged. */
uam_device *test_i2cctl_create(uam_machine *m, const char *name);
uam_device *test_i2cmem_create(uam_machine *m, const char *name, uint8_t addr, uint8_t seed);
/* The memory's bytes, TEST_I2CMEM_BYTES of them. */
uint8_t    *test_i2cmem_bytes(uam_device *mem);
/* The controller talks to mem itself, by calls the compiler sees, and to no bus: what the
 * bus costs is measured against it (regbench). */
void        test_i2cctl_builtin(uam_device *ctl, uam_device *mem);

/* A bus "i2c0" of four positions and its controller "i2cctl" (joined, not mapped): at t0 a
 * memory "mem0" at address 0x50, at t1 a slot "i2cslot" with the memories "mem1" (in at
 * power-on) and "mem2", both at 0x51, at t2 a second memory at 0x50, "mem3", with the
 * contents of mem0 but for bit 7, which it has clear: a read of 0x50 is the AND. t3 is
 * open. The slot, or NULL, logged. */
uam_slot   *test_i2c_add(uam_machine *m);

#endif /* UAM_TEST_I2C_DEV_H */

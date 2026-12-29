/*
 * soc_i2c.h - <SoC> I2C controller, one command a byte.
 */
#ifndef SOC_I2C_H
#define SOC_I2C_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"

#define SOC_I2C_SIZE 0x10u

/* The controller, created in m; a command takes `byte_ticks` ticks of its clock (at least 1).
 * NULL with the reason logged. Port end (uam/i2c.h): the need "bus", which the board joins to
 * a bus's offer "bus". Line end (uam/wire.h): output "irq". Registers (32 bits):
 *   0x0 CMD     a write starts a command: 1 START (DATA: address << 1 | read), 2 STOP,
 *               4 READ (into DATA; with 8, the last: not acknowledged), 16 WRITE (DATA)
 *   0x4 DATA
 *   0x8 STATUS  1 BUSY, 2 DONE (write 1 to clear), 4 NAK (nobody acknowledged)
 *   0xc CTRL    1 IRQ_EN: irq is high while DONE is set */
uam_device *soc_i2c_create(uam_machine *m, const char *name, uint64_t byte_ticks);

#endif

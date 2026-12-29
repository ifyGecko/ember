/*
 * i2c_mem.h - a small memory on an I2C bus (a configuration EEPROM, a module's identity).
 */
#ifndef I2C_MEM_H
#define I2C_MEM_H

#include <stddef.h>
#include <stdint.h>

#include "uam/device.h"
#include "uam/machine.h"

#define I2C_MEM_SIZE 256u

/* The memory, created in m, answering the 7-bit address `addr`; it holds the first `len`
 * bytes of `data` (copied), the rest 0xFF. NULL with the reason logged. Port end
 * (uam/i2c.h): the offer "i2c", which the board joins to a position of the bus, or puts
 * behind a slot's end. */
uam_device *i2c_mem_create(uam_machine *m, const char *name, uint8_t addr, const void *data,
                           size_t len);

#endif

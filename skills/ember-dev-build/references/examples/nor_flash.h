/*
 * nor_flash.h - parallel NOR flash (AMD/JEDEC command set subset) as a ROMD region:
 * reads and instruction fetches come straight from the backing store (XIP works); command
 * writes go to this device.
 */
#ifndef NOR_FLASH_H
#define NOR_FLASH_H

#include "uam/access.h"
#include "uam/space.h"
#include "uam/device.h"
#include "uam/machine.h"

/* The flash, created in m and mapped on `space` at [base, base+size): a ROMD region named
 * as the device (uam_space_map_romd), erased (0xFF), which the device takes at sealing.
 * sector: erase block size. id: manufacturer << 16 | device id, as the driver compares it.
 * NULL with the reason logged. */
uam_device *nor_flash_create(uam_machine *m, const char *name, uam_space *space, uint64_t base,
                             uint64_t size, uint64_t sector, uint32_t id);
/* Where the board's address decode repeats the chip: an alias of the flash's region at
 * `base`, named "<name>.mirror", made at sealing once the region is there. */
void        nor_flash_set_mirror(uam_device *dev, uint64_t base);

#endif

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

/* The flash, created in m. sector: erase block size. id: manufacturer << 16 | device id,
 * as the driver compares it. NULL with the reason logged. */
uam_device *nor_flash_create(uam_machine *m, const char *name, uam_space *space, uint64_t sector,
                             uint32_t id);
/* The board maps the ROMD region (uam_space_map_romd(..., &region)) and hands it back. */
void        nor_flash_set_region(uam_device *dev, uam_region *region);

#endif

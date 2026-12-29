/*
 * soc_disk.h - <SoC> disk controller with one drive, whose medium can be changed.
 */
#ifndef SOC_DISK_H
#define SOC_DISK_H

#include "uam/access.h"
#include "uam/blockdev.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/space.h"

#define SOC_DISK_SIZE   0x20u
#define SOC_DISK_SECTOR 512u

/* The controller, created in m, moving sectors to and from `space`; a sector takes
 * `sector_ticks` ticks of its clock (0: none). Its drive is "a": NAME.a to --medium and the
 * monitor. NULL with the reason logged. Line end (uam/wire.h): output "irq". Registers (32
 * bits):
 *   0x00 LBA      the sector
 *   0x04 ADDR     where in memory, a physical address
 *   0x08 CMD      a write starts one: 1 read, 2 write (ignored while BUSY)
 *   0x0c STATUS   1 BUSY; 2 DONE, 4 ERROR, 8 CHANGED (write 1 to clear)
 *   0x10 SECTORS  of the medium that is in; 0: the drive is empty
 *   0x14 CTRL     1 IRQ_EN: irq is high while DONE or CHANGED is set */
uam_device *soc_disk_create(uam_machine *m, const char *name, uam_space *space,
                            uint64_t sector_ticks);
/* Before sealing: a store the drive may hold; `initial`: it is in at power-on (one at most). */
uam_status soc_disk_add_medium(uam_device *dev, uam_blockdev *bd, bool initial);

#endif

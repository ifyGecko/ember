/*
 * soc_spi.h - <SoC> SPI controller, a byte at a time, four chip selects.
 */
#ifndef SOC_SPI_H
#define SOC_SPI_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"

#define SOC_SPI_SIZE    0x10u
#define SOC_SPI_SELECTS 4u

/* The controller, created in m; a byte takes `byte_ticks` ticks of its clock (at least 1).
 * NULL with the reason logged. Port end (uam/spi.h): the need "bus", which the board joins to
 * a bus's offer "bus". Line ends (uam/wire.h): the outputs "cs0" .. "cs3" (1: selected),
 * which the board wires to the bus's "select0" ..; the output "irq". Registers (32 bits):
 *   0x0 DATA    a write sends a byte (mode 0); a read gives the one that came in
 *   0x4 SELECT  a bit for each chip select
 *   0x8 STATUS  1 BUSY, 2 DONE (write 1 to clear)
 *   0xc CTRL    1 IRQ_EN: irq is high while DONE is set */
uam_device *soc_spi_create(uam_machine *m, const char *name, uint64_t byte_ticks);

#endif

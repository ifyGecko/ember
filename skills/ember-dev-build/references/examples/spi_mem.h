/*
 * spi_mem.h - a small memory on an SPI bus, read and written by commands.
 */
#ifndef SPI_MEM_H
#define SPI_MEM_H

#include <stddef.h>
#include <stdint.h>

#include "uam/device.h"
#include "uam/machine.h"

#define SPI_MEM_SIZE 0x1000u

/* The memory, created in m; it holds the first `len` bytes of `data` (copied), the rest 0xFF.
 * Commands, a byte each after the select goes up: 0x03 read, 0x02 write; then two address
 * bytes, the high one first; then data as long as it is selected. NULL with the reason
 * logged. Port end (uam/spi.h): the offer "spi", which the board joins to a position of the
 * bus, or puts behind a slot's end. */
uam_device *spi_mem_create(uam_machine *m, const char *name, const void *data, size_t len);

#endif

/*
 * soc_dma.h - <SoC> block-copy DMA engine that holds the bus while it copies, behind a
 * slow peripheral bus (wait states). The worked example of bus-timing.md.
 */
#ifndef SOC_DMA_H
#define SOC_DMA_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/space.h"

#define SOC_DMA_SIZE 0x10u
#define SOC_DMA_MAX  16u    /* the most bytes one transfer copies */

/* The board's hook that takes the bus from the processor: `cycles` of the hart's clock from
 * root tick `when` on (the board calls uam_hart_steal, hart.h, which a device file may not
 * include). */
typedef void (*soc_dma_steal_fn)(void *ctx, uint64_t when, uint64_t cycles);

/* The engine, created in m, copying within `space`; every register access costs
 * `wait_states` cycles of the hart that makes it. It counts on its machine's root clock (do
 * not join it to another: uam_device_now is then in root ticks, which `steal` takes). NULL
 * with the reason logged. Registers (bytes): 0 SRC low, 1 SRC high, 2 DST low, 3 DST high,
 * 4 LEN (1 to SOC_DMA_MAX), 5 CTRL (a write of bit 0 starts), 6 STATUS (bit 0: busy). */
uam_device *soc_dma_create(uam_machine *m, const char *name, uam_space *space,
                           unsigned wait_states, soc_dma_steal_fn steal, void *steal_ctx);

#endif

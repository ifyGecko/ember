/*
 * soc_dma.c - <SoC> block-copy DMA engine @ phys 0x........ (bus-timing.md). The driver
 * writes SRC, DST and LEN, then CTRL; the engine copies LEN bytes and holds the bus for
 * two cycles a byte (a read and a write), from the cycle after the CTRL write. The
 * processor is halted meanwhile, so it reads STATUS busy only if something else (another
 * bus master, a debugger) looks while the copy runs. Its registers sit on a slow
 * peripheral bus: every access costs the processor `wait_states` cycles more.
 *
 * What it shows (on a hart on a cycle clock; with bus timing at the cycle of the access
 * inside its instruction, REDESIGN 23.4, docs/clock.md "Bus timing"):
 *   - a wait state: uam_device_stall in the access ops;
 *   - a steal: the cycles the engine holds the bus, through a hook the board gives (a
 *     device file includes no hart.h; the board's hook calls uam_hart_steal);
 *   - the declaration the time limit needs: uam_device_max_stall, the most one access
 *     adds to the hart (its wait states and the steal it can arm).
 * The copy itself is made at once, at the CTRL write: nothing else can reach the bus
 * while the engine holds it, so nothing sees the difference.
 */
#include <stddef.h>
#include <stdlib.h>

#include "uam/regs.h"
#include "uam/state.h"

#include "soc_dma.h"

typedef struct soc_dma {
    uam_reg_device   rd;            /* FIRST member: a register-table device is a device */
    uam_space       *space;
    soc_dma_steal_fn steal;
    void            *steal_ctx;
    unsigned         wait_states;
    uint8_t          src_lo, src_hi, dst_lo, dst_hi, len;   /* the registers' values */
    uint64_t         busy_until;    /* the root tick the transfer ends at */
} soc_dma;

static soc_dma *to_dma(uam_device *d) { return UAM_CONTAINER_OF(d, soc_dma, rd.dev); }
static soc_dma *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_dma, rd); }

/* CTRL: bit 0 starts a transfer (ignored while one runs, or with LEN 0). */
static uam_status ctrl_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    soc_dma *d = of_rd(rd);
    const uint64_t now = uam_device_now(&rd->dev);   /* the time of this write */
    if (!(val & 1) || now < d->busy_until || !d->len)
        return UAM_OK;
    const unsigned n = d->len < SOC_DMA_MAX ? d->len : SOC_DMA_MAX;
    uint8_t buf[SOC_DMA_MAX];
    const uint64_t src = (uint64_t)d->src_hi << 8 | d->src_lo, dst = (uint64_t)d->dst_hi << 8 | d->dst_lo;
    if (uam_space_dma_read(d->space, &rd->dev, src, buf, n) != UAM_OK
        || uam_space_dma_write(d->space, &rd->dev, dst, buf, n) != UAM_OK)
        uam_log(UAM_LOG_WARN, "soc-dma", "%s: transfer 0x%llx -> 0x%llx (%u bytes) reaches "
                "no memory", rd->dev.brick.name, (unsigned long long)src,
                (unsigned long long)dst, n);
    /* the bus is the engine's from the next cycle, two cycles a byte */
    d->busy_until = now + 1 + 2 * (uint64_t)n;
    if (d->steal)
        d->steal(d->steal_ctx, now + 1, 2 * (uint64_t)n);
    return UAM_OK;
}

/* STATUS: busy while the transfer's cycles run. PURE: a debugger may read it. */
static uam_status status_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = uam_device_now(&rd->dev) < of_rd(rd)->busy_until;
    return UAM_OK;
}

static const uam_reg dma_regs[] = {
    { .name = "SRC_LO", .off = 0, .width = 1, UAM_REG_AT(soc_dma, src_lo), .wmask = 0xFF },
    { .name = "SRC_HI", .off = 1, .width = 1, UAM_REG_AT(soc_dma, src_hi), .wmask = 0xFF },
    { .name = "DST_LO", .off = 2, .width = 1, UAM_REG_AT(soc_dma, dst_lo), .wmask = 0xFF },
    { .name = "DST_HI", .off = 3, .width = 1, UAM_REG_AT(soc_dma, dst_hi), .wmask = 0xFF },
    { .name = "LEN", .off = 4, .width = 1, UAM_REG_AT(soc_dma, len), .wmask = 0xFF },
    { .name = "CTRL", .off = 5, .width = 1, .write = ctrl_write },
    { .name = "STATUS", .off = 6, .width = 1, .flags = UAM_REG_PURE, .read = status_read },
};

static void dma_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    of_rd(rd)->busy_until = 0;
}

static const uam_reg_table dma_table = {
    .name = "soc-dma", .regs = dma_regs, .nregs = 7, .reset = dma_reset_hook,
};

/* The wait states: every access the processor makes costs it that much more, at the
 * access's time. A debugger's access and another device's DMA take none (the core ignores
 * the stall there), and peek is not an access of the bus. */
static uam_status dma_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    uam_status st = uam_regs_read(dev, off, size, val);
    uam_device_stall(dev, to_dma(dev)->wait_states);
    return st;
}

static uam_status dma_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    uam_status st = uam_regs_write(dev, off, size, val);
    uam_device_stall(dev, to_dma(dev)->wait_states);
    return st;
}

/* Snapshots: the registers and the end of a transfer. The cycles still to be stolen are
 * the hart's state (its "bus/HART" record), not the device's. */
static void dma_save(uam_brick *brick, uam_state_writer *w)
{
    soc_dma *d = to_dma(uam_device_of(brick));
    uam_state_put_u8(w, d->src_lo);
    uam_state_put_u8(w, d->src_hi);
    uam_state_put_u8(w, d->dst_lo);
    uam_state_put_u8(w, d->dst_hi);
    uam_state_put_u8(w, d->len);
    uam_state_put_u64(w, d->busy_until);
}

static void dma_restore(uam_brick *brick, uam_state_reader *r)
{
    soc_dma *d = to_dma(uam_device_of(brick));
    d->src_lo = uam_state_get_u8(r);
    d->src_hi = uam_state_get_u8(r);
    d->dst_lo = uam_state_get_u8(r);
    d->dst_hi = uam_state_get_u8(r);
    d->len = uam_state_get_u8(r);
    d->busy_until = uam_state_get_u64(r);
}

static const uam_device_ops soc_dma_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "soc-dma", .reset = uam_regs_reset,
               .save = dma_save, .restore = dma_restore, .describe = uam_regs_describe },
    .endian = UAM_ACC_LE, .impl_min = 1, .impl_max = 1,
    .read = dma_read, .write = dma_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *soc_dma_create(uam_machine *m, const char *name, uam_space *space,
                           unsigned wait_states, soc_dma_steal_fn steal, void *steal_ctx)
{
    soc_dma *d = uam_reg_device_new(m, name, sizeof(*d), &soc_dma_ops, &dma_table);
    if (!d)
        return NULL;
    d->space = space;
    d->wait_states = wait_states;
    d->steal = steal;
    d->steal_ctx = steal_ctx;
    /* The most one access adds to the hart that makes it: its wait states and, for a CTRL
     * write, the longest transfer's steal. The time limit's rule adds the machine's sum for
     * every access of an instruction, so declare no more than is true. */
    if (uam_device_max_stall(&d->rd.dev, wait_states + 2 * (uint64_t)SOC_DMA_MAX) != UAM_OK) {
        uam_log(UAM_LOG_ERROR, name, "cannot declare its stalls");
        return NULL;
    }
    return &d->rd.dev;
}

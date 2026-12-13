/*
 * soc_intc.c - <SoC> "misc" interrupt controller @ phys 0x........: 32 level inputs,
 * STATUS (latched, W1C) and MASK, one output to a CPU line. Demux: miscIntDemux
 * 0x........ reads STATUS & MASK and returns base_vector + bit.
 */
#include <stddef.h>
#include <stdlib.h>

#include "uam/regs.h"

#include "soc_intc.h"

typedef struct soc_intc {
    uam_reg_device rd;  /* FIRST member: a register-table device is a device */
    uam_signal out;
    uint32_t   level;   /* current input levels */
    uint32_t   latched; /* edges seen since the last ack */
    uint32_t   mask;
} soc_intc;

static soc_intc *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_intc, rd); }

static void update(soc_intc *c)
{
    uam_signal_set(&c->out, ((c->level | c->latched) & c->mask) != 0);
}

static void intc_input(void *ctx, unsigned n, int level)
{
    soc_intc *c = ctx;
    uint32_t bit = UINT32_C(1) << (n & 31);
    if (level) {
        c->level |= bit;
        c->latched |= bit;
    } else {
        c->level &= ~bit;
    }
    update(c);
}

/* STATUS reads raw levels and latched edges together (PURE: no side effect). */
static uam_status status_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = of_rd(rd)->level | of_rd(rd)->latched;
    return UAM_OK;
}

/* After any write (the library already cleared or stored the bits): the output follows. */
static uam_status line_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update(of_rd(rd));
    return UAM_OK;
}

enum { REG_STATUS, REG_MASK };

static const uam_reg intc_regs[] = {
    /* stored in `latched`; a written 1 clears it (w1c); a level that is still high shows
     * up again through the read */
    [REG_STATUS] = { .name = "STATUS", .off = 0x0, .width = 4, UAM_REG_AT(soc_intc, latched),
                     .w1c = 0xFFFFFFFFu, .flags = UAM_REG_PURE, .read = status_read,
                     .write = line_write },
    [REG_MASK] = { .name = "MASK", .off = 0x4, .width = 4, UAM_REG_AT(soc_intc, mask),
                   .wmask = 0xFFFFFFFFu, .write = line_write },
};

/* Reset: the table zeroes STATUS's store and MASK, then this runs. Inputs keep their level
 * across a reset (their owners reset them), so the latch starts from it. */
static void intc_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    soc_intc *c = of_rd(rd);
    c->latched = c->level;
    update(c);
}

/* Snapshots, generated: `level` first (a hidden field, not a register: the input lines'
 * owners restore their own outputs without calling this sink again, so our view must
 * come back here), then the two registers, then the output line. */
static const uam_save_item intc_save[] = {
    { UAM_SAVE_AT(UAM_SAVE_U32, soc_intc, level) },
    { .kind = UAM_SAVE_REG, .reg = REG_STATUS },
    { .kind = UAM_SAVE_REG, .reg = REG_MASK },
    { UAM_SAVE_AT(UAM_SAVE_SIGNAL, soc_intc, out) },
};

static const uam_reg_table intc_table = {
    .name = "soc-intc", .regs = intc_regs, .nregs = 2, .reset = intc_reset_hook,
    .save = intc_save, .nsave = 4,
};

static const uam_device_ops soc_intc_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "soc-intc", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore,
               .describe = uam_regs_describe },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *soc_intc_create(uam_machine *m, const char *name)
{
    soc_intc *c = uam_reg_device_new(m, name, sizeof(*c), &soc_intc_ops, &intc_table);
    if (!c)
        return NULL;
    uam_signal_init(&c->out);
    uam_line_out(&c->rd.dev.brick, "out", &c->out);
    uam_line_ins(&c->rd.dev.brick, "in", intc_input, c, 0, 32);
    return &c->rd.dev;
}

/*
 * avr32_intc.c - AVR32 interrupt controller (uam/dev/avr32_intc.h).
 *
 * Requests are levels: a group's IRR follows its inputs, and the device that
 * raised a request clears it. There is no acknowledge; ICRn says which group the
 * processor is taking at level n (0 when none requests that level).
 *
 * The registers are a table (uam/regs.h) built for each controller's groups: reset, peek,
 * the register listing and the names tools show come from it. Every access is served by
 * the device's own ops in front of it (ICRn on the interrupt path, IPR and IRR).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/access.h"
#include "uam/dev/avr32_intc.h"
#include "uam/port.h"
#include "uam/regs.h"

#define OFF_IPR 0x000u
#define OFF_IRR 0x100u
#define OFF_ICR 0x200u

typedef struct avr32_intc {
    uam_reg_device rd;   /* first: a table device is a device */
    unsigned   n_groups;
    uam_reg_table *table;   /* this controller's (its arrays have n_groups); destroy frees it */
    uint32_t   ipr[UAM_AVR32_INTC_MAX_GROUPS];
    uint32_t   irr[UAM_AVR32_INTC_MAX_GROUPS];
    uam_signal out[4];
} avr32_intc;

static avr32_intc *to_intc(void *d) { return UAM_CONTAINER_OF((uam_device *)d, avr32_intc, rd.dev); }

/* The group taken at `level`: the lowest-numbered requesting group, or -1. */
static int group_at(const avr32_intc *c, unsigned level)
{
    for (unsigned g = 0; g < c->n_groups; g++)
        if (c->irr[g] && (c->ipr[g] >> 30) == level)
            return (int)g;
    return -1;
}

static void update(avr32_intc *c)
{
    for (unsigned l = 0; l < 4; l++)
        uam_signal_set(&c->out[l], group_at(c, l) >= 0);
}

void uam_avr32_intc_input(void *intc, unsigned line, int level)
{
    avr32_intc *c = to_intc(intc);
    unsigned g = line / 32;
    if (g >= c->n_groups)
        return;
    if (level)
        c->irr[g] |= 1u << (line % 32);
    else
        c->irr[g] &= ~(1u << (line % 32));
    update(c);
}

/* The autovector (port "autovector") for level 0..3. */
static uint32_t autovector(void *ctx, unsigned level)
{
    avr32_intc *c = ctx;
    int g = level < 4 ? group_at(c, level) : -1;
    return g < 0 ? 0 : c->ipr[g] & 0x3FFFu;
}

static const uam_port_irq_ack_ops autovector_ops = { .ack = autovector };

static uam_status intc_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    avr32_intc *c = to_intc(d);
    (void)size;
    *val = 0;
    if (off < OFF_IRR) {
        if (off / 4 < c->n_groups)
            *val = c->ipr[off / 4];
    } else if (off < OFF_ICR) {
        if ((off - OFF_IRR) / 4 < c->n_groups)
            *val = c->irr[(off - OFF_IRR) / 4];
    } else if (off < OFF_ICR + 16) {
        int g = group_at(c, 3 - (unsigned)((off - OFF_ICR) / 4));
        *val = g < 0 ? 0 : (uint32_t)g;
    }
    return UAM_OK;
}

static uam_status intc_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    avr32_intc *c = to_intc(d);
    (void)size;
    if (off < OFF_IRR && off / 4 < c->n_groups) {
        c->ipr[off / 4] = (uint32_t)v & 0xC0003FFFu;
        update(c);
    }
    return UAM_OK;   /* IRR and ICR are read-only */
}

/* ---- the table ----------------------------------------------------------- */

static avr32_intc *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, avr32_intc, rd); }

/* ICRn: the group taken at level n (ICR3 first in the map). */
static uam_status icr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)i;
    int g = group_at(of_rd(rd), 3 - (r->off - OFF_ICR) / 4);
    *val = g < 0 ? 0 : (uint32_t)g;
    return UAM_OK;
}

static const uam_field ipr_fields[] = { { "AUTOVECTOR", 0, 14 }, { "INTLEVEL", 30, 2 } };

#define ICR(nm, n) \
    { .name = (nm), .off = OFF_ICR + 4 * (3 - (n)), .width = 4, \
      .flags = UAM_REG_RD | UAM_REG_PURE, .read = icr_read }

/* The arrays' count is the controller's groups (table_new). Reset: IPR 0; the requests are
 * the inputs' levels and stay; the outputs follow in intc_reset_hook. */
static const uam_reg intc_regs[] = {
    { .name = "IPR", .off = OFF_IPR, .width = 4, .stride = 4, UAM_REG_ARRAY_AT(avr32_intc, ipr),
      .wmask = 0xC0003FFFu, .fields = ipr_fields, .nfields = 2 },
    { .name = "IRR", .off = OFF_IRR, .width = 4, .stride = 4, UAM_REG_ARRAY_AT(avr32_intc, irr),
      .flags = UAM_REG_RD | UAM_REG_KEEP },
    ICR("ICR3", 3), ICR("ICR2", 2), ICR("ICR1", 1), ICR("ICR0", 0),
};
#undef ICR

#define NREGS (sizeof(intc_regs) / sizeof(intc_regs[0]))

static void intc_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    update(of_rd(rd));
}

/* The table of a controller of n_groups groups (a byte lane of the big-endian bus is a
 * whole register, as the device serves it). NULL: no memory. */
static uam_reg_table *table_new(unsigned n_groups)
{
    uam_reg_table *t = calloc(1, sizeof(*t) + sizeof(intc_regs));
    if (!t)
        return NULL;
    uam_reg *r = (uam_reg *)(t + 1);
    memcpy(r, intc_regs, sizeof(intc_regs));
    r[0].count = r[1].count = (uint16_t)n_groups;
    t->name = "avr32-intc";
    t->regs = r;
    t->nregs = (uint16_t)NREGS;
    t->flags = UAM_REGS_WHOLE;
    t->reset = intc_reset_hook;
    return t;
}

/* ---- device -------------------------------------------------------------- */

static void intc_destroy(uam_brick *brick)
{
    free(to_intc(uam_device_of(brick))->table);
}

static void intc_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    avr32_intc *c = to_intc(d);
    uam_state_put_u32(w, c->n_groups);
    for (unsigned g = 0; g < c->n_groups; g++) {
        uam_state_put_u32(w, c->ipr[g]);
        uam_state_put_u32(w, c->irr[g]);
    }
    for (unsigned l = 0; l < 4; l++)
        uam_state_put_signal(w, &c->out[l]);
}

static void intc_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    avr32_intc *c = to_intc(d);
    uam_state_expect_u32(r, c->n_groups, "AVR32 INTC group count");
    if (!uam_state_ok(r))
        return;
    for (unsigned g = 0; g < c->n_groups; g++) {
        c->ipr[g] = uam_state_get_u32(r);
        c->irr[g] = uam_state_get_u32(r);
    }
    for (unsigned l = 0; l < 4; l++)
        uam_state_get_signal(r, &c->out[l]);
}

static const uam_device_ops intc_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "avr32,intc", .reset = uam_regs_reset,
               .save = intc_save, .restore = intc_restore, .destroy = intc_destroy,
               .describe = uam_regs_describe },
    .endian = UAM_ACC_BE,   /* the registers of a big-endian processor's peripheral bus */
    .read = intc_read,
    .write = intc_write,
    .peek = uam_regs_peek,
    .regs = uam_regs_view,
};

uam_device *uam_avr32_intc_create(uam_machine *m, const char *name, unsigned n_groups)
{
    if (n_groups == 0 || n_groups > UAM_AVR32_INTC_MAX_GROUPS) {
        uam_log(UAM_LOG_ERROR, "avr32-intc", "%s: %u groups (1..%u)", name ? name : "", n_groups,
                UAM_AVR32_INTC_MAX_GROUPS);
        return NULL;
    }
    uam_reg_table *t = table_new(n_groups);
    avr32_intc *c = t ? uam_reg_device_new(m, name, sizeof(*c), &intc_ops, t) : NULL;
    if (!c) {
        free(t);
        return NULL;
    }
    c->table = t;
    c->n_groups = n_groups;
    for (unsigned l = 0; l < 4; l++)
        uam_signal_init(&c->out[l]);
    uam_line_outs(&c->rd.dev.brick, "int", c->out, 4);
    uam_line_ins(&c->rd.dev.brick, "in", uam_avr32_intc_input, &c->rd.dev, 0, 32 * n_groups);
    uam_port_offer_irq_ack(&c->rd.dev.brick, "autovector", &autovector_ops, c);
    return &c->rd.dev;
}

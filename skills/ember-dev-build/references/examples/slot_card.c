/*
 * slot_card.c - a card for a slot: ID, PERIOD, COUNT, STATUS and an interrupt.
 *
 * What makes a device an occupant (uam/slot.h) is one op, `detach`, called when it is taken
 * out: nothing of the device may be armed, asked for or under way afterwards. The slot itself
 * switches its regions, lines and ports. Being put in is a reset, so power-on state needs
 * nothing new. What a real card keeps without power (a memory's bytes) stays as it is.
 */
#include <stddef.h>

#include "uam/clock.h"
#include "uam/regs.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "slot_card.h"

typedef struct slot_card {
    uam_reg_device rd;          /* FIRST member: a register-table device is a device */
    uam_clock     *clock;
    uam_timer      t;
    uam_signal     irq;
    uint32_t       id, period, count, status;
} slot_card;

static slot_card *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, slot_card, rd); }
static slot_card *of_brick(uam_brick *b)
{
    return UAM_CONTAINER_OF(uam_device_of(b), slot_card, rd.dev);
}

static void event(void *ctx)
{
    slot_card *s = ctx;
    s->count++;
    s->status = 1;
    uam_signal_set(&s->irq, 1);
    uam_clock_arm(s->clock, &s->t, uam_clock_now(s->clock) + s->period);
}

static uam_status id_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = of_rd(rd)->id;
    return UAM_OK;
}

static uam_status period_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    slot_card *s = of_rd(rd);
    if (s->period)
        uam_clock_arm(s->clock, &s->t, uam_device_now(&rd->dev) + s->period);
    else
        uam_clock_cancel(s->clock, &s->t);
    return UAM_OK;
}

static uam_status status_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    uam_signal_set(&of_rd(rd)->irq, of_rd(rd)->status != 0);
    return UAM_OK;
}

static const uam_reg card_regs[] = {
    { .name = "ID", .off = 0x0, .width = 4, .flags = UAM_REG_PURE, .read = id_read },
    { .name = "PERIOD", .off = 0x4, .width = 4, UAM_REG_AT(slot_card, period),
      .wmask = 0xFFFFFFFFu, .write = period_write },
    { .name = "COUNT", .off = 0x8, .width = 4, UAM_REG_AT(slot_card, count) },
    { .name = "STATUS", .off = 0xc, .width = 4, UAM_REG_AT(slot_card, status), .w1c = 1,
      .write = status_write },
};

/* A machine's reset while it is in, and being put in. A parked card is not reset. */
static void card_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    slot_card *s = of_rd(rd);
    uam_clock_cancel(s->clock, &s->t);
    uam_signal_set(&s->irq, 0);
}

static const uam_reg_table card_table = {
    .name = "slot-card", .regs = card_regs, .nregs = 4, .reset = card_reset_hook,
};

static void card_seal(uam_brick *b) { of_brick(b)->clock = uam_device_clock(uam_device_of(b)); }

/* Taken out. The slot has let go of its irq by now: the board sees the slot's idle level. A
 * timer left armed here is logged as an error that names the card. */
static void card_detach(uam_brick *b) { uam_clock_cancel(of_brick(b)->clock, &of_brick(b)->t); }

static void card_destroy(uam_brick *b)
{
    if (of_brick(b)->clock)
        uam_clock_cancel(of_brick(b)->clock, &of_brick(b)->t);
}

/* Saved in the slot and parked alike; which one is in is the slot's record. */
static void card_save(uam_brick *b, uam_state_writer *w)
{
    slot_card *s = of_brick(b);
    uam_state_put_u32(w, s->period);
    uam_state_put_u32(w, s->count);
    uam_state_put_u32(w, s->status);
    uam_state_put_timer(w, &s->t);
    uam_state_put_signal(w, &s->irq);
}

static void card_restore(uam_brick *b, uam_state_reader *r)
{
    slot_card *s = of_brick(b);
    s->period = uam_state_get_u32(r);
    s->count = uam_state_get_u32(r);
    s->status = uam_state_get_u32(r);
    uam_state_get_timer(r, &s->t);
    uam_state_get_signal(r, &s->irq);
}

static const uam_device_ops slot_card_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "slot-card", .seal = card_seal,
               .reset = uam_regs_reset, .save = card_save, .restore = card_restore,
               .describe = uam_regs_describe, .destroy = card_destroy, .detach = card_detach },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *slot_card_create(uam_machine *m, const char *name, uint32_t id)
{
    slot_card *s = uam_reg_device_new(m, name, sizeof(*s), &slot_card_ops, &card_table);
    if (!s)
        return NULL;
    s->id = id;
    uam_timer_init(&s->t, event, s);
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    return &s->rd.dev;
}

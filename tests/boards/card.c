/*
 * card.c - A card for a slot and the slot's control (card.h).
 */
#include <stdio.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/device.h"
#include "uam/state.h"
#include "uam/world.h"

#include "card.h"

/* ---- the card ------------------------------------------------------------------------- */

typedef struct card {
    uam_device          dev;
    uam_clock          *clock;
    uam_timer           timer;
    uam_signal          irq;
    uam_port_notify_ref tick;
    uam_space          *ram_space;
    uint64_t            ram_base, autorun;
    uint32_t            id, ctrl, period, count, status;
    uint64_t            total;
    bool                hold;
} card;

static card *card_of(uam_device *d) { return UAM_CONTAINER_OF(d, card, dev); }

static void card_irq(card *c)
{
    uam_signal_set(&c->irq, (c->ctrl & 2) && c->status);
}

static void card_tick(void *ctx)
{
    card *c = ctx;
    uam_clock_arm(c->clock, &c->timer, uam_clock_now(c->clock) + c->period);
    if (c->hold)
        return;
    c->count++;
    c->total++;
    if (c->ram_space) {
        const uint8_t b[4] = { (uint8_t)c->count, (uint8_t)(c->count >> 8),
                               (uint8_t)(c->count >> 16), (uint8_t)(c->count >> 24) };
        uam_space_dma_write(c->ram_space, &c->dev, c->ram_base + TEST_CARD_RAM_SIZE - 4, b, 4);
    }
    if (uam_port_joined(&c->tick.ref))
        uam_port_call_notify(&c->tick, c->count);
    if (c->autorun) {
        uam_signal_set(&c->irq, !c->irq.level);
        return;
    }
    c->status = 1;
    card_irq(c);
}

static void card_hold(void *ctx, unsigned input, int level)
{
    (void)input;
    ((card *)ctx)->hold = level != 0;
}

static uint64_t card_read_total(void *ctx) { return ((card *)ctx)->total; }
static const uam_port_value_ops card_total_ops = { .read = card_read_total };

static uam_status card_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const card *c = card_of(dev);
    switch (off) {
    case TEST_CARD_ID:     *val = c->id; break;
    case TEST_CARD_CTRL:   *val = c->ctrl; break;
    case TEST_CARD_PERIOD: *val = c->period; break;
    case TEST_CARD_COUNT:  *val = c->count; break;
    case TEST_CARD_STATUS: *val = c->status; break;
    case TEST_CARD_TOTAL:  *val = (uint32_t)c->total; break;
    case TEST_CARD_HOLD:   *val = c->hold; break;
    default:               *val = 0; break;
    }
    return UAM_OK;
}

static uam_status card_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    card *c = card_of(dev);
    switch (off) {
    case TEST_CARD_CTRL:
        c->ctrl = (uint32_t)val & 3;
        if (!(c->ctrl & 1))
            uam_clock_cancel(c->clock, &c->timer);
        else if (!c->timer.armed)
            uam_clock_arm(c->clock, &c->timer, uam_device_now(dev) + c->period);
        card_irq(c);
        break;
    case TEST_CARD_PERIOD:
        c->period = (uint32_t)val ? (uint32_t)val : 1;
        break;
    case TEST_CARD_STATUS:
        if (val & 1)
            c->status = 0;
        card_irq(c);
        break;
    default:
        break;
    }
    return UAM_OK;
}

static void card_seal(uam_brick *b)
{
    card *c = card_of(uam_device_of(b));
    c->clock = uam_device_clock(&c->dev);
}

static void card_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    card *c = card_of(uam_device_of(b));
    uam_clock_cancel(c->clock, &c->timer);
    c->ctrl = c->autorun ? 1 : 0;
    c->period = c->autorun ? (uint32_t)c->autorun : 1000;
    c->count = c->status = 0;
    if (c->autorun)
        uam_clock_arm(c->clock, &c->timer, uam_clock_now(c->clock) + c->period);
    uam_signal_set(&c->irq, 0);
}

static void card_detach(uam_brick *b)
{
    card *c = card_of(uam_device_of(b));
    uam_clock_cancel(c->clock, &c->timer);
    c->ctrl = 0;
}

static void card_destroy(uam_brick *b)
{
    card *c = card_of(uam_device_of(b));
    if (c->clock)
        uam_clock_cancel(c->clock, &c->timer);
}

static void card_save(uam_brick *b, uam_state_writer *w)
{
    const card *c = card_of(uam_device_of(b));
    uam_state_put_timer(w, &c->timer);
    uam_state_put_signal(w, &c->irq);
    uam_state_put_u32(w, c->ctrl);
    uam_state_put_u32(w, c->period);
    uam_state_put_u32(w, c->count);
    uam_state_put_u32(w, c->status);
    uam_state_put_u64(w, c->total);
    uam_state_put_bool(w, c->hold);
}

static void card_restore(uam_brick *b, uam_state_reader *r)
{
    card *c = card_of(uam_device_of(b));
    uam_state_get_timer(r, &c->timer);
    uam_state_get_signal(r, &c->irq);
    c->ctrl = uam_state_get_u32(r);
    c->period = uam_state_get_u32(r);
    c->count = uam_state_get_u32(r);
    c->status = uam_state_get_u32(r);
    c->total = uam_state_get_u64(r);
    c->hold = uam_state_get_bool(r);
}

static const uam_device_ops card_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,card", .seal = card_seal,
               .reset = card_reset, .save = card_save, .restore = card_restore,
               .destroy = card_destroy, .detach = card_detach },
    .read = card_read, .write = card_write,
};

uam_device *test_card_create(uam_machine *m, const char *name, uint32_t id)
{
    card *c = uam_device_new(m, name, sizeof(*c), &card_ops);
    if (!c)
        return NULL;
    c->id = id;
    c->period = 1000;
    uam_timer_init(&c->timer, card_tick, c);
    uam_line_out(&c->dev.brick, "irq", &c->irq);
    uam_line_in(&c->dev.brick, "hold", card_hold, c, 0);
    uam_port_offer_value(&c->dev.brick, "total", &card_total_ops, c);
    uam_port_need_notify(&c->dev.brick, "tick", &c->tick, 0);
    return &c->dev;
}

void test_card_memory(uam_device *dev, uam_space *sp, uint64_t base)
{
    card_of(dev)->ram_space = sp;
    card_of(dev)->ram_base = base;
}

void test_card_autorun(uam_device *dev, uint64_t period) { card_of(dev)->autorun = period; }

uint64_t test_card_total(uam_device *dev) { return card_of(dev)->total; }

/* ---- the slot's control ------------------------------------------------------------------ */

typedef struct slotctl {
    uam_device         dev;
    uam_slot          *s;
    uam_signal         hold, irq;
    uam_port_value_ref total;
    uint32_t           delay, changes, ticks;
    bool               present;
} slotctl;

static slotctl *ctl_of(uam_device *d) { return UAM_CONTAINER_OF(d, slotctl, dev); }

static void ctl_present(void *ctx, unsigned input, int level)
{
    (void)input;
    slotctl *c = ctx;
    c->present = level != 0;
    if (!uam_world_sealed(uam_machine_world(c->dev.brick.machine)))
        return;   /* sealing hands an input its level */
    c->changes++;
    uam_signal_set(&c->irq, 1);
}

static void ctl_tick(void *ctx, uint64_t arg)
{
    (void)arg;
    ((slotctl *)ctx)->ticks++;
}
static const uam_port_notify_ops ctl_tick_ops = { .notify = ctl_tick };

static uam_status ctl_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const slotctl *c = ctl_of(dev);
    *val = 0;
    switch (off) {
    case TEST_SLOTCTL_REQUEST:
        for (unsigned k = 0; k < uam_slot_noccupants(c->s); k++)
            if (uam_slot_occupant_at(c->s, k) == uam_slot_now(c->s))
                *val = k + 1;
        break;
    case TEST_SLOTCTL_DELAY:   *val = c->delay; break;
    case TEST_SLOTCTL_PRESENT: *val = c->present; break;
    case TEST_SLOTCTL_CHANGES: *val = c->changes; break;
    case TEST_SLOTCTL_TOTAL:
        *val = uam_port_joined(&c->total.ref) ? (uint32_t)uam_port_call_read(&c->total)
                                              : 0xFFFFFFFFu;
        break;
    case TEST_SLOTCTL_HOLD:    *val = (uint32_t)c->hold.level; break;
    case TEST_SLOTCTL_TICKS:   *val = c->ticks; break;
    default: break;
    }
    return UAM_OK;
}

static uam_status ctl_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    slotctl *c = ctl_of(dev);
    switch (off) {
    case TEST_SLOTCTL_REQUEST:
        if (val <= uam_slot_noccupants(c->s))
            uam_slot_request(c->s, val ? uam_slot_occupant_at(c->s, (unsigned)val - 1) : NULL,
                             uam_device_now(dev) + c->delay);
        break;
    case TEST_SLOTCTL_DELAY:   c->delay = (uint32_t)val; break;
    case TEST_SLOTCTL_CHANGES: uam_signal_set(&c->irq, 0); break;
    case TEST_SLOTCTL_HOLD:    uam_signal_set(&c->hold, val & 1); break;
    default: break;
    }
    return UAM_OK;
}

static void ctl_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    slotctl *c = ctl_of(uam_device_of(b));
    c->delay = c->changes = c->ticks = 0;
    uam_signal_set(&c->hold, 0);
    uam_signal_set(&c->irq, 0);
}

static void ctl_save(uam_brick *b, uam_state_writer *w)
{
    const slotctl *c = ctl_of(uam_device_of(b));
    uam_state_put_signal(w, &c->hold);
    uam_state_put_signal(w, &c->irq);
    uam_state_put_u32(w, c->delay);
    uam_state_put_u32(w, c->changes);
    uam_state_put_u32(w, c->ticks);
    uam_state_put_bool(w, c->present);
}

static void ctl_restore(uam_brick *b, uam_state_reader *r)
{
    slotctl *c = ctl_of(uam_device_of(b));
    uam_state_get_signal(r, &c->hold);
    uam_state_get_signal(r, &c->irq);
    c->delay = uam_state_get_u32(r);
    c->changes = uam_state_get_u32(r);
    c->ticks = uam_state_get_u32(r);
    c->present = uam_state_get_bool(r);
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,slot-control", .reset = ctl_reset,
               .save = ctl_save, .restore = ctl_restore },
    .read = ctl_read, .write = ctl_write,
};

uam_device *test_slotctl_create(uam_machine *m, const char *name, uam_slot *s)
{
    slotctl *c = uam_device_new(m, name, sizeof(*c), &ctl_ops);
    if (!c)
        return NULL;
    c->s = s;
    uam_line_in(&c->dev.brick, "present", ctl_present, c, 0);
    uam_line_out(&c->dev.brick, "hold", &c->hold);
    uam_line_out(&c->dev.brick, "irq", &c->irq);
    uam_port_need_value(&c->dev.brick, "total", &c->total, 0);
    uam_port_offer_notify(&c->dev.brick, "tick", &ctl_tick_ops, c);
    return &c->dev;
}

/* ---- a slot with two of them --------------------------------------------------------------- */

uam_slot *test_card_slot(uam_machine *m, const char *name, uam_space *sp, uint64_t base)
{
    static const char *const names[2] = { "card", "card2" };
    static const char *const rams[2] = { "card-ram", "card2-ram" };
    uam_slot *s = uam_slot_add(m, name);
    if (!s || uam_slot_line_out(s, "irq", 0) != UAM_OK || uam_slot_line_in(s, "hold", 1) != UAM_OK
        || uam_slot_port(s, "total", &uam_port_value, true) != UAM_OK
        || uam_slot_port(s, "tick", &uam_port_notify, false) != UAM_OK)
        return NULL;
    for (unsigned k = 0; k < 2; k++) {
        uam_device *c = test_card_create(m, names[k], 0xCA2D0001u + k);
        if (!c)
            return NULL;
        test_card_memory(c, sp, base + TEST_CARD_RAM_SIZE);
        if (uam_space_map_ram_ex(sp, rams[k], base + TEST_CARD_RAM_SIZE, TEST_CARD_RAM_SIZE,
                                 &(uam_map_attrs){ .disabled = true }, NULL) != UAM_OK
            || uam_slot_occupant(s, c) != UAM_OK
            || uam_slot_map(s, c, sp, base, TEST_CARD_SIZE, NULL) != UAM_OK
            || uam_slot_region(s, c, sp, rams[k]) != UAM_OK
            || uam_slot_line_to(s, "irq", c, "irq") != UAM_OK
            || uam_slot_line_to(s, "hold", c, "hold") != UAM_OK
            || uam_slot_port_to(s, "total", c, "total") != UAM_OK
            || uam_slot_port_to(s, "tick", c, "tick") != UAM_OK)
            return NULL;
    }
    return uam_slot_initial(s, uam_slot_occupant_at(s, 0)) == UAM_OK ? s : NULL;
}

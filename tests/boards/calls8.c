/* calls8.c - see calls8.h. */
#include <string.h>

#include "uam/calls.h"
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/instrument.h"
#include "uam/space.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "calls8.h"

typedef struct calls8 {
    uam_device  dev;
    uam_clock  *clock;
    uam_timer   timer;
    uam_signal  irq;
    uint32_t    sum;
    const char *reg;
    unsigned    shift;
    uint64_t    uart;
} calls8;

static void calls8_fire(void *ctx) { uam_signal_set(&((calls8 *)ctx)->irq, 1); }
static void calls8_seal(uam_brick *b)
{
    calls8 *s = UAM_CONTAINER_OF(uam_device_of(b), calls8, dev);
    s->clock = uam_device_clock(&s->dev);
}
static void calls8_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    calls8 *s = UAM_CONTAINER_OF(uam_device_of(b), calls8, dev);
    uam_clock_cancel(s->clock, &s->timer);
    uam_signal_set(&s->irq, 0);
    s->sum = 0;
}
static void calls8_destroy(uam_brick *b)
{
    calls8 *s = UAM_CONTAINER_OF(uam_device_of(b), calls8, dev);
    if (s->clock)
        uam_clock_cancel(s->clock, &s->timer);
}
/* (stateless: what it holds is saved with the instrument, calls8_save) */
static const uam_device_ops calls8_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-calls8", .flags = UAM_BRICK_STATELESS,
               .seal = calls8_seal, .reset = calls8_reset, .destroy = calls8_destroy },
};

static void calls8_save(void *ctx, uam_state_writer *w)
{
    const calls8 *s = ctx;
    uam_state_put_u32(w, s->sum);
    uam_state_put_timer(w, &s->timer);
    uam_state_put_signal(w, &s->irq);
}
static void calls8_restore(void *ctx, uam_state_reader *r)
{
    calls8 *s = ctx;
    s->sum = uam_state_get_u32(r);
    uam_state_get_timer(r, &s->timer);
    uam_state_get_signal(r, &s->irq);
}

static uam_call_verdict calls8_answer(void *ctx, uam_hart *h, uam_call *c)
{
    calls8 *s = ctx;
    uint64_t v = 0;
    uam_hart_reg_read(h, s->reg, &v);
    uint8_t a = (uint8_t)(v >> s->shift);
    switch (c->number) {
    case 0x08:
        uam_space_write(uam_machine_space(uam_hart_brick(h)->machine), s->uart, 1, UAM_ACC_LE, a);
        break;
    case 0x10: a = (uint8_t)(s->sum = s->sum * 5 + a); break;
    case 0x18: a = (uint8_t)uam_clock_now(s->clock); break;
    case 0x20: uam_clock_arm(s->clock, &s->timer, uam_clock_now(s->clock) + 20 + 3 * a); break;
    case 0x28: uam_signal_set(&s->irq, 0); break;
    default:   return UAM_CALL_DECLINED;
    }
    uam_hart_reg_write(h, s->reg, (v & ~((uint64_t)0xFF << s->shift)) | (uint64_t)a << s->shift);
    c->cycles = a % 29;
    return UAM_CALL_ANSWERED;
}

uam_status test_calls8_add(uam_machine *m, const uam_board_config *cfg, const char *board,
                           const char *reg, unsigned shift, uint64_t uart, const char *irq)
{
    const char *v = uam_board_config_option(cfg, "calls");
    if (!v || !strcmp(v, "0"))
        return UAM_OK;
    if (strcmp(v, "1")) {
        uam_log(UAM_LOG_ERROR, board, "calls=%s: 1 or 0", v);
        return UAM_ERR_INVALID;
    }
    uam_hart *h = uam_machine_hart(m, 0);
    calls8 *s = uam_device_new(m, "callsrv", sizeof(*s), &calls8_ops);
    if (!s)
        return UAM_ERR_INVALID;
    s->reg = reg;
    s->shift = shift;
    s->uart = uart;
    uam_timer_init(&s->timer, calls8_fire, s);
    uam_line_out(&s->dev.brick, "irq", &s->irq);
    uam_status st = uam_wire_named(m, "callsrv:irq", irq);
    if (st == UAM_OK && uam_hart_clock(h) != uam_machine_clock(m))
        st = uam_device_set_clock(&s->dev, uam_hart_clock(h));
    if (st != UAM_OK)
        return st;
    uam_instrument *i = uam_calls_create(m, "calls0", uam_hart_brick(h),
        &(uam_calls_config){ .fn = calls8_answer, .ctx = s, .max_cycles = 28, .save = calls8_save,
                             .restore = calls8_restore });
    return i ? uam_instrument_save_as(i, "calls0") : UAM_ERR_INVALID;
}

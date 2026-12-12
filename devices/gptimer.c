/*
 * gptimer.c - General-purpose timer (uam/dev/gptimer.h).
 */
#include <stdlib.h>

#include "uam/dev/gptimer.h"
#include "uam/port.h"
#include "uam/regs.h"

enum { CTRL_EN = 1u << 0, CTRL_PERIODIC = 1u << 1, CTRL_IE = 1u << 2, STATUS_IF = 1u << 0 };

typedef struct gptimer {
    uam_reg_device rd;     /* first: a table device is a device */
    uam_clock *clock;
    uam_timer  t;
    uam_signal irq;
    uint32_t   ctrl, status, load;
    uint64_t   deadline;   /* virtual time the period ends (while counting) */
} gptimer;

static gptimer *to_gpt(uam_device *d) { return UAM_CONTAINER_OF(d, gptimer, rd.dev); }
static gptimer *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, gptimer, rd); }

static void update_irq(gptimer *g)
{
    uam_signal_set(&g->irq, (g->status & STATUS_IF) && (g->ctrl & CTRL_IE));
}

/* Start a period now (if counting and LOAD is not 0). */
static void start(gptimer *g)
{
    uam_clock_cancel(g->clock, &g->t);
    if ((g->ctrl & CTRL_EN) && g->load) {
        g->deadline = uam_device_now(&g->rd.dev) + g->load;
        uam_clock_arm(g->clock, &g->t, g->deadline);
    }
}

static void fired(void *ctx)
{
    gptimer *g = ctx;
    g->status |= STATUS_IF;
    if (g->ctrl & CTRL_PERIODIC) {
        g->deadline += g->load;
        uam_clock_arm(g->clock, &g->t, g->deadline);
    } else {
        g->ctrl &= ~CTRL_EN;
    }
    update_irq(g);
}

/* CTRL: an EN edge starts or stops a period; IE moves the line. */
static uam_status ctrl_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)val; (void)mask;
    gptimer *g = of_rd(rd);
    if ((g->ctrl ^ (uint32_t)old) & CTRL_EN)
        start(g);
    update_irq(g);
    return UAM_OK;
}

/* STATUS: a written IF clears it and drops the line. */
static uam_status status_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update_irq(of_rd(rd));
    return UAM_OK;
}

/* LOAD: a write restarts the period. */
static uam_status load_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    start(of_rd(rd));
    return UAM_OK;
}

/* COUNT: what is left of the period, 0 when not counting. */
static uam_status count_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    const gptimer *g = of_rd(rd);
    const uint64_t now = uam_device_now(&g->rd.dev);
    *val = (g->ctrl & CTRL_EN) && g->load && g->deadline > now ? (uint32_t)(g->deadline - now) : 0;
    return UAM_OK;
}

enum { G_CTRL, G_STATUS, G_LOAD, G_COUNT };

static const uam_field ctrl_fields[] = { { "EN", 0, 1 }, { "PERIODIC", 1, 1 }, { "IE", 2, 1 } };
static const uam_field status_fields[] = { { "IF", 0, 1 } };

static const uam_reg gpt_regs[] = {
    [G_CTRL] = { .name = "CTRL", .off = 0x0, .width = 4, UAM_REG_AT(gptimer, ctrl),
                 .wmask = CTRL_EN | CTRL_PERIODIC | CTRL_IE, .write = ctrl_write,
                 .fields = ctrl_fields, .nfields = 3 },
    [G_STATUS] = { .name = "STATUS", .off = 0x4, .width = 4, UAM_REG_AT(gptimer, status),
                   .w1c = STATUS_IF, .write = status_write, .fields = status_fields,
                   .nfields = 1 },
    [G_LOAD] = { .name = "LOAD", .off = 0x8, .width = 4, UAM_REG_AT(gptimer, load),
                 .wmask = 0xFFFFFFFFu, .write = load_write },
    [G_COUNT] = { .name = "COUNT", .off = 0xC, .width = 4, .flags = UAM_REG_PURE,
                  .read = count_read },
};

/* After the registers' reset values: the period stops and the line follows. */
static void gpt_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    gptimer *g = of_rd(rd);
    uam_clock_cancel(g->clock, &g->t);
    g->deadline = 0;
    update_irq(g);
}

static const uam_reg_table gpt_table = {
    .name = "gptimer", .regs = gpt_regs, .nregs = 4, .reset = gpt_reset_hook,
};

static void gpt_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    gptimer *g = to_gpt(d);
    if (g->clock)   /* no clock: never sealed, never armed */
        uam_clock_cancel(g->clock, &g->t);
}

/* The timer counts on the device's clock: its machine's unless the board set another. */
static void gpt_seal(uam_brick *brick)
{
    to_gpt(uam_device_of(brick))->clock = uam_device_clock(uam_device_of(brick));
}

static void gpt_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    gptimer *g = to_gpt(d);
    uam_state_put_u32(w, g->ctrl);
    uam_state_put_u32(w, g->status);
    uam_state_put_u32(w, g->load);
    uam_state_put_u64(w, g->deadline);
    uam_state_put_signal(w, &g->irq);
    uam_state_put_timer(w, &g->t);
}

static void gpt_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    gptimer *g = to_gpt(d);
    g->ctrl = uam_state_get_u32(r);
    g->status = uam_state_get_u32(r);
    g->load = uam_state_get_u32(r);
    g->deadline = uam_state_get_u64(r);
    uam_state_get_signal(r, &g->irq);
    uam_state_get_timer(r, &g->t);
}

/* The acknowledge (port "irq"): IF clears. */
static void gpt_ack(void *ctx, uint64_t arg)
{
    (void)arg;
    gptimer *g = ctx;
    g->status &= ~STATUS_IF;
    update_irq(g);
}

static const uam_port_notify_ops gpt_ack_ops = { .notify = gpt_ack };

static const uam_device_ops gpt_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,gptimer", .seal = gpt_seal,
               .reset = uam_regs_reset, .save = gpt_save, .restore = gpt_restore,
               .describe = uam_regs_describe, .destroy = gpt_destroy },
    .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_gptimer_create(uam_machine *m, const char *name)
{
    gptimer *g = uam_reg_device_new(m, name, sizeof(*g), &gpt_ops, &gpt_table);
    if (!g)
        return NULL;
    uam_timer_init(&g->t, fired, g);
    uam_signal_init(&g->irq);
    uam_line_out(&g->rd.dev.brick, "irq", &g->irq);
    uam_port_offer_notify(&g->rd.dev.brick, "irq", &gpt_ack_ops, g);
    return &g->rd.dev;
}

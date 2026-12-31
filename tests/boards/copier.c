/*
 * copier.c - A device that copies memory through a translator (copier.h).
 */
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/dma_map.h"
#include "uam/state.h"

#include "copier.h"

enum { SRC, DST, LEN, DELAY, GO, STATUS, MISS_AT, MISS_CODE, COUNT, REGS };

typedef struct copier {
    uam_device           dev;
    uam_port_dma_map_ref map;
    uam_timer            timer;
    uint32_t             reg[REGS];
    uint8_t              buf[TEST_COPIER_MAX];   /* within one copy: no state */
} copier;

static copier *copier_of(uam_device *d) { return UAM_CONTAINER_OF(d, copier, dev); }

static void copier_run(void *ctx)
{
    copier *c = ctx;
    uam_space *s = uam_machine_space(c->dev.brick.machine);
    uam_dma_miss miss = { 0 };
    uam_status st = UAM_ERR_INVALID;
    if (c->reg[LEN] && c->reg[LEN] <= TEST_COPIER_MAX) {
        uam_dma_ask ask = { .addr = c->reg[SRC], .len = c->reg[LEN] };
        st = uam_dma_move(&c->map, s, &c->dev, &ask, c->buf, &miss);
        ask.addr = c->reg[DST];
        ask.write = true;
        if (st == UAM_OK)
            st = uam_dma_move(&c->map, s, &c->dev, &ask, c->buf, &miss);
    }
    c->reg[STATUS] = st == UAM_OK ? TEST_COPIER_DONE : st == UAM_ERR_XLATE ? TEST_COPIER_MISS : TEST_COPIER_ERROR;
    c->reg[COUNT] += st == UAM_OK;
    if (st == UAM_ERR_XLATE) {
        c->reg[MISS_AT] = (uint32_t)miss.addr;
        c->reg[MISS_CODE] = miss.fault;
    }
}

static uam_status copier_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = off / 4 < REGS ? copier_of(dev)->reg[off / 4] : 0;
    return UAM_OK;
}

static uam_status copier_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    copier *c = copier_of(dev);
    if (c->reg[STATUS] == TEST_COPIER_BUSY)
        return UAM_OK;
    if (off / 4 <= LEN) {
        c->reg[off / 4] = (uint32_t)val;
    } else if (off / 4 == GO) {
        c->reg[STATUS] = TEST_COPIER_BUSY;
        if (c->reg[DELAY]) {
            uam_clock *k = uam_device_clock(dev);
            uam_clock_arm(k, &c->timer, uam_clock_now(k) + c->reg[DELAY]);
        } else {
            copier_run(c);
        }
    }
    return UAM_OK;
}

static void copier_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    copier *c = copier_of(uam_device_of(b));
    uam_clock_cancel(uam_device_clock(&c->dev), &c->timer);
    for (unsigned i = 0; i < REGS; i++)
        if (i != DELAY)
            c->reg[i] = 0;
}

static void copier_save(uam_brick *b, uam_state_writer *w)
{
    const copier *c = copier_of(uam_device_of(b));
    uam_state_put_timer(w, &c->timer);
    for (unsigned i = 0; i < REGS; i++)
        uam_state_put_u32(w, c->reg[i]);
}

static void copier_restore(uam_brick *b, uam_state_reader *r)
{
    copier *c = copier_of(uam_device_of(b));
    uam_state_get_timer(r, &c->timer);
    for (unsigned i = 0; i < REGS; i++)
        c->reg[i] = uam_state_get_u32(r);
}

static const uam_device_ops copier_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,copier", .reset = copier_reset,
               .save = copier_save, .restore = copier_restore },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4, .read = copier_read, .write = copier_write,
};

uam_device *test_copier_create(uam_machine *m, const char *name, uint32_t delay)
{
    copier *c = uam_device_new(m, name, sizeof(*c), &copier_ops);
    if (!c)
        return NULL;
    c->reg[DELAY] = delay;
    uam_timer_init(&c->timer, copier_run, c);
    uam_port_need_dma_map(&c->dev.brick, "map", &c->map, 0);
    return &c->dev;
}

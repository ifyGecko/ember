/*
 * busram.c - A logging memory test device (busram.h).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/device.h"
#include "uam/hart.h"
#include "uam/signal.h"
#include "uam/state.h"

#include "busram.h"

typedef struct busram {
    uam_device        dev;
    uam_signal        irq;
    uam_timer         timer;
    uint32_t          base, size, line_at;
    bool              level;
    uint64_t          period, next;     /* the timer's: every `period` (0: once), next due */
    uint64_t          total;
    uint64_t          last_sync, backwards, syncs;
    uint8_t          *mem;
    /* stalls and steals (test_busram_set_stall, _set_dma): parameters */
    uint64_t          stall, dma_max;
    uam_hart         *dma_hart;
    uint32_t          dma_at;
    /* the steal timer: state while a DMA hart is set */
    uam_timer         dma_timer;
    uint64_t          dma_next, dma_period, dma_cycles, dmas;
    void            (*observe)(void *ctx, uam_device *dev);   /* test_busram_set_observer */
    void             *observe_ctx;
    test_busram_entry log[TEST_BUSRAM_LOG];
} busram;

static busram *to_br(const uam_device *d) { return UAM_CONTAINER_OF(d, busram, dev); }

static void set_line(busram *b, bool on)
{
    b->level = on;
    uam_signal_set(&b->irq, on);
}

static void note(busram *b, uint64_t off, uint8_t v, bool write)
{
    if (b->total < TEST_BUSRAM_LOG)
        b->log[b->total] = (test_busram_entry){ .time = uam_device_now(&b->dev),
                                                .addr = b->base + (uint32_t)off, .value = v,
                                                .write = write };
    b->total++;
    if (b->observe)
        b->observe(b->observe_ctx, &b->dev);
}

/* A steal of `cycles` (at most dma_max) on the DMA hart from `when`. */
static void dma(busram *b, uint64_t when, uint64_t cycles)
{
    if (cycles > b->dma_max)
        cycles = b->dma_max;
    if (cycles && uam_hart_steal(b->dma_hart, when, cycles) == UAM_OK)
        b->dmas++;
}

static uam_status br_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    busram *b = to_br(d);
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++) {
        const uint8_t x = off + i < b->size ? b->mem[off + i] : 0;
        note(b, off + i, x, false);
        v |= (uint64_t)x << (8 * i);
    }
    *val = v;
    if (b->stall)
        uam_device_stall(d, b->stall);
    return UAM_OK;
}

static uam_status br_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    busram *b = to_br(d);
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint64_t)(off + i < b->size ? b->mem[off + i] : 0) << (8 * i);
    *val = v;
    return UAM_OK;
}

static uam_status br_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    busram *b = to_br(d);
    for (unsigned i = 0; i < size; i++) {
        const uint8_t x = (uint8_t)(val >> (8 * i));
        note(b, off + i, x, true);
        if (off + i < b->size)
            b->mem[off + i] = x;
        if (b->base + off + i == b->line_at)
            set_line(b, x & 1);
        if (b->dma_hart && b->base + off + i == b->dma_at)
            dma(b, uam_device_now(d) + 1, x);
    }
    if (b->stall)
        uam_device_stall(d, b->stall);
    return UAM_OK;
}

static void br_sync(uam_device *d, uint64_t time)
{
    busram *b = to_br(d);
    if (time < b->last_sync)
        b->backwards++;
    b->last_sync = time;
    b->syncs++;
}

static void br_fire(void *ctx)
{
    busram *b = ctx;
    set_line(b, true);
    if (b->period) {
        b->next += b->period;
        uam_clock_arm(uam_device_clock(&b->dev), &b->timer, b->next);
    }
}

static void br_dma_fire(void *ctx)
{
    busram *b = ctx;
    dma(b, b->dma_next, b->dma_cycles);
    if (b->dma_period) {
        b->dma_next += b->dma_period;
        uam_clock_arm(uam_device_clock(&b->dev), &b->dma_timer, b->dma_next);
    }
}

static void br_reset(uam_brick *br, uam_reset_kind kind)
{
    (void)kind;
    busram *b = to_br(uam_device_of(br));
    b->total = 0;
    set_line(b, false);
}

static void br_save(uam_brick *br, uam_state_writer *w)
{
    const busram *b = to_br(uam_device_of(br));
    uam_state_put_bytes(w, b->mem, b->size);
    uam_state_put_u8(w, b->level);
    uam_state_put_u64(w, b->period);
    uam_state_put_u64(w, b->next);
    uam_state_put_timer(w, &b->timer);
    uam_state_put_u64(w, b->total);
    const uint64_t n = b->total < TEST_BUSRAM_LOG ? b->total : TEST_BUSRAM_LOG;
    for (uint64_t i = 0; i < n; i++) {
        uam_state_put_u64(w, b->log[i].time);
        uam_state_put_u32(w, b->log[i].addr);
        uam_state_put_u8(w, (uint8_t)(b->log[i].value));
        uam_state_put_u8(w, b->log[i].write);
    }
    if (b->dma_hart) {   /* (a parameter: a device without it saves what it did before) */
        uam_state_put_timer(w, &b->dma_timer);
        uam_state_put_u64(w, b->dma_next);
        uam_state_put_u64(w, b->dma_period);
        uam_state_put_u64(w, b->dma_cycles);
        uam_state_put_u64(w, b->dmas);
    }
}

static void br_restore(uam_brick *br, uam_state_reader *r)
{
    busram *b = to_br(uam_device_of(br));
    uam_state_get_bytes(r, b->mem, b->size);
    b->level = uam_state_get_u8(r) & 1;
    b->period = uam_state_get_u64(r);
    b->next = uam_state_get_u64(r);
    uam_state_get_timer(r, &b->timer);
    b->total = uam_state_get_u64(r);
    const uint64_t n = b->total < TEST_BUSRAM_LOG ? b->total : TEST_BUSRAM_LOG;
    for (uint64_t i = 0; i < n && uam_state_ok(r); i++) {
        b->log[i].time = uam_state_get_u64(r);
        b->log[i].addr = uam_state_get_u32(r);
        b->log[i].value = uam_state_get_u8(r);
        b->log[i].write = uam_state_get_u8(r) & 1;
    }
    if (b->dma_hart) {
        uam_state_get_timer(r, &b->dma_timer);
        b->dma_next = uam_state_get_u64(r);
        b->dma_period = uam_state_get_u64(r);
        b->dma_cycles = uam_state_get_u64(r);
        b->dmas = uam_state_get_u64(r);
    }
    uam_signal_set(&b->irq, b->level);
}

static void br_destroy(uam_brick *br)
{
    busram *b = to_br(uam_device_of(br));
    if (b->timer.armed)
        uam_clock_cancel(uam_device_clock(&b->dev), &b->timer);
    if (b->dma_timer.armed)
        uam_clock_cancel(uam_device_clock(&b->dev), &b->dma_timer);
    free(b->mem);
    b->mem = NULL;
}

static const uam_device_ops busram_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,busram", .reset = br_reset,
               .save = br_save, .restore = br_restore, .destroy = br_destroy },
    .impl_min = 1, .impl_max = 8,
    .read = br_read, .peek = br_peek, .write = br_write, .sync = br_sync,
};

/* The same device served in register units of one byte, and of four bytes only (a write
 * of fewer read first to merge: no write_masked): test_busram_create_units. */
static const uam_device_ops busram_ops_byte = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,busram", .reset = br_reset,
               .save = br_save, .restore = br_restore, .destroy = br_destroy },
    .impl_min = 1, .impl_max = 1,
    .read = br_read, .peek = br_peek, .write = br_write, .sync = br_sync,
};
static const uam_device_ops busram_ops_word = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,busram", .reset = br_reset,
               .save = br_save, .restore = br_restore, .destroy = br_destroy },
    .impl_min = 4, .impl_max = 4,
    .read = br_read, .peek = br_peek, .write = br_write, .sync = br_sync,
};

uam_device *test_busram_create_units(uam_machine *m, const char *name, uint32_t base, uint32_t size,
                                     unsigned unit)
{
    const uam_device_ops *ops = unit == 1 ? &busram_ops_byte : unit == 4 ? &busram_ops_word : &busram_ops;
    uint8_t *mem = calloc(size ? size : 1, 1);
    if (!mem)
        return NULL;
    busram *b = uam_device_new(m, name, sizeof(busram), ops);
    if (!b) {
        free(mem);
        return NULL;
    }
    b->mem = mem;
    b->base = base;
    b->size = size;
    b->line_at = UINT32_MAX;
    b->dma_at = UINT32_MAX;
    uam_signal_init(&b->irq);
    uam_timer_init(&b->timer, br_fire, b);
    uam_timer_init(&b->dma_timer, br_dma_fire, b);
    uam_line_out(&b->dev.brick, "irq", &b->irq);
    return &b->dev;
}

uam_device *test_busram_create(uam_machine *m, const char *name, uint32_t base, uint32_t size)
{
    return test_busram_create_units(m, name, base, size, 0);
}

uint8_t *test_busram_bytes(uam_device *dev) { return to_br(dev)->mem; }

const test_busram_entry *test_busram_log(const uam_device *dev, size_t *n, uint64_t *total)
{
    const busram *b = to_br(dev);
    if (n)
        *n = b->total < TEST_BUSRAM_LOG ? (size_t)b->total : TEST_BUSRAM_LOG;
    if (total)
        *total = b->total;
    return b->log;
}

void test_busram_clear(uam_device *dev) { to_br(dev)->total = 0; }

void test_busram_set_line_at(uam_device *dev, uint32_t addr) { to_br(dev)->line_at = addr; }

void test_busram_set_observer(uam_device *dev, void (*fn)(void *ctx, uam_device *dev), void *ctx)
{
    to_br(dev)->observe = fn;
    to_br(dev)->observe_ctx = ctx;
}

void test_busram_raise_at(uam_device *dev, uint64_t when)
{
    busram *b = to_br(dev);
    b->period = 0;
    b->next = when;
    uam_clock_arm(uam_device_clock(dev), &b->timer, when);
}

void test_busram_set_period(uam_device *dev, uint64_t first, uint64_t period)
{
    busram *b = to_br(dev);
    b->period = period;
    if (!period) {
        uam_clock_cancel(uam_device_clock(dev), &b->timer);
        return;
    }
    b->next = first;
    uam_clock_arm(uam_device_clock(dev), &b->timer, first);
}

bool test_busram_line(const uam_device *dev) { return to_br(dev)->level; }
uint64_t test_busram_backwards(const uam_device *dev) { return to_br(dev)->backwards; }
uint64_t test_busram_syncs(const uam_device *dev) { return to_br(dev)->syncs; }

uam_status test_busram_set_stall(uam_device *dev, uint64_t cycles)
{
    uam_status st = uam_device_max_stall(dev, cycles + to_br(dev)->dma_max);
    if (st == UAM_OK)
        to_br(dev)->stall = cycles;
    return st;
}

uam_status test_busram_set_dma(uam_device *dev, uam_hart *hart, uint32_t addr, uint64_t max)
{
    busram *b = to_br(dev);
    uam_status st = uam_device_max_stall(dev, b->stall + max);
    if (st != UAM_OK)
        return st;
    b->dma_hart = hart;
    b->dma_at = addr;
    b->dma_max = max;
    return UAM_OK;
}

void test_busram_dma_every(uam_device *dev, uint64_t first, uint64_t period, uint64_t cycles)
{
    busram *b = to_br(dev);
    if (b->dma_timer.armed)
        uam_clock_cancel(uam_device_clock(dev), &b->dma_timer);
    b->dma_next = first;
    b->dma_period = period;
    b->dma_cycles = cycles;
    if (cycles)
        uam_clock_arm(uam_device_clock(dev), &b->dma_timer, first);
}

uint64_t test_busram_dmas(const uam_device *dev) { return to_br(dev)->dmas; }

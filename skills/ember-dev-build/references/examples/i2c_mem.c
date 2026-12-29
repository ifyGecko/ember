/*
 * i2c_mem.c - a 256-byte memory on an I2C bus. Protocol: a write's first byte is where to
 * begin, the bytes after it are stored; a read goes on from there. The address wraps.
 *
 * A target is called for whole starts, bytes and stops (uam/i2c.h); there are no clock and
 * data lines to follow, and no time: the controller has the bus's timing.
 */
#include <string.h>

#include "uam/i2c.h"
#include "uam/state.h"

#include "i2c_mem.h"

typedef struct i2c_mem {
    uam_device dev;             /* FIRST member */
    uint8_t    addr;            /* what it answers: the board's, not state */
    uint8_t    at;              /* the next byte read or written */
    bool       first;           /* the next byte written is `at` */
    uint8_t    byte[I2C_MEM_SIZE];
} i2c_mem;

static i2c_mem *mem_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), i2c_mem, dev); }

/* Every start on the bus comes here, also one for another address: true acknowledges it. */
static bool mem_start(void *ctx, uint8_t addr, bool read)
{
    i2c_mem *s = ctx;
    s->first = addr == s->addr && !read;
    return addr == s->addr;
}

static bool mem_write(void *ctx, uint8_t byte)
{
    i2c_mem *s = ctx;
    if (s->first)
        s->at = byte;
    else
        s->byte[s->at++] = byte;
    s->first = false;
    return true;
}

static uint8_t mem_read(void *ctx, bool ack)
{
    i2c_mem *s = ctx;
    (void)ack;                  /* false: the controller wants no more after this one */
    return s->byte[s->at++];
}

static void mem_stop(void *ctx) { ((i2c_mem *)ctx)->first = false; }

static const uam_port_i2c_ops mem_calls = {
    .start = mem_start, .write = mem_write, .read = mem_read, .stop = mem_stop,
};

static void mem_forget(i2c_mem *s)
{
    s->at = 0;
    s->first = false;
}

/* Reset, and being put into a slot; the bytes are kept, as a memory without power does. */
static void mem_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mem_forget(mem_of(b));
}

/* Taken out of a slot, perhaps inside a transaction. A device without this op cannot be a
 * slot's occupant (sealing refuses it). */
static void mem_detach(uam_brick *b) { mem_forget(mem_of(b)); }

static void mem_save(uam_brick *b, uam_state_writer *w)
{
    i2c_mem *s = mem_of(b);
    uam_state_put_u8(w, s->at);
    uam_state_put_bool(w, s->first);
    uam_state_put_bytes(w, s->byte, sizeof(s->byte));
}

static void mem_restore(uam_brick *b, uam_state_reader *r)
{
    i2c_mem *s = mem_of(b);
    s->at = uam_state_get_u8(r);
    s->first = uam_state_get_bool(r);
    uam_state_get_bytes(r, s->byte, sizeof(s->byte));
}

static const uam_device_ops i2c_mem_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "i2c-mem", .reset = mem_reset, .save = mem_save,
               .restore = mem_restore, .detach = mem_detach },
};

uam_device *i2c_mem_create(uam_machine *m, const char *name, uint8_t addr, const void *data,
                           size_t len)
{
    i2c_mem *s = uam_device_new(m, name, sizeof(*s), &i2c_mem_ops);
    if (!s)
        return NULL;
    s->addr = addr;
    memset(s->byte, 0xFF, sizeof(s->byte));
    memcpy(s->byte, data, len < sizeof(s->byte) ? len : sizeof(s->byte));
    uam_port_offer_i2c_target(&s->dev.brick, "i2c", &mem_calls, s);
    return &s->dev;
}

/*
 * spi_mem.c - a 4 KiB memory on an SPI bus: a command byte, two address bytes, data. Modes 0
 * and 3, words of whole bytes.
 *
 * A target is told when its select changes and handed whole words, 1 to 32 bits out and in
 * at once (uam/spi.h); there are no clock edges to follow, and no time: the controller has it.
 */
#include <string.h>

#include "uam/spi.h"
#include "uam/state.h"

#include "spi_mem.h"

#define CMD_WRITE 0x02u
#define CMD_READ  0x03u

typedef struct spi_mem {
    uam_device dev;             /* FIRST member */
    uint8_t    cmd;
    uint8_t    got;             /* bytes since the select went up, 3 at most: the header's */
    uint16_t   at;
    uint8_t    byte[SPI_MEM_SIZE];
} spi_mem;

static spi_mem *mem_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), spi_mem, dev); }

static void mem_forget(spi_mem *s)
{
    s->cmd = s->got = 0;
    s->at = 0;
}

/* The select went up (a command begins) or down (it ends). */
static void mem_select(void *ctx, bool on)
{
    (void)on;
    mem_forget(ctx);
}

static uint8_t mem_byte(spi_mem *s, uint8_t in)
{
    uint8_t out = 0xFF;                                 /* what it does not drive reads as ones */
    if (s->got == 0) {
        s->cmd = in;
        s->got++;
    } else if (s->got < 3) {
        s->at = (uint16_t)((s->at << 8 | in) % SPI_MEM_SIZE);
        s->got++;
    } else {
        if (s->cmd == CMD_READ)
            out = s->byte[s->at];
        else if (s->cmd == CMD_WRITE)
            s->byte[s->at] = in;
        s->at = (uint16_t)((s->at + 1u) % SPI_MEM_SIZE);
    }
    return out;
}

static uint32_t mem_transfer(void *ctx, uint32_t out, unsigned bits, unsigned mode)
{
    uint32_t in = 0;
    if (bits % 8 || (mode != 0 && mode != 3))
        return UINT32_MAX;                              /* not this part's: it stays silent */
    for (unsigned left = bits; left; left -= 8)
        in = in << 8 | mem_byte(ctx, (uint8_t)(out >> (left - 8)));
    return in;
}

static const uam_port_spi_ops mem_calls = { .select = mem_select, .transfer = mem_transfer };

static void mem_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mem_forget(mem_of(b));
}

static void mem_detach(uam_brick *b) { mem_forget(mem_of(b)); }     /* taken out of a slot */

static void mem_save(uam_brick *b, uam_state_writer *w)
{
    spi_mem *s = mem_of(b);
    uam_state_put_u8(w, s->cmd);
    uam_state_put_u8(w, s->got);
    uam_state_put_u16(w, s->at);
    uam_state_put_bytes(w, s->byte, sizeof(s->byte));
}

static void mem_restore(uam_brick *b, uam_state_reader *r)
{
    spi_mem *s = mem_of(b);
    s->cmd = uam_state_get_u8(r);
    s->got = uam_state_get_u8(r);
    s->at = uam_state_get_u16(r) % SPI_MEM_SIZE;
    uam_state_get_bytes(r, s->byte, sizeof(s->byte));
}

static const uam_device_ops spi_mem_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "spi-mem", .reset = mem_reset, .save = mem_save,
               .restore = mem_restore, .detach = mem_detach },
};

uam_device *spi_mem_create(uam_machine *m, const char *name, const void *data, size_t len)
{
    spi_mem *s = uam_device_new(m, name, sizeof(*s), &spi_mem_ops);
    if (!s)
        return NULL;
    memset(s->byte, 0xFF, sizeof(s->byte));
    memcpy(s->byte, data, len < sizeof(s->byte) ? len : sizeof(s->byte));
    uam_port_offer_spi_target(&s->dev.brick, "spi", &mem_calls, s);
    return &s->dev;
}

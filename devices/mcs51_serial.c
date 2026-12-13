/*
 * mcs51_serial.c - The 8051's serial port (uam/dev/mcs51_serial.h).
 *
 * SCON and SBUF are a register table (uam/regs.h): reset, peek, the register listing and
 * the names tools show come from it. Every access is served by the device's own ops in
 * front of the table: a driver polls SCON and moves every byte through SBUF.
 */
#include <stdlib.h>

#include "uam/dev/mcs51_serial.h"
#include "uam/regs.h"

enum { REN = 0x10, RB8 = 0x04, TI = 0x02, RI = 0x01 };
#define RX_CAP 256u

typedef struct m51serial {
    uam_reg_device rd;      /* first: a table device is a device */
    uam_chardev   *cd;
    uam_signal     irq;
    uint8_t        scon, rbuf;
    uint8_t        rx[RX_CAP];
    unsigned       rx_head, rx_count;
} m51serial;

static m51serial *to_s(uam_device *d) { return UAM_CONTAINER_OF(d, m51serial, rd.dev); }

/* Move the next received byte into SBUF if the receiver may take it. `host`: called
 * from the chardev's delivery, which must not be re-entered. */
static void deliver(m51serial *s, bool host)
{
    if ((s->scon & REN) && !(s->scon & RI) && s->rx_count) {
        s->rbuf = s->rx[s->rx_head];
        s->rx_head = (s->rx_head + 1) % RX_CAP;
        s->rx_count--;
        s->scon |= RI | RB8;
        if (!host)
            uam_chardev_accept_input(s->cd);   /* room for more host input */
    }
    uam_signal_set(&s->irq, (s->scon & (RI | TI)) != 0);
}

static uam_status ser_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    m51serial *s = to_s(d);
    *val = off == 0 ? s->scon : off == 1 ? s->rbuf : 0;
    return UAM_OK;
}

static uam_status ser_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    m51serial *s = to_s(d);
    const uint8_t b = (uint8_t)val;
    if (off == 0) {
        s->scon = b;
    } else if (off == 1) {
        uam_chardev_write(s->cd, &b, 1);
        s->scon |= TI;   /* transmission completes instantly */
    }
    deliver(s, false);
    return UAM_OK;
}

/* ---- the table ----------------------------------------------------------- */

static m51serial *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, m51serial, rd); }

/* SCON written: a cleared RI takes the next byte, the line follows RI and TI. */
static uam_status scon_written(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    deliver(of_rd(rd), false);
    return UAM_OK;
}

/* SBUF written: the byte goes out, and the transmission completes at once. */
static uam_status sbuf_written(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    m51serial *s = of_rd(rd);
    const uint8_t b = (uint8_t)val;
    uam_chardev_write(s->cd, &b, 1);
    s->scon |= TI;
    deliver(s, false);
    return UAM_OK;
}

static const uam_field scon_fields[] = {
    { "RI", 0, 1 }, { "TI", 1, 1 }, { "RB8", 2, 1 }, { "TB8", 3, 1 }, { "REN", 4, 1 },
    { "SM2", 5, 1 }, { "SM1", 6, 1 }, { "SM0", 7, 1 },
};

/* SBUF by direction: a read gives the receive buffer, a write transmits. */
static const uam_reg ser_regs[] = {
    { .name = "SCON", .off = 0, .width = 1, UAM_REG_AT(m51serial, scon), .wmask = 0xFF,
      .write = scon_written, .fields = scon_fields, .nfields = 8 },
    { .name = "SBUF", .off = 1, .width = 1, UAM_REG_AT(m51serial, rbuf), .flags = UAM_REG_RD },
    { .name = "SBUF", .off = 1, .width = 1, .flags = UAM_REG_WR, .write = sbuf_written },
};

/* After the table's values (SCON and the receive buffer 0): the line low. The receive
 * FIFO keeps what it holds. */
static void ser_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    uam_signal_set(&of_rd(rd)->irq, 0);
}

static const uam_reg_table ser_table = {
    .name = "mcs51-serial", .regs = ser_regs, .nregs = 3, .reset = ser_reset_hook,
};

/* ---- lifecycle ----------------------------------------------------------- */

static size_t ser_can_receive(void *ctx);
static void   ser_receive(void *ctx, const uint8_t *buf, size_t len);

/* The console's input reaches the port from sealing on: attaching to it delivers what the
 * console holds already. */
static void ser_seal(uam_brick *brick)
{
    m51serial *s = to_s(uam_device_of(brick));
    uam_chardev_set_frontend(s->cd, ser_can_receive, ser_receive, s);
}

static void ser_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    m51serial *s = to_s(d);
    uam_chardev_set_frontend(s->cd, NULL, NULL, NULL);
}

static void ser_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    m51serial *s = to_s(d);
    uam_state_put_u8(w, s->scon);
    uam_state_put_u8(w, s->rbuf);
    uint8_t fifo[RX_CAP];
    for (unsigned i = 0; i < s->rx_count; i++)
        fifo[i] = s->rx[(s->rx_head + i) % RX_CAP];
    uam_state_put_u32(w, s->rx_count);
    uam_state_put_bytes(w, fifo, s->rx_count);
    uam_state_put_signal(w, &s->irq);
}

static void ser_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    m51serial *s = to_s(d);
    s->scon = uam_state_get_u8(r);
    s->rbuf = uam_state_get_u8(r);
    const uint32_t n = uam_state_get_u32(r);
    if (n > RX_CAP)
        uam_state_fail(r, "receive FIFO holds %u bytes, more than its %u", (unsigned)n, RX_CAP);
    if (!uam_state_ok(r))
        return;
    uam_state_get_bytes(r, s->rx, n);
    s->rx_head = 0;
    s->rx_count = n;
    uam_state_get_signal(r, &s->irq);
    uam_chardev_accept_input(s->cd);
}

static const uam_device_ops ser_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,mcs51-serial", .seal = ser_seal,
               .reset = uam_regs_reset, .save = ser_save, .restore = ser_restore,
               .destroy = ser_destroy, .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = ser_read, .peek = uam_regs_peek, .write = ser_write,
    .regs = uam_regs_view,
};

static size_t ser_can_receive(void *ctx)
{
    m51serial *s = ctx;
    return RX_CAP - s->rx_count;
}

static void ser_receive(void *ctx, const uint8_t *buf, size_t len)
{
    uam_mcs51_serial_feed(&((m51serial *)ctx)->rd.dev, buf, len);
}

uam_device *uam_mcs51_serial_create(uam_machine *m, const char *name, uam_chardev *cd)
{
    m51serial *s = uam_reg_device_new(m, name, sizeof(*s), &ser_ops, &ser_table);
    if (!s)
        return NULL;
    s->cd = cd;
    uam_signal_init(&s->irq);
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    return &s->rd.dev;
}

size_t uam_mcs51_serial_feed(uam_device *d, const void *data, size_t len)
{
    m51serial *s = to_s(d);
    const uint8_t *p = data;
    size_t n = 0;
    for (; n < len && s->rx_count < RX_CAP; n++)
        s->rx[(s->rx_head + s->rx_count++) % RX_CAP] = p[n];
    deliver(s, true);
    return n;
}

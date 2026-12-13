/*
 * soc_uart.c - <SoC> UART @ phys 0x........ Semantics from the firmware driver:
 *   putc 0x........: spin until STATUS & TX_READY, then DATA = ch (sb to the low byte)
 *   getc 0x........: if STATUS & RX_VALID { ch = DATA }   (reading DATA pops the byte)
 *   isr  0x........: INT = INT (W1C ack), then getc until !RX_VALID
 * Local emulation model; not part of ember.
 */
#include <stddef.h>
#include <stdlib.h>

#include "uam/regs.h"

#include "soc_uart.h"

#define  ST_RX_VALID  (1u << 0)
#define  ST_TX_READY  (1u << 5)
#define  INT_RX       (1u << 0)

#define RX_CAP 64u

typedef struct soc_uart {
    uam_reg_device rd;         /* FIRST member: a register-table device is a device */
    uam_chardev *cd;
    uam_signal   irq;
    uint32_t     int_stat, int_en;   /* registers with storage: the table points at them */
    uint8_t      rx[RX_CAP];
    unsigned     rx_head, rx_count;
} soc_uart;

static soc_uart *to_uart(uam_device *d) { return UAM_CONTAINER_OF(d, soc_uart, rd.dev); }
static soc_uart *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_uart, rd); }

static void update_irq(soc_uart *s)
{
    if (s->rx_count)
        s->int_stat |= INT_RX;          /* level: re-asserts while data is pending */
    uam_signal_set(&s->irq, (s->int_stat & s->int_en) != 0);
}

/* ---- the registers: a table, with a callback where an access does more than store ---- */

/* DATA read: pops the RX FIFO (a side effect: not PURE, so it has a `peek` too). */
static uam_status rx_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    soc_uart *s = of_rd(rd);
    *val = 0;
    if (s->rx_count) {
        *val = s->rx[s->rx_head];
        s->rx_head = (s->rx_head + 1) % RX_CAP;
        s->rx_count--;
        uam_chardev_accept_input(s->cd);   /* room again: the chardev delivers more */
    }
    return UAM_OK;
}

/* What a DATA read would give, without popping: for debuggers and the monitor. */
static uam_status rx_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    const soc_uart *s = of_rd(rd);
    *val = s->rx_count ? s->rx[s->rx_head] : 0;
    return UAM_OK;
}

/* DATA write: the byte goes out. `mask` holds the bytes the access wrote (a `sb` to the
 * low byte of the 32-bit register writes only those). */
static uam_status tx_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                           uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old;
    uint8_t ch = (uint8_t)(val & mask);
    uam_chardev_write(of_rd(rd)->cd, &ch, 1);   /* output appears */
    return UAM_OK;
}

static uam_status status_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = ST_TX_READY | (of_rd(rd)->rx_count ? ST_RX_VALID : 0);   /* TX never busy */
    return UAM_OK;
}

/* Offsets no register covers: logged, read 0 (UAM_REGS_OTHER sends them here; `i` is the
 * offset). */
static uam_status other_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r;
    uam_log(UAM_LOG_WARN, "soc-uart", "%s: read of unmodelled +0x%x", rd->dev.brick.name, i);
    *val = 0;
    return UAM_OK;
}

static uam_status other_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                              uint64_t val, uint64_t mask)
{
    (void)r; (void)old; (void)mask;
    uam_log(UAM_LOG_WARN, "soc-uart", "%s: write of unmodelled +0x%x = 0x%llx",
            rd->dev.brick.name, i, (unsigned long long)val);
    return UAM_OK;
}

/* After every read and write the guest makes (not a peek): the line follows the state. */
static void uart_after(uam_reg_device *rd, bool write)
{
    (void)write;
    update_irq(of_rd(rd));
}

static const uam_field status_fields[] = { { "RX_VALID", 0, 1 }, { "TX_READY", 5, 1 } };
static const uam_field int_fields[] = { { "RX", 0, 1 } };

static const uam_reg uart_regs[] = {
    /* one offset, two registers: the read and the write side of DATA */
    { .name = "DATA", .off = 0x00, .width = 4, .flags = UAM_REG_RD, .read = rx_read,
      .peek = rx_peek },
    { .name = "DATA", .off = 0x00, .width = 4, .flags = UAM_REG_WR, .write = tx_write },
    { .name = "STATUS", .off = 0x04, .width = 4, .flags = UAM_REG_RD | UAM_REG_PURE,
      .read = status_read, .fields = status_fields, .nfields = 2 },
    /* stored; a written 1 clears (w1c) */
    { .name = "INT", .off = 0x08, .width = 4, UAM_REG_AT(soc_uart, int_stat),
      .w1c = 0xFFFFFFFFu, .fields = int_fields, .nfields = 1 },
    { .name = "INT_EN", .off = 0x0c, .width = 4, UAM_REG_AT(soc_uart, int_en),
      .wmask = 0xFFFFFFFFu, .fields = int_fields, .nfields = 1 },
};

/* Reset: the table zeroes INT and INT_EN, then this runs. */
static void uart_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    soc_uart *s = of_rd(rd);
    s->rx_head = s->rx_count = 0;
    uam_chardev_accept_input(s->cd);
    update_irq(s);
}

static const uam_reg_table uart_table = {
    .name = "soc-uart", .regs = uart_regs, .nregs = 5, .reset = uart_reset_hook,
    .after = uart_after,
    .unlisted = UAM_REGS_OTHER, .other_read = other_read, .other_write = other_write,
};

static size_t uart_can_receive(void *ctx);
static void   uart_receive(void *ctx, const uint8_t *buf, size_t len);

/* Sealing: the console's input reaches the UART from then on (attaching delivers what the
 * console holds already). */
static void uart_seal(uam_brick *brick)
{
    soc_uart *s = to_uart(uam_device_of(brick));
    uam_chardev_set_frontend(s->cd, uart_can_receive, uart_receive, s);
}

static void uart_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    soc_uart *s = to_uart(d);
    uam_chardev_set_frontend(s->cd, NULL, NULL, NULL);
}

/* Snapshots: everything the guest can observe - registers, the RX FIFO (oldest byte
 * first), the line level. Not the chardev: wiring and host side are rebuilt by the board. */
static void uart_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    soc_uart *s = to_uart(d);
    uint8_t fifo[RX_CAP];
    for (unsigned i = 0; i < s->rx_count; i++)
        fifo[i] = s->rx[(s->rx_head + i) % RX_CAP];
    uam_state_put_u32(w, s->int_stat);
    uam_state_put_u32(w, s->int_en);
    uam_state_put_u32(w, s->rx_count);
    uam_state_put_bytes(w, fifo, s->rx_count);
    uam_state_put_signal(w, &s->irq);
}

static void uart_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    soc_uart *s = to_uart(d);
    s->int_stat = uam_state_get_u32(r);
    s->int_en = uam_state_get_u32(r);
    uint32_t n = uam_state_get_u32(r);
    if (n > RX_CAP)
        uam_state_fail(r, "RX FIFO holds %u bytes, more than its %u", (unsigned)n, RX_CAP);
    if (!uam_state_ok(r))
        return;
    uam_state_get_bytes(r, s->rx, n);
    s->rx_head = 0;
    s->rx_count = n;
    uam_state_get_signal(r, &s->irq);   /* the level only; the sink restores its own view */
    uam_chardev_accept_input(s->cd);    /* the FIFO's free space changed */
}

static const uam_device_ops soc_uart_ops = {
    .brick = {
        .kind = UAM_KIND_DEVICE,
        .type = "soc-uart",
        .seal = uart_seal,
        .reset = uam_regs_reset,     /* the table's reset values, then uart_reset_hook */
        .destroy = uart_destroy,
        .save = uart_save,           /* its own: a FIFO is not a register (uam/state.h) */
        .restore = uart_restore,
        .describe = uam_regs_describe,   /* the monitor's `dev`: every register by name */
    },
    .endian = UAM_ACC_BE,         /* the SoC's register byte order (big-endian MIPS SoC) */
    .impl_min = 4, .impl_max = 4, /* 32-bit registers: the bus narrows/splits other widths */
    .read = uam_regs_read,        /* the register library serves every access from the table */
    .write = uam_regs_write,
    .write_masked = uam_regs_write_masked,  /* a byte store reaches only its bytes: no read */
    .peek = uam_regs_peek,        /* debuggers read through the table (rx_peek for DATA) */
    .regs = uam_regs_view,        /* tools name the registers (--trace mmio reg=STATUS) */
};

static size_t uart_can_receive(void *ctx)
{
    soc_uart *s = ctx;
    return RX_CAP - s->rx_count;
}

static void uart_receive(void *ctx, const uint8_t *buf, size_t len)
{
    soc_uart *s = ctx;
    for (size_t i = 0; i < len && s->rx_count < RX_CAP; i++)
        s->rx[(s->rx_head + s->rx_count++) % RX_CAP] = buf[i];
    update_irq(s);
}

uam_device *soc_uart_create(uam_machine *m, const char *name, uam_chardev *cd)
{
    soc_uart *s = uam_reg_device_new(m, name, sizeof(*s), &soc_uart_ops, &uart_table);
    if (!s)
        return NULL;   /* the table was refused: the log says why */
    s->cd = cd;
    uam_signal_init(&s->irq);
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    return &s->rd.dev;
}

/* Queue bytes as if received on the line: what does not fit the FIFO is dropped, as on a
 * real line. Not needed for bring-up: the ember-fuzz skill publishes it as a fuzz input. */
size_t soc_uart_feed(uam_device *d, const uint8_t *data, size_t len)
{
    soc_uart *s = to_uart(d);
    size_t n = len < RX_CAP - s->rx_count ? len : RX_CAP - s->rx_count;
    uart_receive(s, data, n);
    return n;
}

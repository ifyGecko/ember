/*
 * uart16550.c - NS16550A-compatible UART (uam/dev/uart16550.h).
 *
 * Host side: a uam_chardev (transmit is instantaneous; received bytes are
 * buffered in a 4 KiB FIFO and the chardev holds back what does not fit).
 *
 * Registers (DLAB = LCR bit 7), register n at offset n << reg_shift:
 *   0 RBR (r) / THR (w) / DLL (DLAB)
 *   1 IER / DLM (DLAB)
 *   2 IIR (r) / FCR (w)
 *   3 LCR   4 MCR   5 LSR   6 MSR   7 SCR
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/dev/uart16550.h"
#include "uam/regs.h"

#define RX_CAP 4096u

#define IER_RDI   0x01u  /* receive data available */
#define IER_THRI  0x02u  /* transmitter holding register empty */
#define LCR_DLAB  0x80u
#define LSR_DR    0x01u
#define LSR_THRE  0x20u
#define LSR_TEMT  0x40u
#define IIR_NONE  0x01u
#define IIR_THRI  0x02u
#define IIR_RDI   0x04u
#define IIR_FIFO  0xC0u
#define FCR_FIFO  0x01u
#define FCR_CLRRX 0x02u

typedef struct uart {
    uam_reg_device rd;        /* first: a table device is a device */
    uam_chardev *cd;
    uam_signal irq;
    uint8_t    ier, lcr, mcr, scr, fcr, dll, dlm;
    bool       thr_pending;   /* THR-empty interrupt condition latched */
    uint8_t    rx[RX_CAP];
    unsigned   rx_head, rx_count;
} uart;

static uart *to_uart(uam_device *d) { return UAM_CONTAINER_OF(d, uart, rd.dev); }
static uart *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, uart, rd); }

static void update_irq(uart *u)
{
    bool rdi = (u->ier & IER_RDI) && u->rx_count;
    bool thri = (u->ier & IER_THRI) && u->thr_pending;
    uam_signal_set(&u->irq, rdi || thri);
}

static uint8_t iir(uart *u)
{
    uint8_t fifo = (u->fcr & FCR_FIFO) ? IIR_FIFO : 0;
    if ((u->ier & IER_RDI) && u->rx_count)
        return fifo | IIR_RDI;
    if ((u->ier & IER_THRI) && u->thr_pending)
        return fifo | IIR_THRI;
    return fifo | IIR_NONE;
}

/* RBR: the oldest received byte, 0 when the FIFO is empty. */
static uam_status rbr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    uart *u = of_rd(rd);
    if (!u->rx_count) {
        *val = 0;
        return UAM_OK;
    }
    *val = u->rx[u->rx_head];
    u->rx_head = (u->rx_head + 1) % RX_CAP;
    u->rx_count--;
    uam_chardev_accept_input(u->cd);   /* room for more host input */
    update_irq(u);
    return UAM_OK;
}

/* THR: the byte goes out at once, and THR is empty again. */
static uam_status thr_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    uart *u = of_rd(rd);
    const uint8_t b = (uint8_t)val;
    uam_chardev_write(u->cd, &b, 1);
    u->thr_pending = true;   /* transmission completes instantly */
    update_irq(u);
    return UAM_OK;
}

/* IER: enabling THRI latches THR empty (THR is always empty). */
static uam_status ier_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)mask;
    uart *u = of_rd(rd);
    if ((val & ~old) & IER_THRI)
        u->thr_pending = true;
    update_irq(u);
    return UAM_OK;
}

/* IIR: reading it acknowledges a THR-empty interrupt. */
static uam_status iir_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    uart *u = of_rd(rd);
    const uint8_t v = iir(u);
    *val = v;
    if ((v & 0x0F) == IIR_THRI) {
        u->thr_pending = false;
        update_irq(u);
    }
    return UAM_OK;
}

static uam_status iir_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = iir(of_rd(rd));
    return UAM_OK;
}

/* FCR: CLRRX empties the receive FIFO. */
static uam_status fcr_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    uart *u = of_rd(rd);
    if (val & FCR_CLRRX) {
        u->rx_count = 0;
        uam_chardev_accept_input(u->cd);
        update_irq(u);
    }
    return UAM_OK;
}

/* LSR: THR always empty; data ready while the FIFO holds a byte. */
static uam_status lsr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = LSR_THRE | LSR_TEMT | (of_rd(rd)->rx_count ? LSR_DR : 0);
    return UAM_OK;
}

enum { R_DLL, R_RBR, R_THR, R_DLM, R_IER, R_IIR, R_FCR, R_LCR, R_MCR, R_LSR, R_MSR, R_SCR,
       R_COUNT };

static const uam_field ier_fields[] = {
    { "RDI", 0, 1 }, { "THRI", 1, 1 }, { "RLSI", 2, 1 }, { "MSI", 3, 1 },
};
static const uam_field iir_fields[] = { { "NOINT", 0, 1 }, { "IID", 1, 3 }, { "FIFO", 6, 2 } };
static const uam_field lcr_fields[] = {
    { "WLS", 0, 2 }, { "STB", 2, 1 }, { "PEN", 3, 1 }, { "EPS", 4, 1 }, { "SP", 5, 1 },
    { "BC", 6, 1 }, { "DLAB", 7, 1 },
};
static const uam_field lsr_fields[] = { { "DR", 0, 1 }, { "THRE", 5, 1 }, { "TEMT", 6, 1 } };

/* Offsets are register numbers: the slot shift (reg_shift) spaces them. Entries sharing
 * one are tried in this order: the divisor latch under DLAB first, then by direction. */
static const uam_reg uart_regs[R_COUNT] = {
    [R_DLL] = { .name = "DLL", .off = 0, .width = 1, .flags = UAM_REG_COND,
                UAM_REG_COND_AT(uart, lcr, LCR_DLAB, LCR_DLAB), UAM_REG_AT(uart, dll),
                .wmask = 0xFF },
    [R_RBR] = { .name = "RBR", .off = 0, .width = 1, .flags = UAM_REG_RD, .read = rbr_read },
    [R_THR] = { .name = "THR", .off = 0, .width = 1, .flags = UAM_REG_WR, .write = thr_write },
    [R_DLM] = { .name = "DLM", .off = 1, .width = 1, .flags = UAM_REG_COND,
                UAM_REG_COND_AT(uart, lcr, LCR_DLAB, LCR_DLAB), UAM_REG_AT(uart, dlm),
                .wmask = 0xFF },
    [R_IER] = { .name = "IER", .off = 1, .width = 1, UAM_REG_AT(uart, ier), .wmask = 0x0F,
                .write = ier_write, .fields = ier_fields, .nfields = 4 },
    [R_IIR] = { .name = "IIR", .off = 2, .width = 1, .flags = UAM_REG_RD, .read = iir_read,
                .peek = iir_peek, .fields = iir_fields, .nfields = 3 },
    [R_FCR] = { .name = "FCR", .off = 2, .width = 1, .flags = UAM_REG_WR, UAM_REG_AT(uart, fcr),
                .wmask = 0xFF, .write = fcr_write },
    [R_LCR] = { .name = "LCR", .off = 3, .width = 1, UAM_REG_AT(uart, lcr), .wmask = 0xFF,
                .fields = lcr_fields, .nfields = 7 },
    [R_MCR] = { .name = "MCR", .off = 4, .width = 1, UAM_REG_AT(uart, mcr), .wmask = 0xFF },
    [R_LSR] = { .name = "LSR", .off = 5, .width = 1, .flags = UAM_REG_PURE, .read = lsr_read,
                .fields = lsr_fields, .nfields = 3 },
    [R_MSR] = { .name = "MSR", .off = 6, .width = 1, .reset = 0xB0 },  /* CTS, DSR, DCD */
    [R_SCR] = { .name = "SCR", .off = 7, .width = 1, UAM_REG_AT(uart, scr), .wmask = 0xFF },
};

/* LSR and RBR, the receive path a driver polls byte by byte, are served here; every
 * other access goes to the table. */
static uam_status uart_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uart *u = to_uart(d);
    const unsigned s = u->rd.slot_shift;
    uint64_t n = off;
    if (s) {
        const uint64_t w = UINT64_C(1) << s, at = off & (w - 1);
        const bool be = uam_device_ops_of(d)->endian & UAM_ACC_BE;
        if (!(be ? at + size == w : at == 0))
            return uam_regs_read(d, off, size, val);    /* a miss: the table reads 0 */
        n = off >> s;
    }
    if (n == 5)
        return lsr_read(&u->rd, &uart_regs[R_LSR], 0, val);
    if (n == 0 && !(u->lcr & LCR_DLAB))
        return rbr_read(&u->rd, &uart_regs[R_RBR], 0, val);
    return uam_regs_read(d, off, size, val);
}

/* After the registers' reset values: no THR-empty interrupt latched; the FIFO stays. */
static void uart_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    uart *u = of_rd(rd);
    u->thr_pending = false;
    update_irq(u);
}

static const uam_reg_table uart_table = {
    .name = "16550", .regs = uart_regs, .nregs = R_COUNT, .flags = UAM_REGS_WHOLE,
    .reset = uart_reset_hook,
};

static size_t uart_can_receive(void *ctx);
static void   uart_receive(void *ctx, const uint8_t *buf, size_t len);

/* The console's input reaches the UART from sealing on: attaching to it delivers what the
 * console holds already. */
static void uart_seal(uam_brick *brick)
{
    uart *u = to_uart(uam_device_of(brick));
    uam_chardev_set_frontend(u->cd, uart_can_receive, uart_receive, u);
}

static void uart_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    uart *u = to_uart(d);
    uam_chardev_set_frontend(u->cd, NULL, NULL, NULL);
}

static void uart_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uart *u = to_uart(d);
    const uint8_t regs[] = { u->ier, u->lcr, u->mcr, u->scr, u->fcr, u->dll, u->dlm };
    uam_state_put_bytes(w, regs, sizeof(regs));
    uam_state_put_bool(w, u->thr_pending);
    /* The receive FIFO, oldest byte first. */
    uint8_t fifo[RX_CAP];
    for (unsigned i = 0; i < u->rx_count; i++)
        fifo[i] = u->rx[(u->rx_head + i) % RX_CAP];
    uam_state_put_u32(w, u->rx_count);
    uam_state_put_bytes(w, fifo, u->rx_count);
    uam_state_put_signal(w, &u->irq);
}

static void uart_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    uart *u = to_uart(d);
    uint8_t regs[7];
    uam_state_get_bytes(r, regs, sizeof(regs));
    u->ier = regs[0]; u->lcr = regs[1]; u->mcr = regs[2]; u->scr = regs[3];
    u->fcr = regs[4]; u->dll = regs[5]; u->dlm = regs[6];
    u->thr_pending = uam_state_get_bool(r);
    uint32_t n = uam_state_get_u32(r);
    if (n > RX_CAP)
        uam_state_fail(r, "receive FIFO holds %u bytes, more than its %u", (unsigned)n, RX_CAP);
    if (!uam_state_ok(r))
        return;
    uam_state_get_bytes(r, u->rx, n);
    u->rx_head = 0;
    u->rx_count = n;
    uam_state_get_signal(r, &u->irq);
    uam_chardev_accept_input(u->cd);   /* the FIFO's free space changed */
}

static void uart_describe(uam_brick *brick, void (*line)(void *ctx, const char *text), void *ctx)
{
    uam_device *d = uam_device_of(brick);
    const uart *u = to_uart(d);
    char t[160];
    snprintf(t, sizeof(t), "ier=0x%02x lcr=0x%02x mcr=0x%02x fcr=0x%02x scr=0x%02x divisor=%u",
             u->ier, u->lcr, u->mcr, u->fcr, u->scr, (unsigned)u->dll | (unsigned)u->dlm << 8);
    line(ctx, t);
    snprintf(t, sizeof(t), "receive fifo: %u of %u bytes; transmit-empty interrupt %s",
             u->rx_count, (unsigned)RX_CAP, u->thr_pending ? "latched" : "not latched");
    line(ctx, t);
    snprintf(t, sizeof(t), "interrupts enabled: %s%s%s%s",
             u->ier & 1 ? "rx-data " : "", u->ier & 2 ? "tx-empty " : "",
             u->ier & 4 ? "line-status " : "", (u->ier & 7) ? "" : "none");
    line(ctx, t);
}

static const uam_device_ops uart_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "16550a-uart", .seal = uart_seal,
               .reset = uam_regs_reset,
               .save = uart_save, .restore = uart_restore, .describe = uart_describe,
               .destroy = uart_destroy },
    .read = uart_read, .write = uam_regs_write, .peek = uam_regs_peek,
    .regs = uam_regs_view,
};
static const uam_device_ops uart_be_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "16550a-uart", .seal = uart_seal,
               .reset = uam_regs_reset,
               .save = uart_save, .restore = uart_restore, .describe = uart_describe,
               .destroy = uart_destroy },
    .endian = UAM_ACC_BE,
    .read = uart_read, .write = uam_regs_write, .peek = uam_regs_peek,
    .regs = uam_regs_view,
};

static size_t uart_can_receive(void *ctx)
{
    uart *u = ctx;
    return RX_CAP - u->rx_count;
}

static void uart_receive(void *ctx, const uint8_t *buf, size_t len)
{
    uam_uart16550_feed(&((uart *)ctx)->rd.dev, buf, len);
}

uam_device *uam_uart16550_create(uam_machine *m, const char *name, uam_chardev *cd)
{
    return uam_uart16550_create_cfg(m, name, cd, NULL);
}

uam_device *uam_uart16550_create_cfg(uam_machine *m, const char *name, uam_chardev *cd,
                                     const uam_uart16550_cfg *cfg)
{
    const uam_uart16550_cfg none = { 0 };
    if (!cfg)
        cfg = &none;
    if ((UAM_UART16550_REGS << cfg->reg_shift) > UAM_UART16550_SIZE) {
        uam_log(UAM_LOG_ERROR, "uart16550", "%s: reg_shift %u does not fit (0..5)",
                name ? name : "", cfg->reg_shift);
        return NULL;
    }
    uart *u = uam_reg_device_new(m, name, sizeof(*u),
                                 cfg->endian == UAM_ACC_BE ? &uart_be_ops : &uart_ops,
                                 &uart_table);
    if (!u)
        return NULL;
    /* What a new UART is: its layout, its chardev (attached at sealing), its line. */
    uam_reg_device_set_slots(&u->rd, cfg->reg_shift);
    u->cd = cd;
    uam_signal_init(&u->irq);
    uam_line_out(&u->rd.dev.brick, "irq", &u->irq);
    return &u->rd.dev;
}

size_t uam_uart16550_feed(uam_device *d, const void *data, size_t len)
{
    uart *u = to_uart(d);
    const uint8_t *p = data;
    size_t n = 0;
    while (n < len && u->rx_count < RX_CAP) {
        u->rx[(u->rx_head + u->rx_count) % RX_CAP] = p[n++];
        u->rx_count++;
    }
    update_irq(u);
    return n;
}

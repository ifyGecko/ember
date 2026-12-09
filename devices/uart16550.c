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
    uam_device dev;
    unsigned   shift;         /* reg_shift */
    uam_chardev *cd;
    uam_signal irq;
    uint8_t    ier, lcr, mcr, scr, fcr, dll, dlm;
    bool       thr_pending;   /* THR-empty interrupt condition latched */
    uint8_t    rx[RX_CAP];
    unsigned   rx_head, rx_count;
} uart;

static uart *to_uart(uam_device *d) { return UAM_CONTAINER_OF(d, uart, dev); }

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

/* With registers 2^shift bytes apart, each fills a slot that wide whose least
 * significant byte (in the device's byte order) holds it: the register an access
 * reaches, or -1 when the access misses that byte (reads 0, writes nothing). */
static int reg_of(const uart *u, uint64_t off, unsigned size)
{
    if (!u->shift)
        return (int)off;
    const uint64_t w = UINT64_C(1) << u->shift, at = off & (w - 1);
    bool hit = uam_device_ops_of(&u->dev)->endian == UAM_ACC_BE ? at + size == w : at == 0;
    return hit ? (int)(off >> u->shift) : -1;
}

static uam_status uart_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uart *u = to_uart(d);
    *val = 0;
    switch (reg_of(u, off, size)) {
    case 0:
        if (u->lcr & LCR_DLAB) {
            *val = u->dll;
        } else if (u->rx_count) {
            *val = u->rx[u->rx_head];
            u->rx_head = (u->rx_head + 1) % RX_CAP;
            u->rx_count--;
            uam_chardev_accept_input(u->cd); /* room for more host input */
        } else {
            *val = 0;
        }
        break;
    case 1: *val = (u->lcr & LCR_DLAB) ? u->dlm : u->ier; break;
    case 2: {
        uint8_t v = iir(u);
        if ((v & 0x0F) == IIR_THRI)
            u->thr_pending = false; /* reading IIR acknowledges THRE */
        *val = v;
        break;
    }
    case 3: *val = u->lcr; break;
    case 4: *val = u->mcr; break;
    case 5: *val = LSR_THRE | LSR_TEMT | (u->rx_count ? LSR_DR : 0); break;
    case 6: *val = 0xB0; break; /* CTS, DSR, DCD asserted */
    case 7: *val = u->scr; break;
    default: *val = 0; break;
    }
    update_irq(u);
    return UAM_OK;
}

static uam_status uart_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    uart *u = to_uart(d);
    uint8_t b = (uint8_t)v;
    switch (reg_of(u, off, size)) {
    case 0:
        if (u->lcr & LCR_DLAB) {
            u->dll = b;
        } else {
            uam_chardev_write(u->cd, &b, 1);
            u->thr_pending = true; /* transmission completes instantly */
        }
        break;
    case 1:
        if (u->lcr & LCR_DLAB) {
            u->dlm = b;
        } else {
            uint8_t enabled = (uint8_t)(b & ~u->ier);
            u->ier = b & 0x0F;
            if (enabled & IER_THRI)
                u->thr_pending = true; /* THR is always empty */
        }
        break;
    case 2:
        u->fcr = b;
        if (b & FCR_CLRRX) {
            u->rx_count = 0;
            uam_chardev_accept_input(u->cd);
        }
        break;
    case 3: u->lcr = b; break;
    case 4: u->mcr = b; break;
    case 7: u->scr = b; break;
    default: break;
    }
    update_irq(u);
    return UAM_OK;
}

static void uart_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    uart *u = to_uart(d);
    u->ier = u->lcr = u->mcr = u->scr = u->fcr = u->dll = u->dlm = 0;
    u->thr_pending = false;
    update_irq(u);
}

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
               .reset = uart_reset,
               .save = uart_save, .restore = uart_restore, .describe = uart_describe,
               .destroy = uart_destroy },
    .read = uart_read,
    .write = uart_write,
};
static const uam_device_ops uart_be_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "16550a-uart", .seal = uart_seal,
               .reset = uart_reset,
               .save = uart_save, .restore = uart_restore, .describe = uart_describe,
               .destroy = uart_destroy },
    .endian = UAM_ACC_BE,
    .read = uart_read,
    .write = uart_write,
};

static size_t uart_can_receive(void *ctx)
{
    uart *u = ctx;
    return RX_CAP - u->rx_count;
}

static void uart_receive(void *ctx, const uint8_t *buf, size_t len)
{
    uam_uart16550_feed(&((uart *)ctx)->dev, buf, len);
}

/* What a new UART is: its layout, its chardev (attached at sealing), its line. */
static uam_device *uart_setup(uart *u, uam_chardev *cd, const uam_uart16550_cfg *cfg)
{
    u->shift = cfg->reg_shift;
    u->cd = cd;
    uam_signal_init(&u->irq);
    uam_line_out(&u->dev.brick, "irq", &u->irq);
    return &u->dev;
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
    uart *u = uam_device_new(m, name, sizeof(*u), cfg->endian == UAM_ACC_BE ? &uart_be_ops : &uart_ops);
    return u ? uart_setup(u, cd, cfg) : NULL;
}

uam_signal *uam_uart16550_irq_line(uam_device *d) { return &to_uart(d)->irq; }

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

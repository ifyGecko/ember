/*
 * regs_mini_uart.h - A UART in miniature, twice: as a register table (mt_*) and as a
 * hand-written switch (mh_*), with the same state (mu). test_regs.c checks the two agree
 * access for access; tests/bench/regbench.c times them against each other. Offset 0 is
 * a chain of three (DLL when LCR.DLAB, RBR read, THR write), offset 5 a pure read
 * callback alone (LSR).
 */
#ifndef UAM_TESTS_REGS_MINI_UART_H
#define UAM_TESTS_REGS_MINI_UART_H

#include <string.h>

#include "uam/regs.h"

typedef struct mu {
    uam_reg_device rd;   /* the hand twin uses only rd.dev */
    uint8_t  ier, lcr, dll, dlm, scr, thr_pending, n, last_thr;
    uint8_t  fifo[16];
    uam_signal irq;
    unsigned shift;
} mu;

static inline void mu_update(mu *u)
{
    uam_signal_set(&u->irq, ((u->ier & 1) && u->n) || ((u->ier & 2) && u->thr_pending));
}

static inline uint8_t mu_pop(mu *u)
{
    if (!u->n)
        return 0;
    const uint8_t c = u->fifo[0];
    memmove(u->fifo, u->fifo + 1, --u->n);
    return c;
}

static inline uint8_t mu_iir(const mu *u)
{
    if ((u->ier & 2) && u->thr_pending)
        return 0x02;
    if ((u->ier & 1) && u->n)
        return 0x04;
    return 0x01;
}

static inline uint8_t mu_lsr(const mu *u)
{
    return (uint8_t)(0x60 | (u->n ? 1 : 0));
}

static uam_status mt_rbr(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = mu_pop((mu *)rd);
    return UAM_OK;
}

static uam_status mt_thr(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                         uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    ((mu *)rd)->last_thr = (uint8_t)val;
    ((mu *)rd)->thr_pending = 1;
    return UAM_OK;
}

static uam_status mt_iir(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    mu *u = (mu *)rd;
    *v = mu_iir(u);
    if (*v == 0x02)
        u->thr_pending = 0;
    return UAM_OK;
}

static uam_status mt_iir_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = mu_iir((mu *)rd);
    return UAM_OK;
}

static uam_status mt_fcr(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                         uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    if (val & 2)
        ((mu *)rd)->n = 0;
    return UAM_OK;
}

static uam_status mt_lsr(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = mu_lsr((mu *)rd);
    return UAM_OK;
}

static void mt_after(uam_reg_device *rd, bool write)
{
    (void)write;
    mu_update((mu *)rd);
}

static const uam_field mt_lsr_fields[] = { { "DR", 0, 1 }, { "THRE", 5, 1 }, { "TEMT", 6, 1 } };
static const uam_reg mt_regs[] = {
    { .name = "DLL", .off = 0, .width = 1, .flags = UAM_REG_COND, UAM_REG_AT(mu, dll),
      UAM_REG_COND_AT(mu, lcr, 0x80, 0x80), .wmask = 0xFF },
    { .name = "RBR", .off = 0, .width = 1, .flags = UAM_REG_RD, .read = mt_rbr },
    { .name = "THR", .off = 0, .width = 1, .flags = UAM_REG_WR, .write = mt_thr },
    { .name = "DLM", .off = 1, .width = 1, .flags = UAM_REG_COND, UAM_REG_AT(mu, dlm),
      UAM_REG_COND_AT(mu, lcr, 0x80, 0x80), .wmask = 0xFF },
    { .name = "IER", .off = 1, .width = 1, UAM_REG_AT(mu, ier), .wmask = 0x0F },
    { .name = "IIR", .off = 2, .width = 1, .flags = UAM_REG_RD, .read = mt_iir,
      .peek = mt_iir_peek },
    { .name = "FCR", .off = 2, .width = 1, .flags = UAM_REG_WR, .write = mt_fcr },
    { .name = "LCR", .off = 3, .width = 1, UAM_REG_AT(mu, lcr), .wmask = 0xFF },
    { .name = "LSR", .off = 5, .width = 1, .flags = UAM_REG_PURE, .read = mt_lsr,
      .fields = mt_lsr_fields, .nfields = 3 },
    { .name = "SCR", .off = 7, .width = 1, UAM_REG_AT(mu, scr), .wmask = 0xFF },
};
static const uam_save_item mt_save[] = {
    { UAM_SAVE_AT(UAM_SAVE_U8, mu, ier) }, { UAM_SAVE_AT(UAM_SAVE_U8, mu, lcr) },
    { UAM_SAVE_AT(UAM_SAVE_U8, mu, dll) }, { UAM_SAVE_AT(UAM_SAVE_U8, mu, dlm) },
    { UAM_SAVE_AT(UAM_SAVE_U8, mu, scr) }, { UAM_SAVE_AT(UAM_SAVE_U8, mu, thr_pending) },
    { UAM_SAVE_AT(UAM_SAVE_U8, mu, n) }, { UAM_SAVE_AT(UAM_SAVE_BYTES, mu, fifo), .len = 16 },
    { UAM_SAVE_AT(UAM_SAVE_SIGNAL, mu, irq) },
};
static const uam_reg_table mt_table = { .name = "mini-uart", .regs = mt_regs, .nregs = 10,
                                        .flags = UAM_REGS_WHOLE, .after = mt_after,
                                        .save = mt_save, .nsave = 9 };
static const uam_device_ops mt_ops_le = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "mini-uart", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore, .describe = uam_regs_describe },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};
static const uam_device_ops mt_ops_be = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "mini-uart", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore, .describe = uam_regs_describe },
    .endian = UAM_ACC_BE,
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static inline mu *MH(uam_device *d) { return (mu *)(void *)d; }

static inline int mh_reg(const mu *u, uint64_t off, unsigned size)
{
    if (!u->shift)
        return (int)off;
    const uint64_t w = UINT64_C(1) << u->shift, at = off & (w - 1);
    const bool hit = uam_device_ops_of(&u->rd.dev)->endian == UAM_ACC_BE ? at + size == w : at == 0;
    return hit ? (int)(off >> u->shift) : -1;
}

static uam_status mh_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    mu *u = MH(d);
    const bool dlab = u->lcr & 0x80;
    uint64_t v = 0;
    switch (mh_reg(u, off, size)) {
    case 0: v = dlab ? u->dll : mu_pop(u); break;
    case 1: v = dlab ? u->dlm : u->ier; break;
    case 2: v = mu_iir(u); if (v == 0x02) u->thr_pending = 0; break;
    case 3: v = u->lcr; break;
    case 5: v = mu_lsr(u); break;
    case 7: v = u->scr; break;
    default: break;
    }
    *val = v & uam_mask(8 * size);
    mu_update(u);
    return UAM_OK;
}

static uam_status mh_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    mu *u = MH(d);
    const bool dlab = u->lcr & 0x80;
    const uint8_t b = (uint8_t)val;
    switch (mh_reg(u, off, size)) {
    case 0: if (dlab) u->dll = b; else u->last_thr = b, u->thr_pending = 1; break;
    case 1: if (dlab) u->dlm = b; else u->ier = b & 0x0F; break;
    case 2: if (b & 2) u->n = 0; break;
    case 3: u->lcr = b; break;
    case 7: u->scr = b; break;
    default: break;
    }
    mu_update(u);
    return UAM_OK;
}

static void mh_save(uam_brick *b, uam_state_writer *w)
{
    const mu *u = (const mu *)(const void *)uam_device_of(b);
    uam_state_put_u8(w, u->ier);
    uam_state_put_u8(w, u->lcr);
    uam_state_put_u8(w, u->dll);
    uam_state_put_u8(w, u->dlm);
    uam_state_put_u8(w, u->scr);
    uam_state_put_u8(w, u->thr_pending);
    uam_state_put_u8(w, u->n);
    uam_state_put_bytes(w, u->fifo, 16);
    uam_state_put_signal(w, &u->irq);
}

static void mh_restore(uam_brick *b, uam_state_reader *r)
{
    mu *u = (mu *)(void *)uam_device_of(b);
    u->ier = uam_state_get_u8(r);
    u->lcr = uam_state_get_u8(r);
    u->dll = uam_state_get_u8(r);
    u->dlm = uam_state_get_u8(r);
    u->scr = uam_state_get_u8(r);
    u->thr_pending = uam_state_get_u8(r);
    u->n = uam_state_get_u8(r);
    uam_state_get_bytes(r, u->fifo, 16);
    uam_state_get_signal(r, &u->irq);
}

static void mh_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mu *u = (mu *)(void *)uam_device_of(b);
    u->ier = u->lcr = u->dll = u->dlm = u->scr = 0;
}

static const uam_device_ops mh_ops_le = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "mini-uart-hand", .reset = mh_reset,
               .save = mh_save, .restore = mh_restore },
    .read = mh_read, .write = mh_write,
};
static const uam_device_ops mh_ops_be = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "mini-uart-hand", .reset = mh_reset,
               .save = mh_save, .restore = mh_restore },
    .endian = UAM_ACC_BE, .read = mh_read, .write = mh_write,
};

static inline void mu_push(mu *u, uint8_t c)
{
    if (u->n < 16)
        u->fifo[u->n++] = c;
}

#endif /* UAM_TESTS_REGS_MINI_UART_H */

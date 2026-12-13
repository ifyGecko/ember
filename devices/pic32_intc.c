/*
 * pic32_intc.c - PIC32-style vectored interrupt controller (uam/dev/pic32_intc.h).
 *
 * The controller recomputes its request after every change of a flag, enable,
 * priority, offset or mode bit, and tells the processor (the port "eic") only
 * when the request changes. There is no acknowledge: the processor raises
 * Status.IPL in the handler, and software clears the flag.
 *
 * The registers are a table (uam/regs.h) built for each controller from one of its two
 * layouts (fixed vector offsets; variable offsets with PRISS and OFFx), its counts the
 * configuration's: reset, the register listing and the names tools show come from it.
 * Every access is served by the device's own ops in front of it (a handler clears its
 * flag through IFSxCLR, a driver sets IECxSET, dispatch reads INTSTAT), and a debugger's
 * read is that same read (it has no side effects): a narrow read of a register's upper
 * bytes, or of a CLR, SET or INV word, reads 0 there, which byte lanes would not give.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/access.h"
#include "uam/dev/pic32_intc.h"
#include "uam/isa/mips32_port.h"
#include "uam/regs.h"

#define NREG_MAX (UAM_PIC32_INTC_MAX_IRQS / 32)
#define NO_OFFSET UAM_MIPS_EIC_NO_OFFSET

#define INTCON_MVEC (1u << 12)
#define INTCON_SS0  (1u << 16)

typedef struct pic32_intc {
    uam_reg_device rd;   /* first: a table device is a device */
    uam_reg_table *table;   /* this controller's (its layout and counts); destroy frees it */
    uam_pic32_intc_config cfg;
    uint8_t    vec_of[UAM_PIC32_INTC_MAX_IRQS];
    unsigned   nreg;                       /* IFS/IEC registers */
    uint32_t   intcon, priss, iptmr;
    uint32_t   ifs[NREG_MAX], iec[NREG_MAX], level[NREG_MAX];
    uint8_t    ipc[UAM_PIC32_INTC_MAX_IRQS];   /* [4:2] IP, [1:0] IS per vector */
    uint32_t   off[UAM_PIC32_INTC_MAX_IRQS];
    /* the request presented */
    uint32_t   ripl, vector, offset, ss, irq;
    bool       presented;
    uam_mips_port_eic_ref eic;   /* port "eic" */
} pic32_intc;

static pic32_intc *to_intc(void *d) { return UAM_CONTAINER_OF((uam_device *)d, pic32_intc, rd.dev); }

static unsigned n_vectors(const pic32_intc *c)
{
    return c->cfg.variable_offset ? c->cfg.n_irqs : c->cfg.n_vectors;
}

/* Register offsets of the two layouts. */
static uint32_t off_ifs(const pic32_intc *c) { return c->cfg.variable_offset ? 0x040u : 0x030u; }
static uint32_t off_iec(const pic32_intc *c)
{
    return c->cfg.variable_offset ? 0x0C0u : off_ifs(c) + 0x10u * c->nreg;
}
static uint32_t off_ipc(const pic32_intc *c)
{
    return c->cfg.variable_offset ? 0x140u : off_iec(c) + 0x10u * c->nreg;
}
#define OFF_OFFX 0x540u

static void recompute(pic32_intc *c)
{
    unsigned best_irq = 0, best_vec = 0, best_pri = 0, best_sub = 0;
    bool found = false;
    for (unsigned r = 0; r < c->nreg; r++) {
        uint32_t act = c->ifs[r] & c->iec[r];
        while (act) {
            unsigned bit = (unsigned)__builtin_ctz(act);
            act &= act - 1;
            unsigned irq = r * 32 + bit, vec = c->vec_of[irq];
            unsigned pri = (c->ipc[vec] >> 2) & 7, sub = c->ipc[vec] & 3;
            if (!pri)
                continue;
            if (!found || pri > best_pri || (pri == best_pri && sub > best_sub)
                || (pri == best_pri && sub == best_sub && vec < best_vec)) {
                found = true;
                best_irq = irq;
                best_vec = vec;
                best_pri = pri;
                best_sub = sub;
            }
        }
    }
    bool mvec = c->intcon & INTCON_MVEC;
    uint32_t ripl = found ? best_pri : 0, vector = 0, offset = NO_OFFSET, ss = 0;
    if (found) {
        if (mvec) {
            vector = best_vec;
            if (c->cfg.variable_offset) {
                offset = c->off[best_vec] & 0x3FFFEu;
                ss = (c->priss >> (4 * best_pri)) & 0xFu;
            } else {
                ss = c->cfg.srs_priority && best_pri == c->cfg.srs_priority ? 1 : 0;
            }
        } else {
            ss = c->cfg.variable_offset ? (c->priss & 1u) : (c->intcon & INTCON_SS0) ? 1u : 0u;
        }
    }
    c->irq = best_irq;
    if (c->presented && ripl == c->ripl && vector == c->vector && offset == c->offset && ss == c->ss)
        return;
    c->presented = true;
    c->ripl = ripl;
    c->vector = vector;
    c->offset = offset;
    c->ss = ss;
    if (uam_port_joined(&c->eic.ref))
        uam_mips_call_eic(&c->eic, ripl, vector, offset, ss);
}

static void source_input(void *intc, unsigned irq, int level)
{
    pic32_intc *c = to_intc(intc);
    if (irq >= c->cfg.n_irqs)
        return;
    uint32_t m = 1u << (irq % 32);
    if (level) {
        c->level[irq / 32] |= m;
        c->ifs[irq / 32] |= m;
    } else {
        c->level[irq / 32] &= ~m;
    }
    recompute(c);
}

/* The value of the register at `reg` (a 16-byte aligned offset), and a pointer
 * to it for writes (NULL if read-only or absent). */
static uint32_t *reg_ptr(pic32_intc *c, uint32_t reg, uint32_t *val, uint32_t *wmask)
{
    *val = 0;
    *wmask = 0;
    bool vo = c->cfg.variable_offset;
    if (reg == 0x000) {
        *val = c->intcon;
        *wmask = INTCON_MVEC | (7u << 8) | 0x1Fu | (vo ? 0 : INTCON_SS0);
        return &c->intcon;
    }
    if (vo && reg == 0x010) {
        *val = c->priss;
        *wmask = 0xFFFFFFF1u;
        return &c->priss;
    }
    if (reg == (vo ? 0x020u : 0x010u)) {     /* INTSTAT */
        /* the pending request, whatever is presented (single-vector mode presents
         * vector 0): SIRQ is its source, VEC its vector */
        *val = c->ripl ? (c->ripl << 8) | (vo ? (c->irq & 0xFFu) : (c->vec_of[c->irq] & 0x3Fu)) : 0;
        return NULL;
    }
    if (reg == (vo ? 0x030u : 0x020u)) {
        *val = c->iptmr;
        *wmask = 0xFFFFFFFFu;
        return &c->iptmr;
    }
    if (reg >= off_ifs(c) && reg < off_ifs(c) + 0x10u * c->nreg) {
        unsigned k = (reg - off_ifs(c)) / 0x10u;
        *val = c->ifs[k];
        *wmask = 0xFFFFFFFFu;
        return &c->ifs[k];
    }
    if (reg >= off_iec(c) && reg < off_iec(c) + 0x10u * c->nreg) {
        unsigned k = (reg - off_iec(c)) / 0x10u;
        *val = c->iec[k];
        *wmask = 0xFFFFFFFFu;
        return &c->iec[k];
    }
    return NULL;
}

static unsigned ipc_regs(const pic32_intc *c) { return (n_vectors(c) + 3) / 4; }

static uam_status intc_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    pic32_intc *c = to_intc(d);
    uint32_t v = 0, wm;
    (void)size;
    if (c->cfg.variable_offset && off >= OFF_OFFX) {
        uint64_t n = (off - OFF_OFFX) / 4;
        v = n < n_vectors(c) ? c->off[n] : 0;
    } else if (off >= off_ipc(c) && off < off_ipc(c) + 0x10u * ipc_regs(c)) {
        if ((off & 0xF) == 0) {
            unsigned n = (unsigned)(off - off_ipc(c)) / 0x10u * 4;
            for (unsigned k = 0; k < 4 && n + k < n_vectors(c); k++)
                v |= (uint32_t)c->ipc[n + k] << (8 * k);
        }
    } else if ((off & 0xF) == 0) {
        reg_ptr(c, (uint32_t)off, &v, &wm);
    }
    *val = v >> (8 * (off & 3));
    return UAM_OK;
}

static uint32_t apply(uint32_t old, uint32_t v, unsigned alias)
{
    switch (alias) {
    case 0x0: return v;
    case 0x4: return old & ~v;   /* CLR */
    case 0x8: return old | v;    /* SET */
    default:  return old ^ v;    /* INV */
    }
}

static uam_status intc_write(uam_device *d, uint64_t off, unsigned size, uint64_t v64)
{
    pic32_intc *c = to_intc(d);
    uint32_t v = (uint32_t)v64;
    if (size < 4)
        v <<= 8 * (off & 3);   /* a byte or halfword store lands in its lane */
    uint32_t reg = (uint32_t)off & ~0xFu;
    unsigned alias = (unsigned)off & 0xCu;
    if (c->cfg.variable_offset && off >= OFF_OFFX) {
        uint64_t n = (off - OFF_OFFX) / 4;
        if (n < n_vectors(c))
            c->off[n] = v & 0x3FFFEu;
    } else if (reg >= off_ipc(c) && reg < off_ipc(c) + 0x10u * ipc_regs(c)) {
        unsigned n = (reg - off_ipc(c)) / 0x10u * 4;
        uint32_t old = 0;
        for (unsigned k = 0; k < 4 && n + k < n_vectors(c); k++)
            old |= (uint32_t)c->ipc[n + k] << (8 * k);
        uint32_t nv = apply(old, v, alias) & 0x1F1F1F1Fu;
        for (unsigned k = 0; k < 4 && n + k < n_vectors(c); k++)
            c->ipc[n + k] = (uint8_t)(nv >> (8 * k));
    } else {
        uint32_t cur, wm;
        uint32_t *p = reg_ptr(c, reg, &cur, &wm);
        if (p)
            *p = (cur & ~wm) | (apply(cur, v, alias) & wm);
        /* a source still requesting keeps its flag */
        for (unsigned k = 0; k < c->nreg; k++)
            c->ifs[k] |= c->level[k];
    }
    recompute(c);
    return UAM_OK;
}

static uam_status intc_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    return intc_read(d, off, size, val);
}

/* ---- the table ----------------------------------------------------------- */

static pic32_intc *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, pic32_intc, rd); }

static uam_status intstat_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    uint32_t v, wm;
    pic32_intc *c = of_rd(rd);
    reg_ptr(c, c->cfg.variable_offset ? 0x020u : 0x010u, &v, &wm);
    *val = v;
    return UAM_OK;
}

/* IPCx: the priority and subpriority bytes of vectors 4x..4x+3. */
static uam_status ipc_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r;
    const pic32_intc *c = of_rd(rd);
    uint32_t v = 0;
    for (unsigned k = 0; k < 4 && 4 * i + k < n_vectors(c); k++)
        v |= (uint32_t)c->ipc[4 * i + k] << (8 * k);
    *val = v;
    return UAM_OK;
}

static const uam_field intcon_fields[] = {
    { "INT0EP", 0, 1 }, { "INT1EP", 1, 1 }, { "INT2EP", 2, 1 }, { "INT3EP", 3, 1 },
    { "INT4EP", 4, 1 }, { "TPC", 8, 3 }, { "MVEC", 12, 1 }, { "SS0", 16, 1 },
};
static const uam_field intcon_vo_fields[] = {
    { "INT0EP", 0, 1 }, { "INT1EP", 1, 1 }, { "INT2EP", 2, 1 }, { "INT3EP", 3, 1 },
    { "INT4EP", 4, 1 }, { "TPC", 8, 3 }, { "MVEC", 12, 1 },
};
static const uam_field priss_fields[] = {
    { "SS0", 0, 1 }, { "PRI1SS", 4, 4 }, { "PRI2SS", 8, 4 }, { "PRI3SS", 12, 4 },
    { "PRI4SS", 16, 4 }, { "PRI5SS", 20, 4 }, { "PRI6SS", 24, 4 }, { "PRI7SS", 28, 4 },
};
static const uam_field intstat_fields[] = { { "VEC", 0, 6 }, { "SRIPL", 8, 3 } };
static const uam_field intstat_vo_fields[] = { { "SIRQ", 0, 8 }, { "SRIPL", 8, 3 } };
static const uam_field ipc_fields[] = {
    { "IS0", 0, 2 }, { "IP0", 2, 3 }, { "IS1", 8, 2 }, { "IP1", 10, 3 },
    { "IS2", 16, 2 }, { "IP2", 18, 3 }, { "IS3", 24, 2 }, { "IP3", 26, 3 },
};

#define INTCON_WMASK (INTCON_MVEC | (7u << 8) | 0x1Fu)

/* A register with storage and its CLR, SET and INV words: `k` is the register's index in
 * the table, its three aliases follow it. */
#define ALIASED(nm, o, k, ...) \
    { .name = nm, .off = (o), .width = 4, __VA_ARGS__ }, \
    { .name = nm "CLR", .off = (o) + 4, .width = 4, .flags = UAM_REG_WR | UAM_REG_ALIAS_CLR, \
      .alias = (k), .stride = 0x10 }, \
    { .name = nm "SET", .off = (o) + 8, .width = 4, .flags = UAM_REG_WR | UAM_REG_ALIAS_SET, \
      .alias = (k), .stride = 0x10 }, \
    { .name = nm "INV", .off = (o) + 0xC, .width = 4, .flags = UAM_REG_WR | UAM_REG_ALIAS_INV, \
      .alias = (k), .stride = 0x10 }
/* A register the device computes, and its three words that a write leaves. */
#define WORDS(nm, o, ...) \
    { .name = nm, .off = (o), .width = 4, .flags = UAM_REG_PURE, __VA_ARGS__ }, \
    { .name = nm "CLR", .off = (o) + 4, .width = 4, .flags = UAM_REG_WR, .stride = 0x10 }, \
    { .name = nm "SET", .off = (o) + 8, .width = 4, .flags = UAM_REG_WR, .stride = 0x10 }, \
    { .name = nm "INV", .off = (o) + 0xC, .width = 4, .flags = UAM_REG_WR, .stride = 0x10 }

/* The fixed-offset layout. IEC and IPC follow the IFS registers, their offsets and the
 * arrays' counts the controller's (table_new). Reset: everything 0; IFS is the inputs'
 * levels again (intc_reset_hook). */
enum { FX_INTCON = 0, FX_INTSTAT = 4, FX_IPTMR = 8, FX_IFS = 12, FX_IEC = 16, FX_IPC = 20,
       FX_N = 24 };
static const uam_reg fixed_regs[] = {
    ALIASED("INTCON", 0x000, FX_INTCON, UAM_REG_AT(pic32_intc, intcon),
            .wmask = INTCON_WMASK | INTCON_SS0, .fields = intcon_fields, .nfields = 8),
    WORDS("INTSTAT", 0x010, .read = intstat_read, .fields = intstat_fields, .nfields = 2),
    ALIASED("IPTMR", 0x020, FX_IPTMR, UAM_REG_AT(pic32_intc, iptmr), .wmask = 0xFFFFFFFFu),
    ALIASED("IFS", 0x030, FX_IFS, UAM_REG_ARRAY_AT(pic32_intc, ifs), .stride = 0x10,
            .wmask = 0xFFFFFFFFu, .flags = UAM_REG_KEEP),
    ALIASED("IEC", 0, FX_IEC, UAM_REG_ARRAY_AT(pic32_intc, iec), .stride = 0x10,
            .wmask = 0xFFFFFFFFu),
    WORDS("IPC", 0, .stride = 0x10, .read = ipc_read, .fields = ipc_fields, .nfields = 8),
};

/* The variable-offset layout: PRISS after INTCON, the arrays at fixed places, OFFx. */
enum { VO_INTCON = 0, VO_PRISS = 4, VO_INTSTAT = 8, VO_IPTMR = 12, VO_IFS = 16, VO_IEC = 20,
       VO_IPC = 24, VO_OFF = 28, VO_N = 29 };
static const uam_reg vo_regs[] = {
    ALIASED("INTCON", 0x000, VO_INTCON, UAM_REG_AT(pic32_intc, intcon), .wmask = INTCON_WMASK,
            .fields = intcon_vo_fields, .nfields = 7),
    ALIASED("PRISS", 0x010, VO_PRISS, UAM_REG_AT(pic32_intc, priss), .wmask = 0xFFFFFFF1u,
            .fields = priss_fields, .nfields = 8),
    WORDS("INTSTAT", 0x020, .read = intstat_read, .fields = intstat_vo_fields, .nfields = 2),
    ALIASED("IPTMR", 0x030, VO_IPTMR, UAM_REG_AT(pic32_intc, iptmr), .wmask = 0xFFFFFFFFu),
    ALIASED("IFS", 0x040, VO_IFS, UAM_REG_ARRAY_AT(pic32_intc, ifs), .stride = 0x10,
            .wmask = 0xFFFFFFFFu, .flags = UAM_REG_KEEP),
    ALIASED("IEC", 0x0C0, VO_IEC, UAM_REG_ARRAY_AT(pic32_intc, iec), .stride = 0x10,
            .wmask = 0xFFFFFFFFu),
    WORDS("IPC", 0x140, .stride = 0x10, .read = ipc_read, .fields = ipc_fields, .nfields = 8),
    { .name = "OFF", .off = OFF_OFFX, .width = 4, .stride = 4,
      UAM_REG_ARRAY_AT(pic32_intc, off), .wmask = 0x3FFFEu },
};
#undef ALIASED
#undef WORDS

/* After the registers' reset values: the IPC bytes (no storage in the table) and, in the
 * fixed layout, PRISS and the offsets it has no registers for, all 0; inputs still high
 * request again; the request is presented anew. */
static void intc_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    pic32_intc *c = of_rd(rd);
    if (!c->cfg.variable_offset) {
        c->priss = 0;
        memset(c->off, 0, sizeof(c->off));
    }
    memset(c->ipc, 0, sizeof(c->ipc));
    memcpy(c->ifs, c->level, sizeof(c->ifs));
    c->presented = false;
    recompute(c);
}

/* The table of a controller of this configuration. NULL: no memory. */
static uam_reg_table *table_new(const uam_pic32_intc_config *cfg)
{
    const bool vo = cfg->variable_offset;
    const size_t sz = vo ? sizeof(vo_regs) : sizeof(fixed_regs);
    const unsigned nreg = cfg->n_irqs / 32, nvec = vo ? cfg->n_irqs : cfg->n_vectors;
    uam_reg_table *t = calloc(1, sizeof(*t) + sz);
    if (!t)
        return NULL;
    uam_reg *r = (uam_reg *)(t + 1);
    memcpy(r, vo ? vo_regs : fixed_regs, sz);
    const unsigned ifs = vo ? VO_IFS : FX_IFS, iec = vo ? VO_IEC : FX_IEC,
                   ipc = vo ? VO_IPC : FX_IPC;
    if (!vo) {
        for (unsigned k = 0; k < 4; k++) {
            r[iec + k].off = 0x030u + 0x10u * nreg + 4 * k;
            r[ipc + k].off = 0x030u + 0x20u * nreg + 4 * k;
        }
    }
    for (unsigned k = 0; k < 4; k++) {
        r[ifs + k].count = r[iec + k].count = (uint16_t)nreg;
        r[ipc + k].count = (uint16_t)((nvec + 3) / 4);
    }
    if (vo)
        r[VO_OFF].count = (uint16_t)nvec;
    t->name = "pic32-intc";
    t->regs = r;
    t->nregs = (uint16_t)(vo ? VO_N : FX_N);
    t->reset = intc_reset_hook;
    return t;
}

/* ---- device -------------------------------------------------------------- */

static void intc_destroy(uam_brick *brick)
{
    free(to_intc(uam_device_of(brick))->table);
}

static void intc_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    pic32_intc *c = to_intc(d);
    uam_state_put_u32(w, c->cfg.n_irqs);
    uam_state_put_u32(w, c->intcon);
    uam_state_put_u32(w, c->priss);
    uam_state_put_u32(w, c->iptmr);
    for (unsigned k = 0; k < c->nreg; k++) {
        uam_state_put_u32(w, c->ifs[k]);
        uam_state_put_u32(w, c->iec[k]);
        uam_state_put_u32(w, c->level[k]);
    }
    for (unsigned n = 0; n < n_vectors(c); n++) {
        uam_state_put_u8(w, c->ipc[n]);
        uam_state_put_u32(w, c->off[n]);
    }
    uam_state_put_u32(w, c->ripl);
    uam_state_put_u32(w, c->vector);
    uam_state_put_u32(w, c->offset);
    uam_state_put_u32(w, c->ss);
    uam_state_put_u32(w, c->irq);
    uam_state_put_bool(w, c->presented);
}

static void intc_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    pic32_intc *c = to_intc(d);
    uam_state_expect_u32(r, c->cfg.n_irqs, "PIC32 interrupt controller sources");
    if (!uam_state_ok(r))
        return;
    c->intcon = uam_state_get_u32(r);
    c->priss = uam_state_get_u32(r);
    c->iptmr = uam_state_get_u32(r);
    for (unsigned k = 0; k < c->nreg; k++) {
        c->ifs[k] = uam_state_get_u32(r);
        c->iec[k] = uam_state_get_u32(r);
        c->level[k] = uam_state_get_u32(r);
    }
    for (unsigned n = 0; n < n_vectors(c); n++) {
        c->ipc[n] = uam_state_get_u8(r);
        c->off[n] = uam_state_get_u32(r);
    }
    /* What the processor was shown; it restores its own copy. */
    c->ripl = uam_state_get_u32(r);
    c->vector = uam_state_get_u32(r);
    c->offset = uam_state_get_u32(r);
    c->ss = uam_state_get_u32(r);
    c->irq = uam_state_get_u32(r);
    c->presented = uam_state_get_bool(r);
}

static const uam_device_ops intc_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pic32,intc", .reset = uam_regs_reset,
               .save = intc_save, .restore = intc_restore, .destroy = intc_destroy,
               .describe = uam_regs_describe },
    .endian = UAM_ACC_LE,
    .read = intc_read,
    .write = intc_write,
    .peek = intc_peek,
    .regs = uam_regs_view,
};

uam_device *uam_pic32_intc_create(uam_machine *m, const char *name,
                                  const uam_pic32_intc_config *cfg)
{
    if (!cfg || !cfg->n_irqs || cfg->n_irqs % 32 || cfg->n_irqs > UAM_PIC32_INTC_MAX_IRQS
        || (!cfg->variable_offset && (!cfg->n_vectors || cfg->n_vectors > 64))) {
        uam_log(UAM_LOG_ERROR, "pic32-intc", "%s: not a configuration (interrupts a multiple of "
                "32 up to %u; fixed offsets: 1..64 vectors)", name ? name : "",
                UAM_PIC32_INTC_MAX_IRQS);
        return NULL;
    }
    /* The vector of each interrupt first, so that only a whole controller is placed. */
    const unsigned nvec = cfg->variable_offset ? cfg->n_irqs : cfg->n_vectors;
    uint8_t vec_of[UAM_PIC32_INTC_MAX_IRQS];
    for (unsigned i = 0; i < cfg->n_irqs; i++) {
        unsigned v = cfg->variable_offset ? i : cfg->irq_vector ? cfg->irq_vector[i] : i % cfg->n_vectors;
        if (v >= nvec) {
            uam_log(UAM_LOG_ERROR, "pic32-intc", "%s: interrupt %u has vector %u (0..%u)",
                    name ? name : "", i, v, nvec - 1);
            return NULL;
        }
        vec_of[i] = (uint8_t)v;
    }
    uam_reg_table *t = table_new(cfg);
    pic32_intc *c = t ? uam_reg_device_new(m, name, sizeof(*c), &intc_ops, t) : NULL;
    if (!c) {
        free(t);
        return NULL;
    }
    c->table = t;
    c->cfg = *cfg;
    c->cfg.irq_vector = NULL;   /* copied below */
    c->nreg = cfg->n_irqs / 32;
    memcpy(c->vec_of, vec_of, cfg->n_irqs);
    c->offset = NO_OFFSET;
    uam_line_ins(&c->rd.dev.brick, "in", source_input, &c->rd.dev, 0, cfg->n_irqs);
    uam_mips_need_eic(&c->rd.dev.brick, "eic", &c->eic, 0);
    return &c->rd.dev;
}

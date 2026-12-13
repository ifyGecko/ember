/*
 * regs_names.c - Register tables for tools (uam/regs.h): the `regs` op of a table device,
 * register names, the register listing and the default describe. Everything here reads a
 * view and never writes; it walks the table itself (tools are on no hot path, and a
 * names-only table has no index), and uses nothing of the table engine (regs.c).
 */
#include <stdio.h>
#include <string.h>

#include "uam/regs.h"

#include "regs_int.h"

bool uam_regs_view(const uam_device *d, uam_reg_view *v)
{
    const uam_reg_device *rd = (const uam_reg_device *)(const void *)d;
    v->table = rd->table;
    v->base = rd->base;
    v->slot_shift = rd->slot_shift;
    return true;
}

static bool view_of(const uam_device *d, uam_reg_view *v)
{
    const uam_device_ops *o = d ? uam_device_ops_of(d) : NULL;
    if (!o || !o->regs)
        return false;
    memset(v, 0, sizeof(*v));
    return o->regs(d, v) && v->table && v->table->regs && v->table->nregs;
}

static unsigned dir_of(const uam_reg *r)
{
    const unsigned d = r->flags & (UAM_REG_RD | UAM_REG_WR);
    return d ? d : UAM_REG_RD | UAM_REG_WR;
}

/* An entry that serves several instances shows its index. */
static bool indexed(const uam_reg *r)
{
    return regs_count(r) > 1;
}

/* NAME, or NAME[i] with the index before the first '.' ("RTE.hi": "RTE[3].hi"). */
static void put_name(char *buf, size_t n, const uam_reg *r, const char *index)
{
    const char *name = r->name ? r->name : "?";
    const char *dot = strchr(name, '.');
    if (!index)
        snprintf(buf, n, "%s", name);
    else if (dot)
        snprintf(buf, n, "%.*s[%s]%s", (int)(dot - name), name, index, dot);
    else
        snprintf(buf, n, "%s[%s]", name, index);
}

static void put_inst(char *buf, size_t n, const uam_reg *r, unsigned i)
{
    char ix[16];
    snprintf(ix, sizeof(ix), "%u", i);
    put_name(buf, n, r, indexed(r) ? ix : NULL);
}

/* The entry of t an access at table offset x reaches for dir (UAM_REG_RD / _WR), and its
 * instance; NULL: none. In a window's table x is the index value. */
static const uam_reg *find_in(const uam_reg_table *t, bool inner, const void *base, uint64_t x,
                              unsigned dir, unsigned *i)
{
    for (unsigned e = 0; e < t->nregs; e++) {
        const uam_reg *r = &t->regs[e];
        const bool bank = r->flags & UAM_REG_BANK;
        const uint64_t gw = inner ? 1 : r->width, gc = bank ? 1 : regs_count(r);
        const uint64_t gs = gc > 1 ? r->stride : 0;
        if (x < r->off)
            continue;
        const uint64_t k = gs ? (x - r->off) / gs : 0;
        if (k >= gc || x >= r->off + k * gs + gw)
            continue;
        if (!(dir_of(r) & dir))
            continue;
        if ((r->flags & UAM_REG_COND) && !regs_cond_holds(base, &r->cond))
            continue;
        if (bank) {
            if (!base)
                return NULL;
            const uint64_t sel = regs_load((const char *)base + r->bank.at, r->bank.width)
                               & r->bank.mask;
            if (sel >= regs_count(r))
                return NULL;
            *i = (unsigned)sel;
        } else {
            *i = (unsigned)k;
        }
        return r;
    }
    return NULL;
}

const char *uam_device_reg_name(const uam_device *d, uint64_t off, bool write, char *buf,
                                size_t n)
{
    uam_reg_view v;
    if (!view_of(d, &v))
        return NULL;
    const unsigned dir = write ? UAM_REG_WR : UAM_REG_RD;
    if (v.slot_shift) {
        /* A slot's register is reached only by an access that ends at the slot's least
         * significant byte (17.6): at its first byte (little-endian), or ending at its
         * last (big-endian; an access of 1, 2, 4 or 8 bytes). Other lanes name nothing. */
        const uint64_t w = UINT64_C(1) << v.slot_shift, at = off & (w - 1), rem = w - at;
        const bool be = uam_device_ops_of(d)->endian & UAM_ACC_BE;
        if (be ? (rem & (rem - 1)) || rem > 8 : at != 0)
            return NULL;
    }
    const uint64_t x = v.slot_shift ? off >> v.slot_shift : off;
    unsigned i = 0;
    const uam_reg *r = find_in(v.table, false, v.base, x, dir, &i);
    if (!r)
        return NULL;
    char outer[96];
    put_inst(outer, sizeof(outer), r, i);
    if (!(r->flags & UAM_REG_WINDOW) || !r->window) {
        snprintf(buf, n, "%s", outer);
        return buf;
    }
    if (!v.base)
        return NULL;
    const uint64_t idx = regs_load((const char *)v.base + r->index.at, r->index.width)
                       & r->index.mask;
    unsigned ii = 0;
    const uam_reg *in = find_in(r->window, true, v.base, idx, dir, &ii);
    if (!in)
        return NULL;
    char inner[96];
    put_inst(inner, sizeof(inner), in, ii);
    snprintf(buf, n, "%s:%s", outer, inner);
    return buf;
}

/* Instance i's byte offset in the region. */
static uint64_t inst_off(const uam_reg *r, unsigned i, unsigned shift)
{
    const uint64_t o = r->off + ((r->flags & UAM_REG_BANK) ? 0 : (uint64_t)i * r->stride);
    return o << shift;
}

void uam_device_reg_each(const uam_device *d,
                         void (*fn)(void *ctx, const uam_reg *r, unsigned i, uint64_t off),
                         void *ctx)
{
    uam_reg_view v;
    if (!view_of(d, &v))
        return;
    const uam_reg_table *t = v.table;
    for (unsigned e = 0; e < t->nregs; e++) {
        const uam_reg *r = &t->regs[e];
        for (unsigned i = 0; i < regs_count(r); i++)
            fn(ctx, r, i, inst_off(r, i, v.slot_shift));
        if (!(r->flags & UAM_REG_WINDOW) || !r->window)
            continue;
        const uint64_t wo = inst_off(r, 0, v.slot_shift);
        for (unsigned q = 0; q < r->window->nregs; q++) {
            const uam_reg *in = &r->window->regs[q];
            for (unsigned i = 0; i < regs_count(in); i++)
                fn(ctx, in, i, wo);
        }
    }
}

uam_status uam_regs_value(const uam_device *d, const uam_reg_view *v, const uam_reg *r,
                          unsigned i, uint64_t off, uint64_t *val)
{
    const uint64_t wm = uam_mask(8u * r->width);
    uint64_t x = 0;
    uam_status st;
    if (v->table->flags & UAM_REGS_DESCRIBE) {
        /* Names only: the device's own peek, where its sizes reach the register alone. */
        const uam_device_ops *o = uam_device_ops_of(d);
        const unsigned mn = o->impl_min, mx = o->impl_max;
        if (!o->peek || (r->flags & (UAM_REG_BANK | UAM_REG_WINDOW)) || (mn && r->width < mn)
            || (mx && r->width > mx) || (mn && off % mn))
            return UAM_ERR_INVALID;
        if (o->peek((uam_device *)(uintptr_t)d, off, r->width, &x) != UAM_OK)
            return UAM_ERR_FAULT;
        *val = x & wm;
        return UAM_OK;
    }
    uam_reg_device *rd = (uam_reg_device *)(uintptr_t)d;
    if (r->read && (r->flags & UAM_REG_PURE))
        st = r->read(rd, r, i, &x);
    else if (r->peek)
        st = r->peek(rd, r, i, &x);
    else if (r->read)
        return UAM_ERR_FAULT;
    else if (r->store != UAM_REG_NONE)
        x = regs_stored(v->base, r, i), st = UAM_OK;
    else
        x = r->reset, st = UAM_OK;
    *val = x & wm;
    return st;
}

/* One listing line for instance i of r, at byte offset off; `prefix` names a window. */
static void put_line(const uam_device *d, const uam_reg_view *v, const char *prefix,
                     const uam_reg *r, unsigned i, uint64_t off,
                     void (*line)(void *ctx, const char *text), void *ctx)
{
    char text[640], name[128];
    put_inst(name, sizeof(name), r, i);
    int n = snprintf(text, sizeof(text), "+0x%03llx %s%s", (unsigned long long)off, prefix,
                     name);
    size_t at = n > 0 && (size_t)n < sizeof(text) ? (size_t)n : sizeof(text) - 1;
#define ADD(...) do {                                                                  \
        int k_ = snprintf(text + at, sizeof(text) - at, __VA_ARGS__);                \
        at += k_ > 0 ? (size_t)k_ : 0;                                                 \
        if (at >= sizeof(text)) at = sizeof(text) - 1;                                 \
    } while (0)
    uint64_t val = 0;
    if (dir_of(r) == UAM_REG_WR) {
        ADD(" (write-only)");
    } else {
        uam_status st = UAM_ERR_INVALID;
        if (!(r->flags & UAM_REG_WINDOW)) {
            st = uam_regs_value(d, v, r, i, off, &val);
        } else if (r->window && v->base) {
            /* A window's data register shows the register its index selects now. */
            const uint64_t idx = regs_load((const char *)v->base + r->index.at, r->index.width)
                               & r->index.mask;
            unsigned ii = 0;
            const uam_reg *in = find_in(r->window, true, v->base, idx, UAM_REG_RD, &ii);
            if (in)
                st = uam_regs_value(d, v, in, ii, off, &val);
        }
        if (st == UAM_ERR_INVALID) {
            ADD(" (not shown)");
        } else if (st != UAM_OK) {
            ADD(" (read has side effects)");
        } else {
            ADD(" = 0x%0*llx", (int)(2 * r->width), (unsigned long long)val);
            if ((r->flags & UAM_REG_COND) && !regs_cond_holds(v->base, &r->cond))
                ADD(" (inactive)");
            if (r->nfields && r->fields)
                ADD(" ");
            for (unsigned f = 0; f < r->nfields && r->fields; f++) {
                const uam_field *fl = &r->fields[f];
                ADD(" %s=0x%llx", fl->name ? fl->name : "?",
                    (unsigned long long)((val >> fl->lsb) & uam_mask(fl->bits)));
            }
        }
    }
#undef ADD
    line(ctx, text);
}

#define LIST_MAX 256u

static void put_entry(const uam_device *d, const uam_reg_view *v, const char *prefix,
                      const uam_reg *r, bool at_window, uint64_t woff,
                      void (*line)(void *ctx, const char *text), void *ctx)
{
    const unsigned n = regs_count(r);
    for (unsigned i = 0; i < n && i < LIST_MAX; i++)
        put_line(d, v, prefix, r, i, at_window ? woff : inst_off(r, i, v->slot_shift), line,
                 ctx);
    if (n <= LIST_MAX)
        return;
    char rng[32], name[128], text[256];
    snprintf(rng, sizeof(rng), "%u..%u", LIST_MAX, n - 1);
    put_name(name, sizeof(name), r, rng);
    snprintf(text, sizeof(text), "+0x%03llx %s%s (%u more not shown)",
             (unsigned long long)(at_window ? woff : inst_off(r, LIST_MAX, v->slot_shift)),
             prefix, name, n - LIST_MAX);
    line(ctx, text);
}

void uam_device_reg_lines(const uam_device *d, void (*line)(void *ctx, const char *text),
                          void *ctx)
{
    uam_reg_view v;
    if (!view_of(d, &v))
        return;
    const uam_reg_table *t = v.table;
    for (unsigned e = 0; e < t->nregs; e++) {
        const uam_reg *r = &t->regs[e];
        put_entry(d, &v, "", r, false, 0, line, ctx);
        if (!(r->flags & UAM_REG_WINDOW) || !r->window)
            continue;
        char prefix[96];
        put_inst(prefix, sizeof(prefix) - 1, r, 0);
        strcat(prefix, ":");
        const uint64_t wo = inst_off(r, 0, v.slot_shift);
        for (unsigned q = 0; q < r->window->nregs; q++)
            put_entry(d, &v, prefix, &r->window->regs[q], true, wo, line, ctx);
    }
}

void uam_regs_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    uam_device_reg_lines(uam_device_of(b), line, ctx);
}

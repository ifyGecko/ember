/*
 * regs.c - The register table engine (uam/regs.h): the table check, the index, the save
 * plan, access, reset, save and restore. The tools' side (names, listings, the `regs`
 * op) is regs_names.c, which uses nothing of this file.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/regs.h"
#include "uam/world.h"

#include "regs_int.h"

/* ---- the index ----------------------------------------------------------------------- */

enum { DIR_RD = 1, DIR_WR = 2 };

/* What the fast path may do with an entry (no bank, window or alias, one instance, every
 * direction it serves): for an entry alone at its offset with no condition, in its rrec;
 * for a member of a short chain, in its rlink. FAST_CHAIN marks a chain's head: the
 * offset resolves through the chain's rchain. */
enum { FAST_RD = 1, FAST_RD_CB = 2, FAST_WR = 4, FAST_WR_CB = 8, FAST_CHAIN = 16 };

/* The longest chain the fast path resolves. Chains are short by construction (the check
 * refuses an entry no access can reach, so past the first unconditional entry of each
 * direction nothing follows): a direction pair is 2, a pair under one overlay 3 (the
 * 16550's offset 0), an overlay of each direction over a pair 4. A direction's links,
 * at most four of 32 bytes, are two cache lines and at most four compares; a longer chain
 * goes to the engine, whose walk is the same rule. */
#define CHAIN_MAX 4

#define ALIAS_FLAGS (UAM_REG_ALIAS_SET | UAM_REG_ALIAS_CLR | UAM_REG_ALIAS_INV)

/* A short chain as the fast path walks it: per direction (0 reads, 1 writes), the
 * entries that serve it in chain (table) order, each with its condition copied out of the
 * entry (cw 0: none) and what the fast path may do with it once it is the one selected. */
typedef struct rlink {
    const uam_reg *r;       /* the entry */
    uint64_t cmask, cval;   /* the condition holds: (load(base + cat, cw) & cmask) == cval */
    uint32_t cat;
    uint8_t  cw;
    uint8_t  fast;          /* FAST_RD .. FAST_WR_CB */
    uint8_t  sw;            /* storage width after defaulting */
} rlink;

typedef struct rchain {
    uint8_t n[2];
    rlink   l[2][CHAIN_MAX];
} rchain;

/* An entry as the index sees it. Geometry is in table offsets: bytes (slots under a slot
 * shift); in a window's table, index values, one per instance. */
typedef struct rrec {
    uint64_t lo, hi;    /* [lo, hi): from the first instance's start to the last's end */
    uint32_t gstride;   /* between instances (0: one) */
    uint32_t gw;        /* what one instance covers */
    uint16_t gcount;    /* instances by address (a bank: 1) */
    uint16_t next;      /* the next entry of its chain (same span), 1-based; 0: none */
    uint16_t wtab;      /* UAM_REG_WINDOW: the index of its table in regs_index.tabs */
    uint8_t  dir;       /* DIR_RD | DIR_WR it serves */
    uint8_t  fast;      /* FAST_* */
    uint8_t  sw;        /* storage width after defaulting */
    uint32_t chain;     /* FAST_CHAIN: where its rchain is, in bytes from the index's start
                         * (the record stays 40 bytes) */
} rrec;

typedef struct rtab {
    const uam_reg_table *t;
    rrec     *rec;      /* one per entry */
    uint8_t  *map;      /* the direct map (one byte per unit: the chain's head, 1-based), or
                         * NULL: binary search over heads */
    uint32_t  nunits;
    uint8_t   ushift;   /* log2 of the unit */
    uint16_t  nheads;
    uint16_t *heads;    /* chains' first entries, by lo */
    uint64_t *maxhi;    /* the largest hi among heads[0..k] */
} rtab;

/* A save plan's field and step. */
enum { F_U8, F_U16, F_U32, F_U64, F_BOOL, F_SIG, F_BYTES };
enum { S_RUN, S_TIMER, S_EXPECT, S_CALL, S_DYN, S_BYTES };

typedef struct rfield {
    uint8_t  kind;
    uint32_t len;       /* F_BYTES */
    size_t   at;        /* from the base */
} rfield;

typedef struct rstep {
    uint8_t  kind;
    bool     ingroup;   /* S_DYN: inside a group repeat (REG items take its index) */
    uint32_t first, n;  /* S_RUN: fields[first .. first + n) */
    uint32_t bytes;     /* S_RUN: the run's bytes in the record */
    uint32_t len;       /* S_EXPECT: the width; S_BYTES: the length */
    uint32_t k;         /* S_DYN: the repeat index of the group it is in */
    size_t   at;        /* S_TIMER, S_EXPECT, S_BYTES: the field; S_DYN: its group's base */
    const uam_save_item *item;  /* S_CALL, S_DYN */
} rstep;

#define RUN_MAX 256u

typedef struct regs_index {
    bool      own;      /* allocated by uam_reg_device_init (fini frees it) */
    bool      plan;     /* has a save plan */
    unsigned  size;     /* the size of the access being served */
    uint16_t  ntabs;
    rtab     *tabs;     /* [0]: the device's table; then each window's, once */
    rchain   *chains;   /* the device's table's short chains (FAST_CHAIN) */
    rstep    *steps;
    uint32_t  nsteps;
    rfield   *fields;
    uint32_t  nfields;
} regs_index;

static inline regs_index *index_of(const uam_reg_device *rd)
{
    return (regs_index *)(uintptr_t)rd->index;
}

/* ---- refusals ------------------------------------------------------------------------ */

typedef struct chk {
    const char           *dname, *dtype;
    const uam_device_ops *ops;
    size_t                bound;   /* the device's size when storage counts from it; 0 */
} chk;

/* snprintf for a line that may be cut: a text longer than the buffer ends where the buffer
 * does, which these lines take (names and paths are short in practice). */
static void cut_printf(char *buf, size_t n, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void cut_printf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, n, fmt, ap);
    va_end(ap);
}

/* One line: "creating NAME (TYPE): table T[:INNER][, WHO]: REASON". */
static bool refuse(const chk *c, const uam_reg_table *outer, const uam_reg_table *inner,
                   const char *who, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));

static bool refuse(const chk *c, const uam_reg_table *outer, const uam_reg_table *inner,
                   const char *who, const char *fmt, ...)
{
    char reason[256], tab[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    const char *on = outer && outer->name ? outer->name : "";
    if (inner)
        snprintf(tab, sizeof(tab), "table %s:%s", on, inner->name ? inner->name : "");
    else if (*on)
        snprintf(tab, sizeof(tab), "table %s", on);
    else
        snprintf(tab, sizeof(tab), "table");
    uam_log(UAM_LOG_ERROR, "regs", "creating %s (%s): %s%s%s: %s", c->dname ? c->dname : "",
            c->dtype ? c->dtype : "?", tab, who ? ", " : "", who ? who : "", reason);
    return false;
}

static const char *who_reg(char *buf, size_t n, unsigned k, const uam_reg *r)
{
    if (r->name && *r->name)
        snprintf(buf, n, "register %u (%s)", k, r->name);
    else
        snprintf(buf, n, "register %u", k);
    return buf;
}

static bool width_ok(unsigned w)
{
    return w == 1 || w == 2 || w == 4 || w == 8;
}

static const char *rname(const uam_reg *r)
{
    return r->name ? r->name : "";
}

/* ---- geometry ------------------------------------------------------------------------ */

typedef struct geo { uint64_t lo, hi; uint32_t gs, gw; uint16_t gc; } geo;

static geo geo_of(const uam_reg *r, bool inner)
{
    geo g;
    g.gw = inner ? 1 : r->width;
    g.gc = (r->flags & UAM_REG_BANK) ? 1 : (uint16_t)regs_count(r);
    g.gs = g.gc > 1 ? r->stride : 0;
    g.lo = r->off;
    g.hi = g.lo + (uint64_t)(g.gc - 1) * g.gs + g.gw;
    return g;
}

static bool geo_same(const geo *a, const geo *b)
{
    return a->lo == b->lo && a->hi == b->hi && a->gs == b->gs && a->gw == b->gw && a->gc == b->gc;
}

/* Does [a, b) meet an instance of y? *at: the first byte that does. */
static bool geo_hits(const geo *y, uint64_t a, uint64_t b, uint64_t *at)
{
    if (b <= y->lo || a >= y->hi)
        return false;
    uint64_t k = (y->gs && a > y->lo) ? (a - y->lo) / y->gs : 0;
    for (; k < y->gc; k++) {
        const uint64_t s = y->lo + k * y->gs;
        if (s >= b)
            break;
        if (s + y->gw > a) {
            *at = s > a ? s : a;
            return true;
        }
        if (!y->gs)
            break;
    }
    return false;
}

/* Do the instances of x and y meet? */
static bool geo_meet(const geo *x, const geo *y, uint64_t *at)
{
    if (x->gc > y->gc) {
        const geo *t = x;
        x = y;
        y = t;
    }
    for (uint64_t k = 0; k < x->gc; k++) {
        const uint64_t s = x->lo + k * x->gs;
        if (geo_hits(y, s, s + x->gw, at))
            return true;
    }
    return false;
}

static bool cond_same(const uam_reg_cond *a, const uam_reg_cond *b)
{
    return a->at == b->at && a->width == b->width && a->mask == b->mask && a->val == b->val;
}

static unsigned dir_of(const uam_reg *r)
{
    unsigned d = r->flags & (UAM_REG_RD | UAM_REG_WR);
    return d ? d : DIR_RD | DIR_WR;
}

/* What the fast path may do with entry r once it is the entry an access selected, for
 * an entry of one instance (FAST_RD .. FAST_WR_CB; 0: the engine serves it). */
static unsigned plain_fast(const uam_reg *r)
{
    if (r->flags & (UAM_REG_BANK | UAM_REG_WINDOW | ALIAS_FLAGS))
        return 0;
    const unsigned d = dir_of(r);
    unsigned f = 0;
    if ((d & DIR_RD) && !r->rc) {
        if (r->read)
            f |= FAST_RD_CB;
        else if (r->store == UAM_REG_INT)
            f |= FAST_RD;
    }
    if ((d & DIR_WR) && !r->sc && r->store != UAM_REG_LINE) {
        if (r->write)
            f |= FAST_WR_CB;
        else if (r->store == UAM_REG_INT)
            f |= FAST_WR;
    }
    return f;
}

/* ---- the table check (17.7) and what it leaves for the index ------------------------- */

/* A table's chains, worked out by the check and copied into the index. */
typedef struct tprep {
    const uam_reg_table *t;
    bool      inner;
    uint16_t *order;    /* entries sorted by span, then table order */
    uint16_t *next;     /* the chain link of each entry, 1-based */
    uint16_t *heads;
    uint64_t *maxhi;
    uint16_t  nheads;
    bool      direct;
    uint8_t   ushift;
    uint32_t  nunits;
} tprep;

typedef struct prep {
    chk       c;
    uint16_t  ntabs;
    tprep     tabs[64];   /* the device's table and its windows' (a window's has none) */
    uint32_t  nsteps, nfields;
    uint32_t  nchains;    /* heads of the device's table that chain_fits */
} prep;

/* Does the chain headed by entry h of the device's table get an rchain: one instance,
 * at most CHAIN_MAX entries, more than one or a condition (an entry alone without one
 * is the rrec's), conditions whose offsets fit 32 bits, and some entry the fast path
 * could serve? */
static bool chain_fits(const tprep *tp, unsigned h)
{
    const uam_reg_table *t = tp->t;
    if (tp->inner || (t->flags & UAM_REGS_DESCRIBE) || geo_of(&t->regs[h], false).gc != 1)
        return false;
    unsigned n = 0;
    bool cond = false, some = false;
    for (int e = (int)h; e >= 0; e = (int)tp->next[e] - 1) {
        const uam_reg *r = &t->regs[e];
        if (++n > CHAIN_MAX)
            return false;
        if (r->flags & UAM_REG_COND) {
            if (r->cond.at > UINT32_MAX)
                return false;
            cond = true;
        }
        some |= plain_fast(r) != 0;
    }
    return (n > 1 || cond) && some;
}

static void prep_free(prep *p)
{
    for (unsigned k = 0; k < p->ntabs; k++) {
        free(p->tabs[k].order);
        free(p->tabs[k].next);
        free(p->tabs[k].heads);
        free(p->tabs[k].maxhi);
    }
    p->ntabs = 0;
}

/* Entries by span, then table order (a shell sort: no file-scope context for a
 * comparison, as machines may be built on several host threads at once). */
static void sort_span(uint16_t *a, unsigned n, const geo *g)
{
    for (unsigned gap = n / 2; gap > 0; gap /= 2) {
        for (unsigned i = gap; i < n; i++) {
            const uint16_t v = a[i];
            unsigned j = i;
            for (; j >= gap; j -= gap) {
                const geo *p = &g[a[j - gap]], *q = &g[v];
                int c;
                if (p->lo != q->lo) c = p->lo < q->lo ? -1 : 1;
                else if (p->hi != q->hi) c = p->hi < q->hi ? -1 : 1;
                else if (p->gs != q->gs) c = p->gs < q->gs ? -1 : 1;
                else if (p->gw != q->gw) c = p->gw < q->gw ? -1 : 1;
                else if (p->gc != q->gc) c = p->gc < q->gc ? -1 : 1;
                else c = a[j - gap] < v ? -1 : 1;
                if (c <= 0)
                    break;
                a[j] = a[j - gap];
            }
            a[j] = v;
        }
    }
}

static bool check_entry(prep *p, const uam_reg_table *outer, const uam_reg_table *t, bool inner,
                        unsigned k);

/* The table's own checks, its entries', its chains'. */
static bool check_table(prep *p, const uam_reg_table *outer, const uam_reg_table *t, bool inner)
{
    const chk *c = &p->c;
    const uam_reg_table *in = inner ? t : NULL;
    if (!t || !t->regs || !t->nregs)
        return refuse(c, outer, in, NULL, "no registers");
    if (!t->name || !*t->name)
        return refuse(c, outer, in, NULL, "has no name");
    if (!inner) {
        if (t->unlisted > UAM_REGS_OTHER)
            return refuse(c, outer, in, NULL, "unlisted offsets rule %u is unknown", t->unlisted);
        if (t->unlisted == UAM_REGS_OTHER && (!t->other_read || !t->other_write))
            return refuse(c, outer, in, NULL, "unlisted offsets go to the table's callbacks "
                          "(UAM_REGS_OTHER) but other_read or other_write is missing");
        if ((t->flags & UAM_REGS_DESCRIBE) && c->ops && c->ops->read == uam_regs_read)
            return refuse(c, outer, in, NULL, "is names-only (UAM_REGS_DESCRIBE) but the "
                          "device's read op is the library's");
    }
    for (unsigned k = 0; k < t->nregs; k++)
        if (!check_entry(p, outer, t, inner, k))
            return false;

    /* Spans: entries of one span chain in table order; others may not meet. */
    if (p->ntabs >= sizeof(p->tabs) / sizeof(p->tabs[0]))
        return refuse(c, outer, in, NULL, "has more than %u window tables",
                      (unsigned)(sizeof(p->tabs) / sizeof(p->tabs[0])) - 1);
    tprep *tp = &p->tabs[p->ntabs++];
    memset(tp, 0, sizeof(*tp));
    tp->t = t;
    tp->inner = inner;
    const unsigned n = t->nregs;
    geo *g = malloc(sizeof(*g) * n);
    tp->order = malloc(sizeof(uint16_t) * n);
    tp->next = calloc(n, sizeof(uint16_t));
    tp->heads = malloc(sizeof(uint16_t) * n);
    tp->maxhi = malloc(sizeof(uint64_t) * n);
    if (!g || !tp->order || !tp->next || !tp->heads || !tp->maxhi) {
        free(g);
        return refuse(c, outer, in, NULL, "out of memory");
    }
    for (unsigned k = 0; k < n; k++) {
        g[k] = geo_of(&t->regs[k], inner);
        tp->order[k] = (uint16_t)k;
    }
    sort_span(tp->order, n, g);
    char who[160];
    for (unsigned a = 0; a < n; a++) {
        const unsigned i = tp->order[a];
        for (unsigned b = a + 1; b < n && g[tp->order[b]].lo < g[i].hi; b++) {
            const unsigned j = tp->order[b];
            const unsigned lo = i < j ? i : j, hi = i < j ? j : i;
            const uam_reg *rl = &t->regs[lo], *rh = &t->regs[hi];
            uint64_t at;
            if (geo_same(&g[i], &g[j])) {
                if ((dir_of(rl) & dir_of(rh))
                    && (!(rl->flags & UAM_REG_COND)
                        || ((rh->flags & UAM_REG_COND) && cond_same(&rl->cond, &rh->cond)))) {
                    free(g);
                    return refuse(c, outer, in, who_reg(who, sizeof(who), hi, rh),
                                  "can never be reached: register %u (%s) serves the same "
                                  "accesses before it", lo, rname(rl));
                }
            } else if (geo_meet(&g[i], &g[j], &at)) {
                free(g);
                return refuse(c, outer, in, who_reg(who, sizeof(who), hi, rh),
                              "overlaps register %u (%s) at +0x%llx", lo, rname(rl),
                              (unsigned long long)at);
            }
        }
    }
    /* Chains and heads (order is by span, then table order). */
    uint64_t maxhi = 0, end = 0;
    unsigned unit = 8;
    bool aligned = true;
    for (unsigned a = 0; a < n; a++) {
        const unsigned i = tp->order[a];
        if (a && geo_same(&g[tp->order[a - 1]], &g[i])) {
            tp->next[tp->order[a - 1]] = (uint16_t)(i + 1);
            continue;
        }
        tp->heads[tp->nheads] = (uint16_t)i;
        maxhi = g[i].hi > maxhi ? g[i].hi : maxhi;
        tp->maxhi[tp->nheads++] = maxhi;
    }
    for (unsigned k = 0; k < n; k++) {
        end = g[k].hi > end ? g[k].hi : end;
        unit = g[k].gw < unit ? g[k].gw : unit;
    }
    for (unsigned k = 0; k < n; k++)
        if (g[k].lo % unit || g[k].gs % unit)
            aligned = false;
    tp->ushift = (uint8_t)(unit == 1 ? 0 : unit == 2 ? 1 : unit == 4 ? 2 : 3);
    tp->direct = aligned && n <= 255 && (end + unit - 1) / unit <= 1024;
    tp->nunits = tp->direct ? (uint32_t)((end + unit - 1) / unit) : 0;
    free(g);

    /* Window tables: each once, after the table that names it. */
    if (!inner)
        for (unsigned k = 0; k < n; k++) {
            const uam_reg *r = &t->regs[k];
            if (!(r->flags & UAM_REG_WINDOW))
                continue;
            bool seen = false;
            for (unsigned q = 0; q < p->ntabs; q++)
                seen |= p->tabs[q].t == r->window && p->tabs[q].inner;
            if (!seen && !check_table(p, outer, r->window, true))
                return false;
        }
    return true;
}

static bool check_entry(prep *p, const uam_reg_table *outer, const uam_reg_table *t, bool inner,
                        unsigned k)
{
    const chk *c = &p->c;
    const uam_reg_table *in = inner ? t : NULL;
    const uam_reg *r = &t->regs[k];
    char who[160];
    who_reg(who, sizeof(who), k, r);
    if (!r->name || !*r->name)
        return refuse(c, outer, in, who, "has no name");
    if (!width_ok(r->width))
        return refuse(c, outer, in, who, "width %u is not 1, 2, 4 or 8", r->width);
    if (r->store > UAM_REG_LINE)
        return refuse(c, outer, in, who, "storage kind %u is unknown", r->store);
    const unsigned sw = regs_swidth(r);
    if (r->store == UAM_REG_INT) {
        if (!width_ok(sw))
            return refuse(c, outer, in, who, "storage width %u is not 1, 2, 4 or 8", sw);
        if (r->slsb + 8u * r->width > 8u * sw)
            return refuse(c, outer, in, who, "bits %u..%u lie outside its %u-byte storage",
                          r->slsb, r->slsb + 8u * r->width - 1, sw);
    }
    if (r->count == 0xFFFF)
        return refuse(c, outer, in, who, "count 65535 is reserved");
    const unsigned cnt = regs_count(r);
    if (cnt > 1 && !(r->flags & UAM_REG_BANK)) {
        const unsigned gw = inner ? 1 : r->width;
        if (r->stride < gw)
            return refuse(c, outer, in, who, "stride %u is less than its width %u", r->stride,
                          gw);
    }
    if (c->bound && r->store != UAM_REG_NONE
        && r->at + (size_t)(cnt - 1) * regs_sstride(r) + sw > c->bound)
        return refuse(c, outer, in, who, "storage at +0x%zx runs past the device's %zu bytes",
                      r->at, c->bound);
    const unsigned al = r->flags & ALIAS_FLAGS;
    if (al) {
        if (al & (al - 1))
            return refuse(c, outer, in, who, "alias has more than one alias flag");
        if (r->alias >= t->nregs)
            return refuse(c, outer, in, who, "alias names register %u, which does not exist",
                          r->alias);
        if (t->regs[r->alias].store != UAM_REG_INT)
            return refuse(c, outer, in, who, "alias names register %u (%s), which has no "
                          "storage", r->alias, rname(&t->regs[r->alias]));
        if (r->store != UAM_REG_NONE)
            return refuse(c, outer, in, who, "alias has storage of its own");
    }
    if ((r->flags & UAM_REG_COND) && !r->cond.width)
        return refuse(c, outer, in, who, "condition has no width");
    if (!(r->flags & UAM_REG_COND) && r->cond.width)
        return refuse(c, outer, in, who, "condition is given without UAM_REG_COND");
    if ((r->flags & UAM_REG_COND) && !width_ok(r->cond.width))
        return refuse(c, outer, in, who, "condition width %u is not 1, 2, 4 or 8", r->cond.width);
    if (r->flags & UAM_REG_BANK) {
        if (!width_ok(r->bank.width))
            return refuse(c, outer, in, who, "bank selector width %u is not 1, 2, 4 or 8",
                          r->bank.width);
        if (r->count < 2)
            return refuse(c, outer, in, who, "bank has %u instances, fewer than 2", cnt);
        if (r->stride)
            return refuse(c, outer, in, who, "bank has a stride (%u)", r->stride);
    }
    if (r->flags & UAM_REG_WINDOW) {
        if (inner)
            return refuse(c, outer, in, who, "window inside a window's table");
        if (!r->window)
            return refuse(c, outer, in, who, "window names no table");
        if (!width_ok(r->index.width))
            return refuse(c, outer, in, who, "window index width %u is not 1, 2, 4 or 8",
                          r->index.width);
        const uam_reg_table *w = r->window;
        for (unsigned q = 0; w->regs && q < w->nregs; q++) {
            const uam_reg *x = &w->regs[q];
            if (x->flags & UAM_REG_WINDOW)
                return refuse(c, outer, in, who, "window table %s's register %u (%s) is a "
                              "window itself", w->name ? w->name : "", q, rname(x));
            if (x->width != r->width)
                return refuse(c, outer, in, who, "window table %s's register %u (%s) is %u "
                              "bytes, not %u", w->name ? w->name : "", q, rname(x), x->width,
                              r->width);
        }
    }
    if (r->nfields && !r->fields)
        return refuse(c, outer, in, who, "field list is missing (%u fields)", r->nfields);
    for (unsigned f = 0; f < r->nfields; f++) {
        const uam_field *fl = &r->fields[f];
        if (!fl->bits)
            return refuse(c, outer, in, who, "field %u (%s) has no bits", f,
                          fl->name ? fl->name : "");
        if (fl->lsb + fl->bits > 8u * r->width)
            return refuse(c, outer, in, who, "field %u (%s) lies outside the register's %u "
                          "bytes", f, fl->name ? fl->name : "", r->width);
    }
    return true;
}

/* ---- the save plan (17.8) ------------------------------------------------------------ */

typedef struct plan_out {
    rstep   *steps;     /* NULL: count only */
    rfield  *fields;
    uint32_t nsteps, nfields;
    bool     open;      /* the last step is a run that may grow */
    uint32_t cur;       /* ... and its bytes */
} plan_out;

static unsigned field_bytes(unsigned kind, uint32_t len)
{
    switch (kind) {
    case F_U16: return 2;
    case F_U32: return 4;
    case F_U64: return 8;
    case F_BYTES: return 8 + len;
    default: return 1;
    }
}

static void emit_step(plan_out *o, rstep s)
{
    if (o->steps)
        o->steps[o->nsteps] = s;
    o->nsteps++;
    o->open = false;
}

static void emit_field(plan_out *o, unsigned kind, uint32_t len, size_t at)
{
    const unsigned fb = field_bytes(kind, len);
    if (kind == F_BYTES && fb > RUN_MAX) {
        emit_step(o, (rstep){ .kind = S_BYTES, .at = at, .len = len });
        return;
    }
    if (!o->open || o->cur + fb > RUN_MAX) {
        emit_step(o, (rstep){ .kind = S_RUN, .first = o->nfields });
        o->open = true;
        o->cur = 0;
    }
    o->cur += fb;
    if (o->steps) {
        rstep *s = &o->steps[o->nsteps - 1];
        s->n++;
        s->bytes += fb;
        o->fields[o->nfields] = (rfield){ .kind = (uint8_t)kind, .len = len, .at = at };
    }
    o->nfields++;
}

static unsigned int_kind(unsigned w)
{
    return w == 1 ? F_U8 : w == 2 ? F_U16 : w == 4 ? F_U32 : F_U64;
}

static size_t item_width(const uam_save_item *it)
{
    switch (it->kind) {
    case UAM_SAVE_U8: return 1;
    case UAM_SAVE_U16: return 2;
    case UAM_SAVE_U32: return 4;
    case UAM_SAVE_U64: return 8;
    case UAM_SAVE_BOOL: return sizeof(bool);
    case UAM_SAVE_BYTES: return it->len;
    case UAM_SAVE_SIGNAL: return sizeof(uam_signal);
    case UAM_SAVE_TIMER: return sizeof(uam_timer);
    default: return 0;
    }
}

static void plan_reg(plan_out *o, const uam_reg *r, bool one, unsigned k)
{
    const unsigned n = regs_count(r);
    for (unsigned i = one ? k : 0; i < (one ? k + 1 : n); i++) {
        const size_t at = r->at + (size_t)i * regs_sstride(r);
        if (r->store == UAM_REG_LINE)
            emit_field(o, F_SIG, 0, at);
        else
            emit_field(o, int_kind(regs_swidth(r)), 0, at);
    }
}

static void plan_items(plan_out *o, const uam_reg_table *t, const uam_save_item *items,
                       unsigned n, size_t base, bool ingroup, unsigned k)
{
    for (unsigned q = 0; q < n; q++) {
        const uam_save_item *it = &items[q];
        if (it->count == UAM_SAVE_COUNT_AT && it->kind != UAM_SAVE_REG
            && it->kind != UAM_SAVE_CALL && it->kind != UAM_SAVE_EXPECT) {
            emit_step(o, (rstep){ .kind = S_DYN, .item = it, .at = base, .k = k,
                                  .ingroup = ingroup });
            continue;
        }
        const unsigned reps = it->count > 1 && it->count != UAM_SAVE_COUNT_AT ? it->count : 1;
        const size_t stride = it->stride ? it->stride : item_width(it);
        for (unsigned rep = 0; rep < reps; rep++) {
            const size_t at = base + it->at + rep * stride;
            switch (it->kind) {
            case UAM_SAVE_REG:
                plan_reg(o, &t->regs[it->reg], ingroup, k);
                rep = reps;
                break;
            case UAM_SAVE_U8: emit_field(o, F_U8, 0, at); break;
            case UAM_SAVE_U16: emit_field(o, F_U16, 0, at); break;
            case UAM_SAVE_U32: emit_field(o, F_U32, 0, at); break;
            case UAM_SAVE_U64: emit_field(o, F_U64, 0, at); break;
            case UAM_SAVE_BOOL: emit_field(o, F_BOOL, 0, at); break;
            case UAM_SAVE_SIGNAL: emit_field(o, F_SIG, 0, at); break;
            case UAM_SAVE_BYTES: emit_field(o, F_BYTES, it->len, at); break;
            case UAM_SAVE_TIMER: emit_step(o, (rstep){ .kind = S_TIMER, .at = at }); break;
            case UAM_SAVE_EXPECT:
                emit_step(o, (rstep){ .kind = S_EXPECT, .at = base + it->at,
                                      .len = it->len ? it->len : 4 });
                rep = reps;
                break;
            case UAM_SAVE_GROUP:
                plan_items(o, t, it->items, it->nitems, at, true, rep);
                break;
            case UAM_SAVE_CALL:
                emit_step(o, (rstep){ .kind = S_CALL, .item = it });
                rep = reps;
                break;
            }
        }
    }
}

static void plan_default(plan_out *o, const uam_reg_table *t)
{
    for (unsigned k = 0; k < t->nregs; k++) {
        const uam_reg *r = &t->regs[k];
        if (r->store == UAM_REG_NONE || (r->flags & UAM_REG_NOSAVE))
            continue;
        bool dup = false;
        for (unsigned q = 0; q < k && !dup; q++) {
            const uam_reg *x = &t->regs[q];
            dup = x->store == r->store && !(x->flags & UAM_REG_NOSAVE) && x->at == r->at
                  && regs_swidth(x) == regs_swidth(r) && regs_sstride(x) == regs_sstride(r)
                  && regs_count(x) == regs_count(r);
        }
        if (!dup)
            plan_reg(o, r, false, 0);
    }
}

static bool has_plan(const uam_reg_table *t)
{
    return !(t->flags & UAM_REGS_DESCRIBE);
}

static void plan_build(plan_out *o, const uam_reg_table *t)
{
    if (!has_plan(t))
        return;
    if (t->save)
        plan_items(o, t, t->save, t->nsave, 0, false, 0);
    else
        plan_default(o, t);
}

static bool check_items(const chk *c, const uam_reg_table *t, const uam_save_item *items,
                        unsigned n, const char *path, unsigned depth, unsigned group_count)
{
    for (unsigned q = 0; q < n; q++) {
        const uam_save_item *it = &items[q];
        char who[96];
        if (depth)
            cut_printf(who, sizeof(who), "%s.%u", path, q);
        else
            snprintf(who, sizeof(who), "save item %u", q);
        switch (it->kind) {
        case UAM_SAVE_REG:
            if (it->reg >= t->nregs)
                return refuse(c, t, NULL, who, "names register %u, which does not exist",
                              it->reg);
            if (t->regs[it->reg].store == UAM_REG_NONE)
                return refuse(c, t, NULL, who, "names register %u (%s), which has no storage",
                              it->reg, rname(&t->regs[it->reg]));
            if (depth && group_count > regs_count(&t->regs[it->reg]))
                return refuse(c, t, NULL, who, "register %u (%s) has %u instances, fewer than "
                              "the group's %u repeats", it->reg, rname(&t->regs[it->reg]),
                              regs_count(&t->regs[it->reg]), group_count);
            break;
        case UAM_SAVE_U8: case UAM_SAVE_U16: case UAM_SAVE_U32: case UAM_SAVE_U64:
        case UAM_SAVE_BOOL: case UAM_SAVE_SIGNAL: case UAM_SAVE_TIMER:
            break;
        case UAM_SAVE_BYTES:
            if (!it->len)
                return refuse(c, t, NULL, who, "has no length");
            break;
        case UAM_SAVE_EXPECT:
            if (it->len && it->len != 1 && it->len != 2 && it->len != 4)
                return refuse(c, t, NULL, who, "width %u is not 1, 2 or 4", it->len);
            break;
        case UAM_SAVE_GROUP: {
            if (!it->items || !it->nitems)
                return refuse(c, t, NULL, who, "group has no items");
            if (depth >= 4)
                return refuse(c, t, NULL, who, "groups nest deeper than 4");
            const bool dyn = it->count == UAM_SAVE_COUNT_AT;
            if ((dyn || it->count > 1) && !it->stride)
                return refuse(c, t, NULL, who, "group repeats with stride 0");
            if (!check_items(c, t, it->items, it->nitems, who, depth + 1,
                             dyn ? 0 : (it->count > 1 ? it->count : 1)))
                return false;
            break;
        }
        case UAM_SAVE_CALL:
            if (!it->save || !it->restore)
                return refuse(c, t, NULL, who, "needs both save and restore functions");
            if (depth)
                return refuse(c, t, NULL, who, "a call cannot be in a group");
            break;
        default:
            return refuse(c, t, NULL, who, "kind %u is unknown", it->kind);
        }
    }
    return true;
}

/* The whole check: the table, its windows' tables, its save layout. */
static bool prepare(prep *p, const uam_reg_table *t)
{
    p->ntabs = 0;
    if (!check_table(p, t, t, false)) {
        prep_free(p);
        return false;
    }
    if (has_plan(t) && t->save && !check_items(&p->c, t, t->save, t->nsave, "", 0, 0)) {
        prep_free(p);
        return false;
    }
    plan_out o = { 0 };
    plan_build(&o, t);
    p->nsteps = o.nsteps;
    p->nfields = o.nfields;
    p->nchains = 0;
    for (unsigned h = 0; h < p->tabs[0].nheads; h++)
        p->nchains += chain_fits(&p->tabs[0], p->tabs[0].heads[h]);
    return true;
}

/* ---- building the index into a block ------------------------------------------------- */

static size_t align_up(size_t n, size_t a)
{
    return (n + a - 1) & ~(a - 1);
}

static size_t index_bytes(const prep *p)
{
    size_t n = align_up(sizeof(regs_index), 16) + align_up(sizeof(rtab) * p->ntabs, 16);
    for (unsigned k = 0; k < p->ntabs; k++) {
        const unsigned nr = p->tabs[k].t->nregs;
        n += align_up(sizeof(rrec) * nr, 16) + align_up(sizeof(uint16_t) * nr, 16)
           + align_up(sizeof(uint64_t) * nr, 16) + align_up(p->tabs[k].nunits, 16);
    }
    n += align_up(sizeof(rstep) * p->nsteps, 16) + align_up(sizeof(rfield) * p->nfields, 16);
    n += align_up(sizeof(rchain) * p->nchains, 16);
    return n;
}

static void *bump(char **at, size_t n)
{
    void *p = *at;
    *at += align_up(n, 16);
    return p;
}

static void build_index(const prep *p, void *block, bool own)
{
    char *at = block;
    regs_index *ix = bump(&at, sizeof(regs_index));
    memset(ix, 0, sizeof(*ix));
    ix->own = own;
    ix->ntabs = p->ntabs;
    ix->tabs = bump(&at, sizeof(rtab) * p->ntabs);
    for (unsigned k = 0; k < p->ntabs; k++) {
        const tprep *tp = &p->tabs[k];
        const uam_reg_table *t = tp->t;
        rtab *tb = &ix->tabs[k];
        memset(tb, 0, sizeof(*tb));
        tb->t = t;
        tb->rec = bump(&at, sizeof(rrec) * t->nregs);
        tb->heads = bump(&at, sizeof(uint16_t) * t->nregs);
        tb->maxhi = bump(&at, sizeof(uint64_t) * t->nregs);
        tb->map = bump(&at, tp->nunits);
        if (!tp->direct)
            tb->map = NULL;
        tb->nunits = tp->nunits;
        tb->ushift = tp->ushift;
        tb->nheads = tp->nheads;
        memcpy(tb->heads, tp->heads, sizeof(uint16_t) * tp->nheads);
        memcpy(tb->maxhi, tp->maxhi, sizeof(uint64_t) * tp->nheads);
        uint8_t alone[65536 / 8] = { 0 };   /* bit e: e is alone in its chain */
        for (unsigned h = 0; h < tp->nheads; h++)
            if (!tp->next[tp->heads[h]])
                alone[tp->heads[h] >> 3] |= (uint8_t)(1u << (tp->heads[h] & 7));
        for (unsigned e = 0; e < t->nregs; e++) {
            const uam_reg *r = &t->regs[e];
            const geo g = geo_of(r, tp->inner);
            rrec *rc = &tb->rec[e];
            memset(rc, 0, sizeof(*rc));
            rc->lo = g.lo;
            rc->hi = g.hi;
            rc->gstride = g.gs;
            rc->gw = g.gw;
            rc->gcount = g.gc;
            rc->next = tp->next[e];
            rc->dir = (uint8_t)dir_of(r);
            rc->sw = (uint8_t)regs_swidth(r);
            if (r->flags & UAM_REG_WINDOW)
                for (unsigned q = 0; q < p->ntabs; q++)
                    if (p->tabs[q].t == r->window && p->tabs[q].inner)
                        rc->wtab = (uint16_t)q;
            const bool simple = !tp->inner && (alone[e >> 3] & (1u << (e & 7))) && g.gc == 1
                && !(r->flags & UAM_REG_COND) && !(t->flags & UAM_REGS_DESCRIBE);
            if (simple)
                rc->fast = (uint8_t)plain_fast(r);
        }
        if (k == 0) {
            ix->chains = bump(&at, sizeof(rchain) * p->nchains);
            unsigned nc = 0;
            for (unsigned h = 0; h < tp->nheads; h++) {
                const unsigned hd = tp->heads[h];
                if (!chain_fits(tp, hd))
                    continue;
                rchain *c = &ix->chains[nc++];
                memset(c, 0, sizeof(*c));
                for (int e = (int)hd; e >= 0; e = (int)tp->next[e] - 1) {
                    const uam_reg *r = &t->regs[e];
                    for (unsigned w = 0; w < 2; w++) {
                        if (!(tb->rec[e].dir & (w ? DIR_WR : DIR_RD)))
                            continue;
                        rlink *l = &c->l[w][c->n[w]++];
                        l->r = r;
                        l->sw = tb->rec[e].sw;
                        l->fast = (uint8_t)plain_fast(r);
                        if (r->flags & UAM_REG_COND) {
                            l->cw = r->cond.width;
                            l->cat = (uint32_t)r->cond.at;
                            l->cmask = r->cond.mask;
                            l->cval = r->cond.val;
                        }
                    }
                }
                tb->rec[hd].fast |= FAST_CHAIN;
                tb->rec[hd].chain = (uint32_t)((char *)c - (char *)ix);
            }
        }
        if (tb->map) {
            memset(tb->map, 0, tp->nunits);
            for (unsigned h = 0; h < tp->nheads; h++) {
                const unsigned e = tp->heads[h];
                const rrec *rc = &tb->rec[e];
                for (unsigned q = 0; q < rc->gcount; q++) {
                    const uint64_t s = rc->lo + (uint64_t)q * rc->gstride;
                    for (uint64_t u = s >> tb->ushift; u < (s + rc->gw) >> tb->ushift; u++)
                        tb->map[u] = (uint8_t)(e + 1);
                }
            }
        }
    }
    ix->steps = bump(&at, sizeof(rstep) * p->nsteps);
    ix->fields = bump(&at, sizeof(rfield) * p->nfields);
    plan_out o = { .steps = ix->steps, .fields = ix->fields };
    plan_build(&o, p->tabs[0].t);
    ix->nsteps = o.nsteps;
    ix->nfields = o.nfields;
    ix->plan = has_plan(p->tabs[0].t);
}

/* ---- creating ------------------------------------------------------------------------ */

void *uam_reg_device_new_abi(uam_machine *m, const char *name, size_t size,
                             const uam_device_ops *ops, const uam_reg_table *t,
                             const uam_abi_layout *abi)
{
    /* The handshake first: nothing of the caller's has been read yet. */
    if (!uam_abi_check(abi, "uam_reg_device_new"))
        exit(UAM_ABI_EXIT_STATUS);
    prep *p = calloc(1, sizeof(*p));
    if (!p) {
        uam_log(UAM_LOG_ERROR, "regs", "creating %s: out of memory", name ? name : "");
        return NULL;
    }
    p->c = (chk){ .dname = name, .dtype = ops && ops->brick.type ? ops->brick.type : "?",
                  .ops = ops, .bound = size };
    if (size < sizeof(uam_reg_device)) {
        refuse(&p->c, t, NULL, NULL, "the device's %zu bytes cannot hold a uam_reg_device",
               size);
        free(p);
        return NULL;
    }
    if (!prepare(p, t)) {
        free(p);
        return NULL;
    }
    const size_t head = align_up(size, 16);
    uam_reg_device *rd = uam_device_new_abi(m, name, head + index_bytes(p), ops, abi);
    if (rd) {
        build_index(p, (char *)rd + head, false);
        rd->table = t;
        rd->base = rd;
        rd->slot_shift = 0;
        rd->index = (char *)rd + head;
    }
    prep_free(p);
    free(p);
    return rd;
}

uam_status uam_reg_device_init(uam_reg_device *rd, const uam_device_ops *ops,
                               const char *name, const uam_reg_table *t, void *base)
{
    prep *p = calloc(1, sizeof(*p));
    if (!p) {
        uam_log(UAM_LOG_ERROR, "regs", "creating %s: out of memory", name ? name : "");
        return UAM_ERR_NOMEM;
    }
    p->c = (chk){ .dname = name, .dtype = ops && ops->brick.type ? ops->brick.type : "?",
                  .ops = ops };
    if (!prepare(p, t)) {
        free(p);
        return UAM_ERR_INVALID;
    }
    void *block = calloc(1, index_bytes(p));
    if (!block) {
        uam_log(UAM_LOG_ERROR, "regs", "creating %s: out of memory", name ? name : "");
        prep_free(p);
        free(p);
        return UAM_ERR_NOMEM;
    }
    build_index(p, block, true);
    prep_free(p);
    free(p);
    uam_device_init(&rd->dev, ops, name);
    rd->table = t;
    rd->base = base ? base : rd;
    rd->slot_shift = 0;
    rd->index = block;
    return UAM_OK;
}

void uam_reg_device_fini(uam_reg_device *rd)
{
    regs_index *ix = rd ? index_of(rd) : NULL;
    if (!ix || !ix->own)
        return;
    free(ix);
    rd->index = NULL;
}

/* A placed device whose world is sealed keeps its base and slots. */
static bool sealed(const uam_reg_device *rd, const char *what)
{
    uam_machine *m = rd->dev.brick.machine;
    if (m && uam_world_sealed(uam_machine_world(m))) {
        uam_log(UAM_LOG_ERROR, "regs", "%s: %s after sealing; unchanged",
                rd->dev.brick.name ? rd->dev.brick.name : "", what);
        return true;
    }
    return false;
}

void uam_reg_device_set_base(uam_reg_device *rd, void *base)
{
    if (!sealed(rd, "setting the base"))
        rd->base = base ? base : rd;
}

void uam_reg_device_set_slots(uam_reg_device *rd, unsigned shift)
{
    if (shift > 6) {
        uam_log(UAM_LOG_ERROR, "regs", "%s: slot shift %u is over 6; unchanged",
                rd->dev.brick.name ? rd->dev.brick.name : "", shift);
        return;
    }
    if (!sealed(rd, "setting the slot shift"))
        rd->slot_shift = (uint8_t)shift;
}

unsigned uam_regs_access_size(const uam_reg_device *rd)
{
    return index_of(rd)->size;
}

/* ---- finding what an access reaches -------------------------------------------------- */

/* The chain head whose instance holds table offset x, or -1; *k its instance by address,
 * *start that instance's first offset. */
static int tab_find(const rtab *tb, uint64_t x, unsigned *k, uint64_t *start)
{
    int h = -1;
    if (tb->map) {
        if ((x >> tb->ushift) >= tb->nunits || !tb->map[x >> tb->ushift])
            return -1;
        h = tb->map[x >> tb->ushift] - 1;
    } else {
        /* The last head starting at or before x, then back while a span may still hold x. */
        unsigned lo = 0, hi = tb->nheads;
        while (lo < hi) {
            const unsigned mid = (lo + hi) / 2;
            if (tb->rec[tb->heads[mid]].lo <= x)
                lo = mid + 1;
            else
                hi = mid;
        }
        for (unsigned q = lo; q-- > 0 && tb->maxhi[q] > x;) {
            const rrec *rc = &tb->rec[tb->heads[q]];
            if (x >= rc->hi)
                continue;
            const uint64_t kk = rc->gstride ? (x - rc->lo) / rc->gstride : 0;
            if (kk < rc->gcount && x < rc->lo + kk * rc->gstride + rc->gw) {
                h = tb->heads[q];
                break;
            }
        }
        if (h < 0)
            return -1;
    }
    const rrec *rc = &tb->rec[h];
    const uint64_t kk = rc->gstride ? (x - rc->lo) / rc->gstride : 0;
    *k = (unsigned)kk;
    *start = rc->lo + kk * rc->gstride;
    return h;
}

/* What serves an access in one register: the entry (for a window, the inner one), its
 * instance, the register's first offset and width. */
typedef struct hit {
    const uam_reg *r;
    unsigned       i;
    uint64_t       start;   /* table offset of the register's first byte */
    unsigned       w;       /* what it covers in table offsets */
} hit;

/* In chain `h` of tb, the first entry for dir whose condition holds, and its instance. */
static const uam_reg *pick(const void *base, const rtab *tb, int h, unsigned k, unsigned dir,
                           unsigned *i)
{
    for (int e = h; e >= 0; e = (int)tb->rec[e].next - 1) {
        const uam_reg *r = &tb->t->regs[e];
        if (!(tb->rec[e].dir & dir))
            continue;
        if ((r->flags & UAM_REG_COND) && !regs_cond_holds(base, &r->cond))
            continue;
        if (r->flags & UAM_REG_BANK) {
            const uint64_t sel = regs_load((const char *)base + r->bank.at, r->bank.width)
                               & r->bank.mask;
            if (sel >= regs_count(r))
                return NULL;
            *i = (unsigned)sel;
        } else {
            *i = k;
        }
        return r;
    }
    return NULL;
}

/* The register an access at table offset x reaches, for dir: true with *out, false when
 * x is unlisted (*out->w still says how far the register reaching x covers, 0: one). */
static bool reach(const uam_reg_device *rd, const regs_index *ix, uint64_t x, unsigned dir,
                  hit *out)
{
    const rtab *tb = &ix->tabs[0];
    unsigned k = 0;
    uint64_t start = 0;
    out->w = 0;
    const int h = tab_find(tb, x, &k, &start);
    if (h < 0)
        return false;
    out->start = start;
    out->w = tb->rec[h].gw;
    unsigned i = 0;
    const uam_reg *r = pick(rd->base, tb, h, k, dir, &i);
    if (!r)
        return false;
    if (r->flags & UAM_REG_WINDOW) {
        const rtab *in = &ix->tabs[tb->rec[r - tb->t->regs].wtab];
        const uint64_t v = regs_load((const char *)rd->base + r->index.at, r->index.width)
                         & r->index.mask;
        unsigned k2 = 0;
        uint64_t s2 = 0;
        const int h2 = tab_find(in, v, &k2, &s2);
        if (h2 < 0)
            return false;
        r = pick(rd->base, in, h2, k2, dir, &i);
        if (!r)
            return false;
    }
    out->r = r;
    out->i = i;
    return true;
}

/* ---- reading and writing one register ------------------------------------------------ */

enum { OP_READ, OP_WRITE, OP_PEEK };

static uam_status reg_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    if (r->read) {
        uint64_t x = 0;
        const uam_status st = r->read(rd, r, i, &x);
        *v = x & uam_mask(8u * r->width);
        return st;
    }
    *v = r->store != UAM_REG_NONE ? regs_stored(rd->base, r, i)
                                  : r->reset & uam_mask(8u * r->width);
    return UAM_OK;
}

static uam_status reg_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t off,
                           uint64_t *v)
{
    const uam_reg_view view = { rd->table, rd->base, rd->slot_shift };
    return uam_regs_value(&rd->dev, &view, r, i, off, v);
}

/* The rc bits of the lanes m read are cleared. */
static void reg_read_clear(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t m)
{
    if (!r->rc || r->store != UAM_REG_INT)
        return;
    void *p = regs_storage(rd->base, r, i);
    const unsigned sw = regs_swidth(r);
    regs_store(p, sw, regs_load(p, sw) & ~((r->rc & m & uam_mask(8u * r->width)) << r->slsb));
}

static uam_status reg_write(uam_reg_device *rd, const rtab *tb, const uam_reg *r, unsigned i,
                            uint64_t v, uint64_t m)
{
    const uint64_t wm = uam_mask(8u * r->width);
    v &= wm;
    m &= wm;
    if (r->flags & ALIAS_FLAGS) {
        const uam_reg *t = &tb->t->regs[r->alias];
        const unsigned ti = i < regs_count(t) ? i : 0, tsw = regs_swidth(t);
        void *p = regs_storage(rd->base, t, ti);
        const uint64_t twm = uam_mask(8u * t->width), x = v & m & t->wmask & twm;
        const uint64_t s = regs_load(p, tsw);
        uint64_t cur = (s >> t->slsb) & twm;
        if (r->flags & UAM_REG_ALIAS_SET)
            cur |= x;
        else if (r->flags & UAM_REG_ALIAS_CLR)
            cur &= ~x;
        else
            cur ^= x;
        regs_store(p, tsw, (s & ~(twm << t->slsb)) | (cur << t->slsb));
    }
    uint64_t old = r->reset & wm;
    void *p = r->store != UAM_REG_NONE ? regs_storage(rd->base, r, i) : NULL;
    const unsigned sw = regs_swidth(r);
    if (r->store == UAM_REG_INT) {
        const uint64_t s = regs_load(p, sw);
        old = (s >> r->slsb) & wm;
        uint64_t n = (old & ~(r->wmask & m)) | (v & r->wmask & m);
        n &= ~(v & r->w1c & m);
        n |= v & r->w1s & m;
        regs_store(p, sw, (s & ~(wm << r->slsb)) | ((n & wm) << r->slsb));
    } else if (r->store == UAM_REG_LINE) {
        uam_signal *sg = p;
        old = sg->level != 0;
        if (m & 1)
            uam_signal_set(sg, (v & m) != 0);
    }
    if (r->write) {
        const uam_status st = r->write(rd, r, i, old, v & m, m);
        if (st != UAM_OK)
            return st;
    }
    if (r->sc && r->store == UAM_REG_INT)
        regs_store(p, sw, regs_load(p, sw) & ~((r->sc & wm) << r->slsb));
    return UAM_OK;
}

/* ---- the engine ---------------------------------------------------------------------- */

static uam_status unlisted(uam_reg_device *rd, int op, uint64_t off, unsigned size,
                           uint64_t *val, uint64_t bmask)
{
    const uam_reg_table *t = rd->table;
    switch (t->unlisted) {
    case UAM_REGS_FAULT:
        return UAM_ERR_FAULT;
    case UAM_REGS_OTHER:
        if (op == OP_PEEK)
            return UAM_ERR_FAULT;
        if (op == OP_READ) {
            uint64_t v = 0;
            const uam_status st = t->other_read(rd, NULL, (unsigned)off, &v);
            *val = v & uam_mask(8u * size);
            return st;
        }
        return t->other_write(rd, NULL, (unsigned)off, 0, *val & uam_mask(8u * size),
                              bmask ? bmask : uam_mask(8u * size));
    default:
        if (op != OP_WRITE)
            *val = 0;
        return UAM_OK;
    }
}

/* One register serves the whole access (UAM_REGS_WHOLE, or a slot hit). */
static uam_status serve_whole(uam_reg_device *rd, const regs_index *ix, uint64_t x,
                              uint64_t off, unsigned size, int op, uint64_t *val,
                              uint64_t bmask)
{
    hit h;
    if (!reach(rd, ix, x, op == OP_WRITE ? DIR_WR : DIR_RD, &h))
        return unlisted(rd, op, off, size, val, bmask);
    const uint64_t wm = uam_mask(8u * h.r->width);
    if (op == OP_WRITE) {
        const unsigned n = size < h.r->width ? size : h.r->width;
        const uint64_t m = bmask ? bmask & wm : wm;
        return reg_write(rd, &ix->tabs[0], h.r, h.i, *val & uam_mask(8u * n), m);
    }
    uint64_t v = 0;
    const uam_status st = op == OP_PEEK ? reg_peek(rd, h.r, h.i, x, &v)
                                        : reg_read(rd, h.r, h.i, &v);
    if (st != UAM_OK)
        return st;
    if (op == OP_READ)
        reg_read_clear(rd, h.r, h.i, wm);
    *val = v & uam_mask(8u * size);
    return UAM_OK;
}

/* Byte lanes: the access's bytes split by register, numbered in the device's order. */
static uam_status serve_lanes(uam_reg_device *rd, const regs_index *ix, uint64_t off,
                              unsigned size, int op, uint64_t *val, uint64_t bmask)
{
    const bool be = uam_device_ops_of(&rd->dev)->endian & UAM_ACC_BE;
    const unsigned dir = op == OP_WRITE ? DIR_WR : DIR_RD;
    hit segs[8];
    unsigned a[8], b[8], n = 0;   /* each register's bytes [a, b) of the access */
    bool gap = false;
    for (unsigned q = 0; q < size;) {
        hit h;
        const bool ok = reach(rd, ix, off + q, dir, &h);
        unsigned span = 1;
        if (h.w)
            span = (unsigned)(h.start + h.w - (off + q));
        if (span > size - q)
            span = size - q;
        if (!ok) {
            if (q == 0)
                return unlisted(rd, op, off, size, val, bmask);
            gap = true;
        } else {
            segs[n] = h;
            a[n] = q;
            b[n] = q + span;
            n++;
        }
        q += span;
    }
    if (gap && rd->table->unlisted == UAM_REGS_FAULT)
        return UAM_ERR_FAULT;
    const uint64_t in = op == OP_WRITE ? *val : 0;
    uint64_t acc = 0;
    for (unsigned s = 0; s < n; s++) {
        const hit *h = &segs[s];
        const unsigned W = h->r->width;
        uint64_t rv = 0, m = 0;
        for (unsigned q = a[s]; q < b[s]; q++) {
            const unsigned rk = (unsigned)(off + q - h->start);
            const unsigned rsh = 8 * (be ? W - 1 - rk : rk), ash = 8 * (be ? size - 1 - q : q);
            if (op == OP_WRITE && bmask && !((bmask >> ash) & 0xFF))
                continue;
            m |= UINT64_C(0xFF) << rsh;
            if (op == OP_WRITE)
                rv |= ((in >> ash) & 0xFF) << rsh;
        }
        if (op == OP_WRITE) {
            if (!m)
                continue;
            const uam_status st = reg_write(rd, &ix->tabs[0], h->r, h->i, rv, m);
            if (st != UAM_OK)
                return st;
            continue;
        }
        const uam_status st = op == OP_PEEK ? reg_peek(rd, h->r, h->i, h->start, &rv)
                                            : reg_read(rd, h->r, h->i, &rv);
        if (st != UAM_OK)
            return st;
        if (op == OP_READ)
            reg_read_clear(rd, h->r, h->i, m);
        for (unsigned q = a[s]; q < b[s]; q++) {
            const unsigned rk = (unsigned)(off + q - h->start);
            const unsigned rsh = 8 * (be ? W - 1 - rk : rk), ash = 8 * (be ? size - 1 - q : q);
            acc |= ((rv >> rsh) & 0xFF) << ash;
        }
    }
    if (op != OP_WRITE)
        *val = acc;
    return UAM_OK;
}

static uam_status __attribute__((noinline))
engine(uam_reg_device *rd, uint64_t off, unsigned size, int op, uint64_t *val, uint64_t bmask)
{
    regs_index *ix = index_of(rd);
    const unsigned was = ix->size;
    ix->size = size;
    uam_status st;
    const unsigned s = rd->slot_shift;
    if (s) {
        const uint64_t w = UINT64_C(1) << s, at = off & (w - 1);
        const bool hitp = (uam_device_ops_of(&rd->dev)->endian & UAM_ACC_BE) ? at + size == w
                                                                             : at == 0;
        if (!hitp) {
            if (op != OP_WRITE)
                *val = 0;
            st = UAM_OK;
        } else {
            st = serve_whole(rd, ix, off >> s, off, size, op, val, bmask);
        }
    } else if (rd->table->flags & UAM_REGS_WHOLE) {
        st = serve_whole(rd, ix, off, off, size, op, val, bmask);
    } else {
        st = serve_lanes(rd, ix, off, size, op, val, bmask);
    }
    ix->size = was;
    return st;
}

static uam_status __attribute__((noinline))
op_slow(uam_reg_device *rd, uint64_t off, unsigned size, int op, uint64_t *val, uint64_t bmask)
{
    const uam_status st = engine(rd, off, size, op, val, bmask);
    if (st == UAM_OK && op != OP_PEEK && rd->table->after)
        rd->table->after(rd, op == OP_WRITE);
    return st;
}

uam_status uam_regs_access(uam_reg_device *rd, uint64_t off, unsigned size, bool write,
                           uint64_t *val, uint64_t mask)
{
    return op_slow(rd, off, size, write ? OP_WRITE : OP_READ, val, write ? mask : 0);
}

/* The fast paths. Each needs a direct map and an entry of one instance with no bank, window
 * or alias that the access selects, and serves it as the engine's serve_whole does (the
 * engine's lane rule gives the same for an access of the register's full width at its
 * offset): its storage or one callback, then `after`. Anything else goes to the engine
 * unchanged.
 *
 * - Inline in the ops: no slot shift, an entry alone at its offset with no condition, the
 *   access its full width at its offset.
 * - more_read, more_write, without a slot shift: the access the full width of a short
 *   chain at its offset (FAST_CHAIN). The chain is walked from its rchain in the engine's
 *   order: the first entry whose direction fits and whose condition holds.
 * - more_read, more_write, with a slot shift: the access is put through the slot rule (a
 *   miss goes to the engine, which reads 0 and writes nothing), then the slot's entry
 *   alone or its chain, as above, at any access size (the slot rule serves whole
 *   registers).
 *
 * The ops reach more_read and more_write only for a chain's head or a slot shift, and
 * with their own arguments: what the inline path found is looked up again, so that the
 * inline path compiles as it did before chains had a fast path of their own (handing it
 * on costs the inline path registers, measured: a few percent on every access it
 * serves). */

static inline const rchain *chain_of(const regs_index *ix, const rrec *rc)
{
    return (const rchain *)(const void *)((const char *)ix + rc->chain);
}

/* In short chain c, the entry an access in direction dir selects if the fast path can
 * serve it (*fast, *sw: what it may do, its storage width); NULL: the engine serves the
 * access (no entry selected: the unlisted rule; or one the fast path does not serve). */
static inline __attribute__((always_inline)) const uam_reg *
chain_pick(const uam_reg_device *rd, const rchain *c, unsigned dir, unsigned *fast,
           unsigned *sw)
{
    const char *base = rd->base;
    const unsigned w = dir == DIR_WR;
    for (const rlink *l = c->l[w], *end = c->l[w] + c->n[w]; l < end; l++) {
        if (l->cw && (regs_load(base + l->cat, l->cw) & l->cmask) != l->cval)
            continue;
        if (!(l->fast & (dir == DIR_WR ? FAST_WR | FAST_WR_CB : FAST_RD | FAST_RD_CB)))
            return NULL;
        *fast = l->fast;
        *sw = l->sw;
        return l->r;
    }
    return NULL;
}

/* With a slot shift: the entry the access's slot selects, if the fast path can serve it. */
static inline __attribute__((always_inline)) const uam_reg *
slot_pick(const uam_reg_device *rd, const regs_index *ix, uint64_t off, unsigned size,
          unsigned dir, unsigned *fast, unsigned *sw)
{
    const rtab *tb = ix->tabs;
    const unsigned s = rd->slot_shift;
    const uint64_t w = UINT64_C(1) << s, at = off & (w - 1);
    const bool hitp = (uam_device_ops_of(&rd->dev)->endian & UAM_ACC_BE) ? at + size == w
                                                                         : at == 0;
    const uint64_t u = (off >> s) >> tb->ushift;
    if (!hitp || !tb->map || u >= tb->nunits || !tb->map[u])
        return NULL;
    const unsigned h = tb->map[u] - 1u;
    const rrec *rc = &tb->rec[h];
    if (rc->fast & FAST_CHAIN)
        return chain_pick(rd, chain_of(ix, rc), dir, fast, sw);
    if (!(rc->fast & (dir == DIR_WR ? FAST_WR | FAST_WR_CB : FAST_RD | FAST_RD_CB)))
        return NULL;
    *fast = rc->fast;
    *sw = rc->sw;
    return &tb->t->regs[h];
}

/* The mask of w bytes, w 1 to 8 (uam_mask without its test for 64 bits). */
static inline uint64_t bytes_mask(unsigned w)
{
    return UINT64_MAX >> (64u - 8u * w);
}

/* Serving the entry picked: a read of `size` bytes (the register's own width without a
 * slot shift), as serve_whole does. */
static inline __attribute__((always_inline)) uam_status
fast_read(uam_reg_device *rd, regs_index *ix, const uam_reg *r, unsigned f, unsigned sw,
          unsigned size, uint64_t *val)
{
    const uint64_t m = bytes_mask(size < r->width ? size : r->width);
    if (f & FAST_RD) {
        *val = (regs_load((char *)rd->base + r->at, sw) >> r->slsb) & m;
    } else {
        uint64_t x = 0;
        ix->size = size;   /* left set after the access, as the inline path leaves it */
        const uam_status st = r->read(rd, r, 0, &x);
        if (st != UAM_OK)
            return st;
        *val = x & m;
    }
    if (rd->table->after)
        rd->table->after(rd, false);
    return UAM_OK;
}

static inline __attribute__((always_inline)) uam_status
fast_write(uam_reg_device *rd, regs_index *ix, const uam_reg *r, unsigned f, unsigned sw,
           unsigned size, uint64_t val)
{
    const uint64_t wm = bytes_mask(r->width);
    const uint64_t v = val & bytes_mask(size < r->width ? size : r->width);
    uint64_t old = r->reset & wm;
    if (r->store == UAM_REG_INT) {
        void *p = (char *)rd->base + r->at;
        const uint64_t s = regs_load(p, sw);
        old = (s >> r->slsb) & wm;
        uint64_t n = (old & ~r->wmask) | (v & r->wmask);
        n &= ~(v & r->w1c);
        n |= v & r->w1s;
        regs_store(p, sw, (s & ~(wm << r->slsb)) | ((n & wm) << r->slsb));
    }
    if (f & FAST_WR_CB) {
        ix->size = size;
        const uam_status st = r->write(rd, r, 0, old, v, wm);
        if (st != UAM_OK)
            return st;
    }
    if (rd->table->after)
        rd->table->after(rd, true);
    return UAM_OK;
}

/* The chain pick without a slot shift: the access the full width of a short chain at its
 * offset. */
static inline __attribute__((always_inline)) const uam_reg *
chain_at(const uam_reg_device *rd, const regs_index *ix, uint64_t off, unsigned size,
         unsigned dir, unsigned *fast, unsigned *sw)
{
    const rtab *tb = ix->tabs;
    const uint64_t u = off >> tb->ushift;
    if (!tb->map || u >= tb->nunits || !tb->map[u])
        return NULL;
    const rrec *rc = &tb->rec[tb->map[u] - 1u];
    if (!(rc->fast & FAST_CHAIN) || size != rc->gw || off != rc->lo)
        return NULL;
    return chain_pick(rd, chain_of(ix, rc), dir, fast, sw);
}

/* The chain or slot path, else the engine. */
static uam_status __attribute__((noinline))
more_read(uam_reg_device *rd, uint64_t off, unsigned size, uint64_t *val)
{
    regs_index *ix = index_of(rd);
    unsigned f, sw;
    const uam_reg *r = rd->slot_shift ? slot_pick(rd, ix, off, size, DIR_RD, &f, &sw)
                                      : chain_at(rd, ix, off, size, DIR_RD, &f, &sw);
    if (!r)
        return op_slow(rd, off, size, OP_READ, val, 0);
    return fast_read(rd, ix, r, f, sw, size, val);
}

static uam_status __attribute__((noinline))
more_write(uam_reg_device *rd, uint64_t off, unsigned size, uint64_t val)
{
    regs_index *ix = index_of(rd);
    unsigned f, sw;
    const uam_reg *r = rd->slot_shift ? slot_pick(rd, ix, off, size, DIR_WR, &f, &sw)
                                      : chain_at(rd, ix, off, size, DIR_WR, &f, &sw);
    if (!r)
        return op_slow(rd, off, size, OP_WRITE, &val, 0);
    return fast_write(rd, ix, r, f, sw, size, val);
}

int uam_regs_route(const uam_reg_device *rd, uint64_t off, unsigned size, bool write)
{
    const regs_index *ix = index_of(rd);
    const rtab *tb = ix->tabs;
    const unsigned dir = write ? DIR_WR : DIR_RD;
    unsigned f = 0, sw = 0;
    if (rd->slot_shift)
        return slot_pick(rd, ix, off, size, dir, &f, &sw) ? UAM_REGS_ROUTE_MORE
                                                           : UAM_REGS_ROUTE_ENGINE;
    const uint64_t u = off >> tb->ushift;
    if (!tb->map || u >= tb->nunits || !tb->map[u])
        return UAM_REGS_ROUTE_ENGINE;
    const unsigned e = tb->map[u] - 1u;
    const rrec *rc = &tb->rec[e];
    const uam_reg *r = &tb->t->regs[e];
    if (size != r->width || off != r->off)
        return UAM_REGS_ROUTE_ENGINE;
    if (rc->fast & (write ? FAST_WR | FAST_WR_CB : FAST_RD | FAST_RD_CB))
        return UAM_REGS_ROUTE_ALONE;
    return chain_at(rd, ix, off, size, dir, &f, &sw) ? UAM_REGS_ROUTE_MORE
                                                     : UAM_REGS_ROUTE_ENGINE;
}

uam_status uam_regs_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uam_reg_device *rd = (uam_reg_device *)d;
    regs_index *ix = index_of(rd);
    const rtab *tb = ix->tabs;
    const uint64_t u = off >> tb->ushift;
    if (tb->map && u < tb->nunits && !rd->slot_shift) {
        const unsigned e = tb->map[u];
        const rrec *rc = e ? &tb->rec[e - 1] : NULL;
        const uam_reg *r = e ? &tb->t->regs[e - 1] : NULL;
        if (e && (rc->fast & (FAST_RD | FAST_RD_CB)) && size == r->width && off == r->off) {
            uam_status st = UAM_OK;
            if (rc->fast & FAST_RD) {
                *val = (regs_load((char *)rd->base + r->at, rc->sw) >> r->slsb)
                     & uam_mask(8u * size);
            } else {
                uint64_t x = 0;
                ix->size = size;
                st = r->read(rd, r, 0, &x);
                *val = x & uam_mask(8u * size);
            }
            if (st == UAM_OK && rd->table->after)
                rd->table->after(rd, false);
            return st;
        }
        if (e && (rc->fast & FAST_CHAIN))
            return more_read(rd, off, size, val);
    }
    if (rd->slot_shift)
        return more_read(rd, off, size, val);
    return op_slow(rd, off, size, OP_READ, val, 0);
}

uam_status uam_regs_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    uam_reg_device *rd = (uam_reg_device *)d;
    regs_index *ix = index_of(rd);
    const rtab *tb = ix->tabs;
    const uint64_t u = off >> tb->ushift;
    if (tb->map && u < tb->nunits && !rd->slot_shift) {
        const unsigned e = tb->map[u];
        const rrec *rc = e ? &tb->rec[e - 1] : NULL;
        const uam_reg *r = e ? &tb->t->regs[e - 1] : NULL;
        if (e && (rc->fast & (FAST_WR | FAST_WR_CB)) && size == r->width && off == r->off) {
            const uint64_t wm = uam_mask(8u * size), v = val & wm;
            uint64_t old = r->reset & wm;
            if (r->store == UAM_REG_INT) {
                void *p = (char *)rd->base + r->at;
                const uint64_t s = regs_load(p, rc->sw);
                old = (s >> r->slsb) & wm;
                uint64_t n = (old & ~r->wmask) | (v & r->wmask);
                n &= ~(v & r->w1c);
                n |= v & r->w1s;
                regs_store(p, rc->sw, (s & ~(wm << r->slsb)) | ((n & wm) << r->slsb));
            }
            uam_status st = UAM_OK;
            if (rc->fast & FAST_WR_CB) {
                ix->size = size;
                st = r->write(rd, r, 0, old, v, wm);
            }
            if (st == UAM_OK && rd->table->after)
                rd->table->after(rd, true);
            return st;
        }
        if (e && (rc->fast & FAST_CHAIN))
            return more_write(rd, off, size, val);
    }
    if (rd->slot_shift)
        return more_write(rd, off, size, val);
    return op_slow(rd, off, size, OP_WRITE, &val, 0);
}

uam_status uam_regs_write_masked(uam_device *d, uint64_t off, unsigned size, uint64_t val,
                                 uint64_t mask)
{
    return op_slow((uam_reg_device *)d, off, size, OP_WRITE, &val,
                   mask ? mask : uam_mask(8u * size));
}

uam_status uam_regs_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    return engine((uam_reg_device *)d, off, size, OP_PEEK, val, 0);
}

/* ---- reset (17.5) -------------------------------------------------------------------- */

void uam_regs_reset(uam_brick *b, uam_reset_kind kind)
{
    uam_reg_device *rd = (uam_reg_device *)uam_device_of(b);
    const regs_index *ix = index_of(rd);
    for (unsigned k = 0; k < ix->ntabs; k++) {
        const uam_reg_table *t = ix->tabs[k].t;
        for (unsigned e = 0; e < t->nregs; e++) {
            const uam_reg *r = &t->regs[e];
            if ((r->flags & UAM_REG_KEEP) || r->store == UAM_REG_NONE)
                continue;
            for (unsigned i = 0; i < regs_count(r); i++) {
                void *p = regs_storage(rd->base, r, i);
                if (r->store == UAM_REG_LINE) {
                    uam_signal_set(p, r->reset != 0);
                    continue;
                }
                const unsigned sw = regs_swidth(r);
                const uint64_t wm = uam_mask(8u * r->width);
                regs_store(p, sw, (regs_load(p, sw) & ~(wm << r->slsb))
                                  | ((r->reset & wm) << r->slsb));
            }
        }
    }
    if (rd->table->reset)
        rd->table->reset(rd, kind);
}

/* ---- save and restore: running the plan ---------------------------------------------- */

static void put_le(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned k = 0; k < n; k++)
        p[k] = (uint8_t)(v >> (8 * k));
}

static uint64_t get_le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    for (unsigned k = 0; k < n; k++)
        v |= (uint64_t)p[k] << (8 * k);
    return v;
}

static const unsigned int_width[] = { [F_U8] = 1, [F_U16] = 2, [F_U32] = 4, [F_U64] = 8 };

static void run_save(const uam_reg_device *rd, const regs_index *ix, const rstep *s,
                     uam_state_writer *w)
{
    uint8_t buf[RUN_MAX];
    size_t n = 0;
    const char *base = rd->base;
    for (uint32_t f = s->first; f < s->first + s->n; f++) {
        const rfield *fl = &ix->fields[f];
        const char *p = base + fl->at;
        switch (fl->kind) {
        case F_BOOL: { bool v; memcpy(&v, p, sizeof(v)); buf[n++] = v ? 1 : 0; break; }
        case F_SIG: buf[n++] = (uint8_t)((const uam_signal *)(const void *)p)->level; break;
        case F_BYTES:
            put_le(buf + n, fl->len, 8);
            memcpy(buf + n + 8, p, fl->len);
            n += 8 + fl->len;
            break;
        default: {
            const unsigned wd = int_width[fl->kind];
            put_le(buf + n, regs_load(p, wd), wd);
            n += wd;
        }
        }
    }
    uam_state_put_raw(w, buf, n);
}

/* false: the stream failed (nothing past the failure is written). */
static bool run_restore(uam_reg_device *rd, const regs_index *ix, const rstep *s,
                        uam_state_reader *r)
{
    const uint8_t *q = uam_state_take(r, s->bytes);
    if (!q)
        return false;
    char *base = rd->base;
    for (uint32_t f = s->first; f < s->first + s->n; f++) {
        const rfield *fl = &ix->fields[f];
        char *p = base + fl->at;
        switch (fl->kind) {
        case F_BOOL: { const bool v = *q++ != 0; memcpy(p, &v, sizeof(v)); break; }
        case F_SIG: ((uam_signal *)(void *)p)->level = *q++ != 0; break;
        case F_BYTES: {
            const uint64_t len = get_le(q, 8);
            if (len != fl->len) {
                uam_state_fail(r, "saved array is %llu bytes, expected %zu",
                               (unsigned long long)len, (size_t)fl->len);
                return false;
            }
            memcpy(p, q + 8, fl->len);
            q += 8 + fl->len;
            break;
        }
        default: {
            const unsigned wd = int_width[fl->kind];
            regs_store(p, wd, get_le(q, wd));
            q += wd;
        }
        }
    }
    return true;
}

/* An EXPECT read back: the saved u32 against want, the message formatted only when they
 * differ (the text is uam_state_expect_u32's, on "<table> configuration"). */
static void expect_config(const uam_reg_device *rd, uam_state_reader *r, uint32_t want)
{
    const uint32_t got = uam_state_get_u32(r);
    if (!uam_state_ok(r) || got == want)
        return;
    char what[160];
    snprintf(what, sizeof(what), "%s configuration", rd->table->name);
    uam_state_fail(r, "%s is %u in the snapshot but %u in this machine", what, (unsigned)got,
                   (unsigned)want);
}

/* A part whose repeats are counted in the device: through the stream's own calls. */
static void dyn_item(uam_reg_device *rd, const uam_save_item *it, size_t base_at, bool ingroup,
                     unsigned k, uam_state_writer *w, uam_state_reader *r);

/* An integer of wd bytes at p, through put_uN / get_uN. */
static void dyn_int(void *p, unsigned wd, uam_state_writer *w, uam_state_reader *r)
{
    if (w) {
        const uint64_t v = regs_load(p, wd);
        switch (wd) {
        case 1: uam_state_put_u8(w, (uint8_t)v); break;
        case 2: uam_state_put_u16(w, (uint16_t)v); break;
        case 4: uam_state_put_u32(w, (uint32_t)v); break;
        default: uam_state_put_u64(w, v); break;
        }
        return;
    }
    switch (wd) {
    case 1: regs_store(p, 1, uam_state_get_u8(r)); break;
    case 2: regs_store(p, 2, uam_state_get_u16(r)); break;
    case 4: regs_store(p, 4, uam_state_get_u32(r)); break;
    default: regs_store(p, 8, uam_state_get_u64(r)); break;
    }
}

static void dyn_reg(uam_reg_device *rd, const uam_reg *reg, bool one, unsigned k,
                    uam_state_writer *w, uam_state_reader *r)
{
    const unsigned n = regs_count(reg);
    for (unsigned i = one ? k : 0; i < (one ? k + 1 : n); i++) {
        const unsigned sw = regs_swidth(reg);
        if (i >= n) {   /* a repeat past the register's instances: zeros, read back unused */
            static const uint8_t zero[8];
            const unsigned nb = reg->store == UAM_REG_LINE ? 1 : sw;
            if (w)
                uam_state_put_raw(w, zero, nb);
            else if (!uam_state_take(r, nb))
                return;
            continue;
        }
        void *p = regs_storage(rd->base, reg, i);
        if (reg->store == UAM_REG_LINE) {
            if (w)
                uam_state_put_signal(w, p);
            else
                uam_state_get_signal(r, p);
            continue;
        }
        dyn_int(p, sw, w, r);
    }
}

static void dyn_one(uam_reg_device *rd, const uam_save_item *it, char *p, size_t at,
                    unsigned rep, uam_state_writer *w, uam_state_reader *r)
{
    switch (it->kind) {
    case UAM_SAVE_U8:
    case UAM_SAVE_U16:
    case UAM_SAVE_U32:
    case UAM_SAVE_U64:
        dyn_int(p, (unsigned)item_width(it), w, r);
        break;
    case UAM_SAVE_BOOL: {
        bool v;
        if (w) {
            memcpy(&v, p, sizeof(v));
            uam_state_put_bool(w, v);
        } else {
            v = uam_state_get_bool(r);
            memcpy(p, &v, sizeof(v));
        }
        break;
    }
    case UAM_SAVE_BYTES:
        if (w) uam_state_put_bytes(w, p, it->len); else uam_state_get_bytes(r, p, it->len);
        break;
    case UAM_SAVE_SIGNAL:
        if (w) uam_state_put_signal(w, (uam_signal *)(void *)p);
        else uam_state_get_signal(r, (uam_signal *)(void *)p);
        break;
    case UAM_SAVE_TIMER:
        if (w) uam_state_put_timer(w, (uam_timer *)(void *)p);
        else uam_state_get_timer(r, (uam_timer *)(void *)p);
        break;
    case UAM_SAVE_GROUP:
        for (unsigned q = 0; q < it->nitems; q++)
            dyn_item(rd, &it->items[q], at, true, rep, w, r);
        break;
    default:
        break;
    }
}

static void dyn_item(uam_reg_device *rd, const uam_save_item *it, size_t base_at, bool ingroup,
                     unsigned k, uam_state_writer *w, uam_state_reader *r)
{
    char *base = rd->base;
    if (it->kind == UAM_SAVE_REG) {
        dyn_reg(rd, &rd->table->regs[it->reg], ingroup, k, w, r);
        return;
    }
    if (it->kind == UAM_SAVE_EXPECT) {
        const unsigned wd = it->len ? it->len : 4;
        const uint32_t v = (uint32_t)regs_load(base + base_at + it->at, wd);
        if (w)
            uam_state_put_u32(w, v);
        else
            expect_config(rd, r, v);
        return;
    }
    if (it->kind == UAM_SAVE_CALL) {
        if (w)
            it->save(rd, w);
        else
            it->restore(rd, r);
        return;
    }
    const unsigned n = it->count == UAM_SAVE_COUNT_AT
                     ? (unsigned)regs_load(base + it->count_at, 4)
                     : (it->count > 1 ? it->count : 1);
    const size_t stride = it->stride ? it->stride : item_width(it);
    for (unsigned rep = 0; rep < n; rep++) {
        if (r && !uam_state_ok(r))
            return;
        const size_t at = base_at + it->at + rep * stride;
        dyn_one(rd, it, base + at, at, rep, w, r);
    }
}

void uam_regs_save(uam_brick *b, uam_state_writer *w)
{
    uam_reg_device *rd = (uam_reg_device *)uam_device_of(b);
    const regs_index *ix = index_of(rd);
    char *base = rd->base;
    for (uint32_t k = 0; k < ix->nsteps; k++) {
        const rstep *s = &ix->steps[k];
        switch (s->kind) {
        case S_RUN: run_save(rd, ix, s, w); break;
        case S_TIMER: uam_state_put_timer(w, (const uam_timer *)(const void *)(base + s->at)); break;
        case S_EXPECT: uam_state_put_u32(w, (uint32_t)regs_load(base + s->at, s->len)); break;
        case S_BYTES: uam_state_put_bytes(w, base + s->at, s->len); break;
        case S_CALL: s->item->save(rd, w); break;
        case S_DYN: dyn_item(rd, s->item, s->at, s->ingroup, s->k, w, NULL); break;
        }
    }
}

void uam_regs_restore(uam_brick *b, uam_state_reader *r)
{
    uam_reg_device *rd = (uam_reg_device *)uam_device_of(b);
    const regs_index *ix = index_of(rd);
    char *base = rd->base;
    for (uint32_t k = 0; k < ix->nsteps && uam_state_ok(r); k++) {
        const rstep *s = &ix->steps[k];
        switch (s->kind) {
        case S_RUN: run_restore(rd, ix, s, r); break;
        case S_TIMER: uam_state_get_timer(r, (uam_timer *)(void *)(base + s->at)); break;
        case S_EXPECT: expect_config(rd, r, (uint32_t)regs_load(base + s->at, s->len)); break;
        case S_BYTES: uam_state_get_bytes(r, base + s->at, s->len); break;
        case S_CALL: s->item->restore(rd, r); break;
        case S_DYN: dyn_item(rd, s->item, s->at, s->ingroup, s->k, NULL, r); break;
        }
    }
    if (uam_state_ok(r) && rd->table->restored)
        rd->table->restored(rd);
}

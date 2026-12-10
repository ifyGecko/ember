/*
 * Uninitialised-read support: the bitmap of written pages, its place in snapshots, and the
 * arming of the bus's lazily filled pages. See uam/uninit.h.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/instrument.h"
#include "uam/uninit.h"
#include "uam/machine_core.h"

/* The instrument (type "uninit"); the machine points at it while it is placed
 * (m->uninit), for the heap's fill and the snapshot's write tracking. */
struct uam_uninit {
    uam_instrument   base;
    uam_machine     *m;
    uam_space       *only;       /* the space it covers (NULL: every space of memory) */
    uint32_t         pattern;
    uint8_t          pat[4];     /* the pattern in the guest's data byte order */
    bool             armed;
    uam_uninit_touch touch[UAM_UNINIT_TOUCHES];
    uint64_t         n_touch;    /* all of them; touch[] holds the first few */
};

/* The spaces of memory it covers, i from 0: its target, or every space of the machine but
 * the harts' register spaces, which hold no RAM. NULL beyond the last. */
static uam_bus *mem_bus(const struct uam_uninit *u, uint32_t *i)
{
    const uam_machine *m = u->m;
    while (*i < m->nspaces && (m->spaces[*i]->regs_of || (u->only && m->spaces[*i] != u->only)))
        (*i)++;
    return *i < m->nspaces ? m->spaces[(*i)++]->bus : NULL;
}

#define FOR_MEM_BUS(u, bus) \
    for (uint32_t bus##_i = 0; ((bus) = mem_bus((u), &bus##_i)) != NULL;)

/* A RAM region whose written pages a snapshot records: one with a bitmap, and the region
 * its store was made for (a store mapped into a further space is recorded once). */
static bool recorded(const uam_region *r)
{
    return r->written && r->store->maps[0].r == r;
}

/* Written pages in snapshots: for each recorded RAM region of every space of memory, in
 * the order of the spaces and then of the map, its base and size and the words, so that a
 * snapshot made over another map is refused. */
static void save(uam_brick *b, uam_state_writer *w)
{
    struct uam_uninit *u = (struct uam_uninit *)(void *)b;
    const uam_bus *bus;
    uint32_t n = 0;
    FOR_MEM_BUS(u, bus)
        for (uint32_t i = 0; i < bus->n_regions; i++)
            n += recorded(bus->regions[i]);
    uam_state_put_u32(w, n);
    FOR_MEM_BUS(u, bus)
        for (uint32_t i = 0; i < bus->n_regions; i++) {
            const uam_region *r = bus->regions[i];
            if (!recorded(r))
                continue;
            const uint64_t words = (((r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT) + 63) >> 6;
            uam_state_put_u64(w, r->base);
            uam_state_put_u64(w, r->size);
            for (uint64_t k = 0; k < words; k++)
                uam_state_put_u64(w, r->written[k]);
        }
}

static void restore(uam_brick *b, uam_state_reader *rd)
{
    struct uam_uninit *u = (struct uam_uninit *)(void *)b;
    uam_bus *bus;
    uint32_t n = 0;
    FOR_MEM_BUS(u, bus)
        for (uint32_t i = 0; i < bus->n_regions; i++)
            n += recorded(bus->regions[i]);
    if (uam_state_get_u32(rd) != n) {
        uam_state_fail(rd, "uninit: the snapshot covers another set of RAM regions");
        return;
    }
    FOR_MEM_BUS(u, bus)
        for (uint32_t i = 0; i < bus->n_regions && uam_state_ok(rd); i++) {
            uam_region *r = bus->regions[i];
            if (!recorded(r))
                continue;
            const uint64_t words = (((r->size + UAM_PAGE_SIZE - 1) >> UAM_PAGE_SHIFT) + 63) >> 6;
            if (uam_state_get_u64(rd) != r->base || uam_state_get_u64(rd) != r->size) {
                uam_state_fail(rd, "uninit: region '%s' is not the one the snapshot recorded",
                               r->name ? r->name : "?");
                return;
            }
            for (uint64_t k = 0; k < words; k++)
                r->written[k] = uam_state_get_u64(rd);
        }
}

static void uninit_disarm(struct uam_uninit *u);

/* Removed (or the machine freed): disarmed, and the written tracking ends: the bus stops
 * following writes unless a snapshot baseline still needs them. */
static void destroy(uam_brick *b)
{
    struct uam_uninit *u = (struct uam_uninit *)(void *)b;
    uam_bus *bus;
    uninit_disarm(u);
    if (!u->m->snap_base)
        FOR_MEM_BUS(u, bus)
            uam_bus_dirty_stop(bus);
    if (u->m->uninit == u)
        u->m->uninit = NULL;
}

/* It alters the guest while armed: memory reads the fill. */
static bool altering(const uam_instrument *i)
{
    return ((const struct uam_uninit *)(const void *)i)->armed;
}

static const uam_instrument_ops uninit_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "uninit", .save = save, .restore = restore,
               .destroy = destroy },
    .altering = altering,
};

static struct uam_uninit *get(const uam_instrument *i)
{
    return i && i->brick.type == &uninit_ops.brick ? (struct uam_uninit *)(uintptr_t)i : NULL;
}

uam_instrument *uam_uninit_create(uam_machine *m, const char *name, uam_brick *target,
                                  uint32_t pattern)
{
    uam_space *only = target ? uam_brick_space(target) : NULL;
    if (!m || (target && (!only || only->regs_of))) {
        uam_log(UAM_LOG_ERROR, "uninit", "%s: the target is no space of memory",
                name ? name : "uninit");
        return NULL;
    }
    if (m->uninit) {
        uam_log(UAM_LOG_ERROR, "uninit", "%s: the machine has a check already (\"%s\")",
                name ? name : "uninit", m->uninit->base.brick.name);
        return NULL;
    }
    struct uam_uninit *u = uam_instrument_new(m, name, sizeof(*u), &uninit_ops, target);
    if (!u)
        return NULL;
    u->m = m;
    u->only = only;
    u->pattern = pattern;
    /* One pattern for every space: in the byte order of the first hart of its space (the
     * one it is on, else the machine's first), or of the hart a tool means. */
    uam_space *ps = only ? only : uam_machine_space(m);
    const uam_hart *h = uam_space_hart(ps) ? uam_space_hart(ps) : uam_machine_default_hart(m);
    const bool be = h && uam_hart_big_endian(h);
    for (unsigned i = 0; i < 4; i++)
        u->pat[i] = (uint8_t)(pattern >> (be ? 24 - 8 * i : 8 * i));
    uam_status st = UAM_OK;
    uam_bus *bus;
    FOR_MEM_BUS(u, bus)
        if (st == UAM_OK)
            st = uam_bus_written_track(bus);
    if (st == UAM_OK)
        st = uam_instrument_save_as(&u->base, "uninit");
    if (st != UAM_OK) {
        uam_instrument_remove(&u->base);
        return NULL;
    }
    m->uninit = u;
    return &u->base;
}

uint32_t uam_uninit_pattern(const uam_instrument *i)
{
    return get(i) ? get(i)->pattern : 0;
}

void uam_uninit_exclude(uam_instrument *i, uam_space *s, uint64_t addr, uint64_t len)
{
    struct uam_uninit *u = get(i);
    if (!u)
        return;
    if (!s)
        s = u->only ? u->only : uam_machine_space(u->m);
    if (s && s->brick.machine == u->m && (!u->only || s == u->only))
        uam_bus_written_mark(s->bus, addr, len);
}

void uam_uninit_boot_done(uam_instrument *i)
{
    struct uam_uninit *u = get(i);
    uam_bus *bus;
    if (u)
        FOR_MEM_BUS(u, bus)
            uam_bus_written_merge(bus);
}

/* The first access to a waiting page. Only reads are kept: a page whose first access is a
 * write is the ordinary case, and says nothing. */
static void observe(void *ctx, const uam_region *r, uint64_t off, bool write)
{
    struct uam_uninit *u = ctx;
    if (write)
        return;
    if (u->n_touch < UAM_UNINIT_TOUCHES) {
        uam_uninit_touch *t = &u->touch[u->n_touch];
        const uam_machine *m = u->m;
        const uam_cpu *cpu = uam_machine_cpu((uam_machine *)m, uam_machine_current_cpu((uam_machine *)m));
        t->cpu = cpu->index;
        t->pc = cpu->insn_pc;   /* a device's DMA shows the last instruction its processor ran */
        t->paddr = r->base + off;
    }
    u->n_touch++;
}

static void uninit_disarm(struct uam_uninit *u)
{
    uam_bus *bus;
    if (!u || !u->armed)
        return;
    FOR_MEM_BUS(u, bus)
        uam_bus_lazy_disarm(bus);
    u->armed = false;
    uam_machine_recheck_instruments(u->m);
}

uam_status uam_uninit_arm(uam_instrument *i)
{
    struct uam_uninit *u = get(i);
    if (!u)
        return UAM_ERR_INVALID;
    u->n_touch = 0;
    uam_status st = UAM_OK;
    uam_bus *bus;
    FOR_MEM_BUS(u, bus)
        if (st == UAM_OK)
            st = uam_bus_lazy_arm(bus, u->pat, observe, u);
    u->armed = true;
    uam_machine_recheck_instruments(u->m);
    if (st != UAM_OK)
        uninit_disarm(u);   /* the spaces armed before the failure */
    return st;
}

void uam_uninit_disarm(uam_instrument *i)
{
    uninit_disarm(get(i));
}

bool uam_uninit_armed(const uam_instrument *i)
{
    return get(i) && get(i)->armed;
}

const uam_uninit_touch *uam_uninit_touches(const uam_instrument *i, size_t *n, uint64_t *total)
{
    const struct uam_uninit *u = get(i);
    *n = u ? (u->n_touch < UAM_UNINIT_TOUCHES ? (size_t)u->n_touch : UAM_UNINIT_TOUCHES) : 0;
    if (total)
        *total = u ? u->n_touch : 0;
    return u ? u->touch : NULL;
}

static void fill(const struct uam_uninit *u, uint64_t addr, uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
        buf[i] = u ? u->pat[(addr + i) & 3] : 0;
}

void uam_uninit_bytes(const uam_instrument *i, uint64_t addr, uint8_t *buf, size_t len)
{
    fill(get(i), addr, buf, len);
}

bool uam_machine_uninit_fills(const uam_machine *m, const uam_space *s)
{
    const struct uam_uninit *u = m->uninit;
    return u && u->armed && (!u->only || u->only == s);
}

void uam_machine_uninit_fill(const uam_machine *m, uint64_t addr, uint8_t *buf, size_t len)
{
    fill(m->uninit, addr, buf, len);
}

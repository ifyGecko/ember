/*
 * remote.c - Remote windows (uam/space.h, uam_space_map_remote): a device region of one
 * machine's address space (the reader's) whose accesses are made in the space of another
 * machine of the world (the owner's), the owner first brought up to the access's time.
 *
 * A window is a brick of the reader's machine, kind device, type "remote-window", named as
 * its region; it holds no state. Its region is a device region, so no access to it takes
 * the inline path: the reader's data TLB never holds the owner's memory, nothing of the
 * reader needs telling when the owner writes it, and a fetch from it faults as one from any
 * device region does. A write lands in the owner's space as a tool's write: its pages are
 * marked dirty there, and code the owner translated from them is dropped through the
 * owner's code-write subscribers (its executors), under the owner's page generations. What
 * the world's runner adds (turn_runner.c): an edge of latency 0 from reader to owner in the
 * lookahead graph, the reader's grant bounded by what bounds the owner, and the catch-up.
 *
 * Nothing here is reached by a machine without a window: the core's access paths, the
 * data TLB and the run loop are unchanged.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/device.h"
#include "uam/machine_core.h"

typedef struct remote_window {
    uam_device       dev;
    uam_space       *owner;          /* the owner's space */
    uint64_t         base, owner_base, size;
    uam_machine     *om;             /* the owner's machine */
    /* From sealing: the owner's index in the world, and both clocks' rates in world units
     * (same: one owner tick per reader tick, no conversion). */
    unsigned         oi;
    bool             same;
    uint64_t         r_hz, r_per, o_hz, o_per, unit;
    bool             told;           /* a refused catch-up was logged */
    uam_remote_stats st;
} remote_window;

static const uam_device_ops window_ops;

static remote_window *window_of(const uam_brick *b)
{
    return b && b->type == &window_ops.brick
           ? UAM_CONTAINER_OF(uam_device_of((uam_brick *)b), remote_window, dev) : NULL;
}

uam_machine *uam_brick_remote_owner(const uam_brick *b)
{
    const remote_window *x = window_of(b);
    return x ? x->om : NULL;
}

/* ---- the catch-up ------------------------------------------------------------------- */

/* Bring the owner up to the reader's time now (the time of the access being served). */
static uam_status catch_up(remote_window *x)
{
    uam_machine *rm = x->dev.brick.machine, *om = x->om;
    const uint64_t now = uam_clock_now(&rm->clock);
    const uint64_t target = x->same ? now
        : uam_world_to_ticks(uam_world_from_ticks(now, x->r_hz, x->r_per, x->unit), x->o_hz,
                             x->o_per, x->unit);
    const uint64_t at = uam_clock_now(&om->clock);
    if (at >= target) {
        x->st.ahead += at > target;
        return UAM_OK;
    }
    if (uam_world_catch_up(rm->world, x->oi, target, rm) == UAM_OK) {
        x->st.catch_ups += uam_clock_now(&om->clock) != at;   /* not one that waits */
        return UAM_OK;
    }
    x->st.refused++;
    if (!x->told) {
        char a[160];
        x->told = true;
        uam_log(UAM_LOG_ERROR, "remote", "%s: an access at tick %llu of %s needs %s brought up "
                "to it, and %s is in a run of its own (a window access from inside the "
                "owner's run): the access faults", uam_brick_path(&x->dev.brick, a, sizeof(a)),
                (unsigned long long)now, uam_machine_name(rm), uam_machine_name(om),
                uam_machine_name(om));
    }
    return UAM_ERR_FAULT;
}

/* ---- the device's ops ---------------------------------------------------------------- */

/* The window is little-endian: what it hands the bus is the owner's bytes read in that order,
 * and the bus turns it into the reader's order, so a hart of either sees memory order. */
static uam_status window_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    remote_window *x = UAM_CONTAINER_OF(dev, remote_window, dev);
    uam_status st = catch_up(x);
    if (st != UAM_OK)
        return st;
    x->st.reads++;
    return uam_bus_tool_read(x->owner->bus, x->owner_base + off, size, UAM_ACC_LE, val);
}

static uam_status window_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    remote_window *x = UAM_CONTAINER_OF(dev, remote_window, dev);
    uam_status st = catch_up(x);
    if (st != UAM_OK)
        return st;
    x->st.writes++;
    x->om->snap_touched = true;   /* its memory changes: uam_world_snapshot_restore_changed */
    return uam_bus_tool_write(x->owner->bus, x->owner_base + off, size, UAM_ACC_LE, val);
}

/* A debugger's read: the owner's bytes as they stand, the owner not run. */
static uam_status window_peek(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    remote_window *x = UAM_CONTAINER_OF(dev, remote_window, dev);
    return uam_bus_read(x->owner->bus, x->owner_base + off, size, UAM_ACC_LE | UAM_ACC_DEBUG,
                        val);
}

/* ---- sealing --------------------------------------------------------------------------- */

static bool overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a <= b + bn - 1 && b <= a + an - 1;
}

/* The owner's range is RAM or ROM wholly, and no device is to be mapped over it. */
static void fit_memory(remote_window *x, uam_fit *f)
{
    bool refused = false;
    const uam_machine *om = x->om;
    for (uint32_t k = 0; k < om->n_joins; k++) {
        const uam_join *j = &om->joins[k];
        if (j->kind == UAM_JOIN_MAP && !j->done && j->space == x->owner
            && overlap(j->base, j->size, x->owner_base, x->size)) {
            uam_fit_refuse(f, &x->dev.brick, &j->dev->brick, "a window reaches RAM or ROM of "
                           "the owner (data only), and the device is mapped over 0x%llx+0x%llx "
                           "of %s's space", (unsigned long long)j->base,
                           (unsigned long long)j->size, uam_machine_name(om));
            refused = true;
        }
    }
    if (refused)
        return;
    const uam_bus *bus = x->owner->bus;
    const uint64_t end = x->owner_base + x->size - 1;
    for (uint64_t a = x->owner_base;;) {
        const uam_region *r = uam_bus_find(bus, a);
        const uam_region *t = r && r->kind == UAM_REGION_ALIAS ? r->target : r;
        if (!t || (t->kind != UAM_REGION_RAM && t->kind != UAM_REGION_ROM)) {
            uam_fit_refuse(f, &x->dev.brick, &x->owner->brick, "a window reaches RAM or ROM "
                           "of the owner (data only), and at 0x%llx %s%s%s",
                           (unsigned long long)a, !r ? "nothing is mapped" : "is region ",
                           r ? r->name : "", r ? (r->kind == UAM_REGION_MMIO ? ", a device's"
                           : r->kind == UAM_REGION_ROMD ? ", a ROM device's" : "") : "");
            return;
        }
        /* on to the next place where what wins may change */
        uint64_t next = r->base + r->size - 1;
        for (uint32_t i = 0; i < bus->n_regions; i++) {
            const uam_region *o = bus->regions[i];
            if (o->disabled)
                continue;
            if (o->base > a && o->base - 1 < next)
                next = o->base - 1;
            if (o->base <= a && o->base + o->size - 1 >= a && o->base + o->size - 1 < next)
                next = o->base + o->size - 1;
        }
        if (next >= end)
            break;
        a = next + 1;
    }
}

/* Windows of one machine onto another: one reader for an owner, no cycle. A second reader
 * would have to stand still until the first passed it, and the first until the second did:
 * neither could run (a lookahead of 0 both ways). */
static void fit_graph(remote_window *x, uam_fit *f)
{
    uam_machine *me = x->dev.brick.machine;
    for (uam_brick *b = uam_fit_world_next(f, NULL, UAM_KIND_DEVICE); b;
         b = uam_fit_world_next(f, b, UAM_KIND_DEVICE)) {
        const remote_window *o = window_of(b);
        if (!o || o == x)
            continue;
        if (o->om == x->om && b->machine != me) {
            uam_fit_refuse(f, &x->dev.brick, b, "two machines have windows onto %s: a machine's "
                           "memory is read through windows of one machine (each would wait for "
                           "the other)", uam_machine_name(x->om));
            break;
        }
    }
    /* Follow the owners from this window's: back to its reader is a cycle. */
    const unsigned n = uam_world_nmachines(me->world);
    uam_machine *at = x->om;
    for (unsigned step = 0; at && step <= n; step++) {
        if (at == me) {
            uam_fit_refuse(f, &x->dev.brick, &x->owner->brick, "the windows form a cycle back "
                           "to %s: a machine whose memory another reads cannot read that one's "
                           "(each would wait for the other)", uam_machine_name(me));
            return;
        }
        uam_machine *next = NULL;
        for (uam_brick *b = at->bricks; b && !next; b = b->next)
            if (window_of(b))
                next = window_of(b)->om;
        at = next;
    }
}

static void window_fit(uam_brick *b, uam_fit *f)
{
    remote_window *x = window_of(b);
    fit_memory(x, f);
    fit_graph(x, f);
}

/* The rates and the owner's place, fixed from here on. */
static void window_seal(uam_brick *b)
{
    remote_window *x = window_of(b);
    uam_machine *rm = b->machine;
    uam_world *w = rm->world;
    x->unit = w->runner->unit_hz;
    x->r_hz = uam_clock_hz(&rm->clock);
    x->o_hz = uam_clock_hz(&x->om->clock);
    x->r_per = x->r_hz && x->unit % x->r_hz == 0 ? x->unit / x->r_hz : 0;
    x->o_per = x->o_hz && x->unit % x->o_hz == 0 ? x->unit / x->o_hz : 0;
    x->same = x->r_hz == x->o_hz;
    for (unsigned i = 0; i < w->n; i++)
        if (w->machines[i] == x->om)
            x->oi = i;
}

static void window_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const remote_window *x = window_of(b);
    char t[320], p[160];
    snprintf(t, sizeof(t), "0x%llx+0x%llx onto %s at 0x%llx", (unsigned long long)x->base,
             (unsigned long long)x->size, uam_brick_path(&x->owner->brick, p, sizeof(p)),
             (unsigned long long)x->owner_base);
    line(ctx, t);
    snprintf(t, sizeof(t), "reads %llu writes %llu catch-ups %llu ahead %llu refused %llu",
             (unsigned long long)x->st.reads, (unsigned long long)x->st.writes,
             (unsigned long long)x->st.catch_ups, (unsigned long long)x->st.ahead,
             (unsigned long long)x->st.refused);
    line(ctx, t);
}

static const uam_device_ops window_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "remote-window", .flags = UAM_BRICK_STATELESS,
               .fit = window_fit, .seal = window_seal, .describe = window_describe },
    .endian = UAM_ACC_LE,
    .read = window_read, .write = window_write, .peek = window_peek,
};

/* ---- placing --------------------------------------------------------------------------- */

uam_status uam_space_map_remote(uam_space *reader, const char *name, uint64_t base,
                                uint64_t size, uam_space *owner, uint64_t owner_base,
                                const uam_map_attrs *attrs)
{
    char what[400], a[160], b[160];
    snprintf(what, sizeof(what), "mapping remote window %s at 0x%llx+0x%llx onto %s at 0x%llx",
             name ? name : "?", (unsigned long long)base, (unsigned long long)size,
             owner ? uam_brick_path(&owner->brick, b, sizeof(b)) : "no space",
             (unsigned long long)owner_base);
    uam_machine *rm = reader ? reader->brick.machine : NULL;
    uam_machine *om = owner ? owner->brick.machine : NULL;
    const char *why = !rm ? "no reader's space" : !om ? "no owner's space"
        : reader->regs_of || owner->regs_of ? "a register space holds device registers, not memory"
        : !size || base + size - 1 < base || owner_base + size - 1 < owner_base ? "not a range"
        : rm->world != om->world ? "the owner is a machine of another world"
        : rm == om ? "the owner is the reader's own machine (a window joins two machines: within "
                     "one, map an alias or a shared store)"
        : NULL;
    if (why) {
        uam_log(UAM_LOG_ERROR, "machine", "%s%s%s: %s", rm ? uam_brick_path(&reader->brick, a,
                sizeof(a)) : "", rm ? ": " : "", what, why);
        return UAM_ERR_INVALID;
    }
    if (uam_world_closed(rm->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s: %s", uam_machine_name(rm), what,
                rm->world->phase == UAM_SEAL_REFUSED ? "the world's sealing failed"
                : "the world is sealed");
        return UAM_ERR_SEALED;
    }
    if (rm->world->phase != UAM_SEAL_OPEN) {   /* its edge in the world's time is made then */
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s: a window is mapped before sealing",
                uam_machine_name(rm), what);
        return UAM_ERR_SEALED;
    }
    remote_window *x = uam_device_new(rm, name, sizeof(*x), &window_ops);
    if (!x)
        return UAM_ERR_INVALID;   /* the line was given (a name not valid or taken) */
    x->owner = owner;
    x->om = om;
    x->base = base;
    x->owner_base = owner_base;
    x->size = size;
    uam_map_attrs at = { .name = x->dev.brick.name };
    if (attrs) {
        at.prio = attrs->prio;
        at.disabled = attrs->disabled;
    }
    uam_status st = uam_space_map_device(reader, &x->dev, base, size, &at);
    if (st != UAM_OK)
        uam_machine_remove_device(rm, &x->dev);
    return st;
}

/* ---- the bulk calls ---------------------------------------------------------------------- */

static remote_window *region_window(const uam_region *r, uint64_t off, size_t len,
                                    const char *what)
{
    remote_window *x = r && r->kind == UAM_REGION_MMIO && r->dev ? window_of(&r->dev->brick) : NULL;
    if (!x) {
        uam_log(UAM_LOG_ERROR, "remote", "%s: region %s is no remote window", what,
                r && r->name ? r->name : "?");
        return NULL;
    }
    if (off > x->size || len > x->size - off) {
        uam_log(UAM_LOG_ERROR, "remote", "%s: 0x%llx+0x%llx leaves window %s (0x%llx bytes)",
                what, (unsigned long long)off, (unsigned long long)len, r->name,
                (unsigned long long)x->size);
        return NULL;
    }
    return x;
}

uam_status uam_remote_read(uam_region *window, uint64_t off, void *buf, size_t len)
{
    remote_window *x = region_window(window, off, len, "reading through a remote window");
    if (!x)
        return UAM_ERR_INVALID;
    uam_status st = catch_up(x);
    if (st != UAM_OK)
        return st;
    x->st.reads++;
    return uam_bus_dma_read(x->owner->bus, NULL, x->owner_base + off, buf, len);
}

uam_status uam_remote_write(uam_region *window, uint64_t off, const void *buf, size_t len)
{
    remote_window *x = region_window(window, off, len, "writing through a remote window");
    if (!x)
        return UAM_ERR_INVALID;
    uam_status st = catch_up(x);
    if (st != UAM_OK)
        return st;
    x->st.writes++;
    x->om->snap_touched = true;
    return uam_bus_dma_write(x->owner->bus, NULL, x->owner_base + off, buf, len);
}

uam_status uam_remote_get_stats(const uam_region *window, uam_remote_stats *out)
{
    const remote_window *x = window && window->kind == UAM_REGION_MMIO && window->dev
                             ? window_of(&window->dev->brick) : NULL;
    if (!x || !out)
        return UAM_ERR_INVALID;
    *out = x->st;
    return UAM_OK;
}

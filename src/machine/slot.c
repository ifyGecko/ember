/*
 * slot.c - Slots (uam/slot.h, REDESIGN 25.3): a brick between the board and the devices that
 * may sit in it, which switches their regions, lines and ports.
 *
 * The slot's end that faces the board is an ordinary line or port end of its brick. Behind
 * it, for each occupant that has one, stands an end of the opposite direction wired or
 * joined to the occupant's: every join is drawn before sealing and carried out once, and a
 * change only passes a level on or holds it, writes a reference or clears it. A
 * line's level is not kept twice: what an occupant drives, or the board, is read from the
 * lines when a change needs it.
 *
 * The slots' memory is apart from their bricks' and freed after every brick: a device's
 * destroy op may still lower a line into a slot's sink. A slot whose brick is being
 * destroyed is empty, so its sinks pass nothing on.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"
#include "uam/slot.h"

/* A line's end behind the slot's, for one occupant: an input that takes what the occupant
 * drives, or an output that drives the occupant's input. */
typedef struct slot_tail {
    struct slot_line *l;
    uint32_t          occ;      /* the occupant's index, from 1 */
    uam_signal        sig;      /* to the occupant's input */
    uam_line         *theirs;
} slot_tail;

typedef struct slot_line {
    uam_slot   *s;
    uam_line   *end;            /* the slot's, facing the board */
    bool        out;
    int         idle;
    uam_signal  sig;            /* an output's */
    slot_tail **tail;           /* in the order declared */
    uint32_t    n;
} slot_line;

typedef struct slot_ptail {
    uint32_t     occ;
    uam_port    *near;          /* the slot's end that faces the occupant */
    uam_port_ref ref;           /* offer: what the occupant offers */
} slot_ptail;

typedef struct slot_port {
    uam_port    *end;
    bool         offer;
    uam_port_ref ref;           /* !offer: what the board offers */
    slot_ptail **tail;
    uint32_t     n;
} slot_port;

typedef struct slot_region {
    uint32_t    occ;
    uam_space  *space;
    char       *name;
    bool        mapped;         /* uam_slot_map's: with the place it was mapped at */
    uint64_t    base, size;
    int         prio;
    uam_region *r;              /* from sealing on */
} slot_region;

typedef struct slot_dev {
    uam_device dev;
    uam_slot  *s;
} slot_dev;

struct uam_slot {
    slot_dev     *d;
    uam_machine  *m;
    uam_device  **occ;          /* occupant k is occ[k - 1] */
    uint32_t      n_occ;
    uint32_t      in;           /* what is in; 0: empty */
    uint32_t      initial;      /* what sealing left in */
    bool          pending;      /* a request stands: for `want`, at the timer's tick */
    uint32_t      want;
    uam_timer     t;
    uint32_t      in_want;      /* a change from outside not entered yet, for this occupant: */
    uam_timer     in_t;         /* ... entered by this timer (a host's: in no snapshot) */
    bool          in_waits;     /* ... or, not armed, once the world wakes the machine */
    uam_signal    present;
    slot_line   **line;
    uint32_t      n_lines;
    slot_port   **port;
    uint32_t      n_ports;
    slot_region  *region;
    uint32_t      n_regions;
};

static const uam_device_ops slot_ops;

static const char *slot_name(const uam_slot *s) { return s->d->dev.brick.name; }

uam_slot *uam_device_slot(const uam_device *dev)
{
    return dev && dev->brick.type == &slot_ops.brick
           ? UAM_CONTAINER_OF((uam_device *)(uintptr_t)dev, slot_dev, dev)->s : NULL;
}

uam_device *uam_slot_device(uam_slot *s) { return s ? &s->d->dev : NULL; }

/* The index of occupant dev; 0: it is none of s's. */
static uint32_t index_of(const uam_slot *s, const uam_device *dev)
{
    for (uint32_t k = 0; dev && k < s->n_occ; k++)
        if (s->occ[k] == dev)
            return k + 1;
    return 0;
}

uam_slot *uam_slot_of_occupant(const uam_device *dev)
{
    const uam_machine *m = dev ? dev->brick.machine : NULL;
    for (uint32_t i = 0; m && i < m->n_slots; i++)
        if (index_of(m->slots[i], dev))
            return m->slots[i];
    return NULL;
}

bool uam_brick_parked_(const uam_brick *b)
{
    if (b->type->kind != UAM_KIND_DEVICE)
        return false;
    const uam_device *dev = (const uam_device *)(const void *)b;
    const uam_slot *s = uam_slot_of_occupant(dev);
    return s && (!s->in || s->occ[s->in - 1] != dev);
}

/* ---- the switching ---------------------------------------------------------------------- */

/* What the board drives into input l (idle where it wired nothing). */
static int board_level(const slot_line *l)
{
    return uam_line_driven(l->end) || uam_line_npeers(l->end) ? uam_line_level(l->end) : l->idle;
}

/* The board's level into the slot's input: to the occupant that is in. */
static void from_board(void *ctx, unsigned input, int level)
{
    (void)input;
    const slot_line *l = ctx;
    for (uint32_t i = 0; i < l->n; i++)
        if (l->tail[i]->occ == l->s->in)
            uam_signal_set(&l->tail[i]->sig, level);
}

/* An occupant's level: out of the slot while it is in. */
static void from_occupant(void *ctx, unsigned input, int level)
{
    (void)input;
    const slot_tail *t = ctx;
    if (t->occ == t->l->s->in)
        uam_signal_set(&t->l->sig, level);
}

static void port_set(const slot_port *p, uint32_t in, bool run);

/* Reference *ref of needing end q changed: q is a brick's, or a slot's towards the board,
 * whose occupant's own references follow. `run`: by a change, which a brick that watches the
 * end is told of (uam_port_watch_); not by sealing or a restore. */
static void ref_changed(const uam_port *q, bool run)
{
    if (run && q->moved)
        q->moved(q->moved_ctx, q->moved_k);
    const uam_slot *o = uam_device_slot(uam_brick_device(q->brick));
    for (uint32_t i = 0; o && i < o->n_ports; i++)
        if (o->port[i]->end == q)
            port_set(o->port[i], o->in, run);
}

/* Port p with occupant `in` in (0: none): the needing ends' references. The slot's own
 * offering end holds what it offers now too, for a join a seal op draws. */
static void port_set(const slot_port *p, uint32_t in, bool run)
{
    if (p->offer) {
        uam_port_ref r = { 0 };
        for (uint32_t i = 0; i < p->n; i++)
            if (p->tail[i]->occ == in)
                r = p->tail[i]->ref;
        p->end->ops = r.ops;
        p->end->ctx = r.ctx;
        uam_port *q;
        for (unsigned k = 0; (q = uam_port_peer(p->end, k)); k++)
            if (q->ref) {
                *q->ref = r;
                ref_changed(q, run);
            }
        return;
    }
    for (uint32_t i = 0; i < p->n; i++) {
        uam_port *near = p->tail[i]->near, *q;
        const uam_port_ref r = p->tail[i]->occ == in ? p->ref : (uam_port_ref){ 0 };
        near->ops = r.ops;
        near->ctx = r.ctx;
        for (unsigned k = 0; (q = uam_port_peer(near, k)); k++)
            if (q->ref) {
                *q->ref = r;
                ref_changed(q, run);
            }
    }
}

static void ports_set(const uam_slot *s, uint32_t in, bool run)
{
    for (uint32_t i = 0; i < s->n_ports; i++)
        port_set(s->port[i], in, run);
}

/* The regions of occupant k on or off. One refused (moved since onto another's place, or
 * into a remote window's reach) is logged by the space and stays as it was. */
static uam_status regions_set(const uam_slot *s, uint32_t k, bool on)
{
    uam_status st = UAM_OK;
    for (uint32_t i = 0; i < s->n_regions; i++)
        if (s->region[i].occ == k && s->region[i].r
            && uam_space_region_enable(s->region[i].space, s->region[i].r, on) != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "machine", "%s: region %s of %s cannot be %s", slot_name(s),
                    s->region[i].name, s->occ[k - 1]->brick.name, on ? "enabled" : "disabled");
            st = UAM_ERR_INVALID;
        }
    return st;
}

/* Occupant k's detach op, and what it should have left: no timer in the device's allocation
 * (which ends where its name begins, uam_device_new) armed. */
static void detach(const uam_slot *s, uint32_t k)
{
    uam_device *dev = s->occ[k - 1];
    dev->brick.type->detach(&dev->brick);
    const uintptr_t lo = (uintptr_t)dev, hi = (uintptr_t)dev->brick.name;
    for (const uam_timer *t = s->m->sched.head; t; t = t->next)
        if ((uintptr_t)t >= lo && (uintptr_t)t < hi) {
            uam_log(UAM_LOG_ERROR, "machine", "%s: %s left a timer armed for tick %llu: its "
                    "detach op cancels every timer it owns (slot.h)", slot_name(s),
                    dev->brick.name, (unsigned long long)t->when);
            return;
        }
}

static void take_out(uam_slot *s)
{
    const uint32_t k = s->in;
    s->in = 0;   /* nothing passes from here on */
    uam_signal_set(&s->present, 0);
    for (uint32_t i = 0; i < s->n_lines; i++)
        if (s->line[i]->out)
            uam_signal_set(&s->line[i]->sig, s->line[i]->idle);
    for (uint32_t i = 0; i < s->n_lines; i++) {
        const slot_line *l = s->line[i];
        for (uint32_t j = 0; !l->out && j < l->n; j++)
            if (l->tail[j]->occ == k)
                uam_signal_set(&l->tail[j]->sig, l->idle);
    }
    ports_set(s, 0, true);
    regions_set(s, k, false);
    detach(s, k);
}

static void put_in(uam_slot *s, uint32_t k)
{
    uam_device *dev = s->occ[k - 1];
    if (dev->brick.type->reset)
        dev->brick.type->reset(&dev->brick, UAM_RESET_SYSTEM);
    regions_set(s, k, true);
    ports_set(s, k, true);
    s->in = k;
    for (uint32_t i = 0; i < s->n_lines; i++) {
        slot_line *l = s->line[i];
        for (uint32_t j = 0; l->out && j < l->n; j++)
            if (l->tail[j]->occ == k)
                uam_signal_set(&l->sig, uam_line_level(l->tail[j]->theirs));
    }
    for (uint32_t i = 0; i < s->n_lines; i++) {
        const slot_line *l = s->line[i];
        for (uint32_t j = 0; !l->out && j < l->n; j++) {
            slot_tail *t = l->tail[j];
            if (t->occ != k)
                continue;
            const int level = board_level(l);
            const uam_line *in = t->theirs;
            if (level != t->sig.level)
                uam_signal_set(&t->sig, level);
            else if (!in->driven)   /* as connecting a wire: the sink is handed its level */
                in->sink(in->ctx, in->input, level);
        }
    }
    uam_signal_set(&s->present, 1);
}

static void change(uam_slot *s, uint32_t want)
{
    const uint32_t was = s->in;
    if (want == was)
        return;
    uam_machine *m = s->m;
    uam_machine_touch_(m);
    if (was)
        take_out(s);
    if (want)
        put_in(s, want);
    if (!m->slot_obs.live)
        return;
    uam_subs *l = &m->slot_obs;
    for (uint32_t i = 0, n = uam_subs_begin(l); i < n; i++) {
        uam_sub e;
        if (uam_subs_at(l, i, &e))
            ((uam_slot_observer_fn)e.fn)(e.ctx, s, was ? s->occ[was - 1] : NULL,
                                         want ? s->occ[want - 1] : NULL);
    }
    uam_subs_end(l);
}

static void slot_fire(void *ctx)
{
    uam_slot *s = ctx;
    s->pending = false;   /* a request made while the change runs is a new one */
    change(s, s->want);
}

/* ---- changes from outside ------------------------------------------------------------------ */

/* The change asked for from outside enters: the last thing of its tick, as live input under a
 * recorder does; under one it is written to the log. */
static void in_fire(void *ctx)
{
    uam_slot *s = ctx;
    const uint32_t want = s->in_want;
    const uint64_t at = s->in_t.when;
    change(s, want);
    if (s->m->world->rec)
        uam_record_change_(s, at, want);
}

void uam_slot_enter_(uam_slot *s, uint32_t k) { change(s, k); }

void uam_slot_forget_asked_(uam_slot *s)
{
    uam_clock_cancel(&s->m->clock, &s->in_t);
    s->in_waits = false;
}

static void in_arm(uam_slot *s)
{
    s->in_waits = false;
    uam_clock_arm(&s->m->clock, &s->in_t, uam_clock_now(&s->m->clock) + 1);
}

bool uam_machine_slots_wait_(const uam_machine *m)
{
    for (uint32_t i = 0; i < m->n_slots; i++)
        if (m->slots[i]->in_waits)
            return true;
    return false;
}

void uam_machine_slots_woken_(uam_machine *m)
{
    for (uint32_t i = 0; i < m->n_slots; i++)
        if (m->slots[i]->in_waits)
            in_arm(m->slots[i]);
}

/* ---- the slot's brick --------------------------------------------------------------------- */

static bool overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a <= b + bn - 1 && b <= a + an - 1;
}

/* Region g's place, from the space or from the mapping recorded. false: there is none of
 * its name. */
static bool region_place(slot_region *g)
{
    if (g->mapped)
        return true;
    const uam_region *r = uam_space_region(g->space, g->name);
    if (r) {
        g->base = r->base;
        g->size = r->size;
        g->prio = r->prio;
        return true;
    }
    const uam_machine *m = g->space->brick.machine;
    for (uint32_t k = 0; k < m->n_joins; k++) {
        const uam_join *j = &m->joins[k];
        if (j->kind == UAM_JOIN_MAP && j->space == g->space && !strcmp(j->name, g->name)) {
            g->base = j->base;
            g->size = j->size;
            g->prio = j->attrs.prio;
            return true;
        }
    }
    return false;
}

static bool handed_over(const uam_machine *m, const uam_space *sp, const char *name,
                        uint64_t base, uint64_t size)
{
    for (uint32_t i = 0; i < m->n_slots; i++)
        for (uint32_t k = 0; k < m->slots[i]->n_regions; k++) {
            slot_region *g = &m->slots[i]->region[k];
            if (g->space == sp && !strcmp(g->name, name) && region_place(g) && g->base == base
                && g->size == size)
                return true;
        }
    return false;
}

static void slot_fit(uam_brick *b, uam_fit *f)
{
    uam_slot *s = uam_device_slot(uam_device_of(b));
    const uam_machine *m = s->m;
    for (uint32_t k = 0; k < s->n_occ; k++)
        if (!s->occ[k]->brick.type->detach)
            uam_fit_refuse(f, b, &s->occ[k]->brick, "it cannot be taken out: its type has no "
                           "detach op");
    for (uint32_t i = 0; i < s->n_regions; i++) {
        slot_region *g = &s->region[i];
        const uam_brick *who = &s->occ[g->occ - 1]->brick;
        if (!region_place(g)) {
            uam_fit_refuse(f, who, &g->space->brick, "its region %s, handed to %s, is not one of "
                           "the space's", g->name, slot_name(s));
            continue;
        }
        const char *with = NULL;
        /* what decodes beside it: the space's regions, and the mappings recorded */
        for (uint32_t r = 0; !with && r < g->space->bus->n_regions; r++) {
            const uam_region *o = g->space->bus->regions[r];
            if (!o->disabled && o->prio == g->prio && overlap(g->base, g->size, o->base, o->size)
                && !handed_over(m, g->space, o->name, o->base, o->size))
                with = o->name;
        }
        for (uint32_t k = 0; !with && k < m->n_joins; k++) {
            const uam_join *j = &m->joins[k];
            if (j->kind == UAM_JOIN_MAP && j->space == g->space && !j->attrs.disabled
                && j->attrs.prio == g->prio && overlap(g->base, g->size, j->base, j->size)
                && !handed_over(m, g->space, j->name, j->base, j->size))
                with = j->name;
        }
        /* what may decode beside it: the same occupant's others, another slot's (each pair
         * once: the later one names the earlier) */
        bool before = true;
        for (uint32_t a = 0; !with && before && a < m->n_slots; a++)
            for (uint32_t k = 0; !with && before && k < m->slots[a]->n_regions; k++) {
                slot_region *o = &m->slots[a]->region[k];
                if (o == g)
                    before = false;
                else if ((m->slots[a] != s || o->occ == g->occ) && o->space == g->space
                         && region_place(o) && o->prio == g->prio
                         && overlap(g->base, g->size, o->base, o->size))
                    with = o->name;
            }
        if (with)
            uam_fit_refuse(f, who, b, "its region %s at 0x%llx+0x%llx would overlap region %s at "
                           "the same priority (%d) while it is in", g->name,
                           (unsigned long long)g->base, (unsigned long long)g->size, with,
                           g->prio);
    }
}

static void slot_save(uam_brick *b, uam_state_writer *w)
{
    const uam_slot *s = uam_device_slot(uam_device_of(b));
    uam_state_put_u32(w, s->n_occ);
    uam_state_put_u32(w, s->initial);
    uam_state_put_u32(w, s->in);
    uam_state_put_bool(w, s->pending);
    uam_state_put_u32(w, s->want);
    uam_state_put_timer(w, &s->t);
    uam_state_put_signal(w, &s->present);
    uam_state_put_u32(w, s->n_lines);
    for (uint32_t i = 0; i < s->n_lines; i++) {
        const slot_line *l = s->line[i];
        if (l->out)
            uam_state_put_signal(w, &l->sig);
        for (uint32_t k = 0; !l->out && k < l->n; k++)
            uam_state_put_signal(w, &l->tail[k]->sig);
    }
}

/* The regions' enable bits are back already (the snapshot's places) and the lines' far ends
 * restore themselves; the references are the slot's alone to put back. */
static void slot_restore(uam_brick *b, uam_state_reader *r)
{
    uam_slot *s = uam_device_slot(uam_device_of(b));
    uam_slot_forget_asked_(s);   /* asked of the run that is undone */
    uam_state_expect_u32(r, s->n_occ, "occupants");
    /* the snapshot's places are the regions away from where sealing left them */
    uam_state_expect_u32(r, s->initial, "initial occupant");
    const uint32_t in = uam_state_get_u32(r);
    s->pending = uam_state_get_bool(r);
    const uint32_t want = uam_state_get_u32(r);
    if (uam_state_ok(r) && (in > s->n_occ || want > s->n_occ)) {
        uam_state_fail(r, "occupant %u of %u", (unsigned)(in > s->n_occ ? in : want),
                       (unsigned)s->n_occ);
        return;
    }
    s->want = want;
    uam_state_get_timer(r, &s->t);
    uam_state_get_signal(r, &s->present);
    uam_state_expect_u32(r, s->n_lines, "lines");
    for (uint32_t i = 0; i < s->n_lines && uam_state_ok(r); i++) {
        slot_line *l = s->line[i];
        if (l->out)
            uam_state_get_signal(r, &l->sig);
        for (uint32_t k = 0; !l->out && k < l->n; k++)
            uam_state_get_signal(r, &l->tail[k]->sig);
    }
    if (uam_state_ok(r) && in != s->in) {
        s->in = in;
        ports_set(s, in, false);
    }
}

static void slot_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const uam_slot *s = uam_device_slot(uam_device_of(b));
    char t[256];
    snprintf(t, sizeof(t), "in: %s", s->in ? s->occ[s->in - 1]->brick.name : "nothing");
    line(ctx, t);
    if (s->pending) {
        snprintf(t, sizeof(t), "request: %s at tick %llu",
                 s->want ? s->occ[s->want - 1]->brick.name : "take out",
                 (unsigned long long)s->t.when);
        line(ctx, t);
    }
    if (s->in_waits || s->in_t.armed) {
        snprintf(t, sizeof(t), "from outside, not entered yet: %s",
                 s->in_want ? s->occ[s->in_want - 1]->brick.name : "take out");
        line(ctx, t);
    }
    for (uint32_t k = 0; k < s->n_occ; k++) {
        snprintf(t, sizeof(t), "occupant %u: %s (%s)%s", (unsigned)k + 1, s->occ[k]->brick.name,
                 s->occ[k]->brick.type->type, s->in == k + 1 ? "" : ", parked");
        line(ctx, t);
    }
}

/* The machine is going: the slot passes nothing on any more. */
static void slot_destroy(uam_brick *b)
{
    uam_slot *s = uam_device_slot(uam_device_of(b));
    uam_clock_cancel(&s->m->clock, &s->t);
    uam_slot_forget_asked_(s);
    s->in = 0;
}

static const uam_device_ops slot_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "slot", .fit = slot_fit, .save = slot_save,
               .restore = slot_restore, .describe = slot_describe, .destroy = slot_destroy },
};

/* ---- building ------------------------------------------------------------------------------ */

static uam_status nomem(const uam_slot *s, const char *what)
{
    uam_log(UAM_LOG_ERROR, "machine", "%s: declaring %s: out of memory", slot_name(s), what);
    return UAM_ERR_NOMEM;
}

/* May something be declared on s? */
static uam_status open_for(const uam_slot *s, const char *what)
{
    if (!s || !what) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: declaring %s: %s is missing",
                s ? slot_name(s) : "slot", what ? what : "?", s ? "an argument" : "the slot");
        return UAM_ERR_INVALID;
    }
    if (s->m->world->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: declaring %s: the world is sealed", slot_name(s),
                what);
        return UAM_ERR_SEALED;
    }
    return UAM_OK;
}

/* The index of occupant dev, or 0 with a line that lists the occupants. */
static uint32_t occupant(const uam_slot *s, const uam_device *dev)
{
    const uint32_t k = index_of(s, dev);
    if (k)
        return k;
    char list[256] = "";
    size_t n = 0;
    for (uint32_t i = 0; i < s->n_occ && n < sizeof(list); i++)
        n += (size_t)snprintf(list + n, sizeof(list) - n, "%s%s", i ? ", " : "",
                              s->occ[i]->brick.name);
    uam_log(UAM_LOG_ERROR, "machine", "%s: %s is not one of its occupants (%s)", slot_name(s),
            dev ? dev->brick.name : "no device", s->n_occ ? list : "it has none");
    return 0;
}

uam_slot *uam_slot_add(uam_machine *m, const char *name)
{
    if (!m)
        return NULL;
    uam_slot *s = calloc(1, sizeof(*s));
    uam_slot **v = s ? realloc(m->slots, sizeof(*v) * (m->n_slots + 1)) : NULL;
    if (!v) {
        uam_log(UAM_LOG_ERROR, "machine", "placing slot \"%s\" in %s: out of memory",
                name ? name : "", uam_machine_name(m));
        free(s);
        return NULL;
    }
    m->slots = v;
    slot_dev *d = uam_device_new(m, name, sizeof(*d), &slot_ops);
    if (!d) {
        free(s);
        if (!m->n_slots) {   /* a machine without slots has no list */
            free(m->slots);
            m->slots = NULL;
        }
        return NULL;
    }
    d->s = s;
    s->d = d;
    s->m = m;
    uam_timer_init(&s->t, slot_fire, s);
    uam_timer_init(&s->in_t, in_fire, s);
    s->in_t.host = true;   /* input: no snapshot holds it, no other timer's rank counts it */
    s->in_t.order = UAM_TIMER_ORDER_INPUT;
    uam_line_out(&d->dev.brick, "present", &s->present);
    m->slots[m->n_slots++] = s;
    return s;
}

uam_status uam_slot_occupant(uam_slot *s, uam_device *dev)
{
    uam_status st = open_for(s, dev ? dev->brick.name : NULL);
    if (st != UAM_OK)
        return st;
    char why[200];
    const uam_slot *o = uam_slot_of_occupant(dev);
    if (o)
        snprintf(why, sizeof(why), "is an occupant of %.150s already", slot_name(o));
    else if (dev->brick.machine != s->m)
        snprintf(why, sizeof(why), "is not a device of the slot's machine, %.150s",
                 uam_machine_name(s->m));
    else if (uam_device_slot(dev))
        snprintf(why, sizeof(why), "is a slot, which no slot takes");
    else if (uam_brick_remote_owner(&dev->brick))
        snprintf(why, sizeof(why), "is a remote window, an edge of the world's time, which no "
                 "slot takes");
    else
        why[0] = 0;
    if (why[0]) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s %s", slot_name(s), dev->brick.name, why);
        return UAM_ERR_INVALID;
    }
    uam_device **v = realloc(s->occ, sizeof(*v) * (s->n_occ + 1));
    if (!v)
        return nomem(s, dev->brick.name);
    s->occ = v;
    s->occ[s->n_occ++] = dev;
    return UAM_OK;
}

uam_status uam_slot_initial(uam_slot *s, uam_device *dev)
{
    uam_status st = open_for(s, "its initial occupant");
    if (st != UAM_OK)
        return st;
    const uint32_t k = dev ? occupant(s, dev) : 0;
    if (dev && !k)
        return UAM_ERR_INVALID;
    /* In from here on: sealing's joins find it so, and pass its levels and the board's. */
    s->in = s->initial = k;
    s->present.level = k != 0;
    return UAM_OK;
}

static uam_status add_region(uam_slot *s, uam_device *dev, const slot_region *g)
{
    uam_status st = open_for(s, g->name);
    if (st != UAM_OK)
        return st;
    slot_region n = *g;
    if (!(n.occ = occupant(s, dev)))
        return UAM_ERR_INVALID;
    if (!g->space || g->space->brick.machine != s->m) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: region %s: %s", slot_name(s), g->name,
                g->space ? "its address space is another machine's" : "no address space");
        return UAM_ERR_INVALID;
    }
    slot_region *v = realloc(s->region, sizeof(*v) * (s->n_regions + 1));
    if (v)
        s->region = v;
    if (!v || !(n.name = strdup(g->name)))
        return nomem(s, g->name);
    s->region[s->n_regions++] = n;
    return UAM_OK;
}

uam_status uam_slot_map(uam_slot *s, uam_device *dev, uam_space *sp, uint64_t base,
                        uint64_t size, const uam_map_attrs *attrs)
{
    uam_map_attrs at = attrs ? *attrs : (uam_map_attrs){ 0 };
    if (!at.name && dev)
        at.name = dev->brick.name;
    at.disabled = true;   /* until sealing connects what is in */
    uam_status st = add_region(s, dev, &(slot_region){ .space = sp, .name = (char *)(uintptr_t)at.name,
                                                       .mapped = true, .base = base, .size = size,
                                                       .prio = at.prio });
    if (st == UAM_OK && (st = uam_space_map_device(sp, dev, base, size, &at)) != UAM_OK)
        free(s->region[--s->n_regions].name);
    return st;
}

uam_status uam_slot_region(uam_slot *s, uam_device *dev, uam_space *sp, const char *region)
{
    return add_region(s, dev, &(slot_region){ .space = sp, .name = (char *)(uintptr_t)region });
}

static uam_status add_line(uam_slot *s, const char *end, bool out, int idle)
{
    uam_status st = open_for(s, end);
    if (st != UAM_OK)
        return st;
    slot_line *l = calloc(1, sizeof(*l));
    slot_line **v = l ? realloc(s->line, sizeof(*v) * (s->n_lines + 1)) : NULL;
    if (!v) {
        free(l);
        return nomem(s, end);
    }
    s->line = v;
    *l = (slot_line){ .s = s, .out = out, .idle = idle != 0, .sig = { .level = idle != 0 } };
    uam_brick *b = &s->d->dev.brick;
    const unsigned n = uam_brick_nlines(b);
    if (out)
        uam_line_out(b, end, &l->sig);
    else
        uam_line_in(b, end, from_board, l, s->n_lines);
    if (!(l->end = uam_brick_line_at(b, n))) {   /* refused, logged */
        free(l);
        return UAM_ERR_INVALID;
    }
    s->line[s->n_lines++] = l;
    return UAM_OK;
}

uam_status uam_slot_line_out(uam_slot *s, const char *end, int idle)
{
    return add_line(s, end, true, idle);
}

uam_status uam_slot_line_in(uam_slot *s, const char *end, int idle)
{
    return add_line(s, end, false, idle);
}

static uam_status no_end(const uam_slot *s, const char *what, const char *end)
{
    uam_log(UAM_LOG_ERROR, "machine", "%s: it has no %s \"%s\" declared", slot_name(s), what, end);
    return UAM_ERR_INVALID;
}

/* END.OCCUPANT into buf; false, logged, if it does not fit. */
static bool tail_name(const uam_slot *s, const char *end, const uam_device *dev, char *buf,
                      size_t n)
{
    if ((size_t)snprintf(buf, n, "%s.%s", end, dev->brick.name) < n)
        return true;
    uam_log(UAM_LOG_ERROR, "machine", "%s: the names %s and %s are too long together",
            slot_name(s), end, dev->brick.name);
    return false;
}

uam_status uam_slot_line_to(uam_slot *s, const char *end, uam_device *dev, const char *theirs)
{
    uam_status st = open_for(s, end);
    if (st != UAM_OK)
        return st;
    const uint32_t k = occupant(s, dev);
    if (!k)
        return UAM_ERR_INVALID;
    slot_line *l = NULL;
    for (uint32_t i = 0; i < s->n_lines && !l; i++)
        if (!strcmp(uam_line_name(s->line[i]->end), end))
            l = s->line[i];
    if (!l)
        return no_end(s, "line", end);
    uam_line *t = uam_line_of(&dev->brick, theirs);
    char name[200], path[200];
    if (!t || !tail_name(s, end, dev, name, sizeof(name)))
        return UAM_ERR_INVALID;
    if (t->out != l->out) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s is an %s and the slot's %s an %s", slot_name(s),
                uam_line_path(t, path, sizeof(path)), t->out ? "output" : "input", end,
                l->out ? "output" : "input");
        return UAM_ERR_INVALID;
    }
    slot_tail *x = calloc(1, sizeof(*x));
    slot_tail **v = x ? realloc(l->tail, sizeof(*v) * (l->n + 1)) : NULL;
    if (!v) {
        free(x);
        return nomem(s, name);
    }
    l->tail = v;
    *x = (slot_tail){ .l = l, .occ = k, .sig = { .level = l->idle }, .theirs = t };
    uam_brick *b = &s->d->dev.brick;
    const unsigned n = uam_brick_nlines(b);
    if (l->out)
        uam_line_in(b, name, from_occupant, x, 0);
    else
        uam_line_out(b, name, &x->sig);
    uam_line *near = uam_brick_line_at(b, n);
    if (!near) {   /* declared twice: refused, logged */
        free(x);
        return UAM_ERR_INVALID;
    }
    l->tail[l->n++] = x;
    return l->out ? uam_wire(t, near) : uam_wire(near, t);
}

uam_status uam_slot_port(uam_slot *s, const char *end, const uam_port_type *type, bool offer)
{
    uam_status st = open_for(s, end);
    if (st != UAM_OK)
        return st;
    slot_port *p = calloc(1, sizeof(*p));
    slot_port **v = p ? realloc(s->port, sizeof(*v) * (s->n_ports + 1)) : NULL;
    if (!v) {
        free(p);
        return nomem(s, end);
    }
    s->port = v;
    p->offer = offer;
    uam_brick *b = &s->d->dev.brick;
    const unsigned n = uam_brick_nports(b);
    if (offer)
        uam_port_offer(b, end, type, NULL, NULL);
    else
        uam_port_need(b, end, type, &p->ref, 0);
    if (!(p->end = uam_brick_port_at(b, n))) {   /* refused, logged */
        free(p);
        return UAM_ERR_INVALID;
    }
    s->port[s->n_ports++] = p;
    return UAM_OK;
}

uam_status uam_slot_port_to(uam_slot *s, const char *end, uam_device *dev, const char *theirs)
{
    uam_status st = open_for(s, end);
    if (st != UAM_OK)
        return st;
    const uint32_t k = occupant(s, dev);
    if (!k)
        return UAM_ERR_INVALID;
    slot_port *p = NULL;
    for (uint32_t i = 0; i < s->n_ports && !p; i++)
        if (!strcmp(uam_port_name(s->port[i]->end), end))
            p = s->port[i];
    if (!p)
        return no_end(s, "port", end);
    uam_port *t = uam_port_of(&dev->brick, theirs);
    char name[200], path[200];
    if (!t || !tail_name(s, end, dev, name, sizeof(name)))
        return UAM_ERR_INVALID;
    if (t->offer != p->offer) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s %s and the slot's %s %s", slot_name(s),
                uam_port_path(t, path, sizeof(path)), t->offer ? "offers" : "needs", end,
                p->offer ? "offers" : "needs");
        return UAM_ERR_INVALID;
    }
    slot_ptail *x = calloc(1, sizeof(*x));
    slot_ptail **v = x ? realloc(p->tail, sizeof(*v) * (p->n + 1)) : NULL;
    if (!v) {
        free(x);
        return nomem(s, name);
    }
    p->tail = v;
    x->occ = k;
    uam_brick *b = &s->d->dev.brick;
    const unsigned n = uam_brick_nports(b);
    if (p->offer)
        uam_port_need(b, name, uam_port_type_of(p->end), &x->ref, 0);
    else
        uam_port_offer(b, name, uam_port_type_of(p->end), NULL, NULL);
    if (!(x->near = uam_brick_port_at(b, n))) {   /* declared twice: refused, logged */
        free(x);
        return UAM_ERR_INVALID;
    }
    p->tail[p->n++] = x;
    return p->offer ? uam_port_join(x->near, t) : uam_port_join(t, x->near);
}

/* ---- sealing --------------------------------------------------------------------------------- */

bool uam_slot_port_outer(const uam_port *p)
{
    const uam_slot *s = uam_device_slot(uam_brick_device(p->brick));
    for (uint32_t i = 0; s && i < s->n_ports; i++)
        if (s->port[i]->end == p)
            return true;
    return false;
}

const uam_port *uam_slot_port_behind(const uam_port *p)
{
    const uam_slot *s = uam_device_slot(uam_brick_device(p->brick));
    for (uint32_t i = 0; s && i < s->n_ports; i++)
        for (uint32_t k = 0; k < s->port[i]->n; k++)
            if (s->port[i]->tail[k]->near == p)
                return s->port[i]->end;
    return NULL;
}

/* The region g stands for, now that every mapping is carried out: the one at the place
 * uam_slot_map gave it, no other entry's, or the first of its name. */
static uam_region *region_find(const uam_slot *s, uint32_t i)
{
    const slot_region *g = &s->region[i];
    if (!g->mapped)
        return uam_space_region(g->space, g->name);
    for (uint32_t k = 0; k < g->space->bus->n_regions; k++) {
        uam_region *r = g->space->bus->regions[k];
        bool taken = r->dev != s->occ[g->occ - 1] || r->base != g->base || r->size != g->size
                     || r->prio != g->prio || strcmp(r->name, g->name);
        for (uint32_t e = 0; e < i && !taken; e++)
            taken = s->region[e].r == r;
        if (!taken)
            return r;
    }
    return NULL;
}

uam_status uam_machine_slots_connect(uam_machine *m)
{
    uam_status st = UAM_OK;
    /* Every region off first, so that one slot's do not stand in another's way. */
    for (uint32_t i = 0; i < m->n_slots; i++) {
        uam_slot *s = m->slots[i];
        for (uint32_t k = 0; k < s->n_regions; k++) {
            slot_region *g = &s->region[k];
            if (!(g->r = region_find(s, k))) {   /* its mapping failed, logged */
                st = UAM_ERR_INVALID;
                continue;
            }
            uam_space_region_enable(g->space, g->r, false);
        }
    }
    for (uint32_t i = 0; i < m->n_slots; i++) {
        const uam_slot *s = m->slots[i];
        if (s->in && regions_set(s, s->in, true) != UAM_OK)
            st = UAM_ERR_INVALID;
        ports_set(s, s->in, false);
    }
    return st;
}

void uam_machine_slots_park(uam_machine *m)
{
    for (uint32_t i = 0; i < m->n_slots; i++) {
        const uam_slot *s = m->slots[i];
        for (uint32_t k = 1; k <= s->n_occ; k++)
            if (k != s->in)
                detach(s, k);
    }
}

void uam_machine_slots_free(uam_machine *m)
{
    for (uint32_t i = 0; i < m->n_slots; i++) {
        uam_slot *s = m->slots[i];
        for (uint32_t k = 0; k < s->n_lines; k++) {
            for (uint32_t e = 0; e < s->line[k]->n; e++)
                free(s->line[k]->tail[e]);
            free(s->line[k]->tail);
            free(s->line[k]);
        }
        for (uint32_t k = 0; k < s->n_ports; k++) {
            for (uint32_t e = 0; e < s->port[k]->n; e++)
                free(s->port[k]->tail[e]);
            free(s->port[k]->tail);
            free(s->port[k]);
        }
        for (uint32_t k = 0; k < s->n_regions; k++)
            free(s->region[k].name);
        free(s->line);
        free(s->port);
        free(s->region);
        free(s->occ);
        free(s);
    }
    free(m->slots);
    m->slots = NULL;
    m->n_slots = 0;
    uam_subs_free(&m->slot_obs);
}

/* ---- in the run, and for tools ------------------------------------------------------------------ */

uam_status uam_slot_request(uam_slot *s, uam_device *dev, uint64_t when)
{
    if (!s)
        return UAM_ERR_INVALID;
    if (!uam_world_sealed(s->m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a request before the world is sealed "
                "(uam_slot_initial says what is in at power-on)", slot_name(s));
        return UAM_ERR_INVALID;
    }
    const uint32_t k = dev ? occupant(s, dev) : 0;
    if (dev && !k)
        return UAM_ERR_INVALID;
    uam_clock *c = &s->m->clock;
    /* (in rounds the clock stands at the hart furthest on: a timer's callback is at its own) */
    const uint64_t now = uam_sched_due_now(&s->m->sched, uam_clock_now(c));
    s->want = k;
    s->pending = true;
    uam_machine_touch_(s->m);
    uam_clock_arm(c, &s->t, when > now ? when : now + 1);
    return UAM_OK;
}

uam_status uam_slot_change(uam_slot *s, uam_device *dev)
{
    if (!s)
        return UAM_ERR_INVALID;
    uam_machine *m = s->m;
    uam_world *w = m->world;
    if (!uam_world_sealed(w)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a change before the world is sealed "
                "(uam_slot_initial says what is in at power-on)", slot_name(s));
        return UAM_ERR_INVALID;
    }
    const uint32_t k = dev ? occupant(s, dev) : 0;
    if (dev && !k)
        return UAM_ERR_INVALID;
    if (w->runner && w->runner->thr) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a change from outside on threads is refused, as "
                "live input is (REDESIGN 25.9: the turn runner takes it)", slot_name(s));
        return UAM_ERR_ILLEGAL;
    }
    char why[200];
    if (w->rec && uam_record_no_input_(m, why, sizeof(why))) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a change from outside is refused: %s",
                slot_name(s), why);
        return UAM_ERR_ILLEGAL;
    }
    s->in_want = k;
    uam_machine_touch_(m);   /* a restore drops it, so it must reach this machine */
    if (w->n > 1)
        m->run.host_input = true;   /* as a console's: its idle, or the world's runner, looks */
    if (uam_world_machine_parked_(m))
        s->in_waits = true;   /* its time stands behind the others': woken first */
    else if (!s->in_t.armed)
        in_arm(s);
    return UAM_OK;
}

bool uam_slot_asked(const uam_slot *s, uam_device **dev, uint64_t *when)
{
    if (!s || (!s->in_waits && !s->in_t.armed))
        return false;
    if (dev)
        *dev = s->in_want ? s->occ[s->in_want - 1] : NULL;
    if (when)
        *when = s->in_waits ? UINT64_MAX : s->in_t.when;
    return true;
}

uam_device *uam_slot_now(const uam_slot *s) { return s && s->in ? s->occ[s->in - 1] : NULL; }

bool uam_slot_pending(const uam_slot *s, uam_device **dev, uint64_t *when)
{
    if (!s || !s->pending)
        return false;
    if (dev)
        *dev = s->want ? s->occ[s->want - 1] : NULL;
    if (when)
        *when = s->t.when;
    return true;
}

unsigned uam_slot_noccupants(const uam_slot *s) { return s ? s->n_occ : 0; }

uam_device *uam_slot_occupant_at(const uam_slot *s, unsigned i)
{
    return s && i < s->n_occ ? s->occ[i] : NULL;
}

uam_device *uam_slot_find(const uam_slot *s, const char *name)
{
    for (uint32_t k = 0; s && name && k < s->n_occ; k++)
        if (!strcmp(s->occ[k]->brick.name, name))
            return s->occ[k];
    return NULL;
}

int uam_machine_add_slot_observer(uam_machine *m, uam_slot_observer_fn fn, void *ctx)
{
    return m && fn ? uam_subs_add(&m->slot_obs, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_slot_observer(uam_machine *m, int id)
{
    if (m)
        uam_subs_remove(&m->slot_obs, id);
}

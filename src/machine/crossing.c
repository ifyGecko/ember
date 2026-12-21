/*
 * crossing.c - Crossing events through queues (machine_core.h, REDESIGN 22.4): link
 * messages and cross wires' changes between machines of two thread groups, put by the
 * sender in a crossing queue (xq.h) per (sender, receiver) and taken in by the receiver
 * on its own thread.
 *
 * A record is a struct xrec: a cross wire's change (its time in the world, the sending
 * machine, the end, the level) or a link message (the receiving port and the message,
 * its bytes after the record). Taking in hands each to uam_cross_put or
 * uam_link_node_input, which order what they hold by a total key (time, then source,
 * then the order made, then the port): the result does not depend on the order things
 * are taken in, so a receiver takes its queues one after another, each in the order put.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/link_route.h"
#include "uam/machine_core.h"

enum { XR_WIRE = 1, XR_LINK = 2 };

typedef struct xrec {
    uint32_t kind;
    uint32_t a;           /* WIRE: the end in the receiver's inbox; LINK: the port */
    union {
        struct {          /* WIRE */
            int32_t  level;
            uint32_t src;     /* the sending machine */
            uint64_t time;    /* due, in world units */
        } w;
        struct {          /* LINK: the message but its data, whose bytes follow the record */
            uint64_t time, key;
            uint32_t flags, kind, src, seq, len;
        } l;
    } u;
} xrec;

/* A wire's record, and a message's before its bytes: with a message of a few bytes, a
 * record and its queue's word fill one cache line. */
#define WIRE_BYTES (offsetof(xrec, u) + sizeof(((xrec *)0)->u.w))
#define LINK_BYTES (offsetof(xrec, u) + sizeof(((xrec *)0)->u.l))

bool uam_world_set_crossing_queues(uam_world *w, bool on)
{
    if (!w || w->phase != UAM_SEAL_OPEN)
        return false;
    w->xq_on = on;
    return true;
}

/* ---- the sender's side ----------------------------------------------------------------- */

/* After the commit: the receiver's flag, with release (its take-in exchanges it with
 * acquire, then peeks, whose acquire sees the record anyway); then, on the threaded runner,
 * the receiver woken if it is parked (uam_threaded_sent). */
static void put_done(uam_xin *x)
{
    uam_xq_commit(&x->q);
    atomic_store_explicit(&x->to->xin_dirty, true, memory_order_release);
    if (x->thr)
        uam_threaded_sent(x->thr, x->toi);
}

void uam_crossing_put_wire(uam_xin *x, uint64_t time, uint32_t src, uint32_t end, int level)
{
    xrec *r = uam_xq_reserve(&x->q, WIRE_BYTES);
    if (!r) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a cross wire's change: out of memory (it is "
                "lost)", uam_machine_name(x->to));
        return;
    }
    r->kind = XR_WIRE;
    r->a = end;
    r->u.w.level = level;
    r->u.w.src = src;
    r->u.w.time = time;
    put_done(x);
}

static void put_link(void *ctx, uam_link_node *to, unsigned port, const uam_link_msg *m)
{
    (void)to;
    uam_xin *x = ctx;
    xrec *r = uam_xq_reserve(&x->q, LINK_BYTES + m->len);
    if (!r) {
        uam_log(UAM_LOG_ERROR, "link", "%s: a message: out of memory (it is lost)",
                uam_machine_name(x->to));
        return;
    }
    r->kind = XR_LINK;
    r->a = port;
    r->u.l.time = m->time;
    r->u.l.key = m->key;
    r->u.l.flags = m->flags;
    r->u.l.kind = m->kind;
    r->u.l.src = m->src;
    r->u.l.seq = m->seq;
    r->u.l.len = m->len;
    if (m->len)
        memcpy((unsigned char *)r + LINK_BYTES, m->data, m->len);
    put_done(x);
}

/* ---- the receiver's side --------------------------------------------------------------- */

void uam_machine_take_in_(uam_machine *m)
{
    if (!atomic_exchange_explicit(&m->xin_dirty, false, memory_order_acquire))
        return;
    bool any = false;
    /* each queue's first record is a line another thread wrote: all fetched at once */
    for (uint32_t i = 0; i < m->n_xin; i++)
        uam_xq_prefetch(&m->xin[i]->q);
    for (uint32_t i = 0; i < m->n_xin; i++) {
        uam_xq *q = &m->xin[i]->q;
        size_t len;
        const xrec *r;
        while ((r = uam_xq_peek(q, &len))) {
            if (r->kind == XR_WIRE) {
                if (m->cross_in)
                    uam_cross_put(m->cross_in, r->u.w.time, r->u.w.src, r->a, r->u.w.level);
            } else if (m->link_node) {
                const uam_link_msg msg = {
                    .time = r->u.l.time, .key = r->u.l.key, .flags = r->u.l.flags,
                    .kind = r->u.l.kind, .src = r->u.l.src, .seq = r->u.l.seq,
                    .len = r->u.l.len, .data = (const uint8_t *)r + LINK_BYTES };
                uam_link_node_input(m->link_node, r->a, &msg);
            }
            uam_xq_pop(q);
            m->xin_taken++;
            any = true;
        }
    }
    if (any)
        m->snap_touched = true;   /* its own thread: uam_world_snapshot_restore_changed */
}

void uam_world_take_in(uam_world *w)
{
    for (unsigned i = 0; i < w->n; i++)
        uam_machine_take_in(w->machines[i]);
}

void uam_world_crossings_clear(uam_world *w)
{
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_xin; k++)
            uam_xq_clear(&m->xin[k]->q);
        atomic_store_explicit(&m->xin_dirty, false, memory_order_relaxed);
    }
}

void uam_machine_crossings_fini(uam_machine *m)
{
    for (uint32_t k = 0; k < m->n_xin; k++) {
        uam_xq_fini(&m->xin[k]->q);
        free(m->xin[k]);
    }
    free(m->xin);
    m->xin = NULL;
    m->n_xin = 0;
}

/* ---- made at sealing -------------------------------------------------------------------- */

/* The queue from machine `from` into machine `to`: found, or made in the order of senders. */
static uam_xin *xin_of(uam_world *w, unsigned to, unsigned from)
{
    uam_machine *m = w->machines[to];
    uint32_t at = 0;
    while (at < m->n_xin && m->xin[at]->from < from)
        at++;
    if (at < m->n_xin && m->xin[at]->from == from)
        return m->xin[at];
    uam_xin **v = realloc(m->xin, (m->n_xin + 1) * sizeof(*v));
    if (!v)
        return NULL;
    m->xin = v;
    uam_xin *x = aligned_alloc(_Alignof(uam_xin), (sizeof(*x) + _Alignof(uam_xin) - 1)
                                                  / _Alignof(uam_xin) * _Alignof(uam_xin));
    if (!x)
        return NULL;
    if (!uam_xq_init(&x->q, 0)) {
        free(x);
        return NULL;
    }
    x->to = m;
    x->from = from;
    x->toi = to;
    x->thr = w->runner && w->runner->threads_on ? w->runner->thr : NULL;
    memmove(v + at + 1, v + at, (m->n_xin - at) * sizeof(*v));
    v[at] = x;
    m->n_xin++;
    return x;
}

static unsigned find(unsigned *g, unsigned i)
{
    while (g[i] != i)
        i = g[i] = g[g[i]];
    return i;
}

/*
 * The thread groups (22.2): a remote window's reader and owner in one, every other machine
 * one of its own; the threaded runner makes them itself (group_below's edges too) before
 * this is called. Then, for every edge between two groups, a
 * queue: each cross wire's, and the hub's routes from each machine's node to each other
 * machine's. Again after uam_world_relink: the hub's table is made anew, the queues stay.
 */
uam_status uam_world_crossings_seal(uam_world *w)
{
    if (!w->xq_on)
        return UAM_OK;
    const unsigned n = w->n;
    if (!w->xgroup) {
        if (!(w->xgroup = calloc(n ? n : 1, sizeof(*w->xgroup))))
            return UAM_ERR_NOMEM;
        for (unsigned i = 0; i < n; i++)
            w->xgroup[i] = i;
        const uam_runner *r = w->runner;
        for (unsigned k = 0; r && k < r->n_win; k++) {
            const unsigned a = find(w->xgroup, r->win[k].reader),
                           b = find(w->xgroup, r->win[k].owner);
            w->xgroup[a > b ? a : b] = a < b ? a : b;
        }
        for (unsigned i = 0; i < n; i++)
            w->xgroup[i] = find(w->xgroup, i);
    }
    for (unsigned i = 0; i < n; i++) {
        const uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            uam_cross_wire *x = m->joins[k].cross;
            if (!x || !x->end || x->xin)
                continue;
            unsigned j = 0;
            while (j < n && w->machines[j] != x->inbox->m)
                j++;
            if (j == n || w->xgroup[j] == w->xgroup[i])
                continue;
            if (!(x->xin = xin_of(w, j, i)))
                return UAM_ERR_NOMEM;
        }
    }
    if (w->hub && uam_link_hub_routed(w->hub)) {
        for (unsigned i = 0; i < n; i++) {
            const int from = w->machines[i]->link_node
                             ? uam_link_hub_member_of(w->hub, w->machines[i]->link_node) : -1;
            for (unsigned j = 0; from >= 0 && j < n; j++) {
                const int to = w->machines[j]->link_node
                               ? uam_link_hub_member_of(w->hub, w->machines[j]->link_node) : -1;
                if (to < 0 || w->xgroup[j] == w->xgroup[i]
                    || !uam_link_hub_routes_to(w->hub, (unsigned)from, (unsigned)to))
                    continue;
                uam_xin *x = xin_of(w, j, i);
                if (!x)
                    return UAM_ERR_NOMEM;
                uam_link_hub_route_via(w->hub, (unsigned)from, (unsigned)to, put_link, x);
            }
        }
    }
    return UAM_OK;
}

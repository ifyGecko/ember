/*
 * link.c - Links (uam/link.h): ports, a node's queues and clock, timed
 * delivery, waiting for the hub's grants, and the node's saved state.
 *
 * No host I/O: a transport (src/host) moves the messages.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/link.h"
#include "uam/link_route.h"
#include "uam/machine_core.h"
#include "uam/sched.h"

typedef struct qmsg {
    uam_link_msg m;       /* m.data is owned */
    uint64_t     tick;    /* when to hand it over (pending queue) */
    uint32_t     port;
    bool         at_once; /* under a recorder or a replayer: its tick is its arrival's plus one,
                           * not its time's (uam_link_gate) */
} qmsg;

struct uam_link_port {
    uam_link_node *node;
    char           name[UAM_LINK_NAME_MAX], bus[UAM_LINK_NAME_MAX];
    uint64_t       latency;
    unsigned       index;
    bool         (*can_receive)(void *ctx);
    void         (*receive)(void *ctx, const uam_link_msg *m);
    void         (*event)(void *ctx, uam_link_event ev);
    void          *fe_ctx;
    qmsg          *ready;          /* due, waiting for the frontend: [r_head, r_head + r_len) */
    size_t         r_head, r_len, r_cap;
    bool           delivering;
    uam_timer      retry_t;
    uint32_t       seq;
    uam_link_stats st;
    void         (*save)(void *ctx, uam_state_writer *w);
    void         (*restore)(void *ctx, uam_state_reader *r);
    void          *state_ctx;
};

struct uam_link_node {
    char            name[UAM_LINK_NAME_MAX];
    uam_link_port **ports;
    unsigned        n_ports;
    uam_clock      *clock;         /* NULL: no clock (yet) */
    uint64_t        tick_hz, unit_hz;
    uam_link_sync   sync;
    const uam_link_transport *ops;
    void           *ops_ctx;
    bool            lost, quiescent, in_send;
    uint64_t        received;
    void          (*lost_fn)(void *ctx);
    void           *lost_ctx;
    struct uam_link_gate *gate;    /* a recorder's (link_route.h); NULL: none */
    bool            waiting;       /* for its hub (wait_once) */
    bool            line_held;     /* lost, the ports not told yet: the gate's to do */
    bool            rewound;       /* restored in a recorded world, the ports not told: its too */
    bool            ordered;       /* a gate or a replay ordered what waits (at_once) */
    qmsg           *pend;          /* not yet due, sorted by (tick, time, src, seq) */
    size_t          n_pend, cap_pend;
    uam_timer       deliver_t, grant_t;
    qmsg           *kept;          /* came after a save at its tick (keep_msg), as they came */
    size_t          n_kept, cap_kept;
    uam_timer       kept_t;        /* the host's, at the earliest tick one is due */
    unsigned        rank;          /* its place among the nodes bound to its machine */
    uint64_t        grant_time, grant_tick;
    uam_link_tap_fn tap;
    void           *tap_ctx;
    bool          (*wait)(void *ctx, uam_link_node *n);
    void           *wait_ctx;
};

static void grant_fire(void *ctx);

/* ---- time -------------------------------------------------------------------- */

uint64_t uam_link_node_from_ticks(const uam_link_node *n, uint64_t ticks)
{
    if (!n->tick_hz)
        return 0;
    unsigned __int128 t = (unsigned __int128)ticks * n->unit_hz / n->tick_hz;
    return t > UINT64_MAX ? UINT64_MAX : (uint64_t)t;
}

uint64_t uam_link_node_to_ticks(const uam_link_node *n, uint64_t time)
{
    if (!n->tick_hz || time == UAM_LINK_NEVER)
        return UINT64_MAX;
    unsigned __int128 t = ((unsigned __int128)time * n->tick_hz + n->unit_hz - 1) / n->unit_hz;
    return t > UINT64_MAX ? UINT64_MAX : (uint64_t)t;
}

uint64_t uam_link_node_time(const uam_link_node *n)
{
    return n->clock ? uam_link_node_from_ticks(n, uam_clock_now(n->clock)) : 0;
}

/* Messages are delivered at their time (not on arrival). */
static bool stamped(const uam_link_node *n)
{
    return n->clock && n->sync != UAM_LINK_FREE;
}

bool uam_link_node_timed(const uam_link_node *n)
{
    return stamped(n) && n->ops && n->ops->poll && !n->lost && !(n->gate && n->gate->closed);
}

/* ---- queues ------------------------------------------------------------------ */

static bool copy_msg(qmsg *q, const uam_link_msg *m)
{
    q->m = *m;
    uint8_t *d = malloc(m->len ? m->len : 1);
    if (!d)
        return false;
    if (m->len)
        memcpy(d, m->data, m->len);
    q->m.data = d;
    return true;
}

static void free_msg(qmsg *q)
{
    free((uint8_t *)(uintptr_t)q->m.data);
    q->m.data = NULL;
}

static bool ready_push(uam_link_port *p, qmsg q)
{
    if (!p->r_len)
        p->r_head = 0;
    if (p->r_head + p->r_len == p->r_cap) {
        if (p->r_head) {
            memmove(p->ready, p->ready + p->r_head, p->r_len * sizeof(qmsg));
            p->r_head = 0;
        } else {
            size_t cap = p->r_cap ? p->r_cap * 2 : 8;
            qmsg *nq = realloc(p->ready, cap * sizeof(qmsg));
            if (!nq)
                return false;
            p->ready = nq;
            p->r_cap = cap;
        }
    }
    p->ready[p->r_head + p->r_len++] = q;
    return true;
}

static void deliver(uam_link_port *p)
{
    uam_link_node *n = p->node;
    if (n->in_send || p->delivering)
        return;
    p->delivering = true;
    while (p->r_len && p->receive && (!p->can_receive || p->can_receive(p->fe_ctx))) {
        qmsg q = p->ready[p->r_head++];
        p->r_len--;
        p->st.rx++;
        if (n->tap)
            n->tap(n->tap_ctx, p, &q.m, false);
        p->receive(p->fe_ctx, &q.m);
        free_msg(&q);
    }
    p->delivering = false;
}

static void deliver_all(uam_link_node *n)
{
    for (unsigned i = 0; i < n->n_ports; i++)
        deliver(n->ports[i]);
}

static int pend_cmp(const qmsg *a, const qmsg *b)
{
    if (a->tick != b->tick)
        return a->tick < b->tick ? -1 : 1;
    if (a->at_once || b->at_once)   /* after those due then by their time, as they arrived */
        return a->at_once - b->at_once;
    if (a->m.time != b->m.time)
        return a->m.time < b->m.time ? -1 : 1;
    if (a->m.src != b->m.src)
        return a->m.src < b->m.src ? -1 : 1;
    if (a->m.seq != b->m.seq)
        return a->m.seq < b->m.seq ? -1 : 1;
    return a->port < b->port ? -1 : a->port > b->port;
}

/* `as_read`: q comes from a snapshot, whose order among those of a tick is the queue's. */
static bool pend_insert(uam_link_node *n, qmsg q, bool as_read)
{
    if (n->n_pend == n->cap_pend) {
        size_t cap = n->cap_pend ? n->cap_pend * 2 : 16;
        qmsg *np = realloc(n->pend, cap * sizeof(qmsg));
        if (!np)
            return false;
        n->pend = np;
        n->cap_pend = cap;
    }
    size_t i = n->n_pend;
    while (i && (as_read ? q.tick < n->pend[i - 1].tick : pend_cmp(&q, &n->pend[i - 1]) < 0))
        i--;
    memmove(n->pend + i + 1, n->pend + i, (n->n_pend - i) * sizeof(qmsg));
    n->pend[i] = q;
    n->n_pend++;
    return true;
}

static void delivery_fire(void *ctx);

/* The delivery timer at `when`: among the nodes of the machine with a delivery at that
 * tick, in the order they were bound, whichever was armed first. */
static void arm_at(uam_link_node *n, uint64_t when)
{
    uam_clock_arm(n->clock, &n->deliver_t, when);
    /* It is behind every delivery of its tick now: those of nodes bound later go behind it,
     * in the order they stand in. */
    for (uam_timer *t = uam_clock_sched(n->clock)->head, *next; t != &n->deliver_t; t = next) {
        next = t->next;
        if (t->when == when && t->fn == delivery_fire
            && ((const uam_link_node *)t->ctx)->rank > n->rank)
            uam_clock_arm(n->clock, t, when);
    }
}

static void arm_delivery(uam_link_node *n)
{
    if (!n->clock)
        return;
    if (!n->n_pend) {
        uam_clock_cancel(n->clock, &n->deliver_t);
        return;
    }
    if (!n->deliver_t.armed || n->deliver_t.when > n->pend[0].tick)
        arm_at(n, n->pend[0].tick);
}

/* Hand over everything due. A delivery comes after every timer of an earlier order
 * (UAM_TIMER_ORDER_*): with one due, step behind it, so that the order does not depend on
 * when the message was read from the host. What sorts after a delivery (an input entry) or
 * beside it (another node's) is not waited for: it would wait for this one in turn. A hub's
 * grant reached is waited for here, in place: behind its timer, which a replay has none of, the
 * delivery would come after input entries due between the two. */
static void delivery_fire(void *ctx)
{
    uam_link_node *n = ctx;
    uint64_t now = uam_sched_due_now(uam_clock_sched(n->clock), uam_clock_now(n->clock));
    for (uam_timer *t = uam_clock_sched(n->clock)->head, *next; t && t->when <= now; t = next) {
        next = t->next;
        if (t->order >= UAM_TIMER_ORDER_DELIVERY)
            continue;
        if (t->fn != grant_fire) {
            arm_at(n, t->when);
            return;
        }
        uam_clock_cancel(n->clock, t);
        grant_fire(t->ctx);              /* armed past the clock's time again, if at all */
        uam_clock_cancel(n->clock, &n->deliver_t);   /* (what came in the wait armed it) */
        next = uam_clock_sched(n->clock)->head;
    }
    size_t due = 0;
    while (due < n->n_pend && n->pend[due].tick <= now) {
        qmsg q = n->pend[due++];
        if (!ready_push(n->ports[q.port], q))
            free_msg(&q);
    }
    if (due) {
        n->n_pend -= due;
        memmove(n->pend, n->pend + due, n->n_pend * sizeof(qmsg));
    }
    arm_delivery(n);
    deliver_all(n);
}

/* Queue a message for a port: at `tick`, or now if that is 0 or past. */
static uam_status enqueue(uam_link_port *p, const uam_link_msg *m, uint64_t tick, bool may_be_late)
{
    uam_link_node *n = p->node;
    qmsg q = { .tick = tick, .port = p->index };
    if (m->len > UAM_LINK_MAX_MSG)
        return UAM_ERR_INVALID;
    if (!copy_msg(&q, m))
        return UAM_ERR_NOMEM;
    uint64_t now = n->clock ? uam_sched_on_time(uam_clock_sched(n->clock), uam_clock_now(n->clock)) : 0;
    if (n->clock && tick >= now && tick != 0) {
        if (!pend_insert(n, q, false)) {
            free_msg(&q);
            return UAM_ERR_NOMEM;
        }
        arm_delivery(n);
        return UAM_OK;
    }
    if (may_be_late && n->clock && tick && tick < now) {
        q.m.flags |= UAM_LINK_F_LATE;
        p->st.late++;
    }
    if (!ready_push(p, q)) {
        free_msg(&q);
        return UAM_ERR_NOMEM;
    }
    deliver(p);
    return UAM_OK;
}

/* ---- under a recorder or a replayer (link_route.h) ---------------------------- */

/* The tick a message of time `time` is due at on a node whose hub keeps time. */
static uint64_t due_tick(const uam_link_node *n, uint64_t time)
{
    const uint64_t tick = uam_link_node_to_ticks(n, time);
    return tick ? tick : 1;   /* "now" for enqueue is 0; nothing is due before tick 1 anyway */
}

/* Whether a queued message goes by its arrival: its tick is not its time's. (Read from what is
 * saved of it, so that a restored queue goes on in the order it had.) */
static bool by_arrival(const uam_link_node *n, const qmsg *q)
{
    return !stamped(n) || q->tick != due_tick(n, q->m.time);
}

static void order_pending(uam_link_node *n)
{
    n->ordered = true;
    for (size_t i = 0; i < n->n_pend; i++)
        n->pend[i].at_once = by_arrival(n, &n->pend[i]);
}

void uam_link_node_set_gate(uam_link_node *n, struct uam_link_gate *g)
{
    n->gate = g;
    if (g)
        order_pending(n);
}

uam_status uam_link_node_take(uam_link_node *n, unsigned port, const uam_link_msg *m,
                              uint64_t due, bool at_once)
{
    qmsg q = { .tick = due, .port = port, .at_once = at_once };
    if (!n->ordered)
        order_pending(n);
    if (!copy_msg(&q, m))
        return UAM_ERR_NOMEM;
    if (!pend_insert(n, q, false)) {
        free_msg(&q);
        return UAM_ERR_NOMEM;
    }
    arm_delivery(n);
    return UAM_OK;
}

static uint64_t kept_due(const uam_link_node *n)
{
    uint64_t t = UINT64_MAX;
    for (size_t i = 0; i < n->n_kept; i++)
        t = n->kept[i].tick < t ? n->kept[i].tick : t;
    return t;
}

/* The message goes into the queue, having come at tick `at`, and the recorder hears of it. */
static void enter_msg(uam_link_node *n, unsigned port, const uam_link_msg *m, uint64_t due,
                      bool at_once, uint64_t at)
{
    if (uam_link_node_take(n, port, m, due, at_once) != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "link", "%s: out of memory: a message is lost", n->name);
        return;
    }
    if (n->gate)
        n->gate->message(n->gate, port, m, !at_once, due, at);
}

/* Kept messages come, at tick `at`: those due after `now`, or, where `fired`, those due by it. */
static void kept_come(uam_link_node *n, uint64_t now, uint64_t at, bool fired)
{
    size_t left = 0;
    for (size_t i = 0; i < n->n_kept; i++) {
        qmsg q = n->kept[i];
        if (fired ? q.tick <= now : q.tick > now) {
            enter_msg(n, q.port, &q.m, q.tick, q.at_once, at);
            free_msg(&q);
        } else {
            n->kept[left++] = q;
        }
    }
    n->n_kept = left;
    if (left)
        uam_clock_arm(n->clock, &n->kept_t, kept_due(n));
    else
        uam_clock_cancel(n->clock, &n->kept_t);
}

/* All that is due by now comes at once, as from a replay's feed: a timer left behind for the
 * rest would send the delivery behind it (delivery_fire), and past a line event between. */
static void kept_fire(void *ctx)
{
    uam_link_node *n = ctx;
    uam_sched *s = uam_clock_sched(n->clock);
    s->grants++;   /* no stall round of its own: a replay has none */
    kept_come(n, uam_sched_due_now(s, uam_clock_now(n->clock)), kept_due(n), true);
}

/* A message that came with the clock at the tick its machine was last saved at: no time would
 * tell it from those the snapshot holds. It counts as come once the clock has gone on (the next
 * poll), at the latest at the tick it is due, which can be this one. */
static void keep_msg(uam_link_node *n, unsigned port, const uam_link_msg *m, uint64_t due,
                     bool at_once)
{
    qmsg q = { .tick = due, .port = port, .at_once = at_once };
    if (n->n_kept == n->cap_kept) {
        const size_t cap = n->cap_kept ? 2 * n->cap_kept : 16;
        qmsg *v = realloc(n->kept, cap * sizeof(*v));
        if (v) {
            n->kept = v;
            n->cap_kept = cap;
        }
    }
    if (n->n_kept == n->cap_kept || !copy_msg(&q, m)) {
        uam_log(UAM_LOG_ERROR, "link", "%s: out of memory: a message is lost", n->name);
        return;
    }
    n->kept[n->n_kept++] = q;
    uam_clock_arm(n->clock, &n->kept_t, kept_due(n));
}

/* uam_link_node_input under a recorder: the message waits in the node's queue whatever the
 * hub's mode, for its own tick if it came in time, else for the tick after this one, and the
 * recorder logs it. */
static void gated_input(uam_link_node *n, unsigned port, const uam_link_msg *m, uint64_t tick)
{
    if (n->gate->closed || m->len > UAM_LINK_MAX_MSG)
        return;
    const uint64_t now = uam_clock_now(n->clock);
    const uint64_t at = uam_sched_on_time(uam_clock_sched(n->clock), now);
    /* On a loose hub one due this very tick may come before or after the tick's timers fired:
     * the host's timing, so it goes by its arrival. On an exact hub it comes before. */
    const bool in_time = tick && (tick > at || (tick == at && n->sync == UAM_LINK_EXACT));
    uam_link_msg v = *m;
    if (tick && tick < at) {
        v.flags |= UAM_LINK_F_LATE;
        n->ports[port]->st.late++;
    }
    const uint64_t due = in_time ? tick : now + 1;
    if (now == n->gate->saved) {
        keep_msg(n, port, &v, due, !in_time);
        return;
    }
    const uint64_t kept = kept_due(n);   /* (one to come yet: the log does not go back) */
    enter_msg(n, port, &v, due, !in_time, kept < at ? kept : at);
}

static void port_events(uam_link_node *n, uam_link_event ev);

void uam_link_node_line(uam_link_node *n, uam_link_event ev)
{
    if (ev == UAM_LINK_EV_DOWN) {
        n->lost = true;
        n->line_held = false;
        if (n->clock)
            uam_clock_cancel(n->clock, &n->grant_t);
    }
    port_events(n, ev);
    if (ev == UAM_LINK_EV_DOWN && n->lost_fn)
        n->lost_fn(n->lost_ctx);
}

void uam_link_node_set_line(uam_link_node *n, bool up)
{
    n->lost = !up;
    n->line_held = false;
}

bool uam_link_node_line_held(const uam_link_node *n) { return n->line_held; }

bool uam_link_node_take_rewound(uam_link_node *n)
{
    const bool was = n->rewound;
    n->rewound = false;
    return was;
}

uint64_t uam_link_node_tick_hz(const uam_link_node *n) { return n->tick_hz; }

bool uam_link_grant_timer(const uam_timer *t) { return t->fn == grant_fire; }

bool uam_link_arrival_timer(const uam_timer *t)
{
    const uam_link_node *n = t->fn == delivery_fire ? t->ctx : NULL;
    for (size_t i = 0; n && i < n->n_pend; i++)
        if (n->pend[i].at_once)
            return true;
    return false;
}

/* ---- frontend ---------------------------------------------------------------- */

void uam_link_port_set_frontend(uam_link_port *p, bool (*can_receive)(void *ctx),
                                void (*receive)(void *ctx, const uam_link_msg *m),
                                void (*event)(void *ctx, uam_link_event ev), void *ctx)
{
    if (!p)
        return;
    p->can_receive = can_receive;
    p->receive = receive;
    p->event = event;
    p->fe_ctx = ctx;
    if (event && uam_link_port_up(p))
        event(ctx, UAM_LINK_EV_UP);
    deliver(p);
}

bool uam_link_send(uam_link_port *p, uint64_t key, uint32_t flags, uint32_t kind,
                   const void *data, size_t len)
{
    if (!p || len > UAM_LINK_MAX_MSG || kind >= UAM_LINK_KIND_RESERVED)
        return false;
    uam_link_node *n = p->node;
    if (n->clock)   /* the port's count moves (a send from outside a run: restore_changed) */
        uam_machine_touch_(n->clock->brick.machine);
    uint64_t now = uam_link_node_time(n);
    uint64_t lat = uam_link_port_latency_units(p);
    uam_link_msg m = { .time = now > UINT64_MAX - lat ? UINT64_MAX : now + lat,
                       .key = key, .flags = flags, .kind = kind, .seq = p->seq++,
                       .len = (uint32_t)len, .data = data };
    if (n->tap)
        n->tap(n->tap_ctx, p, &m, true);
    if (!n->ops || (n->lost && !n->line_held) || !n->ops->send) {
        p->st.tx_dropped++;
        return false;
    }
    bool nested = n->in_send;
    n->in_send = true;
    bool ok = !n->lost && n->ops->send(n->ops_ctx, p->index, &m);
    n->in_send = nested;
    if (n->gate)
        ok = true;   /* the line is up until its event enters: when the hub went is no guest's
                      * to see (a replay takes everything) */
    if (ok)
        p->st.tx++;
    else
        p->st.tx_dropped++;
    if (!nested)
        deliver_all(n);    /* what came back meanwhile */
    return ok;
}

void uam_link_accept_input(uam_link_port *p)
{
    if (p)
        deliver(p);
}

static void retry_fire(void *ctx)
{
    deliver(ctx);
}

void uam_link_port_retry(uam_link_port *p, uint64_t ticks)
{
    uam_clock *c = p->node->clock;
    if (c && !p->retry_t.armed)
        uam_clock_arm(c, &p->retry_t, uam_clock_now(c) + (ticks ? ticks : 1));
}

bool uam_link_port_attached(const uam_link_port *p) { return p->receive != NULL; }

const char *uam_link_port_name(const uam_link_port *p) { return p->name; }
const char *uam_link_port_bus(const uam_link_port *p) { return p->bus; }
bool uam_link_port_feeds(const uam_link_port *p, const void *ctx)
{
    return ctx && p->state_ctx == ctx;
}

bool uam_link_node_feeds(const uam_link_node *n, const void *ctx)
{
    for (unsigned i = 0; n && i < n->n_ports; i++)
        if (uam_link_port_feeds(n->ports[i], ctx))
            return true;
    return false;
}

bool uam_link_node_outside(const uam_link_node *n)
{
    return uam_link_node_connected(n) && n->ops->type && strcmp(n->ops->type, "hub")
           && strcmp(n->ops->type, UAM_LINK_REPLAY);
}

uint64_t uam_link_port_latency(const uam_link_port *p) { return p->latency; }

uint64_t uam_link_port_latency_units(const uam_link_port *p)
{
    unsigned __int128 u = ((unsigned __int128)p->latency * p->node->unit_hz + UAM_LINK_UNIT_HZ - 1)
                        / UAM_LINK_UNIT_HZ;
    return u > UINT64_MAX ? UINT64_MAX : (uint64_t)u;
}

void uam_link_port_set_state(uam_link_port *p, void (*save)(void *ctx, uam_state_writer *w),
                             void (*restore)(void *ctx, uam_state_reader *r), void *ctx)
{
    p->save = save;
    p->restore = restore;
    p->state_ctx = ctx;
}
unsigned uam_link_port_index(const uam_link_port *p) { return p->index; }
uam_link_node *uam_link_port_node(const uam_link_port *p) { return p->node; }
const uam_link_stats *uam_link_port_stats(const uam_link_port *p) { return &p->st; }
size_t uam_link_port_ready(const uam_link_port *p) { return p->r_len; }

bool uam_link_port_up(const uam_link_port *p)
{
    return p->node->ops && (!p->node->lost || p->node->line_held);
}

/* ---- node -------------------------------------------------------------------- */

static void set_name(char *dst, const char *src)
{
    size_t len = src ? strlen(src) : 0;
    if (len >= UAM_LINK_NAME_MAX)
        len = UAM_LINK_NAME_MAX - 1;
    if (len)
        memcpy(dst, src, len);
    dst[len] = 0;
}

uam_link_node *uam_link_node_create(const char *name)
{
    uam_link_node *n = calloc(1, sizeof(*n));
    if (!n)
        return NULL;
    set_name(n->name, name);
    n->unit_hz = UAM_LINK_UNIT_HZ;
    n->grant_tick = 0;
    uam_timer_init(&n->deliver_t, delivery_fire, n);
    n->deliver_t.order = UAM_TIMER_ORDER_DELIVERY;
    uam_timer_init(&n->grant_t, grant_fire, n);
    uam_timer_init(&n->kept_t, kept_fire, n);
    n->kept_t.host = true;
    n->kept_t.order = UAM_TIMER_ORDER_FEED;
    n->grant_t.host = true;   /* the hub's progress, not the guest's: never saved */
    return n;
}

static void drop_queues(uam_link_node *n)
{
    for (size_t i = 0; i < n->n_pend; i++)
        free_msg(&n->pend[i]);
    n->n_pend = 0;
    for (size_t i = 0; i < n->n_kept; i++)
        free_msg(&n->kept[i]);
    n->n_kept = 0;
    if (n->clock)
        uam_clock_cancel(n->clock, &n->kept_t);
    for (unsigned i = 0; i < n->n_ports; i++) {
        uam_link_port *p = n->ports[i];
        for (size_t k = 0; k < p->r_len; k++)
            free_msg(&p->ready[p->r_head + k]);
        p->r_head = p->r_len = 0;
    }
}

void uam_link_node_destroy(uam_link_node *n)
{
    if (!n)
        return;
    if (n->gate)
        n->gate->gone(n->gate);
    uam_link_node_clear_clock(n);
    if (n->ops && n->ops->close)
        n->ops->close(n->ops_ctx);
    drop_queues(n);
    for (unsigned i = 0; i < n->n_ports; i++) {
        free(n->ports[i]->ready);
        free(n->ports[i]);
    }
    free(n->ports);
    free(n->pend);
    free(n->kept);
    free(n);
}

const char *uam_link_node_name(const uam_link_node *n) { return n->name; }

uam_link_port *uam_link_node_add_port(uam_link_node *n, const char *name, const char *bus,
                                      uint64_t latency)
{
    if (!n || !name || !*name || uam_link_node_find_port(n, name))
        return NULL;
    uam_link_port *p = calloc(1, sizeof(*p));
    uam_link_port **np = realloc(n->ports, (n->n_ports + 1) * sizeof(*np));
    if (!p || !np) {
        free(p);
        if (np)
            n->ports = np;
        return NULL;
    }
    n->ports = np;
    p->node = n;
    set_name(p->name, name);
    set_name(p->bus, bus && *bus ? bus : name);
    p->latency = latency;
    p->index = n->n_ports;
    uam_timer_init(&p->retry_t, retry_fire, p);
    n->ports[n->n_ports++] = p;
    return p;
}

uam_link_port *uam_link_node_find_port(const uam_link_node *n, const char *name)
{
    for (unsigned i = 0; n && name && i < n->n_ports; i++)
        if (!strcmp(n->ports[i]->name, name))
            return n->ports[i];
    return NULL;
}

unsigned uam_link_node_ports(const uam_link_node *n) { return n->n_ports; }

uam_link_port *uam_link_node_port(const uam_link_node *n, unsigned index)
{
    return index < n->n_ports ? n->ports[index] : NULL;
}

/* A node that waits for grants keeps a timer at the tick it may not pass. */
static void arm_grant(uam_link_node *n)
{
    if (!n->clock)
        return;
    if (!uam_link_node_timed(n) || n->grant_tick == UINT64_MAX)
        uam_clock_cancel(n->clock, &n->grant_t);
    else
        uam_clock_arm(n->clock, &n->grant_t, n->grant_tick);
}

uam_status uam_link_node_set_clock(uam_link_node *n, uam_clock *clock, uint64_t tick_hz)
{
    if (!n || !clock || !tick_hz || (n->clock && n->clock != clock))
        return UAM_ERR_INVALID;
    n->clock = clock;
    n->tick_hz = tick_hz;
    n->grant_tick = uam_link_node_to_ticks(n, n->grant_time);
    arm_grant(n);
    return UAM_OK;
}

void uam_link_node_set_rank(uam_link_node *n, unsigned rank) { n->rank = rank; }

uam_clock *uam_link_node_clock(const uam_link_node *n) { return n->clock; }

void uam_link_node_clear_clock(uam_link_node *n)
{
    if (!n || !n->clock)
        return;
    uam_clock_cancel(n->clock, &n->deliver_t);
    uam_clock_cancel(n->clock, &n->grant_t);
    uam_clock_cancel(n->clock, &n->kept_t);
    for (unsigned i = 0; i < n->n_ports; i++)
        uam_clock_cancel(n->clock, &n->ports[i]->retry_t);
    n->clock = NULL;
    n->tick_hz = 0;
}

uam_status uam_link_port_inject(uam_link_port *p, const uam_link_msg *m, uint64_t at_tick)
{
    if (!p || !m)
        return UAM_ERR_INVALID;
    if (p->node->clock)
        uam_machine_touch_(p->node->clock->brick.machine);
    return enqueue(p, m, at_tick, false);
}

void uam_link_node_set_tap(uam_link_node *n, uam_link_tap_fn fn, void *ctx)
{
    n->tap = fn;
    n->tap_ctx = ctx;
}

bool uam_link_node_lost(const uam_link_node *n) { return n->lost; }

void uam_link_node_set_lost_handler(uam_link_node *n, void (*fn)(void *ctx), void *ctx)
{
    n->lost_fn = fn;
    n->lost_ctx = ctx;
}

/* ---- transport side ---------------------------------------------------------- */

static void port_events(uam_link_node *n, uam_link_event ev)
{
    for (unsigned i = 0; i < n->n_ports; i++)
        if (n->ports[i]->event)
            n->ports[i]->event(n->ports[i]->fe_ctx, ev);
}

void uam_link_node_set_transport(uam_link_node *n, const uam_link_transport *ops, void *ctx)
{
    bool was_up = n->ops && !n->lost;
    if (n->gate)
        n->gate->moved(n->gate);   /* the log describes the hub it was on */
    if (n->ops && n->ops->close && (n->ops != ops || n->ops_ctx != ctx))
        n->ops->close(n->ops_ctx);
    n->ops = ops;
    n->ops_ctx = ctx;
    n->lost = false;
    n->quiescent = false;
    if (!ops) {
        n->sync = UAM_LINK_FREE;
        n->grant_time = 0;
        n->grant_tick = 0;
    }
    arm_grant(n);
    bool up = ops != NULL;
    if (up != was_up)
        port_events(n, up ? UAM_LINK_EV_UP : UAM_LINK_EV_DOWN);
}

bool uam_link_node_connected(const uam_link_node *n) { return n->ops && !n->lost; }

const uam_link_transport *uam_link_node_transport(const uam_link_node *n, void **ctx)
{
    if (ctx)
        *ctx = n->ops_ctx;
    return n->ops;
}

void uam_link_node_set_sync(uam_link_node *n, uam_link_sync sync, uint64_t unit_hz)
{
    n->sync = sync;
    if (unit_hz)
        n->unit_hz = unit_hz;
    n->grant_tick = uam_link_node_to_ticks(n, n->grant_time);
    arm_grant(n);
}

uam_link_sync uam_link_node_sync(const uam_link_node *n) { return n->sync; }
uint64_t uam_link_node_unit_hz(const uam_link_node *n) { return n->unit_hz; }

void uam_link_node_input(uam_link_node *n, unsigned port, const uam_link_msg *m)
{
    n->received++;          /* counted whatever it is: the hub counts what it sent */
    if (port >= n->n_ports || m->kind >= UAM_LINK_KIND_RESERVED)
        return;
    n->quiescent = false;
    const uint64_t tick = stamped(n) ? due_tick(n, m->time) : 0;
    if (__builtin_expect(n->gate != NULL, 0)) {
        gated_input(n, port, m, tick);
        return;
    }
    (void)enqueue(n->ports[port], m, tick, true);
}

void uam_link_node_grant(uam_link_node *n, uint64_t time)
{
    if (time <= n->grant_time)
        return;
    n->grant_time = time;
    n->grant_tick = uam_link_node_to_ticks(n, time);
    if (n->clock && n->grant_t.armed)
        arm_grant(n);
}

void uam_link_node_quiescent(uam_link_node *n) { n->quiescent = true; }

void uam_link_node_set_lost(uam_link_node *n)
{
    if (n->lost || !n->ops)
        return;
    n->lost = true;
    if (n->clock)
        uam_clock_cancel(n->clock, &n->grant_t);
    if (n->gate) {   /* the event enters from the recorder's timer; till then the line is up */
        n->line_held = true;
        if (!n->gate->closed)
            n->gate->line(n->gate, UAM_LINK_EV_DOWN);
        return;
    }
    uam_link_node_line(n, UAM_LINK_EV_DOWN);
}

/* ---- keeping time ------------------------------------------------------------ */

uint64_t uam_link_node_grant_tick(const uam_link_node *n)
{
    return stamped(n) && n->ops && !n->lost ? n->grant_tick : UINT64_MAX;
}

uint64_t uam_link_node_next_delivery(const uam_link_node *n)
{
    return n->n_pend ? n->pend[0].tick : UINT64_MAX;
}

void uam_link_node_report(uam_link_node *n, uint64_t reached, uint64_t quiet)
{
    if (n->ops && !n->lost && n->ops->report)
        n->ops->report(n->ops_ctx, reached, quiet, n->received);
}

uint64_t uam_link_node_received(const uam_link_node *n) { return n->received; }

bool uam_link_node_poll(uam_link_node *n)
{
    if (n->line_held && !n->gate)   /* lost as a recording ended: the ports hear it now */
        uam_link_node_line(n, UAM_LINK_EV_DOWN);
    if (!n->ops || n->lost)
        return !n->lost;
    if (n->gate) {
        if (n->gate->closed || (!n->waiting && n->gate->hold(n->gate)))
            return true;            /* the recording is ending, or not ready: nothing is read */
        const uint64_t now = uam_clock_now(n->clock);
        if (n->n_kept && !n->waiting && now != n->gate->saved) {
            if (kept_due(n) < now)
                return true;        /* one to come at a tick past: the same */
            kept_come(n, now, now, false);
        }
    }
    if (n->ops->poll && !n->ops->poll(n->ops_ctx, 0)) {
        uam_link_node_set_lost(n);
        return false;
    }
    return true;
}

int uam_link_node_fd(const uam_link_node *n)
{
    return n->ops && !n->lost && n->ops->fd && !(n->gate && n->gate->closed)
           ? n->ops->fd(n->ops_ctx) : -1;
}

void uam_link_node_set_waiter(uam_link_node *n, bool (*wait)(void *ctx, uam_link_node *n),
                              void *ctx)
{
    n->wait = wait;
    n->wait_ctx = ctx;
}

/* Wait for the hub once. False: gave up (asked to stop) or the hub is gone. */
static bool wait_once(uam_link_node *n)
{
    if (n->wait) {
        n->waiting = true;
        const bool on = n->wait(n->wait_ctx, n);
        n->waiting = false;
        return on && !n->lost;
    }
    if (!n->ops->poll(n->ops_ctx, -1)) {
        uam_link_node_set_lost(n);
        return false;
    }
    return true;
}

/* A processor reached the grant while running: say so and wait for more. */
static void grant_fire(void *ctx)
{
    uam_link_node *n = ctx;
    uam_clock_sched(n->clock)->grants++;
    if (!uam_link_node_timed(n))
        return;
    uint64_t now = uam_clock_now(n->clock);
    if (n->grant_tick > now) {          /* moved while the timer was due */
        arm_grant(n);
        return;
    }
    uint64_t t = uam_link_node_from_ticks(n, now);
    n->ops->report(n->ops_ctx, t, t, n->received);
    bool ok = true;
    while (ok && n->grant_tick <= now)
        ok = wait_once(n);
    if (!uam_link_node_timed(n))
        return;                          /* the hub is gone: run on alone */
    if (ok)
        arm_grant(n);
    else                                 /* asked to stop: the run ends within a block */
        uam_clock_arm(n->clock, &n->grant_t, now + 1);
}

/* The earliest timer other than the grant timer. */
static uint64_t next_own_event(const uam_link_node *n)
{
    return uam_clock_next_other(n->clock, &n->grant_t);
}

int uam_link_node_idle(uam_link_node *n, uint64_t limit, bool promise)
{
    if (!uam_link_node_timed(n))
        return 0;
    uam_clock *c = n->clock;
    uint64_t now = uam_clock_now(c), g = n->grant_tick, event = next_own_event(n);
    /* Granted all time with nothing of its own to come (the others have left), and nothing
     * but the hub to wake it: a run with a time limit ends there, not waiting for ever. */
    const bool alone = promise && event == UINT64_MAX && g == UINT64_MAX && now < limit
                    && limit < UAM_SCHED_TIME_MAX;
    if (event <= g && !alone)
        return 0;
    uam_clock_cancel(c, &n->grant_t);
    if (now < g) {
        uam_clock_skip_to(c, g < limit ? g : limit);
        now = uam_clock_now(c);
    }
    if (now < g || now >= limit) {
        arm_grant(n);
        return 1;
    }
    n->quiescent = false;
    uint64_t t = uam_link_node_from_ticks(n, now);
    uint64_t quiet = !promise ? t : event == UINT64_MAX ? UAM_LINK_NEVER
                                                         : uam_link_node_from_ticks(n, event);
    n->ops->report(n->ops_ctx, t, quiet, n->received);
    /* Having promised, stay put until the grant covers the next thing that can
     * happen here (a message that arrives meanwhile is one). Without a promise
     * the others wait for this node, so follow every grant. */
    bool ok = true;
    uint64_t had = n->received;      /* a message handed over at once may have woken a processor */
    while (ok && !n->quiescent && n->received == had
           && (promise ? n->grant_tick < next_own_event(n) : n->grant_tick <= now))
        ok = wait_once(n);
    if (!uam_link_node_timed(n))
        return 1;
    bool dead = n->quiescent && promise && next_own_event(n) == UINT64_MAX;
    arm_grant(n);
    return dead ? -1 : 1;
}

/* ---- state ------------------------------------------------------------------- */

static void put_msg(uam_state_writer *w, const qmsg *q)
{
    uam_state_put_u64(w, q->m.time);
    uam_state_put_u64(w, q->m.key);
    uam_state_put_u32(w, q->m.flags);
    uam_state_put_u32(w, q->m.kind);
    uam_state_put_u32(w, q->m.src);
    uam_state_put_u32(w, q->m.seq);
    uam_state_put_u64(w, q->tick);
    uam_state_put_u32(w, q->port);
    uam_state_put_u32(w, q->m.len);
    if (q->m.len)
        uam_state_put_bytes(w, q->m.data, q->m.len);
}

static bool get_msg(uam_state_reader *r, uam_link_node *n, qmsg *q)
{
    memset(q, 0, sizeof(*q));
    q->m.time = uam_state_get_u64(r);
    q->m.key = uam_state_get_u64(r);
    q->m.flags = uam_state_get_u32(r);
    q->m.kind = uam_state_get_u32(r);
    q->m.src = uam_state_get_u32(r);
    q->m.seq = uam_state_get_u32(r);
    q->tick = uam_state_get_u64(r);
    q->port = uam_state_get_u32(r);
    q->m.len = uam_state_get_u32(r);
    if (!uam_state_ok(r))
        return false;
    if (q->m.len > UAM_LINK_MAX_MSG || q->port >= n->n_ports) {
        uam_state_fail(r, "link %s: a saved message does not fit this node", n->name);
        return false;
    }
    uint8_t *d = malloc(q->m.len ? q->m.len : 1);
    if (!d) {
        uam_state_fail(r, "link %s: out of memory", n->name);
        return false;
    }
    if (q->m.len)
        uam_state_get_bytes(r, d, q->m.len);
    q->m.data = d;
    return true;
}

/* What the hub has granted is not saved: it is where the hub's progress stood, which on a
 * hub of other processes the host's timing decides. The record keeps its place: a grant of 0
 * and the grant timer not armed, so that a restored node waits for its hub's next grant. */
void uam_link_node_save(uam_link_node *n, uam_state_writer *w)
{
    uam_state_put_u32(w, n->n_ports);
    uam_state_put_u64(w, 0);
    for (unsigned i = 0; i < n->n_ports; i++) {
        const uam_link_port *p = n->ports[i];
        uam_state_put_bytes(w, p->name, sizeof(p->name));
        uam_state_put_u32(w, p->seq);
        uam_state_put_u64(w, p->r_len);
        for (size_t k = 0; k < p->r_len; k++)
            put_msg(w, &p->ready[p->r_head + k]);
    }
    uam_state_put_u64(w, n->n_pend);
    for (size_t i = 0; i < n->n_pend; i++)
        put_msg(w, &n->pend[i]);
    uam_state_put_timer(w, &n->deliver_t);
    uam_state_put_bool(w, false);
    uam_state_put_timer(w, &n->grant_t);   /* written as not armed (uam_timer.host) */
    for (unsigned i = 0; i < n->n_ports; i++) {
        uam_state_put_timer(w, &n->ports[i]->retry_t);
        uam_state_put_bool(w, n->ports[i]->save != NULL);
        if (n->ports[i]->save)
            n->ports[i]->save(n->ports[i]->state_ctx, w);
    }
}

void uam_link_node_restore(uam_link_node *n, uam_state_reader *r)
{
    drop_queues(n);
    uam_state_expect_u32(r, n->n_ports, "link ports");
    uint64_t grant = uam_state_get_u64(r);
    for (unsigned i = 0; i < n->n_ports && uam_state_ok(r); i++) {
        uam_link_port *p = n->ports[i];
        char saved[UAM_LINK_NAME_MAX];
        uam_state_get_bytes(r, saved, sizeof(saved));
        saved[sizeof(saved) - 1] = 0;
        if (uam_state_ok(r) && strcmp(saved, p->name)) {
            uam_state_fail(r, "link %s: port %u is '%s' in the snapshot but '%s' here (give the "
                           "ports in the same order)", n->name, i, saved, p->name);
            return;
        }
        p->seq = uam_state_get_u32(r);
        uint64_t count = uam_state_get_u64(r);
        for (uint64_t k = 0; k < count && uam_state_ok(r); k++) {
            qmsg q;
            if (get_msg(r, n, &q) && !ready_push(p, q))
                free_msg(&q);
        }
    }
    uint64_t count = uam_state_get_u64(r);
    for (uint64_t k = 0; k < count && uam_state_ok(r); k++) {
        qmsg q;
        if (!get_msg(r, n, &q))
            break;
        q.at_once = n->ordered && by_arrival(n, &q);
        if (!pend_insert(n, q, true))
            free_msg(&q);
    }
    uam_state_get_timer(r, &n->deliver_t);
    bool grant_armed = uam_state_get_bool(r);
    uam_state_get_timer(r, &n->grant_t);
    for (unsigned i = 0; i < n->n_ports && uam_state_ok(r); i++) {
        uam_link_port *p = n->ports[i];
        uam_state_get_timer(r, &p->retry_t);
        if (uam_state_get_bool(r) != (p->restore != NULL))
            uam_state_fail(r, "link %s: port %s is used differently", n->name, p->name);
        else if (p->restore)
            p->restore(p->state_ctx, r);
    }
    if (!uam_state_ok(r))
        return;
    n->quiescent = false;
    n->in_send = false;
    if (uam_link_node_connected(n)) {
        /* A live hub does not go back with us: keep what it has granted since. */
        if (grant > n->grant_time)
            n->grant_time = grant;
        if (n->sync != UAM_LINK_EXACT) {
            /* Under a recorder it enters as input does; a replay enters the log's. */
            const uam_machine *m = n->clock ? n->clock->brick.machine : NULL;
            if (m && m->world->rec)
                n->rewound = true;
            else
                port_events(n, UAM_LINK_EV_REWOUND);
        }
    } else {
        n->grant_time = grant;
    }
    n->grant_tick = uam_link_node_to_ticks(n, n->grant_time);
    /* Saved without a hub, restored with one that keeps time: start waiting. */
    if (!grant_armed && uam_link_node_timed(n) && n->grant_tick != UINT64_MAX)
        uam_clock_arm(n->clock, &n->grant_t, n->grant_tick);
}

/*
 * link_hub.c - The link hub (uam/link.h): routes messages between nodes over
 * named buses and, in the timed modes, grants each node the time it may run to.
 *
 * The hub knows members, not machines: something that takes messages and
 * grants (uam_link_member_ops). A node in the same process is one kind of
 * member (uam_link_hub_attach, below); a connection to another process is the
 * other (the host library's link_wire.c). A world holds one hub for the nodes of
 * its machines (world.h); a hub of its own serves other processes (uam-link-hub).
 *
 * Granting. Each member says where it stands (`reached`) and how long it stays
 * quiet if left alone (`quiet`). The earliest time member j can next act is
 *
 *     act(j) = min(quiet(j), min over its neighbours k of act(k) + latency(k))
 *
 * (a message from k can wake it), found by relaxation. Nothing from j then
 * takes effect before act(j) + latency(j), so member i may run to
 *
 *     grant(i) = min over its neighbours j of act(j) + latency(j)
 *
 * In loose mode the configured skew is added, trading late messages for fewer
 * round trips. Members are neighbours when they share a bus.
 *
 * A node of this process (uam_link_hub_attach, a world's machine) is a member whose time
 * its owner keeps: the world's runner (turn_runner.c) grants its machines time from the
 * latencies itself, and the hub only routes. A hub with such members grants nothing and
 * settles nothing on its own; messages it holds on an arbitrated bus are settled when the
 * owner says where its members stand (uam_link_hub_release).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/link.h"
#include "uam/link_route.h"

typedef struct hport {
    unsigned member, port, bus;
    uint64_t latency;
} hport;

typedef struct held {
    uam_link_msg m;          /* data owned */
    unsigned     bus, member, port;
} held;

typedef struct hbus {
    char               name[UAM_LINK_NAME_MAX];
    uam_link_medium    medium;
    uint64_t           slot;
    uam_link_medium_fn fn;
    void              *fn_ctx;
} hbus;

typedef struct member {
    bool     alive, told_quiet;
    bool     owned;          /* a node of this process: its owner keeps its time */
    char     name[UAM_LINK_NAME_MAX];
    const uam_link_member_ops *ops;
    void    *ctx;
    uint64_t reached, quiet, latency, granted;
    uint64_t act;            /* scratch: the relaxation's result */
    /* Messages sent to it that it has not yet said it took: a report made
     * without having seen them does not cancel the wake-up they are. */
    uint64_t  n_sent;
    struct unseen { uint64_t index, time; } *unseen;
    unsigned  n_unseen, cap_unseen;
} member;

/* The routing table (link_route.h): for each port of each member, what a send from it
 * reaches, read at sealing. A receiver: its node and port, and how the message is handed
 * over (put NULL: uam_link_node_input at once, on the sender's thread). */
typedef struct hdest {
    uam_link_node  *node;
    unsigned        port, member;
    uam_link_put_fn put;
    void           *put_ctx;
} hdest;

typedef struct hroute {
    bool     fast;           /* a broadcast or point-to-point bus: the table routes it */
    uint32_t src;            /* the message's source number (uam_link_hub_msg) */
    unsigned first, n;       /* its receivers: rt_dest[first, +n) */
} hroute;

struct uam_link_hub {
    uam_link_hub_config cfg;
    member  *members;
    unsigned n_members, n_alive;
    hport   *ports;
    unsigned n_ports;
    hbus    *buses;
    unsigned n_buses;
    held    *held;
    unsigned n_held, cap_held;
    unsigned n_owned;        /* members whose time their owner keeps */
    bool     busy;           /* inside settle(): run it again instead of nesting */
    bool     again;
    /* The routing table, NULL: none (sends take uam_link_hub_msg's way). Made by
     * uam_link_hub_routes_seal, dropped by any change of members, ports or buses; read-only
     * in between, by every sender. rt_base[m] + port indexes rt for member m's port. */
    hroute  *rt;
    unsigned *rt_base;
    unsigned  n_rt;
    hdest   *rt_dest;
    unsigned  n_rt_dest;
};

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

void uam_link_hub_routes_drop(uam_link_hub *h)
{
    free(h->rt);
    free(h->rt_base);
    free(h->rt_dest);
    h->rt = NULL;
    h->rt_base = NULL;
    h->rt_dest = NULL;
    h->n_rt = h->n_rt_dest = 0;
}

uam_link_hub *uam_link_hub_create(const uam_link_hub_config *cfg)
{
    uam_link_hub *h = calloc(1, sizeof(*h));
    if (!h)
        return NULL;
    if (cfg)
        h->cfg = *cfg;
    if (!h->cfg.unit_hz)
        h->cfg.unit_hz = UAM_LINK_UNIT_HZ;
    return h;
}

void uam_link_hub_destroy(uam_link_hub *h)
{
    if (!h)
        return;
    uam_link_hub_routes_drop(h);
    for (unsigned i = 0; i < h->n_held; i++)
        free((uint8_t *)(uintptr_t)h->held[i].m.data);
    for (unsigned i = 0; i < h->n_members; i++)
        free(h->members[i].unseen);
    free(h->held);
    free(h->members);
    free(h->ports);
    free(h->buses);
    free(h);
}

uam_status uam_link_hub_set_config(uam_link_hub *h, const uam_link_hub_config *cfg)
{
    if (!h || h->n_members)
        return UAM_ERR_INVALID;
    h->cfg = cfg ? *cfg : (uam_link_hub_config){ .sync = UAM_LINK_FREE };
    if (!h->cfg.unit_hz)
        h->cfg.unit_hz = UAM_LINK_UNIT_HZ;
    return UAM_OK;
}

uam_status uam_link_hub_reset(uam_link_hub *h)
{
    if (!h || h->n_alive)
        return UAM_ERR_INVALID;
    uam_link_hub_routes_drop(h);
    for (unsigned i = 0; i < h->n_held; i++)
        free((uint8_t *)(uintptr_t)h->held[i].m.data);
    for (unsigned i = 0; i < h->n_members; i++)
        free(h->members[i].unseen);
    h->n_held = h->n_members = h->n_ports = h->n_owned = 0;
    return UAM_OK;
}

const uam_link_hub_config *uam_link_hub_get_config(const uam_link_hub *h) { return &h->cfg; }
unsigned uam_link_hub_members(const uam_link_hub *h) { return h->n_alive; }

/* ---- buses ------------------------------------------------------------------- */

static int find_bus(const uam_link_hub *h, const char *name)
{
    for (unsigned i = 0; i < h->n_buses; i++)
        if (!strcmp(h->buses[i].name, name))
            return (int)i;
    return -1;
}

static int get_bus(uam_link_hub *h, const char *name)
{
    int b = find_bus(h, name);
    if (b >= 0)
        return b;
    if (!name || !*name || strlen(name) >= UAM_LINK_NAME_MAX)
        return -1;
    hbus *nb = realloc(h->buses, (h->n_buses + 1) * sizeof(*nb));
    if (!nb)
        return -1;
    h->buses = nb;
    memset(&nb[h->n_buses], 0, sizeof(*nb));
    strcpy(nb[h->n_buses].name, name);
    nb[h->n_buses].medium = UAM_LINK_BROADCAST;
    return (int)h->n_buses++;
}

uam_status uam_link_hub_add_bus(uam_link_hub *h, const char *name, uam_link_medium medium,
                                uint64_t slot)
{
    if (find_bus(h, name) >= 0 || medium == UAM_LINK_CUSTOM)
        return UAM_ERR_INVALID;
    uam_link_hub_routes_drop(h);
    int b = get_bus(h, name);
    if (b < 0)
        return UAM_ERR_INVALID;
    h->buses[b].medium = medium;
    h->buses[b].slot = slot;
    return UAM_OK;
}

uam_status uam_link_hub_set_medium(uam_link_hub *h, const char *name, uam_link_medium_fn fn,
                                   void *ctx)
{
    int b = fn ? get_bus(h, name) : -1;
    if (b < 0)
        return UAM_ERR_INVALID;
    uam_link_hub_routes_drop(h);
    h->buses[b].medium = UAM_LINK_CUSTOM;
    h->buses[b].fn = fn;
    h->buses[b].fn_ctx = ctx;
    return UAM_OK;
}

/* ---- granting ---------------------------------------------------------------- */

static bool neighbours(const uam_link_hub *h, unsigned a, unsigned b)
{
    for (unsigned i = 0; i < h->n_ports; i++) {
        if (h->ports[i].member != a)
            continue;
        for (unsigned k = 0; k < h->n_ports; k++)
            if (h->ports[k].member == b && h->ports[k].bus == h->ports[i].bus)
                return true;
    }
    return false;
}

static bool on_bus(const uam_link_hub *h, unsigned mem, unsigned bus)
{
    for (unsigned i = 0; i < h->n_ports; i++)
        if (h->ports[i].member == mem && h->ports[i].bus == bus)
            return true;
    return false;
}

static void send_to(uam_link_hub *h, unsigned mem, unsigned port, const uam_link_msg *m)
{
    member *d = &h->members[mem];
    if (!d->alive)
        return;
    if (m->time < d->quiet)
        d->quiet = m->time;          /* it may act from then on */
    d->told_quiet = false;
    d->n_sent++;
    if (h->cfg.sync != UAM_LINK_FREE && !d->owned) {
        if (d->n_unseen == d->cap_unseen) {
            unsigned cap = d->cap_unseen ? d->cap_unseen * 2 : 16;
            struct unseen *nu = realloc(d->unseen, cap * sizeof(*nu));
            if (nu) {
                d->unseen = nu;
                d->cap_unseen = cap;
            }
        }
        if (d->n_unseen < d->cap_unseen)
            d->unseen[d->n_unseen++] = (struct unseen){ d->n_sent, m->time };
    }
    d->ops->msg(d->ctx, port, m);
}

void uam_link_hub_deliver(uam_link_hub *h, unsigned member_id, unsigned port,
                          const uam_link_msg *m)
{
    if (member_id < h->n_members)
        send_to(h, member_id, port, m);
}

static void broadcast(uam_link_hub *h, unsigned bus, unsigned from, unsigned from_port,
                      const uam_link_msg *m)
{
    for (unsigned i = 0; i < h->n_ports; i++) {
        const hport *p = &h->ports[i];
        if (p->bus == bus && !(p->member == from && p->port == from_port))
            send_to(h, p->member, p->port, m);
    }
}

static void relax(uam_link_hub *h)
{
    for (unsigned i = 0; i < h->n_members; i++)
        h->members[i].act = h->members[i].alive ? h->members[i].quiet : UAM_LINK_NEVER;
    for (unsigned round = 0; round < h->n_members; round++) {
        bool changed = false;
        for (unsigned j = 0; j < h->n_members; j++) {
            if (!h->members[j].alive)
                continue;
            for (unsigned k = 0; k < h->n_members; k++) {
                if (k == j || !h->members[k].alive || !neighbours(h, j, k))
                    continue;
                uint64_t v = sat_add(h->members[k].act, h->members[k].latency);
                if (v < h->members[j].act) {
                    h->members[j].act = v;
                    changed = true;
                }
            }
        }
        if (!changed)
            break;
    }
}

/* Messages held on an arbitrated bus for time `t` are settled once nothing more
 * can be sent for that time: the lowest key takes the bus, the others go back
 * to their senders marked lost. */
static bool release_held(uam_link_hub *h)
{
    bool any = false;
    for (unsigned b = 0; b < h->n_buses; b++) {
        for (;;) {
            uint64_t t = UAM_LINK_NEVER;
            for (unsigned i = 0; i < h->n_held; i++)
                if (h->held[i].bus == b && h->held[i].m.time < t)
                    t = h->held[i].m.time;
            if (t == UAM_LINK_NEVER)
                break;
            uint64_t safe = UAM_LINK_NEVER;
            for (unsigned k = 0; k < h->n_members; k++)
                if (h->members[k].alive && on_bus(h, k, b)) {
                    uint64_t v = sat_add(h->members[k].act, h->members[k].latency);
                    if (v < safe)
                        safe = v;
                }
            if (safe <= t)
                break;
            int win = -1;
            for (unsigned i = 0; i < h->n_held; i++) {
                const held *c = &h->held[i];
                if (c->bus != b || c->m.time != t)
                    continue;
                const held *w = win < 0 ? NULL : &h->held[win];
                if (!w || c->m.key < w->m.key || (c->m.key == w->m.key && c->m.src < w->m.src))
                    win = (int)i;
            }
            unsigned kept = 0;
            for (unsigned i = 0; i < h->n_held; i++) {
                held c = h->held[i];
                if (c.bus != b || c.m.time != t) {
                    h->held[kept++] = c;
                    continue;
                }
                if ((int)i == win) {
                    broadcast(h, b, c.member, c.port, &c.m);
                } else {
                    c.m.flags |= UAM_LINK_F_LOST;
                    send_to(h, c.member, c.port, &c.m);
                }
                free((uint8_t *)(uintptr_t)c.m.data);
            }
            h->n_held = kept;
            any = true;
        }
    }
    return any;
}

static void settle_once(uam_link_hub *h)
{
    if (h->cfg.sync == UAM_LINK_FREE || h->n_alive < h->cfg.start_members)
        return;
    h->cfg.start_members = 0;    /* started: who leaves later does not stop the clocks */
    relax(h);
    if (release_held(h))
        relax(h);
    bool all_quiet = h->n_alive > 0 && !h->n_held;
    for (unsigned i = 0; i < h->n_members; i++)
        if (h->members[i].alive && h->members[i].act != UAM_LINK_NEVER)
            all_quiet = false;
    for (unsigned i = 0; i < h->n_members; i++) {
        member *m = &h->members[i];
        if (!m->alive)
            continue;
        uint64_t g = UAM_LINK_NEVER;
        for (unsigned j = 0; j < h->n_members; j++) {
            if (j == i || !h->members[j].alive || !neighbours(h, i, j))
                continue;
            uint64_t v = sat_add(h->members[j].act, h->members[j].latency);
            if (v < g)
                g = v;
        }
        if (h->cfg.sync == UAM_LINK_LOOSE)
            g = sat_add(g, h->cfg.skew);
        /* Not past a message still held on one of its buses. */
        for (unsigned k = 0; k < h->n_held; k++)
            if (on_bus(h, i, h->held[k].bus) && h->held[k].m.time < g)
                g = h->held[k].m.time;
        if (g > m->granted) {
            m->granted = g;
            m->ops->grant(m->ctx, g);
        }
        if (all_quiet && !m->told_quiet) {
            m->told_quiet = true;
            if (m->ops->quiescent)
                m->ops->quiescent(m->ctx);
        }
    }
}

/* Granting can make a member (one in this process) send at once; fold that into
 * one more pass instead of nesting. */
static void settle(uam_link_hub *h)
{
    if (h->n_owned)
        return;                  /* the owner of the members keeps their time */
    if (h->busy) {
        h->again = true;
        return;
    }
    h->busy = true;
    do {
        h->again = false;
        settle_once(h);
    } while (h->again);
    h->busy = false;
}

/* ---- members ----------------------------------------------------------------- */

int uam_link_hub_join(uam_link_hub *h, const char *name, const uam_link_member_ops *ops,
                      void *ctx, uint64_t time)
{
    if (!ops || !ops->msg || !ops->grant)
        return -1;
    uam_link_hub_routes_drop(h);
    member *nm = realloc(h->members, (h->n_members + 1) * sizeof(*nm));
    if (!nm)
        return -1;
    h->members = nm;
    member *m = &nm[h->n_members];
    memset(m, 0, sizeof(*m));
    m->alive = true;
    m->ops = ops;
    m->ctx = ctx;
    m->reached = m->quiet = time;
    m->latency = UAM_LINK_NEVER;
    size_t len = name ? strlen(name) : 0;
    if (len >= UAM_LINK_NAME_MAX)
        len = UAM_LINK_NAME_MAX - 1;
    if (len)
        memcpy(m->name, name, len);
    h->n_alive++;
    return (int)h->n_members++;
}

uam_status uam_link_hub_add_port(uam_link_hub *h, unsigned member_id, unsigned port,
                                 const char *bus, uint64_t latency)
{
    if (member_id >= h->n_members || !h->members[member_id].alive)
        return UAM_ERR_INVALID;
    if (h->cfg.sync != UAM_LINK_FREE && !latency && !h->members[member_id].owned)
        return UAM_ERR_REJECTED;     /* nothing could ever be granted */
    int b = get_bus(h, bus);
    if (b < 0)
        return UAM_ERR_INVALID;
    uam_link_hub_routes_drop(h);
    unsigned on = 0;
    for (unsigned i = 0; i < h->n_ports; i++) {
        if (h->ports[i].member == member_id && h->ports[i].port == port)
            return UAM_ERR_INVALID;
        if (h->ports[i].bus == (unsigned)b)
            on++;
    }
    if (h->buses[b].medium == UAM_LINK_POINT_TO_POINT && on >= 2)
        return UAM_ERR_REJECTED;
    hport *np = realloc(h->ports, (h->n_ports + 1) * sizeof(*np));
    if (!np)
        return UAM_ERR_NOMEM;
    h->ports = np;
    np[h->n_ports++] = (hport){ .member = member_id, .port = port, .bus = (unsigned)b,
                                .latency = latency };
    if (latency < h->members[member_id].latency)
        h->members[member_id].latency = latency;
    return UAM_OK;
}

void uam_link_hub_leave(uam_link_hub *h, unsigned member_id)
{
    if (member_id >= h->n_members || !h->members[member_id].alive)
        return;
    uam_link_hub_routes_drop(h);
    h->members[member_id].alive = false;
    h->n_alive--;
    if (h->members[member_id].owned)
        h->n_owned--;
    unsigned kept = 0;
    for (unsigned i = 0; i < h->n_ports; i++)
        if (h->ports[i].member != member_id)
            h->ports[kept++] = h->ports[i];
    h->n_ports = kept;
    kept = 0;
    for (unsigned i = 0; i < h->n_held; i++) {
        if (h->held[i].member == member_id)
            free((uint8_t *)(uintptr_t)h->held[i].m.data);
        else
            h->held[kept++] = h->held[i];
    }
    h->n_held = kept;
    settle(h);                   /* the others no longer wait for it */
}

static bool hold(uam_link_hub *h, unsigned bus, unsigned mem, unsigned port, const uam_link_msg *m)
{
    if (h->n_held == h->cap_held) {
        unsigned cap = h->cap_held ? h->cap_held * 2 : 16;
        held *nh = realloc(h->held, cap * sizeof(*nh));
        if (!nh)
            return false;
        h->held = nh;
        h->cap_held = cap;
    }
    uint8_t *d = malloc(m->len ? m->len : 1);
    if (!d)
        return false;
    if (m->len)
        memcpy(d, m->data, m->len);
    held *c = &h->held[h->n_held++];
    c->m = *m;
    c->m.data = d;
    c->bus = bus;
    c->member = mem;
    c->port = port;
    /* Whoever is on the bus may act when it is settled. */
    for (unsigned k = 0; k < h->n_members; k++)
        if (h->members[k].alive && on_bus(h, k, bus)) {
            if (m->time < h->members[k].quiet)
                h->members[k].quiet = m->time;
            h->members[k].told_quiet = false;
        }
    return true;
}

/* Sources are numbered by member name (then by order of joining), so that ties come out
 * the same whatever order the members connected in. */
static uint32_t source_of(const uam_link_hub *h, unsigned member_id, unsigned port)
{
    unsigned rank = 0;
    for (unsigned i = 0; i < h->n_members; i++) {
        int c = strcmp(h->members[i].name, h->members[member_id].name);
        if (c < 0 || (c == 0 && i < member_id))
            rank++;
    }
    return rank * 256u + port + 1;
}

bool uam_link_hub_msg(uam_link_hub *h, unsigned member_id, unsigned port, const uam_link_msg *in)
{
    const hport *from = NULL;
    for (unsigned i = 0; i < h->n_ports && !from; i++)
        if (h->ports[i].member == member_id && h->ports[i].port == port)
            from = &h->ports[i];
    if (!from || in->len > UAM_LINK_MAX_MSG)
        return false;
    uam_link_msg m = *in;
    m.src = source_of(h, member_id, port);
    unsigned bus = from->bus;
    const hbus *b = &h->buses[bus];
    bool ok = true;
    if (b->medium == UAM_LINK_CUSTOM) {
        b->fn(b->fn_ctx, h, b->name, member_id, port, &m);
        settle(h);
    } else if (b->medium == UAM_LINK_ARBITRATED && h->cfg.sync != UAM_LINK_FREE) {
        if (b->slot > 1 && m.time % b->slot)
            m.time = sat_add(m.time, b->slot - m.time % b->slot);
        ok = hold(h, bus, member_id, port, &m);
        settle(h);
    } else {
        /* with no time kept, whatever arrives on an arbitrated bus has it */
        broadcast(h, bus, member_id, port, &m);
    }
    return ok;
}

void uam_link_hub_report(uam_link_hub *h, unsigned member_id, uint64_t reached, uint64_t quiet,
                         uint64_t received)
{
    if (member_id >= h->n_members || !h->members[member_id].alive)
        return;
    member *m = &h->members[member_id];
    if (reached > m->reached)
        m->reached = reached;
    m->quiet = quiet < m->reached ? m->reached : quiet;
    unsigned kept = 0;
    for (unsigned i = 0; i < m->n_unseen; i++) {
        if (m->unseen[i].index <= received)
            continue;
        if (m->unseen[i].time < m->quiet)
            m->quiet = m->unseen[i].time;
        m->unseen[kept++] = m->unseen[i];
    }
    m->n_unseen = kept;
    if (m->quiet != UAM_LINK_NEVER)
        for (unsigned i = 0; i < h->n_members; i++)
            h->members[i].told_quiet = false;
    settle(h);
}

void uam_link_hub_start(uam_link_hub *h)
{
    h->cfg.start_members = 0;
    settle(h);
}

/* ---- a node in this process as a member --------------------------------------- */

typedef struct local {
    uam_link_hub  *hub;
    uam_link_node *node;
    unsigned       id;
} local;

static void local_msg(void *ctx, unsigned port, const uam_link_msg *m)
{
    uam_link_node_input(((local *)ctx)->node, port, m);
}

static void local_grant(void *ctx, uint64_t time)
{
    uam_link_node_grant(((local *)ctx)->node, time);
}

static void local_quiescent(void *ctx)
{
    uam_link_node_quiescent(((local *)ctx)->node);
}

static const uam_link_member_ops local_member = { .msg = local_msg, .grant = local_grant,
                                                  .quiescent = local_quiescent };

/* A send of a node of this process: through the routing table where it routes the port's
 * bus (each receiver in the hub's order of ports, as broadcast's), else uam_link_hub_msg.
 * The table's way writes nothing of the hub: what send_to keeps per receiver (`quiet`,
 * `told_quiet`, `n_sent`, `unseen`) is for the hub's own time keeping, which a hub whose
 * members are all nodes of this process does not do (settle), and the table is made only
 * for such a hub. */
static bool local_send(void *ctx, unsigned port, const uam_link_msg *m)
{
    local *l = ctx;
    const uam_link_hub *h = l->hub;
    const hroute *r = h->rt && l->id < h->n_members && port < h->rt_base[l->id + 1] - h->rt_base[l->id]
                      ? &h->rt[h->rt_base[l->id] + port] : NULL;
    if (!r || !r->fast)
        return uam_link_hub_msg(l->hub, l->id, port, m);
    if (m->len > UAM_LINK_MAX_MSG)
        return false;
    uam_link_msg c = *m;
    c.src = r->src;
    for (unsigned k = 0; k < r->n; k++) {
        const hdest *d = &h->rt_dest[r->first + k];
        if (d->put)
            d->put(d->put_ctx, d->node, d->port, &c);
        else
            uam_link_node_input(d->node, d->port, &c);
    }
    return true;
}

static void local_close(void *ctx)
{
    local *l = ctx;
    uam_link_hub_leave(l->hub, l->id);
    free(l);
}

/* No poll and no report: the owner drives the nodes and keeps their time
 * (uam_world_run), nothing waits. */
static const uam_link_transport local_transport = { .type = "hub", .send = local_send,
                                                    .close = local_close };

uam_status uam_link_hub_attach(uam_link_hub *h, uam_link_node *n)
{
    local *l = calloc(1, sizeof(*l));
    if (!l)
        return UAM_ERR_NOMEM;
    l->hub = h;
    l->node = n;
    uam_link_node_set_sync(n, h->cfg.sync, h->cfg.unit_hz);
    int id = uam_link_hub_join(h, uam_link_node_name(n), &local_member, l, uam_link_node_time(n));
    if (id < 0) {
        free(l);
        return UAM_ERR_NOMEM;
    }
    l->id = (unsigned)id;
    h->members[id].owned = true;
    h->n_owned++;
    for (unsigned i = 0; i < uam_link_node_ports(n); i++) {
        const uam_link_port *p = uam_link_node_port(n, i);
        uam_status st = uam_link_hub_add_port(h, l->id, i, uam_link_port_bus(p),
                                              uam_link_port_latency_units(p));
        if (st != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "link", "%s: port %s cannot join bus %s%s",
                    uam_link_node_name(n), uam_link_port_name(p), uam_link_port_bus(p),
                    st == UAM_ERR_REJECTED ? (uam_link_port_latency(p)
                        ? " (a point-to-point bus has two ends)"
                        : " (a latency of 0 cannot keep time)") : "");
            uam_link_hub_leave(h, l->id);
            free(l);
            return st;
        }
    }
    uam_link_node_set_transport(n, &local_transport, l);
    return UAM_OK;
}

/* ---- members whose time their owner keeps --------------------------------------- */

int uam_link_hub_member_of(const uam_link_hub *h, const uam_link_node *n)
{
    for (unsigned i = 0; h && i < h->n_members; i++)
        if (h->members[i].alive && h->members[i].owned
            && ((const local *)h->members[i].ctx)->node == n)
            return (int)i;
    return -1;
}

bool uam_link_hub_holds(const uam_link_hub *h)
{
    return h && h->n_held;
}

uint64_t uam_link_hub_held_limit(const uam_link_hub *h, unsigned member_id)
{
    uint64_t g = UAM_LINK_NEVER;
    for (unsigned k = 0; k < h->n_held; k++)
        if (h->held[k].m.time < g && on_bus(h, member_id, h->held[k].bus))
            g = h->held[k].m.time;
    return g;
}

void uam_link_hub_release(uam_link_hub *h, const uint64_t *act)
{
    if (!h->n_held)
        return;
    for (unsigned i = 0; i < h->n_members; i++)
        h->members[i].act = h->members[i].alive ? act[i] : UAM_LINK_NEVER;
    release_held(h);
}

/* ---- what it holds, for a world's snapshot (link_route.h) ---------------------------- */

unsigned uam_link_hub_held_count(const uam_link_hub *h) { return h ? h->n_held : 0; }

bool uam_link_hub_held_get(const uam_link_hub *h, unsigned i, const char **bus,
                           const char **who, unsigned *port, uam_link_msg *m)
{
    if (!h || i >= h->n_held)
        return false;
    const held *c = &h->held[i];
    *bus = h->buses[c->bus].name;
    *who = h->members[c->member].name;
    *port = c->port;
    *m = c->m;
    return true;
}

void uam_link_hub_held_drop(uam_link_hub *h)
{
    for (unsigned i = 0; h && i < h->n_held; i++)
        free((uint8_t *)(uintptr_t)h->held[i].m.data);
    if (h)
        h->n_held = 0;
}

uam_status uam_link_hub_held_put(uam_link_hub *h, const char *bus, const char *who,
                                 unsigned port, const uam_link_msg *m)
{
    const int b = h ? find_bus(h, bus) : -1;
    if (b < 0 || (m && m->len > UAM_LINK_MAX_MSG))
        return UAM_ERR_INVALID;
    for (unsigned i = 0; i < h->n_members; i++) {
        if (!h->members[i].alive || strcmp(h->members[i].name, who))
            continue;
        for (unsigned k = 0; k < h->n_ports; k++)
            if (h->ports[k].member == i && h->ports[k].port == port
                && h->ports[k].bus == (unsigned)b)
                return !m || hold(h, (unsigned)b, i, port, m) ? UAM_OK : UAM_ERR_NOMEM;
        return UAM_ERR_INVALID;
    }
    return UAM_ERR_INVALID;
}

/* ---- the routing table (link_route.h) ------------------------------------------------ */

bool uam_link_hub_routes_seal(uam_link_hub *h)
{
    uam_link_hub_routes_drop(h);
    if (!h->n_alive)
        return false;
    for (unsigned i = 0; i < h->n_members; i++)
        if (h->members[i].alive && !h->members[i].owned)
            return false;   /* a member of another process: the hub keeps its time */
    /* each member's ports: [rt_base[m], rt_base[m + 1]) */
    h->rt_base = calloc(h->n_members + 1, sizeof(*h->rt_base));
    if (!h->rt_base)
        return false;
    for (unsigned i = 0; i < h->n_ports; i++) {
        const hport *p = &h->ports[i];
        if (p->port + 1 > h->rt_base[p->member + 1])
            h->rt_base[p->member + 1] = p->port + 1;
    }
    for (unsigned m = 0; m < h->n_members; m++)
        h->rt_base[m + 1] += h->rt_base[m];
    h->n_rt = h->rt_base[h->n_members];
    unsigned n_dest = 0;
    for (unsigned i = 0; i < h->n_ports; i++)
        for (unsigned k = 0; k < h->n_ports; k++)
            n_dest += k != i && h->ports[k].bus == h->ports[i].bus;
    h->rt = calloc(h->n_rt ? h->n_rt : 1, sizeof(*h->rt));
    h->rt_dest = calloc(n_dest ? n_dest : 1, sizeof(*h->rt_dest));
    if (!h->rt || !h->rt_dest) {
        uam_link_hub_routes_drop(h);
        return false;
    }
    for (unsigned i = 0; i < h->n_ports; i++) {
        const hport *p = &h->ports[i];
        hroute *r = &h->rt[h->rt_base[p->member] + p->port];
        const uam_link_medium med = h->buses[p->bus].medium;
        r->fast = med == UAM_LINK_BROADCAST || med == UAM_LINK_POINT_TO_POINT;
        r->src = source_of(h, p->member, p->port);
        r->first = h->n_rt_dest;
        for (unsigned k = 0; r->fast && k < h->n_ports; k++) {
            const hport *q = &h->ports[k];
            if (k == i || q->bus != p->bus)
                continue;
            h->rt_dest[h->n_rt_dest++] = (hdest){
                .node = ((const local *)h->members[q->member].ctx)->node, .port = q->port,
                .member = q->member };
        }
        r->n = h->n_rt_dest - r->first;
    }
    return true;
}

uam_link_medium uam_link_hub_bus_medium(const uam_link_hub *h, const char *bus)
{
    const int b = h ? find_bus(h, bus) : -1;
    return b >= 0 ? h->buses[b].medium : UAM_LINK_BROADCAST;
}

bool uam_link_hub_routed(const uam_link_hub *h)
{
    return h && h->rt;
}

bool uam_link_hub_routes_to(const uam_link_hub *h, unsigned from, unsigned to)
{
    if (!h->rt || from >= h->n_members)
        return false;
    for (unsigned k = h->rt_base[from]; k < h->rt_base[from + 1]; k++)
        for (unsigned d = 0; d < h->rt[k].n; d++)
            if (h->rt_dest[h->rt[k].first + d].member == to)
                return true;
    return false;
}

void uam_link_hub_route_via(uam_link_hub *h, unsigned from, unsigned to, uam_link_put_fn put,
                            void *ctx)
{
    if (!h->rt || from >= h->n_members)
        return;
    for (unsigned k = h->rt_base[from]; k < h->rt_base[from + 1]; k++)
        for (unsigned d = 0; d < h->rt[k].n; d++) {
            hdest *e = &h->rt_dest[h->rt[k].first + d];
            if (e->member == to) {
                e->put = put;
                e->put_ctx = ctx;
            }
        }
}

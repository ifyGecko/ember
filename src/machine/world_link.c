/*
 * world_link.c - Links between the machines of a world (world.h): each machine's node,
 * bound to its machine, the world's hub, and running the machines in turn.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

/* ---- a node bound to its machine ----------------------------------------------------- */

static void node_save(void *ctx, uam_state_writer *w)
{
    uam_link_node_save(ctx, w);
}

static void node_restore(void *ctx, uam_state_reader *r)
{
    uam_link_node_restore(ctx, r);
}

uam_status uam_link_input_deliver(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    uam_link_port *p = ctx;
    size_t off = 0;
    /* Records: u16 length (little-endian), then that many bytes; a record that
     * runs past the end takes what is left. Bytes too few to be a header - the
     * whole of a short input, or one left behind the last record - are a
     * message themselves, so every byte of an input reaches the device. */
    while (off + 2 <= len) {
        size_t n = data[off] | (size_t)data[off + 1] << 8;
        off += 2;
        if (n > len - off)
            n = len - off;
        uam_link_msg msg = { .len = (uint32_t)n, .data = data + off };
        uam_status st = uam_link_port_inject(p, &msg, 0);
        if (st != UAM_OK)
            return st;
        off += n;
    }
    if (off < len || !len) {
        uam_link_msg rest = { .len = (uint32_t)(len - off), .data = data + off };
        return uam_link_port_inject(p, &rest, 0);
    }
    return UAM_OK;
}

uam_status uam_link_node_bind(uam_link_node *n, uam_machine *m, uint64_t tick_hz)
{
    if (!n || !m)
        return UAM_ERR_INVALID;
    /* "link-NAME"; a machine on several hubs has several nodes of one name, told
     * apart by the order they were bound in ("link-NAME#2", ...). */
    char name[UAM_LINK_NAME_MAX + 16];
    uam_status st = UAM_ERR_INVALID;
    for (unsigned k = 1; k <= 64 && st != UAM_OK; k++) {
        if (k == 1)
            snprintf(name, sizeof(name), "link-%s", uam_link_node_name(n));
        else
            snprintf(name, sizeof(name), "link-%s#%u", uam_link_node_name(n), k);
        st = uam_machine_add_state(m, name, node_save, node_restore, n);
        if (st == UAM_ERR_NOMEM)
            return st;
    }
    if (st != UAM_OK)
        return st;
    st = uam_link_node_set_clock(n, uam_machine_clock(m), tick_hz ? tick_hz : 100000000u);
    for (unsigned i = 0; st == UAM_OK && i < uam_link_node_ports(n); i++) {
        uam_link_port *p = uam_link_node_port(n, i);
        if (uam_machine_find_input(m, uam_link_port_name(p)))
            uam_log(UAM_LOG_WARN, "link", "port %s: the machine already has an input of that "
                    "name, so the port is not one", uam_link_port_name(p));
        else
            st = uam_machine_add_input(m, uam_link_port_name(p), uam_link_input_deliver, p);
    }
    return st;
}

/* ---- a machine's ports, the world's hub ---------------------------------------------- */

uam_link_port *uam_machine_add_link_port(uam_machine *m, const char *name, const char *bus,
                                         uint64_t latency)
{
    const char *mname = uam_machine_name(m);
    if (m->world->links_bound) {
        uam_log(UAM_LOG_ERROR, "link", "%s: link port %s: the links are bound already", mname,
                name ? name : "");
        return NULL;
    }
    if (!m->link_node) {
        if (strlen(mname) >= UAM_LINK_NAME_MAX) {
            uam_log(UAM_LOG_ERROR, "link", "%s: link port %s: a node's name (the machine's) "
                    "has at most %u characters", mname, name ? name : "", UAM_LINK_NAME_MAX - 1);
            return NULL;
        }
        if (!(m->link_node = uam_link_node_create(mname))) {
            uam_log(UAM_LOG_ERROR, "link", "%s: link port %s: out of memory", mname,
                    name ? name : "");
            return NULL;
        }
    }
    uam_link_port *p = uam_link_node_add_port(m->link_node, name, bus, latency);
    if (!p)
        uam_log(UAM_LOG_ERROR, "link", "%s: link port \"%s\": %s", mname, name ? name : "",
                name && uam_link_node_find_port(m->link_node, name) ? "the machine has one of "
                "that name" : "not a port's name (1 to 31 characters), or out of memory");
    return p;
}

void uam_machine_set_link_tick_hz(uam_machine *m, uint64_t tick_hz) { m->link_tick_hz = tick_hz; }

uam_link_node *uam_machine_link_node(const uam_machine *m) { return m->link_node; }

uam_link_hub *uam_world_link_hub(uam_world *w)
{
    if (!w->hub)
        w->hub = uam_link_hub_create(NULL);
    return w->hub;
}

uam_status uam_world_bind_links(uam_world *w)
{
    if (w->links_bound) {
        uam_log(UAM_LOG_ERROR, "link", "binding a world's links: they are bound already");
        return UAM_ERR_INVALID;
    }
    bool any = false;
    for (unsigned i = 0; i < w->n; i++)
        any |= w->machines[i]->link_node != NULL;
    if (!any)
        return UAM_OK;
    if (!uam_world_link_hub(w))
        return UAM_ERR_NOMEM;
    w->links_bound = true;
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        if (!m->link_node)
            continue;
        uam_status st = uam_link_node_bind(m->link_node, m, m->link_tick_hz);
        if (st == UAM_OK)
            st = uam_link_hub_attach(w->hub, m->link_node);
        if (st != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "link", "%s: binding its link node: %s", uam_machine_name(m),
                    uam_status_str(st));
            return st;
        }
    }
    return UAM_OK;
}

void uam_world_unlink(uam_world *w)
{
    for (unsigned i = 0; i < w->n; i++)
        if (w->machines[i]->link_node)
            uam_link_node_set_transport(w->machines[i]->link_node, NULL, NULL);
    if (w->hub)
        uam_link_hub_reset(w->hub);
}

uam_status uam_world_relink(uam_world *w)
{
    if (!w->links_bound)
        return UAM_ERR_INVALID;
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        m->turn_done = m->turn_parked = false;     /* the turns start afresh */
        m->turn_reason = UAM_STOP_NONE;
        if (!m->link_node || uam_link_node_connected(m->link_node))
            continue;
        uam_status st = uam_link_hub_attach(w->hub, m->link_node);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}

/* ---- running the machines in turn ---------------------------------------------------- */

void uam_world_set_slice(uam_world *w, uint64_t insns) { w->slice = insns; }

uam_stop_reason uam_world_reason(const uam_world *w, unsigned i)
{
    return i < w->n && w->machines[i]->turn_done ? w->machines[i]->turn_reason : UAM_STOP_NONE;
}

bool uam_world_run(uam_world *w, uint64_t until_time)
{
    for (unsigned i = 0; i < w->n; i++) {
        if (!w->links_bound || !w->machines[i]->link_node) {
            uam_log(UAM_LOG_ERROR, "link", "running a world: machine %s %s",
                    uam_machine_name(w->machines[i]), w->links_bound
                    ? "has no link port (a machine alone runs with uam_machine_run)"
                    : "is not bound to its link node yet (uam_world_bind_links)");
            return true;
        }
    }
    const uint64_t slice = w->slice ? w->slice : 4096;
    const bool timed = uam_link_hub_get_config(w->hub)->sync != UAM_LINK_FREE;
    uam_link_hub_start(w->hub);
    for (;;) {
        /* Tell the hub where everyone stands; a parked machine does nothing
         * until a message (which arms its delivery timer) wakes it. */
        int pick = -1;
        uint64_t pick_time = UINT64_MAX;
        bool any = false;
        for (unsigned i = 0; i < w->n; i++) {
            uam_machine *m = w->machines[i];
            if (!m->turn_done && m->turn_parked
                && (uam_clock_next(uam_machine_clock(m)) != UINT64_MAX
                    || uam_link_node_received(m->link_node) != m->turn_seen))
                m->turn_parked = false;
            uint64_t t = uam_link_node_time(m->link_node);
            if (timed)   /* a machine that has stopped holds nobody back */
                uam_link_node_report(m->link_node, t,
                                     m->turn_done || m->turn_parked ? UAM_LINK_NEVER : t);
        }
        for (unsigned i = 0; i < w->n; i++) {
            uam_machine *m = w->machines[i];
            if (m->turn_done || m->turn_parked)
                continue;
            any = true;
            uint64_t now = uam_clock_now(uam_machine_clock(m));
            uint64_t t = uam_link_node_time(m->link_node);
            if (until_time != UAM_LINK_NEVER && t >= until_time)
                continue;
            if (uam_link_node_grant_tick(m->link_node) <= now)
                continue;
            if (t < pick_time) {
                pick_time = t;
                pick = (int)i;
            }
        }
        if (pick < 0)
            return !any;         /* true: every machine stopped or waits for ever */
        uam_machine *m = w->machines[pick];
        uint64_t saved = uam_machine_max_time(m), limit = uam_link_node_grant_tick(m->link_node);
        uint64_t until_tick = until_time == UAM_LINK_NEVER
                            ? UINT64_MAX : uam_link_node_to_ticks(m->link_node, until_time);
        if (until_tick < limit)
            limit = until_tick;
        if (saved && saved < limit)
            limit = saved;
        uam_machine_set_max_time(m, limit == UINT64_MAX ? 0 : limit);
        uam_stop_reason r = uam_machine_run(m, timed ? 0 : slice);   /* 0: no instruction budget */
        uam_machine_set_max_time(m, saved);
        switch (r) {
        case UAM_STOP_INSN_LIMIT:
            break;
        case UAM_STOP_TIME_LIMIT:
            if (saved && uam_clock_now(uam_machine_clock(m)) >= saved) {
                m->turn_done = true;
                m->turn_reason = r;
            }
            break;
        case UAM_STOP_DEADLOCK:
            m->turn_parked = true;   /* only a message can wake it */
            m->turn_seen = uam_link_node_received(m->link_node);
            break;
        default:
            m->turn_done = true;
            m->turn_reason = r;
            break;
        }
    }
}

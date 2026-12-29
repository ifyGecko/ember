/*
 * world_link.c - Links between the machines of a world (world.h): each machine's node,
 * bound to its machine, and the world's hub, which routes their messages. The runner runs
 * the machines in turn and keeps their time (turn_runner.c).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/link_route.h"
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
    unsigned rank = 0;
    while (uam_machine_bound_node(m, rank) != n)
        rank++;
    uam_link_node_set_rank(n, rank);
    uam_clock *c = uam_machine_clock(m);
    st = uam_link_node_set_clock(n, c, tick_hz ? tick_hz : uam_clock_hz(c));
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

uam_link_node *uam_machine_bound_node(const uam_machine *m, unsigned i)
{
    for (uint32_t k = 0; k < m->n_state_parts; k++)
        if (m->state_parts[k].save == node_save && !i--)
            return m->state_parts[k].ctx;
    return NULL;
}

const char *uam_machine_bound_name(const uam_machine *m, const uam_link_node *n)
{
    for (uint32_t k = 0; k < m->n_state_parts; k++)
        if (m->state_parts[k].save == node_save && m->state_parts[k].ctx == n)
            return m->state_parts[k].name + 5;   /* after "link-" */
    return NULL;
}

/* ---- a machine's ports, the world's hub ---------------------------------------------- */

uam_link_port *uam_machine_add_link_port(uam_machine *m, const char *name, const char *bus,
                                         uint64_t latency)
{
    const char *mname = uam_machine_name(m);
    if (uam_world_closed(m->world)) {
        uam_log(UAM_LOG_ERROR, "link", "%s: link port %s: the world is sealed", mname,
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

uam_link_node *uam_machine_link_node(const uam_machine *m) { return m->link_node; }

uam_link_hub *uam_world_link_hub(uam_world *w)
{
    if (!w->hub)   /* the machines of one process keep exact time (world.h) */
        w->hub = uam_link_hub_create(&(uam_link_hub_config){ .sync = UAM_LINK_EXACT });
    return w->hub;
}

uam_status uam_world_bind_nodes(uam_world *w)
{
    bool any = false;
    for (unsigned i = 0; i < w->n; i++)
        any |= w->machines[i]->link_node != NULL;
    if (!any)
        return UAM_OK;
    if (!uam_world_link_hub(w))
        return UAM_ERR_NOMEM;
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        if (!m->link_node)
            continue;
        uam_status st = uam_link_node_bind(m->link_node, m, 0);   /* at its clock's rate */
        if (st == UAM_OK)
            st = uam_link_hub_attach(w->hub, m->link_node);
        if (st != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "link", "%s: binding its link node: %s", uam_machine_name(m),
                    uam_status_str(st));
            return st;
        }
    }
    /* The members stand: sends read the routing table from now on (none made: the hub's
     * own way, as slow and as right) */
    (void)uam_link_hub_routes_seal(w->hub);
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
    if (w->phase != UAM_SEAL_FIXED)
        return UAM_ERR_INVALID;
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        if (!m->link_node || uam_link_node_connected(m->link_node))
            continue;
        uam_status st = uam_link_hub_attach(w->hub, m->link_node);
        if (st != UAM_OK)
            return st;
    }
    if (w->hub && !uam_link_hub_routed(w->hub)) {
        (void)uam_link_hub_routes_seal(w->hub);
        uam_status st = uam_world_crossings_seal(w);   /* the queues taken up again */
        if (st != UAM_OK)
            return st;
    }
    uam_world_turns_members(w);   /* the turns stand where the snapshots left them */
    return UAM_OK;
}

/*
 * port.c - A brick's port ends, the port types ember ships, and what a port join does
 * when sealing carries it out (uam/port.h). Recording a join and the refusals of sealing
 * are seal.c's, with the other joins.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

const uam_port_type uam_port_irq_ack = { .name = "irq-ack" };
const uam_port_type uam_port_notify  = { .name = "notify", .flags = UAM_PORT_MANY };
const uam_port_type uam_port_value   = { .name = "value", .flags = UAM_PORT_MANY };

/* ---- port ends ------------------------------------------------------------------------ */

void uam_brick_ports_free(uam_brick *b)
{
    uam_port_set *s = b ? b->ports : NULL;
    if (!s)
        return;
    for (unsigned i = 0; i < s->n; i++) {
        free(s->v[i]->name);
        free(s->v[i]);
    }
    free(s->v);
    free(s);
    b->ports = NULL;
}

static uam_port *find_port(const uam_brick *b, const char *name)
{
    const uam_port_set *s = b->ports;
    for (unsigned i = 0; s && i < s->n; i++)
        if (!strcmp(s->v[i]->name, name))
            return s->v[i];
    return NULL;
}

/* Add an end to b, unless it is refused (logged). */
static uam_port *declare(uam_brick *b, const char *name, const uam_port_type *type, bool offer)
{
    if (!b || !b->machine)
        return NULL;
    char path[200];
    const char *what = offer ? "offering" : "needing";
    if (b->machine->world->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "machine", "declaring port \"%s\" of %s: the world is sealed",
                name ? name : "", uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "machine", "declaring port \"%s\" of %s: a port's name is "
                "[a-z0-9_.-]+", name ? name : "", uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    if (!type || !type->name) {
        uam_log(UAM_LOG_ERROR, "machine", "declaring port \"%s\" of %s: no type", name,
                uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    if (find_port(b, name)) {
        uam_log(UAM_LOG_ERROR, "machine", "declaring port \"%s\" of %s: it has a port of that "
                "name", name, uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    uam_port_set *s = b->ports;
    if (!s && !(s = b->ports = calloc(1, sizeof(*s))))
        goto nomem;
    if (s->n == s->cap) {
        unsigned c = s->cap ? 2 * s->cap : 4;
        uam_port **v = realloc(s->v, sizeof(*v) * c);
        if (!v)
            goto nomem;
        s->v = v;
        s->cap = c;
    }
    uam_port *p = calloc(1, sizeof(*p));
    char *nm = strdup(name);
    if (!p || !nm) {
        free(p);
        free(nm);
        goto nomem;
    }
    *p = (uam_port){ .brick = b, .name = nm, .type = type, .offer = offer };
    s->v[s->n++] = p;
    return p;
nomem:
    uam_log(UAM_LOG_ERROR, "machine", "declaring %s port \"%s\" of %s: out of memory", what,
            name, uam_brick_path(b, path, sizeof(path)));
    return NULL;
}

void uam_port_offer(uam_brick *b, const char *name, const uam_port_type *type,
                    const void *ops, void *ctx)
{
    uam_port *p = declare(b, name, type, true);
    if (p) {
        p->ops = ops;
        p->ctx = ctx;
    }
}

void uam_port_need(uam_brick *b, const char *name, const uam_port_type *type,
                   uam_port_ref *ref, unsigned flags)
{
    if (ref)
        *ref = (uam_port_ref){ 0 };
    uam_port *p = declare(b, name, type, false);
    if (p) {
        p->ref = ref;
        p->flags = flags & UAM_PORT_REQUIRED;
    }
}

void uam_port_watch_(uam_brick *b, const char *name, void (*fn)(void *ctx, unsigned k),
                     void *ctx, unsigned k)
{
    uam_port *p = find_port(b, name);
    if (p) {   /* (none: declaring it was refused, logged) */
        p->moved = fn;
        p->moved_ctx = ctx;
        p->moved_k = k;
    }
}

uam_port *uam_port_of(uam_brick *b, const char *name)
{
    char path[200];
    uam_port *p = b && name ? find_port(b, name) : NULL;
    if (!p)
        uam_log(UAM_LOG_ERROR, "machine", "%s has no port \"%s\"",
                b ? uam_brick_path(b, path, sizeof(path)) : "no brick", name ? name : "");
    return p;
}

/* ---- listing ------------------------------------------------------------------------------ */

unsigned uam_brick_nports(const uam_brick *b) { return b && b->ports ? b->ports->n : 0; }

uam_port *uam_brick_port_at(const uam_brick *b, unsigned i)
{
    return i < uam_brick_nports(b) ? b->ports->v[i] : NULL;
}

const char          *uam_port_name(const uam_port *p)     { return p->name; }
uam_brick           *uam_port_brick(const uam_port *p)    { return p->brick; }
const uam_port_type *uam_port_type_of(const uam_port *p)  { return p->type; }
bool                 uam_port_is_offer(const uam_port *p) { return p->offer; }
bool                 uam_port_required(const uam_port *p) { return p->flags & UAM_PORT_REQUIRED; }

const char *uam_port_path(const uam_port *p, char *buf, size_t n)
{
    snprintf(buf, n, "%s:%s", p->brick->name ? p->brick->name : "", p->name);
    return buf;
}

const char *uam_port_world_path(const uam_port *p, char *buf, size_t n)
{
    char path[160];
    snprintf(buf, n, "%s:%s", uam_brick_path(p->brick, path, sizeof(path)), p->name);
    return buf;
}

/* The i-th join with end p, in the order recorded across p's world (machines in order):
 * the other end. With count, the number of them into *count instead. */
static uam_port *peer(const uam_port *p, unsigned i, unsigned *count)
{
    const uam_machine *home = p->brick->machine;
    unsigned c = 0;
    for (unsigned w = 0; home && w < home->world->n; w++) {
        const uam_machine *m = home->world->machines[w];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            const uam_join *j = &m->joins[k];
            if (j->kind != UAM_JOIN_PORT || (j->need != p && j->offer != p))
                continue;
            if (c++ == i && !count)
                return j->need == p ? j->offer : j->need;
        }
    }
    if (count)
        *count = c;
    return NULL;
}

unsigned uam_port_npeers(const uam_port *p)
{
    unsigned c = 0;
    peer(p, 0, &c);
    return c;
}

uam_port *uam_port_peer(const uam_port *p, unsigned i) { return peer(p, i, NULL); }

/* ---- carrying a join out ---------------------------------------------------------------- */

uam_status uam_port_carry_out(uam_join *j)
{
    const uam_port *need = j->need, *offer = j->offer;
    char a[200], b[200];
    const char *why = need->offer || !offer->offer ? "a port joins a needing end to an offering end"
                    : need->type != offer->type ? "the ends are of unlike types"
                    : need->brick->machine != offer->brick->machine ? "the ends are of two machines"
                    : NULL;
    if (why) {
        uam_log(UAM_LOG_ERROR, "machine", "joining %s to %s: %s",
                uam_port_world_path(need, a, sizeof(a)), uam_port_world_path(offer, b, sizeof(b)),
                why);
        return UAM_ERR_INVALID;
    }
    if (need->ref)
        *need->ref = (uam_port_ref){ .ops = offer->ops, .ctx = offer->ctx };
    return UAM_OK;
}

/* ---- removal ---------------------------------------------------------------------------- */

void uam_machine_ports_drop(uam_machine *m, uam_brick *b)
{
    /* A join is recorded in its needing end's machine: an end of b may be in a join of
     * another machine of the world (one sealing refuses). */
    for (unsigned w = 0; w < m->world->n; w++) {
        uam_machine *x = m->world->machines[w];
        uint32_t k = 0;
        for (uint32_t i = 0; i < x->n_joins; i++) {
            const uam_join *j = &x->joins[i];
            if (j->kind != UAM_JOIN_PORT || (j->need->brick != b && j->offer->brick != b)) {
                x->joins[k++] = x->joins[i];
                continue;
            }
            /* A reference into b's offer reads NULL: its brick calls nothing. */
            if (j->offer->brick == b && j->need->brick != b && j->need->ref)
                *j->need->ref = (uam_port_ref){ 0 };
        }
        x->n_joins = k;
    }
}

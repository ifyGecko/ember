/*
 * world.c - The world and its machines (uam/world.h): a machine is allocated by its
 * world, named in it, and freed with it. Links between them: world_link.c.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

uam_world *uam_world_new_abi(const uam_abi_layout *abi)
{
    uam_abi_require(abi, "uam_world_new");
    return calloc(1, sizeof(uam_world));
}

void uam_world_free(uam_world *w)
{
    if (!w)
        return;
    uam_world_host_gone(w);   /* a host loop still attached lets go while the machines are whole */
    uam_world_sealed_gone(w);
    uam_world_records_free(w);   /* a recorder's closing record, while the machines are whole */
    /* The nodes leave the hub while every machine is whole (what the hub hands the ones
     * still there on a leave reaches a live device). Then the machines, the last created
     * first: their devices may still let go of a port, and their clocks disarm the nodes'
     * timers. Then the world's backends, which the devices have let go of, the last opened
     * first; then the nodes (a link-backed backend lets go of its port), the hub, and what is
     * left of the machines. */
    for (unsigned i = w->n; i-- > 0;)
        if (w->machines[i]->link_node)
            uam_link_node_set_transport(w->machines[i]->link_node, NULL, NULL);
    uam_world_cross_cut(w);   /* no machine going reaches into another through a cross wire */
    for (unsigned i = w->n; i-- > 0;)
        uam_machine_destroy(w->machines[i]);
    uam_world_backends_free(w);
    for (unsigned i = w->n; i-- > 0;)
        uam_link_node_destroy(w->machines[i]->link_node);
    uam_link_hub_destroy(w->hub);
    for (unsigned i = w->n; i-- > 0;) {
        free(w->machines[i]->name);
        free(w->machines[i]);
    }
    free(w->machines);
    uam_world_runner_free(w);
    free(w->xgroup);
    free(w->needs);
    free(w);
}

uam_machine *uam_machine_new_abi(uam_world *w, const char *name, const uam_abi_layout *abi)
{
    uam_abi_require(abi, "uam_machine_new");
    if (!w)
        return NULL;
    if (w->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "world", "creating machine \"%s\": %s (a machine added now "
                "would have no place among the edges of the world's time)", name ? name : "",
                w->phase == UAM_SEAL_REFUSED ? "the world's sealing failed" : "the world is sealed");
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "world", "creating machine \"%s\": a name is [a-z0-9_.-]+",
                name ? name : "");
        return NULL;
    }
    for (unsigned i = 0; i < w->n; i++) {
        if (!strcmp(w->machines[i]->name, name)) {
            uam_log(UAM_LOG_ERROR, "world", "creating machine \"%s\": the world has a machine "
                    "\"%s\" (board %s) already", name, w->machines[i]->name,
                    w->machines[i]->board_name ? w->machines[i]->board_name : "not named");
            return NULL;
        }
    }
    uam_machine **ms = realloc(w->machines, sizeof(*ms) * (w->n + 1));
    if (!ms)
        return NULL;
    w->machines = ms;
    uam_machine *m = calloc(1, sizeof(*m));
    char *nm = strdup(name);
    if (!m || !nm) {
        free(m);
        free(nm);
        uam_log(UAM_LOG_ERROR, "world", "creating machine \"%s\": out of memory", name);
        return NULL;
    }
    uam_machine_setup(m, w, nm);
    w->machines[w->n++] = m;
    return m;
}

unsigned uam_world_nmachines(const uam_world *w) { return w->n; }

uam_machine *uam_world_machine(uam_world *w, unsigned i)
{
    return i < w->n ? w->machines[i] : NULL;
}

uam_world *uam_machine_world(const uam_machine *m) { return m->world; }

void uam_world_own_add(uam_world *w, uam_brick *b)
{
    b->next = NULL;
    if (w->own_last)
        w->own_last->next = b;
    else
        w->own = b;
    w->own_last = b;
}

void uam_world_own_remove(uam_world *w, uam_brick *b)
{
    uam_brick *prev = NULL;
    for (uam_brick *x = w->own; x; prev = x, x = x->next) {
        if (x != b)
            continue;
        if (prev)
            prev->next = b->next;
        else
            w->own = b->next;
        if (w->own_last == b)
            w->own_last = prev;
        b->next = NULL;
        return;
    }
}

uam_brick *uam_world_next(uam_world *w, uam_brick *after)
{
    return !w ? NULL : after ? after->next : w->own;
}

uam_brick *uam_world_find(uam_world *w, const char *path)
{
    if (!w || !path)
        return NULL;
    if (path[0] == '/') {                 /* "/name": a brick of the world */
        for (uam_brick *b = w->own; b; b = b->next)
            if (!strcmp(b->name, path + 1))
                return b;
        return NULL;
    }
    const char *slash = strchr(path, '/');
    if (!slash)
        return w->n == 1 ? uam_machine_find(w->machines[0], path) : NULL;
    const size_t len = (size_t)(slash - path);
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        if (strlen(m->name) == len && !memcmp(m->name, path, len))
            return uam_machine_find(m, slash + 1);
    }
    return NULL;
}

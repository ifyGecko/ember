/*
 * world.c - The world and its machines (uam/world.h): a machine is allocated by its
 * world, named in it, and freed with it.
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
    for (unsigned i = w->n; i-- > 0;) {
        uam_machine *m = w->machines[i];
        uam_machine_destroy(m);
        free(m->name);
        free(m);
    }
    free(w->machines);
    free(w);
}

uam_machine *uam_machine_new_abi(uam_world *w, const char *name, const uam_abi_layout *abi)
{
    uam_abi_require(abi, "uam_machine_new");
    if (!w)
        return NULL;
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

uam_brick *uam_world_find(uam_world *w, const char *path)
{
    if (!w || !path)
        return NULL;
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

/* TEMPORARY (stage 3b): the dispatch to a board's build_machine. */
uam_status uam_board_build(const uam_board *board, uam_world *w, const uam_board_config *cfg)
{
    if (board->build)
        return board->build(w, cfg);
    uam_machine *m = uam_machine_new(w, "main");
    return m ? board->build_machine(m, cfg) : UAM_ERR_INVALID;
}

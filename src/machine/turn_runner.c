/*
 * turn_runner.c - The world's runner (world.h): the turn runner, a brick of the world
 * and of no machine. It runs one machine's harts in instruction slices
 * (uam_machine_run) and the machines of a world in turn (uam_world_run), keeps where
 * each machine's turns stand, and holds the host loop attached to the world.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

static void runner_destroy(uam_brick *b)
{
    uam_runner *r = (uam_runner *)(void *)b;
    free(r->turns);
    r->turns = NULL;
    r->n_turns = 0;
}

static const uam_brick_type turn_runner_type = {
    .kind = UAM_KIND_RUNNER, .type = "turn-runner", .flags = UAM_BRICK_STATELESS,
    .destroy = runner_destroy,
};

/* ---- placing --------------------------------------------------------------------------- */

static uam_runner *runner_new(uam_world *w, const char *name)
{
    if (w->runner) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\" (%s): the world has runner "
                "\"%s\" (%s) already: one runner runs a world", name ? name : "",
                turn_runner_type.type, w->runner->brick.name, w->runner->brick.type->type);
        return NULL;
    }
    if (w->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": the world is sealed",
                name ? name : "");
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": a name is [a-z0-9_.-]+",
                name ? name : "");
        return NULL;
    }
    for (const uam_brick *had = w->own; had; had = had->next) {
        if (!strcmp(had->name, name)) {
            uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\" (%s): the world has \"/%s\" "
                    "(%s) already", name, turn_runner_type.type, had->name, had->type->type);
            return NULL;
        }
    }
    uam_runner *r = calloc(1, sizeof(*r));
    char *nm = strdup(name);
    if (!r || !nm) {
        free(r);
        free(nm);
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": out of memory", name);
        return NULL;
    }
    r->brick = (uam_brick){ .type = &turn_runner_type, .name = nm };
    w->runner = r;
    uam_world_own_add(w, &r->brick);
    return r;
}

uam_brick *uam_world_add_turn_runner(uam_world *w, const char *name)
{
    uam_runner *r = w ? runner_new(w, name) : NULL;
    return r ? &r->brick : NULL;
}

bool uam_world_fill_runner(uam_world *w)
{
    return w->runner || runner_new(w, "runner");
}

void uam_world_runner_free(uam_world *w)
{
    if (!w->runner)
        return;
    uam_world_own_remove(w, &w->runner->brick);
    runner_destroy(&w->runner->brick);
    free((char *)w->runner->brick.name);
    free(w->runner);
    w->runner = NULL;
}

uam_brick *uam_world_runner(uam_world *w)
{
    return w && w->runner ? &w->runner->brick : NULL;
}

/* ---- the host loop --------------------------------------------------------------------- */

uam_status uam_world_take_host(uam_world *w, void *host)
{
    if (!w || w->phase != UAM_SEAL_FIXED || !w->runner)
        return UAM_ERR_INVALID;
    if (w->runner->host && w->runner->host != host)
        return UAM_ERR_EXISTS;
    w->runner->host = host;
    return UAM_OK;
}

void uam_world_drop_host(uam_world *w, void *host)
{
    if (w && w->runner && w->runner->host == host)
        w->runner->host = NULL;
}

/* ---- one machine ----------------------------------------------------------------------- */

uam_stop_reason uam_machine_run(uam_machine *m, uint64_t max_insns)
{
    if (!uam_world_sealed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "running %s: its world is not sealed (uam_world_seal)",
                uam_machine_name(m));
        return UAM_STOP_ERROR;
    }
    return m->cycle ? uam_run_harts_cycles(&m->run, max_insns) : uam_run_harts(&m->run, max_insns);
}

/* ---- the machines of a world in turn --------------------------------------------------- */

/* Machine i's turns (the world may have gained machines since the last call). */
static uam_turn *turn_of(uam_runner *r, unsigned n, unsigned i)
{
    if (r->n_turns < n) {
        uam_turn *t = realloc(r->turns, sizeof(*t) * n);
        if (!t)
            return NULL;
        memset(t + r->n_turns, 0, sizeof(*t) * (n - r->n_turns));
        r->turns = t;
        r->n_turns = n;
    }
    return &r->turns[i];
}

void uam_world_turns_reset(uam_world *w)
{
    if (!w->runner)
        return;
    for (unsigned i = 0; i < w->runner->n_turns; i++)
        w->runner->turns[i] = (uam_turn){ .reason = UAM_STOP_NONE };
}

void uam_world_set_slice(uam_world *w, uint64_t insns) { w->slice = insns; }

uam_stop_reason uam_world_reason(const uam_world *w, unsigned i)
{
    const uam_runner *r = w->runner;
    return r && i < w->n && i < r->n_turns && r->turns[i].done ? r->turns[i].reason
                                                               : UAM_STOP_NONE;
}

bool uam_world_run(uam_world *w, uint64_t until_time)
{
    for (unsigned i = 0; i < w->n; i++) {
        if (w->phase != UAM_SEAL_FIXED || !w->machines[i]->link_node) {
            uam_log(UAM_LOG_ERROR, "link", "running a world: machine %s %s",
                    uam_machine_name(w->machines[i]), w->phase == UAM_SEAL_FIXED
                    ? "has no link port (a machine alone runs with uam_machine_run)"
                    : "is in a world not sealed yet (uam_world_seal)");
            return true;
        }
    }
    uam_runner *run = w->runner;
    if (!run || (w->n && !turn_of(run, w->n, w->n - 1))) {
        uam_log(UAM_LOG_ERROR, "link", "running a world: out of memory");
        return true;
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
            uam_turn *t = &run->turns[i];
            if (!t->done && t->parked
                && (uam_clock_next(uam_machine_clock(m)) != UINT64_MAX
                    || uam_link_node_received(m->link_node) != t->seen))
                t->parked = false;
            uint64_t at = uam_link_node_time(m->link_node);
            if (timed)   /* a machine that has stopped holds nobody back */
                uam_link_node_report(m->link_node, at,
                                     t->done || t->parked ? UAM_LINK_NEVER : at);
        }
        for (unsigned i = 0; i < w->n; i++) {
            uam_machine *m = w->machines[i];
            if (run->turns[i].done || run->turns[i].parked)
                continue;
            any = true;
            uint64_t now = uam_clock_now(uam_machine_clock(m));
            uint64_t at = uam_link_node_time(m->link_node);
            if (until_time != UAM_LINK_NEVER && at >= until_time)
                continue;
            if (uam_link_node_grant_tick(m->link_node) <= now)
                continue;
            if (at < pick_time) {
                pick_time = at;
                pick = (int)i;
            }
        }
        if (pick < 0)
            return !any;         /* true: every machine stopped or waits for ever */
        uam_machine *m = w->machines[pick];
        uam_turn *t = &run->turns[pick];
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
                t->done = true;
                t->reason = r;
            }
            break;
        case UAM_STOP_DEADLOCK:
            t->parked = true;   /* only a message can wake it */
            t->seen = uam_link_node_received(m->link_node);
            break;
        default:
            t->done = true;
            t->reason = r;
            break;
        }
    }
}

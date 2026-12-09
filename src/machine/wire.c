/*
 * wire.c - A brick's line ends, the wired-OR and fan-out wire bricks, and what a wire
 * does when sealing carries it out (uam/wire.h). Recording a wire and the refusals of
 * sealing are seal.c's, with the other joins.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

/* ---- the wire bricks ------------------------------------------------------------------ */

/* A wired-OR: the signals wired to its in, and its out. */
typedef struct wire_or {
    uam_brick    brick;
    uam_signal   out;
    uam_signal **drivers;
    unsigned     n, cap;
} wire_or;

/* A fan-out: the signal wired to its in (NULL: none), and a branch per wire from its out,
 * in the order the wires were carried out. */
typedef struct wire_fanout {
    uam_brick    brick;
    uam_signal  *driver;
    uam_signal **branches;
    unsigned     n, cap;
} wire_fanout;

static void or_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);
static void fanout_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);

static const uam_brick_type or_type = {
    .kind = UAM_KIND_WIRE, .type = "wired-or", .flags = UAM_BRICK_STATELESS,
    .describe = or_describe,
};
static const uam_brick_type fanout_type = {
    .kind = UAM_KIND_WIRE, .type = "fan-out", .flags = UAM_BRICK_STATELESS,
    .describe = fanout_describe,
};

static wire_or *as_or(const uam_brick *b)
{
    return b && b->type == &or_type ? (wire_or *)(void *)b : NULL;
}

static wire_fanout *as_fanout(const uam_brick *b)
{
    return b && b->type == &fanout_type ? (wire_fanout *)(void *)b : NULL;
}

static int or_level(const wire_or *w)
{
    int v = 0;
    for (unsigned k = 0; k < w->n && !v; k++)
        v = w->drivers[k]->level;
    return v;
}

/* A driver changed: out follows the OR of every driver's level (uam_signal_set has
 * stored the new level in the driver before calling here). */
static void or_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    wire_or *w = ctx;
    uam_signal_set(&w->out, level ? 1 : or_level(w));
}

static void fanout_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    wire_fanout *f = ctx;
    for (unsigned k = 0; k < f->n; k++)
        uam_signal_set(f->branches[k], level);
}

static void or_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const wire_or *w = as_or(b);
    char text[96];
    snprintf(text, sizeof(text), "out %d, %u driver%s", w->out.level, w->n, w->n == 1 ? "" : "s");
    line(ctx, text);
}

static void fanout_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const wire_fanout *f = as_fanout(b);
    char text[96];
    snprintf(text, sizeof(text), "in %d, %u branch%s", f->driver ? f->driver->level : 0, f->n,
             f->n == 1 ? "" : "es");
    line(ctx, text);
}

static bool push(uam_signal ***v, unsigned *n, unsigned *cap, uam_signal *s)
{
    if (*n == *cap) {
        unsigned c = *cap ? 2 * *cap : 4;
        uam_signal **nv = realloc(*v, sizeof(*nv) * c);
        if (!nv)
            return false;
        *v = nv;
        *cap = c;
    }
    (*v)[(*n)++] = s;
    return true;
}

/* Allocate and place a wire brick of `type`, `size` bytes, under `name`. */
static uam_brick *wire_new(uam_machine *m, const char *name, const uam_brick_type *type,
                           size_t size)
{
    if (!m)
        return NULL;
    uam_brick *b = calloc(1, size);
    char *nm = name ? strdup(name) : NULL;
    if (!b || (name && !nm)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing wire %s \"%s\" in %s: out of memory",
                type->type, name ? name : "", uam_machine_name(m));
        free(b);
        free(nm);
        return NULL;
    }
    b->type = type;
    b->name = nm;
    if (uam_machine_place_brick(m, b) != UAM_OK) {
        free(b);
        free(nm);
        return NULL;
    }
    m->n_wires++;
    return b;
}

uam_brick *uam_wire_or(uam_machine *m, const char *name)
{
    uam_brick *b = wire_new(m, name, &or_type, sizeof(wire_or));
    if (b) {
        wire_or *w = as_or(b);
        uam_signal_init(&w->out);
        uam_line_in(b, "in", or_sink, w, 0);
        uam_line_out(b, "out", &w->out);
        if (uam_brick_nlines(b) == 2)
            b->lines->v[0]->many = true;
    }
    return b;
}

uam_brick *uam_wire_fanout(uam_machine *m, const char *name)
{
    uam_brick *b = wire_new(m, name, &fanout_type, sizeof(wire_fanout));
    if (b) {
        wire_fanout *f = as_fanout(b);
        uam_line_in(b, "in", fanout_sink, f, 0);
        uam_line_out(b, "out", NULL);
        if (uam_brick_nlines(b) == 2)
            b->lines->v[1]->many = true;
    }
    return b;
}

void uam_wire_brick_free(uam_brick *b)
{
    wire_or *w = as_or(b);
    wire_fanout *f = as_fanout(b);
    if (!w && !f)
        return;
    uam_brick_lines_free(b);
    free((char *)b->name);
    if (w) {
        free(w->drivers);
    } else {
        for (unsigned k = 0; k < f->n; k++)
            free(f->branches[k]);
        free(f->branches);
    }
    free(b);
}

/* ---- line ends -------------------------------------------------------------------------- */

void uam_brick_lines_free(uam_brick *b)
{
    uam_line_set *s = b ? b->lines : NULL;
    if (!s)
        return;
    for (unsigned i = 0; i < s->n; i++) {
        free(s->v[i]->name);
        free(s->v[i]);
    }
    free(s->v);
    free(s);
    b->lines = NULL;
}

static uam_line *find_line(const uam_brick *b, const char *name)
{
    const uam_line_set *s = b->lines;
    for (unsigned i = 0; s && i < s->n; i++)
        if (!strcmp(s->v[i]->name, name))
            return s->v[i];
    return NULL;
}

/* Add an end to b, unless it is refused (logged). */
static uam_line *publish(uam_brick *b, const char *name, bool out)
{
    if (!b || !b->machine)
        return NULL;
    char path[200];
    const char *what = out ? "output" : "input";
    if (b->machine->world->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "machine", "publishing %s \"%s\" of %s: the world is sealed", what,
                name ? name : "", uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "machine", "publishing %s \"%s\" of %s: a line's name is "
                "[a-z0-9_.-]+", what, name ? name : "", uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    if (find_line(b, name)) {
        uam_log(UAM_LOG_ERROR, "machine", "publishing %s \"%s\" of %s: it has a line of that "
                "name", what, name, uam_brick_path(b, path, sizeof(path)));
        return NULL;
    }
    uam_line_set *s = b->lines;
    if (!s && !(s = b->lines = calloc(1, sizeof(*s))))
        goto nomem;
    if (s->n == s->cap) {
        unsigned c = s->cap ? 2 * s->cap : 4;
        uam_line **v = realloc(s->v, sizeof(*v) * c);
        if (!v)
            goto nomem;
        s->v = v;
        s->cap = c;
    }
    uam_line *l = calloc(1, sizeof(*l));
    char *nm = strdup(name);
    if (!l || !nm) {
        free(l);
        free(nm);
        goto nomem;
    }
    *l = (uam_line){ .brick = b, .name = nm, .out = out };
    s->v[s->n++] = l;
    return l;
nomem:
    uam_log(UAM_LOG_ERROR, "machine", "publishing %s \"%s\" of %s: out of memory", what, name,
            uam_brick_path(b, path, sizeof(path)));
    return NULL;
}

void uam_line_out(uam_brick *b, const char *name, uam_signal *line)
{
    uam_line *l = publish(b, name, true);
    if (l)
        l->signal = line;
}

void uam_line_in(uam_brick *b, const char *name, uam_signal_sink sink, void *ctx, unsigned input)
{
    uam_line *l = publish(b, name, false);
    if (l) {
        l->sink = sink;
        l->ctx = ctx;
        l->input = input;
    }
}

void uam_line_outs(uam_brick *b, const char *stem, uam_signal *lines, unsigned n)
{
    char name[64];
    for (unsigned i = 0; i < n; i++) {
        snprintf(name, sizeof(name), "%s%u", stem ? stem : "", i);
        uam_line_out(b, name, &lines[i]);
    }
}

void uam_line_ins(uam_brick *b, const char *stem, uam_signal_sink sink, void *ctx,
                  unsigned first, unsigned n)
{
    char name[64];
    for (unsigned i = 0; i < n; i++) {
        snprintf(name, sizeof(name), "%s%u", stem ? stem : "", i);
        uam_line_in(b, name, sink, ctx, first + i);
    }
}

uam_line *uam_line_of(uam_brick *b, const char *name)
{
    char path[200];
    uam_line *l = b && name ? find_line(b, name) : NULL;
    if (!l)
        uam_log(UAM_LOG_ERROR, "machine", "%s has no line \"%s\"",
                b ? uam_brick_path(b, path, sizeof(path)) : "no brick", name ? name : "");
    return l;
}

/* ---- listing ------------------------------------------------------------------------------ */

unsigned uam_brick_nlines(const uam_brick *b) { return b && b->lines ? b->lines->n : 0; }

uam_line *uam_brick_line_at(const uam_brick *b, unsigned i)
{
    return i < uam_brick_nlines(b) ? b->lines->v[i] : NULL;
}

const char *uam_line_name(const uam_line *l)  { return l->name; }
uam_brick  *uam_line_brick(const uam_line *l) { return l->brick; }
bool        uam_line_is_out(const uam_line *l) { return l->out; }

const char *uam_line_path(const uam_line *l, char *buf, size_t n)
{
    snprintf(buf, n, "%s:%s", l->brick->name ? l->brick->name : "", l->name);
    return buf;
}

const char *uam_line_world_path(const uam_line *l, char *buf, size_t n)
{
    char path[160];
    snprintf(buf, n, "%s:%s", uam_brick_path(l->brick, path, sizeof(path)), l->name);
    return buf;
}

/* The i-th wire with end l, in the order recorded across l's world (machines in order):
 * the other end. */
static uam_line *peer(const uam_line *l, unsigned i, unsigned *count)
{
    const uam_machine *home = l->brick->machine;
    unsigned c = 0;
    for (unsigned w = 0; home && w < home->world->n; w++) {
        const uam_machine *m = home->world->machines[w];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            const uam_join *j = &m->joins[k];
            if (j->kind != UAM_JOIN_LINE || !j->in || (j->out != l && j->in != l))
                continue;
            if (c++ == i && !count)
                return j->out == l ? j->in : j->out;
        }
    }
    if (count)
        *count = c;
    return NULL;
}

unsigned uam_line_npeers(const uam_line *l)
{
    unsigned c = 0;
    peer(l, 0, &c);
    return c;
}

uam_line *uam_line_peer(const uam_line *l, unsigned i) { return peer(l, i, NULL); }

int uam_line_level(const uam_line *l)
{
    if (l->out) {
        if (l->signal)
            return l->signal->level;
        const wire_fanout *f = as_fanout(l->brick);
        return f && f->driver ? f->driver->level : 0;
    }
    int v = 0;
    for (unsigned i = 0, n = uam_line_npeers(l); i < n && !v; i++)
        v = uam_line_level(uam_line_peer(l, i));
    return v;
}

/* ---- carrying a wire out ---------------------------------------------------------------- */

uam_status uam_wire_carry_out(uam_join *j)
{
    uam_line *o = j->out, *in = j->in;
    char a[200], b[200];
    if (!o->out || in->out || o->brick->machine != in->brick->machine) {
        uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s: %s", uam_line_world_path(o, a, sizeof(a)),
                uam_line_world_path(in, b, sizeof(b)), o->brick->machine != in->brick->machine
                ? "the ends are of two machines" : "a wire runs from an output to an input");
        return UAM_ERR_INVALID;
    }
    uam_signal *s = o->signal;
    wire_fanout *from = as_fanout(o->brick);
    if (!s && from) {       /* a branch of the fan-out, at the level of its in */
        if (!(s = calloc(1, sizeof(*s))) || !push(&from->branches, &from->n, &from->cap, s)) {
            free(s);
            goto nomem;
        }
        s->level = from->driver ? from->driver->level : 0;
    }
    if (!s) {
        uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s: the output has no line",
                uam_line_world_path(o, a, sizeof(a)), uam_line_world_path(in, b, sizeof(b)));
        return UAM_ERR_INVALID;
    }
    wire_or *to = as_or(in->brick);
    wire_fanout *fan = as_fanout(in->brick);
    if (to && !push(&to->drivers, &to->n, &to->cap, s))
        goto nomem;
    if (fan)
        fan->driver = s;
    uam_signal_connect(s, in->sink, in->ctx, in->input);
    return UAM_OK;
nomem:
    uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s: out of memory",
            uam_line_world_path(o, a, sizeof(a)), uam_line_world_path(in, b, sizeof(b)));
    return UAM_ERR_NOMEM;
}

/* ---- restore and removal ---------------------------------------------------------------- */

void uam_machine_wires_relevel(uam_machine *m)
{
    if (!m->n_wires)
        return;
    /* A wire may drive another: go round until nothing moves (at most once per wire). */
    for (uint32_t pass = 0; pass <= m->n_wires; pass++) {
        bool moved = false;
        for (uam_brick *b = m->bricks; b; b = b->next) {
            wire_or *w = as_or(b);
            wire_fanout *f = as_fanout(b);
            if (w) {
                int v = or_level(w);
                moved |= w->out.level != v;
                w->out.level = v;
            } else if (f) {
                int v = f->driver ? f->driver->level : 0;
                for (unsigned k = 0; k < f->n; k++) {
                    moved |= f->branches[k]->level != v;
                    f->branches[k]->level = v;
                }
            }
        }
        if (!moved)
            break;
    }
}

/* Is s the signal of one of b's outputs; does sig sink into one of b's inputs? */
static bool drives_from(const uam_brick *b, const uam_signal *s)
{
    for (unsigned i = 0; i < uam_brick_nlines(b); i++)
        if (b->lines->v[i]->out && b->lines->v[i]->signal == s)
            return true;
    return false;
}

static bool sinks_into(const uam_brick *b, const uam_signal *sig)
{
    for (unsigned i = 0; i < uam_brick_nlines(b); i++) {
        const uam_line *l = b->lines->v[i];
        if (!l->out && sig->sink == l->sink && sig->ctx == l->ctx && sig->input == l->input)
            return true;
    }
    return false;
}

void uam_machine_wires_drop(uam_machine *m, uam_brick *b)
{
    /* Level wires carried out: another brick's output connected into one of b's inputs
     * is disconnected without a call (its sink is going), and an input b's output drove
     * high reads low. The wire bricks' own ends are seen to below. */
    for (uint32_t i = 0; i < m->n_joins; i++) {
        const uam_join *j = &m->joins[i];
        if (j->kind != UAM_JOIN_LINE || !j->in || !j->done || j->out->brick == j->in->brick)
            continue;
        uam_signal *s = j->out->signal;
        if (j->in->brick == b && s && s->sink == j->in->sink && s->ctx == j->in->ctx
            && s->input == j->in->input) {
            s->sink = NULL;
            s->ctx = NULL;
        } else if (j->out->brick == b && s && s->level && s->sink == j->in->sink
                   && !as_or(j->in->brick) && !as_fanout(j->in->brick)) {
            j->in->sink(j->in->ctx, j->in->input, 0);
        }
    }
    uint32_t k = 0;
    for (uint32_t i = 0; i < m->n_joins; i++) {
        const uam_join *j = &m->joins[i];
        if (!(j->kind == UAM_JOIN_LINE && j->in && (j->out->brick == b || j->in->brick == b)))
            m->joins[k++] = m->joins[i];
    }
    m->n_joins = k;
    for (uam_brick *x = m->bricks; m->n_wires && x; x = x->next) {
        wire_or *w = as_or(x);
        wire_fanout *f = as_fanout(x);
        if (w) {
            unsigned n = 0;
            for (unsigned i = 0; i < w->n; i++)
                if (!drives_from(b, w->drivers[i]))
                    w->drivers[n++] = w->drivers[i];
            w->n = n;
            uam_signal_set(&w->out, or_level(w));   /* the wire pulled reads low */
        } else if (f) {
            if (f->driver && drives_from(b, f->driver)) {
                f->driver = NULL;
                fanout_sink(f, 0, 0);
            }
            unsigned n = 0;
            for (unsigned i = 0; i < f->n; i++) {
                if (sinks_into(b, f->branches[i]))
                    free(f->branches[i]);
                else
                    f->branches[n++] = f->branches[i];
            }
            f->n = n;
        }
    }
}

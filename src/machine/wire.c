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

static void cross_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);

/* A cross wire (uam_wire_cross): stateless in its own machine; what is in flight is the
 * receiving machine's (its inbox's record). */
static const uam_brick_type cross_type = {
    .kind = UAM_KIND_WIRE, .type = "cross-wire", .flags = UAM_BRICK_STATELESS,
    .describe = cross_describe,
};

static uam_cross_wire *as_cross(const uam_brick *b)
{
    return b && b->type == &cross_type ? (uam_cross_wire *)(void *)b : NULL;
}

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
    if (as_cross(b)) {
        free((char *)b->name);
        free(b);
        return;
    }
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
    uam_machine_mutes_drop(b->machine);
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
            if (j->kind != UAM_JOIN_LINE || (j->out != l && j->in != l))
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

/* What the wires into input l carry: the OR of the outputs wired to it (of a cross wire,
 * what it has handed the input so far). */
static int wired_level(const uam_line *l)
{
    const uam_machine *home = l->brick->machine;
    for (unsigned w = 0; home && w < home->world->n; w++) {
        const uam_machine *m = home->world->machines[w];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            const uam_join *j = &m->joins[k];
            if (j->kind != UAM_JOIN_LINE || j->in != l)
                continue;
            if (j->cross ? j->cross->end && j->cross->end->rx.level : uam_line_level(j->out))
                return 1;
        }
    }
    return 0;
}

int uam_line_level(const uam_line *l)
{
    if (l->out) {
        if (l->signal)
            return l->signal->level;
        const wire_fanout *f = as_fanout(l->brick);
        return f && f->driver ? f->driver->level : 0;
    }
    return l->driven || wired_level(l);
}

uam_line *uam_brick_input_line(const uam_brick *b, unsigned input)
{
    for (unsigned i = 0; i < uam_brick_nlines(b); i++)
        if (!b->lines->v[i]->out && b->lines->v[i]->input == input)
            return b->lines->v[i];
    return NULL;
}

/* ---- carrying a wire out ---------------------------------------------------------------- */

static void taps_off(uam_machine *m);
static void taps_on(uam_machine *m);
static void taps_sync(uam_machine *m);
static uam_status carry_out(uam_join *j);

uam_status uam_wire_carry_out(uam_join *j)
{
    /* With taps on, the new wire gets one too: off and on again round it (a cross wire is
     * tapped in the receiving machine). */
    uam_machine *m = j->cross ? j->in->brick->machine : j->out->brick->machine;
    const bool tapped = m->taps_on;
    if (tapped)
        taps_off(m);
    uam_status st = carry_out(j);
    if (tapped)
        taps_on(m);
    return st;
}

static uam_status cross_carry_out(uam_join *j);

static uam_status carry_out(uam_join *j)
{
    uam_line *o = j->out, *in = j->in;
    char a[200], b[200];
    if (j->cross)
        return cross_carry_out(j);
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

/* An output of the machine's, and its sink while it is muted. */
typedef struct uam_line_mute {
    uam_signal     *sig;
    uam_signal_sink sink;
} uam_line_mute;

void uam_machine_mutes_drop(uam_machine *m)
{
    free(m->mutes);
    m->mutes = NULL;
    m->n_mutes = 0;
    m->mutes_made = false;
}

/* List m's outputs: what its bricks publish. A fan-out's branches are behind its driver. */
static bool mutes_make(uam_machine *m)
{
    uint32_t n = 0;
    for (const uam_brick *b = m->bricks; b; b = b->next)
        n += uam_brick_nlines(b);
    uam_line_mute *v = n ? calloc(n, sizeof(*v)) : NULL;
    if (n && !v)
        return false;
    n = 0;
    for (const uam_brick *b = m->bricks; b; b = b->next)
        for (unsigned i = 0; i < uam_brick_nlines(b); i++)
            if (b->lines->v[i]->out && b->lines->v[i]->signal)
                v[n++].sig = b->lines->v[i]->signal;
    free(m->mutes);
    m->mutes = v;
    m->n_mutes = n;
    m->mutes_made = true;
    return true;
}

bool uam_machine_lines_mute(uam_machine *m)
{
    if (!m->mutes_made && !mutes_make(m))
        return false;
    for (uint32_t i = 0; i < m->n_mutes; i++) {
        m->mutes[i].sink = m->mutes[i].sig->sink;
        m->mutes[i].sig->sink = NULL;
    }
    m->restoring = true;
    return true;
}

void uam_machine_lines_unmute(uam_machine *m)
{
    /* (the last first: a signal published under two names was muted twice) */
    for (uint32_t i = m->n_mutes; i-- > 0;)
        m->mutes[i].sig->sink = m->mutes[i].sink;
    m->restoring = false;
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
    /* The signals are compared with the inputs' sinks below: the taps come off, and go
     * back on over the wires that stay. An input of b a tool holds goes with it. */
    const bool tapped = m->taps_on;
    if (tapped)
        taps_off(m);
    for (unsigned i = 0; i < uam_brick_nlines(b); i++)
        if (b->lines->v[i]->driven) {
            b->lines->v[i]->driven = false;
            m->n_driven--;
        }
    /* Level wires carried out: another brick's output connected into one of b's inputs
     * is disconnected without a call (its sink is going), and an input b's output drove
     * high reads low. The wire bricks' own ends are seen to below. */
    for (uint32_t i = 0; i < m->n_joins; i++) {
        const uam_join *j = &m->joins[i];
        if (j->kind != UAM_JOIN_LINE || !j->done || j->out->brick == j->in->brick)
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
        if (!(j->kind == UAM_JOIN_LINE && (j->out->brick == b || j->in->brick == b)))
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
    if (tapped)
        taps_sync(m);
}

/* ---- tools on the lines: observers, taps, an input a tool drives --------------------- */

typedef struct uam_line_obs {
    uam_line_observer_fn fn;     /* NULL: removed */
    void                *ctx;
} uam_line_obs;

/* A wire carried out, while tapped: its signal (an output's, or a fan-out's branch), whose
 * sink is tap_sink with this as its context, and its two ends. */
typedef struct uam_wire_tap {
    uam_signal  *sig;
    uam_line    *out, *in;
    uam_machine *m;
} uam_wire_tap;

/* A tapped wire changed level (the signal holds it already): the observers see it, then
 * the input's sink does, unless a tool holds the input high (its sink sees changes only). */
static void tap_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    const uam_wire_tap *t = ctx;
    const uam_machine *m = t->m;
    for (uint32_t i = 0; i < m->n_line_obs; i++)
        if (m->line_obs[i].fn)
            m->line_obs[i].fn(m->line_obs[i].ctx, t->out, t->in, level);
    if (!t->in->driven)
        t->in->sink(t->in->ctx, t->in->input, level);
}

/* The signal carrying wire j, if it has been carried out: connected to its input's sink. */
static uam_signal *wire_signal(const uam_join *j)
{
    if (j->cross)   /* tapped in the receiving machine, at its end (taps_on) */
        return NULL;
    const uam_line *in = j->in;
    uam_signal *s = j->out->signal;
    const wire_fanout *f = as_fanout(j->out->brick);
    if (!s && f) {
        for (unsigned k = 0; k < f->n && !s; k++)
            if (f->branches[k]->sink == in->sink && f->branches[k]->ctx == in->ctx
                && f->branches[k]->input == in->input)
                s = f->branches[k];
    }
    return s && s->sink == in->sink && s->ctx == in->ctx && s->input == in->input ? s : NULL;
}

/* Every wire carried out gets a tap: its signal's sink swapped for tap_sink. The level
 * stays, and no sink is called. */
static void taps_on(uam_machine *m)
{
    uint32_t n = m->cross_in ? m->cross_in->n_ends : 0;
    for (uint32_t i = 0; i < m->n_joins; i++)
        n += m->joins[i].kind == UAM_JOIN_LINE && m->joins[i].done;
    m->taps = n ? calloc(n, sizeof(*m->taps)) : NULL;
    m->n_taps = 0;
    m->taps_on = true;
    if (n && !m->taps) {
        uam_log(UAM_LOG_ERROR, "machine", "tapping the wires of %s: out of memory (the wires "
                "are not seen)", uam_machine_name(m));
        return;
    }
    for (uint32_t i = 0; i < m->n_joins; i++) {
        uam_join *j = &m->joins[i];
        uam_signal *s = j->kind == UAM_JOIN_LINE && j->done ? wire_signal(j) : NULL;
        if (!s)
            continue;
        uam_wire_tap *t = &m->taps[m->n_taps++];
        *t = (uam_wire_tap){ .sig = s, .out = j->out, .in = j->in, .m = m };
        s->sink = tap_sink;
        s->ctx = t;
        s->input = 0;
    }
    /* The cross wires into m: at their ends, where what arrives reaches the input. */
    for (uint32_t i = 0; m->cross_in && i < m->cross_in->n_ends; i++) {
        uam_cross_end *e = m->cross_in->ends[i];
        const uam_line *in = e->wire ? e->wire->in : NULL;
        if (!in || e->rx.sink != in->sink || e->rx.ctx != in->ctx || e->rx.input != in->input)
            continue;
        uam_wire_tap *t = &m->taps[m->n_taps++];
        *t = (uam_wire_tap){ .sig = &e->rx, .out = e->wire->out, .in = e->wire->in, .m = m };
        e->rx.sink = tap_sink;
        e->rx.ctx = t;
        e->rx.input = 0;
    }
}

/* Every tap comes off: each signal's sink is its input's again, as the wire left it. */
static void taps_off(uam_machine *m)
{
    for (uint32_t i = 0; i < m->n_taps; i++) {
        uam_wire_tap *t = &m->taps[i];
        t->sig->sink = t->in->sink;
        t->sig->ctx = t->in->ctx;
        t->sig->input = t->in->input;
    }
    free(m->taps);
    m->taps = NULL;
    m->n_taps = 0;
    m->taps_on = false;
}

/* Taps on while a tool wants them, off once none does. */
static void taps_sync(uam_machine *m)
{
    const bool want = m->live_line_obs || m->n_driven;
    if (want && !m->taps_on)
        taps_on(m);
    else if (!want && m->taps_on)
        taps_off(m);
}

int uam_machine_add_line_observer(uam_machine *m, uam_line_observer_fn fn, void *ctx)
{
    if (!m || !fn)
        return -1;
    uint32_t i = 0;
    while (i < m->n_line_obs && m->line_obs[i].fn)
        i++;
    if (i == m->n_line_obs) {
        uam_line_obs *v = realloc(m->line_obs, sizeof(*v) * (m->n_line_obs + 1));
        if (!v)
            return -1;
        m->line_obs = v;
        m->n_line_obs++;
    }
    m->line_obs[i] = (uam_line_obs){ .fn = fn, .ctx = ctx };
    m->live_line_obs++;
    taps_sync(m);
    return (int)i;
}

void uam_machine_remove_line_observer(uam_machine *m, int id)
{
    if (!m || id < 0 || (uint32_t)id >= m->n_line_obs || !m->line_obs[id].fn)
        return;
    m->line_obs[id].fn = NULL;
    m->live_line_obs--;
    taps_sync(m);
}

uam_status uam_line_drive(uam_line *in, int level)
{
    if (!in || in->out || in->many || !in->brick->machine
        || in->brick->machine->world->phase != UAM_SEAL_FIXED)
        return UAM_ERR_INVALID;
    uam_machine *m = in->brick->machine;
    level = level != 0;
    if (level == in->driven)
        return UAM_OK;
    uam_machine_touch_(m);
    const int wired = wired_level(in);
    in->driven = level;
    m->n_driven += level ? 1u : (uint32_t)-1;
    /* Held: its wires reach its sink through a tap, which holds them back; handed back:
     * the taps come off with the last tool. Either way the sink sees a change only. */
    taps_sync(m);
    if (!wired)
        in->sink(in->ctx, in->input, level);
    return UAM_OK;
}

bool uam_line_driven(const uam_line *l) { return l && l->driven; }

void uam_machine_lines_release(uam_machine *m, bool call_sinks)
{
    for (uam_brick *b = m->bricks; m->n_driven && b; b = b->next)
        for (unsigned i = 0; i < uam_brick_nlines(b); i++) {
            uam_line *l = b->lines->v[i];
            if (!l->driven)
                continue;
            if (call_sinks) {
                uam_line_drive(l, 0);
            } else {
                l->driven = false;
                m->n_driven--;
            }
        }
    taps_sync(m);
}

void uam_machine_lines_fini(uam_machine *m)
{
    if (m->taps_on)
        taps_off(m);
    free(m->line_obs);
    m->line_obs = NULL;
    m->n_line_obs = m->live_line_obs = 0;
    m->n_driven = 0;
}

/* ---- cross wires: between two machines of a world ------------------------------------ */

/* The output's signal changed: each cross wire from it takes the change to its machine's
 * inbox, due at the sender's world time plus its latency. While the world is sealed no
 * time runs yet: the input gets the level at once. */
static void cross_send(void *ctx, unsigned input, int level)
{
    (void)input;
    uam_cross_wire *x = ctx;
    uam_machine *m = x->brick.machine;
    if (m->world->phase != UAM_SEAL_FIXED) {
        for (; x; x = x->next)
            if (x->end)
                uam_signal_set(&x->end->rx, level);
        return;
    }
    const uint64_t t = uam_world_from_ticks(uam_clock_now(&m->clock), x->hz, x->per_tick, x->unit);
    for (; x; x = x->next) {
        x->changes++;
        if (!x->end)
            continue;
        const uint64_t due = t > UINT64_MAX - x->lat ? UINT64_MAX : t + x->lat;
        if (x->xin)   /* to another thread group: its queue (crossing.c) */
            uam_crossing_put_wire(x->xin, due, x->src, x->end->index, level);
        else
            uam_cross_put(x->inbox, due, x->src, x->end->index, level);
    }
}

/* A change in flight into ib, in (time, sending machine) order, after the changes of that
 * key already in flight: the order made. Its timer fires at the first one's tick. On the
 * receiving machine's thread, or the sender's within a thread group (machine_core.h). */
void uam_cross_put(uam_cross_inbox *ib, uint64_t time, uint32_t src, uint32_t end, int level)
{
    uam_machine *m = ib->m;
    m->snap_touched = true;   /* its inbox and timer change: uam_world_snapshot_restore_changed */
    uint64_t tick = uam_world_to_ticks(time, ib->hz, ib->per_tick, ib->unit);
    const uint64_t now = uam_sched_on_time(&m->sched, uam_clock_now(&m->clock));
    if (tick < now) {   /* the lookahead keeps this from happening */
        tick = now;
        ib->late++;
    }
    if (ib->head + ib->n == ib->cap) {
        if (ib->head) {
            memmove(ib->q, ib->q + ib->head, ib->n * sizeof(*ib->q));
            ib->head = 0;
        } else {
            size_t cap = ib->cap ? 2 * ib->cap : 16;
            uam_cross_change *q = realloc(ib->q, cap * sizeof(*q));
            if (!q) {
                uam_log(UAM_LOG_ERROR, "machine", "%s: a cross wire's change: out of memory "
                        "(it is lost)", uam_machine_name(m));
                return;
            }
            ib->q = q;
            ib->cap = cap;
        }
    }
    uam_cross_change *q = ib->q + ib->head;
    size_t i = ib->n;
    while (i && (q[i - 1].time > time || (q[i - 1].time == time && q[i - 1].src > src)))
        i--;
    if (i < ib->n)
        memmove(q + i + 1, q + i, (ib->n - i) * sizeof(*q));
    q[i] = (uam_cross_change){ .tick = tick, .time = time, .src = src, .end = end,
                               .level = level };
    ib->n++;
    if (!ib->t.armed || ib->t.when > tick)
        uam_clock_arm(&m->clock, &ib->t, tick);
}

/* The changes due: handed to their inputs at the end of their tick, after every timer of
 * the machine due there (whenever it was armed) but its link node's deliveries, which come
 * after these. */
static void cross_fire(void *ctx)
{
    uam_cross_inbox *ib = ctx;
    uam_machine *m = ib->m;
    const uint64_t now = uam_sched_due_now(&m->sched, uam_clock_now(&m->clock));
    const void *node = m->link_node;
    for (const uam_timer *p = m->sched.head; p && p->when <= now; p = p->next) {
        /* (the timers of a later order class come after these whenever armed: a link
         * node's deliveries, a recorder's or replayer's input, record.h) */
        if ((!node || p->ctx != node) && p->order < ib->t.order) {
            uam_clock_arm(&m->clock, &ib->t, now);
            return;
        }
    }
    while (ib->n && ib->q[ib->head].tick <= now) {
        const uam_cross_change c = ib->q[ib->head++];
        if (!--ib->n)
            ib->head = 0;
        uam_signal_set(&ib->ends[c.end]->rx, c.level);
    }
    if (ib->n && (!ib->t.armed || ib->t.when > ib->q[ib->head].tick))
        uam_clock_arm(&m->clock, &ib->t, ib->q[ib->head].tick);
}

/* The record "state/cross-wires": each end's level as handed to its input, the changes in
 * flight in order, the timer. */
static void cross_save(void *ctx, uam_state_writer *w)
{
    const uam_cross_inbox *ib = ctx;
    uam_state_put_u32(w, ib->n_ends);
    for (uint32_t i = 0; i < ib->n_ends; i++)
        uam_state_put_bool(w, ib->ends[i]->rx.level != 0);
    uam_state_put_u32(w, (uint32_t)ib->n);
    for (size_t i = 0; i < ib->n; i++) {
        const uam_cross_change *c = &ib->q[ib->head + i];
        uam_state_put_u64(w, c->tick);
        uam_state_put_u64(w, c->time);
        uam_state_put_u32(w, c->src);
        uam_state_put_u32(w, c->end);
        uam_state_put_bool(w, c->level != 0);
    }
    uam_state_put_timer(w, &ib->t);
}

/* The inputs' sinks restored their own state: the ends take their levels without a call. */
static void cross_restore(void *ctx, uam_state_reader *r)
{
    uam_cross_inbox *ib = ctx;
    const uint32_t n_ends = uam_state_get_u32(r);
    if (uam_state_ok(r) && n_ends != ib->n_ends) {
        uam_state_fail(r, "cross-wires of %s: %u cross wires, the machine has %u",
                       uam_machine_name(ib->m), (unsigned)n_ends, (unsigned)ib->n_ends);
        return;
    }
    bool *lv = calloc(n_ends ? n_ends : 1, sizeof(*lv));
    if (!lv) {
        uam_state_fail(r, "cross-wires of %s: out of memory", uam_machine_name(ib->m));
        return;
    }
    for (uint32_t i = 0; i < n_ends; i++)
        lv[i] = uam_state_get_bool(r);
    const uint32_t n = uam_state_get_u32(r);
    uam_cross_change *q = n ? calloc(n, sizeof(*q)) : NULL;
    if (n && !q) {
        free(lv);
        uam_state_fail(r, "cross-wires of %s: out of memory", uam_machine_name(ib->m));
        return;
    }
    for (uint32_t i = 0; i < n && uam_state_ok(r); i++) {
        q[i].tick = uam_state_get_u64(r);
        q[i].time = uam_state_get_u64(r);
        q[i].src = uam_state_get_u32(r);
        q[i].end = uam_state_get_u32(r);
        q[i].level = uam_state_get_bool(r);
        if (uam_state_ok(r) && q[i].end >= ib->n_ends)
            uam_state_fail(r, "cross-wires of %s: a change for cross wire %u of %u",
                           uam_machine_name(ib->m), (unsigned)q[i].end, (unsigned)ib->n_ends);
    }
    /* A snapshot of a world whose machines were created in another order names a sender by
     * its index there: here, the index of the machine of that name, and the changes of one
     * time in this world's order of senders (uam_cross_put's). */
    const uam_world *wo = ib->m->world;
    if (wo && wo->restore_src && uam_state_ok(r)) {
        for (uint32_t i = 0; i < n; i++)
            if (q[i].src < wo->restore_src_n)
                q[i].src = wo->restore_src[q[i].src];
        for (uint32_t i = 1; i < n; i++) {
            uam_cross_change c = q[i];
            uint32_t j = i;
            for (; j && q[j - 1].time == c.time && q[j - 1].src > c.src; j--)
                q[j] = q[j - 1];
            q[j] = c;
        }
    }
    uam_timer t = ib->t;
    uam_state_get_timer(r, &ib->t);
    if (!uam_state_ok(r)) {
        ib->t = t;
        free(lv);
        free(q);
        return;
    }
    for (uint32_t i = 0; i < n_ends; i++)
        ib->ends[i]->rx.level = lv[i];
    free(lv);
    free(ib->q);
    ib->q = q;
    ib->head = 0;
    ib->n = ib->cap = n;
}

/* m's inbox, made with the first cross wire into it. */
static uam_cross_inbox *inbox_of(uam_machine *m)
{
    if (m->cross_in)
        return m->cross_in;
    uam_cross_inbox *ib = calloc(1, sizeof(*ib));
    if (!ib)
        return NULL;
    ib->m = m;
    uam_timer_init(&ib->t, cross_fire, ib);
    ib->t.order = UAM_TIMER_ORDER_CROSS;
    ib->unit = uam_world_unit(m->world);
    ib->hz = uam_clock_hz(&m->clock);
    ib->per_tick = ib->hz && ib->unit % ib->hz == 0 ? ib->unit / ib->hz : 0;
    if (uam_machine_add_state(m, "cross-wires", cross_save, cross_restore, ib) != UAM_OK) {
        free(ib);
        return NULL;
    }
    return m->cross_in = ib;
}

static uam_status cross_carry_out(uam_join *j)
{
    uam_cross_wire *x = j->cross;
    uam_line *o = j->out, *in = j->in;
    uam_machine *from = o->brick->machine, *to = in->brick->machine;
    uam_world *w = from->world;
    char a[200], b[200];
    if (!o->out || in->out || from == to) {
        uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s across machines: %s",
                uam_line_world_path(o, a, sizeof(a)), uam_line_world_path(in, b, sizeof(b)),
                from == to ? "the ends are of one machine" : "a wire runs from an output to an "
                "input");
        return UAM_ERR_INVALID;
    }
    /* What it runs from: the output's signal, or a branch of the fan-out of its own. */
    uam_signal *s = o->signal;
    wire_fanout *fo = as_fanout(o->brick);
    if (!s && fo) {
        if (!(s = calloc(1, sizeof(*s))) || !push(&fo->branches, &fo->n, &fo->cap, s)) {
            free(s);
            goto nomem;
        }
        s->level = fo->driver ? fo->driver->level : 0;
    }
    if (!s) {
        uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s: the output has no line",
                uam_line_world_path(o, a, sizeof(a)), uam_line_world_path(in, b, sizeof(b)));
        return UAM_ERR_INVALID;
    }
    uam_cross_inbox *ib = inbox_of(to);
    uam_cross_end *e = ib ? calloc(1, sizeof(*e)) : NULL;
    uam_cross_end **ends = e ? realloc(ib->ends, (ib->n_ends + 1) * sizeof(*ends)) : NULL;
    if (!ends) {
        free(e);
        goto nomem;
    }
    ib->ends = ends;
    e->wire = x;
    e->index = ib->n_ends;
    e->rx.level = s->level;
    ib->ends[ib->n_ends++] = e;
    /* The sender's time and the latency in world units. */
    x->unit = uam_world_unit(w);
    x->hz = uam_clock_hz(&from->clock);
    x->per_tick = x->hz && x->unit % x->hz == 0 ? x->unit / x->hz : 0;
    unsigned __int128 lat = ((unsigned __int128)x->latency_ps * x->unit + UAM_LINK_UNIT_HZ - 1)
                          / UAM_LINK_UNIT_HZ;
    x->lat = lat > UINT64_MAX ? UINT64_MAX : (uint64_t)lat;
    for (x->src = 0; x->src < w->n && w->machines[x->src] != from; x->src++)
        ;
    x->from = s;
    x->end = e;
    x->inbox = ib;
    /* The first cross wire from s is its sink; the others follow it, in the order drawn. */
    if (s->sink == cross_send) {
        uam_cross_wire *last = s->ctx;
        while (last->next)
            last = last->next;
        last->next = x;
    } else {
        s->sink = cross_send;
        s->ctx = x;
        s->input = 0;
    }
    /* The receiving end drives the input as an output of its machine would: a wired-OR's
     * driver, a fan-out's, or the input's sink, handed the level now. */
    wire_or *or_to = as_or(in->brick);
    wire_fanout *fan = as_fanout(in->brick);
    if (or_to && !push(&or_to->drivers, &or_to->n, &or_to->cap, &e->rx))
        goto nomem;
    if (fan)
        fan->driver = &e->rx;
    uam_signal_connect(&e->rx, in->sink, in->ctx, in->input);
    return UAM_OK;
nomem:
    uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s: out of memory",
            uam_line_world_path(o, a, sizeof(a)), uam_line_world_path(in, b, sizeof(b)));
    return UAM_ERR_NOMEM;
}

static void cross_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const uam_cross_wire *x = as_cross(b);
    char text[512], a[200], c[200];
    size_t flight = 0;
    const uam_cross_inbox *ib = x->end ? x->inbox : NULL;
    for (size_t i = 0; ib && i < ib->n; i++)
        flight += ib->q[ib->head + i].end == x->end->index;
    snprintf(text, sizeof(text), "%s -> %s, latency %llu ps, out %d, in %d, %zu in flight, "
             "%llu sent", uam_line_world_path(x->out, a, sizeof(a)),
             uam_line_world_path(x->in, c, sizeof(c)), (unsigned long long)x->latency_ps,
             uam_line_level(x->out), x->end ? x->end->rx.level : 0, flight,
             (unsigned long long)x->changes);
    line(ctx, text);
}

uint64_t uam_machine_cross_late(const uam_machine *m)
{
    return m && m->cross_in ? m->cross_in->late : 0;
}

uint64_t uam_line_latency(const uam_line *out, const uam_line *in)
{
    const uam_machine *home = out ? out->brick->machine : NULL;
    for (uint32_t k = 0; home && in && k < home->n_joins; k++) {
        const uam_join *j = &home->joins[k];
        if (j->kind == UAM_JOIN_LINE && j->out == out && j->in == in)
            return j->cross ? j->cross->latency_ps : 0;
    }
    return 0;
}

uam_status uam_cross_wire_place(uam_line *out, uam_line *in, uint64_t latency_ps,
                                uam_cross_wire **made)
{
    uam_machine *m = out->brick->machine;
    char name[200];
    snprintf(name, sizeof(name), "%s.%s", out->brick->name ? out->brick->name : "", out->name);
    const size_t len = strlen(name);
    for (unsigned k = 2; uam_machine_find(m, name) && k < 1000000; k++)
        snprintf(name + len, sizeof(name) - len, ".%u", k);
    uam_cross_wire *x = calloc(1, sizeof(*x));
    char *nm = strdup(name);
    if (!x || !nm) {
        free(x);
        free(nm);
        return UAM_ERR_NOMEM;
    }
    x->brick.type = &cross_type;
    x->brick.name = nm;
    x->out = out;
    x->in = in;
    x->latency_ps = latency_ps;
    uam_status st = uam_machine_place_brick(m, &x->brick);
    if (st != UAM_OK) {
        free(nm);
        free(x);
        return st;
    }
    *made = x;
    return UAM_OK;
}

void uam_world_cross_cut(uam_world *w)
{
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            uam_cross_wire *x = m->joins[k].cross;
            if (!x)
                continue;
            if (x->from && x->from->sink == cross_send) {
                x->from->sink = NULL;
                x->from->ctx = NULL;
            }
            if (x->end)
                x->end->wire = NULL;
            x->from = NULL;
            x->end = NULL;
            x->inbox = NULL;
            x->next = NULL;
            x->xin = NULL;
        }
    }
}

void uam_machine_cross_fini(uam_machine *m)
{
    uam_cross_inbox *ib = m->cross_in;
    if (!ib)
        return;
    uam_clock_cancel(&m->clock, &ib->t);
    for (uint32_t i = 0; i < ib->n_ends; i++)
        free(ib->ends[i]);
    free(ib->ends);
    free(ib->q);
    free(ib);
    m->cross_in = NULL;
}

bool uam_brick_cross_wired(const uam_brick *b)
{
    const uam_world *w = b && b->machine ? b->machine->world : NULL;
    for (unsigned i = 0; w && i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++)
            if (m->joins[k].cross && (m->joins[k].out->brick == b || m->joins[k].in->brick == b))
                return true;
    }
    return false;
}

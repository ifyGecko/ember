/*
 * input_script.c - The scripted input file (uam/input.h): input events at virtual times or
 * after a pattern a console printed, one step a line, written as a console's script:FILE
 * is (the lines, the escapes and the pattern matcher are script_text.c's).
 *
 * A script is a list of steps: an expect (a pattern), a wait (a time, a frame, a place of the
 * guest's run, a condition looked at from time to time: wait_core.h), and an entry (the
 * events of event lines one after another). It begins when its stream is taken and not held
 * (input.c calls its poll op), then goes on as far as it can: an entry enters what the queue
 * takes, a time or a frame arms the script's timer (a timer of the taking machine's clock,
 * which a snapshot keeps), an expect waits for the watched console's output (a tap on it,
 * inside the guest's write), an `on` for its rule to count its arrivals, which then arms the
 * timer for the next tick, and a poll's timer looks at its condition. Its place, while it has
 * begun and not ended, is the taking machine's state (the record "backend/NAME",
 * uam/backend.h).
 *
 * What an `on` or a poll names is the taking machine's, so those are read once there is one
 * (script_ready): by uam_input_script_check, or as the script begins. The rules of every `on`
 * stand from then until the last of them has passed, whatever step the script is on, and
 * count only for the current one: what is translated does not depend on the place.
 */
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/input.h"
#include "uam/machine.h"
#include "uam/state.h"
#include "../machine/wait_core.h"
#include "uam/world.h"

#include "script_text.h"

/* (the numbers are in the script's digest: a new kind goes last) */
typedef enum step_kind {
    STEP_EXPECT, STEP_WAIT, STEP_AT, STEP_ENTRY, STEP_FRAME, STEP_FRAMES, STEP_ON, STEP_POLL
} step_kind;

typedef struct step {
    step_kind        kind;
    size_t           line;   /* the script's line (an entry's first) */
    /* an expect's pattern */
    uint8_t         *data;
    size_t           len;
    uint32_t        *fail;
    /* a wait: its words, an on's rule in the script's set, a poll's condition (both once read
     * in the taking machine) */
    uam_wait_words   w;
    int              rule;
    uam_wait_cond   *cond;
    /* an entry's events */
    uam_input_event *ev;
    size_t           n_ev;
} step;

typedef struct script_in {
    uam_input    in;          /* first member: the stream */
    step        *steps;
    size_t       n_steps;
    uint64_t     digest;      /* of the steps (backend.h's `digest` op) */
    char        *origin;      /* the file or the caller's name, for the warning at the end */
    /* the place */
    bool         started;     /* begun: taken, released */
    size_t       cur;         /* the step it is on (n_steps: ended) */
    size_t       off;         /* an entry's events entered, an expect's bytes matched, an on's
                               * arrivals counted */
    bool         waiting;     /* a wait's timer armed (or its end due, restored) */
    uint64_t     due;         /* that time, on the taking machine's clock */
    uam_timer    t;
    /* the console an expect watches */
    uam_chardev *cd;
    int          tap;
    /* what its waits name in the taking machine */
    size_t       n_virt;      /* its ons on a virtual range: each one's pieces are its place's */
    bool         named;       /* it has an on or a poll */
    bool         ready;       /* ... and they have been read */
    bool         refused;     /* it could not begin: said once */
    bool         keep;        /* a restore put the rules back: they stand from then on (a
                               * fuzz run restores into the script again and again) */
    uam_wait_rules  *rules;   /* the ons', NULL: none */
    uam_wait_pieces *at;      /* a restored place's, for the rules to stand at; NULL: none */
} script_in;

/* ---- the run --------------------------------------------------------------------------------- */

static uam_machine *taking_machine(const script_in *s)
{
    const uam_brick *by = uam_backend_taker(&s->in.backend);
    return by ? by->machine : NULL;
}

static bool has_on(const script_in *s, size_t from)
{
    for (size_t i = from; i < s->n_steps; i++)
        if (s->steps[i].kind == STEP_ON)
            return true;
    return false;
}

static void at_free(script_in *s)
{
    for (size_t k = 0; s->at && k < s->n_virt; k++)
        free(s->at[k].p);
    free(s->at);
    s->at = NULL;
}

static uam_hook_action script_reached(void *ctx);

/* What the steps' waits name read in machine m, and the ons' rules standing in it if the
 * script still comes to one. false: the line that says why not in why. */
static bool script_ready(script_in *s, uam_machine *m, char *why, size_t n)
{
    char what[500];
    size_t line = 0;
    for (size_t i = 0; i < s->n_steps; i++)
        if (!uam_wait_fits(&s->steps[i].w, m, what, sizeof(what))) {
            snprintf(why, n, "%s:%zu: %s", s->origin, s->steps[i].line, what);
            return false;
        }
    if (!s->named)
        return true;
    if (!s->ready) {
        if (has_on(s, 0) && !s->rules
            && !(s->rules = uam_wait_rules_new(m, script_reached, s))) {
            snprintf(why, n, "%s: out of memory", s->origin);
            return false;
        }
        for (size_t i = 0; i < s->n_steps; i++) {
            step *st = &s->steps[i];
            bool ok = true;
            if (st->kind == STEP_ON && st->rule < 0)
                ok = (st->rule = uam_wait_rules_add(s->rules, st->w.text, what, sizeof(what))) >= 0;
            else if (st->kind == STEP_POLL && !st->cond)
                ok = (st->cond = uam_wait_cond_new(m, st->w.text, what, sizeof(what))) != NULL;
            if (!ok) {
                snprintf(why, n, "%s:%zu: %s: %s", s->origin, st->line,
                         st->kind == STEP_ON ? "on" : "poll", what);
                return false;
            }
        }
        s->ready = true;
    }
    int bad = -1;
    if (has_on(s, s->cur) && (s->at || !uam_wait_rules_standing(s->rules))
        && !uam_wait_rules_stand(s->rules, s->at, s->n_virt, &bad, what, sizeof(what))) {
        for (size_t i = 0; i < s->n_steps; i++)
            if (s->steps[i].kind == STEP_ON && s->steps[i].rule == bad)
                line = s->steps[i].line;
        snprintf(why, n, "%s:%zu: on: %s", s->origin, line, what);
        return false;
    }
    at_free(s);
    return true;
}

/* The rule that counts is the current step's. */
static void script_watch(script_in *s)
{
    const step *st = s->started && s->cur < s->n_steps ? &s->steps[s->cur] : NULL;
    uam_wait_rules_watch(s->rules, st && st->kind == STEP_ON && !s->waiting ? st->rule : -1);
}

static void script_arm(script_in *s, uam_clock *clock, uint64_t due)
{
    s->due = due;
    s->waiting = true;
    uam_clock_arm(clock, &s->t, due);
}

/* Go on from the step it is on, as far as it can: entries entered (as much as the queue
 * takes), times passed or armed, an expect waited for. */
static void script_go(script_in *s)
{
    uam_machine *m = taking_machine(s);
    if (!s->started || s->in.held || !m)
        return;
    uam_clock *clock = uam_machine_clock(m);
    while (s->cur < s->n_steps) {
        const step *st = &s->steps[s->cur];
        switch (st->kind) {
        case STEP_ENTRY: {
            const size_t got = uam_input_push(&s->in, st->ev + s->off, st->n_ev - s->off);
            s->off += got;
            if (s->off < st->n_ev)
                return;   /* the queue is full: the rest when the frontend takes some */
            break;
        }
        case STEP_WAIT:
        case STEP_AT:
        case STEP_FRAME:
        case STEP_FRAMES:
        case STEP_POLL: {
            if (s->waiting)
                return;   /* its timer is armed */
            const uint64_t due = uam_wait_due(&st->w, m);
            if (due > uam_clock_now(clock)) {
                script_arm(s, clock, due);
                return;
            }
            break;   /* a time past: at once */
        }
        case STEP_ON:
            script_watch(s);
            return;   /* its rule moves it on */
        case STEP_EXPECT:
            if (st->len)
                return;   /* the console's output moves it on */
            break;
        }
        s->cur++;
        s->off = 0;
    }
}

/* The current on's place was reached: its last arrival arms the timer for the next tick. */
static uam_hook_action script_reached(void *ctx)
{
    script_in *s = ctx;
    uam_machine *m = taking_machine(s);
    const step *st = &s->steps[s->cur];
    if (s->in.held || !m || ++s->off < st->w.value)
        return UAM_HOOK_CONTINUE;
    uam_clock *clock = uam_machine_clock(m);
    script_arm(s, clock, uam_clock_now(clock) + 1);
    script_watch(s);
    return UAM_HOOK_CONTINUE;
}

static void script_fire(void *ctx)
{
    script_in *s = ctx;
    const step *st = &s->steps[s->cur];
    uam_machine *m = taking_machine(s);
    if (st->kind == STEP_POLL) {
        char what[80];
        snprintf(what, sizeof(what), "/%s, line %zu: poll", s->in.backend.brick.name, st->line);
        if (!st->cond || !uam_wait_cond_true(st->cond, what)) {
            script_arm(s, uam_machine_clock(m), uam_wait_next_look(&st->w, m, s->due));
            return;
        }
    }
    s->waiting = false;
    s->cur++;
    s->off = 0;
    /* The last on has passed: its rules cost nothing more. */
    if (st->kind == STEP_ON && !s->keep && !has_on(s, s->cur))
        uam_wait_rules_lift(s->rules);
    script_go(s);
}

/* The watched console's output: an expect moves on when its pattern is printed. */
static void script_tap(void *ctx, const uint8_t *p, size_t len)
{
    script_in *s = ctx;
    if (!s->started || s->in.held)
        return;
    const uam_brick *by = uam_backend_taker(&s->cd->backend);
    if (!by || by->machine != taking_machine(s))
        return;   /* another machine's console: not watched (input.h) */
    for (size_t i = 0; i < len; i++) {
        if (s->cur >= s->n_steps || s->steps[s->cur].kind != STEP_EXPECT)
            return;   /* ended, or an entry, a time still waiting */
        const step *st = &s->steps[s->cur];
        s->off = script_match_step(st->data, st->fail, s->off, p[i]);
        if (s->off == st->len) {
            s->cur++;
            s->off = 0;
            script_go(s);
        }
    }
}

/* input.c: taken and not held (it begins), or the frontend took some (it goes on). */
static void script_poll(uam_input *in)
{
    script_in *s = (script_in *)(void *)in;
    uam_machine *m = taking_machine(s);
    if (s->in.held || !m || s->refused)
        return;
    if (!s->started) {
        char why[700];
        if (!script_ready(s, m, why, sizeof(why))) {
            uam_log(UAM_LOG_ERROR, "input", "/%s: the script does not begin: %s",
                    in->backend.brick.name, why);
            s->refused = true;
            return;
        }
    }
    s->started = true;
    script_go(s);
}

/* A restore of the taking machine: the place left as it was (no record of it), a wait's
 * timer, cancelled with every timer, is armed again, for its end or now. A place restored
 * takes its rules back, where they are not standing as they were. */
static void script_restored(uam_input *in, bool placed)
{
    script_in *s = (script_in *)(void *)in;
    uam_machine *m = taking_machine(s);
    if (m && s->started && s->named && s->cur < s->n_steps) {
        char why[700];
        const bool stood = uam_wait_rules_standing(s->rules);
        if (!script_ready(s, m, why, sizeof(why)))
            uam_log(UAM_LOG_ERROR, "input", "/%s: the script goes on without its waits: %s",
                    in->backend.brick.name, why);
        s->keep |= !stood && uam_wait_rules_standing(s->rules);
        script_watch(s);
    }
    if (placed || !s->waiting || !m)
        return;
    uam_clock *clock = uam_machine_clock(m);
    const uint64_t now = uam_clock_now(clock);
    uam_clock_arm(clock, &s->t, s->due > now ? s->due : now);
}

/* ---- the place --------------------------------------------------------------------------- */

/* Begun and not ended: the step, how much of it, a wait's end, where in memory each on of a
 * virtual range looks (what the hart maps there may have changed since) and the timer (input.h). A
 * script that has begun holds its place from its first step: its first wait's timer is
 * the machine's from then. */
static bool script_midway(const uam_backend *be)
{
    const script_in *s = (const script_in *)(const void *)be;
    return s->started && s->cur < s->n_steps;
}

static void script_save_place(const uam_backend *be, uam_state_writer *w)
{
    const script_in *s = (const script_in *)(const void *)be;
    uam_state_put_u64(w, s->digest);
    uam_state_put_u32(w, (uint32_t)s->cur);
    uam_state_put_u64(w, s->off);
    uam_state_put_bool(w, s->waiting);
    uam_state_put_u64(w, s->due);
    /* No pieces once the last on has passed, whether its rules still stand (keep) or not: the
     * record is of the script, not of how it came here. */
    const bool live = has_on(s, s->cur);
    for (size_t k = 0; k < s->n_virt; k++) {
        uam_wait_pieces at = { 0 };
        if (live)   /* (no memory: none, armed anew) */
            (void)uam_wait_rules_pieces(s->rules, k, &at);
        uam_state_put_u32(w, at.p ? at.n : 0);
        for (uint32_t i = 0; at.p && i < at.n; i++) {
            uam_state_put_u64(w, at.p[i].pa);
            uam_state_put_u64(w, at.p[i].len);
            uam_state_put_u64(w, at.p[i].off);
        }
        free(at.p);
    }
    uam_state_put_timer(w, &s->t);   /* last: a check reads no further (snapshot.c) */
}

/* The pieces of the k-th on of a virtual range; false: none could be read. */
static bool pieces_read(uam_state_reader *r, uam_wait_pieces *at)
{
    const uint32_t n = uam_state_get_u32(r);
    at->n = 0;
    at->p = NULL;
    for (uint32_t i = 0; i < n && uam_state_ok(r); i++) {
        if (!(i & (i - 1))) {   /* grown at 0, 1, 2, 4, ...: never by what a file claims */
            uam_wait_piece *np = realloc(at->p, (i ? 2 * (size_t)i : 1) * sizeof(*np));
            if (!np)
                return false;
            at->p = np;
        }
        at->p[i].pa = uam_state_get_u64(r);
        at->p[i].len = uam_state_get_u64(r);
        at->p[i].off = uam_state_get_u64(r);
        at->n = i + 1;
    }
    return uam_state_ok(r);
}

/* What `off` counts to in step st. */
static uint64_t off_max(const step *st)
{
    return st->kind == STEP_ENTRY ? st->n_ev : st->kind == STEP_EXPECT ? st->len
           : st->kind == STEP_ON ? st->w.value : 0;
}

static bool script_restore_place(uam_backend *be, uam_state_reader *r, bool apply, char *why,
                                 size_t n)
{
    script_in *s = (script_in *)(void *)be;
    const uint64_t digest = uam_state_get_u64(r);
    const uint32_t cur = uam_state_get_u32(r);
    const uint64_t off = uam_state_get_u64(r);
    const bool waiting = uam_state_get_bool(r);
    const uint64_t due = uam_state_get_u64(r);
    if (!uam_state_ok(r))
        return true;   /* the reader names what is wrong */
    const step *st = cur < s->n_steps ? &s->steps[cur] : NULL;
    if (digest != s->digest || !st || off > off_max(st)
        || (st->kind == STEP_ON && waiting != (off == st->w.value))
        || (waiting && (st->kind == STEP_ENTRY || st->kind == STEP_EXPECT))) {
        snprintf(why, n, "the snapshot is at step %u of another script", cur + 1);
        return false;
    }
    uam_wait_pieces *at = s->n_virt ? calloc(s->n_virt, sizeof(*at)) : NULL;
    bool got = !s->n_virt || at;
    for (size_t k = 0; got && k < s->n_virt; k++)
        got = pieces_read(r, &at[k]);
    if (got && apply) {
        at_free(s);
        s->at = at;
    } else {
        for (size_t k = 0; at && k < s->n_virt; k++)
            free(at[k].p);
        free(at);
    }
    if (!got) {
        snprintf(why, n, "out of memory");
        return !uam_state_ok(r);   /* (the reader names what is wrong) */
    }
    if (apply) {
        s->started = true;
        s->cur = cur;
        s->off = (size_t)off;
        s->waiting = waiting;
        s->due = due;
        uam_state_get_timer(r, &s->t);
    }
    return true;
}

static uint64_t script_digest(const uam_backend *be)
{
    return ((const script_in *)(const void *)be)->digest;
}

static void steps_free(step *steps, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(steps[i].data);
        free(steps[i].fail);
        free(steps[i].ev);
        uam_wait_cond_free(steps[i].cond);
        uam_wait_free(&steps[i].w);
    }
    free(steps);
}

/* Steps of a script that began never completed, said when the stream closes (as a console
 * script's input never sent is). */
static void script_destroy(uam_brick *brick)
{
    script_in *s = (script_in *)(void *)brick;
    if (s->t.armed && taking_machine(s))
        uam_clock_cancel(uam_machine_clock(taking_machine(s)), &s->t);
    if (s->cd)
        uam_chardev_remove_tap(s->cd, s->tap);
    uam_wait_rules_free(s->rules, taking_machine(s) != NULL);
    at_free(s);
    if (s->started && s->cur < s->n_steps) {
        size_t events = 0;
        for (size_t i = s->cur; i < s->n_steps; i++)
            events += s->steps[i].kind == STEP_ENTRY ? s->steps[i].n_ev : 0;
        events -= s->steps[s->cur].kind == STEP_ENTRY ? s->off : 0;
        const step *st = &s->steps[s->cur];
        uam_log(UAM_LOG_WARN, "input", "/%s: %zu event(s) never entered, %s (%s:%zu, step %zu "
                "of %zu)", brick->name, events,
                st->kind == STEP_EXPECT ? "waiting for the console's output"
                : st->kind == STEP_ENTRY ? "waiting for room in the queue"
                : st->kind == STEP_ON ? "waiting for a place to be reached"
                : st->kind == STEP_POLL ? "waiting for a condition" : "waiting for a time",
                s->origin, st->line, s->cur + 1, s->n_steps);
    }
    steps_free(s->steps, s->n_steps);
    free(s->origin);
}

static const uam_input_ops script_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "input-script",
                            .destroy = script_destroy },
                 .midway = script_midway, .save_place = script_save_place,
                 .restore_place = script_restore_place, .digest = script_digest },
    .poll = script_poll,
    .restored = script_restored,
};

/* ---- parsing ----------------------------------------------------------------------------- */

typedef struct parse {
    const char *origin;     /* NULL: one line of no script (uam_input_parse): no "FILE:LINE: " */
    char       *why;
    size_t      nwhy;
    step       *steps;
    size_t      n, cap;
    bool        in_entry;   /* the last step is an entry event lines still add to */
    uint8_t     device;
    /* uam_input_parse: events go here instead, at most max */
    uam_input_event *out;
    size_t      n_out, max;
} parse;

static bool refuse(parse *p, size_t line, const char *fmt, ...)
{
    char what[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(what, sizeof(what), fmt, ap);
    va_end(ap);
    if (p->origin)
        snprintf(p->why, p->nwhy, "%s:%zu: %s", p->origin, line, what);
    else
        snprintf(p->why, p->nwhy, "%s", what);
    return false;
}

static step *new_step(parse *p, step_kind kind, size_t line)
{
    if (p->n == p->cap) {
        size_t cap = p->cap ? 2 * p->cap : 16;
        step *ns = realloc(p->steps, cap * sizeof(*ns));
        if (!ns)
            return NULL;
        p->steps = ns;
        p->cap = cap;
    }
    step *st = &p->steps[p->n++];
    memset(st, 0, sizeof(*st));
    st->kind = kind;
    st->line = line;
    return st;
}

static bool add_event(parse *p, size_t line, uint8_t kind, uint16_t code, int32_t value)
{
    if (!p->origin) {
        if (p->n_out == p->max)
            return refuse(p, line, "more than %zu events", p->max);
        p->out[p->n_out++] = (uam_input_event){ p->device, kind, code, value };
        return true;
    }
    step *st = p->in_entry ? &p->steps[p->n - 1] : new_step(p, STEP_ENTRY, line);
    if (!st)
        return refuse(p, line, "out of memory");
    p->in_entry = true;
    if (!(st->n_ev & (st->n_ev + 1)) || !st->ev) {   /* grown at 0, 1, 3, 7, ... */
        uam_input_event *nv = realloc(st->ev, (2 * st->n_ev + 2) * sizeof(*nv));
        if (!nv)
            return refuse(p, line, "out of memory");
        st->ev = nv;
    }
    st->ev[st->n_ev++] = (uam_input_event){ p->device, kind, code, value };
    return true;
}

/* A decimal number of the line, *s past it and its spaces; false when there is none, or it
 * is out of [lo, hi]. */
static bool number(const char **s, int64_t lo, int64_t hi, int64_t *out)
{
    const char *q = *s;
    bool neg = false;
    if (lo < 0 && (*q == '-' || *q == '+'))
        neg = *q++ == '-';
    if (*q < '0' || *q > '9')
        return false;
    uint64_t v = 0;
    for (; *q >= '0' && *q <= '9'; q++) {
        if (v > (UINT64_MAX - 9) / 10)
            return false;
        v = v * 10 + (uint64_t)(*q - '0');
    }
    if (*q && *q != ' ')
        return false;
    while (*q == ' ')
        q++;
    if (v > (uint64_t)INT64_MAX)
        return false;
    const int64_t x = neg ? -(int64_t)v : (int64_t)v;
    if (x < lo || x > hi)
        return false;
    *s = q;
    *out = x;
    return true;
}

/* The keys of a down, up or press line, each entered in turn. */
static bool key_list(parse *p, size_t line, const char *text, bool down, bool up)
{
    if (!*text)
        return refuse(p, line, "no key named");
    char name[32];
    while (*text) {
        size_t k = strcspn(text, " ");
        if (!k) {
            text++;
            continue;
        }
        if (k >= sizeof(name))
            k = sizeof(name) - 1;
        memcpy(name, text, k);
        name[k] = 0;
        text += strcspn(text, " ");
        const uam_key key = uam_key_from_name(name);
        if (!key)
            return refuse(p, line, "no key is called '%s'", name);
        if ((down && !add_event(p, line, UAM_INPUT_KEY, (uint16_t)key, 1))
            || (up && !add_event(p, line, UAM_INPUT_KEY, (uint16_t)key, 0)))
            return false;
    }
    return true;
}

/* The key that types character c on a US layout, and whether it is shifted; NONE: none. */
static uam_key char_key(uint8_t c, bool *shift)
{
    static const char plain[] = "'.,-/;=[\\]`";
    static const char shifted[] = "\"><_?:+{|}~";
    static const uam_key keys[] = { UAM_KEY_APOSTROPHE, UAM_KEY_PERIOD, UAM_KEY_COMMA,
                                    UAM_KEY_MINUS, UAM_KEY_SLASH, UAM_KEY_SEMICOLON,
                                    UAM_KEY_EQUAL, UAM_KEY_LEFT_BRACKET, UAM_KEY_BACKSLASH,
                                    UAM_KEY_RIGHT_BRACKET, UAM_KEY_GRAVE };
    static const char digits_shifted[] = ")!@#$%^&*(";
    *shift = false;
    if (c >= 'a' && c <= 'z')
        return (uam_key)(UAM_KEY_A + (c - 'a'));
    if (c >= 'A' && c <= 'Z') {
        *shift = true;
        return (uam_key)(UAM_KEY_A + (c - 'A'));
    }
    if (c >= '0' && c <= '9')
        return (uam_key)(UAM_KEY_0 + (c - '0'));
    switch (c) {
    case ' ':  return UAM_KEY_SPACE;
    case '\n': return UAM_KEY_ENTER;
    case '\t': return UAM_KEY_TAB;
    case 0x08: return UAM_KEY_BACKSPACE;
    case 0x1b: return UAM_KEY_ESCAPE;
    }
    if (!c)
        return UAM_KEY_NONE;
    const char *at;
    if ((at = strchr(plain, c)))
        return keys[at - plain];
    if ((at = strchr(shifted, c))) {
        *shift = true;
        return keys[at - shifted];
    }
    if ((at = strchr(digits_shifted, c))) {
        *shift = true;
        return (uam_key)(UAM_KEY_0 + (at - digits_shifted));
    }
    return UAM_KEY_NONE;
}

static bool type_text(parse *p, size_t line, const char *text)
{
    uint8_t *buf = malloc(strlen(text) + 1);
    if (!buf)
        return refuse(p, line, "out of memory");
    const size_t n = script_unescape(text, buf);
    bool ok = true;
    for (size_t i = 0; ok && i < n; i++) {
        bool shift;
        const uam_key key = char_key(buf[i], &shift);
        if (!key) {
            ok = refuse(p, line, "no key of a US layout types the character 0x%02x", buf[i]);
            break;
        }
        ok = (!shift || add_event(p, line, UAM_INPUT_KEY, UAM_KEY_LEFT_SHIFT, 1))
             && add_event(p, line, UAM_INPUT_KEY, (uint16_t)key, 1)
             && add_event(p, line, UAM_INPUT_KEY, (uint16_t)key, 0)
             && (!shift || add_event(p, line, UAM_INPUT_KEY, UAM_KEY_LEFT_SHIFT, 0));
    }
    free(buf);
    return ok;
}

#define EVENT_WORDS "down, up, press, type, button, click, move, wheel, axis or device"

/* An event line, or a device line: its events added. *is: whether the line is one of these
 * (false: nothing done, and false returned). */
static bool event_line(parse *p, size_t line, const char *text, bool *is)
{
    const char *a;
    int64_t x, y;
    *is = true;
    if ((a = script_word(text, "down")))
        return key_list(p, line, a, true, false);
    if ((a = script_word(text, "up")))
        return key_list(p, line, a, false, true);
    if ((a = script_word(text, "press")))
        return key_list(p, line, a, true, true);
    if ((a = script_word(text, "type")))
        return type_text(p, line, a);
    if ((a = script_word(text, "button"))) {
        if (!number(&a, 0, 65535, &x) || (strcmp(a, "down") && strcmp(a, "up")))
            return refuse(p, line, "expected 'button N down' or 'button N up' (N 0 to 65535)");
        return add_event(p, line, UAM_INPUT_BUTTON, (uint16_t)x, !strcmp(a, "down"));
    }
    if ((a = script_word(text, "click"))) {
        if (!*a)
            return refuse(p, line, "no button named");
        while (*a) {
            if (!number(&a, 0, 65535, &x))
                return refuse(p, line, "expected 'click N...' (N 0 to 65535)");
            if (!add_event(p, line, UAM_INPUT_BUTTON, (uint16_t)x, 1)
                || !add_event(p, line, UAM_INPUT_BUTTON, (uint16_t)x, 0))
                return false;
        }
        return true;
    }
    if ((a = script_word(text, "move"))) {
        if (!number(&a, INT32_MIN, INT32_MAX, &x) || !number(&a, INT32_MIN, INT32_MAX, &y) || *a)
            return refuse(p, line, "expected 'move DX DY' (32-bit numbers)");
        return (!x || add_event(p, line, UAM_INPUT_MOTION, UAM_MOTION_X, (int32_t)x))
               && (!y || add_event(p, line, UAM_INPUT_MOTION, UAM_MOTION_Y, (int32_t)y))
               && ((x || y) || add_event(p, line, UAM_INPUT_MOTION, UAM_MOTION_X, 0));
    }
    if ((a = script_word(text, "wheel"))) {
        if (!number(&a, INT32_MIN, INT32_MAX, &x) || *a)
            return refuse(p, line, "expected 'wheel D' (a 32-bit number)");
        return add_event(p, line, UAM_INPUT_MOTION, UAM_MOTION_WHEEL, (int32_t)x);
    }
    if ((a = script_word(text, "axis"))) {
        if (!number(&a, 0, 65535, &x) || !number(&a, INT32_MIN, INT32_MAX, &y) || *a)
            return refuse(p, line, "expected 'axis N VALUE' (N 0 to 65535, VALUE 32-bit)");
        return add_event(p, line, UAM_INPUT_AXIS, (uint16_t)x, (int32_t)y);
    }
    if ((a = script_word(text, "device"))) {
        if (!number(&a, 0, 255, &x) || *a)
            return refuse(p, line, "expected 'device N' (N 0 to 255)");
        p->device = (uint8_t)x;
        return true;
    }
    *is = false;
    return false;
}

static step_kind step_of(uam_wait_kind k)
{
    switch (k) {
    case UAM_WAIT_AT:     return STEP_AT;
    case UAM_WAIT_FRAME:  return STEP_FRAME;
    case UAM_WAIT_FRAMES: return STEP_FRAMES;
    case UAM_WAIT_ON:     return STEP_ON;
    case UAM_WAIT_POLL:   return STEP_POLL;
    default:              return STEP_WAIT;
    }
}

static bool parse_line(void *ctx, size_t line, char *text)
{
    parse *p = ctx;
    const char *a;
    if ((a = script_word(text, "expect"))) {
        step *st = new_step(p, STEP_EXPECT, line);
        if (!st || !(st->data = malloc(strlen(a) + 1)))
            return refuse(p, line, "out of memory");
        p->in_entry = false;
        st->len = script_unescape(a, st->data);
        if (st->len && !(st->fail = script_match_table(st->data, st->len)))
            return refuse(p, line, "out of memory");
        return true;
    }
    char why[300];
    uam_wait_words w;
    bool is;
    bool ok = uam_wait_parse(&w, text, &is, why, sizeof(why));
    if (is) {
        step *st = ok ? new_step(p, step_of(w.kind), line) : NULL;
        if (!st)
            return refuse(p, line, "%s", ok ? "out of memory" : why);
        p->in_entry = false;
        st->w = w;
        st->rule = -1;
        return true;
    }
    ok = event_line(p, line, text, &is);
    if (is)
        return ok;
    return refuse(p, line, "expected expect, wait, at, frame, on, poll, " EVENT_WORDS ", then a space and "
                  "its text");
}

uam_status uam_input_parse(const char *line, uint8_t *device, uam_input_event *ev, size_t max,
                           size_t *n, char *why, size_t nwhy)
{
    char dummy[8];
    if (n)
        *n = 0;
    if (!line || (!ev && max))
        return UAM_ERR_INVALID;
    parse p = { .why = why && nwhy ? why : dummy, .nwhy = why && nwhy ? nwhy : sizeof(dummy),
                .device = device ? *device : 0, .out = ev, .max = max };
    p.why[0] = 0;
    bool is;
    const bool ok = event_line(&p, 0, line, &is);
    if (!is)
        refuse(&p, 0, "expected " EVENT_WORDS ", then a space and its text, not '%.60s'", line);
    if (!ok)
        return UAM_ERR_INVALID;
    if (device)
        *device = p.device;
    if (n)
        *n = p.n_out;
    return UAM_OK;
}

/* FNV-1a over the steps: their count, and each one's kind and contents. */
static uint64_t steps_digest(const step *steps, size_t n)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
#define MIX(v) (h = (h ^ (uint64_t)(v)) * UINT64_C(0x100000001b3))
    MIX(n);
    for (size_t i = 0; i < n; i++) {
        const step *st = &steps[i];
        MIX(st->kind);
        switch (st->kind) {
        case STEP_EXPECT:
            MIX(st->len);
            for (size_t k = 0; k < st->len; k++)
                MIX(st->data[k]);
            break;
        case STEP_WAIT:
        case STEP_AT:
            MIX(st->w.value);
            MIX(st->w.unit);
            break;
        case STEP_FRAME:
        case STEP_FRAMES:
            MIX(st->w.value);
            break;
        case STEP_ON:
        case STEP_POLL:
            MIX(st->w.value);
            MIX(st->w.unit);
            for (const char *c = st->w.text; *c; c++)
                MIX((uint8_t)*c);
            break;
        case STEP_ENTRY:
            MIX(st->n_ev);
            for (size_t k = 0; k < st->n_ev; k++) {
                uint8_t e[UAM_INPUT_EVENT_SIZE];
                uam_input_encode(&st->ev[k], 1, e);
                for (size_t j = 0; j < sizeof(e); j++)
                    MIX(e[j]);
            }
            break;
        }
    }
#undef MIX
    return h;
}

uam_input *uam_input_script_create(uam_world *w, const char *name, const char *text,
                                   size_t len, const char *origin, char *why, size_t n)
{
    char dummy[300];   /* no buffer of the caller's: the refusal is logged */
    if (!why || !n) {
        why = dummy;
        n = sizeof(dummy);
    }
    why[0] = 0;
    origin = origin ? origin : "script";
    parse p = { .origin = origin, .why = why, .nwhy = n };
    if (!text || !script_lines(text, len, parse_line, &p)) {
        if (!why[0])
            snprintf(why, n, "%s: out of memory", origin);
        if (why == dummy)
            uam_log(UAM_LOG_ERROR, "input", "%s", p.why);
        steps_free(p.steps, p.n);
        return NULL;
    }
    script_in *s = uam_input_new(w, name, sizeof(*s), &script_ops);
    char *org = s ? strdup(origin) : NULL;
    if (!s || !org) {
        snprintf(why, n, "/%s: cannot be opened (logged)", name ? name : "");
        steps_free(p.steps, p.n);
        if (s) {
            s->cur = s->n_steps;   /* nothing waiting: no warning */
            uam_backend_close(&s->in.backend);
        }
        return NULL;
    }
    s->steps = p.steps;
    s->n_steps = p.n;
    s->origin = org;
    s->digest = steps_digest(s->steps, s->n_steps);
    s->tap = -1;
    for (size_t i = 0; i < s->n_steps; i++) {
        s->named |= s->steps[i].kind == STEP_ON || s->steps[i].kind == STEP_POLL;
        s->n_virt += s->steps[i].w.virt;
    }
    uam_timer_init(&s->t, script_fire, s);
    return &s->in;
}

uam_input *uam_input_script_open(uam_world *w, const char *name, const char *path, char *why,
                                 size_t n)
{
    char *text;
    size_t len;
    if (!path || !script_read_file(path, &text, &len)) {
        if (why && n)
            snprintf(why, n, "%s: cannot be read (%s)", path ? path : "", strerror(errno));
        else
            uam_log(UAM_LOG_ERROR, "input", "%s: cannot be read (%s)", path ? path : "",
                    strerror(errno));
        return NULL;
    }
    uam_input *in = uam_input_script_create(w, name, text, len, path, why, n);
    free(text);
    return in;
}

static bool is_script(const uam_input *in)
{
    return in && in->ops == &script_ops;
}

uam_status uam_input_script_watch(uam_input *in, uam_chardev *cd)
{
    script_in *s = (script_in *)(void *)in;
    const char *why = NULL;
    if (!is_script(in))
        why = "not a scripted input file";
    else if (s->started || s->cd)
        why = s->started ? "the script has begun" : "it watches a console already";
    else if (!cd) {
        for (size_t i = 0; i < s->n_steps && !why; i++)
            if (s->steps[i].kind == STEP_EXPECT && s->steps[i].len)
                why = "no console, and the script has an expect step";
        if (!why)
            return UAM_OK;
    } else {
        /* The console is closed after the stream (the last opened first): its tap is let
         * go of first. */
        bool before = false;
        for (uam_brick *b = uam_world_next(uam_backend_world(&in->backend), NULL);
             b && b != &in->backend.brick; b = uam_world_next(uam_backend_world(&in->backend), b))
            before |= b == &cd->backend.brick;
        if (!before)
            why = "the console was not opened before the input stream";
    }
    if (why) {
        uam_log(UAM_LOG_ERROR, "input", "/%s: watching %s%s: %s",
                in ? in->backend.brick.name : "?", cd ? "/" : "no console",
                cd ? cd->backend.brick.name : "", why);
        return UAM_ERR_INVALID;
    }
    s->tap = uam_chardev_add_tap(cd, script_tap, s);
    if (s->tap < 0)
        return UAM_ERR_NOMEM;
    s->cd = cd;
    return UAM_OK;
}

bool uam_input_script_check(uam_input *in, char *why, size_t n)
{
    script_in *s = (script_in *)(void *)in;
    char own[700];
    const bool tell = !why || !n;
    if (tell) {
        why = own;
        n = sizeof(own);
    }
    why[0] = 0;
    uam_machine *m = is_script(in) ? taking_machine(s) : NULL;
    if (!is_script(in))
        snprintf(why, n, "/%s: not a scripted input file", in ? in->backend.brick.name : "?");
    else if (!m || !uam_world_sealed(uam_backend_world(&in->backend)))
        snprintf(why, n, "/%s: no device of a machine takes it yet", in->backend.brick.name);
    else if (script_ready(s, m, why, n)) {
        s->refused = false;
        script_watch(s);
        return true;
    }
    if (tell)
        uam_log(UAM_LOG_ERROR, "input", "%s", why);
    return false;
}

size_t uam_input_script_left(const uam_input *in)
{
    const script_in *s = (const script_in *)(const void *)in;
    return is_script(in) ? s->n_steps - s->cur : 0;
}

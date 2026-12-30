/*
 * input_script.c - The scripted input file (uam/input.h): input events at virtual times or
 * after a pattern a console printed, one step a line, written as a console's script:FILE
 * is (the lines, the escapes and the pattern matcher are script_text.c's).
 *
 * A script is a list of steps: an expect (a pattern), a wait or an at (a time), and an
 * entry (the events of event lines one after another). It begins when its stream is taken
 * and not held (input.c calls its poll op), then goes on as far as it can: an entry enters
 * what the queue takes, a time arms the script's timer (a timer of the taking machine's
 * clock, which a snapshot keeps), an expect waits for the watched console's output (a tap
 * on it, inside the guest's write). Its place, while it has begun and not ended, is the
 * taking machine's state (the record "backend/NAME", uam/backend.h).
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
#include "uam/world.h"

#include "script_text.h"

typedef enum step_kind { STEP_EXPECT, STEP_WAIT, STEP_AT, STEP_ENTRY } step_kind;

/* A time's unit: ticks, or what one of the unit is in nanoseconds. */
enum { UNIT_TICKS = 0, UNIT_NS = 1, UNIT_US = 1000, UNIT_MS = 1000000, UNIT_S = 1000000000 };

typedef struct step {
    step_kind        kind;
    size_t           line;   /* the script's line (an entry's first) */
    /* an expect's pattern */
    uint8_t         *data;
    size_t           len;
    uint32_t        *fail;
    /* a time: its value and unit */
    uint64_t         value;
    uint32_t         unit;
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
    size_t       off;         /* an entry's events entered, an expect's bytes matched */
    bool         waiting;     /* a time step's timer armed (or its end due, restored) */
    uint64_t     due;         /* that time, on the taking machine's clock */
    uam_timer    t;
    /* the console an expect watches */
    uam_chardev *cd;
    int          tap;
} script_in;

/* ---- the run --------------------------------------------------------------------------------- */

static uam_machine *taking_machine(const script_in *s)
{
    const uam_brick *by = uam_backend_taker(&s->in.backend);
    return by ? by->machine : NULL;
}

/* A time step's value in the taking machine's ticks (rounded up; saturated at the horizon). */
static uint64_t ticks_of(const step *st, uam_clock *clock)
{
    if (st->unit == UNIT_TICKS)
        return st->value < UAM_SCHED_TIME_MAX ? st->value : UAM_SCHED_TIME_MAX;
    /* ns (below 2^92) = q seconds and r ns: q * hz + r * hz / 1e9 rounded up, each in 128
     * bits */
    const unsigned __int128 ns = (unsigned __int128)st->value * st->unit;
    const unsigned __int128 hz = uam_clock_hz(clock);
    const unsigned __int128 q = ns / 1000000000u, r = ns % 1000000000u;
    const unsigned __int128 t = q * hz + (r * hz + 999999999u) / 1000000000u;
    return t < UAM_SCHED_TIME_MAX ? (uint64_t)t : UAM_SCHED_TIME_MAX;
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
        case STEP_AT: {
            if (s->waiting)
                return;   /* its timer is armed */
            const uint64_t now = uam_clock_now(clock);
            uint64_t due = ticks_of(st, clock);
            if (st->kind == STEP_WAIT)
                due = due > UAM_SCHED_TIME_MAX - now ? UAM_SCHED_TIME_MAX : now + due;
            if (due > now) {
                s->due = due;
                s->waiting = true;
                uam_clock_arm(clock, &s->t, due);
                return;
            }
            break;   /* a time past: at once */
        }
        case STEP_EXPECT:
            if (st->len)
                return;   /* the console's output moves it on */
            break;
        }
        s->cur++;
        s->off = 0;
    }
}

static void script_fire(void *ctx)
{
    script_in *s = ctx;
    s->waiting = false;
    s->cur++;
    s->off = 0;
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
    if (s->in.held || !m)
        return;
    s->started = true;
    script_go(s);
}

/* A restore of the taking machine: the place left as it was (no record of it), a wait's
 * timer, cancelled with every timer, is armed again, for its end or now. */
static void script_restored(uam_input *in, bool placed)
{
    script_in *s = (script_in *)(void *)in;
    uam_machine *m = taking_machine(s);
    if (placed || !s->waiting || !m)
        return;
    uam_clock *clock = uam_machine_clock(m);
    const uint64_t now = uam_clock_now(clock);
    uam_clock_arm(clock, &s->t, s->due > now ? s->due : now);
}

/* ---- the place --------------------------------------------------------------------------- */

/* Begun and not ended: the step, how much of it, a time's end and the timer (input.h). A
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
    uam_state_put_timer(w, &s->t);   /* last: a check reads no further (snapshot.c) */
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
    if (digest != s->digest || !st
        || off > (st->kind == STEP_ENTRY ? st->n_ev : st->kind == STEP_EXPECT ? st->len : 0)
        || (waiting && st->kind != STEP_WAIT && st->kind != STEP_AT)) {
        snprintf(why, n, "the snapshot is at step %u of another script", cur + 1);
        return false;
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

/* Steps of a script that began never completed, said when the stream closes (as a console
 * script's input never sent is). */
static void script_destroy(uam_brick *brick)
{
    script_in *s = (script_in *)(void *)brick;
    if (s->t.armed && taking_machine(s))
        uam_clock_cancel(uam_machine_clock(taking_machine(s)), &s->t);
    if (s->cd)
        uam_chardev_remove_tap(s->cd, s->tap);
    if (s->started && s->cur < s->n_steps) {
        size_t events = 0;
        for (size_t i = s->cur; i < s->n_steps; i++)
            events += s->steps[i].kind == STEP_ENTRY ? s->steps[i].n_ev : 0;
        events -= s->steps[s->cur].kind == STEP_ENTRY ? s->off : 0;
        const step *st = &s->steps[s->cur];
        uam_log(UAM_LOG_WARN, "input", "/%s: %zu event(s) never entered, %s (%s:%zu, step %zu "
                "of %zu)", brick->name, events,
                st->kind == STEP_EXPECT ? "waiting for the console's output"
                : st->kind == STEP_ENTRY ? "waiting for room in the queue" : "waiting for a time",
                s->origin, st->line, s->cur + 1, s->n_steps);
    }
    for (size_t i = 0; i < s->n_steps; i++) {
        free(s->steps[i].data);
        free(s->steps[i].fail);
        free(s->steps[i].ev);
    }
    free(s->steps);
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

/* TIME: N, or N then ns, us, ms or s, with or without a space. */
static bool parse_time(parse *p, size_t line, const char *text, step *st)
{
    const char *q = text;
    uint64_t v = 0;
    if (*q < '0' || *q > '9')
        return refuse(p, line, "a time is N (ticks) or N followed by ns, us, ms or s");
    for (; *q >= '0' && *q <= '9'; q++) {
        v = v * 10 + (uint64_t)(*q - '0');
        if (v > UAM_SCHED_TIME_MAX)
            return refuse(p, line, "a time past the horizon (2^62 ticks or units)");
    }
    while (*q == ' ')
        q++;
    static const struct { const char *name; uint32_t unit; } units[] = {
        { "", UNIT_TICKS }, { "ns", UNIT_NS }, { "us", UNIT_US }, { "ms", UNIT_MS },
        { "s", UNIT_S },
    };
    for (size_t i = 0; i < sizeof(units) / sizeof(units[0]); i++)
        if (!strcmp(q, units[i].name)) {
            st->value = v;
            st->unit = units[i].unit;
            return true;
        }
    return refuse(p, line, "a time is N (ticks) or N followed by ns, us, ms or s, not '%s'",
                  text);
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
    if ((a = script_word(text, "wait")) || (a = script_word(text, "at"))) {
        step *st = new_step(p, text[0] == 'w' ? STEP_WAIT : STEP_AT, line);
        if (!st)
            return refuse(p, line, "out of memory");
        p->in_entry = false;
        return parse_time(p, line, a, st);
    }
    bool is;
    const bool ok = event_line(p, line, text, &is);
    if (is)
        return ok;
    return refuse(p, line, "expected expect, wait, at, " EVENT_WORDS ", then a space and "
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
            MIX(st->value);
            MIX(st->unit);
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

static void steps_free(step *steps, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        free(steps[i].data);
        free(steps[i].fail);
        free(steps[i].ev);
    }
    free(steps);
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

size_t uam_input_script_left(const uam_input *in)
{
    const script_in *s = (const script_in *)(const void *)in;
    return is_script(in) ? s->n_steps - s->cur : 0;
}

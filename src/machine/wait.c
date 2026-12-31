/*
 * wait.c - The waits of a scripted input file, of a program and of the monitor (uam/wait.h,
 * wait_core.h; REDESIGN 26.6): their words, the ticks they pass at, and a run until one does.
 *
 * A run is paused at the wait's tick by its time limit. A timer would do in a world of one hart,
 * but an armed timer ends the turns of harts in rounds, and a recording's replay has no such
 * timer: the pause of a time limit is nothing to the guest (REDESIGN 19.9). A script's waits
 * are the guest's run itself, and use its ordinary timers (input_script.c).
 */
#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"
#include "uam/wait.h"
#include "wait_core.h"

static bool no(char *why, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool no(char *why, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, n, fmt, ap);
    va_end(ap);
    return false;
}

/* ---- the words ------------------------------------------------------------------------------ */

#define A_TIME "a time is N (ticks) or N followed by ns, us, ms or s"

/* What follows the word `kw` and a blank ("": nothing does); NULL: another word. */
static const char *after(const char *line, const char *kw)
{
    const size_t n = strlen(kw);
    return strncmp(line, kw, n) ? NULL : line[n] == ' ' ? line + n + 1 : line[n] ? NULL : line + n;
}

/* Digits at *s, *s past them; false: none, or a number past the horizon. */
static bool digits(const char **s, uint64_t *v, char *why, size_t n)
{
    const char *q = *s;
    if (!isdigit((unsigned char)*q))
        return no(why, n, A_TIME);
    for (*v = 0; isdigit((unsigned char)*q); q++) {
        *v = *v * 10 + (uint64_t)(*q - '0');
        if (*v > UAM_SCHED_TIME_MAX)
            return no(why, n, "a time past the horizon (2^62 ticks or units)");
    }
    *s = q;
    return true;
}

/* The unit at q (its first k characters); false: none of that name. */
static bool unit_of(const char *q, size_t k, uint32_t *unit)
{
    static const struct { const char *name; uint32_t unit; } units[] = {
        { "", 0 }, { "ns", 1 }, { "us", 1000 }, { "ms", 1000000 }, { "s", 1000000000 },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(units); i++)
        if (strlen(units[i].name) == k && !strncmp(q, units[i].name, k)) {
            *unit = units[i].unit;
            return true;
        }
    return false;
}

/* The whole of `text` as a time, or as "N frames" where frames may be given. */
static bool time_of(uam_wait_words *w, const char *text, bool frames, char *why, size_t n)
{
    const char *q = text;
    if (!digits(&q, &w->value, why, n))
        return false;
    while (*q == ' ')
        q++;
    if (frames && !strcmp(q, "frames")) {
        w->kind = UAM_WAIT_FRAMES;
        return w->value || no(why, n, "frames: at least 1 of them");
    }
    return unit_of(q, strlen(q), &w->unit) || no(why, n, A_TIME ", not '%s'", text);
}

/* A poll's: the time, which may have a blank before its unit, then the condition. */
static bool poll_of(uam_wait_words *w, const char *text, char *why, size_t n)
{
    const char *q = text;
    if (!digits(&q, &w->value, why, n))
        return false;
    size_t k = strcspn(q, " ");
    if (!unit_of(q, k, &w->unit))
        return no(why, n, A_TIME ", not '%.*s'", (int)(q + k - text), text);
    for (q += k; *q == ' '; q++)
        ;
    k = strcspn(q, " ");
    if (!w->unit && k && unit_of(q, k, &w->unit))   /* "1 ms COND" */
        for (q += k; *q == ' '; q++)
            ;
    if (!w->value)
        return no(why, n, "poll: a time of 0 between its looks");
    if (!*q)
        return no(why, n, "poll: expected 'poll TIME [hart=NAME] COND'");
    return (w->text = strdup(q)) || no(why, n, "out of memory");
}

/* The key of "KEY=...", or the first word, of an item: its length. */
static size_t word_len(const char *item, size_t len)
{
    size_t k = 0;
    while (k < len && (isalnum((unsigned char)item[k]) || item[k] == '_'))
        k++;
    return k;
}

/* An on's: a rule's text (rules.h) with no action, its count= taken out. */
static bool on_of(uam_wait_words *w, const char *text, char *why, size_t n)
{
    static const char *const actions[] = { "set", "log", "dump", "stop" };
    static const char *const barred[] = { "delay", "name" };
    if (!(w->text = malloc(strlen(text) + 1)))
        return no(why, n, "out of memory");
    w->value = 1;
    size_t out = 0;
    for (const char *p = text; p; ) {
        const char *end = strchr(p, ',');
        const char *next = end ? end + 1 : NULL, *item = p;
        size_t len = end ? (size_t)(end - p) : strlen(p);
        while (len && (*item == ' ' || *item == '\t'))
            item++, len--;
        const size_t k = word_len(item, len);
        const bool first = p == text;
        for (size_t i = 0; i < UAM_ARRAY_LEN(actions); i++)
            if (k == strlen(actions[i]) && !strncmp(item, actions[i], k))
                return no(why, n, "on: a wait takes no action (%s)", actions[i]);
        for (size_t i = 0; i < UAM_ARRAY_LEN(barred); i++)
            if (k == strlen(barred[i]) && !strncmp(item, barred[i], k))
                return no(why, n, "on: a wait takes no %s=", barred[i]);
        if (!first && k == 5 && !strncmp(item, "count", 5)) {
            char num[24], *stop = num;
            const char *v = item + k, *lim = item + len;
            while (v < lim && *v == ' ')
                v++;
            v += v < lim && *v == '=';
            while (v < lim && *v == ' ')
                v++;
            snprintf(num, sizeof(num), "%.*s", (int)(lim - v < 23 ? lim - v : 23), v);
            w->value = isdigit((unsigned char)num[0]) ? strtoull(num, &stop, 0) : 0;
            while (*stop == ' ')
                stop++;
            if (!w->value || *stop || w->value == UINT64_MAX)
                return no(why, n, "on: bad '%.*s': count=N, N at least 1", (int)len, item);
        } else {
            if (first) {
                static const char *const at[] = { "pc", "read", "write", "access" };
                bool known = false;
                for (size_t i = 0; i < UAM_ARRAY_LEN(at); i++)
                    known |= k == strlen(at[i]) && !strncmp(item, at[i], k);
                if (!known)
                    return no(why, n, "on: a place is pc=ADDR, or read=, write= or access= and "
                              "[p:]ADDR");
                const char *v = item + k;
                while (*v == ' ' || *v == '\t' || *v == '=')
                    v++;
                w->virt = k != 2 && strncmp(v, "p:", 2);
            } else {
                w->text[out++] = ',';
            }
            memcpy(w->text + out, item, len);
            out += len;
        }
        p = next;
    }
    w->text[out] = 0;
    return true;
}

bool uam_wait_parse(uam_wait_words *w, const char *line, bool *is, char *why, size_t n)
{
    static const struct { const char *kw; uam_wait_kind kind; } words[] = {
        { "wait", UAM_WAIT_TIME }, { "at", UAM_WAIT_AT }, { "frame", UAM_WAIT_FRAME },
        { "on", UAM_WAIT_ON }, { "poll", UAM_WAIT_POLL },
    };
    const char *a = NULL;
    *w = (uam_wait_words){ 0 };
    for (size_t i = 0; i < UAM_ARRAY_LEN(words) && !a; i++)
        if ((a = after(line, words[i].kw)))
            w->kind = words[i].kind;
    *is = a != NULL;
    if (!a)
        return false;
    bool ok;
    switch (w->kind) {
    case UAM_WAIT_FRAME:
        ok = (isdigit((unsigned char)*a) && digits(&a, &w->value, why, n) && !*a)
             || no(why, n, "expected 'frame N' (N from 0, below 2^62)");
        break;
    case UAM_WAIT_ON:   ok = on_of(w, a, why, n); break;
    case UAM_WAIT_POLL: ok = poll_of(w, a, why, n); break;
    default:            ok = time_of(w, a, w->kind == UAM_WAIT_TIME, why, n); break;
    }
    if (!ok)
        uam_wait_free(w);
    return ok;
}

void uam_wait_free(uam_wait_words *w)
{
    free(w->text);
    *w = (uam_wait_words){ 0 };
}

/* ---- the ticks ------------------------------------------------------------------------------- */

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return b > UAM_SCHED_TIME_MAX - a ? UAM_SCHED_TIME_MAX : a + b;
}

uint64_t uam_wait_ticks(uint64_t value, uint32_t unit, uam_clock *clock)
{
    if (!unit)
        return value < UAM_SCHED_TIME_MAX ? value : UAM_SCHED_TIME_MAX;
    /* ns (below 2^92) = q seconds and r ns: q * hz + r * hz / 1e9 rounded up, each in 128
     * bits */
    const unsigned __int128 ns = (unsigned __int128)value * unit;
    const unsigned __int128 hz = uam_clock_hz(clock);
    const unsigned __int128 q = ns / 1000000000u, r = ns % 1000000000u;
    const unsigned __int128 t = q * hz + (r * hz + 999999999u) / 1000000000u;
    return t < UAM_SCHED_TIME_MAX ? (uint64_t)t : UAM_SCHED_TIME_MAX;
}

bool uam_wait_fits(const uam_wait_words *w, const uam_machine *m, char *why, size_t n)
{
    const bool one = w->kind == UAM_WAIT_FRAME;
    if (!one && w->kind != UAM_WAIT_FRAMES)
        return true;
    if (!m->frame_period)
        return no(why, n, "%s: machine %s declares no frames (uam_machine_set_frames)",
                  one ? "frame" : "frames", uam_machine_name(m));
    return !one || uam_machine_frame_at(m, w->value, NULL)
           || no(why, n, "frame: frame %llu of machine %s begins past the horizon",
                 (unsigned long long)w->value, uam_machine_name(m));
}

uint64_t uam_wait_due(const uam_wait_words *w, uam_machine *m)
{
    uam_clock *clock = uam_machine_clock(m);
    const uint64_t now = uam_clock_now(clock);
    uint64_t t = 0;
    switch (w->kind) {
    case UAM_WAIT_AT:
        return uam_wait_ticks(w->value, w->unit, clock);
    case UAM_WAIT_TIME:
        return sat_add(now, uam_wait_ticks(w->value, w->unit, clock));
    case UAM_WAIT_POLL:
        return uam_wait_next_look(w, m, now);
    case UAM_WAIT_FRAME:
        return uam_machine_frame_at(m, w->value, &t) ? t : UAM_SCHED_TIME_MAX;
    case UAM_WAIT_FRAMES: {
        /* the first frame to begin after now, and value - 1 more */
        const uint64_t k = now < m->frame_first ? 0 : (now - m->frame_first) / m->frame_period + 1;
        return uam_machine_frame_at(m, k + (w->value - 1), &t) ? t : UAM_SCHED_TIME_MAX;
    }
    default:
        return UINT64_MAX;
    }
}

uint64_t uam_wait_next_look(const uam_wait_words *w, uam_machine *m, uint64_t due)
{
    const uint64_t each = uam_wait_ticks(w->value, w->unit, uam_machine_clock(m));
    return sat_add(due, each ? each : 1);
}

void uam_machine_set_wait_symbols(uam_machine *m, uam_rule_symbol_fn fn, void *ctx)
{
    if (!m)
        return;
    m->wait_sym = fn;
    m->wait_sym_ctx = fn ? ctx : NULL;
}

/* ---- a run until one passes --------------------------------------------------------------- */

static uam_hook_action until_reached(void *ctx)
{
    uam_until *u = ctx;
    if (!u->left || --u->left)
        return UAM_HOOK_CONTINUE;
    u->due = sat_add(uam_clock_now(&u->m->clock), 1);
    return UAM_HOOK_STOP;   /* the time limit of the run under way is read as it begins */
}

bool uam_until_begin(uam_until *u, uam_machine *m, const char *wait, char *why, size_t n)
{
    *u = (uam_until){ .m = m, .due = UINT64_MAX, .saved_max = m->run.max_time,
                      .saved_sleep = m->run.sleep_to };
    const uam_world *w = m->world;
    bool is;
    if (!uam_world_sealed(w))
        return no(why, n, "machine %s: its world is not sealed (uam_world_seal)",
                  uam_machine_name(m));
    if (w->runner && w->runner->thr)
        return no(why, n, "a run until a wait passes is refused on threads");
    if (w->n != 1)
        return no(why, n, "a run until a wait passes is for a world of one machine, and this has "
                  "%u (each one's scripted input can wait)", w->n);
    if (m->run.in_run)
        return no(why, n, "machine %s is in a run already", uam_machine_name(m));
    if (!uam_wait_parse(&u->w, wait, &is, why, n))
        return is ? false : no(why, n, "expected wait TIME, at TIME, frame N, wait N frames, on "
                               "WHERE... or poll TIME COND, not '%.60s'", wait);
    if (!uam_wait_fits(&u->w, m, why, n))
        return false;
    char what[400];
    if (u->w.kind == UAM_WAIT_ON) {
        int bad;
        u->left = u->w.value;
        if (!(u->rules = uam_wait_rules_new(m, until_reached, u)))
            return no(why, n, "out of memory");
        if (uam_wait_rules_add(u->rules, u->w.text, what, sizeof(what)) < 0
            || !uam_wait_rules_stand(u->rules, NULL, 0, &bad, what, sizeof(what)))
            return no(why, n, "on: %s", what);
        uam_wait_rules_watch(u->rules, 0);
        return true;
    }
    if (u->w.kind == UAM_WAIT_POLL
        && !(u->cond = uam_wait_cond_new(m, u->w.text, what, sizeof(what))))
        return no(why, n, "poll: %s", what);
    u->due = uam_wait_due(&u->w, m);
    u->passed = u->due <= uam_clock_now(&m->clock);   /* (a look is always to come) */
    u->icount = uam_machine_icount(m);
    return true;
}

void uam_until_bound(uam_until *u, uint64_t limit)
{
    uam_run *r = &u->m->run;
    uint64_t at = u->due;
    if (limit && limit < at)
        at = limit;
    r->sleep_to = at != UINT64_MAX && at > u->saved_sleep ? at : u->saved_sleep;
    if (u->saved_max && u->saved_max < at)
        at = u->saved_max;
    r->max_time = at == UINT64_MAX ? 0 : at;
    u->stops = r->hook_stops;
}

uam_until_said uam_until_after(uam_until *u, uam_stop_reason why)
{
    const uam_run *r = &u->m->run;
    if (why == UAM_STOP_HOOK)
        /* the last arrival, where nobody else stopped too: on to the tick after it */
        return u->w.kind == UAM_WAIT_ON && !u->left && r->hook_stops - u->stops == 1
               ? UAM_UNTIL_GO_ON : UAM_UNTIL_NOT_MINE;
    /* (a hart on a cost table may stand short of the limit, before an instruction that would
     * end past it: REDESIGN 22.17) */
    if (why != UAM_STOP_TIME_LIMIT
        || (uam_clock_now(&u->m->clock) < u->due && r->max_time != u->due))
        return UAM_UNTIL_NOT_MINE;
    if (u->w.kind == UAM_WAIT_POLL && !uam_wait_cond_true(u->cond, "poll")) {
        const uint64_t ic = uam_machine_icount(u->m);
        u->looks = ic == u->icount ? u->looks + 1 : 0;
        u->icount = ic;
        if (r->max_stall && u->looks >= r->max_stall)
            return UAM_UNTIL_STUCK;
        u->due = uam_wait_next_look(&u->w, u->m, u->due);
        return UAM_UNTIL_GO_ON;
    }
    u->passed = true;
    return UAM_UNTIL_PASSED;
}

void uam_until_end(uam_until *u)
{
    u->m->run.max_time = u->saved_max;
    u->m->run.sleep_to = u->saved_sleep;
    uam_wait_rules_free(u->rules, true);
    uam_wait_cond_free(u->cond);
    uam_wait_free(&u->w);
    u->rules = NULL;
    u->cond = NULL;
}

uam_stop_reason uam_machine_run_until(uam_machine *m, const char *wait, uint64_t limit, char *why,
                                      size_t n)
{
    char own[600];
    const bool tell = !why || !n;
    if (tell) {
        why = own;
        n = sizeof(own);
    }
    why[0] = 0;
    uam_until u;
    if (!m || !wait) {
        no(why, n, "no machine, or no wait");
    } else if (uam_until_begin(&u, m, wait, why, n)) {
        uam_stop_reason r = UAM_STOP_NONE;
        const uint64_t end = limit ? sat_add(uam_clock_now(&m->clock), limit) : 0;
        while (!u.passed) {
            uam_until_bound(&u, end);
            r = uam_machine_run(m, 0);
            const uam_until_said s = uam_until_after(&u, r);
            if (s == UAM_UNTIL_GO_ON)
                continue;
            r = s == UAM_UNTIL_PASSED ? UAM_STOP_NONE : s == UAM_UNTIL_STUCK ? UAM_STOP_LIVELOCK : r;
            break;
        }
        uam_until_end(&u);
        return r;
    } else {
        uam_until_end(&u);
    }
    if (tell)
        uam_log(UAM_LOG_ERROR, "machine", "run until '%s': %s", wait ? wait : "", why);
    return UAM_STOP_ERROR;
}

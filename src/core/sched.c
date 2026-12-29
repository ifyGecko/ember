/*
 * sched.c - Virtual time and timers (uam/sched.h).
 *
 * Timers live in a singly linked list sorted by deadline. Machines have a
 * handful of timers, so a list beats a heap in clarity and in practice.
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/sched.h"
#include "uam/hot.h"

void uam_sched_init(uam_sched *s, const uint64_t *icount)
{
    s->icount = icount;
    s->idle = 0;
    s->head = NULL;
    s->kick = NULL;
    s->kick_ctx = NULL;
    s->passive = NULL;
    s->passive_firing = NULL;
    s->due_to = UINT64_MAX;
    s->ran_to = UINT64_MAX;
    s->grants = 0;
}

void uam_sched_set_kick(uam_sched *s, uam_sched_kick_fn fn, void *ctx)
{
    s->kick = fn;
    s->kick_ctx = ctx;
}

void uam_timer_init(uam_timer *t, uam_timer_fn fn, void *ctx)
{
    t->when = 0;
    t->fn = fn;
    t->ctx = ctx;
    t->armed = false;
    t->host = false;
    t->order = 0;
    t->next = NULL;
    t->clock = NULL;
    t->due = 0;
}

/* Take t off the list at *head; whether it was on it. */
static bool unlink_from(uam_timer **head, uam_timer *t)
{
    bool found = false;
    for (uam_timer **pp = head; *pp; pp = &(*pp)->next) {
        if (*pp == t) {
            *pp = t->next;
            found = true;
            break;
        }
    }
    t->next = NULL;
    t->armed = false;
    return found;
}

static void unlink_timer(uam_sched *s, uam_timer *t)
{
#ifndef NDEBUG
    if (!unlink_from(&s->head, t) && (s->passive_firing == t || unlink_from(&s->passive, t))) {
        fprintf(stderr, "uam sched: passive timer %p armed or cancelled as a guest's "
                        "(uam_clock_arm_passive's are cancelled with uam_clock_cancel_passive)\n",
                (const void *)t);
        abort();
    }
#else
    (void)unlink_from(&s->head, t);
#endif
}

#ifndef NDEBUG
/* A timer that believes it is unarmed must not be on the list: that happens
 * when uam_timer_init() is called on a linked timer, and inserting it again
 * would corrupt the list (a cycle or a lost tail). Fail loudly instead. */
static void check_unlinked(const uam_sched *s, const uam_timer *t)
{
    for (const uam_timer *p = s->head; p; p = p->next) {
        if (p == t) {
            fprintf(stderr, "uam sched: timer %p re-initialised while armed "
                            "(use uam_timer_cancel before re-use)\n", (const void *)t);
            abort();
        }
    }
}
#endif

/* Before t in the list: a timer of an earlier deadline, or of t's and no later order. */
static inline bool goes_before(const uam_timer *p, uint64_t when, uint8_t order)
{
    return p->when < when || (p->when == when && p->order <= order);
}

/* Link t into the list after every timer whose deadline is not later (of t's deadline: of
 * no later order). */
static void insert(uam_sched *s, uam_timer *t)
{
    uam_timer **pp = &s->head;
    while (*pp && goes_before(*pp, t->when, t->order))
        pp = &(*pp)->next;
    t->next = *pp;
    *pp = t;
}

void uam_timer_arm(uam_sched *s, uam_timer *t, uint64_t when)
{
    if (t->armed)
        unlink_timer(s, t);
#ifndef NDEBUG
    else
        check_unlinked(s, t);
#endif
    t->when = when;
    t->armed = true;
    uam_timer **pp = &s->head;
    while (*pp && goes_before(*pp, when, t->order))
        pp = &(*pp)->next;
    t->next = *pp;
    *pp = t;
    if (s->head == t && s->kick)
        s->kick(s->kick_ctx);
}

void uam_timer_cancel(uam_sched *s, uam_timer *t)
{
    if (t->armed)
        unlink_timer(s, t);
}

void uam_sched_cancel_all(uam_sched *s)
{
    s->ran_to = UINT64_MAX;
    while (s->head) {
        uam_timer *t = s->head;
        s->head = t->next;
        t->next = NULL;
        t->armed = false;
    }
}

UAM_HOT("70_sched")
uint64_t uam_sched_next(const uam_sched *s)
{
    return s->head ? s->head->when : UINT64_MAX;
}

UAM_HOT("70_sched")
unsigned uam_sched_run_due(uam_sched *s)
{
    unsigned fired = 0;
    while (fired < UAM_SCHED_MAX_FIRE && s->head && s->head->when <= uam_sched_now(s)) {
        uam_timer *t = s->head;
        s->head = t->next;
        t->next = NULL;
        t->armed = false;
        t->fn(t->ctx); /* may re-arm itself */
        fired++;
    }
    return fired;
}

/* uam_sched_run_due, each timer's deadline in *at while its callback runs (bus timing,
 * exec.h: the time a line change made by a timer is stamped with). Not in the hot group:
 * only a bus-timed hart's executor calls it. */
unsigned uam_sched_run_due_noting(uam_sched *s, uint64_t *at)
{
    unsigned fired = 0;
    while (fired < UAM_SCHED_MAX_FIRE && s->head && s->head->when <= uam_sched_now(s)) {
        uam_timer *t = s->head;
        s->head = t->next;
        t->next = NULL;
        t->armed = false;
        *at = t->when;
        t->fn(t->ctx); /* may re-arm itself */
        fired++;
    }
    return fired;
}

unsigned uam_sched_run_due_to(uam_sched *s, uint64_t T)
{
    unsigned fired = 0;
    s->due_to = T;
    while (fired < UAM_SCHED_MAX_FIRE && s->head && s->head->when <= T) {
        uam_timer *t = s->head;
        s->head = t->next;
        t->next = NULL;
        t->armed = false;
        t->fn(t->ctx); /* may re-arm itself */
        fired++;
    }
    s->due_to = UINT64_MAX;
    return fired;
}

/* ---- passive timers (clock.h) ------------------------------------------------------- */

/* Link t (its when set) after every passive timer of no later tick: ties in the order armed. */
static void passive_insert(uam_sched *s, uam_timer *t)
{
    uam_timer **pp = &s->passive;
    while (*pp && (*pp)->when <= t->when)
        pp = &(*pp)->next;
    t->next = *pp;
    *pp = t;
    t->armed = true;
}

/* The first multiple of `period` (at least `period` itself) at or past `from`, saturating
 * at the time horizon (where it never fires: time stands there). */
static uint64_t passive_first(uint64_t from, uint64_t period)
{
    if (from <= period)
        return period < UAM_SCHED_TIME_MAX ? period : UAM_SCHED_TIME_MAX;
    const uint64_t k = from / period + (from % period != 0);
    return k > UAM_SCHED_TIME_MAX / period ? UAM_SCHED_TIME_MAX : k * period;
}

void uam_sched_arm_passive(uam_sched *s, uam_timer *t, uint64_t settled, uint64_t period)
{
    if (s->passive_firing == t)
        s->passive_firing = NULL;   /* armed anew from its callback: not re-armed after it */
    if (t->armed && !unlink_from(&s->passive, t)) {
#ifndef NDEBUG
        fprintf(stderr, "uam sched: timer %p armed as a guest's, then as a passive one "
                        "(cancel it first)\n", (const void *)t);
        abort();
#endif
    }
    t->due = period;   /* a passive timer's period (clock.h) */
    t->clock = NULL;
    t->when = passive_first(settled, period);
    passive_insert(s, t);
}

void uam_sched_cancel_passive(uam_sched *s, uam_timer *t)
{
    if (s->passive_firing == t)
        s->passive_firing = NULL;
    if (t->armed)
        (void)unlink_from(&s->passive, t);
}

#ifndef NDEBUG
/* What a passive callback must leave as it found it, as far as the scheduler can tell: the
 * guest's timers (which are armed, the first and its tick). */
typedef struct passive_seen {
    const uam_timer *head;
    uint64_t         when;
    unsigned         n;
} passive_seen;

static passive_seen passive_look(const uam_sched *s)
{
    passive_seen v = { .head = s->head, .when = s->head ? s->head->when : 0, .n = 0 };
    for (const uam_timer *t = s->head; t; t = t->next)
        v.n++;
    return v;
}
#endif

void uam_sched_run_passive(uam_sched *s, uint64_t T)
{
    while (s->passive && s->passive->when < T) {
        uam_timer *t = s->passive;
        s->passive = t->next;
        t->next = NULL;
        s->passive_firing = t;
#ifndef NDEBUG
        const passive_seen before = passive_look(s);
#endif
        t->fn(t->ctx);
#ifndef NDEBUG
        const passive_seen after = passive_look(s);
        if (after.head != before.head || after.when != before.when || after.n != before.n) {
            fprintf(stderr, "uam sched: passive timer %p (tick %llu) changed the guest's "
                            "timers: a passive callback must not (clock.h)\n",
                    (const void *)t, (unsigned long long)t->when);
            abort();
        }
#endif
        if (s->passive_firing == t) {   /* neither cancelled nor armed anew: a period on */
            s->passive_firing = NULL;
            const uint64_t period = t->due;
            t->when = t->when >= UAM_SCHED_TIME_MAX - period ? UAM_SCHED_TIME_MAX
                                                             : t->when + period;
            passive_insert(s, t);
        }
    }
}

void uam_sched_passive_rearm(uam_sched *s, uint64_t settled)
{
    uam_timer *list = s->passive;
    s->passive = NULL;
    while (list) {   /* in list order: equal ticks keep their order */
        uam_timer *t = list;
        list = t->next;
        t->when = passive_first(settled, t->due);
        passive_insert(s, t);
    }
}

void uam_sched_skip_to(uam_sched *s, uint64_t when)
{
    uint64_t now = uam_sched_now(s);
    if (when > UAM_SCHED_TIME_MAX)
        when = UAM_SCHED_TIME_MAX;
    if (when > now)
        s->idle += when - now;
}

bool uam_sched_check(const uam_sched *s)
{
    /* Floyd's cycle check, then order and flag consistency. */
    const uam_timer *slow = s->head, *fast = s->head;
    while (fast && fast->next) {
        slow = slow->next;
        fast = fast->next->next;
        if (slow == fast)
            return false;
    }
    for (const uam_timer *t = s->head; t; t = t->next) {
        if (!t->armed)
            return false;
        if (t->next && (t->next->when < t->when
                        || (t->next->when == t->when && t->next->order < t->order)))
            return false;
    }
    return true;
}

unsigned uam_sched_count(const uam_sched *s)
{
    unsigned n = 0;
    for (const uam_timer *t = s->head; t; t = t->next)
        n++;
    return n;
}

/* ---- clock nodes ----------------------------------------------------------------------- */

typedef unsigned __int128 u128;

static u128 gcd128(u128 a, u128 b)
{
    while (b) {
        u128 r = a % b;
        a = b;
        b = r;
    }
    return a;
}

/* x's settings, or the ones being tried on it. */
static const uam_clock *setting(const uam_clock *x, const uam_clock_try *tr, uint32_t *mul,
                                uint32_t *div, bool *open)
{
    if (tr && tr->x == x) {
        *mul = tr->mul;
        *div = tr->div;
        *open = tr->open;
        return tr->parent;
    }
    if (!uam_clock_is_node(x)) {
        *mul = *div = 1;
        *open = true;
        return NULL;
    }
    const uam_node_clock *n = uam_node_of(x);
    *mul = n->mul;
    *div = n->div;
    *open = n->open;
    return n->parent;
}

/* How many steps a walk up from c takes at most: one per node of its machine. */
static uint32_t walk_limit(const uam_clock *c)
{
    return uam_clock_is_node(c) && uam_node_of(c)->all ? uam_node_of(c)->all->n : 0;
}

uam_clock_why uam_clock_derive(const uam_clock *c, const uam_clock_try *tr, uint64_t hz,
                               uint64_t *num, uint64_t *den, bool *running)
{
    const uint32_t limit = walk_limit(c);
    u128 n = 1, d = 1;
    bool run = true;
    uint32_t steps = 0;
    for (const uam_clock *x = c;;) {
        uint32_t mul, div;
        bool open;
        const uam_clock *p = setting(x, tr, &mul, &div, &open);
        if (!p && (!tr || tr->x != x))
            break;                          /* x is the root */
        if (!p || p->sched != c->sched || ++steps > limit)
            return UAM_CLOCK_CYCLE;         /* no root of c's machine at the end */
        run = run && open;
        n *= mul;
        d *= div;
        const u128 g = gcd128(n, d);
        n /= g;
        d /= g;
        if (n > UINT64_MAX || d > UINT64_MAX)
            return UAM_CLOCK_WIDE;
        x = p;
    }
    if (n > d)
        return UAM_CLOCK_FASTER;
    if (hz) {
        const uint64_t g = (uint64_t)gcd128(hz, d);
        if ((u128)(hz / g) * n > UINT64_MAX)
            return UAM_CLOCK_WIDE;
    }
    *num = (uint64_t)n;
    *den = (uint64_t)d;
    *running = run;
    return UAM_CLOCK_FITS;
}

bool uam_clock_below(const uam_clock *c, const uam_clock *x, const uam_clock_try *tr)
{
    const uint32_t limit = walk_limit(c);
    uint32_t steps = 0;
    for (const uam_clock *y = c; y && steps <= limit; steps++) {
        if (y == x)
            return true;
        uint32_t mul, div;
        bool open;
        y = setting(y, tr, &mul, &div, &open);
    }
    return false;
}

uint64_t uam_clock_count_at(const uam_clock *cl, uint64_t T)
{
    if (!uam_clock_is_node(cl))
        return T;
    if (uam_clock_is_cycle(cl) && uam_cycle_of(cl)->cycles)
        return *uam_cycle_of(cl)->cycles;   /* its hart's time, which the timeline follows */
    const uam_node_clock *c = uam_node_of(cl);
    if (!c->running || T <= c->t0)
        return c->c0;
    const u128 r = (u128)(T - c->t0) * c->num / c->den + c->c0;
    return r > UINT64_MAX ? UINT64_MAX : (uint64_t)r;
}

uint64_t uam_clock_tick_of(const uam_clock *cl, uint64_t cnt)
{
    if (!uam_clock_is_node(cl))
        return cnt;
    const uam_node_clock *c = uam_node_of(cl);
    if (cnt <= c->c0)
        return c->t0;
    const u128 k = (u128)(cnt - c->c0) * c->den;      /* < 2^128 */
    const u128 r = k / c->num + (k % c->num != 0) + c->t0;
    return r > UINT64_MAX ? UINT64_MAX : (uint64_t)r;
}

uint64_t uam_cycle_first_ratio(const uam_cycle_node *cc, uint64_t T)
{
    const uam_node_clock *c = &cc->node;
    if (T <= c->t0)
        return c->c0;
    const u128 r = (u128)(T - 1 - c->t0) * c->num / c->den + c->c0 + 1;
    return r > UINT64_MAX ? UINT64_MAX : (uint64_t)r;
}

void uam_cycle_follow(uam_sched *s, uam_cycle_node *cc)
{
    const uam_node_clock *c = &cc->node;
    const uint64_t cyc = *cc->cycles;
    if (c->num == c->den && !cc->shared) {   /* tick(x) = t0 + (x - c0): no work per cycle */
        cc->shadow = false;
        s->icount = cc->cycles;
        s->idle = uam_clock_tick_of(&c->clock, cyc) - cyc;   /* modulo 2^64 */
    } else {
        cc->shadow = true;
        uam_cycle_moved(cc);   /* tick(cyc), not below lo */
        s->icount = &cc->tl;
        s->idle = 0;
    }
}

void uam_cycle_catch_up_moved(uam_sched *s, uam_cycle_node *cc)
{
    const uam_node_clock *c = &cc->node;
    const uint64_t now = uam_sched_now(s);
    if (cc->shared) {   /* several harts: the hart runs from its own time (sched.h) */
        cc->lo = now;
        uam_cycle_follow(s, cc);
        return;
    }
    if (now > uam_clock_tick_of(&c->clock, *cc->cycles)) {
        const uint64_t to = uam_cycle_first(cc, now);
        if (to > *cc->cycles) {
            cc->idle += to - *cc->cycles;
            *cc->cycles = to;
        }
    }
    uam_cycle_follow(s, cc);
}

void uam_sched_arm_on(uam_sched *s, uam_clock *c, uam_timer *t, uint64_t due)
{
    const uint64_t when = uam_node_of(c)->running ? uam_clock_tick_of(c, due) : UAM_SCHED_PARKED;
    uam_timer_arm(s, t, when);
    t->clock = c;
    t->due = due;
}

/* Every armed timer on x or below it (x NULL: on any node): out in list order, each to
 * the tick of its due under its clock's epoch, back in order of (new when, old position).
 * Taken out in list order and put back one by one after every deadline not later, the
 * moved ones keep their order among equal deadlines and follow the others'. Whether the
 * earliest deadline changed (the kick is called then). */
static bool retime(uam_sched *s, const uam_clock *x)
{
    const uam_timer *old_head = s->head;
    const uint64_t old_when = old_head ? old_head->when : UINT64_MAX;
    uam_timer *moved = NULL, **tail = &moved;
    for (uam_timer **pp = &s->head; *pp;) {
        uam_timer *t = *pp;
        if (t->clock && (!x || uam_clock_below(t->clock, x, NULL))) {
            *pp = t->next;
            t->next = NULL;
            *tail = t;
            tail = &t->next;
        } else {
            pp = &t->next;
        }
    }
    while (moved) {
        uam_timer *t = moved;
        moved = t->next;
        t->when = uam_node_of(t->clock)->running ? uam_clock_tick_of(t->clock, t->due)
                                                 : UAM_SCHED_PARKED;
        insert(s, t);
    }
    const bool changed = s->head != old_head || (s->head ? s->head->when : UINT64_MAX) != old_when;
    if (changed && s->kick)
        s->kick(s->kick_ctx);
    return changed;
}

void uam_sched_retime(uam_sched *s) { (void)retime(s, NULL); }

bool uam_sched_change(uam_sched *s, uam_node_clock *x, const uam_clock_try *tr, uint64_t T)
{
    const uam_clock_nodes *all = x->all;
    /* 1. The epochs, under the old ratio: x and every clock below it (the same clocks
     * before and after, whatever x's parent becomes). */
    for (uint32_t i = 0; i < all->n; i++) {
        uam_node_clock *y = all->v[i];
        if (!uam_clock_below(&y->clock, &x->clock, NULL))
            continue;
        if (uam_clock_is_cycle(&y->clock) && uam_cycle_of(&y->clock)->cycles) {
            /* a cycle clock at its hart's own time: on a machine of one hart, T (the
             * timeline follows the hart); of several, the hart may stand behind it */
            const uint64_t c = *uam_cycle_of(&y->clock)->cycles;
            y->t0 = uam_clock_tick_of(&y->clock, c);
            y->c0 = c;
        } else {
            y->c0 = uam_clock_count_at(&y->clock, T);
            y->t0 = T;
        }
    }
    /* 2. The setting, and what follows from it below x. */
    x->parent = (uam_clock *)tr->parent;
    x->mul = tr->mul;
    x->div = tr->div;
    x->open = tr->open;
    for (uint32_t i = 0; i < all->n; i++) {
        uam_node_clock *y = all->v[i];
        if (uam_clock_below(&y->clock, &x->clock, NULL))
            (void)uam_clock_derive(&y->clock, NULL, 0, &y->num, &y->den, &y->running);
    }
    /* 3. The timers on them. */
    return retime(s, &x->clock);
}

bool uam_sched_derive_all(const uam_clock_nodes *nodes, uint64_t hz, uam_clock **bad,
                          uam_clock_why *why)
{
    for (uint32_t i = 0; i < nodes->n; i++) {
        uam_node_clock *y = nodes->v[i];
        uint64_t num, den;
        bool run;
        const uam_clock_why w = uam_clock_derive(&y->clock, NULL, hz, &num, &den, &run);
        if (w != UAM_CLOCK_FITS) {
            if (bad)
                *bad = &y->clock;
            if (why)
                *why = w;
            return false;
        }
        y->num = num;
        y->den = den;
        y->running = run;
    }
    return true;
}

/*
 * test_clock_tree.c - The clock tree (uam/clock.h, REDESIGN 19.11), against references
 * that share no code with it:
 *
 *   - a node's count and the tick of a count, against the same quantities computed in
 *     256-bit integers by schoolbook multiplication and bit-by-bit long division, over
 *     adversarial ratios, times and counts;
 *   - random trees driven one root tick at a time through random sequences of rate
 *     changes, gates, reparenting and timers armed and cancelled on every clock, against
 *     a model that counts each clock's cycles tick by tick with a fractional accumulator:
 *     every count at every tick, every refusal, every timer's firing tick and the order
 *     of timers firing at one tick;
 *   - long chains of changes at times and ratios near the limits, every epoch and every
 *     pending deadline against the 256-bit reference built from the unreduced products
 *     of the multipliers and dividers;
 *   - the refusals (a clock faster than the root, the root's ratio, set_hz on a node, a
 *     parent of another machine or below the node, a gate above a hart's clock);
 *   - snapshots: a run saved and restored at a random tick continues as the run did.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"
#include "uam/state.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed < 40) {                                           \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

/* ---- the reference: unsigned integers of 256 bits, 32-bit limbs, least first ---------- */

#define LIMBS 8

typedef struct big { uint32_t l[LIMBS]; } big;

static big big_of(uint64_t v)
{
    big b = { { 0 } };
    b.l[0] = (uint32_t)v;
    b.l[1] = (uint32_t)(v >> 32);
    return b;
}

static int big_cmp(const big *a, const big *b)
{
    for (int i = LIMBS - 1; i >= 0; i--)
        if (a->l[i] != b->l[i])
            return a->l[i] < b->l[i] ? -1 : 1;
    return 0;
}

static big big_add(big a, big b)
{
    big r;
    uint64_t carry = 0;
    for (int i = 0; i < LIMBS; i++) {
        uint64_t s = (uint64_t)a.l[i] + b.l[i] + carry;
        r.l[i] = (uint32_t)s;
        carry = s >> 32;
    }
    return r;
}

static big big_sub(big a, big b)   /* a >= b */
{
    big r;
    int64_t borrow = 0;
    for (int i = 0; i < LIMBS; i++) {
        int64_t d = (int64_t)a.l[i] - b.l[i] - borrow;
        borrow = d < 0;
        r.l[i] = (uint32_t)(d + (borrow ? (INT64_C(1) << 32) : 0));
    }
    return r;
}

static big big_mul(big a, big b)   /* both below 2^128 */
{
    uint64_t acc[2 * LIMBS] = { 0 };
    for (int i = 0; i < LIMBS; i++)
        for (int j = 0; j + i < LIMBS; j++) {
            uint64_t p = (uint64_t)a.l[i] * b.l[j];
            acc[i + j] += p & 0xffffffffu;
            acc[i + j + 1] += p >> 32;
        }
    big r;
    uint64_t carry = 0;
    for (int i = 0; i < LIMBS; i++) {
        uint64_t s = acc[i] + carry;
        r.l[i] = (uint32_t)s;
        carry = s >> 32;
    }
    return r;
}

static bool big_bit(const big *a, int i) { return (a->l[i / 32] >> (i % 32)) & 1; }

static big big_shl1(big a)
{
    big r;
    uint32_t carry = 0;
    for (int i = 0; i < LIMBS; i++) {
        r.l[i] = (a.l[i] << 1) | carry;
        carry = a.l[i] >> 31;
    }
    return r;
}

/* q = a / b, *rem = a % b, by restoring division one bit at a time. */
static big big_div(big a, big b, big *rem)
{
    big q = { { 0 } }, r = { { 0 } };
    for (int i = 32 * LIMBS - 1; i >= 0; i--) {
        r = big_shl1(r);
        r.l[0] |= big_bit(&a, i);
        if (big_cmp(&r, &b) >= 0) {
            r = big_sub(r, b);
            q.l[i / 32] |= 1u << (i % 32);
        }
    }
    if (rem)
        *rem = r;
    return q;
}

static bool big_zero(const big *a)
{
    for (int i = 0; i < LIMBS; i++)
        if (a->l[i])
            return false;
    return true;
}

static uint64_t big_sat64(big a)
{
    for (int i = 2; i < LIMBS; i++)
        if (a.l[i])
            return UINT64_MAX;
    return (uint64_t)a.l[0] | (uint64_t)a.l[1] << 32;
}

/* count(T) = c0 + floor((T - t0) * num / den); T <= t0: c0. */
static uint64_t ref_count(uint64_t t0, uint64_t c0, uint64_t num, uint64_t den, uint64_t T)
{
    if (T <= t0)
        return c0;
    big p = big_mul(big_of(T - t0), big_of(num));
    return big_sat64(big_add(big_div(p, big_of(den), NULL), big_of(c0)));
}

/* tick(c) = t0 + ceil((c - c0) * den / num); c <= c0: t0. */
static uint64_t ref_tick(uint64_t t0, uint64_t c0, uint64_t num, uint64_t den, uint64_t c)
{
    if (c <= c0)
        return t0;
    big rem, p = big_mul(big_of(c - c0), big_of(den));
    big q = big_div(p, big_of(num), &rem);
    if (!big_zero(&rem))
        q = big_add(q, big_of(1));
    return big_sat64(big_add(q, big_of(t0)));
}

/* ---- random numbers ------------------------------------------------------------------- */

static uint64_t rng = 0x9e3779b97f4a7c15u;

static uint64_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static uint64_t rnd_below(uint64_t n) { return n ? rnd() % n : 0; }

/* A value from the edges of the ranges or at random, at most `max`. */
static uint64_t pick(uint64_t max)
{
    static const uint64_t edge[] = {
        0, 1, 2, 3, 0xffffffffu, 0x100000000u, 0xfffffffbu, UAM_SCHED_TIME_MAX - 1,
        UAM_SCHED_TIME_MAX, UAM_SCHED_TIME_MAX + 1, UINT64_MAX / 2, UINT64_MAX - 1,
        UINT64_MAX, UINT64_C(18446744073709551557) /* the largest 64-bit prime */,
        UINT64_C(4294967291) * 4294967279u /* two 32-bit primes */,
    };
    uint64_t v;
    switch (rnd() % 4) {
    case 0:  v = edge[rnd() % UAM_ARRAY_LEN(edge)]; break;
    case 1:  v = rnd(); break;
    case 2:  v = rnd(); v >>= rnd() % 64; break;
    default: v = rnd_below(1000); break;
    }
    return max == UINT64_MAX ? v : v % (max + 1);
}

/* ---- count and tick against the reference ----------------------------------------------- */

static void test_exact(void)
{
    uam_sched s;
    uam_sched_init(&s, NULL);
    uam_clock root = { .sched = &s };
    uam_node_clock c = { .clock = { .brick = { .type = &uam_clock_node_type }, .sched = &s },
                         .parent = &root, .running = true };
    unsigned mism = 0;
    for (int i = 0; i < 200000; i++) {
        uint64_t a = pick(UINT64_MAX), b = pick(UINT64_MAX);
        if (!a)
            a = 1;
        if (!b)
            b = 1;
        c.num = a < b ? a : b;     /* never faster than the root */
        c.den = a < b ? b : a;
        c.t0 = pick(UINT64_MAX);
        c.c0 = pick(UINT64_MAX);
        const uint64_t T = rnd() & 1 ? c.t0 + pick(UINT64_MAX) : pick(UINT64_MAX);
        const uint64_t want = ref_count(c.t0, c.c0, c.num, c.den, T);
        const uint64_t got = uam_clock_count_at(&c.clock, T);
        mism += got != want;
        CHECK(got == want, "count: t0 %llu c0 %llu %llu/%llu T %llu: %llu, the reference %llu",
              (unsigned long long)c.t0, (unsigned long long)c.c0, (unsigned long long)c.num,
              (unsigned long long)c.den, (unsigned long long)T, (unsigned long long)got,
              (unsigned long long)want);
        const uint64_t cnt = rnd() & 1 ? c.c0 + pick(UINT64_MAX) : pick(UINT64_MAX);
        const uint64_t wt = ref_tick(c.t0, c.c0, c.num, c.den, cnt);
        const uint64_t gt = uam_clock_tick_of(&c.clock, cnt);
        mism += gt != wt;
        CHECK(gt == wt, "tick: t0 %llu c0 %llu %llu/%llu c %llu: %llu, the reference %llu",
              (unsigned long long)c.t0, (unsigned long long)c.c0, (unsigned long long)c.num,
              (unsigned long long)c.den, (unsigned long long)cnt, (unsigned long long)gt,
              (unsigned long long)wt);
        /* The two are inverses where neither saturates: the count reaches cnt at its tick
         * and not one tick before. */
        if (cnt > c.c0 && gt != UINT64_MAX && gt > c.t0
            && ref_count(c.t0, c.c0, c.num, c.den, gt) != UINT64_MAX) {
            CHECK(uam_clock_count_at(&c.clock, gt) >= cnt
                  && uam_clock_count_at(&c.clock, gt - 1) < cnt,
                  "inverse: c %llu at tick %llu", (unsigned long long)cnt, (unsigned long long)gt);
        }
    }
    /* A stopped clock stands. */
    c.running = false;
    c.c0 = 77;
    CHECK(uam_clock_count_at(&c.clock, c.t0 + 1000000) == 77, "a stopped clock's count stands");
    /* The root is the identity. */
    CHECK(uam_clock_count_at(&root, 12345) == 12345 && uam_clock_tick_of(&root, 999) == 999,
          "the root counts its ticks");
    printf("count/tick: %u mismatches against the reference\n", mism);
}

/* A cycle clock's tick of a count and first count at or past a tick (sched.h: the multiply
 * and the 64-bit division at a whole divider, the 128-bit paths at any other ratio)
 * against the reference: tick(c), and count(T - 1) + 1 past t0. */
static void test_cycle_exact(void)
{
    uam_sched s;
    uam_sched_init(&s, NULL);
    uam_clock root = { .sched = &s };
    uam_cycle_node cc = { .node = { .clock = { .brick = { .type = &uam_cycle_clock_type },
                                               .sched = &s },
                                    .parent = &root, .running = true } };
    static const uint64_t dens[] = { 1, 2, 3, 12, 32, 1000, 0xffffffffu, UINT64_MAX / 3,
                                     UINT64_MAX };
    unsigned mism = 0, whole = 0;
    for (int i = 0; i < 200000; i++) {
        uam_node_clock *c = &cc.node;
        if (rnd() % 4) {   /* a whole divider */
            c->num = 1;
            c->den = rnd() & 1 ? dens[rnd() % UAM_ARRAY_LEN(dens)] : 1 + pick(UINT64_MAX - 1);
            whole++;
        } else {
            uint64_t a = pick(UINT64_MAX) | 1, b = pick(UINT64_MAX) | 1;
            c->num = a < b ? a : b;
            c->den = a < b ? b : a;
        }
        c->t0 = pick(UINT64_MAX);
        c->c0 = pick(UINT64_MAX);
        const uint64_t cnt = rnd() & 1 ? c->c0 + pick(UINT64_MAX) : pick(UINT64_MAX);
        const uint64_t wt = ref_tick(c->t0, c->c0, c->num, c->den, cnt);
        const uint64_t gt = uam_cycle_tick(&cc, cnt);
        mism += gt != wt;
        CHECK(gt == wt, "cycle tick: t0 %llu c0 %llu %llu/%llu c %llu: %llu, the reference %llu",
              (unsigned long long)c->t0, (unsigned long long)c->c0, (unsigned long long)c->num,
              (unsigned long long)c->den, (unsigned long long)cnt, (unsigned long long)gt,
              (unsigned long long)wt);
        const uint64_t T = rnd() & 1 ? c->t0 + pick(UINT64_MAX) : pick(UINT64_MAX);
        uint64_t wf = c->c0;
        if (T > c->t0) {
            wf = ref_count(c->t0, c->c0, c->num, c->den, T - 1);
            wf = wf == UINT64_MAX ? UINT64_MAX : wf + 1;
        }
        const uint64_t gf = uam_cycle_first(&cc, T);
        mism += gf != wf;
        CHECK(gf == wf, "cycle first: t0 %llu c0 %llu %llu/%llu T %llu: %llu, the reference %llu",
              (unsigned long long)c->t0, (unsigned long long)c->c0, (unsigned long long)c->num,
              (unsigned long long)c->den, (unsigned long long)T, (unsigned long long)gf,
              (unsigned long long)wf);
    }
    printf("cycle tick/first: %u mismatches against the reference (%u at whole dividers)\n",
           mism, whole);
}

/* ---- a machine with a random tree, and the model ---------------------------------------- */

#define MAXC 8     /* clocks: 0 the root, then nodes */
#define NT   8     /* timers */

typedef struct tickdev {
    uam_device dev;
    uam_timer  t[NT];
} tickdev;

/* What fired: timer, root tick. */
static uint32_t fired_log[1 << 16][2];
static unsigned n_fired;
static uam_sched *cur_sched;

static void fire(void *ctx)
{
    const unsigned j = (unsigned)(uintptr_t)ctx;
    if (n_fired < UAM_ARRAY_LEN(fired_log)) {
        fired_log[n_fired][0] = j;
        fired_log[n_fired][1] = (uint32_t)uam_sched_now(cur_sched);
    }
    n_fired++;
}

static void tick_save(uam_brick *b, uam_state_writer *w)
{
    tickdev *d = UAM_CONTAINER_OF(b, tickdev, dev.brick);
    for (unsigned j = 0; j < NT; j++)
        uam_state_put_timer(w, &d->t[j]);
}

static void tick_restore(uam_brick *b, uam_state_reader *r)
{
    tickdev *d = UAM_CONTAINER_OF(b, tickdev, dev.brick);
    for (unsigned j = 0; j < NT; j++)
        uam_state_get_timer(r, &d->t[j]);
}

static void tick_destroy(uam_brick *b)
{
    tickdev *d = UAM_CONTAINER_OF(b, tickdev, dev.brick);
    for (unsigned j = 0; j < NT; j++)
        uam_clock_cancel(uam_machine_clock(b->machine), &d->t[j]);
}

static const uam_device_ops tick_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-ticker", .save = tick_save,
               .restore = tick_restore, .destroy = tick_destroy },
};

/* The model: each clock's settings, its count and the fraction of a cycle accumulated
 * since its epoch, in units of 1/den of a cycle; each timer's clock, due, and its place
 * in the order of arming. */
typedef struct rclock {
    int      parent;
    uint32_t mul, div;
    bool     open;
    uint64_t count, acc;
} rclock;

typedef struct rtimer {
    int      clk;
    uint64_t due, seq;
    bool     armed;
} rtimer;

typedef struct sim {
    uam_machine *m;
    uam_clock   *c[MAXC];
    tickdev     *dev;
    int          n;            /* clocks, the root included */
    rclock       rc[MAXC];
    rtimer       rt[NT];
    uint64_t     seq, T;
    unsigned     refusals, changes;
} sim;

static uint64_t gcd64(uint64_t a, uint64_t b)
{
    while (b) {
        uint64_t t = a % b;
        a = b;
        b = t;
    }
    return a;
}

/* Clock i's ratio to the root and whether it runs, by its path; false if the path does
 * not end at the root (a cycle). */
static bool model_ratio(const sim *s, int i, uint64_t *n, uint64_t *d, bool *run)
{
    *n = *d = 1;
    *run = true;
    for (int steps = 0; i != 0; i = s->rc[i].parent) {
        if (++steps > MAXC)
            return false;
        *n *= s->rc[i].mul;
        *d *= s->rc[i].div;
        *run = *run && s->rc[i].open;
        uint64_t g = gcd64(*n, *d);
        *n /= g;
        *d /= g;
    }
    return true;
}

static bool model_below(const sim *s, int i, int x)
{
    for (int steps = 0; steps <= MAXC; steps++, i = s->rc[i].parent) {
        if (i == x)
            return true;
        if (i == 0)
            return false;
    }
    return false;
}

/* The tick at which timer j fires if nothing changes: counting forward from where its
 * clock stands; UAM_SCHED_PARKED on a stopped clock. */
static uint64_t model_when(const sim *s, int j)
{
    const rtimer *t = &s->rt[j];
    if (t->clk == 0)
        return t->due;
    uint64_t n, d;
    bool run;
    model_ratio(s, t->clk, &n, &d, &run);
    if (!run)
        return UAM_SCHED_PARKED;
    uint64_t count = s->rc[t->clk].count, acc = s->rc[t->clk].acc, T = s->T;
    while (count < t->due) {
        T++;
        acc += n;
        while (acc >= d) {
            acc -= d;
            count++;
        }
    }
    return T;
}

/* One root tick: every running clock counts. */
static void model_tick(sim *s)
{
    s->T++;
    for (int i = 1; i < s->n; i++) {
        uint64_t n, d;
        bool run;
        model_ratio(s, i, &n, &d, &run);
        if (!run)
            continue;
        s->rc[i].acc += n;
        while (s->rc[i].acc >= d) {
            s->rc[i].acc -= d;
            s->rc[i].count++;
        }
    }
}

static uint64_t model_count(const sim *s, int i) { return i ? s->rc[i].count : s->T; }

/* A change of clock x's settings to (parent, mul, div, open), as the model has it: refused
 * if a clock would run faster than the root or the parents would form a cycle, nothing if
 * nothing changes; otherwise every clock below x restarts its cycle and every armed timer
 * on them goes behind the others, in the order the list held them. */
static bool model_change(sim *s, int x, int parent, uint32_t mul, uint32_t div, bool open)
{
    if (!mul || !div)
        return false;
    rclock save = s->rc[x];
    if (save.parent == parent && save.mul == mul && save.div == div && save.open == open)
        return true;
    /* the order of the affected timers before (when, then seq) */
    int order[NT], k = 0;
    uint64_t when[NT];
    for (int j = 0; j < NT; j++)
        if (s->rt[j].armed && s->rt[j].clk && model_below(s, s->rt[j].clk, x)) {
            when[j] = model_when(s, j);
            order[k++] = j;
        }
    s->rc[x].parent = parent;
    s->rc[x].mul = mul;
    s->rc[x].div = div;
    s->rc[x].open = open;
    for (int i = 1; i < s->n; i++) {
        if (!model_below(s, i, x))
            continue;
        uint64_t n, d;
        bool run;
        if (!model_ratio(s, i, &n, &d, &run) || n > d) {
            s->rc[x] = save;
            return false;
        }
    }
    for (int i = 1; i < s->n; i++)
        if (model_below(s, i, x))
            s->rc[i].acc = 0;
    for (int a = 1; a < k; a++)            /* insertion sort by (when, seq) */
        for (int b = a; b > 0; b--) {
            const int p = order[b - 1], q = order[b];
            if (when[p] < when[q] || (when[p] == when[q] && s->rt[p].seq < s->rt[q].seq))
                break;
            order[b - 1] = q;
            order[b] = p;
        }
    for (int a = 0; a < k; a++)
        s->rt[order[a]].seq = ++s->seq;
    return true;
}

static void sim_free(sim *s) { tm_free(s->m); }

/* A machine with n - 1 nodes in a random tree, each no faster than the root, sealed. */
static bool sim_new(sim *s, int n)
{
    memset(s, 0, sizeof(*s));
    s->m = tm_new(&uam_isa_rv32);
    if (!s->m)
        return false;
    s->n = n;
    s->c[0] = uam_machine_clock(s->m);
    s->rc[0] = (rclock){ .open = true };
    for (int i = 1; i < n; i++) {
        for (;;) {
            const int parent = (int)rnd_below((uint64_t)i);
            const uint32_t mul = 1 + (uint32_t)rnd_below(3), div = 1 + (uint32_t)rnd_below(3);
            s->rc[i] = (rclock){ .parent = parent, .mul = mul, .div = div, .open = true };
            uint64_t a, b;
            bool run;
            model_ratio(s, i, &a, &b, &run);
            if (a <= b)
                break;
        }
        char name[16];
        snprintf(name, sizeof(name), "clk%d", i);
        s->c[i] = uam_clock_node(s->m, name, s->c[s->rc[i].parent], s->rc[i].mul, s->rc[i].div);
        if (!s->c[i])
            return false;
    }
    s->dev = uam_device_new(s->m, "ticker", sizeof(tickdev), &tick_ops);
    for (unsigned j = 0; s->dev && j < NT; j++)
        uam_timer_init(&s->dev->t[j], fire, (void *)(uintptr_t)j);
    if (!s->dev || !tm_seal(s->m))
        return false;
    cur_sched = uam_machine_sched(s->m);
    return true;
}

/* Fire, in the model, what is due at this tick, in order of seq. */
static void model_fire(sim *s)
{
    for (;;) {
        int best = -1;
        for (int j = 0; j < NT; j++) {
            const rtimer *t = &s->rt[j];
            if (!t->armed)
                continue;
            uint64_t n, d;
            bool run = true;
            if (t->clk)
                model_ratio(s, t->clk, &n, &d, &run);
            if (run && model_count(s, t->clk) >= t->due && (best < 0 || t->seq < s->rt[best].seq))
                best = j;
        }
        if (best < 0)
            return;
        s->rt[best].armed = false;
        CHECK(n_fired < UAM_ARRAY_LEN(fired_log), "log room");
        fired_log[n_fired][0] = (uint32_t)best;
        fired_log[n_fired][1] = (uint32_t)s->T;
        n_fired++;
    }
}

/* One random operation at the current tick, on the machine and in the model. */
static void sim_op(sim *s, bool model)
{
    const int x = 1 + (int)rnd_below((uint64_t)(s->n > 1 ? s->n - 1 : 1));
    const unsigned what = (unsigned)rnd_below(6);
    if (s->n == 1 && what >= 2)
        return;
    uam_status st = UAM_OK;
    bool ok = true;
    switch (what) {
    case 0: case 1: {   /* arm a timer on a clock */
        const int j = (int)rnd_below(NT), k = (int)rnd_below((uint64_t)s->n);
        const uint64_t due = uam_clock_now(s->c[k]) + 1 + rnd_below(20);
        uam_clock_arm(s->c[k], &s->dev->t[j], due);
        if (model)
            s->rt[j] = (rtimer){ .clk = k, .due = due, .seq = ++s->seq, .armed = true };
        return;
    }
    case 2: {           /* cancel one */
        const int j = (int)rnd_below(NT);
        uam_clock_cancel(s->c[0], &s->dev->t[j]);
        if (model)
            s->rt[j].armed = false;
        return;
    }
    case 3: {           /* a new ratio */
        const uint32_t mul = (uint32_t)rnd_below(4), div = (uint32_t)rnd_below(4);
        st = uam_clock_node_set(s->c[x], mul, div);
        if (model)
            ok = model_change(s, x, s->rc[x].parent, mul, div, s->rc[x].open);
        break;
    }
    case 4: {           /* the gate */
        const bool open = rnd() & 1;
        st = uam_clock_gate(s->c[x], open);
        if (model)
            ok = model_change(s, x, s->rc[x].parent, s->rc[x].mul, s->rc[x].div, open);
        break;
    }
    default: {          /* a new parent */
        const int p = (int)rnd_below((uint64_t)s->n);
        st = uam_clock_node_set_parent(s->c[x], s->c[p]);
        if (model)
            ok = model_change(s, x, p, s->rc[x].mul, s->rc[x].div, s->rc[x].open);
        break;
    }
    }
    if (model) {
        CHECK((st == UAM_OK) == ok, "tick %llu: op %u on clk%d: %s, the model %s",
              (unsigned long long)s->T, what, x, uam_status_str(st), ok ? "takes it" : "refuses it");
        s->refusals += !ok;
        s->changes += ok;
    }
}

/* The machine one root tick on: time, then what is due. */
static void sim_step(sim *s)
{
    uam_clock_skip_to(s->c[0], uam_clock_now(s->c[0]) + 1);
    uam_sched_run_due(uam_machine_sched(s->m));
}

/* Random trees and sequences, every tick against the model. */
static void test_tree(void)
{
    unsigned refusals = 0, changes = 0, fires = 0, ticks = 0, ties = 0;
    for (int seed = 0; seed < 400; seed++) {
        sim s;
        rng = 0x1234567u + (uint64_t)seed * 0x9e3779b97f4a7c15u;
        if (!sim_new(&s, 1 + (int)rnd_below(MAXC))) {
            CHECK(0, "seed %d: the machine", seed);
            sim_free(&s);
            continue;
        }
        n_fired = 0;
        const int nticks = 3000;
        for (int k = 0; k < nticks; k++) {
            const unsigned got_start = n_fired;
            sim_step(&s);
            model_tick(&s);
            /* the model's fires go to the log after the machine's: compare the two runs */
            const unsigned before = n_fired;
            model_fire(&s);
            const unsigned nm = n_fired - before, ng = before - got_start;
            ties += nm > 1;
            CHECK(nm == ng, "seed %d tick %llu: %u timers fired, the model %u", seed,
                  (unsigned long long)s.T, ng, nm);
            for (unsigned i = 0; i < nm && i < ng; i++)
                CHECK(fired_log[got_start + i][0] == fired_log[before + i][0]
                      && fired_log[got_start + i][1] == fired_log[before + i][1],
                      "seed %d tick %llu: fire %u is timer %u at %u, the model's timer %u at %u",
                      seed, (unsigned long long)s.T, i, fired_log[got_start + i][0],
                      fired_log[got_start + i][1], fired_log[before + i][0],
                      fired_log[before + i][1]);
            n_fired = before;   /* the machine's log stands */
            for (int i = 0; i < s.n; i++)
                CHECK(uam_clock_now(s.c[i]) == model_count(&s, i),
                      "seed %d tick %llu: clk%d counts %llu, the model %llu", seed,
                      (unsigned long long)s.T, i, (unsigned long long)uam_clock_now(s.c[i]),
                      (unsigned long long)model_count(&s, i));
            for (int i = 1; i < s.n; i++) {
                uint64_t next = UINT64_MAX;
                for (int j = 0; j < NT; j++)
                    if (s.rt[j].armed && s.rt[j].clk == i && s.rt[j].due < next)
                        next = s.rt[j].due;
                CHECK(uam_clock_next(s.c[i]) == next, "seed %d tick %llu: clk%d's next",
                      seed, (unsigned long long)s.T, i);
            }
            if (rnd_below(6) == 0)
                sim_op(&s, true);
        }
        CHECK(uam_sched_check(uam_machine_sched(s.m)), "seed %d: the timer list", seed);
        refusals += s.refusals;
        changes += s.changes;
        fires += n_fired;
        ticks += nticks;
        sim_free(&s);
    }
    printf("tree: %u ticks, %u changes taken, %u refused, %u timers fired (%u ticks firing "
           "several), as the model\n", ticks, changes, refusals, fires, ties);
}

/* ---- long chains near the limits, against the 256-bit reference ------------------------ */

/* The reference's view of a node: its epoch and its ratio to the root as the unreduced
 * products of the multipliers and the dividers on its path. */
typedef struct bnode {
    uint64_t t0, c0;
    big      N, D;
    bool     run;
} bnode;

static uint64_t bref_count(const bnode *b, uint64_t T)
{
    if (!b->run || T <= b->t0)
        return b->c0;
    big q = big_div(big_mul(big_of(T - b->t0), b->N), b->D, NULL);
    return big_sat64(big_add(q, big_of(b->c0)));
}

static uint64_t bref_tick(const bnode *b, uint64_t c)
{
    if (!b->run)
        return UAM_SCHED_PARKED;
    if (c <= b->c0)
        return b->t0;
    big rem, q = big_div(big_mul(big_of(c - b->c0), b->D), b->N, &rem);
    if (!big_zero(&rem))
        q = big_add(q, big_of(1));
    return big_sat64(big_add(q, big_of(b->t0)));
}

static uint32_t pick32(void)
{
    static const uint32_t edge[] = { 1, 2, 3, 0xffffffffu, 0xfffffffeu, 4294967291u, 4294967279u,
                                     0x80000000u, 65537, 7 };
    if (rnd() & 1)
        return edge[rnd() % UAM_ARRAY_LEN(edge)];
    const uint64_t x = rnd();
    const uint32_t v = (uint32_t)(x >> (rnd() % 32));
    return v ? v : 1;
}

static void test_limits(void)
{
    unsigned steps = 0, taken = 0;
    for (int seed = 0; seed < 40; seed++) {
        rng = 0xabcdef12u + (uint64_t)seed * 0x2545f4914f6cdd1du;
        uam_machine *m = tm_new(&uam_isa_rv32);
        uam_clock *root = uam_machine_clock(m);
        CHECK(uam_clock_set_hz(root, 1) == UAM_OK, "a root of 1 Hz: every ratio's rate fits");
        uint32_t mul[2], div[2];
        bool open[2] = { true, true };
        for (int i = 0; i < 2; i++) {
            do {
                mul[i] = pick32();
                div[i] = pick32();
            } while ((i ? (uint64_t)mul[0] * mul[1] > (uint64_t)div[0] * div[1] : mul[i] > div[i]));
        }
        uam_clock *a = uam_clock_node(m, "a", root, mul[0], div[0]);
        uam_clock *b = uam_clock_node(m, "b", a, mul[1], div[1]);
        tickdev *d = uam_device_new(m, "ticker", sizeof(tickdev), &tick_ops);
        for (unsigned j = 0; j < NT; j++)
            uam_timer_init(&d->t[j], fire, (void *)(uintptr_t)j);
        if (!a || !b || !tm_seal(m)) {
            CHECK(0, "seed %d: the machine", seed);
            tm_free(m);
            continue;
        }
        cur_sched = uam_machine_sched(m);
        bnode bn[2];
        uint64_t due[NT];
        int on[NT];
        for (int i = 0; i < 2; i++)
            bn[i] = (bnode){ .t0 = 0, .c0 = 0, .run = true,
                             .N = i ? big_mul(big_of(mul[0]), big_of(mul[1])) : big_of(mul[0]),
                             .D = i ? big_mul(big_of(div[0]), big_of(div[1])) : big_of(div[0]) };
        for (int j = 0; j < NT; j++)
            on[j] = -1;
        uam_clock *nodes[2] = { a, b };
        for (int k = 0; k < 200; k++, steps++) {
            /* time on, by a little or a lot, up to the horizon */
            uint64_t now = uam_clock_now(root), step = pick(UAM_SCHED_TIME_MAX - now);
            if (rnd() & 1)
                step >>= rnd() % 62;
            uam_clock_skip_to(root, now + step);
            now = uam_clock_now(root);
            for (int i = 0; i < 2; i++)
                CHECK(uam_clock_now(nodes[i]) == bref_count(&bn[i], now),
                      "seed %d step %d: node %d counts %llu, the reference %llu", seed, k, i,
                      (unsigned long long)uam_clock_now(nodes[i]),
                      (unsigned long long)bref_count(&bn[i], now));
            /* a timer on one of them, for a count a little or a lot ahead */
            const int j = (int)rnd_below(NT), i = (int)rnd_below(2);
            due[j] = uam_clock_now(nodes[i]) + 1 + pick(UINT64_MAX / 2);
            on[j] = i;
            uam_clock_arm(nodes[i], &d->t[j], due[j]);
            /* a change of a's or b's ratio or gate, at this time */
            const int x = (int)rnd_below(2);
            uint32_t nm = mul[x], nd = div[x];
            bool no = open[x];
            uam_status st;
            if (rnd_below(4) == 0) {
                no = !no;
                st = uam_clock_gate(nodes[x], no);
            } else {
                nm = pick32();
                nd = pick32();
                st = uam_clock_node_set(nodes[x], nm, nd);
            }
            uint32_t tm[2] = { mul[0], mul[1] }, td[2] = { div[0], div[1] };
            tm[x] = nm;
            td[x] = nd;
            const bool fits = tm[0] <= td[0] && (uint64_t)tm[0] * tm[1] <= (uint64_t)td[0] * td[1];
            const bool same = nm == mul[x] && nd == div[x] && no == open[x];
            CHECK((st == UAM_OK) == fits, "seed %d step %d: %u/%u on node %d: %s", seed, k,
                  (unsigned)nm, (unsigned)nd, x, uam_status_str(st));
            if (st == UAM_OK && !same) {
                taken++;
                for (int y = x; y < 2; y++) {   /* x and below: a new epoch under the old ratio */
                    bn[y].c0 = bref_count(&bn[y], now);
                    bn[y].t0 = now;
                }
                mul[x] = nm;
                div[x] = nd;
                open[x] = no;
                bn[0].N = big_of(mul[0]);
                bn[0].D = big_of(div[0]);
                bn[1].N = big_mul(big_of(mul[0]), big_of(mul[1]));
                bn[1].D = big_mul(big_of(div[0]), big_of(div[1]));
                bn[0].run = open[0];
                bn[1].run = open[0] && open[1];
            }
            for (int t = 0; t < NT; t++) {
                if (on[t] < 0 || !d->t[t].armed)
                    continue;
                const uint64_t want = bref_tick(&bn[on[t]], due[t]);
                CHECK(d->t[t].when == want, "seed %d step %d: timer %d's deadline %llu, the "
                      "reference %llu", seed, k, t, (unsigned long long)d->t[t].when,
                      (unsigned long long)want);
            }
            n_fired = 0;
            uam_sched_run_due(uam_machine_sched(m));
            for (unsigned f = 0; f < n_fired; f++)
                CHECK(bref_count(&bn[on[fired_log[f][0]]], now) >= due[fired_log[f][0]],
                      "seed %d step %d: timer %u fired before its count", seed, k, fired_log[f][0]);
        }
        CHECK(uam_sched_check(uam_machine_sched(m)), "seed %d: the timer list", seed);
        tm_free(m);
    }
    printf("limits: %u steps, %u changes taken, every count and deadline as the reference\n",
           steps, taken);
}

/* ---- refusals ---------------------------------------------------------------------------- */

static void test_refusals(void)
{
    uam_log_set_threshold((uam_log_level)-1);   /* every refusal here is expected */
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main"), *o = uam_machine_new(w, "other");
    uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(o, "hart0", &uam_isa_rv32);
    uam_clock *root = uam_machine_clock(m);
    CHECK(!uam_clock_node(m, "z", root, 0, 1) && !uam_clock_node(m, "z", root, 1, 0)
          && !uam_clock_node(m, "z", NULL, 1, 1), "zero terms and no parent refused at once");
    uam_clock *a = uam_clock_node(m, "a", root, 1, 4), *b = uam_clock_node(m, "b", a, 2, 1);
    uam_clock *g = uam_clock_node(m, "g", root, 1, 2), *h = uam_clock_node(m, "h", g, 1, 1);
    uam_clock *x = uam_clock_node(o, "x", uam_machine_clock(o), 1, 3);
    CHECK(a && b && g && h && x, "nodes placed");
    CHECK(!uam_clock_node(m, "a", root, 1, 1), "a name taken refused");
    CHECK(uam_clock_set_hz(a, 1000) == UAM_ERR_INVALID, "set_hz on a node refused");
    CHECK(uam_clock_node_set(root, 1, 2) == UAM_ERR_INVALID && uam_clock_gate(root, false)
          == UAM_ERR_INVALID && uam_clock_node_set_parent(root, a) == UAM_ERR_INVALID,
          "the root's ratio, gate and parent refused");
    CHECK(uam_clock_parent(root) == NULL && uam_clock_parent(b) == a, "parents");
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the root's rate");
    uint64_t num, den;
    uam_clock_rate(b, &num, &den);
    CHECK(num == 500000 && den == 1 && uam_clock_hz(b) == 500000, "b's rate %llu/%llu",
          (unsigned long long)num, (unsigned long long)den);
    CHECK(uam_clock_node_set(g, 1, 3) == UAM_OK, "a ratio before sealing");
    uam_clock_rate(g, &num, &den);
    CHECK(num == 1000000 && den == 3 && uam_clock_hz(g) == 333333, "g's rate %llu/%llu",
          (unsigned long long)num, (unsigned long long)den);
    /* The hart counts on h (C3's uam_hart_set_clock does this; here the test reaches in). */
    uam_machine_cpu(m, 0)->clock = h;
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    cur_sched = uam_machine_sched(m);

    uam_clock_skip_to(root, 1000);
    const uint64_t ca = uam_clock_now(a), cb = uam_clock_now(b);
    CHECK(ca == 250 && cb == 500, "counts %llu %llu", (unsigned long long)ca, (unsigned long long)cb);
    uam_timer t;
    uam_timer_init(&t, fire, (void *)(uintptr_t)0);
    uam_clock_arm(b, &t, 600);
    const uint64_t when = t.when;
    CHECK(when == 1200, "b's timer at %llu", (unsigned long long)when);
    /* b would run at 8/4 of the root */
    CHECK(uam_clock_node_set(a, 1, 1) == UAM_ERR_INVALID, "a setting that makes b faster refused");
    CHECK(uam_clock_node_set(a, 0, 1) == UAM_ERR_INVALID && uam_clock_node_set(a, 1, 0)
          == UAM_ERR_INVALID, "zero terms refused");
    CHECK(uam_clock_node_set(b, 5, 1) == UAM_ERR_INVALID, "b faster than the root refused");
    CHECK(uam_clock_node_set_parent(a, b) == UAM_ERR_INVALID
          && uam_clock_node_set_parent(a, a) == UAM_ERR_INVALID, "a parent below refused");
    CHECK(uam_clock_node_set_parent(a, x) == UAM_ERR_INVALID
          && uam_clock_node_set_parent(a, uam_machine_clock(o)) == UAM_ERR_INVALID,
          "another machine's clock refused");
    CHECK(uam_clock_node_set_parent(b, root) == UAM_ERR_INVALID, "b at 2/1 of the root refused");
    CHECK(uam_clock_now(a) == ca && uam_clock_now(b) == cb && t.when == when && t.armed,
          "the refusals changed nothing");
    /* the hart's clock: no gate closes above it */
    CHECK(uam_clock_gate(h, false) == UAM_ERR_INVALID && uam_clock_gate(g, false) == UAM_ERR_INVALID,
          "a gate above the hart's clock refused");
    CHECK(uam_clock_gate(a, false) == UAM_OK, "a gate elsewhere");
    CHECK(uam_clock_node_set_parent(g, a) == UAM_ERR_INVALID, "the hart's clock moved below a "
          "closed gate refused");
    CHECK(uam_clock_node_set_parent(g, b) == UAM_ERR_INVALID, "likewise below b");
    CHECK(t.when == UAM_SCHED_PARKED && t.armed && uam_clock_next(b) == 600, "b's timer parked");
    uam_clock_skip_to(root, 5000);
    CHECK(uam_clock_now(b) == cb && uam_clock_now(a) == ca, "gated counts stand");
    CHECK(uam_clock_gate(a, true) == UAM_OK && t.when == 5000 + 200, "open again: %llu",
          (unsigned long long)t.when);
    /* reparenting is a rescale too: b below g (1/3), a ratio 2/1 -> 2/3 */
    CHECK(uam_clock_node_set_parent(b, g) == UAM_OK, "b below g");
    CHECK(uam_clock_now(b) == cb && t.when == 5000 + 150, "b's timer at %llu",
          (unsigned long long)t.when);
    uam_clock_rate(b, &num, &den);
    CHECK(num == 2000000 && den == 3, "b's rate %llu/%llu", (unsigned long long)num,
          (unsigned long long)den);
    uam_clock_skip_to(root, 5150);
    n_fired = 0;
    uam_sched_run_due(uam_machine_sched(m));
    CHECK(n_fired == 1 && uam_clock_now(b) == 600, "fired at 600: %llu", (unsigned long long)uam_clock_now(b));
    uam_world_free(w);
    uam_log_set_threshold(UAM_LOG_WARN);
}

/* ---- snapshots ---------------------------------------------------------------------------- */

/* The counts of every clock, folded. */
static uint64_t counts_digest(const sim *s)
{
    uint64_t h = 0xcbf29ce484222325u;
    for (int i = 0; i < s->n; i++)
        h = (h ^ uam_clock_now(s->c[i])) * 0x100000001b3u;
    return h;
}

#define SNAP_TICKS 1500

/* Run seed's machine from tick `from` to SNAP_TICKS with random operations, the counts'
 * digest of every tick into dig. */
static void snap_run(sim *s, int from, uint64_t *dig)
{
    for (int k = from; k < SNAP_TICKS; k++) {
        sim_step(s);
        dig[k] = counts_digest(s);
        if (rnd_below(5) == 0)
            sim_op(s, false);
    }
}

static void test_snapshots(void)
{
    char path[512];
    const char *dir = getenv("TMPDIR");
    snprintf(path, sizeof(path), "%s/uam-test-clock-tree-%d.snap", dir && *dir ? dir : "/tmp",
             (int)getpid());
    static uint64_t dig_a[SNAP_TICKS], dig_b[SNAP_TICKS];
    static uint32_t log_a[1 << 12][2];
    unsigned checked = 0;
    for (int seed = 0; seed < 60; seed++) {
        /* A: uninterrupted. */
        sim a;
        const uint64_t seed_rng = 0x5eed0000u + (uint64_t)seed * 0x9e3779b97f4a7c15u;
        rng = seed_rng;
        if (!sim_new(&a, 2 + (int)rnd_below(MAXC - 1))) {
            CHECK(0, "seed %d: the machine", seed);
            sim_free(&a);
            continue;
        }
        n_fired = 0;
        snap_run(&a, 0, dig_a);
        const unsigned n_a = n_fired < UAM_ARRAY_LEN(log_a) ? n_fired : UAM_ARRAY_LEN(log_a);
        memcpy(log_a, fired_log, sizeof(log_a[0]) * n_a);
        sim_free(&a);

        /* B: the same run, a snapshot at tick S written to a file and read back, the run
         * on to the end; then restored and run on again from S. */
        sim b;
        rng = seed_rng;
        sim_new(&b, 2 + (int)rnd_below(MAXC - 1));
        const int S = 1 + (int)(((uint64_t)seed * 2654435761u) % (SNAP_TICKS - 1));
        n_fired = 0;
        for (int k = 0; k < S; k++) {
            sim_step(&b);
            dig_b[k] = counts_digest(&b);
            if (rnd_below(5) == 0)
                sim_op(&b, false);
        }
        uam_snapshot *snap = NULL, *loaded = NULL;
        CHECK(uam_snapshot_take(b.m, &snap) == UAM_OK, "seed %d: taken: %s", seed,
              uam_snapshot_error());
        CHECK(snap && uam_snapshot_save(snap, path) == UAM_OK
              && uam_snapshot_load(path, &loaded) == UAM_OK, "seed %d: saved and loaded", seed);
        unlink(path);
        const uint64_t rng_at = rng;
        const unsigned fired_at = n_fired;
        snap_run(&b, S, dig_b);
        CHECK(n_fired == n_a && !memcmp(fired_log, log_a, sizeof(log_a[0]) * n_a)
              && !memcmp(dig_a, dig_b, sizeof(dig_a)), "seed %d: taking a snapshot at %d "
              "changed the run", seed, S);
        for (int round = 0; round < 2 && loaded; round++) {
            CHECK(uam_snapshot_restore(b.m, round ? loaded : snap) == UAM_OK, "seed %d: restored: %s",
                  seed, uam_snapshot_error());
            CHECK(counts_digest(&b) == dig_a[S - 1], "seed %d: the counts restored at %d", seed, S);
            rng = rng_at;
            n_fired = fired_at;
            memset(dig_b, 0, sizeof(dig_b));
            snap_run(&b, S, dig_b);
            CHECK(n_fired == n_a && !memcmp(fired_log + fired_at, log_a + fired_at,
                                            sizeof(log_a[0]) * (n_a - fired_at))
                  && !memcmp(dig_a + S, dig_b + S, sizeof(dig_a[0]) * (SNAP_TICKS - S)),
                  "seed %d: restored at %d (%s), the run differs from the uninterrupted one",
                  seed, S, round ? "from the file" : "in memory");
            checked++;
        }
        uam_snapshot_free(snap);
        uam_snapshot_free(loaded);
        sim_free(&b);
    }

    /* Restoring into a machine whose nodes differ is refused at the brick list; one whose
     * nodes are the same but set otherwise takes the snapshot's settings. */
    sim p;
    rng = 7;
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_clock *a = uam_clock_node(m, "a", uam_machine_clock(m), 1, 2);
    uam_clock *b = uam_clock_node(m, "b", a, 1, 3);
    tm_sealed(m);
    cur_sched = uam_machine_sched(m);
    uam_clock_skip_to(uam_machine_clock(m), 600);
    CHECK(uam_clock_node_set(b, 2, 3) == UAM_OK && uam_clock_gate(a, false) == UAM_OK, "settings");
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "taken");
    struct { const char *n1, *n2; bool ok; const char *says; } other[] = {
        { "a", "b", true, NULL },
        { "a", "c", false, "brick" },
        { "b", "a", false, "brick" },
        { "a", NULL, false, "brick" },
        { NULL, NULL, false, "brick" },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(other); k++) {
        uam_machine *o = tm_new(&uam_isa_rv32);
        uam_clock *x = other[k].n1 ? uam_clock_node(o, other[k].n1, uam_machine_clock(o), 1, 1) : NULL;
        uam_clock *y = other[k].n2 ? uam_clock_node(o, other[k].n2, uam_machine_clock(o), 1, 5) : NULL;
        tm_sealed(o);
        cur_sched = uam_machine_sched(o);
        uam_log_set_threshold(other[k].ok ? UAM_LOG_WARN : (uam_log_level)-1);
        const uam_status st = uam_snapshot_restore(o, snap);
        uam_log_set_threshold(UAM_LOG_WARN);
        CHECK((st == UAM_OK) == other[k].ok && (other[k].ok || strstr(uam_snapshot_error(),
                                                                       other[k].says)),
              "nodes %s, %s: %s (%s)", other[k].n1 ? other[k].n1 : "-",
              other[k].n2 ? other[k].n2 : "-", uam_status_str(st), uam_snapshot_error());
        if (other[k].ok) {
            CHECK(y && x && uam_clock_parent(y) == x && uam_node_of(y)->mul == 2
                  && uam_node_of(y)->div == 3 && !uam_node_of(x)->open
                  && uam_clock_now(y) == uam_clock_now(b) && uam_clock_now(x) == uam_clock_now(a),
                  "the snapshot's settings, parents and counts");
        }
        tm_free(o);
    }
    uam_snapshot_free(snap);
    tm_free(m);
    (void)p;
    printf("snapshots: %u restores continue as the uninterrupted run\n", checked);
}

int main(void)
{
    test_exact();
    test_cycle_exact();
    test_refusals();
    test_tree();
    test_limits();
    test_snapshots();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

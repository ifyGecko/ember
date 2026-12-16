/*
 * test_clock_tree.c - The clock tree (uam/clock.h, REDESIGN 19.11): a node's count and the
 * tick of a count, checked against a reference that computes the same quantities in
 * 256-bit integers by schoolbook multiplication and bit-by-bit long division, over
 * adversarial ratios, times and counts.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"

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
    case 2:  v = rnd() >> (rnd() % 64); break;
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
    uam_clock c = { .sched = &s, .parent = &root, .running = true };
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
        const uint64_t got = uam_clock_count_at(&c, T);
        mism += got != want;
        CHECK(got == want, "count: t0 %llu c0 %llu %llu/%llu T %llu: %llu, the reference %llu",
              (unsigned long long)c.t0, (unsigned long long)c.c0, (unsigned long long)c.num,
              (unsigned long long)c.den, (unsigned long long)T, (unsigned long long)got,
              (unsigned long long)want);
        const uint64_t cnt = rnd() & 1 ? c.c0 + pick(UINT64_MAX) : pick(UINT64_MAX);
        const uint64_t wt = ref_tick(c.t0, c.c0, c.num, c.den, cnt);
        const uint64_t gt = uam_clock_tick_of(&c, cnt);
        mism += gt != wt;
        CHECK(gt == wt, "tick: t0 %llu c0 %llu %llu/%llu c %llu: %llu, the reference %llu",
              (unsigned long long)c.t0, (unsigned long long)c.c0, (unsigned long long)c.num,
              (unsigned long long)c.den, (unsigned long long)cnt, (unsigned long long)gt,
              (unsigned long long)wt);
        /* The two are inverses where neither saturates: the count reaches cnt at its tick
         * and not one tick before. */
        if (cnt > c.c0 && gt != UINT64_MAX && gt > c.t0
            && ref_count(c.t0, c.c0, c.num, c.den, gt) != UINT64_MAX) {
            CHECK(uam_clock_count_at(&c, gt) >= cnt && uam_clock_count_at(&c, gt - 1) < cnt,
                  "inverse: c %llu at tick %llu", (unsigned long long)cnt, (unsigned long long)gt);
        }
    }
    /* A stopped clock stands. */
    c.running = false;
    c.c0 = 77;
    CHECK(uam_clock_count_at(&c, c.t0 + 1000000) == 77, "a stopped clock's count stands");
    /* The root is the identity. */
    CHECK(uam_clock_count_at(&root, 12345) == 12345 && uam_clock_tick_of(&root, 999) == 999,
          "the root counts its ticks");
    printf("count/tick: %u mismatches against the reference\n", mism);
}

int main(void)
{
    test_exact();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

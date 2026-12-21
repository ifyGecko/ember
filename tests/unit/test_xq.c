/*
 * test_xq.c - The crossing queue (src/include/uam/xq.h, REDESIGN 22.4): one producer, one
 * consumer, records of any length in the order put, growing by segments.
 *
 * On one thread: an empty queue; order over many records of many lengths; growth (a
 * producer far ahead of its consumer, over many segments); the turn of a segment (records
 * that fill one exactly, that do not fit what is left, one larger than a segment, records
 * of length 0) taken in every interleaving of puts and takes up to a few segments; a
 * segment handed back and used again; clearing. Then a stress run on two threads, the
 * producer and the consumer at once, every record's length and bytes drawn from its
 * sequence number and checked as taken (the one place a second thread is started in step
 * 9's T2). Run under the thread sanitizer it reports any race between the two sides.
 *
 *   test_xq [RECORDS]   the stress run's record count (default 2000000)
 */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/xq.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

/* Record k: its length (0 to max) and its bytes, both from k. */
static size_t len_of(uint64_t k, size_t max)
{
    uint64_t x = k * 0x9e3779b97f4a7c15u;
    x ^= x >> 29;
    return (size_t)(x % (max + 1));
}

static uint8_t byte_of(uint64_t k, size_t i)
{
    return (uint8_t)(k * 131u + i * 7u + (k >> 8));
}

static bool put(uam_xq *q, uint64_t k, size_t len)
{
    uint8_t *p = uam_xq_reserve(q, len + 8);
    if (!p)
        return false;
    memcpy(p, &k, 8);
    for (size_t i = 0; i < len; i++)
        p[8 + i] = byte_of(k, i);
    uam_xq_commit(q);
    return true;
}

/* Take one record: it must be record k of length len. */
static bool take(uam_xq *q, uint64_t k, size_t len)
{
    size_t got;
    const uint8_t *p = uam_xq_peek(q, &got);
    if (!p || got != len + 8)
        return false;
    uint64_t kk;
    memcpy(&kk, p, 8);
    bool ok = kk == k && ((uintptr_t)p & 7) == 0;
    for (size_t i = 0; ok && i < len; i++)
        ok = p[8 + i] == byte_of(k, i);
    uam_xq_pop(q);
    return ok;
}

static void empty(void)
{
    uam_xq q;
    CHECK(uam_xq_init(&q, 0), "init");
    size_t len = 99;
    CHECK(uam_xq_peek(&q, &len) == NULL && uam_xq_empty(&q), "a new queue is empty");
    CHECK(put(&q, 1, 0), "put");
    CHECK(!uam_xq_empty(&q), "one record");
    CHECK(take(&q, 1, 0), "the record of length 0");
    CHECK(uam_xq_empty(&q) && uam_xq_empty(&q), "empty again, looked at twice");
    /* a record of no bytes at all */
    CHECK(uam_xq_reserve(&q, 0) != NULL, "reserve 0");
    uam_xq_commit(&q);
    CHECK(uam_xq_peek(&q, &len) != NULL && len == 0, "a record of 0 bytes");
    uam_xq_pop(&q);
    CHECK(uam_xq_empty(&q), "empty after it");
    uam_xq_fini(&q);
}

/* Many records of lengths 0 to max, put in rounds of `burst`, each round taken whole. */
static void order(size_t seg, size_t max, unsigned burst, uint64_t total)
{
    uam_xq q;
    CHECK(uam_xq_init(&q, seg), "init");
    uint64_t in = 0, out = 0;
    bool ok = true;
    while (out < total && ok) {
        for (unsigned b = 0; b < burst && in < total; b++, in++)
            ok = ok && put(&q, in, len_of(in, max));
        for (; out < in && ok; out++)
            ok = take(&q, out, len_of(out, max));
    }
    CHECK(ok && out == total && uam_xq_empty(&q), "order: seg %zu max %zu burst %u: %llu of %llu",
          seg, max, burst, (unsigned long long)out, (unsigned long long)total);
    uam_xq_fini(&q);
}

/* Growth: everything put before anything is taken. */
static void growth(void)
{
    uam_xq q;
    CHECK(uam_xq_init(&q, 64), "init");
    const uint64_t n = 100000;
    bool ok = true;
    for (uint64_t k = 0; k < n && ok; k++)
        ok = put(&q, k, len_of(k, 40));
    CHECK(ok, "puts");
    for (uint64_t k = 0; k < n && ok; k++)
        ok = take(&q, k, len_of(k, 40));
    CHECK(ok && uam_xq_empty(&q), "growth: %llu records over many segments",
          (unsigned long long)n);
    /* and again, the segments made the first time freed and made anew */
    for (uint64_t k = 0; k < n && ok; k++)
        ok = put(&q, k, 3);
    for (uint64_t k = 0; k < n && ok; k++)
        ok = take(&q, k, 3);
    CHECK(ok && uam_xq_empty(&q), "growth again");
    uam_xq_fini(&q);
}

/* The turn of a segment (128 bytes: two cache lines; a record is its 8-byte word, its
 * number (8) and its bytes, rounded up to lines, so one of up to 48 bytes takes a line
 * and one of 49 to 112 both): every interleaving of up to six puts and takes over records
 * that fill a segment exactly (two of one line, or one of two), that do not fit what is
 * left, larger than a segment (200), and empty. */
static void edges(void)
{
    static const size_t lens[] = { 48, 0, 8, 112, 200, 48, 49, 0, 47, 64 };
    const unsigned nl = sizeof(lens) / sizeof(lens[0]);
    unsigned cases = 0;
    bool ok = true;
    for (unsigned pattern = 0; pattern < (1u << 12) && ok; pattern++) {
        uam_xq q;
        if (!uam_xq_init(&q, 128))
            return;
        uint64_t in = 0, out = 0;
        for (unsigned bit = 0; bit < 12 && ok; bit++) {
            if (pattern >> bit & 1) {
                ok = put(&q, in, lens[in % nl]);
                in++;
            } else if (out < in) {
                ok = take(&q, out, lens[out % nl]);
                out++;
            } else {
                ok = uam_xq_empty(&q);
            }
        }
        for (; out < in && ok; out++)
            ok = take(&q, out, lens[out % nl]);
        ok = ok && uam_xq_empty(&q);
        uam_xq_fini(&q);
        cases++;
    }
    CHECK(ok, "edges: every interleaving of 12 puts and takes (%u)", cases);
}

/* A segment the consumer finished goes back to the producer and is used again: with the
 * two in step the queue never holds more than two segments, and a long stream allocates
 * nothing after the first turns (seen by the address sanitizer's leak check, and here by
 * the records being right). */
static void spare(void)
{
    uam_xq q;
    CHECK(uam_xq_init(&q, 128), "init");
    bool ok = true;
    for (uint64_t k = 0; k < 50000 && ok; k++)
        ok = put(&q, k, len_of(k, 100)) && take(&q, k, len_of(k, 100));
    CHECK(ok && uam_xq_empty(&q), "a stream in step");
    /* a spare too small for the next record is let go and a fitting one made */
    ok = put(&q, 1, 1000) && put(&q, 2, 5000) && take(&q, 1, 1000) && take(&q, 2, 5000);
    CHECK(ok && uam_xq_empty(&q), "records larger than a segment, one after another");
    uam_xq_fini(&q);
}

static void clear(void)
{
    uam_xq q;
    CHECK(uam_xq_init(&q, 64), "init");
    for (uint64_t k = 0; k < 1000; k++)
        put(&q, k, len_of(k, 60));
    uam_xq_clear(&q);
    CHECK(uam_xq_empty(&q), "cleared");
    CHECK(put(&q, 7, 5) && take(&q, 7, 5) && uam_xq_empty(&q), "used after clearing");
    uam_xq_clear(&q);
    CHECK(uam_xq_empty(&q), "an empty queue cleared");
    uam_xq_fini(&q);
}

/* ---- two threads ------------------------------------------------------------------- */

typedef struct stress {
    uam_xq   q;
    uint64_t n;
    size_t   max;
    atomic_bool fail;
} stress;

static void *producer(void *arg)
{
    stress *s = arg;
    for (uint64_t k = 0; k < s->n; k++)
        if (!put(&s->q, k, len_of(k, s->max))) {
            atomic_store(&s->fail, true);
            break;
        }
    return NULL;
}

static void stress_run(uint64_t n, size_t seg, size_t max)
{
    stress s = { .n = n, .max = max };
    atomic_init(&s.fail, false);
    CHECK(uam_xq_init(&s.q, seg), "init");
    pthread_t t;
    CHECK(pthread_create(&t, NULL, producer, &s) == 0, "start the producer");
    uint64_t k = 0, spins = 0;
    while (k < n && !atomic_load(&s.fail)) {
        size_t len;
        const uint8_t *p = uam_xq_peek(&s.q, &len);
        if (!p) {
            spins++;
            continue;
        }
        uint64_t kk;
        memcpy(&kk, p, 8);
        const size_t want = len_of(k, max);
        bool ok = len == want + 8 && kk == k;
        for (size_t i = 0; ok && i < want; i++)
            ok = p[8 + i] == byte_of(k, i);
        uam_xq_pop(&s.q);
        if (!ok) {
            CHECK(false, "stress: record %llu wrong (len %zu, number %llu)",
                  (unsigned long long)k, len, (unsigned long long)kk);
            break;
        }
        k++;
    }
    pthread_join(t, NULL);
    CHECK(!atomic_load(&s.fail) && k == n && uam_xq_empty(&s.q),
          "stress: segments of %zu, records up to %zu bytes: %llu of %llu taken (%llu empty "
          "looks)", seg, max, (unsigned long long)k, (unsigned long long)n,
          (unsigned long long)spins);
    uam_xq_fini(&s.q);
}

int main(int argc, char **argv)
{
    const uint64_t n = argc > 1 ? strtoull(argv[1], NULL, 0) : 2000000;
    empty();
    order(64, 56, 1, 20000);
    order(64, 300, 7, 20000);
    order(4096, 120, 1000, 200000);
    order(0, 5000, 33, 20000);
    growth();
    edges();
    spare();
    clear();
    stress_run(n, 64, 40);
    stress_run(n, 4096, 200);
    stress_run(n / 20, 256, 3000);
    printf("test_xq: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

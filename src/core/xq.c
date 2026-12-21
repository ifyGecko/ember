/*
 * xq.c - A crossing queue (xq.h): one producer, one consumer, records of any length in
 * the order put, growing by segments.
 *
 * A segment holds records back to back from its first cache line on: each an 8-byte word,
 * then its bytes, the whole rounded up to cache lines (XQ_LINE). The word is 0 until the
 * producer commits the record, then its length + 1 (release); a segment comes to the
 * producer zeroed. So a record is the only thing the two sides share in its lines: the
 * consumer finds it committed in the line it reads anyway, with no count of the producer's
 * to read, and the producer writes no line the consumer is reading another record from.
 * `next` is the segment the producer went on to (release, set once, after its last commit
 * here). The consumer frees nothing the producer may still touch: it leaves a segment only
 * once it has seen `next`, and hands it back through `spare`, which the producer takes
 * (and zeroes) when it needs room.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/xq.h"

#define XQ_LINE 64u   /* a record's granule, and where a segment's records begin */

struct uam_xq_seg {
    _Atomic(uam_xq_seg *) next;
    size_t                cap;     /* bytes of records, from seg_data on */
};

#define HDR 8u

static unsigned char *seg_data(uam_xq_seg *s)
{
    return (unsigned char *)s + XQ_LINE;
}

static _Atomic uint64_t *word_at(uam_xq_seg *s, size_t pos)
{
    return (_Atomic uint64_t *)(void *)(seg_data(s) + pos);
}

static size_t rec_bytes(size_t len)
{
    return (HDR + len + (XQ_LINE - 1)) & ~(size_t)(XQ_LINE - 1);
}

/* A segment of cap bytes of records (a multiple of XQ_LINE), its words 0. */
static uam_xq_seg *seg_new(size_t cap)
{
    uam_xq_seg *s = aligned_alloc(XQ_LINE, XQ_LINE + cap);
    if (!s)
        return NULL;
    atomic_init(&s->next, NULL);
    s->cap = cap;
    memset(seg_data(s), 0, cap);
    return s;
}

bool uam_xq_init(uam_xq *q, size_t seg_bytes)
{
    memset(q, 0, sizeof(*q));
    q->seg_bytes = seg_bytes ? (seg_bytes + XQ_LINE - 1) & ~(size_t)(XQ_LINE - 1) : 4096;
    atomic_init(&q->spare, NULL);
    q->head = q->tail = seg_new(q->seg_bytes);
    return q->head != NULL;
}

void uam_xq_fini(uam_xq *q)
{
    uam_xq_seg *s = q->head;
    while (s) {
        uam_xq_seg *n = atomic_load_explicit(&s->next, memory_order_relaxed);
        free(s);
        s = n;
    }
    free(atomic_load_explicit(&q->spare, memory_order_relaxed));
    memset(q, 0, sizeof(*q));
}

void *uam_xq_reserve(uam_xq *q, size_t len)
{
    if (len > SIZE_MAX / 2)
        return NULL;
    const size_t need = rec_bytes(len);
    uam_xq_seg *t = q->tail;
    if (t->cap - q->wpos < need) {
        /* go on to a segment of its own: the one handed back, if it fits */
        uam_xq_seg *s = atomic_exchange_explicit(&q->spare, NULL, memory_order_acquire);
        if (s && s->cap < need) {
            free(s);
            s = NULL;
        }
        if (s) {
            atomic_store_explicit(&s->next, NULL, memory_order_relaxed);
            memset(seg_data(s), 0, s->cap);   /* the consumer saw its words, not 0 */
        } else if (!(s = seg_new(need > q->seg_bytes ? need : q->seg_bytes))) {
            return NULL;
        }
        /* after the last commit into t: the consumer looks at t's word again on seeing it */
        atomic_store_explicit(&t->next, s, memory_order_release);
        q->tail = t = s;
        q->wpos = 0;
    }
    q->wneed = need;
    q->wlen = len;
    return seg_data(t) + q->wpos + HDR;
}

void uam_xq_commit(uam_xq *q)
{
    atomic_store_explicit(word_at(q->tail, q->wpos), (uint64_t)q->wlen + 1, memory_order_release);
    q->wpos += q->wneed;
    q->wneed = 0;
}

const void *uam_xq_peek(uam_xq *q, size_t *len)
{
    for (;;) {
        uam_xq_seg *h = q->head;
        uint64_t w = q->rpos < h->cap
                     ? atomic_load_explicit(word_at(h, q->rpos), memory_order_acquire) : 0;
        if (w) {
            *len = (size_t)(w - 1);
            q->rneed = rec_bytes((size_t)(w - 1));
            return seg_data(h) + q->rpos + HDR;
        }
        uam_xq_seg *n = atomic_load_explicit(&h->next, memory_order_acquire);
        if (!n)
            return NULL;
        /* the producer committed into h before it linked n: what the first look missed
         * is seen now */
        if (q->rpos < h->cap && atomic_load_explicit(word_at(h, q->rpos), memory_order_relaxed))
            continue;
        q->head = n;
        q->rpos = 0;
        free(atomic_exchange_explicit(&q->spare, h, memory_order_acq_rel));
    }
}

void uam_xq_prefetch(uam_xq *q)
{
    uam_xq_seg *h = q->head;
    if (q->rpos < h->cap)
        __builtin_prefetch(seg_data(h) + q->rpos);
}

void uam_xq_pop(uam_xq *q)
{
    q->rpos += q->rneed;
    q->rneed = 0;
}

void uam_xq_clear(uam_xq *q)
{
    size_t len;
    while (uam_xq_peek(q, &len))
        uam_xq_pop(q);
}

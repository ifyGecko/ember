/*
 * xq.c - A crossing queue (xq.h): one producer, one consumer, records of any length in
 * the order put, growing by segments.
 *
 * A segment holds records back to back from data[0]: each an 8-byte length, then its
 * bytes, padded to 8. `fill` is how far the producer has committed (release); `next` the
 * segment it went on to (release, set once, after its last commit here). The consumer
 * frees nothing the producer may still touch: it leaves a segment only once it has seen
 * `next`, and hands it back through `spare`, which the producer takes when it needs room.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/xq.h"

struct uam_xq_seg {
    _Atomic(uam_xq_seg *) next;
    _Atomic size_t        fill;
    size_t                cap;     /* bytes of data */
    _Alignas(8) unsigned char data[];
};

#define HDR 8u

static size_t rec_bytes(size_t len)
{
    return HDR + ((len + 7u) & ~(size_t)7u);
}

static uam_xq_seg *seg_new(size_t cap)
{
    uam_xq_seg *s = malloc(sizeof(*s) + cap);
    if (!s)
        return NULL;
    atomic_init(&s->next, NULL);
    atomic_init(&s->fill, 0);
    s->cap = cap;
    return s;
}

bool uam_xq_init(uam_xq *q, size_t seg_bytes)
{
    memset(q, 0, sizeof(*q));
    q->seg_bytes = seg_bytes ? (seg_bytes + 7u) & ~(size_t)7u : 4096;
    if (q->seg_bytes < 64)
        q->seg_bytes = 64;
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
        if (!s && !(s = seg_new(need > q->seg_bytes ? need : q->seg_bytes)))
            return NULL;
        atomic_store_explicit(&s->next, NULL, memory_order_relaxed);
        atomic_store_explicit(&s->fill, 0, memory_order_relaxed);
        /* after the last commit into t: the consumer reads t's fill again on seeing it */
        atomic_store_explicit(&t->next, s, memory_order_release);
        q->tail = t = s;
        q->wpos = 0;
    }
    const uint64_t l = len;
    memcpy(t->data + q->wpos, &l, HDR);
    q->wneed = need;
    return t->data + q->wpos + HDR;
}

void uam_xq_commit(uam_xq *q)
{
    q->wpos += q->wneed;
    q->wneed = 0;
    atomic_store_explicit(&q->tail->fill, q->wpos, memory_order_release);
}

const void *uam_xq_peek(uam_xq *q, size_t *len)
{
    for (;;) {
        uam_xq_seg *h = q->head;
        if (q->rpos < atomic_load_explicit(&h->fill, memory_order_acquire)) {
            uint64_t l;
            memcpy(&l, h->data + q->rpos, HDR);
            *len = (size_t)l;
            q->rneed = rec_bytes((size_t)l);
            return h->data + q->rpos + HDR;
        }
        uam_xq_seg *n = atomic_load_explicit(&h->next, memory_order_acquire);
        if (!n)
            return NULL;
        /* the producer committed into h before it linked n: what the first look missed
         * is seen now */
        if (q->rpos < atomic_load_explicit(&h->fill, memory_order_relaxed))
            continue;
        q->head = n;
        q->rpos = 0;
        free(atomic_exchange_explicit(&q->spare, h, memory_order_acq_rel));
    }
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

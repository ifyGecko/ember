/*
 * xq.h - A crossing queue (REDESIGN 22.4): one producer and one consumer, of records of
 * any length, in the order put, growing by segments the producer allocates and the
 * consumer frees, so that the producer never waits for room. Internal to the library.
 *
 * What a world's crossing events travel through between machines of two thread groups:
 * one queue per (sending machine, receiving machine). The producer is the sender's thread,
 * the consumer the receiver's; each side's calls are its own (never two producers, never
 * two consumers), and the two sides may run at once on two threads.
 *
 *   producer   rec = uam_xq_reserve(q, len); fill rec[0, len); uam_xq_commit(q);
 *   consumer   while ((rec = uam_xq_peek(q, &len))) { use rec[0, len); uam_xq_pop(q); }
 *
 * The orders: a record begins with a word that is 0 until its commit stores the length
 * with release, and a peek loads it with acquire, so a record peeked is whole; nothing
 * else of the producer's is read for it (no count of the segment's), and a record takes
 * whole cache lines, so each event the queue carries moves the lines of its record and no
 * other between the two threads. The producer links a new segment (release) only after
 * its last commit into the old one; the consumer, seeing the link (acquire), reads the
 * old one's next word again before it leaves it, so nothing committed there is passed
 * over. A segment the consumer has finished goes back to the producer through one spare
 * slot (an exchange on each side, once a segment; the producer zeroes it), so a steady
 * stream allocates nothing. A record is 8-byte aligned (it follows its word, which begins
 * a cache line); its length may be up to SIZE_MAX / 2 (a segment is made to fit one
 * larger than the queue's segment size).
 */
#ifndef UAM_XQ_H
#define UAM_XQ_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct uam_xq_seg uam_xq_seg;

typedef struct uam_xq {
    /* the producer's */
    _Alignas(64) uam_xq_seg *tail;      /* the segment it writes into */
    size_t      wpos;                   /* where the next record goes in it */
    size_t      wneed;                  /* the record reserved: its bytes, 0: none */
    size_t      wlen;                   /* ... and its length */
    size_t      seg_bytes;              /* a segment's size, from uam_xq_init */
    /* the consumer's */
    _Alignas(64) uam_xq_seg *head;      /* the segment it reads from */
    size_t      rpos;                   /* where the next record is in it */
    size_t      rneed;                  /* the record peeked: its bytes, 0: none */
    /* between the two: a finished segment handed back */
    _Alignas(64) _Atomic(uam_xq_seg *) spare;
} uam_xq;

/* An empty queue whose segments hold seg_bytes (0: 4096; rounded up to cache lines) of
 * records. false: out of memory. uam_xq_fini frees it (both sides done). */
bool        uam_xq_init(uam_xq *q, size_t seg_bytes);
void        uam_xq_fini(uam_xq *q);
/* Producer: room for a record of len bytes (NULL: out of memory, nothing reserved), then
 * the record made visible. One reserved at a time. */
void       *uam_xq_reserve(uam_xq *q, size_t len);
void        uam_xq_commit(uam_xq *q);
/* Consumer: the first record and its length (NULL: none committed), then let it go. */
const void *uam_xq_peek(uam_xq *q, size_t *len);
void        uam_xq_pop(uam_xq *q);
/* Consumer: a hint that the first record is to be peeked soon (its line fetched while the
 * consumer does something else: several queues' first records fetched at once). */
void        uam_xq_prefetch(uam_xq *q);
/* Consumer: whether a record is committed (a peek without the record). */
static inline bool uam_xq_empty(uam_xq *q)
{
    size_t len;
    return uam_xq_peek(q, &len) == NULL;
}
/* Drop every record committed; with both sides quiet (a snapshot restored). */
void        uam_xq_clear(uam_xq *q);

#endif /* UAM_XQ_H */

/*
 * uam/positions.h - The positions of a peripheral bus: its numbered places, one target each.
 *
 * The core's header (not installed), for the bus bricks (i2c.c). A position is a needing port
 * end "t<k>" of the bus's brick, to which the board joins a target's offer or a slot's. Which
 * of them a transfer goes to is a mask, one bit a position, that the bus keeps in `sel`: what
 * sets a bit is the bus's own (an address answered, a select line). The code here declares
 * the ends, walks the joined ones of a mask, tells the bus when a slot changes what is
 * behind one, and saves the mask.
 *
 * The references live in the bus's own allocation, after its struct (uam_positions_size), so
 * nothing is freed apart from it.
 *
 * Dependencies: machine_core.h.
 */
#ifndef UAM_POSITIONS_H
#define UAM_POSITIONS_H

#include "uam/machine_core.h"

#define UAM_POSITIONS_MAX 64u

typedef struct uam_positions {
    unsigned      n;
    uint64_t      sel;          /* the selected ones */
    uam_port_ref *ref;          /* [n], filled by sealing and by slots */
    /* A slot changed, in the run, what is behind position k: ref[k] is what it is now
     * (not joined: nothing). An exchange tells twice, empty in between. Not called while
     * sealing or restoring, which leave the bus's own state to it. */
    void        (*moved)(uam_device *bus, unsigned k);
    uam_device   *bus;
} uam_positions;

/* A bus's allocation: its struct of `size` bytes, then the references. */
static inline size_t uam_positions_size(size_t size, unsigned n)
{
    const size_t a = _Alignof(uam_port_ref);
    return (size + a - 1) / a * a + n * sizeof(uam_port_ref);
}
/* Whether a bus called `name` can have n positions; logged if not. */
bool uam_positions_valid(const char *what, const char *name, unsigned n);
/* Declare the ends of bus, created with uam_positions_size(size, n) bytes. */
void uam_positions_init(uam_positions *p, uam_device *bus, size_t size, unsigned n,
                        const uam_port_type *type, void (*moved)(uam_device *bus, unsigned k));

/* Every position. */
static inline uint64_t uam_positions_all(const uam_positions *p)
{
    return ~UINT64_C(0) >> (64 - p->n);
}
/* The first joined position of *left, taken out of it: its number in *k, its reference
 * returned; NULL: none is left. */
static inline const uam_port_ref *uam_positions_next(const uam_positions *p, uint64_t *left,
                                                     unsigned *k)
{
    while (*left) {
        *k = (unsigned)__builtin_ctzll(*left);
        *left &= *left - 1;
        if (uam_port_joined(&p->ref[*k]))
            return &p->ref[*k];
    }
    return NULL;
}

/* The count (a machine with another refuses the record) and the mask. */
void uam_positions_save(const uam_positions *p, uam_state_writer *w);
void uam_positions_restore(uam_positions *p, uam_state_reader *r);
/* For the bus's describe op: a line for each joined position. */
void uam_positions_describe(const uam_positions *p, void (*line)(void *ctx, const char *text),
                            void *ctx);

#endif /* UAM_POSITIONS_H */

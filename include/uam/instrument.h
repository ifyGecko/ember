/*
 * uam/instrument.h - Instruments: bricks placed on a hart, an address space or a whole
 * machine, which observe or alter what it executes.
 *
 * Coverage, a run-time MMIO rule and the other tools that live inside a machine are
 * instruments: each is a brick of kind UAM_KIND_INSTRUMENT, made by its own create
 * function, which takes the machine, a name and a target and returns the brick:
 *
 *     uam_instrument *cov = uam_coverage_create_blocks(m, "coverage", NULL, &state, NULL);
 *     ...
 *     uam_instrument_remove(cov);
 *
 * A create function calls uam_instrument_new with its type's ops, as a device's calls
 * uam_device_new:
 *
 *     static const uam_instrument_ops my_counter_ops = {
 *         .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "my-counter",
 *                    .destroy = my_counter_destroy },
 *     };
 *     my_counter *c = uam_instrument_new(m, name, sizeof(*c), &my_counter_ops, target);
 *
 * Target: a hart, an address space, or NULL for the whole machine (every hart, the
 * first space), as the instrument's type allows; its create function refuses the others.
 *
 * Placing and removing. An instrument is placed and removed at any time, before or after
 * sealing, between runs or, while the machine runs, from a hook; what it changes in the
 * translated code is discarded as the instrument's type says. It is not one of the bricks
 * sealing lists (uam_machine_next): the machine keeps its instruments in the order placed,
 * apart (uam_machine_ninstruments, uam_machine_instrument_at). Its name is unique among
 * the machine's bricks and instruments together: placing a name either already has is
 * refused, with a line naming both (uam_machine_find finds an instrument too, and so does
 * uam_world_find as "machine/name"). A hart is not placed once an instrument is on a hart
 * or the whole machine (uam_machine_add_hart). Removing it calls its type's destroy op,
 * which takes off whatever it hooked, then frees it; its machine removes those left, the
 * last placed first, when it is freed.
 *
 * Observing or altering. An instrument that only watches (coverage, a trace) leaves the
 * guest computing what it computes without it: it is placed and removed at will and is no
 * part of a snapshot's brick list. One that changes what the guest computes (an MMIO rule
 * standing in for a device, a hook that replaces a firmware function) is altering: its
 * type says so with UAM_BRICK_ALTERING, or, where it depends on what the instrument holds,
 * answers per instance with its `altering` op. The altering instruments placed when a
 * snapshot is taken follow the sealed bricks in its brick list, in the order placed, and a
 * machine whose altering instruments are not those refuses it (snapshot.h). Stopping a run
 * is not altering.
 *
 * State. An instrument whose state a snapshot keeps (an MMIO rule's registers) gives its
 * type save and restore ops and names the record with uam_instrument_save_as: the record
 * is a state part of the machine (uam_machine_add_state, "state/RECORD" in the stream,
 * after those added before it), written and read through the brick's ops, and it goes
 * with the instrument.
 *
 * Dependencies: brick.h.
 */
#ifndef UAM_INSTRUMENT_H
#define UAM_INSTRUMENT_H

#include "uam/brick.h"

typedef struct uam_instrument {
    uam_brick  brick;    /* first member; authors read, never write */
    uam_brick *target;   /* its hart or address space; NULL: the whole machine */
} uam_instrument;

typedef struct uam_instrument_ops {
    uam_brick_type brick;   /* .kind = UAM_KIND_INSTRUMENT; UAM_BRICK_ALTERING if it always
                             * alters */
    /* Optional: whether this instance alters the guest now (a rule set of which a rule
     * stores). With UAM_BRICK_ALTERING set it is not asked. */
    bool (*altering)(const uam_instrument *i);
} uam_instrument_ops;

/*
 * What an instrument's create function calls: `size` bytes (at least
 * sizeof(uam_instrument)), zeroed, beginning with the instrument's uam_instrument, the name
 * copied into the same allocation, placed in m after the instruments it has, on `target`
 * (a hart or an address space of m; NULL: the whole machine). At any time, sealed or not.
 * NULL, with the reason logged: the name is not [a-z0-9_.-]+, a brick or an instrument of
 * m has it already (the line names both), `ops` is not an instrument's, the target is not
 * a hart or a space of m, or out of memory.
 */
void      *uam_instrument_new(uam_machine *m, const char *name, size_t size,
                              const uam_instrument_ops *ops, uam_brick *target);
/* Take the instrument out of its machine: its record goes (uam_instrument_save_as), its
 * type's destroy op takes off what it hooked, then it is freed. NULL: nothing. */
void       uam_instrument_remove(uam_instrument *i);
uam_brick *uam_instrument_target(const uam_instrument *i);
/* Whether it alters the guest now: its type's UAM_BRICK_ALTERING, else its altering op. */
bool       uam_instrument_altering(const uam_instrument *i);
/*
 * Keep the instrument's state in snapshots as the machine's state part `record` (copied;
 * the record "state/RECORD" in the stream), through its type's save and restore ops, which it must have. Once per instrument.
 * UAM_ERR_INVALID: no save or restore op, a record already named, or the machine has a
 * state part of that name (logged); UAM_ERR_NOMEM.
 */
uam_status uam_instrument_save_as(uam_instrument *i, const char *record);

/* The machine's instruments in the order placed: how many, instrument i (NULL beyond the
 * last), and the one called `name` (NULL: none). */
unsigned        uam_machine_ninstruments(const uam_machine *m);
uam_instrument *uam_machine_instrument_at(const uam_machine *m, unsigned i);
uam_instrument *uam_machine_find_instrument(const uam_machine *m, const char *name);
/* The first of its instruments, in the order placed, whose type is `type` ("coverage",
 * "history", ...; NULL: none). For a tool that reaches an instrument it did not place. */
uam_instrument *uam_machine_find_instrument_type(const uam_machine *m, const char *type);

/* The brick as an instrument, or NULL if it is not one (or is NULL). */
static inline uam_instrument *uam_brick_instrument(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_INSTRUMENT ? (uam_instrument *)(void *)b : NULL;
}

#endif /* UAM_INSTRUMENT_H */

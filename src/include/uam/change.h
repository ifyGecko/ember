/*
 * uam/change.h - A change of what is in one of a machine's places (internal): an occupant in a
 * slot (slot.h), a medium in a drive (media.h). One implementation (src/machine/change.c) of
 * how such a change is asked for and when it is made, for both (REDESIGN 25.2, 25.8).
 *
 * What a place may hold is numbered from 1 in the order declared; 0 is nothing. The place
 * keeps what is in it and makes the change (`make`); this keeps what was asked for:
 *
 *   - in the run (uam_change_request): one request, for a tick of the machine's root clock,
 *     carried out by a timer of that clock. A later one replaces it. State: the place saves it
 *     (uam_change_save) and restores it;
 *   - from outside the run (uam_change_outside): input. A host's timer of the class
 *     UAM_TIMER_ORDER_INPUT makes it at the tick after the one the machine's clock shows, the
 *     last thing of its tick, and the world's recorder writes it to its log
 *     (uam_record_change_). It is in no snapshot, and a restore drops it. A machine asleep in a
 *     world of several is woken for it, and it enters the tick after the time it is woken at.
 *     Refused while a replay follows its log, after a recorder stopped its input, and on a
 *     world of the threaded runner.
 *
 * Every place is on its machine's list (uam_machine.changes), in the order made: the sources
 * a recorder takes, and what the world's runner looks at when it wakes a machine.
 *
 * Dependencies: machine_core.h.
 */
#ifndef UAM_CHANGE_H
#define UAM_CHANGE_H

#include "uam/machine_core.h"

/* The class a log gives the place as a source (record.h, format 4). */
enum { UAM_CHANGE_SLOT = 16, UAM_CHANGE_DRIVE = 17 };

typedef struct uam_change uam_change;

typedef struct uam_change_ops {
    uint8_t     cls;                    /* UAM_CHANGE_* */
    const char *item;                   /* what it holds: "occupant" */
    const char *items;                  /* "occupants" */
    const char *at_power_on;            /* the call that says what is in at power-on */
    /* The name of the k-th thing declared, from 1; NULL beyond the last. */
    const char *(*name)(const uam_change *c, uint32_t k);
    /* Item k in (0: nothing), now, between two blocks. What is in already: nothing. */
    void (*make)(uam_change *c, uint32_t k);
} uam_change_ops;

struct uam_change {
    const uam_change_ops *ops;
    uam_machine *m;
    const char  *name;          /* the place's, as a log and the tools have it; its owner's */
    bool         pending;       /* a request stands: for `want`, at the timer's tick */
    uint32_t     want;
    uam_timer    t;
    uint32_t     in_want;       /* a change from outside not entered yet, for this one: */
    uam_timer    in_t;          /* ... entered by this timer (a host's: in no snapshot) */
    bool         in_waits;      /* ... or, not armed, once the world wakes the machine */
    uam_change  *next;          /* on the machine's list */
};

/* c, zeroed or not, becomes a place of m, last on its list; `name` is kept, not copied. */
void       uam_change_init(uam_change *c, uam_machine *m, const uam_change_ops *ops,
                           const char *name);
/* Both timers off, c off the machine's list. */
void       uam_change_fini(uam_change *c);

/* The index of the item called `name`; 0: there is none. */
uint32_t   uam_change_find(const uam_change *c, const char *name);
/* Log that `what` (NULL: "none") is not one of the place's, with a list of those that are. */
void       uam_change_unknown(const uam_change *c, const char *what);

/* slot.h and media.h say when, and what is refused; k is one of the place's items, or 0. */
uam_status uam_change_request(uam_change *c, uint32_t k, uint64_t when);
uam_status uam_change_outside(uam_change *c, uint32_t k);
/* Whether one asked for from outside has not entered, then for what and when (UINT64_MAX:
 * once the world has woken the machine). */
bool       uam_change_asked(const uam_change *c, uint32_t *k, uint64_t *when);
/* One asked for from outside is dropped. */
void       uam_change_forget(uam_change *c);

/* The request that stands: a bool, the item, the timer. A restore drops what was asked for
 * from outside; an item beyond `n` fails the reader. */
void       uam_change_save(const uam_change *c, uam_state_writer *w);
void       uam_change_restore(uam_change *c, uam_state_reader *r, uint32_t n);

#endif /* UAM_CHANGE_H */

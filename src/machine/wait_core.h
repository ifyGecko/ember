/*
 * wait_core.h - The waits of the scripted input file (input.h), of a program and of the
 * monitor (wait.h): one grammar and one meaning. Internal to ember (wait.c; the places and
 * conditions are the rules engine's, rules.c). It shows no layout of the core's, so that the
 * script and the monitor, which are built without the core's headers, can include it.
 */
#ifndef UAM_WAIT_CORE_H
#define UAM_WAIT_CORE_H

#include "uam/hart.h"
#include "uam/machine.h"

/* ---- the words ----------------------------------------------------------------------- */

typedef enum uam_wait_kind {
    UAM_WAIT_NONE,
    UAM_WAIT_TIME,     /* wait TIME */
    UAM_WAIT_AT,       /* at TIME */
    UAM_WAIT_FRAME,    /* frame N */
    UAM_WAIT_FRAMES,   /* wait N frames */
    UAM_WAIT_ON,       /* on WHERE[,...][,count=N] */
    UAM_WAIT_POLL,     /* poll TIME [hart=NAME] COND */
} uam_wait_kind;

typedef struct uam_wait_words {
    uam_wait_kind kind;
    uint64_t      value;   /* a time's, a frame's number, how many frames or arrivals */
    uint32_t      unit;    /* a time's: 0 ticks, else how many nanoseconds one is */
    char         *text;    /* ON: the place, without count=; POLL: the condition */
    bool          virt;    /* ON: accesses to a virtual range */
} uam_wait_words;

/* The wait `line` says; false with the reason in why. *is: the line's first word is a wait's
 * (false: nothing done, nothing said). Free it (uam_wait_free) after true. */
bool uam_wait_parse(uam_wait_words *w, const char *line, bool *is, char *why, size_t n);
void uam_wait_free(uam_wait_words *w);

/* What m lacks for w (frames it does not declare, a frame past the horizon): false, and why.
 * Places and conditions are read by the calls below. */
bool uam_wait_fits(const uam_wait_words *w, const uam_machine *m, char *why, size_t n);
/* The tick w passes at, reached at m's time now; POLL: its first look. At or before now: at
 * once. (ON: none, UINT64_MAX.) */
uint64_t uam_wait_due(const uam_wait_words *w, uam_machine *m);
/* A time in m's ticks, rounded up; saturated at the horizon. */
uint64_t uam_wait_ticks(uint64_t value, uint32_t unit, uam_clock *clock);
/* The next look of a poll that looked at `due`. */
uint64_t uam_wait_next_look(const uam_wait_words *w, uam_machine *m, uint64_t due);

/* ---- places reached (rules.c) ---------------------------------------------------------- */

/* The rules of `on` waits in machine m, which are no instrument of it: they take no action,
 * have no state of their own, and only one of them counts at a time (watch). fn is called on
 * each arrival at that one whose conditions hold, where a rule's actions would run. */
typedef struct uam_rules uam_wait_rules;
typedef struct uam_wait_cond uam_wait_cond;
typedef uam_hook_action (*uam_wait_fn)(void *ctx);

/* Where a virtual range was in memory when its rule was armed. */
typedef struct uam_wait_piece { uint64_t pa, len, off; } uam_wait_piece;
typedef struct uam_wait_pieces { uint32_t n; uam_wait_piece *p; } uam_wait_pieces;

uam_wait_rules *uam_wait_rules_new(uam_machine *m, uam_wait_fn fn, void *ctx);
/* The rule of a wait's text, read and not armed: its index, or -1 and why. */
int   uam_wait_rules_add(uam_wait_rules *rs, const char *text, char *err, size_t errlen);
/* Every rule hooked or watching (those that are stay): the k-th virtual access rule over the
 * pieces at[k] where that has some, else as the machine maps its range now. false: *bad's
 * could not, why in err, and none stands. */
bool  uam_wait_rules_stand(uam_wait_rules *rs, const uam_wait_pieces *at, size_t n_at, int *bad,
                           char *err, size_t errlen);
bool  uam_wait_rules_standing(const uam_wait_rules *rs);
void  uam_wait_rules_lift(uam_wait_rules *rs);
/* Rule i counts from now (-1: none). */
void  uam_wait_rules_watch(uam_wait_rules *rs, int i);
/* The pieces of the k-th virtual access rule (n 0: not armed; free out->p). false: no memory. */
bool  uam_wait_rules_pieces(const uam_wait_rules *rs, size_t k, uam_wait_pieces *out);
/* machine: it is still there, to take the rules out of. */
void  uam_wait_rules_free(uam_wait_rules *rs, bool machine);

/* A poll's condition ("[hart=NAME ]COND"); NULL and why. true: it is not 0 now; `what` names it
 * in the one line a condition that cannot be worked out is told in. */
uam_wait_cond *uam_wait_cond_new(uam_machine *m, const char *text, char *err, size_t errlen);
bool  uam_wait_cond_true(uam_wait_cond *c, const char *what);
void  uam_wait_cond_free(uam_wait_cond *c);

/* ---- a run until a wait passes (wait.c) -------------------------------------------------- */

/* What uam_machine_run_until and the monitor's `until` keep while they run machine m: the run
 * is paused at the wait's tick by its time limit, which the guest cannot see, never by a timer. */
typedef struct uam_until {
    uam_machine    *m;
    uam_wait_words        w;
    uam_wait_rules *rules;
    uam_wait_cond  *cond;
    uint64_t        due;       /* the tick to pause at (UINT64_MAX: none yet) */
    uint64_t        left;      /* arrivals still to come */
    bool            passed;
    uint64_t        stops;     /* run.hook_stops as this run began */
    uint64_t        looks, icount;   /* looks in a row with no instruction between them */
    uint64_t        saved_max, saved_sleep;
} uam_until;

typedef enum uam_until_said {
    UAM_UNTIL_NOT_MINE,   /* the run stopped for a reason of its own */
    UAM_UNTIL_GO_ON,      /* a pause of the wait's: run again */
    UAM_UNTIL_PASSED,
    UAM_UNTIL_STUCK,      /* a poll looked max_stall times and no instruction ran: a livelock */
} uam_until_said;

/* Begin (passed may be set at once); false: refused, and why. End it whatever happened. */
bool uam_until_begin(uam_until *u, uam_machine *m, const char *wait, char *why, size_t n);
/* Set m's time limit for the next run: the wait's tick, `limit` (0: none) or the limit m had,
 * whichever is first. */
void uam_until_bound(uam_until *u, uint64_t limit);
uam_until_said uam_until_after(uam_until *u, uam_stop_reason why);
void uam_until_end(uam_until *u);

#endif /* UAM_WAIT_CORE_H */

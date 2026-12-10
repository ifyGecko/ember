/*
 * uam/guard.h - Guarded and watched guest memory.
 *
 * A guard is a byte range that the processors' data accesses must not touch, in the
 * directions it names (read, write or both). Any access that overlaps the range hits
 * it, so a 4-byte load that starts two bytes before a guard counts. What a hit does
 * is the guard's action:
 *   STOP   the access does not happen and uam_machine_run returns UAM_STOP_GUARD with
 *          the processor at the faulting instruction (resuming re-executes it): a
 *          debugger's watchpoint that fires before the access, whatever the guest's
 *          own exception handling would have done
 *   FAULT  the access does not happen and the processor takes the bus fault an
 *          unmapped address raises (UAM_EXC_LOAD_FAULT / UAM_EXC_STORE_FAULT), for
 *          the guest to handle or an exception observer to catch
 *   LOG    the access happens; it is only recorded, and printed to the machine's
 *          guard log (a watchpoint)
 * Every hit is recorded (uam_machine_guard_last_hit, uam_machine_guard_hits) and
 * passed to the guard observers.
 *
 * Guards are held by a guard set, an observing instrument (instrument.h, type "guards") on
 * one address space: uam_guard_set_create places it, uam_guard_add and uam_guard_remove
 * put guards in it and take them out (that is not placing: it costs what adding and
 * removing the watches costs, which the fuzz harness does for every input), and
 * uam_instrument_remove takes the set off with its guards. Guards sit on the physical
 * addresses of the set's space, and so see the accesses of the harts that execute there
 * (and of nothing else). A virtual range is translated as the first hart of that space
 * (uam_space_hart) maps its data accesses when the guard is added (the store mapping for
 * a write-only guard, else the load one, else the debug view), a page at a time; a later
 * change of mapping does not move it. On AVR and PIC a virtual address is therefore a
 * data-space address, as the firmware uses it; p: reaches the space directly. A
 * physical guard may sit on any space, a hart's register space included (an MSR the
 * hart reads). Instruction fetches, debug accesses (gdb, --dump-mem) and DMA
 * (uam_space_dma_*) are exempt. Every access to a guarded page goes through the
 * space's slow path (the JIT's direct memory access is off for that page). Guards are
 * configuration, not machine state: snapshots neither save nor restore them, and
 * they stay in place across a restore. A STOP or FAULT guard ends a run or faults an
 * access; neither is altering in the instrument's sense (a guard never changes guest data
 * but by refusing an access), so a guard set is never in a snapshot's brick list.
 *
 * Built on watches (uam_space_add_watch, UAM_WATCH_FAULT) and the core's request to stop
 * at the faulting instruction.
 *
 * Dependencies: machine.h.
 */
#ifndef UAM_GUARD_H
#define UAM_GUARD_H

#include <stdio.h>

#include "uam/machine.h"

typedef enum uam_guard_action {
    UAM_GUARD_STOP,
    UAM_GUARD_FAULT,
    UAM_GUARD_LOG,
} uam_guard_action;

const char *uam_guard_action_str(uam_guard_action a);   /* "stop", "fault", "log" */

/* uam_guard_spec.dir */
enum {
    UAM_GUARD_READ  = UAM_WATCH_READ,
    UAM_GUARD_WRITE = UAM_WATCH_WRITE,
    UAM_GUARD_RW    = UAM_WATCH_READ | UAM_WATCH_WRITE,
};

typedef struct uam_guard_spec {
    uint64_t         addr, len;   /* the range [addr, addr + len); len > 0 */
    bool             phys;        /* addr is physical (else virtual, as the first hart of
                                   * the space maps it) */
    unsigned         dir;         /* UAM_GUARD_READ and/or UAM_GUARD_WRITE */
    uam_guard_action action;
    const char      *name;        /* copied; NULL: "guardN" */
} uam_guard_spec;

/* What a hit is. ACCESS: an access to a guard added here. The others come from the
 * return guard (uam_frames_guard) and from guarded heaps (heap.h). */
typedef enum uam_guard_kind {
    UAM_GUARD_ACCESS,
    UAM_GUARD_RETURN,            /* a return to an address no call returns to */
    UAM_GUARD_HEAP_REDZONE,      /* an access just outside a live heap block */
    UAM_GUARD_HEAP_FREED,        /* an access inside a freed block */
    UAM_GUARD_HEAP_WILD,         /* an access to heap memory never handed out */
    UAM_GUARD_HEAP_DOUBLE_FREE,  /* a free of a block already freed */
    UAM_GUARD_HEAP_BAD_FREE,     /* a free of an address that starts no block */
} uam_guard_kind;

const char *uam_guard_kind_str(uam_guard_kind k);   /* "access", "return", "heap-redzone", ... */

typedef struct uam_guard_hit {
    uam_guard_kind   kind;
    int              id;          /* the guard's (0: not a guard added here) */
    const char      *name;        /* valid while the guard exists */
    uam_guard_action action;
    unsigned         cpu;         /* the processor that made the access (index) */
    const char      *hart;        /* its hart's name, as the lines print it (NULL: a
                                   * processor of no hart, printed cpuN) */
    uint64_t         pc;          /* STOP, once uam_machine_run has returned: the faulting
                                   * instruction. Otherwise the processor's pc when the
                                   * access was made (the start of its block, which may
                                   * be earlier than the instruction) */
    uint64_t         addr;        /* where the access starts, in the guard's address space
                                   * (virtual if the guard is), so addr - start is how far
                                   * into the guard it is (negative: it starts before) */
    uint64_t         start, len;  /* the guard's range, as given */
    uint64_t         paddr;       /* where the access starts, physically */
    unsigned         size;        /* bytes */
    bool             is_write;
    uint64_t         val;         /* a write's value (stored for LOG, refused otherwise);
                                   * LOG reads: the value read; 0 otherwise */
    /* RETURN: addr is where the return went; size is 0. HEAP_*: start and len are the
     * block the access (or the free) is about (len 0: none nearby), site[0] is where that
     * block was allocated and site[1] where it was freed, as the board gave them to the
     * heap (0: not known); a bad or double free has size 0 and addr the address freed. */
    uint64_t         site[2];
} uam_guard_hit;

/* A guard set, the instrument `name`, on `target`: an address space of m (its brick,
 * uam_space_brick), or NULL for the machine's first. Placed at any time, sealed or not;
 * several may share a space. NULL with an error line: a target that is not a space of m, a
 * name taken, out of memory. */
uam_instrument *uam_guard_set_create(uam_machine *m, const char *name, uam_brick *target);
/* Add a guard to the set; returns its id (> 0, unique in the machine), or -1 with err
 * saying why (not a guard set, a virtual range the space's first hart does not map or a
 * virtual one on a space no hart executes in, len 0, an empty dir, out of memory). */
int  uam_guard_add(uam_instrument *set, const uam_guard_spec *spec, char *err, size_t errlen);
/* Take guard `id` out of the set (false: the set has none of that id); all of them. */
bool uam_guard_remove(uam_instrument *set, int id);
void uam_guard_remove_all(uam_instrument *set);

/*
 * Guards written as text (the runner's --guard and --watch, a fuzz route):
 *
 *   [p:]ADDR[-BEFORE][+AFTER][:r|w|rw][,stop|,fault|,log][,name=NAME]
 *
 * The range is [ADDR - BEFORE, ADDR + AFTER), around the anchor ADDR: "0x1000+16" is
 * the 16 bytes from 0x1000, "0x1000-16" the 16 before it, "0x1000-16+16" both, and a
 * bare "0x1000" the one byte there. Numbers are C literals (0x.., decimal); BEFORE and
 * AFTER take a K/M suffix. p: makes ADDR physical. The direction defaults to rw, the
 * action to `default_action`, the name to the text before the first ','. The text names
 * no space: the guard goes in the set's.
 */
bool uam_guard_parse(const char *text, uam_guard_action default_action, uam_guard_spec *spec,
                     char *name, size_t namelen, char *err, size_t errlen);
int  uam_guard_add_text(uam_instrument *set, const char *text, uam_guard_action default_action,
                        char *err, size_t errlen);

/*
 * Report a hit found by something other than a guard of a set (the return guard and
 * the guarded heap do; a board's own check may): it becomes the last hit, counts, and
 * gets the hit's action - STOP ends the run with UAM_STOP_GUARD, LOG prints a line -
 * then the observer is told. hit->cpu and hit->pc must be set. `in_access`: called from
 * a bus watch refusing an access, so that STOP reports the faulting instruction's pc
 * (as for a guard); otherwise the run stops at the next instruction boundary and
 * hit->pc stays as given.
 */
void uam_machine_guard_report(uam_machine *m, const uam_guard_hit *hit, bool in_access);

/*
 * The return guard, on call tracking (frames.h, uam_frames_create): report a return, on a
 * hart `frames` covers, to an address that no call returns to, with `action` (STOP or
 * LOG); off again with on false. uam_frames_add_return_site makes `pc` a valid return
 * target (for code that jumps through a return instruction on purpose).
 * UAM_ERR_INVALID: `frames` is not call tracking, or another action.
 */
uam_status uam_frames_guard(uam_instrument *frames, bool on, uam_guard_action action);
uam_status uam_frames_add_return_site(uam_instrument *frames, uint64_t pc);

/* The most recent hit (NULL before the first), and how many there have been. */
const uam_guard_hit *uam_machine_guard_last_hit(const uam_machine *m);
uint64_t             uam_machine_guard_hits(const uam_machine *m);

/* Called on every hit, after it is recorded, from inside the access: it must not
 * add or remove guards or watches. Any number of observers (a subscriber list, common.h):
 * called in the order added; add returns an id (>= 0; -1 when out of memory), remove
 * takes that id off (inside a call round too: the one removed is not called again). */
typedef void (*uam_guard_observer_fn)(void *ctx, uam_machine *m, const uam_guard_hit *hit);
int  uam_machine_add_guard_observer(uam_machine *m, uam_guard_observer_fn fn, void *ctx);
void uam_machine_remove_guard_observer(uam_machine *m, int id);

/* Where LOG hits are printed, one line each (default stderr; NULL: nowhere). */
void uam_machine_set_guard_log(uam_machine *m, FILE *out);
/* The one-line description used there, without a newline:
 * "guard NAME (ACTION): HART pc 0x.. write 4 at 0x.. (+0) value 0x..". */
void uam_guard_hit_format(const uam_guard_hit *hit, char *buf, size_t n);
/* What happened, without who and where: "write 1 at 0x...: 1 past the end of the 24-byte
 * block at 0x..., allocated at 0x...", "returns to 0x..., which no call returns to". */
void uam_guard_hit_describe(const uam_guard_hit *hit, char *buf, size_t n);

#endif /* UAM_GUARD_H */

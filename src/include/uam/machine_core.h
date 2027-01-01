/*
 * uam/machine_core.h - The machine's layout, and the core's ways into it.
 *
 * The core's header (not installed): struct uam_machine, the descriptors that stand for
 * its harts, address space and clock as bricks, and the functions that reach the core
 * objects behind them (the bus, the scheduler, an executor). Boards, devices and tools
 * hold the handles and call the functions of machine.h, hart.h, space.h and clock.h; the
 * core and its unit tests include this.
 *
 * Dependencies: world.h (and link.h), machine.h, bus.h, sched.h, cpu.h, exec.h.
 */
#ifndef UAM_MACHINE_CORE_H
#define UAM_MACHINE_CORE_H

#include "uam/bus.h"
#include "uam/cpu.h"
#include "uam/exec.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/sched.h"
#include "uam/signal.h"
#include "uam/state.h"
#include "uam/wire.h"
#include "uam/world.h"
#include "uam/xq.h"

/*
 * A hart, the machine's address space and its clock as bricks: each is a small
 * descriptor the machine holds, pointing at the core object it stands for, and the
 * handle boards, devices and tools hold (uam_hart *, uam_space *, uam_clock *). The core
 * objects stay where they are and keep their layout, so nothing the executor reads
 * moves or grows.
 */
struct uam_hart {
    uam_brick      brick;
    uam_brick_type type;       /* kind hart; its type is the ISA's name */
    char          *name;       /* the name it was placed under ("hart0" ..) */
    uam_cpu       *cpu;        /* the hart's own, allocated with it */
    uam_exec      *exec;
    uam_space     *space;      /* the space it executes in (uam_hart_set_space); NULL: the
                                * machine's first. cpu->bus is filled from it at sealing */
    uam_space    **reg_spaces; /* its register spaces (uam_hart_reg_space), one per entry
                                * of isa->reg_spaces, NULL where none was asked for; NULL
                                * until the first is */
    uint64_t       arch_id;    /* the id its guest reads (uam_hart_set_arch_id): its index
                                * unless the board set another */
    uint64_t       reset_pc;   /* where a reset starts it (uam_hart_set_reset_pc), if
                                * own_reset_pc; otherwise the machine's reset pc */
    bool           own_reset_pc;
    uam_hart_caches caches;    /* uam_hart_set_caches; a kept hart's scope state
                                * (cpu->dtlb_scope) is allocated at sealing */
    bool           unit_cost;  /* uam_hart_set_unit_cost */
    bool           bus_timing; /* uam_hart_set_bus_timing; exec->b.bus from sealing */
    /* uam_machine_count_helpers: HELPER ops executed, one count per entry of the ISA's
     * helper table (NULL: not counting, the default). Not state. */
    uint64_t      *helper_calls;
    /* uam_hart_set_stepped (stepped.h, stepped.c): the stepped interpreter's placement, a
     * test executor; NULL on every other hart. Last: no offset anything reads moves. */
    struct uam_stepped *stepped;
    /* The cycles devices stalled the hart by (uam_device_stall), ever: a diagnostic
     * (uam_hart_stalled_cycles, the runner's --trace mmio), not state. */
    uint64_t       stalled;
    struct uam_hart_view *views;   /* what uam_hart_offer_dma_map offered (dma_map.c), or NULL */
};

/* A hart's views (dma_map.c): sealing's check of their privileges, and their end. */
void uam_hart_views_fit(uam_hart *h, uam_fit *f);
void uam_hart_views_free(uam_hart *h);

struct uam_space {             /* type "bus"; the machine's first is named "bus" */
    uam_brick brick;
    uam_bus  *bus;
    char     *name;            /* a further space's (uam_space_new), owned with its bus */
    uam_hart *regs_of;         /* a register space: the hart it belongs to (device regions
                                * only; the hart is the master of every access) */
    uint32_t  n_windows;       /* remote windows onto it (remote.c): after sealing, a change
                                * of its map is checked against their ranges */
};

/* Remote windows (remote.c), a change of an owner's map after sealing: whether region r
 * of s enabled as `on` and placed at `base` leaves every window onto s on RAM or ROM
 * (UAM_ERR_INVALID, logged with `what`, the region untouched, if not); whether a region
 * that is no memory (`what`: an alias of a device's region, a rule) mapped at [base, +size)
 * of s at priority prio is decoded nowhere in a window's range (under memory of its
 * priority or above there). Called only for a space with windows onto it (n_windows),
 * after sealing. */
uam_status uam_remote_check_place(uam_space *s, uam_region *r, bool on, uint64_t base,
                                  const char *what);
uam_status uam_remote_check_map(uam_space *s, const char *what, const char *name,
                                uint64_t base, uint64_t size, int prio);

/* struct uam_clock, the machine's clock and its clock nodes as bricks: sched.h. */

/* Clock nodes (clock_node.c): sealing derives each node's ratio and starts its epoch, once
 * every join is carried out and before the bricks' seal ops; the machine going frees them. */
void uam_machine_clocks_seal(uam_machine *m);
void uam_machine_clocks_free(uam_machine *m);
/* The machine's clock becomes the timeline of a machine whose hart counts on a cycle
 * clock (its brick type "timeline", machine.c), at sealing. */
void uam_machine_clock_timeline(uam_machine *m);

/* What a tool asked of the world before it was sealed (uam_world_require), checked again
 * at sealing. */
typedef struct uam_world_need_rec {
    unsigned    needs;
    const char *who;
} uam_world_need_rec;

/* Where sealing stands (uam_world_seal). */
typedef enum uam_seal_phase {
    UAM_SEAL_OPEN,       /* not sealed: joins are recorded */
    UAM_SEAL_JOINING,    /* phases 3 and 4: a joining call is carried out at once */
    UAM_SEAL_FIXED,      /* phase 5 on: sealed */
    UAM_SEAL_REFUSED,    /* refused, or a join failed: the world can only be freed */
} uam_seal_phase;

/* The world: its machines, in the order created, and the hub their nodes are attached to
 * (NULL until asked for). */
/* Where the world's turns left a machine (uam_world_run), and what the runner keeps of it
 * during a run (turn_runner.c). Each in cache lines of its own (runner->turns is allocated
 * so): on the threaded runner a machine's record is written after each of its turns by its
 * worker and read mostly by it, and one sharing a line with the next machine's
 * moves that line between their workers at every turn. */
typedef struct uam_turn {
    _Alignas(64) uam_machine *m;
    /* The turn state, in the world's snapshot of a world of several (its record "turn/NAME",
     * snapshot.c). */
    bool            done, parked;
    uint64_t        seen;       /* messages its node had received when it parked */
    uam_stop_reason reason;
    /* Made at each uam_world_run from the machine's clock and the graph: its clock's now,
     * its world time, the earliest it can act (act: its time; a waiting machine the earliest
     * a message can reach it; a stopped one never), and its grant. */
    uint64_t        now, time, act, grant;
    /* Where a turn of it must reach for it to move (uam_turn_need): time + 1, or past where
     * a hart on a cost table stopped short of its last turn's limit would end the
     * instruction it stands before (REDESIGN 22.17). Made after each turn and at each run's
     * start (time + 1 then: a turn finds it again). */
    uint64_t        need;
    uint64_t        hz, per_tick;   /* its clock's rate; world units a tick when whole, or 0 */
    unsigned        g_first, g_n;   /* the groups it is in: runner->mgroups[g_first, +g_n) */
    int             member;         /* its node's member of the world's hub (-1: none) */
} uam_turn;

/* The lookahead graph (21.2), made at sealing: a group is a set of machines each of which
 * hears every other, a message from member j taking at least `lat` world units to arrive
 * (a bus of the world's hub: a machine is in it once, at the least latency of its ports on
 * it). The two least of act + lat over a group's members give every member's bound. */
typedef struct uam_turn_member {
    unsigned machine;
    uint64_t lat;
} uam_turn_member;

typedef struct uam_turn_group {
    unsigned first, n;          /* runner->gmembers[first, +n) */
    uint64_t best1, best2;      /* the least and the second least act + lat */
    unsigned best1_of;          /* the machine of best1 */
} uam_turn_group;

/* What a machine publishes after each turn (REDESIGN 22.3), alone in its cache line: the
 * world time from which it may act (UAM_LINK_NEVER: stopped or done, it bounds nobody) and
 * whether it waits for what reaches it, written only by the thread that runs the machine.
 * The turn runner publishes act and state (a test reads them, uam_world_published) and
 * reads none of it. The threaded runner (threaded_runner.c) makes its grants from them and
 * keeps beside them, in a second cache line (the first is written after every turn and
 * read by other threads; this one the publisher only reads, mostly), written also by other
 * threads: `sleepers` (a bit per worker asleep until it publishes) and `park` (1: parked
 * and counted out of the machines that may run; a sender's exchange to 0 wakes it). Their
 * orders are threaded_runner.c's. */
enum { UAM_PUB_RUNNING = 0, UAM_PUB_PARKED = 1 };
typedef struct uam_pub {
    _Alignas(64) _Atomic uint64_t act;        /* written after every turn */
    _Atomic uint32_t state;
    _Alignas(64) _Atomic uint64_t sleepers;   /* written seldom */
    _Atomic uint32_t park;
} uam_pub;

/* The world's runner (turn_runner.c): a brick of the world, of no machine. */
typedef struct uam_runner {
    uam_brick        brick;
    uam_turn        *turns;     /* each machine's, in the order created (made at sealing) */
    unsigned         n_turns;
    void            *host;      /* the host loop attached (uam_host_attach); NULL: none */
    void           (*host_gone)(void *host);   /* told when the world is freed first */
    uam_turn_group  *groups;
    unsigned         n_groups;
    uam_turn_member *gmembers;
    unsigned        *mgroups;   /* each machine's groups, by uam_turn.g_first */
    uint64_t        *mact;      /* act by hub member, for uam_link_hub_release */
    unsigned         n_mact;
    uint64_t         unit_hz;   /* world units a second */
    unsigned         n_parked;
    int              end;       /* uam_world_end */
    /* uam_world_stop asked for: from a device, a hook or a signal handler, or on the
     * threaded runner (thr) from any thread. Stored with release after its status (here;
     * on the threaded runner in its own atomic, copied here when a run ends stopped); the
     * run reads it once a turn, relaxed, and takes it with an acquiring exchange (the
     * status is read after it). On one worker the turn runner's code also reads it at each
     * machine's host poll (threaded_runner.c, solo_poll). */
    _Atomic bool     stop;
    int64_t          stop_status;
    int              running;   /* the machine in a turn (-1: none) */
    bool             stop_injected;
    int64_t          stop_had;  /* its stop status when the world's stop was injected */
    bool             stopped;   /* the last run ended by uam_world_stop */
    int              ended_by;  /* the machine whose stop ended the last run (-1: none) */
    /* Remote windows (remote.c): each reader and owner pair once, owners read by nothing
     * first; the bound of catching each machine up (xb, by machine: the least time a
     * machine other than its reader can reach it); whether a catch-up ran in the turn
     * (the owners' times are read again after it); the owner whose stop in a catch-up
     * ends the run (-1: none). n_win 0: no window, none of it used. */
    struct uam_turn_window { unsigned reader, owner; } *win;
    unsigned         n_win;
    uint64_t        *xb;
    bool             caught;
    int              end_pending;
    /* The host loop's wait for host input when every machine waits (a world of several
     * machines: uam_world_set_host_wait); NULL: none, such a run ends. */
    bool           (*host_wait)(void *host);
    int              caught_stop;   /* the reader of the last run's stop in a catch-up (-1) */
    int              step_i;        /* uam_world_step: its machine (-1: none) */
    bool             resumed;       /* uam_world_resume since the last run */
    uint64_t         step_left;     /* ... the instructions it has still to retire */
    uam_pub         *pub;           /* each machine's published slot (made at sealing) */
    struct uam_threaded *thr;       /* the threaded runner's (threaded_runner.c); NULL: the
                                     * turn runner */
    bool             threads_on;    /* its runs go on two workers or more (set at sealing):
                                     * the turn runner's paths leave the turns' shared counts
                                     * and a catch-up's bookkeeping to it */
    /* The last uam_world_run: its until_time, and whether it ended there (a recorder's
     * closing record, record.h). */
    uint64_t         last_until;
    bool             last_bounded;
} uam_runner;

struct uam_world {
    uam_machine **machines;
    unsigned      n;
    uam_runner   *runner;       /* placed, or made by sealing; NULL before */
    uam_brick    *own, *own_last;   /* the world's own bricks (its runner, its backends), in
                                     * the order placed, linked through brick.next */
    uam_brick    *sealing;      /* the brick whose seal op runs; NULL outside one */
    uam_link_hub *hub;
    uam_seal_phase phase;
    uam_world_need_rec *needs;  /* uam_world_require before sealing */
    unsigned      n_needs;
    char          fit_error[320];   /* the first refusal of the last failed check */
    /* Crossing events (crossing.c, REDESIGN 22.4): whether those between machines of two
     * thread groups go through crossing queues (uam_world_set_crossing_queues, before
     * sealing); each machine's thread group, by index (made at sealing when they do). */
    bool          xq_on;
    unsigned     *xgroup;
    /* The world's recorder or replayer (record.c; NULL: none): the one placed. */
    struct uam_record_brick *rec;
    /* While a world's snapshot is restored (snapshot.c): for each machine of the snapshot,
     * by its index there, the index of the machine of that name here (machines are matched
     * by name), which a cross wire's change in flight names its sender by (wire.c); NULL:
     * none, or the same order. */
    const uint32_t *restore_src;
    uint32_t        restore_src_n;
};

/* A join recorded by a board (world.h), carried out at sealing. */
typedef enum uam_join_kind {
    UAM_JOIN_MAP,        /* uam_space_map_device, uam_space_map_romd */
    UAM_JOIN_UNMAPPED,   /* uam_space_set_unmapped */
    UAM_JOIN_CLOCK,      /* uam_device_set_clock */
    UAM_JOIN_LINE,       /* uam_wire */
    UAM_JOIN_PORT,       /* uam_port_join */
    UAM_JOIN_DOMAIN,     /* uam_reset_domain_add, and a domain's parent */
} uam_join_kind;

#define UAM_JOIN_KINDS 6u

typedef struct uam_join {
    uam_join_kind   kind;
    bool            done;       /* carried out */
    uam_brick      *from;       /* the brick the join starts at: the device mapped, the
                                 * fallback (NULL: none), the device clocked, the brick of
                                 * the wire's output */
    uam_device     *dev;        /* MAP, UNMAPPED, CLOCK: the device (NULL: no fallback) */
    uam_space      *space;      /* MAP, UNMAPPED */
    uint64_t        base, size; /* MAP */
    uam_map_attrs   attrs;      /* MAP; attrs.name is the region's name, always set: `name` */
    char           *name;       /* MAP: the join's own copy of the region's name (freed with
                                 * the join; the bus copies it again when it maps) */
    bool            romd;       /* MAP: a ROM device, its first contents in data[0, len) */
    uint8_t        *data;       /*      (owned by the join, freed once carried out) */
    size_t          len;
    uam_clock      *clock;      /* CLOCK */
    uam_line       *out, *in;   /* LINE: the wire's two ends (`from` is out's brick) */
    struct uam_cross_wire *cross;   /* LINE: a cross wire, its brick (NULL: within one machine) */
    uam_port       *need, *offer;   /* PORT: its two ends (`from` is need's brick) */
    uam_brick      *domain;     /* DOMAIN: the reset domain `from` is under (recorded in the
                                 * domain's machine; carried out, it stays as the record) */
} uam_join;

/*
 * A line end (wire.h), owned by its brick: an output is a signal the brick drives, an
 * input a sink. A wire brick's ends are marked `many` where they take any number of
 * wires (an OR's in, a fan-out's out); a fan-out's out has no signal of its own, a branch
 * is made for each wire drawn from it.
 */
struct uam_line {
    uam_brick      *brick;
    char           *name;
    bool            out;
    bool            many;
    uam_signal     *signal;     /* an output's; NULL: a fan-out's out */
    uam_signal_sink sink;       /* an input's */
    void           *ctx;
    unsigned        input;
    bool            driven;     /* an input a tool holds high (uam_line_drive) */
};

typedef struct uam_line_set {   /* a brick's ends, in the order published */
    uam_line **v;
    unsigned   n, cap;
} uam_line_set;

/*
 * Cross wires (wire.h, uam_wire_cross; wire.c). A cross wire is a brick of its output's
 * machine; its end in the receiving machine (the signal that hands the input what has
 * arrived) and the changes in flight to it are that machine's inbox's, so that each
 * machine owns what its sinks are called from. The output's signal (or the fan-out's
 * branch it runs from) has the first cross wire from it as its sink's context; the others
 * from it follow through `next`.
 */
typedef struct uam_cross_end {
    uam_signal             rx;      /* the level the input has been handed; its sink */
    struct uam_cross_wire *wire;    /* NULL once the world is going (uam_world_cross_cut) */
    uint32_t               index;   /* in its inbox */
} uam_cross_end;

typedef struct uam_cross_wire {
    uam_brick              brick;
    uam_line              *out, *in;
    uint64_t               latency_ps;  /* as declared */
    uint64_t               lat;         /* in world units, rounded up (at sealing) */
    uint64_t               hz, per_tick, unit;  /* the sending machine's time (turn_runner) */
    uint32_t               src;         /* the sending machine's index in the world */
    uam_signal            *from;        /* what it runs from, once carried out */
    struct uam_cross_wire *next;        /* the next cross wire from `from` */
    uam_cross_end         *end;         /* its end, once carried out; NULL once cut */
    struct uam_cross_inbox *inbox;      /* the receiving machine's, likewise */
    uint64_t               changes;     /* changes sent */
    struct uam_xin        *xin;         /* the crossing queue its changes go through to the
                                         * receiving machine (crossing.c); NULL: put in
                                         * its inbox at once */
} uam_cross_wire;

/* A change in flight: due at `tick` of the receiving machine, its time in the world, the
 * sending machine, the end it reaches and the level. */
typedef struct uam_cross_change {
    uint64_t tick, time;
    uint32_t src, end;
    int      level;
} uam_cross_change;

typedef struct uam_cross_inbox {
    uam_machine       *m;
    uam_timer          t;
    uam_cross_end    **ends;            /* in the order carried out */
    uint32_t           n_ends;
    uam_cross_change  *q;               /* [head, head + n), by (time, src), stable */
    size_t             head, n, cap;
    uint64_t           hz, per_tick, unit;   /* the receiving machine's time */
    uint64_t           late;            /* changes that arrived after their tick */
} uam_cross_inbox;

/* A change into ib (wire.c): in (time, src) order after the changes of that key in flight,
 * its timer armed; on the receiving machine's thread (a crossing queue's take-in) or, within
 * a thread group, the sender's. */
void uam_cross_put(uam_cross_inbox *ib, uint64_t time, uint32_t src, uint32_t end, int level);

/* Carried out by uam_wire_carry_out (a join with `cross`). uam_world_cross_cut: before the
 * machines of a world go, every cross wire lets go of its output and its end, so that no
 * machine reaches into one already freed; uam_machine_cross_fini frees m's inbox. */
void       uam_world_cross_cut(uam_world *w);
/* Place the brick of a cross wire from out to in in out's machine (seal.c records the join):
 * named "OUTBRICK.OUTLINE", ".2" and on after it where taken. */
uam_status uam_cross_wire_place(uam_line *out, uam_line *in, uint64_t latency_ps,
                                uam_cross_wire **made);
void       uam_machine_cross_fini(uam_machine *m);
/* Whether a cross wire runs from or into brick b (a device being removed). */
bool       uam_brick_cross_wired(const uam_brick *b);

/* Line ends and wire bricks (wire.c). */
void       uam_brick_lines_free(uam_brick *b);
/* Carry out a wire (a LINE join with ends): its drivers known to the wire bricks it
 * touches, the signal connected. UAM_ERR_INVALID (logged) for ends the wrong way round or
 * of two machines, which only a wire drawn while sealing runs the seal ops reaches. */
uam_status uam_wire_carry_out(uam_join *j);
/* After a restore: each wire brick's outputs set from its restored drivers, no sink
 * called. Nothing to do in a machine without wire bricks. */
void       uam_machine_wires_relevel(uam_machine *m);
/* A restore drives no line (state.h). uam_machine_lines_mute, before the records are read:
 * every output of m's bricks loses its sink, so that uam_signal_set sets the level and
 * reaches nothing, in m or across a cross wire, and a request for a reset is passed over
 * (machine.c, reset_domain.c); false: out of memory, nothing muted.
 * uam_machine_lines_unmute, once the harts' restored ops have run: the sinks again, no sink
 * called. Between the two no wire is drawn, dropped or tapped. uam_machine_mutes_drop: the
 * list of outputs the first restore made (an end published, a brick taken off m). */
bool       uam_machine_lines_mute(uam_machine *m);
void       uam_machine_lines_unmute(uam_machine *m);
void       uam_machine_mutes_drop(uam_machine *m);
/* Device b is leaving machine m (uam_machine_remove_device): every wire to or from its
 * ends goes, and the wire bricks forget its signals and sinks. */
void       uam_machine_wires_drop(uam_machine *m, uam_brick *b);
/* Place brick b, allocated and typed by its kind's code, at the end of m's list (machine.c):
 * refused with a line as every placing is (a name not valid or taken, the world sealed). */
uam_status uam_machine_place_brick(uam_machine *m, uam_brick *b);
/* Free a wire brick (machine destroy). */
void       uam_wire_brick_free(uam_brick *b);
/* "machine/brick:line" into buf. */
const char *uam_line_world_path(const uam_line *l, char *buf, size_t n);
/* Tools on the lines: a system reset (release: every input a tool holds is handed back to
 * its wires, its sink called) and a snapshot restore (no sink called: the sinks restored
 * their own state) end what tools drove; nothing to do when none is held. The machine
 * going: the taps come off before its devices do. */
void       uam_machine_lines_release(uam_machine *m, bool call_sinks);
void       uam_machine_lines_fini(uam_machine *m);

/*
 * A port end (port.h), owned by its brick: an offering end holds its type's functions and
 * their context, a needing end the brick's reference, which a join fills at sealing.
 */
struct uam_port {
    uam_brick           *brick;
    char                *name;
    const uam_port_type *type;
    bool                 offer;
    unsigned             flags;     /* a need's: UAM_PORT_REQUIRED */
    const void          *ops;       /* an offer's */
    void                *ctx;
    uam_port_ref        *ref;       /* a need's */
    void               (*moved)(void *ctx, unsigned k);   /* a need's: uam_port_watch_ */
    void                *moved_ctx;
    unsigned             moved_k;
};

typedef struct uam_port_set {   /* a brick's ports, in the order declared */
    uam_port **v;
    unsigned   n, cap;
} uam_port_set;

/* Port ends (port.c). */
void       uam_brick_ports_free(uam_brick *b);
/* Carry out a port join: the needing end's reference gets the offer's functions and
 * context. UAM_ERR_INVALID (logged) for ends the wrong way round, of unlike types or of
 * two machines, which only a join drawn while sealing runs the seal ops reaches. */
uam_status uam_port_carry_out(uam_join *j);
/* For the brick b that needs `name`: fn(ctx, k) is called whenever a slot changes, in the run,
 * what that end is joined to, its reference written. Sealing and a restore call nothing. */
void       uam_port_watch_(uam_brick *b, const char *name, void (*fn)(void *ctx, unsigned k),
                           void *ctx, unsigned k);
/* Device b is leaving machine m (uam_machine_remove_device): every port join to or from
 * its ends goes, and each reference joined to one of its offers reads NULL. */
void       uam_machine_ports_drop(uam_machine *m, uam_brick *b);
/* "machine/brick:port" into buf. */
const char *uam_port_world_path(const uam_port *p, char *buf, size_t n);

/* An instrument of the machine (instrument.h, instrument.c), and the record its state is
 * saved as (uam_instrument_save_as; NULL: none). */
typedef struct uam_instr_slot {
    struct uam_instrument *i;
    char                  *record;
} uam_instr_slot;

/* An image the machine places after every system reset (uam_machine_add_image). */
typedef struct uam_machine_image {
    char     *path;
    uam_hart *hart;       /* whose reset state translates it (NULL: physical) */
    uint64_t  raw_base;
} uam_machine_image;

struct uam_machine {
    uam_world  *world;
    char       *name;      /* unique in the world, [a-z0-9_.-]+ */
    const char *board_name;
    uam_bus     bus;
    uam_sched   sched;
    uam_brick  *bricks;       /* every brick, in the order placed (brick.next); the devices
                               * are owned and destroyed with the machine */
    uam_brick  *bricks_last;
    uam_space   space;        /* the brick of `bus`, placed when first asked for */
    uam_clock   clock;        /* the brick of `sched`, likewise */
    uam_brick   resets;       /* "reset": its reset requests as line ends and notify
                               * offers, likewise */
    uam_brick   stops;        /* "stop": its stop request as a notify offer, likewise */
    bool        space_placed, clock_placed, resets_placed, stops_placed;
    /* Its address spaces in the order placed: `space` first, then those of uam_space_new
     * (each allocated with its bus). */
    uam_space **spaces;
    uint32_t    nspaces;
    /* The UAM_ACC_BOARD bits devices' accesses carry (uam_device_set_access_bits). */
    struct uam_access_bits *access_bits;
    uint32_t    n_access_bits;
    /* The harts, in the order placed, each held alike: its brick, processor and executor
     * allocated together (uam_machine_add_hart). Hart i has index i. */
    uam_hart  **harts;
    uint32_t    nharts;
    uam_run     run;          /* what runs the harts (exec.h): requests, bounds, slices */
    uint64_t    reset_pc;  /* where a reset starts: the board vector, then the last entry
                            * passed to uam_machine_reset() (e.g. the image entry) */
    uam_subs    reset_hooks;  /* uam_machine_add_reset_hook */
    void       *board_data;              /* board-private state, if any */
    uam_board_fini_fn board_fini;        /* frees board_data; runs before devices */
    /* Snapshots (snapshot.h). */
    uam_state_part *state_parts;         /* registered with uam_machine_add_state */
    uint32_t        n_state_parts, cap_state_parts;
    uint64_t        snap_base;           /* snapshot the bus's dirty pages are relative to */
    /* uam_snapshot_restore's device table for snapshot snap_devs_id, reused by repeat
     * restores (placing or removing a device drops it). The machine's, so that several
     * machines can restore one snapshot. */
    void           *snap_devs;
    uint32_t        snap_devs_n;
    uint64_t        snap_devs_id;
    bool            instr_recheck;       /* the cached restore compares the altering
                                          * instruments again (uam_machine_recheck_instruments) */
    /* Named inputs (uam_machine_add_input). */
    uam_machine_input *inputs;
    uint32_t           n_inputs, cap_inputs;
    struct uam_guard_record *guards;       /* the record of guard hits (guard.h); NULL: none yet */
    struct uam_uninit *uninit;             /* the uninit instrument placed (uninit.h); NULL: none */
    struct uam_unrestorable {              /* uam_machine_note_unrestorable, _note_write_through */
        char *what, *remedy;
        bool  write_through;
    }                 *unrestorable;
    uint32_t           n_unrestorable;
    /* Commands a board offered a monitor not created yet (uam_monitor_offer_command), and
     * what frees them with the machine (set by the monitor; NULL: none offered). */
    void              *monitor_offers;
    uam_board_fini_fn  monitor_offers_fini;
    /* Its node in the world (uam_machine_add_link_port; NULL: no link port), bound at its
     * clock's rate. */
    uam_link_node     *link_node;
    /* Sealing (seal.c): the joins recorded, in order; whether they have been carried out
     * (phase 3); the last brick whose seal op has run; the brick list of phase 6 (every
     * brick in the order placed, what a snapshot records; a device removed leaves it). */
    uam_join          *joins;
    uint32_t           n_joins, cap_joins;
    uint32_t           n_clock_joins;      /* of them uam_device_set_clock's */
    uint32_t           n_wires;            /* wire bricks placed (wire.c) */
    /* Tools on the lines (wire.c): observers of what the wires carry (a slot per id, fn
     * NULL: removed), the inputs a tool holds high, and while either is there a tap on
     * every wire carried out: its signal's sink swapped for one that tells the observers
     * and forwards. No tap, no cost: a wire is the plain signal. */
    struct uam_line_obs *line_obs;
    uint32_t           n_line_obs, live_line_obs;
    struct uam_wire_tap *taps;
    uint32_t           n_taps;
    bool               taps_on;
    uint32_t           n_driven;
    bool               joined;
    uam_brick         *sealed_upto;
    uam_brick        **list;
    uint32_t           nlist;
    /* Images placed after every system reset (loader.c), and whether the machine has been
     * reset (its harts are in a state a loader may translate through). */
    uam_machine_image *images;
    uint32_t           n_images;
    bool               was_reset;
    /* Names of regions gone before the machine (uam_machine_keep_name). */
    char             **kept_names;
    uint32_t           n_kept_names;
    /* Its instruments (instrument.h), in the order placed, apart from its bricks. */
    uam_instr_slot    *instr;
    uint32_t           n_instr, cap_instr;
    /* Its clock nodes (clock_node.c, sched.h), last, so that no member before moves for
     * them. */
    uam_clock_nodes    clock_nodes;
    /* The cycle clock its hart counts on (clock_node.c, sched.h), from sealing on; NULL: its
     * harts are on the instruction clock. Last, likewise. */
    struct uam_cycle_node *cycle;
    /* What the cross wires into it carry (wire.c); NULL: none runs into it. Last,
     * likewise. */
    uam_cross_inbox   *cross_in;
    /* Accesses through its remote windows in progress whose owner runs (remote.c): while
     * one is, the machine is in the middle of an instruction, and running it, or taking or
     * restoring its snapshot, is refused. Last, likewise. */
    uint32_t           remote_busy;
    /* Whether anything reached the machine since its snapshot baseline (snap_base) was
     * set, for uam_world_snapshot_restore_changed: it ran (uam_machine_run, a catch-up), a
     * cross wire's change was put in its inbox, a remote window wrote its memory, the
     * runner moved its clock, it was reset; and its node's count of messages then. Last,
     * likewise. */
    bool               snap_touched;
    uint64_t           snap_received;
    /* The crossing queues into it (crossing.c), one per sending machine of another thread
     * group, in the order the senders were created; and whether something was put in one
     * since it last took them in (set by the senders, taken with an exchange by its own
     * thread); how many events it took in from them. Last, likewise. */
    struct uam_xin   **xin;
    uint32_t           n_xin;
    uint64_t           xin_taken;          /* events taken in from them, ever */
    /* The flag alone in its cache line, whatever the machine's alignment: every sender
     * stores it, and the fields above are its own thread's, written as it takes in. */
    char               xin_pad0[64];
    _Atomic bool       xin_dirty;
    char               xin_pad1[63];
    /* uam_device_max_stall: what each device declared (the sum is every hart's
     * bt.allow from sealing, exec.h). Last: no offset anything reads moves. */
    struct uam_stall_decl { uam_device *dev; uint64_t cycles; } *stall_decl;
    uint32_t           n_stall_decl;
    /* The regions a snapshot's "places" record names (snapshot.c), resolved for snapshot
     * snap_places_id, dropped with the device table (a device or an altering instrument
     * placed or removed). Last, likewise. */
    void              *snap_places;
    uint32_t           snap_places_n;
    uint64_t           snap_places_id;
    /* Every region's base when sealed, at its seal_idx (bus.h, uam_bus_seal_places). Last,
     * likewise. */
    uint64_t          *seal_bases;
    /* Its slots (slot.h, slot.c), in the order placed; NULL: none. And who is told of their
     * changes. Last, likewise. */
    struct uam_slot  **slots;
    uint32_t           n_slots;
    uam_subs           slot_obs;
    uam_subs           i2c_obs;     /* who is told of its I2C buses' calls (i2c.c) */
    uam_subs           spi_obs;     /* and its SPI buses' (spi.c) */
    /* What may be changed in it from outside, its slots and its drives (change.h), in the
     * order made; NULL: none. Last, likewise. */
    struct uam_change *changes;
    struct uam_drive  *drives;      /* its drives (media.h, media.c), in the order made */
    /* The input streams its devices took that a tool enters into (input_tool.c): those of type
     * "input-tool", others from the first entry on; NULL: none. Last, likewise. */
    struct uam_input_tool *tools;
    /* Its frames (uam_machine_set_frames; period 0: none declared), and the names a wait's
     * expressions know (uam_machine_set_wait_symbols, wait.h). Last, likewise. */
    uint64_t           frame_first, frame_period;
    bool             (*wait_sym)(void *ctx, const char *name, uint64_t *value);
    void              *wait_sym_ctx;
    /* Its outputs, with the sink each has while a restore mutes them (wire.c,
     * uam_machine_lines_mute), listed by the first restore (mutes_made); and whether one
     * does now: a reset asked for then is not. Last, likewise. */
    struct uam_line_mute *mutes;
    uint32_t           n_mutes;
    bool               mutes_made, restoring;
};

/* Slots (slot.c). Sealing: once every join is carried out, the initial occupants' regions
 * and ports connected (uam_machine_slots_connect); after the seal ops, the occupants out of
 * their slots detached (uam_machine_slots_park). uam_machine_slots_free: the slots' memory,
 * after the bricks whose lines run into them. */
uam_status uam_machine_slots_connect(uam_machine *m);
void       uam_machine_slots_park(uam_machine *m);
void       uam_machine_slots_free(uam_machine *m);
/* Changes of a slot or a drive from outside (change.c). uam_machine_changes_wait_: whether one
 * waits for the world's runner to wake the machine (uam_world_machine_parked_: it waits, and
 * others may have run past it); the runner then brings its clock up and calls
 * uam_machine_changes_woken_, which arms them. What a tool entered into an input stream of the
 * machine (input_tool.c) is among them: uam_machine_tools_wait_, _woken_. */
bool uam_machine_changes_wait_(const uam_machine *m);
void uam_machine_changes_woken_(uam_machine *m);
bool uam_machine_tools_wait_(const uam_machine *m);
void uam_machine_tools_woken_(uam_machine *m);
bool uam_world_machine_parked_(const uam_machine *m);
/* Whether b, a brick of a machine that has slots, is an occupant out of its slot: no reset
 * reaches it. */
bool       uam_brick_parked_(const uam_brick *b);
static inline bool uam_brick_parked(const uam_brick *b)
{
    return b->machine->slots && uam_brick_parked_(b);
}
/* Drives (media.c). uam_machine_drives_free: after the bricks, whose destroy ops may still
 * cancel a drive's requests. uam_device_has_media_: whether a drive is dev's.
 * uam_device_media_waits_: the name of one of dev's with a request waiting, or NULL. */
void        uam_machine_drives_free(uam_machine *m);
bool        uam_device_has_media_(const uam_device *dev);
const char *uam_device_media_waits_(const uam_device *dev);
/* The slot device `dev` is an occupant of, or NULL. */
struct uam_slot *uam_slot_of_occupant(const uam_device *dev);
/* A slot's port ends, for sealing's checks: whether p is an end of a slot's that faces the
 * board, and the end that faces the board of one that faces an occupant (NULL: p is not
 * one). */
bool            uam_slot_port_outer(const uam_port *p);
const uam_port *uam_slot_port_behind(const uam_port *p);

/* A cycle machine's timeline brought up to its hart's cycles before it is read: native code
 * and its bridges leave the shadow behind (sched.h, uam_cycle_node); nothing on any other
 * machine. */
/* Something changed m from outside its run, or may have (uam_world_snapshot_restore_changed
 * restores it): every call of the library that changes a machine's state and can be made
 * between runs says so here (snapshot.c, "untouched", lists them). A flag store. */
static inline void uam_machine_touch_(uam_machine *m)
{
    if (m)
        m->snap_touched = true;
}

static inline void uam_machine_time_sync(const uam_machine *m)
{
    if (m->cycle)
        uam_cycle_moved(m->cycle);
}

/* Instruments (instrument.c): the system reset of each, in the order placed (its type's
 * reset op); every one left removed, the last placed first, as the machine is freed. */
void uam_machine_instruments_reset(uam_machine *m);

/* Reset domains (reset_domain.c). uam_machine_reset_requested is the run state's reset
 * handler: the reset of kind `kind` requested, and every domain requested beside it,
 * performed (the hooks first, for each). uam_machine_reset_now: the hooks, then the reset
 * of `kind` (of `domain` for UAM_RESET_DOMAIN). uam_reset_domain_free: a domain's memory,
 * freed when its machine is finished. */
void       uam_machine_reset_requested(uam_machine *m, uam_reset_kind kind);
/* Whether a reset of m from the host is refused now (machine.c): m is in the middle of an
 * access through a remote window (remote_busy), logged. */
bool       uam_machine_reset_refused(const uam_machine *m);
void       uam_machine_reset_now(uam_machine *m, uam_reset_kind kind, uam_brick *domain);
void       uam_reset_domain_free(uam_brick *b);
void uam_machine_instruments_fini(uam_machine *m);
/* Whether an instrument is on a hart of m or on the whole machine (no hart is placed
 * then). */
bool uam_machine_harts_instrumented(const uam_machine *m);
/* The harts an instrument on `target` covers, by index: [*lo, *hi), the one hart it is or
 * every hart of m for NULL. false: target is neither (a space, a brick of another machine). */
bool uam_instrument_harts(const uam_machine *m, const uam_brick *target, uint32_t *lo,
                          uint32_t *hi);
/* A snapshot restore checks the next snapshot against the machine again, in full: what it
 * compares (its bricks, its altering instruments) may have changed. */
void uam_machine_drop_restore_cache(uam_machine *m);
/* Whether i alters what the guest computes in a way it does not repeat (calls.h, uses_host). */
bool uam_instrument_unrepeatable(const struct uam_instrument *i);
/* Lighter: an instrument's altering state changed (uam_instrument_ops.altering), nothing
 * else; the next restore, cached or not, compares the altering instruments again. */
void uam_machine_recheck_instruments(uam_machine *m);
/* The uninit instrument's fill (uninit.c): whether it is armed over space s, and the fill's
 * bytes for [addr, addr + len) (zeros without one). What a guarded heap puts in fresh
 * blocks. */
bool uam_machine_uninit_fills(const uam_machine *m, const uam_space *s);
void uam_machine_uninit_fill(const uam_machine *m, uint64_t addr, uint8_t *buf, size_t len);

/* Keep `name` (allocated) until the machine is freed: the name of a region that goes
 * before it (an MMIO rule removed), which a trace may still print. */
void uam_machine_keep_name(uam_machine *m, char *name);
/* Place machine m's images (uam_machine_add_image), its harts just reset (loader.c). */
void uam_machine_load_images(uam_machine *m);

/* Whether the world takes no more bricks and joins: sealed, or its sealing refused. */
static inline bool uam_world_closed(const uam_world *w)
{
    return w->phase == UAM_SEAL_FIXED || w->phase == UAM_SEAL_REFUSED;
}

/* Sealed worlds alive in the process (seal.c): counted when a sealing succeeds and when
 * a sealed world is freed (uam_world_sealed_gone, from uam_world_free), never per run. The
 * board registry refuses a registration while any is alive (machine.c). */
unsigned   uam_sealed_worlds(void);
void       uam_world_sealed_gone(const uam_world *w);

/* Bind the machines' link nodes and attach them to the world's hub (world_link.c): the
 * link joins of sealing's phase 3. */
uam_status uam_world_bind_nodes(uam_world *w);
/* The world's runner (turn_runner.c). Sealing's fill makes the turn runner where none was
 * placed (false: out of memory); freeing the world frees it. */
bool       uam_world_fill_runner(uam_world *w);
void       uam_world_runner_free(uam_world *w);
/* The world's own bricks (world.c): one joins the list when placed and leaves it when
 * freed. */
void       uam_world_own_add(uam_world *w, uam_brick *b);
void       uam_world_own_remove(uam_world *w, uam_brick *b);
/* The world's backends (backend.c), closed the last opened first: freeing the world does it
 * after its machines. */
void       uam_world_backends_free(uam_world *w);
/* Stream input (uam_stream_input, backend.c): a chardev's ring (chardev.c) and a netdev's
 * queue (netdev.c) take it and tell the stream's observers (uam_stream_observe_), then
 * deliver; each returns what uam_stream_input does. */
size_t     uam_chardev_enter_(uam_chardev *cd, uint64_t time, const void *buf, size_t len);
size_t     uam_netdev_enter_(uam_netdev *nd, uint64_t time, const void *frame, size_t len);
/* An input stream's queue (input.c) takes whole events; uam_input_valid_: the bytes of the
 * whole events of a kind at the start of data, all uam_stream_input passes on of an input
 * stream's entry (a recorder keeps no more). */
struct uam_input;
size_t     uam_input_enter_(struct uam_input *in, uint64_t time, const void *data, size_t len);
size_t     uam_input_valid_(const void *data, size_t len);
/* What a tool entered into an input stream (input_tool.c). _taken_: a device took the stream;
 * _gone_: let go of it, or the stream closes (what waits is dropped, the keeping freed);
 * uam_input_forget_: what waits is dropped (a restore, a recorder's stop). _room_ (in->tool
 * set): the frontend took some: what waits is armed where there is room for it now. _kept_:
 * what waits outside a recorder's keeping, its bytes, its tick (UINT64_MAX: not armed) and
 * whether it waits for the machine to be woken; 0: nothing. _back_:
 * a recorder's end gives back what it kept, before what waits here (false: out of memory).
 * _feeds_: a stream of type
 * "input-tool" a device took and no replay enters into: a machine asleep may be woken through
 * it (hostloop.c). */
void       uam_input_tool_taken_(struct uam_input *in);
void       uam_input_tool_gone_(struct uam_input *in);
void       uam_input_forget_(struct uam_input *in);
void       uam_input_tool_room_(struct uam_input *in);
size_t     uam_input_tool_kept_(const struct uam_input *in, const uint8_t **data, uint64_t *due,
                                bool *waits);
bool       uam_input_tool_back_(struct uam_input *in, const void *data, size_t len, uint64_t due);
bool       uam_input_tool_feeds_(const struct uam_input *in);
void       uam_stream_observe_(uam_backend *b, uint64_t time, const void *data, size_t len);
/* A recorder's or a replayer's hold on a stream (record.c, record.h; uam_backend.gate).
 * Under a recorder, input a source passes (uam_stream_input) is kept, not entered: the
 * recorder enters it from its timer, `entering` set around that call; while `kept` the
 * source is not read. Under a replayer the source is never read and what it passes is
 * dropped: the replayer enters the log's. A replay that ends (diverged) takes its gates
 * off, and input enters as without one. A recorder that stopped reading input
 * (uam_recorder_stop_input) sets `replay` on its gates: they take nothing more. */
struct uam_stream_gate {
    bool   replay;     /* a replayer's; else a recorder's */
    bool   entering;   /* the gate's own entry, passing through */
    size_t kept;       /* a recorder's: bytes (a chardev, an input stream) or frames (a
                        * netdev) not entered */
};
/* uam_stream_input under a gate (not its own entry): kept or dropped; what it returns. */
size_t     uam_gate_input_(uam_backend *b, uint64_t time, const void *data, size_t len);
/* The host loop polls a gated stream (uam_chardev_poll, uam_netdev_poll): a recorder keeping
 * input arms its timer again for it. */
void       uam_gate_poll_(uam_backend *b);
/* The tick at which what a recorder keeps of a gated stream enters; UINT64_MAX: not armed. */
uint64_t   uam_gate_due_(const uam_backend *b);
/* Whether a stream's source may be read now: no gate, or a recorder keeping nothing. */
static inline bool uam_gate_reads_(const uam_backend *b)
{
    const struct uam_stream_gate *g = b->gate;
    return !g || (!g->replay && !g->kept);
}
/* The world's recorders and replayers (record.c): freed with the world, before its
 * machines. uam_record_replays_: whether the world's replayer replays stream b (placed and
 * not begun: named in its log), which is then not live (uam_backend_live).
 * uam_record_takes_: whether a recorder or replayer begun takes a stream of machine m
 * (the turn runner's rules for such a machine, record.h "Worlds"). Snapshots (w->rec set):
 * uam_record_saving_: machine m is about to be saved (a replay's link nodes take in what had
 * arrived); uam_record_save_ writes machine m's places ("replay/STREAM"); a restore of m calls
 * uam_record_restore_begin_, uam_record_place_ for each such record, uam_record_restored_
 * when it succeeded; a restore of the world (or of its machine) is bracketed by
 * uam_record_before_restore_ (after every check passed) and uam_record_after_restore_.
 * uam_record_change_: a change from outside of the slot or drive c entered at tick `time` (item
 * k; 0: out): a recorder's entry. uam_record_no_input_: why machine m takes no such change now (a
 * replay follows its log there, a recorder stopped its input), in why[n]; false: it does.
 * uam_record_no_tool_: the same of what a tool enters into the input stream b, which a recorder
 * must watch, too: a scripted one is named in the log and not recorded. */
void        uam_world_records_free(uam_world *w);
bool        uam_record_replays_(const uam_backend *b);
bool        uam_record_takes_(const uam_world *w, const uam_machine *m);
void        uam_record_saving_(uam_machine *m);
void        uam_record_save_(const uam_machine *m, uam_state_writer *w);
void        uam_record_restore_begin_(uam_machine *m);
void        uam_record_place_(uam_machine *m, const char *name, uam_state_reader *r);
void        uam_record_restored_(uam_machine *m);
void        uam_record_before_restore_(uam_world *w);
void        uam_record_after_restore_(uam_world *w);
struct uam_change;
void        uam_record_change_(struct uam_change *c, uint64_t time, uint32_t k);
bool        uam_record_no_input_(const uam_machine *m, char *why, size_t n);
bool        uam_record_no_tool_(const uam_backend *b, char *why, size_t n);
/* World time (world.h): tick `now` of a clock of `hz` in world units (`unit` a second),
 * rounding down; a world time in the clock's ticks, rounding up (UINT64_MAX for
 * UAM_LINK_NEVER). per_tick: world units a tick where that is whole, else 0. As a link node
 * converts (uam_link_node_from_ticks, _to_ticks), so that the time a message or a cross
 * wire's change is stamped with and the time the runner bounds a machine by are counted
 * alike. */
static inline uint64_t uam_world_from_ticks(uint64_t now, uint64_t hz, uint64_t per_tick,
                                            uint64_t unit)
{
    if (per_tick && now <= UINT64_MAX / per_tick)
        return now * per_tick;
    if (!hz)
        return 0;
    unsigned __int128 v = (unsigned __int128)now * unit / hz;
    return v > UINT64_MAX ? UINT64_MAX : (uint64_t)v;
}

static inline uint64_t uam_world_to_ticks(uint64_t time, uint64_t hz, uint64_t per_tick,
                                          uint64_t unit)
{
    if (time == UAM_LINK_NEVER || !hz)
        return UINT64_MAX;
    if (per_tick)
        return time / per_tick + (time % per_tick != 0);
    unsigned __int128 v = ((unsigned __int128)time * hz + unit - 1) / unit;
    return v > UINT64_MAX ? UINT64_MAX : (uint64_t)v;
}
/* Machine t's need (uam_turn.need) after a run that ended with `res`: past its time, or,
 * where a hart on a cost table stopped short of the run's time limit (uam_run_hold), the
 * least world time whose ticks (uam_world_to_ticks, rounding up) reach the tick the
 * instruction it stands before would end at. Its time must be made first. */
static inline uint64_t uam_turn_need(const uam_turn *t, uam_stop_reason res, uint64_t unit)
{
    const uint64_t hold = res == UAM_STOP_TIME_LIMIT && t->m->cycle ? uam_run_hold(&t->m->run) : 0;
    const uint64_t v = hold ? uam_world_from_ticks(hold - 1, t->hz, t->per_tick, unit) : t->time;
    return v == UINT64_MAX ? v : v + 1;
}
/* The world's unit: picoseconds, or its hub's unit (uam_link_hub_config.unit_hz). */
uint64_t   uam_world_unit(const uam_world *w);

/* The runner's turns and the lookahead graph (turn_runner.c): made at sealing, after the
 * nodes are bound (the turn records of a world of several machines registered then);
 * the hub's members found again after uam_world_relink. */
uam_status uam_world_turns_seal(uam_world *w);
void       uam_world_turns_members(uam_world *w);
/* Machine i's published act (acquire) and whether it is parked (uam_pub). */
uint64_t   uam_world_published(const uam_world *w, unsigned i, bool *parked);
/*
 * Crossing events through queues (crossing.c, REDESIGN 22.4). Between machines of two
 * thread groups a link message (on a broadcast or point-to-point bus of the world's hub)
 * and a cross wire's change go into a crossing queue per (sender, receiver) instead of
 * into the receiver, and the receiver takes its queues in on its own thread before it runs
 * (uam_machine_take_in): every queue in the order its sender was created, each in the order
 * put, handed to uam_link_node_input and uam_cross_put, which order what they hold by time
 * and source as when the sender hands it over itself. Within a group (a remote window's
 * reader and owner, machines joined below group_below) events take the sender's way. A world whose crossings are queued gets
 * its thread groups and queues at sealing (uam_world_crossings_seal, again after
 * uam_world_relink); the turn runner takes a machine's queues in at the top of its turn, in
 * its wake and its catch-up, and every machine's before a run returns and before a
 * snapshot is taken, so a pause point holds nothing in flight in a queue.
 *
 * uam_world_set_crossing_queues: before sealing; what the threaded runner turns on where
 * it runs on two workers or more, and the tests that run the turn runner on that path. Off: no queue is made and nothing
 * changes.
 */
typedef struct uam_xin {
    uam_xq       q;
    uam_machine *to;      /* the receiving machine */
    unsigned     from;    /* the sending machine's index */
    unsigned     toi;     /* the receiving machine's index */
    struct uam_threaded *thr;   /* the threaded runner told of each put (NULL: none) */
} uam_xin;
bool       uam_world_set_crossing_queues(uam_world *w, bool on);
uam_status uam_world_crossings_seal(uam_world *w);
void       uam_crossing_put_wire(uam_xin *x, uint64_t time, uint32_t src, uint32_t end,
                                 int level);
void       uam_machine_take_in_(uam_machine *m);
static inline void uam_machine_take_in(uam_machine *m)
{
    if (atomic_load_explicit(&m->xin_dirty, memory_order_relaxed))
        uam_machine_take_in_(m);
}
void       uam_world_take_in(uam_world *w);
/* Every queue let go of what it holds (a restore), and the machines' queues freed. */
void       uam_world_crossings_clear(uam_world *w);
void       uam_machine_crossings_fini(uam_machine *m);

/* The host loop attached to the world (hostloop.c): the runner holds it. UAM_ERR_INVALID:
 * the world is not sealed; UAM_ERR_EXISTS: another host loop is attached. A world freed
 * while it is attached calls gone(host) first, while its machines are whole: the host loop
 * lets go of the world and of what belongs to it. */
uam_status uam_world_take_host(uam_world *w, void *host, void (*gone)(void *host));
void       uam_world_drop_host(uam_world *w, void *host);
/* uam_world_free's first step: the host loop attached, if any, is told and let go. */
void       uam_world_host_gone(uam_world *w);
/* A world of several machines (REDESIGN 21.6, W6): the host loop `host` attached waits for
 * host input with fn when every machine of a run waits (false: nothing can come, the run
 * ends as before); NULL: no such wait. A machine whose run state's host_input the host loop
 * set is woken by the runner. uam_world_turn_ending: a stop the world asked of the machine
 * in a turn (uam_world_stop) stands, which an idle machine sees before skipping time. */
void       uam_world_set_host_wait(uam_world *w, void *host, bool (*fn)(void *host));
bool       uam_world_turn_ending(const uam_world *w);
/* The turn of the machine running ended as uam_world_stop ends it on the turn runner (the
 * turn runner's code, from the thread running it: the threaded runner on one worker). */
void       uam_world_end_turn(uam_world *w);

/*
 * The threaded runner (threaded_runner.c, REDESIGN 22), internal. uam_world_threaded:
 * whether w's runner is it (the tools that refuse it ask). uam_threaded_fit: its
 * refusals, at sealing's fit; uam_threaded_seal: its thread groups and workers, after the
 * turns are made and before the crossings (it turns the queues on where there are two
 * workers or more). uam_threaded_run, _stop, _stop_pending: uam_world_run's and
 * uam_world_stop's on it. uam_threaded_sent: a crossing queue's put into machine `to`,
 * after its commit. uam_threaded_owner_woken and
 * uam_threaded_caught: a catch-up of a window's owner (oi) found it parked and woke it,
 * and ran it (its result `res`, its own time limit `saved`). uam_threaded_snapshot_refusal:
 * why a world snapshot may not be `what` ("taken", "restored") now (NULL: it may); uam_threaded_restored: a world
 * snapshot was restored. uam_threaded_new: the runner's part placed (NULL: out of memory);
 * uam_threaded_free: with the runner, its workers joined.
 */
bool        uam_world_threaded(const uam_world *w);
struct uam_threaded *uam_threaded_new(uam_world *w, const uam_threaded_runner_config *cfg);
void        uam_threaded_restored(uam_world *w);
void        uam_threaded_fit(uam_world *w, uam_fit *f);
uam_status  uam_threaded_seal(uam_world *w);
bool        uam_threaded_run(uam_world *w, uint64_t until_time);
void        uam_threaded_stop(uam_world *w, int64_t status);
bool        uam_threaded_stop_pending(const uam_world *w, int64_t *status);
void        uam_threaded_sent(struct uam_threaded *t, unsigned to);
void        uam_threaded_owner_woken(uam_world *w, unsigned oi);
void        uam_threaded_caught(uam_world *w, unsigned oi, uam_stop_reason res, uint64_t saved);
const char *uam_threaded_snapshot_refusal(const uam_world *w, const char *what, char *buf,
                                          size_t n);
void        uam_threaded_free(uam_runner *r);
/* The turn runner's run (turn_runner.c), which the threaded runner calls for a world on
 * one worker. */
bool        uam_world_turns_run(uam_world *w, uint64_t until_time);
/* No machine can take a turn: the one made to, past its grant by the instruction it is held
 * before (REDESIGN 22.17), or -1 (none: the run ends) or -2 (one can). `fresh`: grants made
 * again from the turn records first (the threaded runner, its workers parked). */
int         uam_world_turns_forced(uam_world *w, uint64_t bound, bool fresh);
/* The test-only hooks of the threaded runner (tests/threads/dtester.c's planted race):
 * UAM_THREADED_TAKE_IN_FIRST takes a machine's queues in before its grant is read, the
 * order REDESIGN 22.1 found wrong, with every other worker's step between the two (the
 * workers stepping by a token: the race bites whatever the host's timing, and a seed's run
 * is the same every time). Costs a branch a run of the threaded runner, nothing elsewhere. */
enum { UAM_THREADED_TAKE_IN_FIRST = 1u };
void        uam_world_threaded_test_hooks(uam_world *w, unsigned hooks);
/* What perturb_seed drew (REDESIGN 22.10), for the determinism tester: each worker draws one
 * word x a look from its own generator (seeded by the seed and the worker's number), and
 * the word decides that look's choices (the macros below); the workers and the deal of
 * groups to workers are drawn at sealing (uam_world_threaded_worker). The counts, summed
 * over the workers since sealing: looks drawn, yields, sleeps, turns cut, yields between
 * the read and the take-in, pauses between the reads of the acts and of the parks, pauses
 * of a machine parking before its park is set, pauses after a turn's publish, pauses of a
 * sender that woke a parked machine, before it kicks its worker.
 * uam_world_threaded_draw_log: worker k's first draws (at most UAM_THREADED_DRAW_LOG),
 * their number. Nothing is counted without a seed. */
enum { UAM_THREADED_DRAW_LOOKS, UAM_THREADED_DRAW_YIELDS, UAM_THREADED_DRAW_SLEEPS,
       UAM_THREADED_DRAW_CUTS, UAM_THREADED_DRAW_READ_YIELDS, UAM_THREADED_DRAW_SLOT_PAUSES,
       UAM_THREADED_DRAW_PARK_PAUSES, UAM_THREADED_DRAW_PUBLISH_PAUSES,
       UAM_THREADED_DRAW_WAKE_PAUSES, UAM_THREADED_DRAW_KINDS };
#define UAM_THREADED_DRAW_LOG 16u
#define UAM_THREADED_YIELDS(x)      (((x) & 7) == 0)                     /* one look in 8 */
#define UAM_THREADED_SLEEPS(x)      (((x) >> 3 & 255) == 0)              /* one in 256 */
#define UAM_THREADED_SLEEP_US(x)    ((unsigned)((x) >> 11 & 63))         /* 0 to 63 us */
#define UAM_THREADED_READ_YIELDS(x) (((x) >> 14 & 7) == 0)               /* one in 8 */
#define UAM_THREADED_SLOT_PAUSES(x) (((x) >> 17 & 7) == 0)               /* one in 8 */
#define UAM_THREADED_SLOT_PAUSE_US(x) ((unsigned)((x) >> 56 & 15) + 1)   /* 1 to 16 us */
#define UAM_THREADED_PARK_PAUSES(x) (((x) >> 60 & 3) == 0)               /* one in 4 */
#define UAM_THREADED_PARK_PAUSE_US(x) ((unsigned)((x) >> 40 & 15) + 1)   /* 1 to 16 us */
#define UAM_THREADED_PUBLISH_PAUSES(x) (((x) >> 36 & 63) == 0)           /* one in 64 */
#define UAM_THREADED_PUBLISH_PAUSE_US(x) ((unsigned)((x) >> 48 & 15) + 1)   /* 1 to 16 us */
#define UAM_THREADED_WAKE_PAUSES(x) (((x) >> 44 & 3) == 0)               /* one in 4 */
#define UAM_THREADED_WAKE_PAUSE_US(x) ((unsigned)((x) >> 52 & 15) + 1)   /* 1 to 16 us */
#define UAM_THREADED_CUTS(x)        (((x) >> 20 & 3) == 0)               /* one turn in 4 */
#define UAM_THREADED_CUT_AT(x, n)   (((x) >> 24) % (n))                  /* where, of n */
bool        uam_world_threaded_draws(const uam_world *w, uint64_t count[UAM_THREADED_DRAW_KINDS]);
unsigned    uam_world_threaded_draw_log(const uam_world *w, unsigned k, uint64_t *x,
                                        unsigned max);
/* The worker that runs machine i (-1: not sealed on the threaded runner). */
int         uam_world_threaded_worker(const uam_world *w, unsigned i);

/*
 * Remote windows (space.h, uam_space_map_remote; remote.c): a brick of the reader's
 * machine, a device region of its space whose accesses are made in the owner's space once
 * the owner is caught up. uam_brick_remote_owner: the machine a window reads (NULL: b is no
 * window). uam_world_catch_up (turn_runner.c): run machine `owner` (the world's index)
 * up to tick `target` of its clock, its own events at that tick and after excluded, from
 * inside an access of `reader`; the runner's turn state follows. UAM_ERR_INVALID (logged
 * by the caller): the owner is in a run of its own, or in a window access.
 */
uam_machine *uam_brick_remote_owner(const uam_brick *b);
uam_status   uam_world_catch_up(uam_world *w, unsigned owner, uint64_t target,
                                uam_machine *reader);

/* "machine/brick" (or "/name" for a brick of the world) into buf. */
const char *uam_brick_path(const uam_brick *b, char *buf, size_t n);

/* Give a processor the byte order big (or little): its data order, and its fetch order
 * unless its ISA fixes that (isa->fetch_endian). */
static inline void uam_cpu_set_order(uam_cpu *cpu, bool big)
{
    cpu->endian = big ? UAM_ACC_BE : UAM_ACC_LE;
    cpu->fetch_endian = (uint8_t)(cpu->isa->fetch_endian ? cpu->isa->fetch_endian : cpu->endian);
}

/*
 * The machine's first hart (NULL before one is placed). Every hart is held alike, of
 * whatever ISA; what reads this one is the state stream's, which keeps its bytes: a
 * snapshot saves virtual time as the offset from its instruction count, and its pc and
 * icount stand in a snapshot's header. A tool that has no way to name a hart takes
 * uam_machine_default_hart (machine.h), the same hart under a name that says why.
 */
static inline uam_hart *uam_machine_first_hart(const uam_machine *m)
{
    return m->nharts ? m->harts[0] : NULL;
}

/* Set up a machine the world has allocated (zeroed): its bus and scheduler, the space
 * and clock bricks described, no brick placed. Finish it with uam_machine_destroy, which
 * frees every brick it holds and leaves the allocation to the world. */
void       uam_machine_setup(uam_machine *m, uam_world *w, char *name);
void       uam_machine_destroy(uam_machine *m);
/* Whether `name` is a brick's (or a machine's) name: [a-z0-9_.-]+. */
bool       uam_brick_name_valid(const char *name);
/* Is s a hart's register space, which holds device regions only? Then log that mapping
 * `what` `name` there is refused and say so. */
bool       uam_space_refuses_memory(const uam_space *s, const char *what, const char *name);
/* The ABI handshake of an entry point: a caller built from other headers is refused with
 * an error line per difference and exits (UAM_ABI_EXIT_STATUS). */
void       uam_abi_require(const uam_abi_layout *caller, const char *entry);

/* Take device `dev` out of its machine m and destroy it now, as uam_world_free would
 * (its destroy op, if any, then the machine frees it), leaving the rest of the machine:
 * every join that names it, its declared stall and its access bits go with it; whoever
 * maps it unmaps it first. For the core's unit tests, which check what one device's destroy
 * leaves behind (a timer still armed) on a machine that keeps running. UAM_ERR_INVALID:
 * dev is not one of m's devices. */
uam_status uam_machine_remove_device(uam_machine *m, uam_device *dev);

/* The core objects behind the machine's bricks. uam_machine_bus is the first space's (the
 * core's tests of a machine of one space reach it so). */
uam_bus   *uam_machine_bus(uam_machine *m);
uam_sched *uam_machine_sched(uam_machine *m);
uam_exec  *uam_machine_exec(uam_machine *m, unsigned i);   /* NULL beyond the last */
uam_exec  *uam_hart_exec(uam_hart *h);
/* Reset hart h's processor at its reset address (isa->reset, uam_hart_reset_pc). The flags
 * its F ops accumulated since the last fold (cpu->fp.acc, .last, .res) are cleared, not folded:
 * they belong to the state the reset replaces. Every reset of a hart goes through here. */
void       uam_hart_cpu_reset(uam_hart *h);
uam_run   *uam_machine_run_state(uam_machine *m);
uam_bus   *uam_space_bus(uam_space *s);

#endif /* UAM_MACHINE_CORE_H */

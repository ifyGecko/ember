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
#include "uam/sched.h"
#include "uam/world.h"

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
};

struct uam_space {             /* type "bus", name "bus" */
    uam_brick brick;
    uam_bus  *bus;
};

struct uam_clock {             /* type "instruction-clock", name "clock" */
    uam_brick  brick;
    uam_sched *sched;
};

/* The world: its machines, in the order created, and the hub their nodes are attached to
 * (NULL until asked for). */
struct uam_world {
    uam_machine **machines;
    unsigned      n;
    uam_link_hub *hub;
    bool          links_bound;
    uint64_t      slice;        /* uam_world_set_slice; 0: the default */
};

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
    bool        space_placed, clock_placed;
    /* The harts, in the order placed, each held alike: its brick, processor and executor
     * allocated together (uam_machine_add_hart). Hart i has hartid i. */
    uam_hart  **harts;
    uint32_t    nharts;
    uam_exec  **all_execs;    /* every hart's executor, the first's first (exec.smp); NULL
                               * with one hart */
    uint64_t    devices_gen;  /* bumped by every change to the devices (placed, removed) */
    uint64_t    reset_pc;  /* where a reset starts: the board vector, then the last entry
                            * passed to uam_machine_reset() (e.g. the image entry) */
    uam_machine_reset_hook on_reset;
    void                  *on_reset_ctx;
    void       *board_data;              /* board-private state, if any */
    uam_board_fini_fn board_fini;        /* frees board_data; runs before devices */
    /* Snapshots (snapshot.h). */
    uam_state_part *state_parts;         /* registered with uam_machine_add_state */
    uint32_t        n_state_parts, cap_state_parts;
    uint64_t        snap_base;           /* snapshot the bus's dirty pages are relative to */
    /* uam_snapshot_restore's device table for snapshot snap_devs_id, reused by repeat
     * restores while the device list is the same (devices_gen is snap_devs_gen). The
     * machine's, so that several machines can restore one snapshot. */
    void           *snap_devs;
    uint32_t        snap_devs_n;
    uint64_t        snap_devs_id, snap_devs_gen;
    /* Named inputs (uam_machine_add_input). */
    uam_machine_input *inputs;
    uint32_t           n_inputs, cap_inputs;
    uam_cov_state     *ap_cov;             /* coverage state of hart i + 1 (uam_machine_set_coverage) */
    struct uam_guard_set *guards;          /* guarded and watched memory (guard.h); NULL: none yet */
    struct uam_machine_frames *frames;     /* call tracking (frames.h); NULL: never turned on */
    struct uam_uninit *uninit;             /* uninitialised-read support (uninit.h); NULL: off */
    char             **unrestorable;       /* uam_machine_note_unrestorable: what, remedy, ... */
    uint32_t           n_unrestorable;
    struct uam_heap   *heaps;              /* guarded heaps (heap.h), in the order created */
    /* Commands a board offered a monitor not created yet (uam_monitor_offer_command), and
     * what frees them with the machine (set by the monitor; NULL: none offered). */
    void              *monitor_offers;
    uam_board_fini_fn  monitor_offers_fini;
    /* Its node in the world (uam_machine_add_link_port; NULL: no link port), what a tick
     * is worth on it, and where the world's turns left it (uam_world_run). */
    uam_link_node     *link_node;
    uint64_t           link_tick_hz;
    bool               turn_done, turn_parked;
    uint64_t           turn_seen;          /* messages it had received when it parked */
    uam_stop_reason    turn_reason;
};

/*
 * The machine's first hart (NULL before one is placed). Every hart is held alike; what
 * still reads this one is what is the machine's and not yet any hart's own:
 *   - its executor controls a run of every hart (the interleaving, stop and reset
 *     requests, the time bounds, the quantum, the host bridge) until the runner is a
 *     brick of its own;
 *   - the clock counts its instructions (sched.icount; a snapshot saves time as its
 *     offset) until the clock keeps its own time;
 *   - its ISA is the machine's (the snapshot's ISA, the byte order of a fill pattern, how
 *     a rule expression names registers, the pc state bits of a return site) until harts
 *     of unlike ISAs exist;
 *   - its view translates a virtual range for a guard, a heap or a rule without a hart
 *     (and is the platform view between slices) until a view is per hart;
 *   - its pc and icount stand in a snapshot's header until the header lists the bricks.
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
/* The ABI handshake of an entry point: a caller built from other headers is refused with
 * an error line per difference and exits (UAM_ABI_EXIT_STATUS). */
void       uam_abi_require(const uam_abi_layout *caller, const char *entry);

/* Take device `dev` out of its machine m and destroy it now, as uam_world_free would
 * (its destroy op, if any, then the machine frees it), leaving the rest of the machine; whoever maps it
 * unmaps it first. For the core's unit tests, which check what one device's destroy
 * leaves behind (a timer still armed) on a machine that keeps running. UAM_ERR_INVALID:
 * dev is not one of m's devices. */
uam_status uam_machine_remove_device(uam_machine *m, uam_device *dev);

/* The core objects behind the machine's bricks. */
uam_bus   *uam_machine_bus(uam_machine *m);
uam_sched *uam_machine_sched(uam_machine *m);
uam_exec  *uam_machine_exec(uam_machine *m, unsigned i);   /* NULL beyond the last */
uam_exec  *uam_hart_exec(uam_hart *h);
uam_bus   *uam_space_bus(uam_space *s);

#endif /* UAM_MACHINE_CORE_H */

/*
 * uam/machine_core.h - The machine's layout, and the core's ways into it.
 *
 * The core's header (not installed): struct uam_machine, the descriptors that stand for
 * its harts, address space and clock as bricks, and the functions that reach the core
 * objects behind them (the bus, the scheduler, an executor). Boards, devices and tools
 * hold the handles and call the functions of machine.h, hart.h, space.h and clock.h; the
 * core and its unit tests include this.
 *
 * Dependencies: machine.h, bus.h, sched.h, cpu.h, exec.h.
 */
#ifndef UAM_MACHINE_CORE_H
#define UAM_MACHINE_CORE_H

#include "uam/bus.h"
#include "uam/cpu.h"
#include "uam/exec.h"
#include "uam/machine.h"
#include "uam/sched.h"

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
    char           name[16];   /* "hart0" .. */
    uam_cpu       *cpu;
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

struct uam_machine {
    const char *board_name;
    const char *name;      /* the machine's name: "main" unless the board sets another
                            * ([a-z0-9_.-]+) after uam_machine_init */
    uam_bus     bus;
    uam_sched   sched;
    uam_cpu     cpu;
    uam_exec    exec;
    uam_brick  *bricks;       /* every brick, in the order placed (brick.next); the devices
                               * are owned and destroyed with the machine */
    uam_brick  *bricks_last;
    uam_space   space;        /* the brick of `bus` */
    uam_clock   clock;        /* the brick of `sched` */
    uam_hart  **harts;        /* processor i's brick, uam_machine_ncpus of them */
    uint64_t    devices_gen;  /* bumped by every change to the devices (uam_machine_add_device) */
    uint64_t    reset_pc;  /* where a reset starts: the board vector, then the last entry
                            * passed to uam_machine_reset() (e.g. the image entry) */
    uam_machine_reset_hook on_reset;
    void                  *on_reset_ctx;
    void       *board_data;              /* board-private state, if any */
    void      (*board_fini)(uam_machine *m); /* frees board_data; runs before devices */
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
    /* Further processors (uam_machine_add_cpus): processor i + 1 is
     * aps[i] / ap_execs[i]; processor 0 is `cpu` / `exec`. */
    uam_cpu          **aps;
    uam_exec         **ap_execs;
    uam_exec         **all_execs;          /* processor 0's first (exec.smp) */
    uint32_t           n_aps;
    uam_cov_state     *ap_cov;             /* coverage state of processor i + 1 (uam_machine_set_coverage);
                                            * moves when processors are added */
    struct uam_guard_set *guards;          /* guarded and watched memory (guard.h); NULL: none yet */
    struct uam_machine_frames *frames;     /* call tracking (frames.h); NULL: never turned on */
    struct uam_uninit *uninit;             /* uninitialised-read support (uninit.h); NULL: off */
    char             **unrestorable;       /* uam_machine_note_unrestorable: what, remedy, ... */
    uint32_t           n_unrestorable;
    struct uam_heap   *heaps;              /* guarded heaps (heap.h), in the order created */
    /* Commands a board offered a monitor not created yet (uam_monitor_offer_command), and
     * what frees them with the machine (set by the monitor; NULL: none offered). */
    void              *monitor_offers;
    void             (*monitor_offers_fini)(uam_machine *m);
};

/* The core objects behind the machine's bricks. */
uam_bus   *uam_machine_bus(uam_machine *m);
uam_sched *uam_machine_sched(uam_machine *m);
uam_exec  *uam_machine_exec(uam_machine *m, unsigned i);   /* NULL beyond the last */
uam_exec  *uam_hart_exec(uam_hart *h);
uam_bus   *uam_space_bus(uam_space *s);
uam_sched *uam_clock_sched(uam_clock *c);

#endif /* UAM_MACHINE_CORE_H */

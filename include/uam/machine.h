/*
 * uam/machine.h - Machine composition and boards.
 *
 * A machine owns one instance of each core service (bus, scheduler, hart,
 * executor) plus the devices a board creates. Boards are the only code that
 * knows concrete ISAs and devices at the same time; they build a machine
 * from a uam_board_config.
 *
 * Every hart, the address space, the clock and every device of a machine is a
 * brick (brick.h) with a name unique in the machine: "hart0" .. "hartN-1", "bus",
 * "clock", and the names the board gives its devices. uam_machine_find finds any
 * of them, uam_machine_next walks them in the order placed.
 *
 * Dependencies: everything public (this is the composition layer).
 */
#ifndef UAM_MACHINE_H
#define UAM_MACHINE_H

#include <stdio.h>

#include "uam/brick.h"
#include "uam/bus.h"
#include "uam/chardev.h"
#include "uam/cpu.h"
#include "uam/device.h"
#include "uam/exec.h"
#include "uam/isa.h"
#include "uam/netdev.h"
#include "uam/sched.h"
#include "uam/state.h"

typedef enum uam_unknown_mmio_policy {
    UAM_UNKNOWN_FAULT, /* unmapped access faults (like real hardware bus errors) */
    UAM_UNKNOWN_ZERO,  /* reads return 0, writes ignored; logged */
    UAM_UNKNOWN_ECHO,  /* reads return the last value written to that address; logged */
} uam_unknown_mmio_policy;

/* A board-specific option, passed through untouched ("-o key=value"). */
typedef struct uam_board_option {
    const char *key, *value;
} uam_board_option;

/* A named image for the board to place itself ("--image flash=fw.bin"). */
typedef struct uam_board_image {
    const char *name, *path;
} uam_board_image;

/*
 * A network attachment for a board port ("--nic wan=tap:tap0"). Boards look
 * ports up by their own names (uam_board_config_netdev); a port with no
 * attachment is a cable left unplugged. The netdev is owned by the caller and
 * must outlive the machine; the caller also services it (uam_host_add_netdev).
 */
typedef struct uam_board_netdev {
    const char *name;
    uam_netdev *nd;
} uam_board_netdev;

/*
 * A link port for one of the board's own devices ("--link can0=unix:hub.sock",
 * uam/link.h): the device takes it with uam_link_port_set_frontend. Looked up
 * by the board's own names (uam_board_config_link); a port left out is not
 * connected. Owned by the caller, like the netdevs.
 */
struct uam_link_port;
typedef struct uam_board_link {
    const char           *name;
    struct uam_link_port *port;
} uam_board_link;

typedef struct uam_board_config {
    uint64_t                ram_size;      /* 0 = board default */
    uam_unknown_mmio_policy unknown_mmio;
    uam_chardev            *console;       /* console backend; NULL discards output.
                                            * Owned by the caller; must outlive the machine. */
    const uam_board_option *options;
    size_t                  n_options;
    const uam_board_image  *images;
    size_t                  n_images;
    const uam_board_netdev *netdevs;
    size_t                  n_netdevs;
    bool                   *option_read;   /* optional, n_options entries: uam_board_config_option
                                            * sets entry i when it looks up options[i]'s key, so
                                            * the caller can tell which options the board never
                                            * asked for (the runner refuses them). NULL: not kept. */
    const uam_board_link   *links;
    size_t                  n_links;
} uam_board_config;

/* Lookups for boards: the last matching entry, or NULL. Looking a key up marks every option
 * of that key as read (option_read), found or not, so a board reads each key it accepts
 * whether or not it is given. */
const char *uam_board_config_option(const uam_board_config *cfg, const char *key);
const char *uam_board_config_image(const uam_board_config *cfg, const char *name);
uam_netdev *uam_board_config_netdev(const uam_board_config *cfg, const char *name);
struct uam_link_port *uam_board_config_link(const uam_board_config *cfg, const char *name);

typedef struct uam_machine uam_machine;

/*
 * A hart, the machine's address space and its clock as bricks: each is a small
 * descriptor the machine holds, pointing at the core object it stands for. The core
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

/*
 * Board hook run when the guest (or the host) requests a reset, before the
 * machine is reset. Typical work: re-load boot images into RAM (a reboot may
 * have overwritten them), or choose m->reset_pc. Devices are reset by their own `reset` op.
 */
typedef void (*uam_machine_reset_hook)(uam_machine *m, uam_reset_kind kind, void *ctx);

/* Extra state saved in snapshots (uam_machine_add_state). */
typedef void (*uam_state_save_fn)(void *ctx, uam_state_writer *w);
typedef void (*uam_state_restore_fn)(void *ctx, uam_state_reader *r);
typedef struct uam_state_part {
    char                *name;
    uam_state_save_fn    save;
    uam_state_restore_fn restore;
    void                *ctx;
} uam_state_part;

/*
 * A named way to hand the guest a block of bytes (uam_machine_add_input): a UART's
 * receive FIFO, a DMA buffer, a mailbox. Boards publish the inputs their devices
 * offer; tools (a fuzz harness, a replay tool) pick one by name, so they never need to
 * know a concrete device. Called between runs; returns non-OK if the bytes cannot be
 * delivered (e.g. too long).
 */
typedef uam_status (*uam_input_fn)(void *ctx, uam_machine *m, const uint8_t *data, size_t len);
/*
 * Optional, for an input a fuzzer mutates (uam_machine_set_input_fixup): make a mutated
 * input well formed before it runs - recompute a checksum, a length field, a frame. The
 * input is data[0..len) in a buffer of `cap` bytes; returns its new length (at most cap).
 * It must be idempotent (a fixed input fixed again is unchanged): what a fuzzer saves and
 * replays is the fixed input.
 */
typedef size_t (*uam_input_fixup_fn)(void *ctx, uint8_t *data, size_t len, size_t cap);

typedef struct uam_machine_input {
    char        *name;
    uam_input_fn fn;
    void        *ctx;
    uam_input_fixup_fn fixup;      /* or NULL */
    void              *fixup_ctx;
} uam_machine_input;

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

/*
 * ABI handshake. A board is compiled against these headers but may be linked
 * against a libuam built from other ones; if the struct layouts differ, the
 * two sides disagree on field offsets and memory is silently corrupted. So
 * the entry points a board calls first (uam_board_register, uam_machine_init,
 * uam_machine_add_device) are macros that pass the layout the caller was
 * compiled with. On a mismatch the library logs each differing item and
 * exits with UAM_ABI_EXIT_STATUS (the runner's status for setup errors): a
 * mixed build is never usable, and an error status could be ignored. The check
 * runs before the library touches any of the caller's structs, so nothing is
 * corrupted and no core dump is needed. Programs that want to handle a mismatch
 * themselves can call uam_abi_check(UAM_ABI_LAYOUT, ...) first.
 * A board built against headers older than this handshake fails to link.
 */
#define UAM_ABI_EXIT_STATUS 2
typedef struct uam_abi_layout {
    uint32_t version;   /* UAM_ABI_VERSION; always the first member */
    uint32_t self;      /* sizeof(uam_abi_layout) */
    uint32_t machine, exec, cpu, bus, sched, timer, device, chardev, netdev,
             board, board_config;
} uam_abi_layout;

#define UAM_ABI_LAYOUT (&(const uam_abi_layout){                                  \
        UAM_ABI_VERSION, sizeof(uam_abi_layout), sizeof(uam_machine),           \
        sizeof(uam_exec), sizeof(uam_cpu), sizeof(uam_bus), sizeof(uam_sched),  \
        sizeof(uam_timer), sizeof(uam_device), sizeof(uam_chardev),             \
        sizeof(uam_netdev), sizeof(uam_board), sizeof(uam_board_config) })

/* True if `caller` matches the library; otherwise logs every difference,
 * attributed to `entry`, and returns false. */
bool uam_abi_check(const uam_abi_layout *caller, const char *entry);

uam_status uam_machine_init_abi(uam_machine *m, const uam_isa *isa, const uam_abi_layout *abi);
#define uam_machine_init(m, isa) uam_machine_init_abi((m), (isa), UAM_ABI_LAYOUT)
/* Does nothing to a zeroed machine that uam_machine_init never saw. */
void       uam_machine_fini(uam_machine *m);
/* The machine's name (uam_machine.name). */
const char *uam_machine_name(const uam_machine *m);
/*
 * Place a device under its name (uam_device_init): the machine owns it from then on
 * (reset, saved and destroyed with the machine). Refused, and the device stays the
 * caller's: UAM_ERR_INVALID for a brick that is not a device or a name that is not
 * [a-z0-9_.-]+, UAM_ERR_EXISTS when the machine has a brick of that name already (the
 * error line names both).
 */
uam_status uam_machine_add_device_abi(uam_machine *m, uam_device *dev, const uam_abi_layout *abi);
#define uam_machine_add_device(m, dev) uam_machine_add_device_abi((m), (dev), UAM_ABI_LAYOUT)
/* Reset the hart and every device; start executing at `entry` (which becomes
 * the machine's reset_pc). RAM and the translation cache are preserved. */
void       uam_machine_reset(uam_machine *m, uint64_t entry);

/*
 * Multiprocessor machines. Add `count` processors of the machine's ISA after
 * uam_machine_init (and before the first reset): processor i has hartid i,
 * is the brick "hart<i>" (refused with UAM_ERR_EXISTS if a device has that name),
 * has its own registers, translation cache and JIT, and shares the bus and the
 * clock. uam_exec_run(&m->exec, n) then runs all of them, interleaved
 * deterministically in slices of `quantum` instructions (0 = default 4096;
 * uam_machine_set_quantum), n counting every processor's instructions. The
 * ISA decides what an extra processor does at reset (x86: waits for a
 * startup IPI). Snapshots hold every processor and where the interleaving
 * stands, so a restored machine interleaves exactly as the original would.
 * A processor added later - after a run, or from a device or hook during one -
 * gets processor 0's executor settings and instruments (uam_exec_inherit: the
 * JIT, traces, PC hooks, passes, coverage, compare logging, call tracking and
 * the observers); added during a run, it runs from the next round on.
 */
uam_status uam_machine_add_cpus(uam_machine *m, unsigned count);
unsigned   uam_machine_ncpus(const uam_machine *m);
uam_cpu   *uam_machine_cpu(uam_machine *m, unsigned i);    /* NULL beyond the last */
uam_exec  *uam_machine_exec(uam_machine *m, unsigned i);
void       uam_machine_set_quantum(uam_machine *m, uint32_t insns);
/*
 * Observers on every processor: each processor's executor gets the same PC
 * hook, exception or interrupt observer, or IR pass, and callbacks receive the
 * processor that ran into them as `cpu` (cpu->hartid). With one processor these
 * are the uam_exec_* calls on m->exec. Processors added later inherit what
 * processor 0 has (uam_machine_add_cpus).
 */
uam_status uam_machine_add_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool       uam_machine_remove_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
/* Exception observers, interrupt observers and cpu observers (uam_exec_add_exc_hook,
 * _irq_hook, _cpu_observer) on every processor: the id returned (>= 0; -1 when out of
 * memory) stands for the subscription on all of them, and remove takes it off all. */
int        uam_machine_add_exc_hook(uam_machine *m, uam_exc_hook_fn fn, void *ctx);
void       uam_machine_remove_exc_hook(uam_machine *m, int id);
int        uam_machine_add_irq_hook(uam_machine *m, uam_irq_hook_fn fn, void *ctx);
void       uam_machine_remove_irq_hook(uam_machine *m, int id);
int        uam_machine_add_cpu_observer(uam_machine *m, const uam_cpu_observer *obs);
void       uam_machine_remove_cpu_observer(uam_machine *m, int id);
/* uam_exec_set_history / uam_exec_history_clear on every processor. */
uam_status uam_machine_set_history(uam_machine *m, uint32_t n);
void       uam_machine_history_clear(uam_machine *m);
uam_status uam_machine_add_pass(uam_machine *m, const uam_pass *p);
bool       uam_machine_remove_pass(uam_machine *m, const uam_pass *p);
/*
 * Coverage on every processor, into `state`'s map (uam_exec_set_coverage):
 * processor 0 counts in `state`, every other processor in a copy the machine
 * keeps (same map and history shape, its own history), so an edge never joins
 * two processors' paths and the map does not depend on where slices end
 * beyond what the guest itself does. uam_machine_cov_state(m, i) is processor
 * i's state (NULL with coverage off): reset each one's history
 * (uam_cov_reset_prev) where `state`'s would be reset.
 */
uam_status uam_machine_set_coverage(uam_machine *m, const uam_cov_site *sites, size_t n,
                                    uam_cov_state *state, char *err, size_t errlen);
uam_status uam_machine_set_block_coverage(uam_machine *m, uam_cov_state *state);
/* Block coverage with options (uam_exec_set_block_coverage_ex, exec.h) on every processor. */
uam_status uam_machine_set_block_coverage_ex(uam_machine *m, uam_cov_state *state,
                                             const uam_cov_block_opts *o);
uam_cov_state *uam_machine_cov_state(uam_machine *m, unsigned i);
/* Compare instrumentation on every processor (uam_exec_set_cmp), all reporting to `s`
 * (processors run one at a time, so they can share it); NULL turns it off.
 * uam_machine_cmp_attach is uam_exec_cmp_attach on every processor. */
uam_status uam_machine_set_cmp(uam_machine *m, uam_cmp_state *s);
void       uam_machine_cmp_attach(uam_machine *m, bool on);
/* Every processor's executor statistics, added up. */
void       uam_machine_get_stats(const uam_machine *m, uam_exec_stats *out);
/* Instructions every processor has retired (their icounts added up). */
uint64_t   uam_machine_icount(const uam_machine *m);
/* The processor running now (its hartid; 0 between runs and with one). For
 * devices that answer each processor differently. Takes the machine. */
unsigned   uam_machine_current_cpu(void *machine);
/*
 * Register state that is neither a device nor the hart - board-private data,
 * state an analysis keeps alongside the guest - so snapshots save and restore
 * it (snapshot.h). `name` identifies it in a snapshot and must be unique.
 */
uam_status uam_machine_add_state(uam_machine *m, const char *name, uam_state_save_fn save,
                                 uam_state_restore_fn restore, void *ctx);
/* Take it out again (false: no such state). Snapshots taken with it no longer fit. */
bool       uam_machine_remove_state(uam_machine *m, const char *name);
/* Publish a named input (see uam_input_fn); `name` must be unique. */
uam_status uam_machine_add_input(uam_machine *m, const char *name, uam_input_fn fn, void *ctx);
/* Give the input `name` a fix-up for mutated inputs (uam_input_fixup_fn; NULL: none). */
uam_status uam_machine_set_input_fixup(uam_machine *m, const char *name, uam_input_fixup_fn fn,
                                       void *ctx);
/* The input called `name`, or NULL. */
const uam_machine_input *uam_machine_find_input(const uam_machine *m, const char *name);
/*
 * Host state that a snapshot restore does not undo - a disk image written through to
 * its file, a flash written back to its image - is named here by whoever creates it,
 * with what to do instead (`remedy`, e.g. the option that avoids it). Snapshots of the
 * machine are taken and restored as usual, without that state; the fuzz harness, whose
 * iterations a restore must undo, refuses such a machine and prints both.
 */
uam_status  uam_machine_note_unrestorable(uam_machine *m, const char *what, const char *remedy);
/* (Called after uam_machine_init, which starts the list empty.) */
uint32_t    uam_machine_n_unrestorable(const uam_machine *m);
/* Item i: what it is (and *remedy, if remedy is not NULL), or NULL past the end. */
const char *uam_machine_unrestorable(const uam_machine *m, uint32_t i, const char **remedy);
/* Stop callback usable by devices: ctx is the machine. */
void       uam_machine_stop_cb(void *ctx, int64_t status);
/*
 * Reset line sink usable by devices: a rising edge requests a reset of kind
 * `input` (uam_reset_kind), performed between instructions without leaving
 * uam_exec_run. The device lowers its line again, typically in its `reset`.
 *     uam_signal_connect(&rst->sys_reset, uam_machine_reset_sink, m, UAM_RESET_SYSTEM);
 */
void       uam_machine_reset_sink(void *machine, unsigned input, int level);

typedef struct uam_board {
    const char *name;
    const char *description;
    /* m is zeroed. On failure the caller calls uam_machine_fini, so build may fail
     * before or after uam_machine_init. */
    uam_status (*build)(uam_machine *m, const uam_board_config *cfg);
} uam_board;

/*
 * Board registry. The library contains no boards; a program registers the
 * ones it links (see uam/boards.h for the stock set, which uam-run uses).
 * Registering a name twice replaces the earlier board.
 */
#define UAM_MAX_BOARDS 64u
uam_status       uam_board_register_abi(const uam_board *board, const uam_abi_layout *abi);
#define uam_board_register(board) uam_board_register_abi((board), UAM_ABI_LAYOUT)
const uam_board *uam_board_find(const char *name);
void             uam_board_list(FILE *out);

#endif /* UAM_MACHINE_H */

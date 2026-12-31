/*
 * uam/machine.h - Machine composition and boards.
 *
 * A machine holds its harts (of one ISA or of several), its address spaces, its clock and
 * the devices a board creates, in a world (world.h). Boards are the only code that knows
 * concrete ISAs and devices at the same time; a board fills a world from a
 * uam_board_config (uam_board.build).
 *
 * Every hart, address space, the clock and every device of a machine is a brick
 * (brick.h) with a name unique in the machine: the harts' names ("hart0", "hart1", ...
 * from uam_machine_add_harts), "bus" for the first address space, "clock", and the names
 * the board gives its other spaces and its devices. uam_machine_find finds any
 * of them, uam_machine_next walks them in the order placed.
 *
 * Dependencies: everything public (this is the composition layer).
 */
#ifndef UAM_MACHINE_H
#define UAM_MACHINE_H

#include <stdio.h>

#include "uam/brick.h"
#include "uam/chardev.h"
#include "uam/clock.h"
#include "uam/cmp.h"
#include "uam/cov.h"
#include "uam/device.h"
#include "uam/hart.h"
#include "uam/instrument.h"
#include "uam/isa.h"
#include "uam/netdev.h"
#include "uam/pass.h"
#include "uam/port.h"
#include "uam/signal.h"
#include "uam/space.h"
#include "uam/state.h"
#include "uam/wire.h"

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
 * attachment is a cable left unplugged. The netdev is a backend of the world
 * the board builds (backend.h), opened by the caller, which also services it
 * (uam_host_add_netdev); the world frees it after its machines.
 */
typedef struct uam_board_netdev {
    const char *name;
    uam_netdev *nd;
} uam_board_netdev;

/*
 * A link port for one of the board's own devices ("--link can0=unix:hub.sock",
 * uam/link.h): the device takes it with uam_link_port_set_frontend. Looked up
 * by the board's own names (uam_board_config_link); a port left out is not
 * connected. Owned by the caller; its node must outlive the world's backends.
 */
struct uam_link_port;
typedef struct uam_board_link {
    const char           *name;
    struct uam_link_port *port;
} uam_board_link;

typedef struct uam_board_config {
    uint64_t                ram_size;      /* 0 = board default */
    uam_unknown_mmio_policy unknown_mmio;
    uam_chardev            *console;       /* console backend; NULL discards output. A
                                            * backend of the world the board builds: a board
                                            * finds any other by its path, "/name"
                                            * (uam_world_find). */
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
 * A hook run when the guest (or the host) requests a reset, before the machine is reset
 * (uam_machine_add_reset_hook): its kind, and for UAM_RESET_DOMAIN the reset domain
 * (NULL otherwise). Typical work: re-load boot images into RAM (a reboot may have
 * overwritten them), or choose the reset pc (uam_machine_set_reset_pc); a tool notes that
 * a reset happened. Devices are reset by their own `reset` op.
 */
typedef void (*uam_machine_reset_hook)(uam_machine *m, uam_reset_kind kind, uam_brick *domain,
                                       void *ctx);
/* What frees a board's private data when its machine is finished (uam_machine_set_board_data). */
typedef void (*uam_board_fini_fn)(uam_machine *m);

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

/*
 * ABI handshake. A board is compiled against these headers but may be linked
 * against a libuam built from other ones; if the struct layouts differ, the
 * two sides disagree on field offsets and memory is silently corrupted. So
 * the entry points a program, a board or a device calls first (uam_world_new,
 * uam_machine_new, uam_board_register, uam_device_new) are macros that pass the
 * layout the caller was compiled with. On a mismatch the library logs each differing item and
 * exits with UAM_ABI_EXIT_STATUS (the runner's status for setup errors): a
 * mixed build is never usable, and an error status could be ignored. The check
 * runs before the library touches any of the caller's structs, so nothing is
 * corrupted and no core dump is needed. Programs that want to handle a mismatch
 * themselves can call uam_abi_check(UAM_ABI_LAYOUT, ...) first.
 * A board built against headers older than this handshake fails to link.
 */
#define UAM_ABI_EXIT_STATUS 2
/* The sizes are those of the installed layouts a caller embeds or reads: the base of
 * every brick, a device, the hart state an ISA module works on, a timer, the chardev and
 * netdev a backend fills, a board and its config. A machine, its address space, clock
 * and executor are the core's: a caller holds them through handles and never sees their
 * size. */
typedef struct uam_abi_layout {
    uint32_t version;   /* UAM_ABI_VERSION; always the first member */
    uint32_t self;      /* sizeof(uam_abi_layout) */
    uint32_t brick, device, cpu, timer, chardev, netdev, board, board_config;
} uam_abi_layout;

#define UAM_ABI_LAYOUT (&(const uam_abi_layout){                                  \
        UAM_ABI_VERSION, sizeof(uam_abi_layout), sizeof(uam_brick),             \
        sizeof(uam_device), sizeof(uam_cpu), sizeof(uam_timer),                 \
        sizeof(uam_chardev), sizeof(uam_netdev), sizeof(uam_board),             \
        sizeof(uam_board_config) })

/* True if `caller` matches the library; otherwise logs every difference,
 * attributed to `entry`, and returns false. */
bool uam_abi_check(const uam_abi_layout *caller, const char *entry);

/* The machine's name, unique in its world (uam_machine_new, world.h). */
const char *uam_machine_name(const uam_machine *m);
/*
 * Devices are created in their machine: creating is placing. A device's create function
 * takes the machine and the device's name first, then its own parameters, and returns
 * the device or NULL with the reason logged:
 *
 *     uam_device *uam_my_uart_create(uam_machine *m, const char *name, uam_chardev *cd)
 *     {
 *         my_uart *u = uam_device_new(m, name, sizeof(*u), &my_uart_ops);
 *         if (!u)
 *             return NULL;
 *         u->cd = cd;
 *         uam_timer_init(&u->timer, my_uart_tick, u);
 *         return &u->dev;
 *     }
 *
 * A create function only allocates and records its parameters: nothing runs before the
 * world is sealed (world.h). What needs the device's neighbours goes in its seal op, what
 * sets its power-on state in its reset op:
 *
 *     static void my_uart_seal(uam_brick *b)
 *     {
 *         my_uart *u = UAM_CONTAINER_OF(uam_device_of(b), my_uart, dev);
 *         u->clock = uam_device_clock(&u->dev);           (device.h)
 *         u->tick_hz = uam_clock_hz(u->clock);             (clock.h: ticks per second)
 *         uam_chardev_set_frontend(u->cd, my_uart_can_rx, my_uart_rx, u);
 *     }
 *
 * Serving an access (its read and write ops) the device takes the time of that access,
 * uam_device_now(&u->dev); in its timer callback it reads its clock, uam_clock_now.
 *
 * uam_device_new does the common part: it allocates `size` bytes, zeroed, which begin
 * with the device's uam_device (the name is copied into the same allocation), gives the
 * device `ops` and `name`, and places it in m, which owns it from then on: reset and
 * saved with the machine in the order placed, and freed with it in the reverse order.
 * Freeing a device is two steps: its destroy op, if its type has one, cancels its timers,
 * lets go of what it was given and frees what the device allocated itself (an array, an
 * open file), never the device; then the machine frees the allocation uam_device_new
 * made. A register view inside the device's allocation (uam_device_init) is not placed:
 * it is the device's own and goes with it. NULL, with the reason logged: the name is not [a-z0-9_.-]+, the machine has a
 * brick of that name already (the line names both), `ops` is not a device's, the world
 * is sealed (nothing is placed after sealing), or out of memory. Once it returns, the device is the machine's: a create function that fails
 * after it returns NULL and leaves the device placed, so its destroy op copes with the
 * parts it did not make. A macro: it passes the layout the caller was compiled with.
 */
void *uam_device_new_abi(uam_machine *m, const char *name, size_t size,
                         const uam_device_ops *ops, const uam_abi_layout *abi);
#define uam_device_new(m, name, size, ops) \
    uam_device_new_abi((m), (name), (size), (ops), UAM_ABI_LAYOUT)
/* Reset every device and every hart; `entry` becomes the machine's reset pc, where each
 * hart starts unless the board gave it its own (uam_hart_reset_pc). RAM and the
 * translation cache are preserved. Sealing performs
 * the first reset (world.h); a caller that loads an image resets again at its entry.
 * UAM_ERR_INVALID with an error line, the machine untouched, in a world not sealed, or
 * while m is in the middle of an access through a remote window whose owner runs (a
 * device of the owner resetting the reader from inside that run: a cross wire into the
 * reader's reset line reaches it at its own time instead; uam_machine_perform_reset
 * likewise). */
uam_status uam_machine_reset(uam_machine *m, uint64_t entry);

/* The clock a device counts on (uam_device_clock, device.h): recorded, and set when the
 * world is sealed; without it the device counts on its machine's. The clock must be of
 * the device's machine (fit). UAM_ERR_SEALED after sealing. */
uam_status uam_device_set_clock(uam_device *dev, uam_clock *clock);

/* The UAM_ACC_BOARD bits (access.h) device dev's own accesses carry as a master (its DMA),
 * which an observer of them reads in their record: a parameter, before sealing
 * (UAM_ERR_SEALED after it). UAM_ERR_INVALID: bits outside UAM_ACC_BOARD, a device not
 * placed in a machine. Each refusal with an error line. */
uam_status uam_device_set_access_bits(uam_device *dev, unsigned bits);

/*
 * What a board sets on its machine. The board's name, for messages (a string that
 * outlives the machine). The reset pc: where a reset starts (the board's vector, then
 * the last entry passed to uam_machine_reset, e.g. the image's). Board-private data, and
 * what frees it when the machine is finished (fini runs before the devices are
 * destroyed; NULL: nothing).
 */
void        uam_machine_set_board_name(uam_machine *m, const char *name);
const char *uam_machine_board_name(const uam_machine *m);
void        uam_machine_set_reset_pc(uam_machine *m, uint64_t pc);
uint64_t    uam_machine_reset_pc(const uam_machine *m);
void        uam_machine_set_board_data(uam_machine *m, void *data, uam_board_fini_fn fini);
void       *uam_machine_board_data(const uam_machine *m);
/* The board data's fini as set now, for code that wraps it (a board on top of another). */
uam_board_fini_fn      uam_machine_board_fini(const uam_machine *m);
/*
 * Reset hooks (uam_machine_reset_hook), any number, at any time: a subscriber list
 * (common.h), called in the order added (a board's, added while it builds, before a
 * tool's), each before a reset the guest or the host requests. add returns an id (>= 0;
 * -1 when out of memory or fn is NULL); remove takes that id off, inside a call round too
 * (the one removed is not called again).
 */
int         uam_machine_add_reset_hook(uam_machine *m, uam_machine_reset_hook fn, void *ctx);
void        uam_machine_remove_reset_hook(uam_machine *m, int id);
/* A reset as one the guest requests (a line into "reset:system" or "reset:cpu", or into a
 * reset domain's "reset"), done now, between runs (a monitor's reset command): the reset
 * hooks, then a system reset at the reset pc (uam_machine_reset), each hart reset at its
 * own reset pc (UAM_RESET_CPU), or reset domain `domain` of m reset (UAM_RESET_DOMAIN;
 * `domain` is read for no other kind). A request pending is left as it is.
 * UAM_ERR_INVALID, logged, the machine untouched: a world not sealed, UAM_RESET_DOMAIN
 * without a reset domain of m, m in the middle of an access through a remote window
 * (uam_machine_reset). */
uam_status  uam_machine_perform_reset(uam_machine *m, uam_reset_kind kind, uam_brick *domain);
/* The commands a board offers a monitor that does not exist yet
 * (uam_monitor_offer_command): the monitor's list, kept with the machine, and what frees
 * it when the machine is finished (before its devices; NULL: nothing). */
void       *uam_machine_monitor_offers(const uam_machine *m);
void        uam_machine_set_monitor_offers(uam_machine *m, void *offers, uam_board_fini_fn fini);

/*
 * The machine's bricks as handles: its harts (hart.h; NULL beyond the last), its first
 * address space (space.h, named "bus") and its clock (clock.h, named "clock"). Asking for
 * the space or the clock places the default one when the board placed none (the first
 * hart asks for both), and returns the one there otherwise; a machine has one clock, and
 * further spaces only where its board places them (uam_space_new, space.h). NULL:
 * the name is taken by another brick (logged). A board that wants a tick to be worth other
 * than 10 ns sets the clock's rate once, before sealing (uam_clock_set_hz, clock.h): every
 * device and link node that counts on the clock converts with it.
 */
unsigned    uam_machine_nharts(const uam_machine *m);
uam_hart   *uam_machine_hart(uam_machine *m, unsigned i);
/*
 * The hart a tool means when it names none: the first placed (NULL before one is). Every
 * tool can name a hart (hart=, uam/name.h); this one stands in only where none is named
 * and one hart's ISA, view, pc or byte order is wanted. Its callers, each such a place:
 *   - uam-run: the image's hart (an --image NAME=FILE names the others); the ISA of
 *     --log-pc register names and of --backtrace's pc mask without hart=; the instruction
 *     count --trace-after +N counts from; the stop line's pc and the stream --history and
 *     --backtrace print to at the end; the fuzz target without a --fuzz-begin hart=
 *     (uam_runner_setup.hart).
 *   - the fuzz harness: the fuzz target without uam_fuzz_config.hart (uam_fuzz_hart).
 *   - the monitor: a client's hart until it selects one (hart NAME).
 *   - rules: the ISA of a rule's register names without hart=.
 *   - mmio rules and the uninit check: the byte order of a space no hart executes in.
 */
uam_hart   *uam_machine_default_hart(uam_machine *m);
uam_space  *uam_machine_space(uam_machine *m);
uam_clock  *uam_machine_clock(uam_machine *m);

/*
 * Running. uam_machine_run, the world's runner's entry for one machine (world.h), runs
 * every hart, interleaved (uam_machine_add_harts), until something stops it, or for
 * max_insns instructions in all (0: no limit): UAM_STOP_INSN_LIMIT at the first instruction
 * boundary at which max_insns or more have retired since the run began, every hart's
 * counted, on one hart or several, either clock; an instruction group that retires as one
 * (a branch and its delay slot, the rest of a Thumb IT block) may carry it past by the
 * rest of the group. Where it stops is the same on every run and on either backend (the
 * hart running then, its pc, every hart's state). uam_machine_stop requests a stop with a
 * status (an exit code; what TRAP HALT and a test finisher report): safe from a device, a
 * hook, or a signal handler (one that interrupts the thread running the machine, or any
 * in a program of one thread), and the only call on a machine that is; no call on a
 * machine is safe from another thread while it runs (docs/threads.md). From a device or a
 * hook whichever hart runs stops at the next instruction boundary; under the JIT a
 * request from a signal handler is seen at a block boundary at most a few thousand blocks
 * on.
 * stop_pending: a stop was requested and is still standing: a run returns
 * UAM_STOP_REQUEST at once until it is withdrawn (cancel_stop; a snapshot restore
 * withdraws it too). The time bounds are deterministic (no host time is involved): the run
 * stops with UAM_STOP_TIME_LIMIT once the clock reaches max_time (0: only at
 * UAM_SCHED_TIME_MAX), and with UAM_STOP_LIVELOCK after max_stall rounds in which timers
 * fire and no instruction retires (0: never). A machine of a world not sealed does not
 * run: UAM_STOP_ERROR with an error line.
 */
uam_stop_reason uam_machine_run(uam_machine *m, uint64_t max_insns);
void        uam_machine_stop(uam_machine *m, int64_t status);
int64_t     uam_machine_stop_status(const uam_machine *m);
/* The hart that ended the machine's last run: the one that took the trap, faulted, reached
 * the hook or the guard, or in whose turn the stop was asked for (by a device it accessed, or
 * by a timer or a signal that came in its turn). NULL: no one hart did (a limit, a deadlock, a
 * livelock, a stop asked for while every hart waited), or the machine has not run. Where the
 * run stopped is then this hart's pc (uam_hart_pc), not the first hart's. Of the run, not
 * of the machine's state: a snapshot does not hold it. */
uam_hart   *uam_machine_ended_by(const uam_machine *m);
bool        uam_machine_stop_pending(const uam_machine *m);
void        uam_machine_cancel_stop(uam_machine *m);
/* The two halves of uam_machine_stop, for a tool that owns the run (a debugger, the
 * monitor): set_stop_status sets the status a run reports and requests nothing;
 * request_stop makes a stop pending and leaves the status as it is. request_stop does not
 * interrupt the processor running now: uam_cpu_request_exit makes it see the request at
 * once. */
void        uam_machine_set_stop_status(uam_machine *m, int64_t status);
void        uam_machine_request_stop(uam_machine *m);
void        uam_machine_set_max_time(uam_machine *m, uint64_t tick);
uint64_t    uam_machine_max_time(const uam_machine *m);
void        uam_machine_set_max_stall(uam_machine *m, uint64_t rounds);
/* From inside an access the machine refuses (an unmapped address, a device's fault): the
 * run stops with `why` at the faulting instruction of the processor making it, before it
 * takes any exception. */
void        uam_machine_stop_at_fault(uam_machine *m, uam_stop_reason why);

/*
 * Frames. What a frame is to whoever counts them (a scripted input's `frame 120`, input.h; a
 * program's or the monitor's wait, wait.h): a period the board declares before sealing, in
 * ticks of the machine's root clock. Frame k begins at first + k * period. It is arithmetic
 * alone: no brick, no timer, nothing in a snapshot, and nothing that depends on whether a
 * presenter shows them (--video); a board that has one gives it the same period.
 * set_frames: UAM_ERR_INVALID for a period of 0 or a number at or past the horizon,
 * UAM_ERR_SEALED once sealing has begun its work (both logged); a later call replaces an
 * earlier one. frame_at: false where no frames were declared, or frame k begins at or past
 * UAM_SCHED_TIME_MAX.
 */
uam_status uam_machine_set_frames(uam_machine *m, uint64_t first, uint64_t period);
bool       uam_machine_frame_at(const uam_machine *m, uint64_t k, uint64_t *tick);

/*
 * Harts. Every hart of a machine is equal: placed by name (uam_machine_add_hart, NULL with
 * the reason logged) or `count` at a time (uam_machine_add_harts, named "hart<i>" from the
 * number placed so far). Hart i has index i (and, unless the board gives another with
 * uam_hart_set_arch_id, the architectural id i its guest reads), its own
 * registers, translation cache and JIT, and shares the machine's clock and, unless the
 * board sets another (uam_hart_set_space), its first address space; the first hart
 * places both where the board has placed neither. uam_machine_run(m, n)
 * runs all of them, interleaved deterministically in slices of `quantum` instructions
 * (0 = default 4096; uam_machine_set_quantum), n counting every hart's instructions; harts
 * on cycle clocks (clock.h) keep time apart and take turns in rounds of `quantum` root
 * ticks instead, no hart passing a timer before every hart has reached it. The
 * ISA decides what a further hart does at reset (x86: waits for a startup IPI).
 * Snapshots hold every hart and where the interleaving stands, so a restored machine
 * interleaves exactly as the original would.
 * Refused, with an error line: a name taken or not a name (UAM_ERR_EXISTS when taken,
 * from add_harts), a hart placed once the world is sealed (UAM_ERR_SEALED from add_harts),
 * or after an instrument is on its harts (a hook, an observer, a pass, coverage, a
 * history) on any hart, or on the whole machine (instrument.h): harts are placed first. The harts of a machine may be of unlike
 * ISAs, each with its own reset pc and architectural id (hart.h).
 */
uam_hart  *uam_machine_add_hart(uam_machine *m, const char *name, const uam_isa *isa);
uam_status uam_machine_add_harts(uam_machine *m, const uam_isa *isa, unsigned count);
unsigned   uam_machine_ncpus(const uam_machine *m);
/* Processor i as its ISA module sees it (cpu.h), as hooks and observers receive it;
 * NULL beyond the last. */
uam_cpu   *uam_machine_cpu(uam_machine *m, unsigned i);
void       uam_machine_set_quantum(uam_machine *m, uint32_t insns);
/* How every hart runs: uam_hart_set_jit, _chain, _optimize, _verify, _max_block on each
 * (hart.h). set_jit returns whether every hart has the JIT on. */
bool       uam_machine_set_jit(uam_machine *m, bool on);
void       uam_machine_set_chain(uam_machine *m, bool on);
void       uam_machine_set_optimize(uam_machine *m, bool on);
void       uam_machine_set_verify(uam_machine *m, bool on);
void       uam_machine_set_max_block(uam_machine *m, uint32_t n);
/*
 * Observers on every processor: each hart gets the same PC
 * hook, exception or interrupt observer, or IR pass, and callbacks receive the
 * processor that ran into them as `cpu` (cpu->index). Every hart is placed before
 * them (uam_machine_add_hart).
 */
uam_status uam_machine_add_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
bool       uam_machine_remove_pc_hook(uam_machine *m, uint64_t pc, uam_pc_hook_fn fn, void *ctx);
/* Exception observers, interrupt observers and cpu observers (uam_hart_add_exc_hook,
 * _irq_hook, _cpu_observer, hart.h) on every processor: the id returned (>= 0; -1 when out of
 * memory) stands for the subscription on all of them, and remove takes it off all. */
int        uam_machine_add_exc_hook(uam_machine *m, uam_exc_hook_fn fn, void *ctx);
void       uam_machine_remove_exc_hook(uam_machine *m, int id);
int        uam_machine_add_irq_hook(uam_machine *m, uam_irq_hook_fn fn, void *ctx);
void       uam_machine_remove_irq_hook(uam_machine *m, int id);
int        uam_machine_add_cpu_observer(uam_machine *m, const uam_cpu_observer *obs);
void       uam_machine_remove_cpu_observer(uam_machine *m, int id);
uam_status uam_machine_add_pass(uam_machine *m, const uam_pass *p);
bool       uam_machine_remove_pass(uam_machine *m, const uam_pass *p);
/* Every hart's statistics (uam_hart_get_stats), added up. */
void       uam_machine_get_stats(const uam_machine *m, uam_exec_stats *out);
/* Helper calls by helper, a diagnostic (uam-run's --stats): off by default, and then the
 * executors pay one test per HELPER op. On (count_helpers true, for the harts placed;
 * UAM_ERR_NOMEM if the counts cannot be allocated), every hart counts each HELPER op it
 * executes, on the interpreter or the JIT; false drops the counts. helper_calls calls fn
 * once per helper called at least once, with the counts of every hart of its ISA added up,
 * in the order of the ISAs' helper tables. Not state: no snapshot holds them. */
uam_status uam_machine_count_helpers(uam_machine *m, bool on);
void       uam_machine_helper_calls(const uam_machine *m,
                                    void (*fn)(void *ctx, const char *name, uint64_t calls),
                                    void *ctx);
/* Instructions every processor has retired (their icounts added up). */
uint64_t   uam_machine_icount(const uam_machine *m);
/* The processor running now (its index; 0 between runs and with one), for diagnostics
 * and tools. A device that answers each processor differently asks who makes the access
 * it serves (uam_device_access, device.h). Takes the machine. */
unsigned   uam_machine_current_cpu(void *machine);
/*
 * Register state that is neither a device nor the hart - board-private data,
 * state an analysis keeps alongside the guest - so snapshots save and restore
 * it (snapshot.h). `name` identifies it in a snapshot, as the record "state/NAME", and
 * must be unique.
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
/* The inputs, in the order published: how many, and input i (NULL beyond the last). */
uint32_t                 uam_machine_ninputs(const uam_machine *m);
const uam_machine_input *uam_machine_input_at(const uam_machine *m, uint32_t i);
/*
 * Say that m's state changed from outside a run of its world, other than through ember's
 * own calls (which say it themselves: a memory or register write, a line driven, host
 * input, a message sent, a reset, a run): a board's host code that sets a device's fields
 * itself, an input's fn before it does (the monitor's `input` calls it for the fn). A
 * partial restore of the world (uam_world_snapshot_restore_changed, snapshot.h) then restores m. A flag
 * store; any time, from m's own thread or between runs.
 */
void                     uam_machine_note_changed(uam_machine *m);
/*
 * Host state that a snapshot restore does not undo - a disk image written through to
 * its file, a flash written back to its image - is named here by whoever creates it,
 * with what to do instead (`remedy`, e.g. the option that avoids it). Snapshots of the
 * machine are taken and restored as usual, without that state; a tool whose runs a restore
 * must undo (the fuzz harness: uam_world_require with UAM_NEED_RESTORABLE, world.h)
 * refuses such a machine and prints both.
 */
uam_status  uam_machine_note_unrestorable(uam_machine *m, const char *what, const char *remedy);
uint32_t    uam_machine_n_unrestorable(const uam_machine *m);
/* Item i: what it is (and *remedy, if remedy is not NULL), or NULL past the end. */
const char *uam_machine_unrestorable(const uam_machine *m, uint32_t i, const char **remedy);
/*
 * The same, for what writes through to a host file as the guest runs (a store that a device
 * took, noted by uam_backend_take; a device that writes a file itself, noted by the device):
 * `what` names it and says so ("the log main/uart0 writes through to its host file"). The
 * item is noted unrestorable and marked: a recording and a replay of the machine are refused
 * (record.h), since a replay would start from what the recording left in the file.
 */
uam_status  uam_machine_note_write_through(uam_machine *m, const char *what, const char *remedy);
/* Whether item i of the list above was noted so; false past the end. */
bool        uam_machine_writes_through(const uam_machine *m, uint32_t i);
/*
 * The machine's reset requests as line ends (wire.h) and ports (port.h): a brick named
 * "reset", placed the first time it is asked for, with the inputs "system" and "cpu", and
 * notify offers of the same names. A high level on a wire into an input requests a reset
 * of that kind (uam_reset_kind), performed between instructions without leaving
 * uam_machine_run (the device lowers its line again, typically in its `reset`), and so does
 * each call through a port joined to an offer (its argument is not read); each input
 * takes any number of wires and each offer any number of ports, every one a request of
 * its own. The brick holds no state.
 *     uam_wire(uam_line_of(&kbc->brick, "reset"), uam_line_of(uam_machine_resets(m), "system"));
 *     uam_wire_named(m, "kbc:reset", "reset:system");      // after the first call
 *     uam_port_join_named(m, "wdt:reset", "reset:system"); // a notify port
 * NULL, logged, as for any placing (a brick named "reset" already, the world sealed).
 */
uam_brick *uam_machine_resets(uam_machine *m);
/*
 * Reset domains: a part of a machine that is reset by itself (a block of a chip, a
 * cluster of harts), while the rest runs on. A domain is a brick of kind machine and type
 * "reset-domain", placed in m under `name`, with one line input, "reset": a rising edge
 * on it, or a call of uam_reset_domain_pulse, requests the domain's reset. A brick is
 * under one domain at most (none: the machine alone); devices, harts and domains can be
 * put under one, a domain through `parent` (NULL: none) or uam_reset_domain_add, which
 * records the join; sealing carries it out, and refuses, as fit refusals naming both
 * bricks (brick.h), a brick put under two domains, one of another machine than the
 * domain's, and domains that nest in a cycle. After sealing a join is refused
 * (UAM_ERR_SEALED); a member that is not a device, a hart or a domain at once
 * (UAM_ERR_INVALID).
 *
 *     uam_brick *blk = uam_reset_domain(m, "blk", NULL);
 *     uam_reset_domain_add(blk, uam_hart_brick(uam_machine_hart(m, 1)));
 *     uam_reset_domain_add(blk, &dma->brick);
 *     uam_wire_named(m, "rstctl:blk", "blk:reset");
 *
 * Resetting a domain calls the `reset` op of every device under it, its nested domains'
 * included, in the order placed, with UAM_RESET_DOMAIN, and resets every hart under it
 * at its own reset pc (uam_hart_reset_pc), in the same walk; nothing else is touched:
 * RAM, the other bricks, the harts outside it, the instruments, the lines a tool holds.
 * A request is performed between blocks, as a system reset is, the reset hooks first
 * (they are told UAM_RESET_DOMAIN and the domain). Requests made before it is performed
 * are performed together: each domain requested once, a domain inside another requested
 * one not on its own; with a CPU reset, the CPU reset first, then the domains; a system
 * reset alone, which resets everything. A system reset resets every brick in the order
 * placed whatever domain it is under, as without domains. A domain's pending request is
 * its state, saved in snapshots as the record "state/reset-domain/NAME".
 *
 * uam_reset_domain: NULL, logged, as for any placing, or `parent` not a reset domain.
 * uam_reset_domain_pulse: the domain's reset requested (NULL or not a domain: nothing);
 * from the thread that runs the machine, not from a signal handler or another thread.
 * uam_brick_is_reset_domain: whether b is one. uam_reset_domain_of: the domain brick b
 * is put under (NULL: none). uam_reset_domain_member: the bricks put under `domain`
 * itself, in the order placed, i-th (NULL beyond the last).
 */
uam_brick *uam_reset_domain(uam_machine *m, const char *name, uam_brick *parent);
uam_status uam_reset_domain_add(uam_brick *domain, uam_brick *member);
void       uam_reset_domain_pulse(uam_brick *domain);
bool       uam_brick_is_reset_domain(const uam_brick *b);
uam_brick *uam_reset_domain_of(const uam_brick *b);
uam_brick *uam_reset_domain_member(const uam_brick *domain, unsigned i);
/*
 * The machine's stop request as a port (port.h): a brick named "stop", placed the first
 * time it is asked for, with a notify offer "status": each call through a port joined to
 * it stops the run as uam_machine_stop does, its argument the exit status (an int64_t
 * passed as uint64_t). The offer takes any number of ports; the brick holds no state.
 *     uam_machine_stops(m);
 *     uam_port_join_named(m, "finisher:finish", "stop:status");
 * NULL, logged, as for any placing (a brick named "stop" already, the world sealed).
 */
uam_brick *uam_machine_stops(uam_machine *m);

/*
 * A board fills a world (world.h): `build` creates the board's machines in w, by name (a
 * board of one machine names it "main"), and places their bricks. The caller made w and
 * frees it whatever build returns, so build may fail at any point.
 */
typedef struct uam_board {
    const char *name;
    const char *description;
    uam_status (*build)(uam_world *w, const uam_board_config *cfg);
} uam_board;

/*
 * Board registry. The library contains no boards; a program registers the
 * ones it links (see uam/boards.h for the stock set, which uam-run uses).
 * Registering a name twice replaces the earlier board. The registry is process-wide:
 * written before any world is sealed and read-only after, by any thread; a registration
 * while a sealed world is alive is refused with UAM_ERR_SEALED and a line
 * (docs/threads.md).
 */
#define UAM_MAX_BOARDS 64u
uam_status       uam_board_register_abi(const uam_board *board, const uam_abi_layout *abi);
#define uam_board_register(board) uam_board_register_abi((board), UAM_ABI_LAYOUT)
const uam_board *uam_board_find(const char *name);
void             uam_board_list(FILE *out);

#endif /* UAM_MACHINE_H */

/*
 * uam/device.h - The Device interface.
 *
 * A device is a register file reachable through an address space (space.h) plus whatever lines
 * (signal.h) and timers (clock.h) it owns. It is a brick (brick.h): `uam_device`
 * begins with the common base, and `uam_device_ops` begins with the brick type, which
 * holds what every brick owes (reset, save, restore, describe, destroy, the stateless
 * flag); what follows it is a device's alone. Devices embed `uam_device` as their first
 * member and implement `uam_device_ops`:
 *
 *     typedef struct my_uart { uam_device dev; ... } my_uart;
 *     static const uam_device_ops my_uart_ops = {
 *         .brick = { .kind = UAM_KIND_DEVICE, .type = "my-uart", .reset = my_uart_reset, ... },
 *         .read = my_uart_read, .write = my_uart_write,
 *     };
 *
 * The base ops take the brick; `uam_device_of` gives the device back:
 *
 *     static void my_uart_reset(uam_brick *brick, uam_reset_kind kind)
 *     {
 *         my_uart *u = UAM_CONTAINER_OF(uam_device_of(brick), my_uart, dev);
 *         ...
 *     }
 *
 * Devices never see the CPU, the ISA, or the IR. Offsets passed to read/write
 * are relative to the mapped base (or the absolute address for a space's
 * unmapped fallback device, uam_space_set_unmapped). Sizes are in bytes.
 *
 * Byte order and access width are the address space's job, not the device's:
 *
 *   - `endian` is the device's register byte order. Registers are passed as
 *     values; the bus byte-swaps only when an access's byte order differs from
 *     the device's, so a big-endian CPU reading a big-endian device register
 *     gets the register value, and a byte load at offset 0 gets its most
 *     significant byte. 0 means UAM_ACC_LE. A mapping can override it
 *     (uam_map_attrs.endian) when the same device sits on a bus of the other
 *     byte order.
 *   - `impl_min`/`impl_max` are the access sizes the device implements
 *     (0 = any). A narrower access is served by reading the containing
 *     impl_min-sized register and extracting its bytes; a wider one is split
 *     into impl_max-sized accesses. A narrow *write* goes to `write_masked`
 *     (the full register plus a byte-enable mask) if the device has one;
 *     otherwise the bus does read-merge-write. Devices whose reads have side
 *     effects should implement `write_masked`.
 *
 * With every field left 0 the bus passes accesses through unchanged and treats
 * the device as little-endian.
 *
 * Debuggers (gdb, uam-run --dump-mem) read memory with side-effect-free
 * accesses (UAM_ACC_DEBUG). A device region answers them only through `peek`:
 * a read with no side effects (no latches, FIFOs, read-to-clear, logging),
 * served like `read` (same sizes and byte order). A device that serves memory
 * through its read handler - a ROM or flash window, a frame buffer - should
 * implement it (often `.peek = .read` when reads are pure); without it a
 * debugger cannot see the region at all.
 *
 * Time: a device counts on a clock (uam_device_clock, clock.h), which says what a tick
 * is worth (uam_clock_hz). Serving an access (in `read`, `write`, `write_masked`, `peek`
 * and what they call) a device asks for the time of that access, uam_device_now, never
 * its clock's now; in a timer callback, a seal or a reset op it reads its clock. A device
 * whose state moves with time can catch up lazily instead of arming a timer per change:
 * its optional `sync` op brings it up to a time, and the address space calls it with the
 * time of the access before every `read`, `write` and `write_masked` of the device (not
 * before `peek`, nor for a debugger's access). The scheduler does not call it: a timer
 * callback of the device brings the device up to date itself, through what `sync` calls.
 *
 * Snapshots (snapshot.h): a device takes part by implementing `save` and
 * `restore` with the state stream in state.h, or by setting
 * UAM_BRICK_STATELESS when it holds no guest-visible state. Taking a snapshot
 * of a machine with any other device fails, naming the device. Its record is
 * "dev/" and its name, which is unique in its machine (brick.h).
 *
 * Who is asking: a device that cares asks for the record of the access it is serving
 * (uam_device_access); its read and write ops are not told. A device whose region a
 * master does not see (a window that answers each processor with its own registers, one
 * of which has switched them off) returns UAM_ERR_UNCLAIMED from `read` or `write`: the
 * space then serves the access as one no region decodes (its unmapped device, else a
 * fault), as if the region were not there for that access (a region below it is not
 * looked for).
 *
 * Register names: the optional `regs` op gives tools a view of the device's registers
 * (uam/regs.h defines the view): a register table device names uam_regs_view, a
 * hand-written one may give a names-only table. Traces, the monitor and a debugger's
 * messages use it to name registers; the core never calls it on an access.
 *
 * Dependencies: access.h, brick.h, common.h, port.h, state.h, wire.h.
 */
#ifndef UAM_DEVICE_H
#define UAM_DEVICE_H

#include "uam/access.h"
#include "uam/brick.h"
#include "uam/common.h"
#include "uam/port.h"
#include "uam/state.h"
#include "uam/wire.h"

typedef struct uam_reg_view uam_reg_view;   /* uam/regs.h */

typedef struct uam_device_ops {
    uam_brick_type brick;            /* .kind = UAM_KIND_DEVICE; reset, save, restore, ... */
    unsigned    endian;              /* UAM_ACC_LE (0 = default) or UAM_ACC_BE */
    unsigned    impl_min, impl_max;  /* implemented access sizes in bytes; 0 = any */
    uam_status (*read)(uam_device *dev, uint64_t off, unsigned size, uint64_t *val);
    uam_status (*write)(uam_device *dev, uint64_t off, unsigned size, uint64_t val);
    /* Optional: write the bytes of `val` selected by `mask` (0xFF per enabled
     * byte, same layout as val) into the register at off. */
    uam_status (*write_masked)(uam_device *dev, uint64_t off, unsigned size, uint64_t val,
                               uint64_t mask);
    /* Optional: a read without side effects, for debuggers (see above). */
    uam_status (*peek)(uam_device *dev, uint64_t off, unsigned size, uint64_t *val);
    /* Optional: bring the device's state up to `time`, a tick of its clock (see above). */
    void (*sync)(uam_device *dev, uint64_t time);
    /* Optional: the device's registers, for tools (uam/regs.h): fills v and returns true.
     * A table device names uam_regs_view; a hand-written one may return a names-only
     * table (UAM_REGS_DESCRIBE). The core never calls it on an access. */
    bool (*regs)(const uam_device *dev, uam_reg_view *v);
} uam_device_ops;

struct uam_device {
    uam_brick    brick; /* brick.type is the device's uam_device_ops */
    uam_machine *home;  /* placed in no machine (a register view): the machine whose spaces
                         * map it, set when the first of them does; NULL until then, and
                         * unused for a placed device (brick.machine is its machine) */
};

/* The device's ops (its brick type is their first member). */
static inline const uam_device_ops *uam_device_ops_of(const uam_device *dev)
{
    return (const uam_device_ops *)(const void *)dev->brick.type;
}

/* The device behind the brick a device's own base op is given (no check: the op is only
 * ever called with its own device; a tool holding any brick uses uam_brick_device). */
static inline uam_device *uam_device_of(uam_brick *brick)
{
    return UAM_CONTAINER_OF(brick, uam_device, brick);
}

/* The clock the device counts on: the one the board set (uam_device_set_clock, machine.h)
 * or its machine's. Known from sealing on (world.h): a device asks in its seal op, the
 * first place it may, and keeps it. NULL before. */
uam_clock *uam_device_clock(const uam_device *dev);

/* The time the device acts at, in ticks of its clock: inside one of its access ops, the
 * time of that access; anywhere else, its clock's now. With the instruction clock the two
 * are the same number. 0 for a device with no clock (not sealed, or not in a machine). */
uint64_t   uam_device_now(const uam_device *dev);

/*
 * Who made the access the device is serving, and in what state (access.h): non-NULL while
 * one of the device's `read`, `write`, `write_masked` or `peek` ops runs (and its `sync`
 * op before them), for that access; NULL anywhere else. The master is the hart whose
 * fetch, load or store it is, NULL for a tool (a debugger's peek, uam_space_read and
 * uam_space_write), also when a device makes that call while serving another access: a
 * device that reaches memory on its own account uses the DMA calls (space.h), which name
 * it. attrs are the flags the address space was given, with the master's state bits
 * (UAM_ACC_USER, UAM_ACC_SECURE). Most devices never ask, and an access no device asks
 * about costs nothing to record: the record is worked out when asked. It is the address
 * space's: valid until the op returns or the device makes an access of its own through
 * that space (ask again after it). A device placed in no machine (a register view) is
 * found through the machine whose spaces map it; one only a bus outside any machine maps
 * (a core test's) gets NULL.
 */
const uam_access *uam_device_access(const uam_device *dev);

/* The UAM_ACC_BOARD bits the device's own accesses carry, as a master of DMA (set with
 * uam_device_set_access_bits, machine.h; 0 unless set). */
unsigned   uam_device_access_bits(const uam_device *dev);

/* Inside an access op: this access costs its master `cycles` more of its clock (a wait
 * state, a bus the device holds). A hart on a cycle clock (hart.h) is that much later from
 * here on: its later accesses and its next instruction see the stalled time. The
 * instruction clock counts instructions and ignores it, as does an access of a tool or of
 * a device's DMA. */
void       uam_device_stall(uam_device *dev, uint64_t cycles);
/* The most cycles one access to the device (one call of its read or write op) can add to
 * the hart that makes it, inside the instruction (REDESIGN 23.4): a stall it returns
 * (uam_device_stall), and the steals it arms on that hart (uam_hart_steal, hart.h) from
 * its access op, or from its timers' callbacks, which a bus-timed hart fires at a device
 * access, that the instruction's later accesses take. The time limit's rule (a hart on a
 * cost table stops before an instruction that would end past the limit, REDESIGN 22.17)
 * adds the sum of the machine's declarations for each access of an instruction, and for
 * each further call an access makes into a declaring device (an access the bus serves in
 * pieces: across regions, or in the device's register units, a partial unit's write read
 * first to merge where the device has no write_masked; bus.h, uam_bus_dev_calls) that
 * device's declaration, so that a stall or a steal never carries a hart past the time
 * limit or a world's grant. A table walk's write (UAM_ACC_WALK, access.h) is stalled by
 * nothing, and a device arms no steal from one. A device that declares nothing must stall and steal
 * nothing inside an instruction, or the limit may be passed by what it adds (a machine
 * whose devices declare nothing pays nothing). Before sealing (UAM_ERR_SEALED after); the
 * device placed in a machine (UAM_ERR_INVALID otherwise); a later declaration replaces an
 * earlier one; 0 withdraws it. */
uam_status uam_device_max_stall(uam_device *dev, uint64_t cycles);

/* Ready a device under `name`, which the device keeps pointing at. uam_device_new
 * (machine.h) does this for the device it creates in a machine; a device in storage of
 * its own that only a bus maps, never placed in a machine (a register view inside
 * another device, a test's), is readied with this alone. */
static inline void uam_device_init(uam_device *dev, const uam_device_ops *ops, const char *name)
{
    dev->brick.type = &ops->brick;
    dev->brick.name = name;
    dev->brick.machine = NULL;
    dev->brick.next = NULL;
    dev->brick.lines = NULL;
    dev->brick.ports = NULL;
    dev->home = NULL;
}

#endif /* UAM_DEVICE_H */

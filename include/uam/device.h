/*
 * uam/device.h - The Device interface.
 *
 * A device is a register file reachable through the bus plus whatever lines
 * (signal.h) and timers (sched.h) it owns. It is a brick (brick.h): `uam_device`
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
 * are relative to the mapped base (or the absolute address for the bus's
 * unmapped fallback device). Sizes are in bytes.
 *
 * Byte order and access width are the bus's job, not the device's:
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
 * Snapshots (snapshot.h): a device takes part by implementing `save` and
 * `restore` with the state stream in state.h, or by setting
 * UAM_BRICK_STATELESS when it holds no guest-visible state. Taking a snapshot
 * of a machine with any other device fails, naming the device. Its record is
 * "dev/" and its name, which is unique in its machine (brick.h).
 *
 * Dependencies: brick.h, common.h, state.h.
 */
#ifndef UAM_DEVICE_H
#define UAM_DEVICE_H

#include "uam/brick.h"
#include "uam/common.h"
#include "uam/state.h"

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
} uam_device_ops;

struct uam_device {
    uam_brick brick;    /* brick.type is the device's uam_device_ops */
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
}

#endif /* UAM_DEVICE_H */

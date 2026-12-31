/*
 * uam/space.h - A machine's address space, as boards and devices see it.
 *
 * The address space (uam_machine_space) holds a map of regions, each under a name:
 *   RAM    host-backed, read/write
 *   ROM    host-backed, read-only for guest accesses (the loader may write)
 *   device dispatched to a device (device.h)
 *   ROMD   a "ROM device": host-backed and fetchable while in ROM mode, with every
 *          write (and, out of ROM mode, every read) going to its device. Models
 *          memory-mapped flash with a command/register interface.
 *   alias  a window onto (part of) another region, e.g. mirrors of a flash chip;
 *          accesses behave exactly as on the target.
 * Accesses that hit no region go to an optional "unmapped" device (the unknown-MMIO
 * policy, devices/unknown_mmio.c) or fault.
 *
 * Regions may overlap when their priorities differ: an access goes to the
 * highest-priority region containing it (so catch-all windows sit at a low priority
 * under real devices, and a register can overlay part of a RAM or flash page). Overlap
 * at equal priority is an error. An access that spans several regions is split into
 * bytes.
 *
 * Byte order: RAM and ROM store guest bytes; the access attributes (access.h) decide
 * how bytes become a value. Devices see values in their own declared byte order
 * (device.h); the space converts.
 *
 * A region is part of its space, not a brick: a handle (uam_region) that a board or a
 * device keeps to change the region later (move it, enable it, a ROMD's mode), to alias
 * it, or to read what it is (uam_region_info_of). Its name is unique in its space, not in
 * the machine. The space keeps a copy of every name it is given, the region's and a
 * device mapping's (attrs->name) until sealing maps it: the caller's string need not
 * outlive the call (a name built in a buffer on the stack is fine).
 *
 * Spaces. A machine has one address space unless its board places more: the first,
 * named "bus", placed by default (uam_machine_space, machine.h), and further ones placed
 * with uam_space_new, each a map of its own. A hart executes in one space
 * (uam_hart_set_space, hart.h; by default the first). One RAM or ROM store can be seen
 * from two spaces (uam_space_map_shared): a write through either is a write to the
 * other's memory, the code translated from it included. A tool that attaches to memory
 * takes the space it attaches to, NULL meaning the first (a guard, a guarded heap), or a
 * hart and works in the space that hart executes in (the debugger's memory access, a rule
 * with hart=NAME); a virtual address of a space is translated through its first hart
 * (uam_space_hart).
 *
 * Dependencies: common.h, access.h.
 */
#ifndef UAM_SPACE_H
#define UAM_SPACE_H

#include <stdio.h>

#include "uam/access.h"
#include "uam/common.h"

/* The page: the granule of the space's dirty tracking and translation caches, and the
 * most of a guest virtual range one translation covers (a range is translated a page at
 * a time). */
#define UAM_PAGE_SHIFT 12u
#define UAM_PAGE_SIZE  (UINT64_C(1) << UAM_PAGE_SHIFT)

/* Does a translation of this uam_xlate.page_shift hold for less than a page? */
static inline bool uam_page_partial(unsigned page_shift)
{
    return page_shift - 1u < UAM_PAGE_SHIFT - 1u;
}

/* The bytes from va to the end of what such a translation holds for, a page at most. */
static inline uint64_t uam_page_room(uint64_t va, unsigned page_shift)
{
    const uint64_t size = uam_page_partial(page_shift) ? UINT64_C(1) << page_shift : UAM_PAGE_SIZE;
    return size - (va & (size - 1));
}

typedef struct uam_space   uam_space;
typedef struct uam_region  uam_region;
typedef struct uam_device  uam_device;
typedef struct uam_machine uam_machine;
typedef struct uam_hart    uam_hart;

/* Priority for catch-all windows such as devices/unimp.c, below every real device. */
#define UAM_PRIO_BACKGROUND (-1000)
/* Lowest priority for per-register MMIO rules (uam/mmio_rule.h): above catch-all
 * windows, below every real device. Rules use UAM_PRIO_STUB .. UAM_PRIO_STUB + 811. */
#define UAM_PRIO_STUB       (-900)

typedef enum uam_region_kind {
    UAM_REGION_RAM, UAM_REGION_ROM, UAM_REGION_MMIO, UAM_REGION_ROMD, UAM_REGION_ALIAS,
} uam_region_kind;

/* Optional mapping attributes; a zeroed struct (or NULL) gives the defaults. */
typedef struct uam_map_attrs {
    int         prio;     /* overlapping regions: the highest priority wins (default 0) */
    unsigned    endian;   /* device/ROMD: override the device's byte order (0 = device's own) */
    bool        disabled; /* start disabled (uam_space_region_enable) */
    const char *name;     /* device/ROMD: the region's name (NULL: the device's), which the
                           * space copies; a device mapped more than once gives each
                           * mapping its own, so uam_space_region finds each */
} uam_map_attrs;

/* What a region is (uam_region_info_of). */
typedef struct uam_region_info {
    const char     *name;      /* the space's copy: valid while the region is mapped */
    uint64_t        base, size;
    uam_region_kind kind;
    int             prio;
    bool            disabled;
    uam_device     *dev;       /* device and ROMD regions: the device; else NULL */
} uam_region_info;

/* Watchpoint callback: a guest data access hit a watched physical range. Runs
 * after the access completed; `val` is the value read or written. (A
 * UAM_WATCH_FAULT watch is called before, and instead of, the access.) */
typedef void (*uam_watch_fn)(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val);

enum { UAM_WATCH_READ = 1u << 0, UAM_WATCH_WRITE = 1u << 1,
       /* UAM_WATCH_FAULT: turn the watched range into a guard - a matching data access
        * (READ and/or WRITE, honouring the direction bits) faults like an unmapped page
        * (UAM_ERR_FAULT) instead of returning or storing data. Fetches, debug accesses
        * and DMA are exempt. The watch's fn is called BEFORE the access faults, with
        * `val` the value a write would have stored (0 for a read); it must not add or
        * remove watches. Guards with a stop/fault/log policy: uam/guard.h. */
       UAM_WATCH_FAULT = 1u << 2,
       /* UAM_WATCH_CHECK (uam_space_add_check): the watch's check function is asked
        * before each matching access and decides: true refuses it, as a UAM_WATCH_FAULT
        * watch would; false lets it through. The same accesses are exempt. */
       UAM_WATCH_CHECK = 1u << 3 };

/* The decision of a UAM_WATCH_CHECK watch: true to refuse the access (it then faults like
 * an unmapped page). `val`: the value a write would store (0 for a read). It must not add
 * or remove watches. */
typedef bool (*uam_watch_check_fn)(void *ctx, uint64_t addr, unsigned size, bool is_write,
                                   uint64_t val);

/*
 * Device access observer, for tracing: called after every guest access a device
 * serves - a device region, a ROMD region in device mode, or the unmapped device
 * (r == NULL) - with the access's absolute address, size, direction, the value read or
 * written (as the CPU sees it) and the device's status. Not for side-effect-free
 * accesses (fetches, debugger and loader peeks) or DMA. uam_origin_get says which
 * instruction made the access.
 */
typedef void (*uam_dev_access_fn)(void *ctx, const uam_region *r, uint64_t addr, unsigned size,
                                  bool is_write, uint64_t val, uam_status st);

/*
 * DMA observer, for tracing: called once per uam_space_dma_read/write with the
 * transfer's record (its master: the device that made it, NULL for a tool; and the
 * master's UAM_ACC_BOARD bits), its start address, length and direction, the region it
 * starts in (NULL if none) and its status. uam_origin_get says which instruction was
 * running when the device moved the data (none when a timer or host input drove it).
 */
typedef void (*uam_dma_access_fn)(void *ctx, const uam_access *acc, const struct uam_region *r,
                                  uint64_t addr, size_t len, bool is_write, uam_status st);

/* ---- spaces ---------------------------------------------------------------------- */

/* Place a further address space in machine m, named `name` (unique in the machine, as
 * every brick's name is), with no region: before sealing. The machine's first space is
 * placed ahead of it if it was not yet. NULL with an error line: a name that is not one
 * or is taken, a sealed world. */
uam_space *uam_space_new(uam_machine *m, const char *name);
/* Its brick (its name: "bus" for the machine's first). */
uam_brick *uam_space_brick(uam_space *s);
/* The machine's spaces in the order placed, the first being uam_machine_space's: i from 0
 * up to uam_machine_nspaces - 1 (NULL beyond the last). */
unsigned   uam_machine_nspaces(const uam_machine *m);
uam_space *uam_machine_space_at(uam_machine *m, unsigned i);
/* The first hart, in the order placed, that executes in s (uam_hart_set_space); NULL when
 * none does (a register space, a space only devices master). A tool that takes a space
 * translates a virtual address of it through this hart. */
uam_hart  *uam_space_hart(const uam_space *s);
/* The hart whose register space s is (uam_hart_reg_space, hart.h); NULL for a space of
 * memory. */
uam_hart  *uam_space_reg_hart(const uam_space *s);

/* ---- mapping --------------------------------------------------------------------- */

uam_status uam_space_map_ram(uam_space *s, const char *name, uint64_t base, uint64_t size);
/* *out (optional) receives the region handle. */
uam_status uam_space_map_ram_ex(uam_space *s, const char *name, uint64_t base, uint64_t size,
                                const uam_map_attrs *attrs, uam_region **out);
uam_status uam_space_map_rom(uam_space *s, const char *name, uint64_t base, uint64_t size,
                             const void *data, size_t len);
/*
 * Map device `dev` at [base, base+size), the region named as attrs->name says or as the
 * device (attrs: NULL for the defaults). A join (world.h): recorded, and the region added
 * when the world is sealed, so the region is there (uam_space_region, by its name) from
 * then on: a device that needs it takes it in its seal op. UAM_ERR_INVALID: no device, a
 * size of 0; UAM_ERR_SEALED after sealing. Each with an error line. Two enabled mappings
 * at one priority that overlap are refused at sealing (fit). A region name may repeat (a
 * device mirrored at several places under one name): uam_space_region finds the first.
 */
uam_status uam_space_map_device(uam_space *s, uam_device *dev, uint64_t base, uint64_t size,
                                const uam_map_attrs *attrs);
/*
 * Map ROM device `dev` at [base, base+size): a ROMD region (above) in ROM mode, its
 * backing store holding the first `len` bytes of `data` (copied now; NULL: none) and
 * zeros after them. A join, recorded and carried out as uam_space_map_device is; the
 * device takes its region (uam_space_region) in its seal op, to change its mode and
 * backing store.
 */
uam_status uam_space_map_romd(uam_space *s, uam_device *dev, uint64_t base, uint64_t size,
                              const void *data, size_t len, const uam_map_attrs *attrs);
/*
 * Map the store of RAM or ROM region `from_name` of space `from` (of s's machine; s
 * itself allowed) at [base, base+size) of s, named `name`, as a region of its kind: one
 * store seen from both. The whole store: size is the region's. A write through either
 * region is a write to the other's memory: a hart running code from it in one space runs
 * the new bytes after a write through the other. A snapshot saves the store once.
 * UAM_ERR_INVALID with an error line: no such region, not a RAM or ROM region, another
 * size, a space of another machine (naming both).
 */
uam_status uam_space_map_shared(uam_space *s, const char *name, uint64_t base, uint64_t size,
                                uam_space *from, const char *from_name,
                                const uam_map_attrs *attrs);
/*
 * A remote window: [base, base+size) of `reader` is [owner_base, +size) of `owner`, a space
 * of another machine of the same world, named `name` in reader's space and placed as a
 * brick of reader's machine under that name (kind device, type "remote-window"). Data only:
 * the owner's range is RAM or ROM (a write to ROM faults, as one there does), and a hart
 * does not fetch from a window (a fetch faults, as one from a device region does). Each
 * access first brings the owner's machine up to the access's time in the world: it is made
 * after every event of the owner before that time and before every one at it or after
 * (its timers, cross-wire changes, link messages and instructions), so a reader sees what
 * the owner held then and the owner sees a write from then on. The access is a tool's in the
 * owner's space (no master; watches and guards there see it); the reader's device observers
 * see it as a device access. A join, recorded and carried out at sealing, which refuses: an
 * owner range that is not wholly RAM or ROM (a device mapped over it included), windows of
 * two machines onto one machine, windows that form a cycle. After sealing the owner's map
 * is held to it: a change that would leave a window's range on anything but RAM or ROM is
 * refused as it is made (uam_space_region_enable and _move, uam_space_map_alias of a
 * device's region, an MMIO rule decoded there: UAM_ERR_INVALID or NULL, an error line
 * naming the window, the map as it was). attrs: prio and disabled as for
 * a device (endian and name are the window's own). UAM_ERR_INVALID (an error line): no
 * space, a register space, size 0, owner of reader's own machine or of another world;
 * UAM_ERR_SEALED after sealing.
 */
uam_status uam_space_map_remote(uam_space *reader, const char *name, uint64_t base,
                                uint64_t size, uam_space *owner, uint64_t owner_base,
                                const uam_map_attrs *attrs);
/* For a device of the reader's machine (a DMA engine) or a tool: [off, off+len) of window
 * region `window` (uam_space_region of its name) copied in memory order, the owner caught up
 * once to the reader's time, as uam_space_dma_read/_write in the owner's space (RAM, ROM or
 * ROMD in ROM mode read; RAM written). UAM_ERR_INVALID: not a window, or the range leaves
 * it; UAM_ERR_FAULT as the copy's. */
uam_status uam_remote_read(uam_region *window, uint64_t off, void *buf, size_t len);
uam_status uam_remote_write(uam_region *window, uint64_t off, const void *buf, size_t len);
/* What a window has served: accesses (bulk calls counted once each), the catch-ups that
 * ran the owner (not one that waits with nothing to wake it), those that found the owner
 * past the access's time (it cannot stop at every tick of its: a delay slot, an instruction
 * of several cycles; or it ran outside the world's runner) and those refused (the owner in a
 * run of its own). */
typedef struct uam_remote_stats {
    uint64_t reads, writes, catch_ups, ahead, refused;
} uam_remote_stats;
uam_status uam_remote_get_stats(const uam_region *window, uam_remote_stats *out);

/* Map [base, base+size) onto target's [offset, offset+size). */
uam_status uam_space_map_alias(uam_space *s, const char *name, uint64_t base, uint64_t size,
                               const uam_region *target, uint64_t offset,
                               const uam_map_attrs *attrs);
/* The device data accesses that hit no region go to (NULL: they fault). A join (world.h):
 * recorded, and set when the world is sealed; the last one recorded wins. UAM_ERR_SEALED
 * after sealing (an error line). */
uam_status uam_space_set_unmapped(uam_space *s, uam_device *dev);

/* ---- regions --------------------------------------------------------------------- */

/* Region handle by name (the name given when mapping), or NULL. */
uam_region     *uam_space_region(uam_space *s, const char *name);
/* The space's regions in decode order (highest priority first): i from 0 up to
 * uam_space_nregions - 1. */
unsigned        uam_space_nregions(const uam_space *s);
uam_region     *uam_space_region_at(uam_space *s, unsigned i);
/* The region an access to addr goes to (an alias is returned as itself), or NULL. */
const uam_region *uam_space_find(const uam_space *s, uint64_t addr);
uam_region_info uam_region_info_of(const uam_region *r);
void            uam_space_dump_map(const uam_space *s, FILE *out);
/* A debugger's read of device region r of s at offset off (the device sees a tool's
 * access, uam_device_access), through its device's side-effect-free read (peek), in the
 * region's byte order: the value as the device holds it. UAM_ERR_FAULT: r is no device
 * region in device mode, its device has no peek op, or the access leaves r. */
uam_status      uam_space_region_peek(uam_space *s, const uam_region *r, uint64_t off,
                                      unsigned size, uint64_t *val);
/* The map of every space of m in the order placed (register spaces included), each after
 * a line "space NAME:" when m has more than one. */
void            uam_machine_dump_map(uam_machine *m, FILE *out);

/*
 * Run-time decode changes, for chipset and bus-bridge models (PCI BARs, shadow RAM,
 * SMRAM windows): a disabled region is skipped as if unmapped, and a moved region
 * decodes at its new base. A region that decodes at run time is mapped disabled
 * (uam_map_attrs.disabled) and enabled and moved here: the space never gains a device
 * region after sealing. Enabling a region, or moving an enabled one, where it would
 * overlap another enabled region of its priority is refused as mapping there is
 * (UAM_ERR_INVALID, an error line naming both): the region stays as it was. Translated
 * code is revalidated against the new map. A snapshot holds the place and enable bit of
 * every region changed away from where sealing left it, and a restore puts every region
 * back (to the snapshot's place, or the sealed one) before any device's or hart's restore
 * op runs: a device need not place its regions again from its restored registers, and one
 * that does finds them there already.
 * In a space a remote window reaches (uam_space_map_remote), a change that would leave
 * the window's range on anything but RAM or ROM is refused too (UAM_ERR_INVALID, an error
 * line naming the window).
 */
uam_status uam_space_region_enable(uam_space *s, uam_region *r, bool on);
uam_status uam_space_region_move(uam_space *s, uam_region *r, uint64_t base);

/* ROMD control, for the owning device. Leaving ROM mode discards code translated from
 * the region. After changing the backing store, call uam_space_romd_dirty so translated
 * code from those bytes is discarded (and a snapshot restore undoes the change). */
void       uam_space_romd_set_mode(uam_space *s, uam_region *r, bool rom);
uint8_t   *uam_space_romd_backing(uam_region *r);
void       uam_space_romd_dirty(uam_space *s, uam_region *r, uint64_t off, uint64_t len);
/* Code that writes a RAM or ROM backing store directly (a hook, a board's helper) reports
 * the physical range it wrote, as a guest store would be: translated code from it is
 * discarded and a snapshot restore undoes the change. */
void       uam_space_mark_dirty(uam_space *s, uint64_t addr, uint64_t len);

/* ---- accesses -------------------------------------------------------------------- */

/* Guest-visible accesses, made by a tool: a device serving one sees no master
 * (uam_device_access), also when a device makes the call while serving another access.
 * size is in bytes: 1, 2, 4 or 8; attrs are access.h's. */
uam_status uam_space_read(uam_space *s, uint64_t addr, unsigned size, unsigned attrs,
                          uint64_t *val);
uam_status uam_space_write(uam_space *s, uint64_t addr, unsigned size, unsigned attrs,
                           uint64_t val);
/* Loader access: copy bytes into RAM/ROM/ROMD, ignoring ROM write protection. */
uam_status uam_space_load_bytes(uam_space *s, uint64_t addr, const void *data, size_t len);
/*
 * DMA master access, for devices (NIC descriptor rings and frame buffers, ...): copy
 * guest bytes in memory order, with no byte-order conversion. Reads come from RAM, ROM,
 * or ROMD in ROM mode; writes go to RAM only, and translated code from the written bytes
 * is discarded. Any other target (a device, unmapped) fails with UAM_ERR_FAULT, possibly
 * after part of the transfer. Watchpoints are not triggered (they observe processors).
 * `dev` is the device mastering the transfer (NULL: a tool, a harness putting input in
 * memory): the DMA observers are told it, with its UAM_ACC_BOARD bits.
 */
uam_status uam_space_dma_read(uam_space *s, uam_device *dev, uint64_t addr, void *buf,
                              size_t len);
uam_status uam_space_dma_write(uam_space *s, uam_device *dev, uint64_t addr, const void *buf,
                               size_t len);
/* For an instrument: the bytes uam_space_dma_read would give, or its error, with no DMA observer
 * told: a run with it is the run without it. */
uam_status uam_space_peek_bytes(uam_space *s, uint64_t addr, void *buf, size_t len);
/*
 * A device that writes [addr, addr+len) of s while a hart may be between a load-reserved and
 * its store-conditional says so: every hart that executes in s and holds a reservation there
 * loses it, and its store-conditional fails. A hart's reservation is otherwise dropped where
 * its turn ends, which covers the other harts' stores and what a device does in their turns,
 * but not a transfer that a timer makes in the hart's own. A reservation is kept by its
 * virtual address, so ranges are compared within the page (UAM_PAGE_SIZE), 128 bytes at a
 * time: one at the same place of another page is lost too, which a store-conditional allows.
 * A store mapped in several spaces (uam_space_map_shared) takes a call for each. The DMA
 * calls do not do this themselves; nothing else of the space changes.
 */
void       uam_space_break_reservations(uam_space *s, uint64_t addr, uint64_t len);
/* Fold the writes devices receive (address, size, value, in order) into one number: two
 * runs that program the hardware the same way end with the same digest. Turning it on
 * (again) or off zeroes it. */
void       uam_space_set_digest(uam_space *s, bool on);
uint64_t   uam_space_digest(const uam_space *s);

/* ---- watches and observers ------------------------------------------------------- */

/* Watchpoints on physical ranges, for guest data accesses (not fetches or debug
 * accesses). Returns an id (> 0), or a negative value on failure. */
int        uam_space_add_watch(uam_space *s, uint64_t base, uint64_t size, unsigned kinds,
                               uam_watch_fn fn, void *ctx);
/* A watch that decides per access (UAM_WATCH_CHECK): `kinds` is UAM_WATCH_READ and/or
 * UAM_WATCH_WRITE. Returns its id, or -1. */
int        uam_space_add_check(uam_space *s, uint64_t base, uint64_t size, unsigned kinds,
                               uam_watch_check_fn check, void *ctx);
bool       uam_space_remove_watch(uam_space *s, int id);
/* Observers of the accesses devices serve and of DMA transfers: any number, called in
 * the order added. add returns the id to remove with (>= 0), or -1 when out of memory. */
int        uam_space_add_dev_observer(uam_space *s, uam_dev_access_fn fn, void *ctx);
void       uam_space_remove_dev_observer(uam_space *s, int id);
int        uam_space_add_dma_observer(uam_space *s, uam_dma_access_fn fn, void *ctx);
void       uam_space_remove_dma_observer(uam_space *s, int id);

#endif /* UAM_SPACE_H */

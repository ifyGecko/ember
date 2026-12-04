/*
 * uam/bus.h - The Bus interface: everything the machine knows about memory.
 *
 * The bus owns a map of regions:
 *   RAM    host-backed, read/write
 *   ROM    host-backed, read-only for guest accesses (loader may write)
 *   MMIO   dispatched to a device (device.h)
 *   ROMD   a "ROM device": host-backed and fetchable while in ROM mode, with
 *          every write (and, out of ROM mode, every read) going to its device.
 *          Models memory-mapped flash with a command/register interface.
 *   ALIAS  a window onto (part of) another region, e.g. mirrors of a flash
 *          chip; accesses behave exactly as on the target.
 * Accesses that hit no region go to an optional "unmapped" device (the
 * unknown-MMIO policy, see devices/unknown_mmio.c) or fault.
 *
 * Regions may overlap when their priorities differ: an access goes to the
 * highest-priority region containing it (so catch-all windows sit at a low
 * priority under real devices, and a register can overlay part of a RAM or
 * flash page). Overlap at equal priority is an error. An access that spans
 * several regions is split into bytes.
 *
 * A small direct-mapped page cache (a software TLB) makes the common RAM/ROM
 * case cheap; it caches only pages wholly owned by one region and free of
 * watchpoints. The bus also tracks which RAM/ROM/ROMD pages contain
 * translated code, keeps a generation counter per page, and calls back into
 * the executor when such a page changes (self-modifying code,
 * docs/uam-isa.md 8.6).
 *
 * Byte order: RAM/ROM store guest bytes; the access attributes (LE/BE) decide
 * how bytes become a value. Devices see values in their own declared byte
 * order (device.h); the bus converts.
 *
 * Dependencies: common.h, access.h. The bus does not know about CPUs or the IR.
 */
#ifndef UAM_BUS_H
#define UAM_BUS_H

#include <stdio.h>

#include "uam/access.h"
#include "uam/common.h"

#define UAM_PAGE_SHIFT 12u
#define UAM_PAGE_SIZE  (UINT64_C(1) << UAM_PAGE_SHIFT)
#define UAM_PAGE_MASK  (~(UAM_PAGE_SIZE - 1))
#define UAM_BUS_TLB_SIZE 64u
#define UAM_BUS_SUB_SIZE 64u   /* cache of regions smaller than a page (I/O ports, registers) */

/* Priority for catch-all windows such as devices/unimp.c, below every real device. */
#define UAM_PRIO_BACKGROUND (-1000)
/* Lowest priority for per-register stubs (devices/mmio_stub.c): above catch-all
 * windows, below every real device. Stubs use UAM_PRIO_STUB .. UAM_PRIO_STUB + 511. */
#define UAM_PRIO_STUB       (-900)

struct uam_device;

typedef enum uam_region_kind {
    UAM_REGION_RAM, UAM_REGION_ROM, UAM_REGION_MMIO, UAM_REGION_ROMD, UAM_REGION_ALIAS,
} uam_region_kind;

/* Optional mapping attributes; a zeroed struct (or NULL) gives the defaults. */
typedef struct uam_map_attrs {
    int      prio;    /* overlapping regions: the highest priority wins (default 0) */
    unsigned endian;  /* MMIO/ROMD: override the device's byte order (0 = device's own) */
    bool     disabled;/* start disabled (uam_bus_region_enable) */
} uam_map_attrs;

typedef struct uam_region {
    const char        *name;
    uint64_t           base, size;
    uam_region_kind    kind;
    int                prio;
    unsigned           endian;       /* MMIO/ROMD: byte-order override, 0 = device's */
    uint8_t           *host;         /* RAM/ROM/ROMD backing store */
    struct uam_device *dev;          /* MMIO/ROMD target */
    uint32_t          *page_gen;     /* RAM/ROM/ROMD: per-page generation */
    uint8_t           *code_page;    /* RAM/ROM/ROMD: 1 if the page holds translated code */
    uint64_t          *code_lines;   /* RAM/ROM/ROMD: per page, bit n = 64-byte line n does */
    uint64_t           n_code_pages; /* number of code_page entries set */
    uint64_t          *dirty;        /* RAM/ROM/ROMD: bitmap of pages written since the last
                                      * uam_bus_dirty_reset (snapshots) */
    uint64_t          *written;      /* RAM: bitmap of pages written since the machine was
                                      * built (uam_bus_written_*; NULL until asked for) */
    uint64_t          *lazy;         /* RAM: pages whose first access fills them (uam_bus_lazy_arm;
                                      * NULL when none is armed) */
    bool               rom_mode;     /* ROMD: reads and fetches use the backing store */
    struct uam_region *target;       /* ALIAS: the aliased region (never an alias) */
    uint64_t           target_off;   /* ALIAS: offset of `base` within the target */
    bool               disabled;     /* not decoded (uam_bus_region_enable) */
} uam_region;

/* Called when a page that holds translated code changes, when the map changes (a region
 * added, enabled, disabled or moved: page_base is its first page) and when a watch is
 * added (page_base: the watch's first page): what translated code assumed may no longer
 * hold, and the block running now must end at its next instruction boundary. */
typedef void (*uam_code_write_fn)(void *ctx, uint64_t page_base);

/* One subscriber of the code-write notification (uam_bus_add_code_write_hook). */
typedef struct uam_code_write_hook {
    uam_code_write_fn fn;
    void             *ctx;
} uam_code_write_hook;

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
       /* UAM_WATCH_CHECK (uam_bus_add_check): the watch's check function is asked before
        * each matching access and decides: true refuses it, as a UAM_WATCH_FAULT watch
        * would; false lets it through. The same accesses are exempt. */
       UAM_WATCH_CHECK = 1u << 3 };

/* The decision of a UAM_WATCH_CHECK watch: true to refuse the access (it then faults like
 * an unmapped page). `val`: the value a write would store (0 for a read). It must not add
 * or remove watches. */
typedef bool (*uam_watch_check_fn)(void *ctx, uint64_t addr, unsigned size, bool is_write,
                                   uint64_t val);

typedef struct uam_watch {
    int          id;
    uint64_t     base, size;
    unsigned     kinds;     /* UAM_WATCH_READ | UAM_WATCH_WRITE [| UAM_WATCH_FAULT] */
    uam_watch_fn fn;
    void        *ctx;
    uam_watch_check_fn check;   /* UAM_WATCH_CHECK: asked instead of fn */
} uam_watch;

/*
 * Device access observer, for tracing: called after every guest access a device
 * serves - an MMIO region, a ROMD region in device mode, or the unmapped device
 * (r == NULL) - with the access's absolute address, size, direction, the value read or
 * written (as the CPU sees it) and the device's status. Not for side-effect-free
 * accesses (fetches, debugger and loader peeks) or DMA. uam_origin_get says which
 * instruction made the access.
 */
typedef void (*uam_dev_access_fn)(void *ctx, const uam_region *r, uint64_t addr, unsigned size,
                                  bool is_write, uint64_t val, uam_status st);

/*
 * DMA observer, for tracing: called once per uam_bus_dma_read/write with the transfer's
 * start address, length and direction, the region it starts in (NULL if none) and its
 * status. uam_origin_get says which instruction was running when the device moved the
 * data (none when a timer or host input drove it).
 */
typedef void (*uam_dma_access_fn)(void *ctx, const struct uam_region *r, uint64_t addr, size_t len,
                                  bool is_write, uam_status st);

typedef struct uam_bus {
    uam_region       **regions;            /* sorted by priority, highest first */
    uint32_t           n_regions, cap_regions;
    struct uam_device *unmapped;           /* fallback for unmapped data accesses */
    struct {
        uint64_t    page;
        uam_region *r;        /* resolved region (never an alias); NULL = empty */
        uint64_t    origin;   /* offset in r = addr - origin */
    } tlb[UAM_BUS_TLB_SIZE];
    struct {
        uint64_t    lo, hi;   /* [lo, hi] resolves to r; r = NULL: empty */
        uam_region *r;
        uint64_t    origin;
    } sub[UAM_BUS_SUB_SIZE];
    uam_code_write_hook *code_hooks;       /* in subscription order */
    uint32_t           n_code_hooks, cap_code_hooks;
    uam_watch         *watches;
    uint32_t           n_watches, cap_watches;
    int                next_watch_id;
    uint32_t           direct_gen;         /* bumped when uam_bus_page_host answers may change */
    uint32_t           write_gen;          /* bumped when only its answers for writes may have
                                            * been withdrawn (uam_bus_dirty_reset): what it
                                            * said for reads still holds */
    uint32_t           code_gen;           /* bumped when the generation of a page holding code,
                                            * or the map, may have changed: while it holds,
                                            * translations need not recheck their pages */
    uint32_t           gen_seq;            /* source of page generations (unique bus-wide) */
    bool               track_dirty;        /* uam_bus_page_host withholds clean pages from writers */
    bool               digest_on;          /* fold every device write into dev_digest */
    uint64_t           dev_digest;         /* (uam_bus_set_digest) */
    uint8_t            lazy_pat[4];        /* uam_bus_lazy_arm: the fill, tiled from a page's start */
    void             (*lazy_obs)(void *ctx, const struct uam_region *r, uint64_t off, bool write);
    void              *lazy_ctx;
    uam_subs           dev_obs;            /* uam_bus_add_dev_observer: uam_dev_access_fn */
    uam_subs           dma_obs;            /* uam_bus_add_dma_observer: uam_dma_access_fn */
} uam_bus;

void       uam_bus_init(uam_bus *bus);
void       uam_bus_fini(uam_bus *bus);

uam_status uam_bus_map_ram(uam_bus *bus, const char *name, uint64_t base, uint64_t size);
uam_status uam_bus_map_ram_ex(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                              const uam_map_attrs *attrs, uam_region **out);
uam_status uam_bus_map_rom(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                           const void *data, size_t len);
uam_status uam_bus_map_mmio(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                            struct uam_device *dev);
uam_status uam_bus_map_mmio_ex(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                               struct uam_device *dev, const uam_map_attrs *attrs);
/* ROM device. Starts in ROM mode with `data` (may be NULL) as its contents.
 * *out (optional) receives the region handle, for the device. */
uam_status uam_bus_map_romd(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                            struct uam_device *dev, const void *data, size_t len,
                            const uam_map_attrs *attrs, uam_region **out);
/* Map [base, base+size) onto target's [offset, offset+size). */
uam_status uam_bus_map_alias(uam_bus *bus, const char *name, uint64_t base, uint64_t size,
                             const uam_region *target, uint64_t offset,
                             const uam_map_attrs *attrs);
void       uam_bus_set_unmapped(uam_bus *bus, struct uam_device *dev);
/* Subscribe to code-write notifications (see uam_code_write_fn); subscribers are called
 * in the order they subscribed. Every executor subscribes for its translation cache
 * (uam_exec_init) and unsubscribes when it is finished (uam_exec_fini). Subscribing a
 * pair (fn, ctx) twice changes nothing; removing one that is not there returns false. */
uam_status uam_bus_add_code_write_hook(uam_bus *bus, uam_code_write_fn fn, void *ctx);
bool       uam_bus_remove_code_write_hook(uam_bus *bus, uam_code_write_fn fn, void *ctx);
/* Observers of the accesses devices serve (uam_dev_access_fn) and of DMA transfers
 * (uam_dma_access_fn): any number, called in the order added (subscriber lists, common.h).
 * add returns the id to remove with (>= 0), or -1 when out of memory. */
int        uam_bus_add_dev_observer(uam_bus *bus, uam_dev_access_fn fn, void *ctx);
void       uam_bus_remove_dev_observer(uam_bus *bus, int id);
int        uam_bus_add_dma_observer(uam_bus *bus, uam_dma_access_fn fn, void *ctx);
void       uam_bus_remove_dma_observer(uam_bus *bus, int id);

/* Region handle by name (the name given when mapping), or NULL. */
uam_region *uam_bus_region(uam_bus *bus, const char *name);

/*
 * Run-time decode changes, for chipset and bus-bridge models (PCI BARs, shadow
 * RAM, SMRAM windows): a disabled region is skipped as if unmapped, and a moved
 * region decodes at its new base. Overlap at equal priority is only checked
 * when mapping; where enabled regions overlap at one priority, the one mapped
 * first wins. Translated code is revalidated against the new map (page
 * generations are unique across regions), and direct host-page answers are
 * withdrawn.
 */
void       uam_bus_region_enable(uam_bus *bus, uam_region *r, bool on);
void       uam_bus_region_move(uam_bus *bus, uam_region *r, uint64_t base);

/* ROMD control, for the owning device. Leaving ROM mode discards code
 * translated from the region. After changing the backing store, call
 * uam_bus_romd_dirty so translated code from those bytes is discarded. */
void       uam_bus_romd_set_mode(uam_bus *bus, uam_region *r, bool rom);
uint8_t   *uam_bus_romd_backing(uam_region *r);
void       uam_bus_romd_dirty(uam_bus *bus, uam_region *r, uint64_t off, uint64_t len);

/* Guest-visible accesses. size is in bytes: 1, 2, 4 or 8. */
uam_status uam_bus_read(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs, uint64_t *val);
uam_status uam_bus_write(uam_bus *bus, uint64_t addr, unsigned size, unsigned attrs, uint64_t val);

/* Loader access: copy bytes into RAM/ROM/ROMD, ignoring ROM write protection. */
uam_status uam_bus_load_bytes(uam_bus *bus, uint64_t addr, const void *data, size_t len);

/*
 * DMA master access, for devices (NIC descriptor rings and frame buffers, ...):
 * copy guest bytes in memory order, with no byte-order conversion. Reads come
 * from RAM, ROM, or ROMD in ROM mode; writes go to RAM only, and translated
 * code from the written bytes is discarded. Any other target (MMIO, unmapped)
 * fails with UAM_ERR_FAULT, possibly after part of the transfer. Watchpoints
 * are not triggered (they observe the CPU's accesses).
 */
uam_status uam_bus_dma_read(uam_bus *bus, uint64_t addr, void *buf, size_t len);
uam_status uam_bus_dma_write(uam_bus *bus, uint64_t addr, const void *buf, size_t len);

/* Watchpoints on physical ranges, for guest data accesses (not fetches or
 * debug accesses). Returns an id (> 0), or a negative value on failure. */
int        uam_bus_add_watch(uam_bus *bus, uint64_t base, uint64_t size, unsigned kinds,
                             uam_watch_fn fn, void *ctx);
/* A watch that decides per access (UAM_WATCH_CHECK): `kinds` is UAM_WATCH_READ and/or
 * UAM_WATCH_WRITE. One such watch over a large range costs each access to its pages one
 * call, where a guard per object would cost a scan of them all. Returns its id, or -1. */
int        uam_bus_add_check(uam_bus *bus, uint64_t base, uint64_t size, unsigned kinds,
                             uam_watch_check_fn check, void *ctx);
bool       uam_bus_remove_watch(uam_bus *bus, int id);

/*
 * Direct host access for an executor's memory fast path: the host address of the
 * start of the page containing `paddr`, or NULL when accesses to that page must go
 * through uam_bus_read/uam_bus_write (devices, unmapped or watched addresses, pages
 * shared between regions, ROMD in device mode, ROM/ROMD for writes, and - for writes -
 * pages holding translated code, so self-modifying code is still detected).
 * Answers stay valid until bus->direct_gen changes.
 */
uint8_t   *uam_bus_page_host(uam_bus *bus, uint64_t paddr, bool write);

/*
 * As uam_bus_page_host(paddr, true), but a RAM page holding translated code is answered
 * too: *lines then points at its code-line mask (bit n set: the 64-byte line n holds
 * code), else *lines is NULL. A write to a line whose bit is set must go through
 * uam_bus_write (it invalidates that code); a write that touches no such line may use
 * the host page directly. The mask is the bus's own and is read at the time of each
 * write: lines added later are seen. The pointer stays valid until bus->direct_gen
 * changes.
 */
uint8_t   *uam_bus_page_host_code(uam_bus *bus, uint64_t paddr, const uint64_t **lines);

/*
 * Dirty-page tracking, for snapshots (snapshot.h). Every write to a RAM, ROM
 * or ROMD backing store through the bus - guest stores, loader, DMA, and ROMD
 * updates reported with uam_bus_romd_dirty - marks its pages dirty. Once
 * tracking is on, uam_bus_page_host refuses write access to clean pages, so
 * an executor's first store to a page takes the uam_bus_write path, which
 * marks it; later stores to it run on the fast path again.
 *
 * Code that writes a backing store directly (through region->host or
 * uam_bus_romd_backing) must report it with uam_bus_mark_dirty or
 * uam_bus_romd_dirty, or a snapshot restore will not undo the change.
 */
/* Mark every page clean and turn tracking on. Executors must drop cached
 * write access (the bus bumps write_gen). */
void       uam_bus_dirty_reset(uam_bus *bus);
/* Turn tracking off, for when nothing needs it any more (the machine forgot its
 * snapshot baseline, snapshot.h, and no written tracking is on): writers regain
 * the direct path to clean pages as they refill. Every page is marked dirty, as
 * writes are no longer followed; the next uam_bus_dirty_reset starts afresh. */
void       uam_bus_dirty_stop(uam_bus *bus);
static inline bool uam_region_page_dirty(const uam_region *r, uint64_t page_index)
{
    return (r->dirty[page_index >> 6] >> (page_index & 63)) & 1;
}
/* Report a direct write to the backing store at physical [addr, addr+len). */
void       uam_bus_mark_dirty(uam_bus *bus, uint64_t addr, uint64_t len);

/*
 * Which RAM pages have ever been written, and pages that fill themselves on first access
 * (the fuzz harness's uninitialised-read check, uam/uninit.h).
 *
 * uam_bus_written_track allocates every RAM region's `written` bitmap and turns dirty
 * tracking on without clearing it, so that every write from now on (and every one before,
 * which the dirty bits already hold: they are only cleared by a snapshot) is seen even on
 * an executor's fast path. uam_bus_written_merge ORs the dirty pages into `written`, and
 * every page holding a non-zero byte (written by someone, even round the dirty tracking):
 * call it before the first snapshot is taken. uam_bus_written_mark adds a physical range
 * (memory the firmware is to find untouched on purpose is marked this way, to leave it
 * alone). All three report UAM_ERR_NOMEM only.
 *
 * uam_bus_lazy_arm makes every RAM page not in `written` fill itself with `pat` (four
 * bytes, tiled from the page's start) when it is first read, fetched, written, or read
 * by DMA: the access sees the fill, and the observer, if any, is told first where the access
 * starts (an offset in the region, within the page) and whether it writes. The fill goes through the same bookkeeping as a
 * write, so a restore of a snapshot takes it back. Executors lose their direct access to
 * those pages until they are filled. uam_bus_lazy_disarm withdraws the rest. A direct
 * write to a page that is still waiting (a device that reports it with
 * uam_bus_mark_dirty) counts as the page's own fill and cancels the wait.
 */
typedef void (*uam_lazy_fn)(void *ctx, const uam_region *r, uint64_t off, bool write);
uam_status uam_bus_written_track(uam_bus *bus);
void       uam_bus_written_merge(uam_bus *bus);
void       uam_bus_written_mark(uam_bus *bus, uint64_t addr, uint64_t len);
uam_status uam_bus_lazy_arm(uam_bus *bus, const uint8_t pat[4], uam_lazy_fn obs, void *ctx);
void       uam_bus_lazy_disarm(uam_bus *bus);
/* Fold the writes devices receive (address, size, value, in order) into bus->dev_digest:
 * two runs that program the hardware the same way end with the same number. Restarting
 * it (`on` again) zeroes the number. */
static inline void uam_bus_set_digest(uam_bus *bus, bool on)
{
    bus->digest_on = on;
    bus->dev_digest = 0;
}
/* Copy `len` bytes into r's backing store at `off` (RAM, ROM or ROMD; ROM
 * protection does not apply), dropping code translated from those pages when
 * a written 64-byte line holds code (as a guest store would). */
void       uam_bus_region_store(uam_bus *bus, uam_region *r, uint64_t off, const void *src,
                                uint64_t len);

/* Code-page tracking for the translation cache. */
void       uam_bus_mark_code(uam_bus *bus, uint64_t addr);
/*
 * Mark the bytes [addr, addr+len) as translated code. Code is tracked in
 * 64-byte lines: a write to a code page invalidates its translations (bumps
 * its generation and calls the code-write hook) only when it touches a line
 * holding code, so data that shares a page with code (firmware sections are
 * often not page-aligned) does not throw the code away. uam_bus_mark_code
 * marks the whole page.
 */
void       uam_bus_mark_code_range(uam_bus *bus, uint64_t addr, uint64_t len);
uint32_t   uam_bus_page_gen(uam_bus *bus, uint64_t addr);

/* The region an access to addr goes to (an alias is returned as itself). */
const uam_region *uam_bus_find(const uam_bus *bus, uint64_t addr);
void       uam_bus_dump_map(const uam_bus *bus, FILE *out);

#endif /* UAM_BUS_H */

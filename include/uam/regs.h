/*
 * uam/regs.h - Register tables: a device's registers declared as data.
 *
 * A table is constant data: a list of registers, each with an offset, a width, where its
 * value is stored, how a write changes it, what a read does, a reset value, optional
 * callbacks and field names. A device that wants one embeds `uam_reg_device` as its first
 * member, points its ops at the library's functions and creates itself with
 * uam_reg_device_new, which checks the table and builds an index of it. From then on the
 * library serves the device's accesses, reset, save, restore, peek, describe and names.
 * The values stay fields of the device's own struct, named by offsetof, so the device's
 * own code (a timer callback, a port handler, a register's callback) reads and writes
 * them as plain fields:
 *
 *     typedef struct my_uart { uam_reg_device rd; uint8_t ier, lcr, lsr; ... } my_uart;
 *     static const uam_reg my_regs[] = {
 *         { .name = "RBR", .off = 0, .width = 1, .flags = UAM_REG_RD, .read = rbr_read },
 *         { .name = "THR", .off = 0, .width = 1, .flags = UAM_REG_WR, .write = thr_write },
 *         { .name = "DLL", .off = 0, .width = 1, UAM_REG_AT(my_uart, dll), .wmask = 0xFF,
 *           .flags = UAM_REG_COND, UAM_REG_COND_AT(my_uart, lcr, 0x80, 0x80) },
 *         { .name = "IER", .off = 1, .width = 1, UAM_REG_AT(my_uart, ier), .wmask = 0x0F },
 *         { .name = "LSR", .off = 5, .width = 1, UAM_REG_AT(my_uart, lsr),
 *           .fields = lsr_fields, .nfields = 3 },
 *     };
 *     static const uam_reg_table my_table = { .name = "my-uart", .regs = my_regs, .nregs = 5 };
 *     static const uam_device_ops my_ops = {
 *         .brick = { .kind = UAM_KIND_DEVICE, .type = "my-uart", .reset = uam_regs_reset,
 *                    .save = uam_regs_save, .restore = uam_regs_restore,
 *                    .describe = uam_regs_describe },
 *         .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek,
 *         .regs = uam_regs_view,
 *     };
 *     my_uart *u = uam_reg_device_new(m, name, sizeof(*u), &my_ops, &my_table);
 *
 * An access: the entry at the offset is found (entries sharing an
 * offset form a chain in table order: the first whose direction, UAM_REG_RD or
 * UAM_REG_WR, fits and whose condition holds serves it); its instance comes from the
 * address (an array) or a selector in the device (a bank); a window's data register
 * serves the register its index selects in another table. A read gives the read
 * callback's value, else the stored value (an integer shifted by slsb and cut to the
 * width; a line's level), else `reset`, then clears its `rc` bits. A write acts on an
 * alias's target, then stores (new = (old & ~(wmask & m)) | (val & wmask & m), then the
 * written ones of w1c clear and those of w1s set), calls the write callback, clears the
 * `sc` bits. The table's `after` runs once after every read and write op that succeeded.
 * Sizes: by default an access is split by register and serves the bytes it covers (the
 * lanes, numbered in the device's byte order, `endian` of its ops); with UAM_REGS_WHOLE
 * the register an access's offset falls in serves the whole access; with a slot shift
 * (uam_reg_device_set_slots) registers lie 2^shift bytes apart, each in the least
 * significant byte lane of its slot, and offsets in the table are slot numbers. An
 * offset no entry covers follows the table's `unlisted` rule. A peek is a read that
 * calls a read callback only if the entry is UAM_REG_PURE or gives `peek`, clears
 * nothing and runs no `after`; a register whose read has side effects and that gives no
 * `peek` refuses a peek with UAM_ERR_FAULT.
 *
 * Save and restore: by default every register with storage, in table order, each
 * instance at its storage width (a line as a signal); an explicit layout (`save`) lists
 * the record's items in order, hidden fields included; or the device's brick type names
 * its own save and restore and the table serves the rest. A layout is compiled at
 * creation into runs of fixed-width fields, each written and read in one piece.
 *
 * Views: storage counts from `base`, the device itself unless set. A stateless view of
 * another brick's state sets `base` to that brick and saves nothing (UAM_BRICK_STATELESS,
 * no save, restore or reset in its brick type: the owner covers the storage); a view
 * placed in no machine is readied with uam_reg_device_init.
 *
 * Tools: the `regs` op (device.h) gives tools a view of the table (uam_regs_view for a
 * table device; a hand-written device may give a names-only table, UAM_REGS_DESCRIBE).
 * Through it `--trace mmio` names the register an access reached, the monitor's `dev`
 * lists every register with its value and fields, `bricks` marks the device ` regs`, and
 * a debugger's refused read names the register. The core never calls the op on an access.
 *
 * A device that uses none of this links none of it: the table engine (src/core/regs.c)
 * is reached only through the functions a table device names.
 *
 * Dependencies: device.h, machine.h, state.h.
 */
#ifndef UAM_REGS_H
#define UAM_REGS_H

#include <stddef.h>

#include "uam/device.h"
#include "uam/machine.h"
#include "uam/state.h"

typedef struct uam_reg        uam_reg;
typedef struct uam_reg_table  uam_reg_table;
typedef struct uam_reg_device uam_reg_device;
typedef struct uam_reg_view   uam_reg_view;   /* also declared in device.h; defined below */

/* Callbacks. `r` is the entry, `i` the instance (0 for a single register, the array or
 * bank index otherwise). A callback returns a status; anything but UAM_OK ends the
 * access with it, as a device's own op does. Inside one, uam_regs_access_size gives the
 * size of the access being served. */
typedef uam_status (*uam_reg_read_fn)(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                      uint64_t *val);
/* Called after the write has been applied to the storage (if the register has storage):
 * `old` is the stored value before (a register with no storage: its reset value; a line:
 * its level), `val` the value as written, `mask` the bits the access wrote (all ones of
 * the width for a full-width write; the written lanes for a narrow one), all three in
 * the register's value as the device sees it. */
typedef uam_status (*uam_reg_write_fn)(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                       uint64_t old, uint64_t val, uint64_t mask);

typedef struct uam_field {
    const char *name;       /* "DLAB" */
    uint8_t     lsb, bits;  /* bit position in the register's value as the device sees it */
} uam_field;

/* Where a register's value lives. */
enum uam_reg_store {
    UAM_REG_NONE,   /* no storage: a constant (its reset value), or callbacks alone */
    UAM_REG_INT,    /* an unsigned integer of swidth bytes at `at`, host order */
    UAM_REG_LINE,   /* a uam_signal at `at`: a read gives its level, a write drives it
                     * to (val != 0) */
};

/* A condition on device state: (the integer of `width` bytes at `at`) & mask == val. */
typedef struct uam_reg_cond { size_t at; uint8_t width; uint64_t mask, val; } uam_reg_cond;

/* Entry flags. */
#define UAM_REG_RD        (1u << 0)  /* the entry serves reads; with neither RD nor WR, */
#define UAM_REG_WR        (1u << 1)  /* both. One offset, two registers by direction. */
#define UAM_REG_PURE      (1u << 2)  /* its read callback changes nothing: peek calls it */
#define UAM_REG_KEEP      (1u << 3)  /* reset leaves it */
#define UAM_REG_ALIAS_SET (1u << 4)  /* a write ORs the written bits into register `alias` */
#define UAM_REG_ALIAS_CLR (1u << 5)  /* ... clears them */
#define UAM_REG_ALIAS_INV (1u << 6)  /* ... inverts them */
#define UAM_REG_COND      (1u << 7)  /* the entry applies only when `cond` holds (overlay) */
#define UAM_REG_BANK      (1u << 8)  /* the instance comes from the integer `bank`, not the
                                      * address (a selected queue, channel or bank) */
#define UAM_REG_WINDOW    (1u << 9)  /* the data register of an index/data window */
#define UAM_REG_NOSAVE    (1u << 10) /* left out of the default save layout */

struct uam_reg {
    const char *name;           /* "LSR"; an array prints "PRIO[5]", "RTE.hi" prints
                                 * "RTE[3].hi" (the index goes before the first '.') */
    uint32_t    off;            /* the first instance's offset in the region (in slots
                                 * when the device sets a slot shift, 17.6); in a
                                 * window's table, the index value that selects it */
    uint8_t     width;          /* bytes the guest sees: 1, 2, 4, 8 */
    uint8_t     store;          /* enum uam_reg_store */
    uint8_t     swidth;         /* bytes of the stored integer; 0: width */
    uint8_t     slsb;           /* bit of the stored integer the register starts at (a
                                 * 64-bit value seen as two 32-bit registers) */
    uint16_t    flags;
    uint16_t    count;          /* instances; 0 or 1: one (65535 is reserved) */
    uint32_t    stride;         /* between instances in the region (bytes, or slots
                                 * with a slot shift; index values in a window's
                                 * table); 0 for a bank */
    uint32_t    sstride;        /* bytes between instances' storage; 0: swidth (a line:
                                 * sizeof(uam_signal)) */
    size_t      at;             /* offsetof the storage, from the instance's base (17.9) */
    uint64_t    reset;          /* value at reset; what a register with no storage reads */
    uint64_t    wmask;          /* bits a write stores */
    uint64_t    w1c, w1s;       /* bits a written 1 clears, sets */
    uint64_t    rc;             /* bits a read clears (a peek does not) */
    uint64_t    sc;             /* bits cleared after the write callback (self-clearing) */
    uam_reg_cond cond;          /* UAM_REG_COND */
    uam_reg_cond bank;          /* UAM_REG_BANK: at/width name the selector, mask bounds it */
    const uam_reg_table *window;/* UAM_REG_WINDOW: the table the index selects in */
    uam_reg_cond index;         /* UAM_REG_WINDOW: the index (mask applied; val unused) */
    uint16_t    alias;          /* UAM_REG_ALIAS_*: index of the register acted on, in
                                 * the same table */
    uam_reg_read_fn  read;      /* optional: the value of a read */
    uam_reg_read_fn  peek;      /* optional: a side-effect-free read, where `read` has one */
    uam_reg_write_fn write;     /* optional: the action of a write */
    const uam_field *fields;    /* optional, for tools */
    uint8_t     nfields;
};

/* Helpers for entries. Each sets only the members it names, so that it combines with
 * any `.flags` (the tree builds with -Wextra, whose -Woverride-init refuses a member
 * initialised twice): an entry with a condition writes UAM_REG_COND in its `.flags`
 * itself. UAM_REG_AT takes a scalar member; on an array member it would give the
 * array's size as the storage width (refused at compile time, the value does not fit):
 * an array of registers stored in an array names it with UAM_REG_ARRAY_AT. */
#define UAM_REG_AT(type, member) \
    .store = UAM_REG_INT, .at = offsetof(type, member), .swidth = sizeof(((type *)0)->member)
#define UAM_REG_ARRAY_AT(type, member) \
    .store = UAM_REG_INT, .at = offsetof(type, member), \
    .swidth = sizeof(((type *)0)->member[0])
#define UAM_REG_LINE_AT(type, member) .store = UAM_REG_LINE, .at = offsetof(type, member)
#define UAM_REG_COND_AT(type, member, m, v) \
    .cond = { offsetof(type, member), sizeof(((type *)0)->member), (m), (v) }
#define UAM_REG_BANK_AT(type, member, m) \
    .bank = { offsetof(type, member), sizeof(((type *)0)->member), (m), 0 }
#define UAM_REG_INDEX_AT(type, member, m) \
    .index = { offsetof(type, member), sizeof(((type *)0)->member), (m), 0 }

/* A save layout item (17.8). */
enum uam_save_kind {
    UAM_SAVE_REG,       /* register `reg`: every instance, at its storage width */
    UAM_SAVE_U8, UAM_SAVE_U16, UAM_SAVE_U32, UAM_SAVE_U64, UAM_SAVE_BOOL,
    UAM_SAVE_BYTES,     /* put_bytes of `len` bytes at `at` (with its length prefix) */
    UAM_SAVE_SIGNAL, UAM_SAVE_TIMER,
    UAM_SAVE_EXPECT,    /* a u32 written from the integer of `len` bytes (0: 4) at `at`,
                         * checked on restore (uam_state_expect_u32): a configuration count */
    UAM_SAVE_GROUP,     /* `items` repeated `count` times, `stride` bytes apart */
    UAM_SAVE_CALL,      /* the device's own functions, for a variable part (a FIFO) */
};

/* An item's count taken from the device: the uint32_t at `count_at`. */
#define UAM_SAVE_COUNT_AT 0xFFFFu

typedef struct uam_save_item {
    uint8_t   kind;
    uint16_t  reg;                    /* UAM_SAVE_REG */
    size_t    at;                     /* from the base (in a group: from the repeat's) */
    uint32_t  len;                    /* UAM_SAVE_BYTES; UAM_SAVE_EXPECT: the width */
    uint16_t  count; uint32_t stride; /* repeats (0 or 1: once; stride 0: the field's own
                                       * width; a group's must be set); UAM_SAVE_COUNT_AT:
                                       * count_at gives them. Every kind repeats but REG
                                       * (in a group: the repeat's instance), CALL, EXPECT */
    size_t    count_at;               /*   from a u32 in the device (ipi n, plic sources) */
    const struct uam_save_item *items; uint16_t nitems;    /* UAM_SAVE_GROUP */
    void (*save)(uam_reg_device *rd, uam_state_writer *w); /* UAM_SAVE_CALL */
    void (*restore)(uam_reg_device *rd, uam_state_reader *r);
} uam_save_item;

#define UAM_SAVE_AT(k, type, member) .kind = (k), .at = offsetof(type, member)

/* Table flags. */
#define UAM_REGS_WHOLE      (1u << 0)  /* an access of any size is served by the register
                                        * its offset falls in, whole: a read gives the
                                        * register's value, a write its low bytes (17.6) */
#define UAM_REGS_DESCRIBE   (1u << 1)  /* names only: the device serves its own accesses,
                                        * reset and records (no plan: uam_regs_save and
                                        * uam_regs_restore are not its ops) */

/* What an offset no entry covers does. */
enum uam_regs_unlisted { UAM_REGS_RAZ_WI, UAM_REGS_FAULT, UAM_REGS_OTHER };

struct uam_reg_table {
    const char      *name;            /* for messages and tools: "16550" */
    const uam_reg   *regs;
    uint16_t         nregs;
    uint16_t         flags;
    uint8_t          unlisted;        /* enum uam_regs_unlisted; default RAZ_WI */
    uam_reg_read_fn  other_read;      /* UAM_REGS_OTHER: called with r == NULL, i = offset */
    uam_reg_write_fn other_write;
    void (*after)(uam_reg_device *rd, bool write);  /* optional: after every read and
                                                     * write op that succeeded (not peek) */
    const uam_save_item *save;        /* NULL: the default layout (17.8) */
    uint16_t         nsave;
    void (*restored)(uam_reg_device *rd);           /* optional: after a generated restore
                                                     * that succeeded */
    void (*reset)(uam_reg_device *rd, uam_reset_kind kind); /* optional: after the
                                                     * table's reset values are applied */
};

/* What tools see of a table. */
struct uam_reg_view {
    const uam_reg_table *table;
    const void          *base;        /* for conditions and window indexes */
    unsigned             slot_shift;
};

struct uam_reg_device {
    uam_device           dev;          /* first: a table device is a device */
    const uam_reg_table *table;
    void                *base;         /* storage offsets count from here (17.9) */
    uint8_t              slot_shift;   /* registers 2^slot_shift bytes apart (17.6) */
    const void          *index;        /* the library's, built at creation */
};

/* Creating. size is the device struct's, which begins with uam_reg_device. The table is
 * checked (17.7); a refusal logs why and returns NULL, and nothing is placed. A macro,
 * as uam_device_new is: it passes the layout the caller was compiled with. */
void *uam_reg_device_new_abi(uam_machine *m, const char *name, size_t size,
                             const uam_device_ops *ops, const uam_reg_table *t,
                             const uam_abi_layout *abi);
#define uam_reg_device_new(m, name, size, ops, t) \
    uam_reg_device_new_abi((m), (name), (size), (ops), (t), UAM_ABI_LAYOUT)
/* A register view placed in no machine (uam_device_init's case, 17.9); base NULL: rd
 * itself. Its index is allocated, and uam_reg_device_fini frees it (the owner's destroy op
 * calls it). UAM_ERR_INVALID when the table is refused (logged), UAM_ERR_NOMEM. */
uam_status uam_reg_device_init(uam_reg_device *rd, const uam_device_ops *ops,
                               const char *name, const uam_reg_table *t, void *base);
/* Frees what uam_reg_device_init allocated; nothing for a device from uam_reg_device_new;
 * safe twice. */
void uam_reg_device_fini(uam_reg_device *rd);
/* Before sealing (a placed device's world sealed: logged, nothing changes); a view
 * placed in no machine may change them at any time. A slot shift is at most 6. */
void uam_reg_device_set_base(uam_reg_device *rd, void *base);
void uam_reg_device_set_slots(uam_reg_device *rd, unsigned shift);

/* The ops: what a table device puts in its uam_device_ops and brick type. A stateless
 * view leaves reset, save and restore out (its owner covers the storage). */
uam_status uam_regs_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val);
uam_status uam_regs_write(uam_device *d, uint64_t off, unsigned size, uint64_t val);
uam_status uam_regs_write_masked(uam_device *d, uint64_t off, unsigned size, uint64_t val,
                                 uint64_t mask);
uam_status uam_regs_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val);
void uam_regs_reset(uam_brick *b, uam_reset_kind kind);
void uam_regs_save(uam_brick *b, uam_state_writer *w);
void uam_regs_restore(uam_brick *b, uam_state_reader *r);
void uam_regs_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);
bool uam_regs_view(const uam_device *d, uam_reg_view *v);          /* the `regs` op, 17.10 */

/* For the device's own code, and for a device that keeps its own op and asks the
 * table for what it does not handle itself (17.13). mask: 0xFF per byte to write, as
 * write_masked takes it; 0: every byte of size. A read ignores it. */
uam_status uam_regs_access(uam_reg_device *rd, uint64_t off, unsigned size, bool write,
                           uint64_t *val, uint64_t mask);
/* Inside a callback (other_read and other_write included): the size in bytes of the
 * access being served. */
unsigned   uam_regs_access_size(const uam_reg_device *rd);

/* ---- for tools: they read a view and never write (src/core/regs_names.c) ---- */

/* The name of the register an access at off reached ("LSR", "PRIO[5]", "IOWIN:RTE[3].hi"),
 * resolved with the device's conditions and window indexes as they stand now; NULL (buf
 * untouched) for a device without the `regs` op or an offset no register covers. */
const char *uam_device_reg_name(const uam_device *d, uint64_t off, bool write,
                                char *buf, size_t n);
/* Every register, for listings: each instance of each entry in table order, `off` its
 * byte offset in the region; a window's inner registers follow the window entry, with
 * the window's offset. */
void uam_device_reg_each(const uam_device *d,
                         void (*fn)(void *ctx, const uam_reg *r, unsigned i, uint64_t off),
                         void *ctx);
/* The register listing of `dev` and of uam_regs_describe, one call of `line` per line:
 * "+0xOFF NAME = 0xVALUE  FIELD=0xV ...", the value read without side effects; instead
 * of it " (read has side effects)", " (write-only)" or " (not shown)"; " (inactive)"
 * after the value of an overlay whose condition does not hold now. Nothing for a device
 * without the `regs` op. */
void uam_device_reg_lines(const uam_device *d, void (*line)(void *ctx, const char *text),
                          void *ctx);

#endif /* UAM_REGS_H */

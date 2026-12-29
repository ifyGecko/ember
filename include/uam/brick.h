/*
 * uam/brick.h - The common base of every brick, and the machine's namespace.
 *
 * A machine is built from bricks of a short, closed list of kinds: harts (processors),
 * address spaces, clocks, devices, and the others below. Every brick begins with a
 * `uam_brick`, and every brick type begins with a `uam_brick_type`: what kind it is, the
 * name of its type, and the operations every brick owes the machine (reset, save,
 * restore, a description for a person, destroy). A device's type is the first member of
 * its `uam_device_ops` (device.h):
 *
 *     static const uam_device_ops my_uart_ops = {
 *         .brick = { .kind = UAM_KIND_DEVICE, .type = "my-uart", .reset = my_uart_reset,
 *                    .save = my_uart_save, .restore = my_uart_restore,
 *                    .destroy = my_uart_destroy },
 *         .read = my_uart_read, .write = my_uart_write,
 *     };
 *
 * Names. Every brick of a machine has a name, unique in that machine whatever its kind:
 * a hart has the name it was placed with ("hart0", "hart1", ... from uam_machine_add_harts),
 * the machine's first address space is "bus" and its clock "clock", and a further space
 * and a device have the names their board gave them. A name is [a-z0-9_.-]+, so that
 * `/` and `:` stay free for tools: a tool takes a brick as `machine/brick`, or `brick`
 * alone where there is one machine. Placing a second brick of a name already taken is
 * refused (UAM_ERR_EXISTS), with an error line naming both. The machine's instruments
 * (instrument.h) share the namespace: a brick and an instrument never have one name.
 *
 * A brick's base is the machine's: an author reads it and never writes it.
 *
 * Dependencies: common.h, state.h.
 */
#ifndef UAM_BRICK_H
#define UAM_BRICK_H

#include "uam/common.h"
#include "uam/state.h"

typedef enum uam_kind {
    UAM_KIND_MACHINE, UAM_KIND_HART, UAM_KIND_SPACE, UAM_KIND_CLOCK, UAM_KIND_WIRE,
    UAM_KIND_DEVICE, UAM_KIND_PORT, UAM_KIND_INSTRUMENT, UAM_KIND_RUNNER, UAM_KIND_BACKEND,
    UAM_KIND_RECORDER,   /* a recorder or a replayer of the world (record.h) */
} uam_kind;     /* the world is not in the list: there is one, and it holds the rest */

/* What a reset resets. A brick's reset op is called with the kind of the reset that reaches
 * it: UAM_RESET_SYSTEM from a machine's reset, UAM_RESET_DOMAIN from a reset of a reset
 * domain it is under (machine.h); a reset of the harts alone resets no device. A device
 * resets the same way for both unless it has a reason of its own. */
typedef enum uam_reset_kind {
    UAM_RESET_SYSTEM,  /* whole machine: devices and harts (RAM is preserved) */
    UAM_RESET_CPU,     /* every hart of the machine, no device */
    UAM_RESET_DOMAIN,  /* the devices and harts under one reset domain (machine.h) */
} uam_reset_kind;

typedef struct uam_brick   uam_brick;
typedef struct uam_fit     uam_fit;
typedef struct uam_machine uam_machine;
typedef struct uam_device  uam_device;
typedef struct uam_hart    uam_hart;
typedef struct uam_space   uam_space;
typedef struct uam_clock   uam_clock;
typedef struct uam_world   uam_world;

/* uam_brick_type.flags */
enum uam_brick_flag {
    UAM_BRICK_STATELESS        = 1u << 0,  /* nothing to save: snapshots skip the brick */
    UAM_BRICK_NONDETERMINISTIC = 1u << 1,  /* its behaviour depends on more than its inputs */
    UAM_BRICK_ALTERING         = 1u << 2,  /* an instrument that changes what the guest
                                            * computes (instrument.h) */
};

typedef struct uam_brick_type {
    uam_kind    kind;
    const char *type;        /* "uart16550", "rv32", "instruction-clock" */
    unsigned    flags;       /* enum uam_brick_flag */
    /* Optional: what the brick needs of its neighbours and what it cannot stand beside.
     * Sealing calls it before it joins anything (uam_world_seal, world.h); it looks
     * around with uam_fit_next / uam_fit_joined and refuses with uam_fit_refuse. */
    void (*fit)(uam_brick *b, uam_fit *f);
    /* Optional: work that needs the brick's neighbours, once every join of the world is
     * carried out: a device takes its clock (uam_device_clock, device.h) and attaches the
     * backends it was given here. Called once, by sealing, in the order placed, before
     * the first reset. A joining call made here is carried out at once. */
    void (*seal)(uam_brick *b);
    /* Optional: back to the power-on state. */
    void (*reset)(uam_brick *b, uam_reset_kind kind);
    /* Optional, together: write / read back the brick's state (state.h). A stateful
     * brick without them makes a snapshot of its machine fail, naming it; a brick that
     * holds no guest-visible state sets UAM_BRICK_STATELESS instead. */
    void (*save)(uam_brick *b, uam_state_writer *w);
    void (*restore)(uam_brick *b, uam_state_reader *r);
    /* Optional: what state the brick is in, for a person (the monitor's "dev NAME"): one
     * call of `line` per line of text, no newline. Changes nothing. */
    void (*describe)(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);
    /* Optional: takes the brick down before its machine frees it. It cancels every timer
     * the brick owns, so that destroying one brick leaves nothing armed that points into
     * it, lets go of what it was given (a chardev's frontend), and frees what the brick
     * allocated itself (its arrays, a file it opened); never the brick itself, which the
     * machine frees afterwards (a device: uam_device_new, machine.h). A brick with
     * nothing of that kind has none. While a machine goes, its devices' destroy ops run
     * (the last placed first) before anything else of it is freed: every brick's line and
     * port ends, the harts and the wires are still there, so the op may lower its lines
     * or ask its ends for their peers. */
    void (*destroy)(uam_brick *b);
    /* Optional: the brick is taken out of its slot (slot.h). It cancels every timer it owns
     * and drops what it had under way. Its lines and regions are the slot's to switch. What
     * survives being unplugged (a memory's contents) stays. Also called once, by sealing,
     * for a brick that starts out of its slot. A brick without it cannot be put in one. */
    void (*detach)(uam_brick *b);
} uam_brick_type;

struct uam_brick {              /* first member of every brick; authors read, never write */
    const uam_brick_type *type;
    const char           *name;
    uam_machine          *machine;  /* set when the brick is placed */
    uam_brick            *next;     /* the machine's list, in the order placed */
    struct uam_line_set  *lines;    /* its line ends (wire.h); NULL: none published */
    struct uam_port_set  *ports;    /* its port ends (port.h); NULL: none declared */
};

/* The brick of machine `m` called `name` (any kind, an instrument too), or NULL. */
uam_brick   *uam_machine_find(uam_machine *m, const char *name);
/* The machine's bricks in the order placed: the first after `after` (NULL: the first),
 * NULL after the last. Its instruments are not among them (uam_machine_instrument_at,
 * instrument.h). */
uam_brick   *uam_machine_next(uam_machine *m, uam_brick *after);

static inline uam_kind     uam_brick_kind(const uam_brick *b)      { return b->type->kind; }
static inline const char  *uam_brick_type_name(const uam_brick *b) { return b->type->type; }
static inline const char  *uam_brick_name(const uam_brick *b)      { return b->name; }
static inline uam_machine *uam_brick_machine(const uam_brick *b)   { return b->machine; }

/* The kind name, as tools print it: "hart", "space", "device", ... */
const char *uam_kind_name(uam_kind kind);

/*
 * Fit: what a brick needs of the bricks around it, checked once, when the world is sealed
 * (uam_world_seal, world.h), over what the board placed and joined, before anything is
 * joined. A brick type's `fit` op looks around and refuses what it cannot stand:
 *
 *     static void my_dma_fit(uam_brick *b, uam_fit *f)
 *     {
 *         if (!uam_fit_next(f, NULL, UAM_KIND_SPACE))
 *             uam_fit_refuse(f, b, NULL, "needs an address space to move data in");
 *     }
 *
 * uam_fit_next walks the bricks of kind `kind` of the machine of the brick being fitted
 * (after `after`; NULL: from the first), uam_fit_world_next those of every machine of the
 * world. uam_fit_joined says whether the board joined a and b (a device mapped in a space,
 * a wire between their line ends (wire.h), a device's line to a brick, a port between their
 * port ends (port.h), a device's clock), either way round. A refusal is one error
 * line naming both bricks, "fit: main/uart0 (16550a-uart) and main/clock
 * (instruction-clock): REASON" (`other` may be NULL), and every refusal of one sealing is
 * reported before sealing fails.
 */
uam_brick *uam_fit_next(uam_fit *f, uam_brick *after, uam_kind kind);
uam_brick *uam_fit_world_next(uam_fit *f, uam_brick *after, uam_kind kind);
bool       uam_fit_joined(uam_fit *f, const uam_brick *a, const uam_brick *b);
void       uam_fit_refuse(uam_fit *f, const uam_brick *who, const uam_brick *other,
                          const char *fmt, ...) __attribute__((format(printf, 4, 5)));

/* The brick as what it is, or NULL if it is not one (or is NULL). Every brick of these
 * kinds begins with its uam_brick. */
static inline uam_device *uam_brick_device(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_DEVICE ? (uam_device *)(void *)b : NULL;
}
static inline uam_hart *uam_brick_hart(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_HART ? (uam_hart *)(void *)b : NULL;
}
static inline uam_space *uam_brick_space(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_SPACE ? (uam_space *)(void *)b : NULL;
}
static inline uam_clock *uam_brick_clock(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_CLOCK ? (uam_clock *)(void *)b : NULL;
}

#endif /* UAM_BRICK_H */

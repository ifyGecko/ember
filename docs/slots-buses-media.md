# Slots, buses and media

Three things a board can be built from, each a library of ember's own and each opt-in:

- a **slot** (`uam/slot.h`): a place a device is put into and taken out of while the machine
  runs. What may sit in it, its **occupants**, are ordinary devices; one that is out is
  **parked**;
- a **bus**, I2C (`uam/i2c.h`) or SPI (`uam/spi.h`): a brick between one controller and the
  **targets** at its numbered **positions**, on which a transfer is a call;
- the **media base** (`uam/media.h`): what stands between a device that keeps sectors and its
  stores (`uam/blockdev.h`): which **medium** is in the drive, requests that take time.

They fit together: a slot may sit at a position of a bus, a device with drives may be an
occupant, and a **change** of what is in a slot or a drive goes one way, by one piece of code
(`src/machine/change.c`). A board that uses none of them pays nothing and runs as it did. ember
ships the bus and the base and no part for them: the controllers, the targets and the disks are
the board's. The headers are the full contract; this is the guide. The design and its
measurements are `REDESIGN.md` section 25.

Contents: [which one](#which-one) · [the rules](#the-rules) · [a slot](#a-slot) ·
[changes](#a-change-when-and-by-whom) · [an I2C bus](#an-i2c-bus) · [an SPI bus](#an-spi-bus) ·
[a drive](#a-drive-on-the-media-base) · [stores](#stores-volatile-by-default) ·
[floppy and flash](#the-floppy-controller-and-the-flash) · [uam-run and the monitor](#uam-run-and-the-monitor) ·
[snapshots, recordings, fuzzing, threads](#snapshots-recordings-fuzzing-threads) ·
[refusals](#refusals) · [limits](#limits) · [API](#api-map)

## Which one

| You have | Use |
|---|---|
| a card, a module, a battery that the guest expects to come and go | a slot; its `present` output is the detect line |
| a part that is always there | no slot: map and wire it as any device |
| one of several parts, chosen before the run | no slot: a board option |
| a part behind an I2C or SPI controller | the bus, the controller and the part as three bricks |
| one part behind a controller that nothing else will ever use | the bus all the same, unless the pair is one block of the chip: then one device |
| a guest that drives the two lines of a bus itself, from general-purpose pins | none of these: the buses carry calls, not clock edges ([limits](#limits)) |
| a disk, a card reader, a floppy drive, whose medium is changed or whose requests take time | the media base |
| a controller with one fixed disk that answers at once | a store taken directly (`uam_backend_take`), as AHCI, NVMe and IDE do, or the base with one medium |
| two emulations on one bus | not these: a link ([`link.md`](link.md)) |

A memory card in a reader is either: a slot if the card is a device with registers of its own,
a medium if the reader is the device and the card is its sectors.

## The rules

1. **Everything is placed and declared before sealing**: a slot's occupants, lines and ports, a
   bus's joins, a drive's media. A change only switches. It allocates nothing, builds nothing
   and frees nothing, so a snapshot's list of bricks is the machine's for good.
2. **An occupant's type has a `detach` op** (`uam/brick.h`). It cancels every timer the device
   owns and drops what it had under way, its drives' requests too (`uam_media_cancel`). It does
   not lower the device's lines or touch its regions: the slot does. What survives being
   unplugged, a memory's contents, stays. It is also called once, by sealing, for an occupant
   that starts parked.
3. **Parked means still.** No access, no timer, nothing driven. After each change the slot looks
   for what a `detach` op left and logs an error naming it ([refusals](#refusals)).
4. **Ask before each call through a port that may be empty.** A needing end joined to a slot's
   offer is not `UAM_PORT_REQUIRED`; the device calls `uam_port_joined` each time and keeps no
   copy of the reference.
5. **One controller a bus.** The bus offers `bus` to one peer.
6. **Transactions, not lines.** Every answer of a bus is in the call. Time is the controller's:
   it arms a timer of its own for what a byte takes and calls the bus when the byte is done.
7. **A store is volatile unless the board asks otherwise.** The host file is never written by
   default.

## The examples

The programs below are whole. Each makes a machine whose guest only passes time, a tick an
instruction, and plays the board and the guest's driver itself. They share this file:

```c
/* guide.h - A world with one machine that only passes time. */
#include <stdio.h>
#include <stdlib.h>

#include "uam/clock.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#define TRY(call) do { \
        if ((call) != UAM_OK) { fprintf(stderr, "failed: %s\n", #call); exit(1); } \
    } while (0)

static uam_machine *new_machine(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = w ? uam_machine_new(w, "main") : NULL;
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        exit(1);
    TRY(uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 0x1000));
    uam_machine_set_reset_pc(m, 0x80000000);
    return m;
}

/* Seal, and give the guest its one instruction: a jump to itself, a tick each time. */
static void seal(uam_machine *m)
{
    static const uint8_t loop[4] = { 0x6F, 0, 0, 0 };
    TRY(uam_world_seal(uam_machine_world(m)));
    TRY(uam_space_load_bytes(uam_machine_space(m), 0x80000000, loop, sizeof(loop)));
}
```

They build against the library alone (`tests/guide-check.sh` takes them out of this page, builds
them, runs them and compares what they print):

```sh
cc -std=c11 -D_DEFAULT_SOURCE -Iinclude slot.c build/libuam.a -lm -lpthread -o slot
```

## A slot

Two cards that may sit in `slot0`. A card counts every 100 ticks; `count` begins again when it
is put in (the slot resets it), `total` goes on, being what survives.

```c
/* slot.c - A card that ticks, in a slot. */
#include "guide.h"
#include "uam/slot.h"

typedef struct card {
    uam_device dev;
    uam_clock *clock;
    uam_timer  t;
    uam_signal irq;
    uint32_t   count;      /* since its reset */
    uint32_t   total;      /* since the machine was built: survives being unplugged */
} card;

static card *card_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), card, dev); }

static void card_tick(void *ctx)
{
    card *c = ctx;
    c->count++, c->total++;
    uam_signal_set(&c->irq, 1);
    uam_clock_arm(c->clock, &c->t, uam_clock_now(c->clock) + 100);
}

static void card_seal(uam_brick *b) { card_of(b)->clock = uam_device_clock(uam_device_of(b)); }

static void card_reset(uam_brick *b, uam_reset_kind kind)      /* also: put into the slot */
{
    (void)kind;
    card *c = card_of(b);
    c->count = 0;
    uam_signal_set(&c->irq, 0);
    uam_clock_arm(c->clock, &c->t, uam_clock_now(c->clock) + 100);
}

static void card_detach(uam_brick *b)                          /* taken out of the slot */
{
    uam_clock_cancel(card_of(b)->clock, &card_of(b)->t);
}

static void card_destroy(uam_brick *b)
{
    if (card_of(b)->clock)
        uam_clock_cancel(card_of(b)->clock, &card_of(b)->t);
}

static void card_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_timer(w, &card_of(b)->t);
    uam_state_put_signal(w, &card_of(b)->irq);
    uam_state_put_u32(w, card_of(b)->count);
    uam_state_put_u32(w, card_of(b)->total);
}

static void card_restore(uam_brick *b, uam_state_reader *r)
{
    uam_state_get_timer(r, &card_of(b)->t);
    uam_state_get_signal(r, &card_of(b)->irq);
    card_of(b)->count = uam_state_get_u32(r);
    card_of(b)->total = uam_state_get_u32(r);
}

static uam_status card_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const card *c = UAM_CONTAINER_OF(dev, card, dev);
    *val = off ? c->total : c->count;
    return UAM_OK;
}

static uam_status card_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev, (void)off, (void)size, (void)val;
    return UAM_OK;
}

static const uam_device_ops card_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,card", .seal = card_seal,
               .reset = card_reset, .save = card_save, .restore = card_restore,
               .destroy = card_destroy, .detach = card_detach },
    .read = card_read, .write = card_write,
};

static uam_device *card_create(uam_machine *m, const char *name)
{
    card *c = uam_device_new(m, name, sizeof(*c), &card_ops);
    if (!c)
        exit(1);
    uam_timer_init(&c->t, card_tick, c);
    uam_line_out(&c->dev.brick, "irq", &c->irq);
    return &c->dev;
}

static void look(uam_machine *m, uam_slot *s, const char *when)
{
    uam_device *in = uam_slot_now(s);
    uint64_t v = 0;
    bool ok = uam_space_read(uam_machine_space(m), 0x20000000, 4, 0, &v) == UAM_OK;
    printf("%-9s tick %4llu: %s in, irq %d, count ", when,
           (unsigned long long)uam_clock_now(uam_machine_clock(m)),
           in ? uam_brick_name(&in->brick) : "nothing",
           uam_line_level(uam_line_of(&uam_slot_device(s)->brick, "irq")));
    if (ok)
        printf("%u\n", (unsigned)v);
    else
        puts("- (nothing decodes)");
}

int main(void)
{
    uam_machine *m = new_machine();
    uam_slot *s = uam_slot_add(m, "slot0");
    TRY(uam_slot_line_out(s, "irq", 0));                    /* the board wires slot0:irq */
    uam_device *cards[2] = { card_create(m, "card"), card_create(m, "card2") };
    for (unsigned k = 0; k < 2; k++) {
        TRY(uam_slot_occupant(s, cards[k]));
        TRY(uam_slot_map(s, cards[k], uam_machine_space(m), 0x20000000, 0x100, NULL));
        TRY(uam_slot_line_to(s, "irq", cards[k], "irq"));
    }
    TRY(uam_slot_initial(s, cards[0]));
    seal(m);

    uam_slot_request(s, NULL, 450);                         /* the run's: out at tick 450 */
    uam_machine_run(m, 400);
    look(m, s, "power-on");
    uam_machine_run(m, 100);
    look(m, s, "request");
    uam_snapshot *snap = NULL;
    TRY(uam_snapshot_take(m, &snap));
    uam_slot_change(s, cards[1]);                           /* from outside: input */
    uam_machine_run(m, 500);
    look(m, s, "change");
    TRY(uam_snapshot_restore(m, snap));
    look(m, s, "restored");
    uam_snapshot_free(snap);
    uam_world_free(uam_machine_world(m));
    return 0;
}
```

```
$ ./slot
power-on  tick  400: card in, irq 1, count 3
request   tick  500: nothing in, irq 0, count - (nothing decodes)
change    tick 1000: card2 in, irq 1, count 4
restored  tick  500: nothing in, irq 0, count - (nothing decodes)
```

What a slot switches is what the board handed it:

- **regions**: `uam_slot_map` maps the device as `uam_space_map_device` does;
  `uam_slot_region` takes over a region the board mapped itself (a card's memory), found by
  name at sealing. Two occupants may share a place; the board maps a second memory there with
  `uam_map_attrs.disabled`;
- **lines**: `uam_slot_line_out` and `uam_slot_line_in` give the slot an end with an idle level,
  `uam_slot_line_to` puts an occupant's end behind it. The board wires `slot0:irq` as any line,
  to another machine too. `present` is always there, high while something is in;
- **ports**: `uam_slot_port` and `uam_slot_port_to`, in either direction.

Taking out, in this order: `present` low; the slot's outputs to their idle levels, then the
occupant's inputs to theirs; the ports let go; the regions disabled; `detach`. Putting in: a
reset (`UAM_RESET_SYSTEM`); the regions enabled; the ports joined; the lines connected;
`present` high. A change that names another occupant does the one and then the other at one tick;
one that names what is in does nothing. A machine's reset skips a parked occupant and changes
nothing of what is in, nor a request that stands.

## A change: when, and by whom

| | In the run | From outside |
|---|---|---|
| who | a device's register, a hook, `--plug`, `--medium` | a person, a tool, the host program: the monitor's `slot` and `medium` |
| the call | `uam_slot_request`, `uam_media_request` | `uam_slot_change`, `uam_media_change` |
| when | at the tick asked for; at or before now: the next tick | the tick after it was asked for, the last thing of that tick |
| a second one | replaces the one that stands | replaces the one that has not entered; leaves the run's standing |
| in a snapshot | yes, with its timer | no: a restore drops it |
| in a recording | no: the replay's run makes it again | yes, an entry: it is input |
| on the threaded runner | yes | refused |

Both are made by timers of the machine's root clock, between two blocks (on a bus-timed hart
possibly between two accesses of one instruction). `uam_slot_pending` and `uam_slot_asked`
(`uam_media_pending`, `uam_media_asked`) say what is to come. A device or a board's code that is
part of the run uses the request: a change asked for with the other call would be input, which a
recording logs and a replay refuses to take from anywhere but its log.

## An I2C bus

A small memory at address 0x50 and a controller that reads two bytes from it, a call of the bus
every 90 ticks.

```c
/* i2c.c - A small memory on an I2C bus, read by a controller. */
#include "guide.h"
#include "uam/i2c.h"

/* The target: 256 bytes behind address 0x50. The first byte written is where to begin. */
typedef struct mem {
    uam_device dev;
    uint8_t    at;
    bool       first;
    uint8_t    byte[256];
} mem;

static mem *mem_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), mem, dev); }

static bool mem_start(void *ctx, uint8_t addr, bool read)
{
    mem *s = ctx;
    s->first = addr == 0x50 && !read;      /* a start for another ends what was under way */
    return addr == 0x50;
}

static bool mem_write(void *ctx, uint8_t byte)
{
    mem *s = ctx;
    if (s->first)
        s->at = byte;
    else
        s->byte[s->at++] = byte;
    s->first = false;
    return true;
}

static uint8_t mem_read(void *ctx, bool ack)
{
    mem *s = ctx;
    (void)ack;
    return s->byte[s->at++];
}

static void mem_stop(void *ctx) { ((mem *)ctx)->first = false; }

static const uam_port_i2c_ops mem_calls = {
    .start = mem_start, .write = mem_write, .read = mem_read, .stop = mem_stop,
};

static void mem_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mem_of(b)->at = 0;
    mem_of(b)->first = false;
}

static void mem_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_u8(w, mem_of(b)->at);
    uam_state_put_bool(w, mem_of(b)->first);
    uam_state_put_bytes(w, mem_of(b)->byte, 256);
}

static void mem_restore(uam_brick *b, uam_state_reader *r)
{
    mem_of(b)->at = uam_state_get_u8(r);
    mem_of(b)->first = uam_state_get_bool(r);
    uam_state_get_bytes(r, mem_of(b)->byte, 256);
}

static const uam_device_ops mem_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,i2c-mem", .reset = mem_reset,
               .save = mem_save, .restore = mem_restore },
};

static void mem_create(uam_machine *m, const char *name)
{
    mem *s = uam_device_new(m, name, sizeof(*s), &mem_ops);
    if (!s)
        exit(1);
    for (unsigned i = 0; i < 256; i++)
        s->byte[i] = (uint8_t)i;
    uam_port_offer_i2c_target(&s->dev.brick, "i2c", &mem_calls, s);
}

/* The controller: reads two bytes from REG on, one call of the bus each 90 ticks, as long
 * as a byte takes on its wire. A real one is told what to do by its registers. */
typedef struct ctl {
    uam_device       dev;
    uam_port_i2c_ref bus;
    uam_clock       *clock;
    uam_timer        t;
    uint32_t         step;
    uint8_t          got[2];
} ctl;

static ctl *ctl_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), ctl, dev); }

static void ctl_step(void *ctx)
{
    ctl *c = ctx;
    bool ok = true;
    switch (c->step++) {
    case 0: ok = uam_i2c_start(&c->bus, 0x50, false); break;
    case 1: ok = uam_i2c_write(&c->bus, 0x21); break;
    case 2: ok = uam_i2c_start(&c->bus, 0x50, true); break;    /* a repeated start */
    case 3: c->got[0] = uam_i2c_read(&c->bus, true); break;
    case 4: c->got[1] = uam_i2c_read(&c->bus, false); break;   /* the last */
    default: uam_i2c_stop(&c->bus); return;
    }
    if (!ok)
        c->step = 5;                                           /* nobody answered: stop */
    uam_clock_arm(c->clock, &c->t, uam_clock_now(c->clock) + 90);
}

static void ctl_seal(uam_brick *b) { ctl_of(b)->clock = uam_device_clock(uam_device_of(b)); }

static void ctl_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    ctl_of(b)->step = 0;
    uam_clock_arm(ctl_of(b)->clock, &ctl_of(b)->t, uam_clock_now(ctl_of(b)->clock) + 90);
}

static void ctl_destroy(uam_brick *b)
{
    if (ctl_of(b)->clock)
        uam_clock_cancel(ctl_of(b)->clock, &ctl_of(b)->t);
}

static void ctl_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_timer(w, &ctl_of(b)->t);
    uam_state_put_u32(w, ctl_of(b)->step);
    uam_state_put_bytes(w, ctl_of(b)->got, 2);
}

static void ctl_restore(uam_brick *b, uam_state_reader *r)
{
    uam_state_get_timer(r, &ctl_of(b)->t);
    ctl_of(b)->step = uam_state_get_u32(r);
    uam_state_get_bytes(r, ctl_of(b)->got, 2);
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,i2c-ctl", .seal = ctl_seal,
               .reset = ctl_reset, .save = ctl_save, .restore = ctl_restore,
               .destroy = ctl_destroy },
};

static ctl *ctl_create(uam_machine *m, const char *name)
{
    ctl *c = uam_device_new(m, name, sizeof(*c), &ctl_ops);
    if (!c)
        exit(1);
    uam_timer_init(&c->t, ctl_step, c);
    uam_port_need_i2c_bus(&c->dev.brick, "bus", &c->bus, UAM_PORT_REQUIRED);
    return c;
}

/* What uam-run --trace i2c does. */
static void call(void *ctx, uam_device *bus, const uam_i2c_event *e)
{
    static const char *const what[] = { "start", "write", "read", "stop" };
    printf("tick %3llu: %-5s answered 0x%llx\n",
           (unsigned long long)uam_clock_now(uam_machine_clock(ctx)), what[e->kind],
           (unsigned long long)e->answered);
    (void)bus;
}

int main(void)
{
    uam_machine *m = new_machine();
    if (!uam_i2c_bus_create(m, "i2c0", 2))                     /* positions t0 and t1 */
        exit(1);
    mem_create(m, "mem0");
    ctl *c = ctl_create(m, "i2cctl");
    TRY(uam_port_join_named(m, "i2cctl:bus", "i2c0:bus"));
    TRY(uam_port_join_named(m, "i2c0:t0", "mem0:i2c"));        /* t1 stays empty */
    uam_machine_add_i2c_observer(m, call, m);
    seal(m);
    uam_machine_run(m, 1000);
    printf("read 0x%02x 0x%02x\n", c->got[0], c->got[1]);
    uam_world_free(uam_machine_world(m));
    return 0;
}
```

```
$ ./i2c
tick  90: start answered 0x1
tick 180: write answered 0x1
tick 270: start answered 0x1
tick 360: read  answered 0x1
tick 450: read  answered 0x1
tick 540: stop  answered 0x1
read 0x21 0x22
```

- `start` is offered to every position with a target, in order; those that acknowledge are
  **selected**, and `write`, `read` and `stop` go to them alone. Another `start` is a repeated
  one. A target sees every start: one for another address ends what it had under way.
- With nobody selected a write is not acknowledged and a read gives 0xFF. So it is for a write
  in a transaction started for reading, and the reverse.
- Two targets at one address both answer, and a read is the AND. Nothing refuses that:
  `--trace i2c` shows who answered.
- An address has 7 bits. A 10-bit one is a prefix and a byte written, the target's to decode.
- **A slot at a position**: `uam_slot_port(s, "i2c", &uam_port_i2c_target, true)`,
  `uam_slot_port_to(s, "i2c", dev, "i2c")` for each occupant, and the join `i2c0:t1` to
  `slot0:i2c`. An empty one answers nothing. A change inside a transaction takes the position
  out of it, whatever comes in; the target taken out is told by `detach`, not by a stop.
- A snapshot may fall inside a transaction: the bus saves who is selected and the direction, the
  target and the controller what is theirs.

## An SPI bus

A thermometer with one word to read, and a controller with a select and a data register that
exchanges a word at once.

```c
/* spi.c - A thermometer on an SPI bus: one word of 16 bits, read under its select. */
#include "guide.h"
#include "uam/spi.h"

typedef struct therm {
    uam_device dev;
    bool       sent;                   /* its word, since its select went up */
} therm;

static therm *therm_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), therm, dev); }

static void therm_select(void *ctx, bool on)
{
    (void)on;
    ((therm *)ctx)->sent = false;
}

static uint32_t therm_transfer(void *ctx, uint32_t out, unsigned bits, unsigned mode)
{
    therm *s = ctx;
    (void)out;
    if (s->sent || bits != 16 || mode != 0)
        return 0xFFFFFFFF;             /* it drives nothing: ones */
    s->sent = true;
    return 0x0C80;                     /* 25 degrees, in steps of 1/128 */
}

static const uam_port_spi_ops therm_calls = {
    .select = therm_select, .transfer = therm_transfer,
};

static void therm_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    therm_of(b)->sent = false;         /* as if just selected (spi.h, "Resets") */
}

static void therm_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_bool(w, therm_of(b)->sent);
}

static void therm_restore(uam_brick *b, uam_state_reader *r)
{
    therm_of(b)->sent = uam_state_get_bool(r);
}

static const uam_device_ops therm_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,spi-therm", .reset = therm_reset,
               .save = therm_save, .restore = therm_restore },
};

/* The controller: registers at 0x10000000. SELECT (0) drives its output "select0"; a write of
 * DATA (4) exchanges a word of 16 bits at once, and DATA reads as what came back. One that
 * takes time arms a timer at the write and makes the transfer in it, as i2c.c does. */
typedef struct ctl {
    uam_device       dev;
    uam_port_spi_ref bus;
    uam_signal       select;
    uint32_t         in;
} ctl;

static ctl *ctl_of(uam_device *d) { return UAM_CONTAINER_OF(d, ctl, dev); }

static uam_status ctl_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = off == 4 ? ctl_of(d)->in : (uint64_t)ctl_of(d)->select.level;
    return UAM_OK;
}

static uam_status ctl_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    if (off == 4)
        ctl_of(d)->in = uam_spi_transfer(&ctl_of(d)->bus, (uint32_t)val, 16, 0);
    else
        uam_signal_set(&ctl_of(d)->select, val & 1);
    return UAM_OK;
}

static void ctl_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    uam_signal_set(&ctl_of(uam_device_of(b))->select, 0);
    ctl_of(uam_device_of(b))->in = 0;
}

static void ctl_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_signal(w, &ctl_of(uam_device_of(b))->select);
    uam_state_put_u32(w, ctl_of(uam_device_of(b))->in);
}

static void ctl_restore(uam_brick *b, uam_state_reader *r)
{
    uam_state_get_signal(r, &ctl_of(uam_device_of(b))->select);
    ctl_of(uam_device_of(b))->in = uam_state_get_u32(r);
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,spi-ctl", .reset = ctl_reset,
               .save = ctl_save, .restore = ctl_restore },
    .read = ctl_read, .write = ctl_write,
};

static uint32_t exchange(uam_machine *m, unsigned select)      /* what a guest's driver does */
{
    uam_space *sp = uam_machine_space(m);
    uint64_t v = 0;
    TRY(uam_space_write(sp, 0x10000000, 4, 0, select));
    TRY(uam_space_write(sp, 0x10000004, 4, 0, 0));
    TRY(uam_space_read(sp, 0x10000004, 4, 0, &v));
    TRY(uam_space_write(sp, 0x10000000, 4, 0, 0));
    return (uint32_t)v;
}

int main(void)
{
    uam_machine *m = new_machine();
    therm *t = uam_device_new(m, "therm0", sizeof(*t), &therm_ops);
    ctl *c = uam_device_new(m, "spictl", sizeof(*c), &ctl_ops);
    if (!t || !c || !uam_spi_bus_create(m, "spi0", 2))
        exit(1);
    uam_port_offer_spi_target(&t->dev.brick, "spi", &therm_calls, t);
    uam_port_need_spi_bus(&c->dev.brick, "bus", &c->bus, UAM_PORT_REQUIRED);
    uam_line_out(&c->dev.brick, "select0", &c->select);
    TRY(uam_space_map_device(uam_machine_space(m), &c->dev, 0x10000000, 0x100, NULL));
    TRY(uam_port_join_named(m, "spictl:bus", "spi0:bus"));
    TRY(uam_port_join_named(m, "spi0:t0", "therm0:spi"));
    TRY(uam_wire_named(m, "spictl:select0", "spi0:select0"));  /* t1, select1: open */
    seal(m);
    printf("selected: 0x%04x\n", (unsigned)exchange(m, 1));
    printf("not selected: 0x%04x\n", (unsigned)exchange(m, 0));
    uam_world_free(uam_machine_world(m));
    return 0;
}
```

```
$ ./spi
selected: 0x0c80
not selected: 0xffff
```

- The selects are **lines**, `select0` for position `t0` and so on, 1 being selected. Whatever
  drives a line drives them: the controller's outputs, a pin of another device. An active-low
  pin is the board's to invert.
- A transfer goes to every target whose select is up, each sent the same; what comes back is the
  AND. A target that drives nothing sends all ones, and so does an empty bus. 1 to 32 bits; for
  another number nobody is reached and the answer is 0xFFFFFFFF.
- `mode` (0 to 3) reaches the target with every transfer; what a wrong one reads is the
  target's to decide.
- A target is told of a **change** of its select. A reset leaves it as if just selected.
- **A slot at a position** is as on I2C, with `uam_port_spi_target`. A target put in while its
  select is up is told so after its reset.
- Several data lines, DMA and a window of memory that reads the part are the controller's: it
  makes the transfers and answers the reads.

## A drive on the media base

A device with one drive, `disk0.a`, that two media may be in.

```c
/* disk.c - A drive with two media. */
#include <string.h>

#include "guide.h"
#include "uam/media.h"

enum { SS = 512, READ = 1, WRITE = 2 };                /* a sector; the requests' tags */

typedef struct disk {
    uam_device dev;
    uam_media  a;
    uint8_t    buf[SS];
    uint32_t   changes;
} disk;

static disk *disk_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), disk, dev); }

static void say(disk *d, const char *what)
{
    const uam_blockdev *in = uam_media_now(&d->a);
    printf("tick %4llu: %s (%s in)\n", (unsigned long long)uam_device_now(&d->dev), what,
           in ? uam_brick_name(&in->backend.brick) : "nothing");
}

static void disk_done(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    disk *d = ctx;
    if (st == UAM_OK && tag == READ)
        memcpy(d->buf, data, len);
    say(d, st != UAM_OK ? "failed: the medium was taken out" : tag == READ ? "read" : "written");
}

static void disk_changed(void *ctx, uam_blockdev *now)
{
    (void)now;
    ((disk *)ctx)->changes++;
    say(ctx, "changed");
}

static void disk_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    uam_media_cancel(&disk_of(b)->a);
    disk_of(b)->changes = 0;
}

static void disk_detach(uam_brick *b) { uam_media_cancel(&disk_of(b)->a); }  /* for a slot */

static void disk_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_bytes(w, disk_of(b)->buf, SS);
    uam_state_put_u32(w, disk_of(b)->changes);
    uam_media_save(&disk_of(b)->a, w);                 /* last */
}

static void disk_restore(uam_brick *b, uam_state_reader *r)
{
    uam_state_get_bytes(r, disk_of(b)->buf, SS);
    disk_of(b)->changes = uam_state_get_u32(r);
    uam_media_restore(&disk_of(b)->a, r);
}

static const uam_device_ops disk_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "guide,disk", .reset = disk_reset,
               .save = disk_save, .restore = disk_restore, .detach = disk_detach },
};

int main(void)
{
    uam_machine *m = new_machine();
    uam_world *w = uam_machine_world(m);
    disk *d = uam_device_new(m, "disk0", sizeof(*d), &disk_ops);
    uam_blockdev *red = uam_blockdev_create_memory(w, "red", 64, SS);
    uam_blockdev *blue = uam_blockdev_create_memory(w, "blue", 40, SS);
    if (!d || !red || !blue)
        exit(1);
    uam_media_init(&d->a, &d->dev, "a", SS, disk_done, disk_changed, d);     /* "disk0.a" */
    uam_media_set_latency(&d->a, 200, 10);
    TRY(uam_media_declare(&d->a, red, true));
    TRY(uam_media_declare(&d->a, blue, false));
    seal(m);

    uint8_t sector[SS] = "hello";
    TRY(uam_media_write(&d->a, WRITE, 7, sector, 1));          /* done at tick 210 */
    TRY(uam_media_read(&d->a, READ, 7, 1));                    /* 210 too: made at one tick */
    uam_machine_run(m, 300);
    printf("           \"%s\"\n", (char *)d->buf);
    TRY(uam_media_read(&d->a, READ, 7, 1));                    /* due at 510 */
    TRY(uam_media_request(&d->a, blue, 400));                  /* the run's */
    uam_machine_run(m, 300);
    printf("           sector 50 of blue: %s\n",
           uam_media_read(&d->a, READ, 50, 1) == UAM_ERR_INVALID ? "refused, it has 40" : "?");
    TRY(uam_media_change(&d->a, NULL));                        /* from outside: input */
    uam_machine_run(m, 100);
    printf("           a read of an empty drive: %s\n",
           uam_media_read(&d->a, READ, 0, 1) == UAM_ERR_FAULT ? "refused" : "?");
    uam_world_free(w);
    return 0;
}
```

```
$ ./disk
tick  210: written (red in)
tick  210: read (red in)
           "hello"
tick  400: failed: the medium was taken out (nothing in)
tick  400: changed (blue in)
           sector 50 of blue: refused, it has 40
tick  601: changed (nothing in)
           a read of an empty drive: refused
```

- Requests complete in the order made, each once: `done` with the request's tag, after the
  declared latency on the device's clock, or inside the request with none. A write's data is
  copied when it is asked for and reaches the medium at its completion.
- A refused request returns an error and `done` is not called: `UAM_ERR_FAULT` (the drive is
  empty), `UAM_ERR_INVALID` (no sectors, or beyond the medium), `UAM_ERR_ILLEGAL` (a write to a
  read-only medium), `UAM_ERR_NOMEM`. Nothing is logged, since a guest can cause each. How many
  requests wait is the device's to bound.
- At a change the medium comes out, the requests waiting fail with `UAM_ERR_FAULT`, the new one
  goes in, `changed` is called. What was written to a medium stays with it while it is out.
- A device parked out of its slot has its media changed all the same and is not told: its reset
  looks at `uam_media_now`.
- `uam_media_cancel` in `reset` and `detach`; `uam_media_save` and `uam_media_restore` last in
  the device's own. One `uam_media` for each drive, one library call per drive in one order.

## Stores: volatile by default

A store (`uam/blockdev.h`) is a brick of the world, opened before sealing and taken by one
device. How it is opened decides what a write does:

| Mode | How | A guest's write | Snapshots, fuzzing, recording |
|---|---|---|---|
| volatile (the default) | no flag; `-o KEY-mode=volatile` | stays in host memory | holds what was written; all allowed |
| read-only | `UAM_BLK_READONLY`; `=ro` | refused (`UAM_ERR_ILLEGAL`) | nothing to hold; all allowed |
| written through | `UAM_BLK_WRITE_THROUGH`; `=rw` | reaches the host file | a restore does not undo it: fuzzing, recording and replaying are refused |

`uam_board_open_disk(m, cfg, "disk", 512, &bd)` opens the image `-o disk=PATH` in the mode
`-o disk-mode=` says, as the store `/disk`. `uam_blockdev_create_memory` makes one of zeros in
host memory. What the board writes into it before the run counts as written: it is state, in
every snapshot. A recording names each store by a digest of what it held when it was opened, and
a replay on another image is refused; a snapshot names no image, so restoring one over another
image is not noticed.

## The floppy controller and the flash

Two stock devices are converted:

- `uam/dev/fdc.h` keeps its drives on the base: `uam_fdc_declare(fdc, 0, bd, true)` for each disk
  a drive may ever hold, `uam_fdc_drive(fdc, 0)` for the drive to change, `fdc.a` and `fdc.b` to
  tools (where the controller is called `fdc`). A change raises the disk-change flag.
- `uam/dev/cfi_flash.h` takes its image as a store, `uam_cfi_flash_set_store`: read at sealing,
  and written by each program and erase only if the store writes through (`x86_64-ref -o
  persist=1`). Its array is memory, in every snapshot. It has no drive: a flash is not changed.

AHCI, NVMe and IDE take a store directly and have no drive to change.

## uam-run and the monitor

```
$ build/tests/uam-test-run -b rv32-test -o slot=1 -o disk=1 --plug slot0=@1500 \
      --plug slot0=card2@7000 --medium disk0.a=blue@3000 --trace slot --max-ticks 9000 \
      build/tests/firmware/slottest.elf
slot: slot0: card out at tick 1500 icount=1489 (hart0 at pc=0x80000650)
slot: slot0: card2 in at tick 7000 icount=6989 (hart0 at pc=0x8000008c)
slot: slot0: card2 out, card in at tick 7973 icount=7944 (hart0 at pc=0x80000650)
uam-run: virtual time limit reached (status 0) at pc=0x800006a0 after 8971 instructions
```

| | |
|---|---|
| `--plug [MACHINE/]SLOT=OCCUPANT@TICK` | put OCCUPANT in at TICK of the machine's clock; `SLOT=@TICK` takes out. Repeatable |
| `--medium [MACHINE/]DEVICE.DRIVE=STORE@TICK` | the same for a drive, the store by its name |
| `--trace slot` | a line for each change of a slot (a drive's has none) |
| `--trace i2c`, `--trace spi` | a line for each call of a bus, with the positions that answered |
| `--map` | an occupant's regions, `(disabled)` while it is out |
| monitor `slot`, `slot NAME`, `slot NAME OCCUPANT`, `slot NAME -` | list, show, put in, take out |
| monitor `medium`, `medium DEVICE.DRIVE [STORE\|-]` | the same for drives |

The options are changes of the run, the monitor's commands changes from outside. The first of
these runs the slot test, which changes the slot itself too, hence the third line. A line of
each bus (`rv32-test -o i2c=1`, `-o spi=1`):

```
i2c: i2c0: start 0x50 write: ack t0 t2 at tick 5732 icount=5732 (hart0 at pc=0x800002dc)
i2c: i2c0: read 0x95, more: t1 at tick 6478 icount=6478 (hart0 at pc=0x800002fe)
spi: spi0: select1 up: t1 at tick 6337 icount=6337 (hart0 at pc=0x80000432)
spi: spi0: 0x0 out, 0x11 in, 8 bits, mode 0: t1 at tick 6456 icount=6456 (hart0 at pc=0x800002fc)
```

and the monitor's answers, `request=` the run's change to come and `asked=` one from outside:

```
slot0 in=card2 occupants=card,card2 request=-@3401 asked=card2@3075
disk0.a in=blue media=red,blue waiting=0 asked=blue@3001
```

## Snapshots, recordings, fuzzing, threads

**Snapshots** hold what is in each slot and drive, the run's request that stands, every
occupant's state whether parked or not, the buses' selections, the requests waiting, and what
was written to every volatile medium, in or out. A restore puts it all back whatever is in at
that moment, with no reset, no `detach` and no `changed`: each brick restores its own. Refused:
a snapshot of a machine sealed with another initial occupant, of a bus with another number of
positions, of a drive whose several media have other names or another order. A snapshot of a run
with `--plug` or `--medium` is resumed with the same options.

**Recordings** ([`record.md`](record.md)) watch every slot and every drive without being asked.
A change from outside is an entry; the run's own is none, so a replay is given the recording's
`--plug` and `--medium` again. During a replay the monitor's `slot` or `medium` ends it as
diverged (exit 133), and a program's `uam_slot_change` is refused.

**Fuzzing** ([`fuzzing.md`](fuzzing.md)). Every input starts from the begin snapshot, so what is in each
slot and drive, and what was written to a volatile store, are the same for each. A `--plug`
later than the begin pc is made in every input, at its tick. The monitor does not combine with
fuzzing, and a harness of your own that calls `uam_slot_change` between two inputs gets it
dropped by the restore. A store that writes through is refused.

**Threads** ([`threads.md`](threads.md)). A world on the threaded runner makes the run's changes
at the same ticks as on one thread. A change from outside is refused, as live input is.

## Refusals

As the code prints them (`[error]` and the log's class before each).

Building, from the call that is wrong:

| What | Line |
|---|---|
| a device in two slots | `slot0: card is an occupant of slot1 already` |
| a slot in a slot | `slot0: slot1 is a slot, which no slot takes` |
| a remote window in one | `slot0: win is a remote window, an edge of the world's time, which no slot takes` |
| a device of another machine | `slot0: far is not a device of the slot's machine, main` |
| an end the slot was not given | `slot0: it has no line "irq" declared` |
| an end the wrong way round | `slot0: card2:irq is an output and the slot's irq an input` |
| anything declared after sealing | `slot0: declaring uart0: the world is sealed`, `card.a: declaring blue: the world is sealed` |
| a bus of no or too many positions | `creating I2C bus "i2c0": 65 positions: from 1 to 64` |
| a drive's name | `making the drive "B" of uart0: a drive's name is [a-z0-9_-]+` |
| a medium of another sector size | `card.a: big has sectors of 4096 bytes, the drive of 512` |
| a medium a device has | `card.a: red is taken by main/card already` |
| two media in at power-on | `card.a: blue cannot be in at power-on: red is` |

At sealing:

| What | Line |
|---|---|
| an occupant without `detach` | `fit: main/slot0 (slot) and main/card (my-card): it cannot be taken out: its type has no detach op` |
| a required end joined into a slot | `fit: main/ctl:bus and main/slot0:bus: a required end cannot run into a slot, which may be empty` |
| a second controller on a bus | `fit: main/ctl2:bus and main/i2c0:bus: the offering end is joined twice (also from main/ctl1:bus); its type, i2c-bus, takes one need` |
| a region the space does not have | `fit: main/card (my-card) and main/bus (bus): its region card-ram, handed to slot0, is not one of the space's` |
| a place something else has | `fit: main/card (my-card) and main/slot0 (slot): its region card at 0x20000000+0x100 would overlap region other at the same priority (0) while it is in` |

A change:

| What | Line |
|---|---|
| to a device or store not declared | `slot0: uart0 is not one of its occupants (card, card2)`, `card.a: blue is not one of its media (red)` |
| before sealing | `slot0: a request before the world is sealed (uam_slot_initial says what is in at power-on)` |
| from outside, on threads | `slot0: a change from outside on threads is refused, as live input is (REDESIGN 25.9: the turn runner takes it)` |
| after which a timer was left | `slot0: card left a timer armed for tick 5000: its detach op cancels every timer it owns (slot.h)` |
| after which a request was left | `slot0: card left a request waiting on its drive card.a: its detach op cancels them (uam_media_cancel, media.h)` |

The last two are errors in the log, not refusals: the change is made. `uam-run`, exit 2:

| What | Line |
|---|---|
| `--plug` of no occupant | `uam-run: --plug slot0=nix@1: nix is not one of slot0's occupants (card, card2)` |
| `--plug` without a tick | `uam-run: bad --plug 'slot0=card': SLOT=OCCUPANT@TICK, or SLOT=@TICK to take out what is in` |
| `--medium` of no drive | `uam-run: --medium disk0.b=red@1: machine main has no drive disk0.b (disk0.a)` |
| an unknown mode | `floppy-mode=xx: volatile, rw or ro` |
| recording over a store written through | `recorder /recorder: the store /floppy (blockdev-file), taken by main/fdc, writes through to its host file: a replay would start from what the recording left there; open it volatile (the default)` |
| fuzzing over one | `fit: main (machine) and the fuzz harness: the store /floppy (blockdev-file), taken by main/fdc, writes through to its host file, which a snapshot restore does not undo: open it volatile (the default)` |
| a replay on another image | `the store /floppy's image differs from the log's (digest 0x..., the log's 0x...)` |

What a replay refuses of links is in [`record.md`](record.md#refusals-and-exit-codes).

## Limits

By design:

- every occupant and medium is known before sealing;
- one controller a bus: no arbitration, no target that stretches the clock, no guest that drives
  the lines bit by bit;
- a remote window or a slot is no occupant; a CPU is none (the calls take a device);
- the base has no partitions, geometry or erase blocks;
- a timer a parked device left in memory it allocated itself is not found.

Deferred until something needs it (`REDESIGN.md` 25.17 has the rule that reopens each): devices
built when they are plugged in; several I2C controllers; bit-banged buses; PCI hot-plug; AHCI, NVMe
and IDE on the base; recording a run whose writes are kept; a change as a fuzz input of ember's own;
parts for the buses, SD, USB and raw NAND; the image's digest in a snapshot.

## API map

| Header | What |
|---|---|
| `uam/slot.h` | building: `uam_slot_add`, `_occupant`, `_initial`, `_map`, `_region`, `_line_out`, `_line_in`, `_line_to`, `_port`, `_port_to`; changes: `uam_slot_request`, `uam_slot_change`; looking: `uam_slot_now`, `_pending`, `_asked`, `_noccupants`, `_occupant_at`, `_find`, `uam_device_slot`, `uam_slot_device`; `uam_machine_add_slot_observer` |
| `uam/brick.h` | the `detach` op |
| `uam/i2c.h` | `uam_i2c_bus_create`; a target: `uam_port_i2c_ops`, `uam_port_offer_i2c_target`; a controller: `uam_port_need_i2c_bus`, `uam_i2c_start`, `_write`, `_read`, `_stop`; `uam_machine_add_i2c_observer` |
| `uam/spi.h` | `uam_spi_bus_create`; `uam_port_spi_ops`, `uam_port_offer_spi_target`; `uam_port_need_spi_bus`, `uam_spi_transfer`; `uam_machine_add_spi_observer` |
| `uam/media.h` | `uam_media_init`, `_set_latency`, `_declare`; `_read`, `_write`, `_cancel`, `_waiting`; `_request`, `_change`; `_save`, `_restore`; `_now`, `_name`, `_count`, `_at`, `_find`, `_pending`, `_asked`; `uam_machine_next_media`, `uam_machine_find_media` |
| `uam/blockdev.h` | `uam_blockdev_open_file`, `uam_blockdev_create_memory`, `UAM_BLK_READONLY`, `UAM_BLK_WRITE_THROUGH`, `uam_blockdev_identity` |
| `uam/boards.h` | `uam_board_open_disk` (`-o KEY=PATH`, `-o KEY-mode=`) |
| `uam/dev/fdc.h`, `uam/dev/cfi_flash.h` | `uam_fdc_declare`, `uam_fdc_drive`; `uam_cfi_flash_set_store` |

Sources: `src/machine/slot.c`, `change.c` (a change, by the run or from outside), `positions.c`
(what the two buses share), `i2c.c`, `spi.c`, `media.c`, `src/host/blockdev_file.c`,
`src/runner/plug.c`. Worked devices: `tests/boards/card.c`, `i2c_dev.c`, `spi_dev.c`, `disk.c`
(`uam-test-run -b rv32-test -o slot=1`, `i2c=1`, `spi=1`, `disk=1`) and the examples of the
`ember-dev-build` skill. Tests: `tests/unit/test_slot.c`, `test_i2c.c`, `test_spi.c`,
`test_media.c`; `tests/runner/slot-run.sh`, `i2c-run.sh`, `spi-run.sh`, `disk-run.sh`,
`floppy-run.py`, `store-run.py`.

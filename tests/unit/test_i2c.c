/*
 * test_i2c.c - The I2C bus (uam/i2c.h, REDESIGN 25.4), without a guest: every call against
 * scripted targets that note what reaches them (who is offered a start, who is selected, a
 * repeated start, a direction the start did not give, a byte refused, nobody at an address,
 * two targets at one, an address of 10 bits, 64 positions); a slot at a position changed in
 * the middle of a transaction, by taking out, by an exchange and by one that comes back; the
 * bus itself in a slot; resets, those of domains that hold the bus or a target alone among
 * them; what is refused, each with its line; the observer; what the monitor shows; snapshots
 * inside a transaction restored over other states, into a fresh machine, across a change of
 * the slot and partially, refused by a bus of another size.
 * Then the test devices (boards/i2c_dev.h): the controller's time, interrupt and commands, the
 * memory's rules, a command under way in a snapshot taken at every tick of a transaction.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/i2c.h"
#include "uam/isa/riscv.h"
#include "uam/port.h"
#include "uam/slot.h"
#include "uam/snapshot.h"

#include "../boards/i2c_dev.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

static const char *log_release(void)
{
    static char buf[16384];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* ---- the targets and the controller ------------------------------------------------------ */

/* What reached the targets, in order. */
static char events[4096];

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    size_t n = strlen(events);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(events + n, sizeof(events) - n, fmt, ap);
    va_end(ap);
}

/* The events since the last look are exactly `want`. */
#define SAW(want, ...) do {                                                \
        CHECK(!strcmp(events, want), __VA_ARGS__);                         \
        if (strcmp(events, want))                                          \
            fprintf(stderr, "    saw \"%s\", want \"%s\"\n", events, want); \
        events[0] = 0;                                                     \
    } while (0)

/* A target that notes every call: address `addr`, acknowledges `acks` bytes of a transaction,
 * sends `sends` + the bytes sent since the start. With `ten`, an address of 10 bits. */
typedef struct target {
    uam_device dev;
    uint8_t    addr, sends;
    uint32_t   acks, n;
    int        ten;             /* 10-bit: the second byte that is its own (-1: 7 bits) */
} target;

static target *target_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), target, dev); }
static const char *tn(const target *t) { return t->dev.brick.name; }

static bool t_start(void *ctx, uint8_t addr, bool read)
{
    target *t = ctx;
    const bool mine = addr == t->addr;
    note("%s:S%02x%c%d;", tn(t), addr, read ? 'r' : 'w', mine);
    t->n = 0;
    return mine;
}
static bool t_write(void *ctx, uint8_t byte)
{
    target *t = ctx;
    const bool ack = t->ten >= 0 && !t->n ? byte == t->ten : t->n < t->acks;
    t->n++;
    note("%s:W%02x%c;", tn(t), byte, ack ? 'a' : 'n');
    return ack;
}
static uint8_t t_read(void *ctx, bool ack)
{
    target *t = ctx;
    note("%s:R%c;", tn(t), ack ? 'a' : 'n');
    return (uint8_t)(t->sends + t->n++);
}
static void t_stop(void *ctx) { note("%s:P;", tn(ctx)); }

static const uam_port_i2c_ops t_calls = {
    .start = t_start, .write = t_write, .read = t_read, .stop = t_stop,
};

static void t_reset(uam_brick *b, uam_reset_kind kind) { (void)kind; target_of(b)->n = 0; }
static void t_detach(uam_brick *b)
{
    target_of(b)->n = 0;
    note("%s:D;", tn(target_of(b)));
}
static void t_save(uam_brick *b, uam_state_writer *w) { uam_state_put_u32(w, target_of(b)->n); }
static void t_restore(uam_brick *b, uam_state_reader *r) { target_of(b)->n = uam_state_get_u32(r); }

static const uam_device_ops t_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-target", .reset = t_reset, .save = t_save,
               .restore = t_restore, .detach = t_detach },
};

static target *target_new(uam_machine *m, const char *name, uint8_t addr, uint32_t acks,
                          uint8_t sends)
{
    target *t = uam_device_new(m, name, sizeof(*t), &t_ops);
    if (!t)
        exit(1);
    t->addr = addr;
    t->acks = acks;
    t->sends = sends;
    t->ten = -1;
    uam_port_offer_i2c_target(&t->dev.brick, "i2c", &t_calls, t);
    return t;
}

/* The controller: the test's own hand on the bus. */
typedef struct hand {
    uam_device       dev;
    uam_port_i2c_ref bus;
} hand;

static const uam_device_ops hand_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-hand", .flags = UAM_BRICK_STATELESS },
};

static hand *hand_new(uam_machine *m, const char *name, unsigned flags)
{
    hand *h = uam_device_new(m, name, sizeof(*h), &hand_ops);
    if (!h)
        exit(1);
    uam_port_need_i2c_bus(&h->dev.brick, "bus", &h->bus, flags);
    return h;
}

/* A machine whose hart spins (`j .`). */
static uam_machine *machine(uam_world *w, const char *name)
{
    static const uint8_t spin[4] = { 0x6f, 0, 0, 0 };
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_rom(uam_machine_space(m), "rom", 0x80000000u, 0x1000, spin, 4) != UAM_OK)
        exit(1);
    uam_machine_set_reset_pc(m, 0x80000000u);
    return m;
}

static bool join(uam_machine *m, const char *need, const char *offer)
{
    return uam_port_join_named(m, need, offer) == UAM_OK;
}

/* A bus "i2c0" of 5 positions: a (0x10) at t0, a slot with b and c (0x11 both) at t1, d
 * (0x10) at t3; t2 and t4 open. */
typedef struct rig {
    uam_world   *w;
    uam_machine *m;
    uam_device  *bus;
    hand        *h;
    target      *a, *b, *c, *d;
    uam_slot    *s;
} rig;

static rig rig_add(uam_world *w, const char *name, unsigned positions, unsigned in)
{
    rig r = { .w = w, .m = machine(w, name) };
    r.bus = uam_i2c_bus_create(r.m, "i2c0", positions);
    r.h = hand_new(r.m, "hand", UAM_PORT_REQUIRED);
    r.a = target_new(r.m, "a", 0x10, 2, 0x5F);
    r.b = target_new(r.m, "b", 0x11, 9, 0x20);
    r.c = target_new(r.m, "c", 0x11, 9, 0x40);
    r.d = target_new(r.m, "d", 0x10, 3, 0x3E);
    r.s = uam_slot_add(r.m, "slot0");
    CHECK(r.bus && r.s && uam_slot_port(r.s, "i2c", &uam_port_i2c_target, true) == UAM_OK
          && uam_slot_occupant(r.s, &r.b->dev) == UAM_OK
          && uam_slot_occupant(r.s, &r.c->dev) == UAM_OK
          && uam_slot_port_to(r.s, "i2c", &r.b->dev, "i2c") == UAM_OK
          && uam_slot_port_to(r.s, "i2c", &r.c->dev, "i2c") == UAM_OK, "a slot");
    if (in)
        CHECK(uam_slot_initial(r.s, in == 1 ? &r.b->dev : &r.c->dev) == UAM_OK, "one in");
    CHECK(join(r.m, "hand:bus", "i2c0:bus") && join(r.m, "i2c0:t0", "a:i2c")
          && join(r.m, "i2c0:t1", "slot0:i2c") && join(r.m, "i2c0:t3", "d:i2c"), "joined");
    return r;
}

static rig rig_new(void)
{
    rig r = rig_add(uam_world_new(), "main", 5, 1);
    tm_sealed(r.m);
    events[0] = 0;
    return r;
}

/* What is in the slot from the next tick on. */
static void change(const rig *r, uam_device *dev)
{
    uam_slot_request(r->s, dev, 0);
    uam_machine_run(r->m, 4);
    CHECK(uam_slot_now(r->s) == dev, "the slot changed");
}

/* ---- the calls ---------------------------------------------------------------------------- */

static void test_calls(void)
{
    rig r = rig_new();
    const uam_port_i2c_ref *b = &r.h->bus;

    /* No transaction. */
    CHECK(!uam_i2c_write(b, 1) && uam_i2c_read(b, true) == 0xFF, "nothing is started");
    uam_i2c_stop(b);
    SAW("", "nobody is told");

    /* Every target is offered the start, in the positions' order; the one that acknowledged
     * hears the rest alone. */
    CHECK(uam_i2c_start(b, 0x11, false), "b answers");
    SAW("a:S11w0;b:S11w1;d:S11w0;", "the start");
    CHECK(uam_i2c_write(b, 0x42) && uam_i2c_write(b, 0x43), "b takes them");
    uam_i2c_stop(b);
    SAW("b:W42a;b:W43a;b:P;", "b alone");
    CHECK(!uam_i2c_write(b, 0x44) && uam_i2c_read(b, false) == 0xFF, "it is over");
    uam_i2c_stop(b);
    SAW("", "nobody after the stop");

    /* A repeated start: no stop in between; the first is let go of where the address is
     * another's. */
    CHECK(uam_i2c_start(b, 0x11, false) && uam_i2c_write(b, 7) && uam_i2c_start(b, 0x11, true),
          "a repeated start");
    CHECK(uam_i2c_read(b, true) == 0x20 && uam_i2c_read(b, false) == 0x21, "b's bytes");
    CHECK(uam_i2c_start(b, 0x10, false) && uam_i2c_write(b, 9), "on to another address");
    uam_i2c_stop(b);
    SAW("a:S11w0;b:S11w1;d:S11w0;b:W07a;a:S11r0;b:S11r1;d:S11r0;b:Ra;b:Rn;"
        "a:S10w1;b:S10w0;d:S10w1;a:W09a;d:W09a;a:P;d:P;", "repeated starts");

    /* The direction is the start's. */
    CHECK(uam_i2c_start(b, 0x11, true) && !uam_i2c_write(b, 1) && uam_i2c_read(b, false) == 0x20,
          "a write while reading");
    CHECK(uam_i2c_start(b, 0x11, false) && uam_i2c_read(b, true) == 0xFF && uam_i2c_write(b, 1),
          "a read while writing");
    uam_i2c_stop(b);
    SAW("a:S11r0;b:S11r1;d:S11r0;b:Rn;a:S11w0;b:S11w1;d:S11w0;b:W01a;b:P;", "neither got there");

    /* Two at one address: an acknowledge is either's, a byte the AND; a (2 bytes) refuses the
     * third, d the fourth, and both hear on. */
    CHECK(uam_i2c_start(b, 0x10, false), "both answer");
    CHECK(uam_i2c_write(b, 1) && uam_i2c_write(b, 2) && uam_i2c_write(b, 3)
          && !uam_i2c_write(b, 4) && !uam_i2c_write(b, 5), "acknowledged while one does");
    events[0] = 0;
    CHECK(uam_i2c_start(b, 0x10, true) && uam_i2c_read(b, true) == (0x5F & 0x3E)
          && uam_i2c_read(b, false) == (0x60 & 0x3F), "the AND");
    uam_i2c_stop(b);
    SAW("a:S10r1;b:S10r0;d:S10r1;a:Ra;d:Ra;a:Rn;d:Rn;a:P;d:P;", "both send, both stop");

    /* Nobody there. */
    CHECK(!uam_i2c_start(b, 0x33, false) && !uam_i2c_write(b, 1), "no such address");
    CHECK(!uam_i2c_start(b, 0x33, true) && uam_i2c_read(b, false) == 0xFF, "nor to read");
    CHECK(uam_i2c_start(b, 0x11, false) && !uam_i2c_start(b, 0x33, false) && !uam_i2c_write(b, 1),
          "a start nobody answers ends the one before");
    events[0] = 0;
    uam_i2c_stop(b);
    SAW("", "nobody to stop");

    /* 7 bits are passed on. */
    CHECK(uam_i2c_start(b, 0x91, false), "0x91 is 0x11");
    uam_i2c_stop(b);
    uam_world_free(r.w);

    /* An address of 10 bits is the target's: the prefix 11110xx in the start, the rest in the
     * first byte. And the last of 64 positions, the others open. */
    uam_world *w = uam_world_new();
    uam_machine *m = machine(w, "main");
    CHECK(uam_i2c_bus_create(m, "i2c0", UAM_I2C_POSITIONS_MAX), "64 positions");
    hand *h = hand_new(m, "hand", 0);
    target *t = target_new(m, "ten", 0x79, 9, 0);
    t->ten = 0x34;
    CHECK(join(m, "hand:bus", "i2c0:bus") && join(m, "i2c0:t63", "ten:i2c"), "joined");
    tm_sealed(m);
    CHECK(uam_i2c_start(&h->bus, 0x79, false) && uam_i2c_write(&h->bus, 0x34)
          && uam_i2c_write(&h->bus, 1), "address 0x134");
    CHECK(uam_i2c_start(&h->bus, 0x79, false) && !uam_i2c_write(&h->bus, 0x35), "not 0x135");
    uam_world_free(w);
}

/* ---- a slot at a position -------------------------------------------------------------------- */

static void test_slot(void)
{
    rig r = rig_new();
    const uam_port_i2c_ref *b = &r.h->bus;

    /* Taken out in the middle: its detach op, no stop; nobody hears the rest. */
    CHECK(uam_i2c_start(b, 0x11, false) && uam_i2c_write(b, 1), "under way");
    events[0] = 0;
    change(&r, NULL);
    CHECK(!uam_i2c_write(b, 2) && uam_i2c_read(b, true) == 0xFF, "nobody");
    uam_i2c_stop(b);
    SAW("b:D;", "taken out");
    CHECK(!uam_i2c_start(b, 0x11, false), "an empty slot");
    SAW("a:S11w0;d:S11w0;", "not offered");

    /* Put in while a transaction is under way elsewhere: it hears nothing until a start. */
    CHECK(uam_i2c_start(b, 0x10, false), "a and d");
    events[0] = 0;
    change(&r, &r.c->dev);
    CHECK(uam_i2c_write(b, 5), "a and d go on");
    SAW("a:W05a;d:W05a;", "not the one that came");
    CHECK(uam_i2c_start(b, 0x11, true) && uam_i2c_read(b, true) == 0x40, "c answers now");

    /* Exchanged for one of the same address, at one tick. */
    events[0] = 0;
    change(&r, &r.b->dev);
    CHECK(uam_i2c_read(b, true) == 0xFF, "b did not answer that start");
    uam_i2c_stop(b);
    SAW("c:D;", "an exchange");

    /* Out and in again between two bytes: the same target, no longer selected. */
    CHECK(uam_i2c_start(b, 0x11, false) && uam_i2c_write(b, 1), "under way");
    events[0] = 0;
    change(&r, NULL);
    change(&r, &r.b->dev);
    CHECK(!uam_i2c_write(b, 2), "it came back as reset");
    uam_i2c_stop(b);
    SAW("b:D;", "it hears no byte and no stop");
    CHECK(uam_i2c_start(b, 0x11, false) && uam_i2c_write(b, 2), "the next start finds it");

    /* A request for what is in already is no change. */
    events[0] = 0;
    change(&r, &r.b->dev);
    CHECK(uam_i2c_write(b, 3), "still selected");
    SAW("b:W03a;", "no change");
    uam_world_free(r.w);

    /* Two targets selected, one of them in a slot: the other goes on. */
    r = rig_new();
    b = &r.h->bus;
    r.b->addr = 0x10;
    CHECK(uam_i2c_start(b, 0x10, false), "three answer");
    events[0] = 0;
    change(&r, &r.c->dev);
    CHECK(uam_i2c_write(b, 1), "two go on");
    uam_i2c_stop(b);
    SAW("b:D;a:W01a;d:W01a;a:P;d:P;", "without the slot's");
    uam_world_free(r.w);
}

/* The bus on a card: an occupant itself, its controller outside the slot. */
static void test_bus_in_slot(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = machine(w, "main");
    uam_device *bus = uam_i2c_bus_create(m, "i2c0", 2);
    hand *h = hand_new(m, "hand", 0);
    target_new(m, "a", 0x10, 9, 0);
    uam_slot *s = uam_slot_add(m, "slot0");
    CHECK(bus && s && uam_slot_port(s, "bus", &uam_port_i2c_bus, true) == UAM_OK
          && uam_slot_occupant(s, bus) == UAM_OK
          && uam_slot_port_to(s, "bus", bus, "bus") == UAM_OK
          && uam_slot_initial(s, bus) == UAM_OK && join(m, "hand:bus", "slot0:bus")
          && join(m, "i2c0:t1", "a:i2c"), "a bus in a slot");
    tm_sealed(m);
    CHECK(uam_i2c_start(&h->bus, 0x10, false) && uam_i2c_write(&h->bus, 1), "in");
    uam_slot_request(s, NULL, 0);
    uam_machine_run(m, 4);
    CHECK(!uam_port_joined(&h->bus.ref), "out");
    uam_slot_request(s, bus, 0);
    uam_machine_run(m, 4);
    CHECK(uam_port_joined(&h->bus.ref) && !uam_i2c_write(&h->bus, 1), "back, at rest");
    CHECK(uam_i2c_start(&h->bus, 0x10, false), "and at work");
    uam_world_free(w);
}

static void test_reset(void)
{
    rig r = rig_new();
    CHECK(uam_i2c_start(&r.h->bus, 0x11, false), "under way");
    events[0] = 0;
    uam_machine_reset(r.m, 0x80000000u);
    CHECK(!uam_i2c_write(&r.h->bus, 1), "a reset ends it");
    uam_i2c_stop(&r.h->bus);
    SAW("", "without a word to the target");
    uam_world_free(r.w);

    /* A domain that holds the bus and not its targets touches nothing else: they are told
     * nothing until the next start, which they all see. One that holds a target alone leaves it
     * selected. */
    r = rig_add(uam_world_new(), "main", 5, 1);
    const uam_port_i2c_ref *b = &r.h->bus;
    uam_brick *bus = uam_reset_domain(r.m, "busdom", NULL), *tgt = uam_reset_domain(r.m, "tdom", NULL);
    CHECK(uam_reset_domain_add(bus, &r.bus->brick) == UAM_OK
          && uam_reset_domain_add(tgt, &r.b->dev.brick) == UAM_OK, "two domains");
    tm_sealed(r.m);
    CHECK(uam_i2c_start(b, 0x11, true) && uam_i2c_read(b, true) == 0x20, "under way");
    events[0] = 0;
    CHECK(uam_machine_perform_reset(r.m, UAM_RESET_DOMAIN, bus) == UAM_OK, "the bus's reset");
    CHECK(uam_i2c_read(b, true) == 0xFF && !uam_i2c_write(b, 1), "the transaction is over");
    uam_i2c_stop(b);
    SAW("", "the target is told nothing");
    CHECK(r.b->n == 1, "and keeps what it had under way");
    CHECK(uam_i2c_start(b, 0x11, true) && uam_i2c_read(b, true) == 0x20
          && uam_i2c_read(b, true) == 0x21, "until the next start");
    events[0] = 0;
    CHECK(uam_machine_perform_reset(r.m, UAM_RESET_DOMAIN, tgt) == UAM_OK, "a target's reset");
    CHECK(uam_i2c_read(b, true) == 0x20, "it is selected still, and has forgotten");
    SAW("b:Ra;", "untold");
    uam_world_free(r.w);
}

/* ---- refusals ----------------------------------------------------------------------------------- */

#define REFUSED(expr, line) do {                                              \
        log_capture();                                                        \
        const bool done_ = (expr);                                            \
        const char *log_ = log_release();                                     \
        CHECK(!done_ && strstr(log_, line), "%s: wanted \"%s\", logged:\n%s", \
              #expr, line, log_);                                             \
    } while (0)

static void refuse_seal(const rig *r, const char *line)
{
    REFUSED(uam_world_seal(r->w) == UAM_OK, line);
    uam_world_free(r->w);
}

static void test_refusals(void)
{
    rig r = rig_add(uam_world_new(), "main", 5, 1);
    REFUSED(uam_i2c_bus_create(r.m, "x", 0), "creating I2C bus \"x\": 0 positions: from 1 to 64");
    REFUSED(uam_i2c_bus_create(r.m, "x", 65), "creating I2C bus \"x\": 65 positions: from 1 to 64");
    REFUSED(uam_i2c_bus_create(r.m, "i2c0", 1), "\"i2c0\"");
    REFUSED(join(r.m, "i2c0:t5", "a:i2c"), "has no port \"t5\"");
    hand_new(r.m, "hand2", 0);
    CHECK(join(r.m, "hand2:bus", "i2c0:bus"), "recorded");
    refuse_seal(&r, "fit: main/hand2:bus and main/i2c0:bus: the offering end is joined twice "
                "(also from main/hand:bus); its type, i2c-bus, takes one need");

    r = rig_add(uam_world_new(), "main", 5, 1);
    CHECK(join(r.m, "i2c0:t2", "a:i2c"), "recorded");
    refuse_seal(&r, "fit: main/i2c0:t2 and main/a:i2c: the offering end is joined twice (also from "
                "main/i2c0:t0); its type, i2c-target, takes one need");

    r = rig_add(uam_world_new(), "main", 5, 1);
    CHECK(uam_i2c_bus_create(r.m, "i2c1", 1) && join(r.m, "i2c0:t2", "i2c1:bus"), "recorded");
    refuse_seal(&r, "the ends are of unlike types (i2c-target and i2c-bus)");

    r = rig_add(uam_world_new(), "main", 5, 1);
    hand_new(r.m, "hand2", UAM_PORT_REQUIRED);
    refuse_seal(&r, "a required i2c-bus port is left open");
}

/* ---- tools --------------------------------------------------------------------------------------- */

static uint64_t told_n;
static uam_i2c_event told[16];

static void on_event(void *ctx, uam_device *bus, const uam_i2c_event *e)
{
    CHECK(bus == ctx, "the bus");
    if (told_n < 16)
        told[told_n] = *e;
    told_n++;
}

static void test_observer(void)
{
    rig r = rig_new();
    const uam_port_i2c_ref *b = &r.h->bus;
    const int id = uam_machine_add_i2c_observer(r.m, on_event, r.bus);
    CHECK(id >= 0 && uam_machine_add_i2c_observer(r.m, NULL, NULL) < 0
          && uam_machine_add_i2c_observer(NULL, on_event, NULL) < 0, "an observer");
    uam_i2c_start(b, 0x90, false);
    uam_i2c_write(b, 1);
    uam_i2c_write(b, 2);
    uam_i2c_write(b, 3);
    uam_i2c_start(b, 0x11, true);
    uam_i2c_read(b, true);
    uam_i2c_stop(b);
    uam_i2c_start(b, 0x33, false);
    static const uam_i2c_event want[8] = {
        { UAM_I2C_START, 0x10, 0, false, true, 9 }, { UAM_I2C_WRITE, 0, 1, false, true, 9 },
        { UAM_I2C_WRITE, 0, 2, false, true, 9 }, { UAM_I2C_WRITE, 0, 3, false, true, 8 },
        { UAM_I2C_START, 0x11, 0, true, true, 2 }, { UAM_I2C_READ, 0, 0x20, false, true, 2 },
        { UAM_I2C_STOP, 0, 0, false, false, 2 }, { UAM_I2C_START, 0x33, 0, false, false, 0 },
    };
    CHECK(told_n == 8, "%u events", (unsigned)told_n);
    for (unsigned i = 0; i < 8; i++)
        CHECK(told[i].kind == want[i].kind && told[i].addr == want[i].addr
              && told[i].byte == want[i].byte && told[i].read == want[i].read
              && told[i].ack == want[i].ack && told[i].answered == want[i].answered,
              "event %u: answered 0x%llx", i, (unsigned long long)told[i].answered);
    uam_machine_remove_i2c_observer(r.m, id);
    uam_i2c_stop(b);
    CHECK(told_n == 8, "removed");
    uam_world_free(r.w);
}

static void on_line(void *ctx, const char *text)
{
    (void)ctx;
    note("%s|", text);
}

static void test_describe(void)
{
    rig r = rig_new();
    const uam_brick_type *t = r.bus->brick.type;
    t->describe(&r.bus->brick, on_line, NULL);
    SAW("no transaction|t0: a:i2c|t1: slot0:i2c|t3: d:i2c|", "at rest");
    uam_i2c_start(&r.h->bus, 0x11, true);
    events[0] = 0;
    t->describe(&r.bus->brick, on_line, NULL);
    SAW("a transaction, reading|t0: a:i2c|t1: slot0:i2c, selected|t3: d:i2c|", "b selected");
    change(&r, NULL);
    events[0] = 0;
    t->describe(&r.bus->brick, on_line, NULL);
    SAW("no transaction|t0: a:i2c|t1: slot0:i2c (empty)|t3: d:i2c|", "taken out");
    uam_world_free(r.w);
}

/* ---- snapshots -------------------------------------------------------------------------------------- */

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

/* The rest of a transaction of b's writing, after its first byte. */
static void finish_b(const rig *r, const char *when)
{
    events[0] = 0;
    CHECK(uam_i2c_write(&r->h->bus, 8), "%s: b goes on", when);
    CHECK(uam_i2c_start(&r->h->bus, 0x11, true) && uam_i2c_read(&r->h->bus, false) == 0x20,
          "%s: and reads", when);
    uam_i2c_stop(&r->h->bus);
    SAW("b:W08a;a:S11r0;b:S11r1;d:S11r0;b:Rn;b:P;", "%s", when);
}

static void test_snapshot(void)
{
    rig r = rig_new();
    const uam_port_i2c_ref *b = &r.h->bus;
    const uint64_t rest = digest(r.m);
    uam_i2c_start(b, 0x11, false);
    CHECK(digest(r.m) != rest, "a transaction is state");
    uam_i2c_write(b, 7);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "a snapshot inside a transaction");
    const uint64_t at = uam_snapshot_digest(s);
    finish_b(&r, "the run itself");
    for (unsigned k = 0; k < 5; k++) {   /* restored over: at rest, another's, reading, a change
                                          * of the slot, an empty slot */
        if (k == 1)
            uam_i2c_start(b, 0x10, false);
        if (k == 2)
            uam_i2c_start(b, 0x11, true);
        if (k == 3)
            change(&r, &r.c->dev);
        if (k == 4)
            change(&r, NULL);
        CHECK(uam_snapshot_restore(r.m, s) == UAM_OK && digest(r.m) == at, "%u: restored", k);
        CHECK(uam_slot_now(r.s) == &r.b->dev, "%u: b is in", k);
        finish_b(&r, "restored");
    }
    /* Into another machine, whose slot is as at power-on; and back at rest over a
     * transaction. */
    rig f = rig_new();
    uam_snapshot *f0 = NULL;
    CHECK(uam_snapshot_take(f.m, &f0) == UAM_OK, "at rest");
    CHECK(uam_snapshot_restore(f.m, s) == UAM_OK && digest(f.m) == at, "into a fresh machine");
    finish_b(&f, "in a fresh machine");
    uam_i2c_start(&f.h->bus, 0x11, false);
    CHECK(uam_snapshot_restore(f.m, f0) == UAM_OK && !uam_i2c_write(&f.h->bus, 1), "at rest again");
    uam_snapshot_free(f0);
    uam_world_free(f.w);

    f = rig_add(uam_world_new(), "main", 6, 1);
    tm_sealed(f.m);
    log_capture();
    const uam_status st = uam_snapshot_restore(f.m, s);
    const char *log = log_release();
    CHECK(st != UAM_OK && (strstr(log, "positions") || strstr(uam_snapshot_error(), "positions")),
          "another size: %s, %s, logged:\n%s", uam_status_str(st), uam_snapshot_error(), log);
    uam_world_free(f.w);
    uam_snapshot_free(s);
    uam_world_free(r.w);
}

/* ---- the test devices ----------------------------------------------------------------------------------- */

#define CTL 0x10000000u

typedef struct devs {
    uam_world   *w;
    uam_machine *m;
    uam_slot    *s;
    uam_device  *ctl, *mem[4];
    unsigned     irqs;
} devs;

static unsigned irqs;
static void on_irq(void *ctx, unsigned k, int level)
{
    (void)ctx;
    (void)k;
    irqs += level != 0;
}

static devs devs_add(uam_world *w, const char *name)
{
    devs d = { .w = w, .m = machine(w, name) };
    d.s = test_i2c_add(d.m);
    CHECK(d.s && tm_receiver(d.m, "rcv", on_irq, NULL, 1)
          && uam_wire_named(d.m, "i2cctl:irq", "rcv:in0") == UAM_OK, "a bus, its devices");
    d.ctl = uam_brick_device(uam_machine_find(d.m, "i2cctl"));
    static const char *const n[4] = { "mem0", "mem1", "mem2", "mem3" };
    for (unsigned i = 0; i < 4; i++)
        d.mem[i] = uam_brick_device(uam_machine_find(d.m, n[i]));
    CHECK(uam_space_map_device(uam_machine_space(d.m), d.ctl, CTL, TEST_I2CCTL_SIZE, NULL)
          == UAM_OK, "mapped");
    return d;
}

static void wr(const devs *d, uint32_t off, uint32_t v)
{
    CHECK(uam_bus_write(uam_machine_bus(d->m), CTL + off, 4, UAM_ACC_LE, v) == UAM_OK, "write");
}
static uint32_t rd(const devs *d, uint32_t off)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(d->m), CTL + off, 4, UAM_ACC_LE, &v) == UAM_OK, "read");
    return (uint32_t)v;
}
/* A command at once (TIME 0); whether it was acknowledged. */
static bool cmd(const devs *d, uint32_t c)
{
    wr(d, TEST_I2CCTL_CMD, c);
    return !(rd(d, TEST_I2CCTL_STATUS) & TEST_I2C_NACK);
}
static bool start(const devs *d, uint32_t addr, bool read)
{
    wr(d, TEST_I2CCTL_ADDR, addr | (uint32_t)read << 7);
    return cmd(d, TEST_I2C_START);
}
static bool put(const devs *d, uint32_t v)
{
    wr(d, TEST_I2CCTL_DATA, v);
    return cmd(d, TEST_I2C_WRITE);
}
static uint32_t get(const devs *d, bool last)
{
    cmd(d, TEST_I2C_READ | (last ? TEST_I2C_LAST : 0));
    return rd(d, TEST_I2CCTL_DATA);
}

static void test_devices(void)
{
    devs d = devs_add(uam_world_new(), "main");
    tm_sealed(d.m);
    wr(&d, TEST_I2CCTL_TIME, 0);
    uint8_t *m1 = test_i2cmem_bytes(d.mem[1]), *m2 = test_i2cmem_bytes(d.mem[2]);
    CHECK(m1[3] == 0x11 + 21 && m2[3] == 0x22 + 21, "the first contents");
    CHECK(start(&d, 0x51, false) && put(&d, 0xEE) && put(&d, 1) && put(&d, 2) && !put(&d, 3)
          && !put(&d, 4), "up to the read-only bytes");
    CHECK(m1[0xEE] == 1 && m1[0xEF] == 2 && m1[0xF0] == (uint8_t)(0x11 + 7 * 0xF0), "stored");
    CHECK(start(&d, 0x51, false) && put(&d, 0xFF) && start(&d, 0x51, true)
          && get(&d, false) == m1[0xFF] && get(&d, true) == m1[0] && get(&d, false) == 0xFF,
          "the pointer wraps; nothing after the last byte");
    CHECK(start(&d, 0x51, true) && get(&d, true) == m1[1], "a read goes on from the pointer");
    cmd(&d, TEST_I2C_STOP);
    CHECK(start(&d, 0x50, false) && put(&d, 5) && put(&d, 0xC3) && start(&d, 0x50, false)
          && put(&d, 4) && start(&d, 0x50, true) && get(&d, false) == ((0x80 + 28) & 0x7F)
          && get(&d, true) == 0xC3, "the pair at 0x50");
    uam_slot_request(d.s, d.mem[2], 0);
    uam_machine_run(d.m, 4);
    CHECK(start(&d, 0x51, false) && put(&d, 9) && put(&d, 0x99) && m2[9] == 0x99 && m1[9] != 0x99,
          "mem2 is in");
    uam_machine_reset(d.m, 0x80000000u);
    CHECK(m2[9] == 0x99 && m1[0xEE] == 1 && rd(&d, TEST_I2CCTL_TIME) == 100, "a reset");

    /* Time, interrupt, busy. */
    wr(&d, TEST_I2CCTL_TIME, 50);
    wr(&d, TEST_I2CCTL_CTRL, 1);
    irqs = 0;
    wr(&d, TEST_I2CCTL_ADDR, 0x23);
    wr(&d, TEST_I2CCTL_CMD, TEST_I2C_START);
    wr(&d, TEST_I2CCTL_CMD, TEST_I2C_STOP);
    CHECK(rd(&d, TEST_I2CCTL_STATUS) == TEST_I2C_BUSY && rd(&d, TEST_I2CCTL_CMD) == TEST_I2C_START,
          "a command runs, another is ignored");
    uam_machine_run(d.m, 48);
    CHECK(rd(&d, TEST_I2CCTL_STATUS) == TEST_I2C_BUSY && !irqs, "not yet");
    uam_machine_run(d.m, 4);
    CHECK(rd(&d, TEST_I2CCTL_STATUS) == (TEST_I2C_DONE | TEST_I2C_NACK) && irqs == 1, "done");
    wr(&d, TEST_I2CCTL_STATUS, TEST_I2C_DONE);
    CHECK(rd(&d, TEST_I2CCTL_STATUS) == TEST_I2C_NACK
          && !tm_out(&d.ctl->brick, "irq")->level, "cleared");
    uam_world_free(d.w);
}

/* A transaction in time: pointer, two bytes, a repeated start, two bytes back, a stop, each
 * step a command of 7 ticks; the slot's card leaves and another comes in the middle if
 * `swap`. */
typedef struct script { unsigned step; uint32_t got[2]; } script;

static bool drive(const devs *d, script *s)   /* false: ended */
{
    static const struct { uint32_t addr, data, cmd; } steps[] = {
        { 0x51, 0x20, TEST_I2C_START | TEST_I2C_WRITE }, { 0, 0xA1, TEST_I2C_WRITE },
        { 0, 0xA2, TEST_I2C_WRITE }, { 0x51, 0x20, TEST_I2C_START | TEST_I2C_WRITE },
        { 0xD1, 0, TEST_I2C_START | TEST_I2C_READ },
        { 0, 0, TEST_I2C_READ | TEST_I2C_LAST | TEST_I2C_STOP },
    };
    if (rd(d, TEST_I2CCTL_STATUS) & TEST_I2C_BUSY)
        return true;
    if (s->step > 4 && s->step < 7)
        s->got[s->step - 5] = rd(d, TEST_I2CCTL_DATA);
    if (s->step == 6)
        return false;
    if (steps[s->step].addr)
        wr(d, TEST_I2CCTL_ADDR, steps[s->step].addr);
    wr(d, TEST_I2CCTL_DATA, steps[s->step].data);
    wr(d, TEST_I2CCTL_CMD, steps[s->step].cmd);
    s->step++;
    return true;
}

/* The transaction, a snapshot at every tick of it restored into the machine that ran on and
 * into a fresh one, each to the same end. */
static void test_devices_cut(bool swap)
{
    uint64_t end = 0;
    for (unsigned cut = 0; cut < 60; cut++) {
        devs d = devs_add(uam_world_new(), "main"), f = devs_add(uam_world_new(), "main");
        tm_sealed(d.m);
        tm_sealed(f.m);
        wr(&d, TEST_I2CCTL_TIME, 7);
        if (swap)
            uam_slot_request(d.s, d.mem[2], 18);
        script s = { 0 }, at = { 0 };
        uam_snapshot *snap = NULL;
        for (unsigned pass = 0; pass < 3; pass++) {
            const devs *x = pass == 2 ? &f : &d;
            unsigned t = 0;
            if (pass) {
                CHECK(uam_snapshot_restore(x->m, snap) == UAM_OK, "restored");
                s = at;
                t = cut;
            }
            for (; t < 60; t++) {
                drive(x, &s);
                if (!pass && t == cut) {
                    CHECK(uam_snapshot_take(d.m, &snap) == UAM_OK, "taken");
                    at = s;
                }
                uam_machine_run(x->m, 1);
            }
            const uint64_t e = digest(x->m);
            end = end ? end : e;
            const uint32_t w0 = swap ? 0x22 + 7 * 0x20 : 0xA1, w1 = swap ? 0x22 + 7 * 0x21 : 0xA2;
            CHECK(s.step == 6 && s.got[0] == (w0 & 0xFF) && s.got[1] == (w1 & 0xFF),
                  "cut %u pass %u: %u steps, got %02x %02x", cut, pass, s.step, s.got[0], s.got[1]);
            CHECK(e == end, "cut %u pass %u: another end", cut, pass);
        }
        uam_snapshot_free(snap);
        uam_world_free(d.w);
        uam_world_free(f.w);
    }
}

/* A fuzz harness's restore: of a world, only what changed, inside a transaction. */
static void test_partial(void)
{
    uam_world *w = uam_world_new();
    devs x = devs_add(w, "x"), y = devs_add(w, "y");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    wr(&x, TEST_I2CCTL_TIME, 0);
    CHECK(start(&x, 0x51, false) && put(&x, 0x10) && put(&x, 1), "under way in x");
    wr(&x, TEST_I2CCTL_TIME, 6);
    wr(&x, TEST_I2CCTL_DATA, 2);
    wr(&x, TEST_I2CCTL_CMD, TEST_I2C_WRITE);
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a world snapshot");
    const uint64_t at = uam_world_snapshot_digest(ws);
    const uint8_t *m1 = test_i2cmem_bytes(x.mem[1]);
    for (unsigned k = 0; k < 3; k++) {
        if (k)
            uam_slot_request(x.s, k == 1 ? NULL : x.mem[2], 0);
        uam_machine_run(x.m, 20);
        CHECK((m1[0x11] == 2) == !k, "%u: the byte arrived, or its target was gone", k);
        unsigned n = 9;
        CHECK(uam_world_snapshot_restore_changed(w, ws, &n) == UAM_OK && n == 1, "restored %u", n);
        uam_world_snapshot *now = NULL;
        CHECK(uam_world_snapshot_take(w, &now) == UAM_OK && uam_world_snapshot_digest(now) == at,
              "%u: the state it was", k);
        uam_world_snapshot_free(now);
        CHECK(uam_world_snapshot_restore(w, ws) == UAM_OK, "the baseline again");
    }
    uam_machine_run(x.m, 20);
    CHECK(m1[0x10] == 1 && m1[0x11] == 2, "and it goes on");
    (void)y;
    uam_world_snapshot_free(ws);
    uam_world_free(w);
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_WARN);
    test_calls();
    test_slot();
    test_bus_in_slot();
    test_reset();
    test_refusals();
    test_observer();
    test_describe();
    test_snapshot();
    test_devices();
    test_devices_cut(false);
    test_devices_cut(true);
    test_partial();
    printf("test_i2c: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

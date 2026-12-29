/*
 * test_spi.c - The SPI bus (uam/spi.h, REDESIGN 25.5), without a guest: transfers and selects
 * against scripted targets that note what reaches them (who is told of a select, who hears a
 * word, none and several selected, the mode, words of 1 to 32 bits and none, a target that
 * takes no selects, 64 positions), the selects driven by the controller's outputs and by
 * another device's pin; a slot at a position changed under a select that is up, by taking out,
 * by an exchange and by one that comes back; the bus itself in a slot; resets of the machine
 * and of domains that hold the bus, a target or a driver alone; a select up before the world is
 * sealed; what is refused, each with its line; the observer; what the monitor shows; snapshots
 * under a select restored over other states, into a fresh machine, across a change of the slot
 * and partially, refused by a bus of another size. Then the test devices (boards/spi_dev.h): the
 * controller's time, interrupt and registers, the memory's rules, a word under way in a
 * snapshot taken at every tick of a frame.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/port.h"
#include "uam/slot.h"
#include "uam/snapshot.h"
#include "uam/spi.h"

#include "../boards/spi_dev.h"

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

/* A target that notes every call and sends `sends` + the words since its select went up. */
typedef struct target {
    uam_device dev;
    uint32_t   sends, n;
} target;

static target *target_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), target, dev); }
static const char *tn(const target *t) { return t->dev.brick.name; }

static void t_select(void *ctx, bool on)
{
    target *t = ctx;
    note("%s:%s;", tn(t), on ? "up" : "down");
    t->n = 0;
}
static uint32_t t_transfer(void *ctx, uint32_t out, unsigned bits, unsigned mode)
{
    target *t = ctx;
    note("%s:%x/%u/%u;", tn(t), out, bits, mode);
    return t->sends + t->n++;
}

static const uam_port_spi_ops t_calls = { .select = t_select, .transfer = t_transfer };
static const uam_port_spi_ops t_deaf  = { .transfer = t_transfer };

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

static target *target_new(uam_machine *m, const char *name, uint32_t sends,
                          const uam_port_spi_ops *ops)
{
    target *t = uam_device_new(m, name, sizeof(*t), &t_ops);
    if (!t)
        exit(1);
    t->sends = sends;
    uam_port_offer_spi_target(&t->dev.brick, "spi", ops, t);
    return t;
}

/* The test's own hand: a controller, or some other device, with pins "p0" to "p3"; a reset
 * lowers them. */
typedef struct hand {
    uam_device       dev;
    uam_port_spi_ref bus;
    uam_signal       p[4];
} hand;

static hand *hand_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), hand, dev); }
static void h_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    for (unsigned k = 0; k < 4; k++)
        uam_signal_set(&hand_of(b)->p[k], 0);
}
static void h_save(uam_brick *b, uam_state_writer *w)
{
    for (unsigned k = 0; k < 4; k++)
        uam_state_put_signal(w, &hand_of(b)->p[k]);
}
static void h_restore(uam_brick *b, uam_state_reader *r)
{
    for (unsigned k = 0; k < 4; k++)
        uam_state_get_signal(r, &hand_of(b)->p[k]);
}
static const uam_device_ops hand_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-hand", .reset = h_reset, .save = h_save,
               .restore = h_restore },
};
/* Pins alone, which no reset touches. */
static const uam_device_ops pins_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-pins", .save = h_save,
               .restore = h_restore },
};

static hand *hand_new(uam_machine *m, const char *name, bool ctl, unsigned flags)
{
    hand *h = uam_device_new(m, name, sizeof(*h), ctl ? &hand_ops : &pins_ops);
    if (!h)
        exit(1);
    uam_line_outs(&h->dev.brick, "p", h->p, 4);
    if (ctl)
        uam_port_need_spi_bus(&h->dev.brick, "bus", &h->bus, flags);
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

static bool wire(uam_machine *m, const char *out, const char *in)
{
    return uam_wire_named(m, out, in) == UAM_OK;
}

/* A bus "spi0" of 5 positions: a at t0, a slot with b and c at t1, d at t3; t2 and t4 open.
 * The controller's pins select 0, 1 and 2, another device's 3; nothing drives select4. */
typedef struct rig {
    uam_world   *w;
    uam_machine *m;
    uam_device  *bus;
    hand        *h, *g;
    target      *a, *b, *c, *d;
    uam_slot    *s;
} rig;

static rig rig_add(uam_world *w, const char *name, unsigned positions, unsigned in)
{
    rig r = { .w = w, .m = machine(w, name) };
    r.bus = uam_spi_bus_create(r.m, "spi0", positions);
    r.h = hand_new(r.m, "hand", true, UAM_PORT_REQUIRED);
    r.g = hand_new(r.m, "pins", false, 0);
    r.a = target_new(r.m, "a", 0x5F, &t_calls);
    r.b = target_new(r.m, "b", 0x20, &t_calls);
    r.c = target_new(r.m, "c", 0x40, &t_calls);
    r.d = target_new(r.m, "d", 0x3E, &t_calls);
    r.s = uam_slot_add(r.m, "slot0");
    CHECK(r.bus && r.s && uam_slot_port(r.s, "spi", &uam_port_spi_target, true) == UAM_OK
          && uam_slot_occupant(r.s, &r.b->dev) == UAM_OK
          && uam_slot_occupant(r.s, &r.c->dev) == UAM_OK
          && uam_slot_port_to(r.s, "spi", &r.b->dev, "spi") == UAM_OK
          && uam_slot_port_to(r.s, "spi", &r.c->dev, "spi") == UAM_OK, "a slot");
    if (in)
        CHECK(uam_slot_initial(r.s, in == 1 ? &r.b->dev : &r.c->dev) == UAM_OK, "one in");
    CHECK(join(r.m, "hand:bus", "spi0:bus") && join(r.m, "spi0:t0", "a:spi")
          && join(r.m, "spi0:t1", "slot0:spi") && join(r.m, "spi0:t3", "d:spi"), "joined");
    CHECK(wire(r.m, "hand:p0", "spi0:select0") && wire(r.m, "hand:p1", "spi0:select1")
          && wire(r.m, "hand:p2", "spi0:select2") && wire(r.m, "pins:p0", "spi0:select3"),
          "wired");
    return r;
}

static rig rig_new(void)
{
    rig r = rig_add(uam_world_new(), "main", 5, 1);
    tm_sealed(r.m);
    events[0] = 0;
    return r;
}

/* Position k's select, whoever drives it. */
static void sel(const rig *r, unsigned k, int on)
{
    uam_signal_set(k == 3 ? &r->g->p[0] : &r->h->p[k], on);
}
static uint32_t xfer(const rig *r, uint32_t out)
{
    return uam_spi_transfer(&r->h->bus, out, 8, 0);
}

/* What is in the slot from the next tick on. */
static void change(const rig *r, uam_device *dev)
{
    uam_slot_request(r->s, dev, 0);
    uam_machine_run(r->m, 4);
    CHECK(uam_slot_now(r->s) == dev, "the slot changed");
}

/* ---- transfers and selects ------------------------------------------------------------------ */

static void test_calls(void)
{
    rig r = rig_new();
    const uam_port_spi_ref *b = &r.h->bus;

    CHECK(xfer(&r, 1) == 0xFF, "nothing is selected");
    SAW("", "nobody hears it");

    /* The one selected alone is told, and hears. */
    sel(&r, 1, 1);
    sel(&r, 1, 1);
    CHECK(xfer(&r, 0x42) == 0x20 && xfer(&r, 0x43) == 0x21, "b's words");
    sel(&r, 1, 0);
    CHECK(xfer(&r, 0x44) == 0xFF, "it is over");
    SAW("b:up;b:42/8/0;b:43/8/0;b:down;", "b alone, told of changes only");

    /* Another device's pin; and two at once: the same sent to both, in the positions' order,
     * the AND back; one let go, the other goes on. */
    sel(&r, 3, 1);
    CHECK(xfer(&r, 5) == 0x3E, "d by its pin");
    sel(&r, 0, 1);
    CHECK(xfer(&r, 6) == (0x5F & 0x3F), "the AND");
    sel(&r, 3, 0);
    CHECK(xfer(&r, 7) == 0x60, "a goes on");
    sel(&r, 0, 0);
    SAW("d:up;d:5/8/0;a:up;a:6/8/0;d:6/8/0;d:down;a:7/8/0;a:down;", "two selected");

    /* An open position. */
    sel(&r, 2, 1);
    CHECK(xfer(&r, 1) == 0xFF, "nobody at t2");
    sel(&r, 0, 1);
    CHECK(xfer(&r, 1) == 0x5F, "it takes nothing from a");
    sel(&r, 2, 0);
    events[0] = 0;

    /* Width and mode: what is above the bits is cut both ways. */
    r.a->sends = 0xFFFFFF00;
    r.a->n = 0;
    CHECK(uam_spi_transfer(b, 0xDEADBEEF, 32, 1) == 0xFFFFFF00
          && uam_spi_transfer(b, 0xDEADBEEF, 12, 2) == 0xF01
          && uam_spi_transfer(b, 0xDEADBEEF, 1, 3) == 0
          && uam_spi_transfer(b, 0xDEADBEEF, 31, 7) == 0x7FFFFF03, "words of any width");
    SAW("a:deadbeef/32/1;a:eef/12/2;a:1/1/3;a:5eadbeef/31/3;", "cut to the bits, a mode of two");
    CHECK(uam_spi_transfer(b, 1, 0, 0) == UINT32_MAX && uam_spi_transfer(b, 1, 33, 0) == UINT32_MAX,
          "no such words");
    SAW("", "they reach nobody");
    sel(&r, 0, 0);
    CHECK(uam_spi_transfer(b, 0, 12, 0) == 0xFFF && uam_spi_transfer(b, 0, 32, 0) == UINT32_MAX,
          "ones, as many as asked for");
    uam_world_free(r.w);

    /* A target that takes no selects, at the last of 64 positions. */
    uam_world *w = uam_world_new();
    uam_machine *m = machine(w, "main");
    CHECK(uam_spi_bus_create(m, "spi0", UAM_SPI_POSITIONS_MAX), "64 positions");
    hand *h = hand_new(m, "hand", true, 0);
    target_new(m, "deaf", 3, &t_deaf);
    CHECK(join(m, "hand:bus", "spi0:bus") && join(m, "spi0:t63", "deaf:spi")
          && wire(m, "hand:p0", "spi0:select63"), "joined");
    tm_sealed(m);
    events[0] = 0;
    CHECK(uam_spi_transfer(&h->bus, 9, 8, 0) == 0xFF, "not selected");
    uam_signal_set(&h->p[0], 1);
    CHECK(uam_spi_transfer(&h->bus, 9, 8, 0) == 3, "selected");
    SAW("deaf:9/8/0;", "the word alone");
    uam_world_free(w);
}

/* ---- a slot at a position -------------------------------------------------------------------- */

static void test_slot(void)
{
    rig r = rig_new();

    /* Taken out under its select: its detach op, no word of the select; nobody hears the
     * rest. */
    sel(&r, 1, 1);
    xfer(&r, 1);
    events[0] = 0;
    change(&r, NULL);
    CHECK(xfer(&r, 2) == 0xFF, "nobody");
    SAW("b:D;", "taken out");

    /* Put in while the select is up: selected as it comes in, and what it hears is the
     * first. */
    change(&r, &r.c->dev);
    CHECK(xfer(&r, 3) == 0x40 && xfer(&r, 4) == 0x41, "c, from its first word");
    sel(&r, 1, 0);
    SAW("c:up;c:3/8/0;c:4/8/0;c:down;", "told before it hears");

    /* The select of an empty slot goes up and down: nobody is told, then or later. */
    change(&r, NULL);
    sel(&r, 1, 1);
    sel(&r, 1, 0);
    change(&r, &r.b->dev);
    CHECK(xfer(&r, 5) == 0xFF, "not selected");
    SAW("c:D;", "put in while the select is down");

    /* Exchanged under the select, at one tick. */
    sel(&r, 1, 1);
    xfer(&r, 1);
    events[0] = 0;
    change(&r, &r.c->dev);
    CHECK(xfer(&r, 2) == 0x40, "c");
    SAW("b:D;c:up;c:2/8/0;", "an exchange");

    /* Out and in again between two words: the same target, begun anew. */
    change(&r, NULL);
    change(&r, &r.c->dev);
    CHECK(xfer(&r, 3) == 0x40, "its first word again");
    SAW("c:D;c:up;c:3/8/0;", "back");

    /* A request for what is in already is no change. */
    change(&r, &r.c->dev);
    CHECK(xfer(&r, 4) == 0x41, "it goes on");
    SAW("c:4/8/0;", "no change");

    /* Another one selected goes on over a change. */
    sel(&r, 0, 1);
    events[0] = 0;
    change(&r, NULL);
    CHECK(xfer(&r, 5) == 0x5F, "a alone");
    SAW("c:D;a:5/8/0;", "without the slot's");
    uam_world_free(r.w);
}

/* The bus on a card: an occupant itself, its controller outside, its select through the slot. */
static void test_bus_in_slot(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = machine(w, "main");
    uam_device *bus = uam_spi_bus_create(m, "spi0", 2);
    hand *h = hand_new(m, "hand", true, 0);
    target_new(m, "a", 0x5F, &t_calls);
    uam_slot *s = uam_slot_add(m, "slot0");
    CHECK(bus && s && uam_slot_port(s, "bus", &uam_port_spi_bus, true) == UAM_OK
          && uam_slot_line_in(s, "cs", 0) == UAM_OK && uam_slot_occupant(s, bus) == UAM_OK
          && uam_slot_port_to(s, "bus", bus, "bus") == UAM_OK
          && uam_slot_line_to(s, "cs", bus, "select1") == UAM_OK
          && uam_slot_initial(s, bus) == UAM_OK && join(m, "hand:bus", "slot0:bus")
          && join(m, "spi0:t1", "a:spi") && wire(m, "hand:p0", "slot0:cs"), "a bus in a slot");
    tm_sealed(m);
    events[0] = 0;
    uam_signal_set(&h->p[0], 1);
    CHECK(uam_spi_transfer(&h->bus, 1, 8, 0) == 0x5F, "in");
    uam_slot_request(s, NULL, 0);
    uam_machine_run(m, 4);
    CHECK(!uam_port_joined(&h->bus.ref), "out");
    SAW("a:up;a:1/8/0;a:down;", "its select idles as it goes");
    uam_slot_request(s, bus, 0);
    uam_machine_run(m, 4);
    CHECK(uam_port_joined(&h->bus.ref) && uam_spi_transfer(&h->bus, 2, 8, 0) == 0x5F, "back");
    SAW("a:up;a:2/8/0;", "and takes the level it finds");
    uam_world_free(w);
}

/* ---- resets ------------------------------------------------------------------------------------- */

static void domain_reset(const rig *r, uam_brick *d)
{
    events[0] = 0;
    CHECK(uam_machine_perform_reset(r->m, UAM_RESET_DOMAIN, d) == UAM_OK, "a domain's reset");
}

static void test_reset(void)
{
    /* The machine's: the driver that lets its pins go tells the targets by that; a pin that
     * stays up selects on. */
    rig r = rig_new();
    sel(&r, 1, 1);
    sel(&r, 3, 1);
    xfer(&r, 1);
    events[0] = 0;
    uam_machine_reset(r.m, 0x80000000u);
    SAW("b:down;", "the controller's pin went down");
    CHECK(xfer(&r, 2) == 0x3E, "d is selected still, and begins anew");
    SAW("d:2/8/0;", "d alone");
    uam_world_free(r.w);

    /* A domain that holds the bus and not its targets, one that holds a target alone, and one
     * the controller: nothing else is touched but by the lines a reset lowers. */
    r = rig_add(uam_world_new(), "main", 5, 1);
    uam_brick *bus = uam_reset_domain(r.m, "busdom", NULL), *tgt = uam_reset_domain(r.m, "tdom", NULL),
              *ctl = uam_reset_domain(r.m, "cdom", NULL);
    CHECK(uam_reset_domain_add(bus, &r.bus->brick) == UAM_OK
          && uam_reset_domain_add(tgt, &r.a->dev.brick) == UAM_OK
          && uam_reset_domain_add(ctl, &r.h->dev.brick) == UAM_OK, "three domains");
    tm_sealed(r.m);
    sel(&r, 0, 1);
    xfer(&r, 1);
    domain_reset(&r, bus);
    SAW("", "the bus's domain: the target is told nothing");
    CHECK(xfer(&r, 2) == 0x60, "and goes on, its select being up");
    domain_reset(&r, tgt);
    CHECK(xfer(&r, 3) == 0x5F, "a target's domain: it begins anew under the same select");
    SAW("a:3/8/0;", "untold");
    domain_reset(&r, ctl);
    CHECK(xfer(&r, 4) == 0xFF, "the controller's domain lets the select go");
    SAW("a:down;", "which the target sees");
    uam_world_free(r.w);

    /* Up before the world is sealed. */
    r = rig_add(uam_world_new(), "main", 5, 1);
    sel(&r, 3, 1);
    events[0] = 0;
    tm_sealed(r.m);
    CHECK(xfer(&r, 1) == 0x3E, "selected from the start");
    sel(&r, 3, 0);
    SAW("c:D;d:1/8/0;d:down;", "untold at sealing");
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
    REFUSED(uam_spi_bus_create(r.m, "x", 0), "creating SPI bus \"x\": 0 positions: from 1 to 64");
    REFUSED(uam_spi_bus_create(r.m, "x", 65), "creating SPI bus \"x\": 65 positions: from 1 to 64");
    REFUSED(uam_spi_bus_create(r.m, "spi0", 1), "\"spi0\"");
    REFUSED(join(r.m, "spi0:t5", "a:spi"), "has no port \"t5\"");
    REFUSED(wire(r.m, "pins:p1", "spi0:select5"), "has no line \"select5\"");
    hand_new(r.m, "hand2", true, 0);
    CHECK(join(r.m, "hand2:bus", "spi0:bus"), "recorded");
    refuse_seal(&r, "fit: main/hand2:bus and main/spi0:bus: the offering end is joined twice "
                "(also from main/hand:bus); its type, spi-bus, takes one need");

    r = rig_add(uam_world_new(), "main", 5, 1);
    CHECK(join(r.m, "spi0:t2", "a:spi"), "recorded");
    refuse_seal(&r, "fit: main/spi0:t2 and main/a:spi: the offering end is joined twice (also from "
                "main/spi0:t0); its type, spi-target, takes one need");

    r = rig_add(uam_world_new(), "main", 5, 1);
    CHECK(uam_spi_bus_create(r.m, "spi1", 1) && join(r.m, "spi0:t2", "spi1:bus"), "recorded");
    refuse_seal(&r, "the ends are of unlike types (spi-target and spi-bus)");

    r = rig_add(uam_world_new(), "main", 5, 1);
    hand_new(r.m, "hand2", true, UAM_PORT_REQUIRED);
    refuse_seal(&r, "a required spi-bus port is left open");
}

/* ---- tools --------------------------------------------------------------------------------------- */

static uint64_t told_n;
static uam_spi_event told[16];

static void on_event(void *ctx, uam_device *bus, const uam_spi_event *e)
{
    CHECK(bus == ctx, "the bus");
    if (told_n < 16)
        told[told_n] = *e;
    told_n++;
}

static void test_observer(void)
{
    rig r = rig_new();
    const int id = uam_machine_add_spi_observer(r.m, on_event, r.bus);
    CHECK(id >= 0 && uam_machine_add_spi_observer(r.m, NULL, NULL) < 0
          && uam_machine_add_spi_observer(NULL, on_event, NULL) < 0, "an observer");
    sel(&r, 0, 1);
    sel(&r, 3, 1);
    uam_spi_transfer(&r.h->bus, 0x1234, 12, 5);
    sel(&r, 0, 0);
    sel(&r, 2, 1);
    sel(&r, 3, 0);
    xfer(&r, 7);
    static const uam_spi_event want[7] = {
        { UAM_SPI_SELECT, 0, true, 0, 0, 0, 0, 1 }, { UAM_SPI_SELECT, 3, true, 0, 0, 0, 0, 8 },
        { UAM_SPI_TRANSFER, 0, false, 0x234, 0x1E, 12, 1, 9 },
        { UAM_SPI_SELECT, 0, false, 0, 0, 0, 0, 1 }, { UAM_SPI_SELECT, 2, true, 0, 0, 0, 0, 0 },
        { UAM_SPI_SELECT, 3, false, 0, 0, 0, 0, 8 }, { UAM_SPI_TRANSFER, 0, false, 7, 0xFF, 8, 0, 0 },
    };
    CHECK(told_n == 7, "%u events", (unsigned)told_n);
    for (unsigned i = 0; i < 7; i++)
        CHECK(told[i].kind == want[i].kind && told[i].position == want[i].position
              && told[i].on == want[i].on && told[i].out == want[i].out && told[i].in == want[i].in
              && told[i].bits == want[i].bits && told[i].mode == want[i].mode
              && told[i].answered == want[i].answered,
              "event %u: in 0x%x, answered 0x%llx", i, told[i].in,
              (unsigned long long)told[i].answered);
    uam_machine_remove_spi_observer(r.m, id);
    xfer(&r, 1);
    CHECK(told_n == 7, "removed");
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
    SAW("selects 0x0|t0: a:spi|t1: slot0:spi|t3: d:spi|", "at rest");
    sel(&r, 1, 1);
    events[0] = 0;
    t->describe(&r.bus->brick, on_line, NULL);
    SAW("selects 0x2|t0: a:spi|t1: slot0:spi, selected|t3: d:spi|", "b selected");
    change(&r, NULL);
    events[0] = 0;
    t->describe(&r.bus->brick, on_line, NULL);
    SAW("selects 0x2|t0: a:spi|t1: slot0:spi (empty), selected|t3: d:spi|", "taken out");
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

/* The rest of a frame of b's, after its first word: a restore told it nothing. */
static void finish_b(const rig *r, const char *when)
{
    CHECK(xfer(r, 8) == 0x21, "%s: b goes on", when);
    sel(r, 1, 0);
    CHECK(xfer(r, 9) == 0xFF, "%s: and ends", when);
    SAW("b:8/8/0;b:down;", "%s", when);
}

static void test_snapshot(void)
{
    rig r = rig_new();
    const uint64_t rest = digest(r.m);
    sel(&r, 1, 1);
    CHECK(digest(r.m) != rest, "a select is state");
    xfer(&r, 7);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "a snapshot under a select");
    const uint64_t at = uam_snapshot_digest(s);
    events[0] = 0;
    finish_b(&r, "the run itself");
    for (unsigned k = 0; k < 5; k++) {   /* restored over: at rest, another's select, both, a
                                          * change of the slot, an empty slot */
        if (k == 1 || k == 2)
            sel(&r, 3, 1);
        if (k == 2)
            sel(&r, 1, 1);
        if (k == 3)
            change(&r, &r.c->dev);
        if (k == 4)
            change(&r, NULL);
        events[0] = 0;
        CHECK(uam_snapshot_restore(r.m, s) == UAM_OK && digest(r.m) == at, "%u: restored", k);
        CHECK(uam_slot_now(r.s) == &r.b->dev, "%u: b is in", k);
        finish_b(&r, "restored");
    }
    /* Into another machine, whose slot is as at power-on; and back at rest over a frame. */
    rig f = rig_new();
    uam_snapshot *f0 = NULL;
    CHECK(uam_snapshot_take(f.m, &f0) == UAM_OK, "at rest");
    CHECK(uam_snapshot_restore(f.m, s) == UAM_OK && digest(f.m) == at, "into a fresh machine");
    finish_b(&f, "in a fresh machine");
    sel(&f, 1, 1);
    CHECK(uam_snapshot_restore(f.m, f0) == UAM_OK && xfer(&f, 1) == 0xFF, "at rest again");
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
    d.s = test_spi_add(d.m);
    CHECK(d.s && tm_receiver(d.m, "rcv", on_irq, NULL, 1) && wire(d.m, "spictl:irq", "rcv:in0")
          && wire(d.m, "spictl:select2", "spi0:select2"), "a bus, its devices");
    d.ctl = uam_brick_device(uam_machine_find(d.m, "spictl"));
    static const char *const n[4] = { "smem0", "smem1", "smem2", "smem3" };
    for (unsigned i = 0; i < 4; i++)
        d.mem[i] = uam_brick_device(uam_machine_find(d.m, n[i]));
    CHECK(uam_space_map_device(uam_machine_space(d.m), d.ctl, CTL, TEST_SPICTL_SIZE, NULL)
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
/* A word at once (TIME 0); what came back. */
static uint32_t word(const devs *d, uint32_t v, unsigned bits, unsigned mode)
{
    wr(d, TEST_SPICTL_CTRL, TEST_SPI_CTRL(bits, mode, 0));
    wr(d, TEST_SPICTL_DATA, v);
    return rd(d, TEST_SPICTL_DATA);
}
static void only(const devs *d, uint32_t selects)   /* a new frame */
{
    wr(d, TEST_SPICTL_SELECT, 0);
    wr(d, TEST_SPICTL_SELECT, selects);
}

static void test_devices(void)
{
    devs d = devs_add(uam_world_new(), "main");
    tm_sealed(d.m);
    CHECK(rd(&d, TEST_SPICTL_CTRL) == 8 && rd(&d, TEST_SPICTL_TIME) == 100, "after a reset");
    wr(&d, TEST_SPICTL_TIME, 0);
    uint8_t *m1 = test_spimem_bytes(d.mem[1]), *m2 = test_spimem_bytes(d.mem[2]);
    CHECK(m1[3] == 0x11 + 21 && m2[3] == 0x22 + 21, "the first contents");
    const uint8_t old = m1[0xFF];
    only(&d, 2);
    CHECK(rd(&d, TEST_SPICTL_SELECT) == 2, "select1");
    CHECK(word(&d, TEST_SPI_WRITE, 8, 0) == 0xFF && word(&d, 0xFF, 8, 0) == 0xFF
          && word(&d, 1, 8, 0) == old && word(&d, 0x0203, 16, 0) == ((0x11u << 8) | 0x18),
          "stored, what stood there back; the address wraps");
    CHECK(m1[0xFF] == 1 && m1[0] == 2 && m1[1] == 3 && m2[0] == 0x22, "in the one selected");
    only(&d, 2);
    CHECK(word(&d, (uint32_t)TEST_SPI_READ << 24 | 0xFF0000, 32, 3) == (0xFFFF0000u | 1 << 8 | 2)
          && word(&d, TEST_SPI_WRITE, 8, 3) == 3, "a frame in one word, mode 3");
    CHECK(m1[2] == 0x11 + 14, "no command in the middle of data");
    /* What it does not take: another mode, another width, another command. */
    static const struct { uint32_t v; unsigned bits, mode; } no[] = {
        { TEST_SPI_READ, 8, 1 }, { TEST_SPI_READ, 8, 2 }, { TEST_SPI_READ, 9, 0 }, { 0x55, 8, 0 },
    };
    for (unsigned i = 0; i < 4; i++) {
        only(&d, 2);
        CHECK(word(&d, no[i].v, no[i].bits, no[i].mode) == (1u << no[i].bits) - 1
              && word(&d, TEST_SPI_READ << 8, 16, 0) == 0xFFFF && word(&d, 0, 8, 0) == 0xFF,
              "%u: nothing until the select changes", i);
    }
    only(&d, 5);
    word(&d, TEST_SPI_WRITE << 8 | 5, 16, 0);
    CHECK(word(&d, 0xC3, 8, 0) == (((0x80 + 35) & 0xFF) & 0x7F), "the pair: the AND");
    CHECK(test_spimem_bytes(d.mem[0])[5] == 0xC3 && test_spimem_bytes(d.mem[3])[5] == 0xC3,
          "stored in both");
    only(&d, 8);
    CHECK(word(&d, TEST_SPI_READ, 8, 0) == 0xFF, "position 3 is open");
    uam_slot_request(d.s, d.mem[2], 0);
    uam_machine_run(d.m, 4);
    only(&d, 2);
    word(&d, TEST_SPI_WRITE << 8 | 9, 16, 0);
    word(&d, 0x99, 8, 0);
    CHECK(m2[9] == 0x99 && m1[9] != 0x99, "smem2 is in");
    uam_machine_reset(d.m, 0x80000000u);
    CHECK(m2[9] == 0x99 && m1[0xFF] == 1 && rd(&d, TEST_SPICTL_TIME) == 100
          && !rd(&d, TEST_SPICTL_SELECT), "a reset");

    /* Time, interrupt, busy. */
    wr(&d, TEST_SPICTL_TIME, 50);
    wr(&d, TEST_SPICTL_CTRL, TEST_SPI_CTRL(16, 0, 1));
    irqs = 0;
    wr(&d, TEST_SPICTL_DATA, 1);
    wr(&d, TEST_SPICTL_DATA, 2);
    CHECK(rd(&d, TEST_SPICTL_STATUS) == TEST_SPI_BUSY && !rd(&d, TEST_SPICTL_DATA), "under way");
    uam_machine_run(d.m, 48);
    CHECK(rd(&d, TEST_SPICTL_STATUS) == TEST_SPI_BUSY && !irqs, "not yet");
    uam_machine_run(d.m, 4);
    CHECK(rd(&d, TEST_SPICTL_STATUS) == TEST_SPI_DONE && irqs == 1
          && rd(&d, TEST_SPICTL_DATA) == 0xFFFF, "done");
    wr(&d, TEST_SPICTL_STATUS, TEST_SPI_DONE);
    CHECK(!rd(&d, TEST_SPICTL_STATUS) && !tm_out(&d.ctl->brick, "irq")->level, "cleared");
    uam_world_free(d.w);
}

/* A frame in time: a write of two bytes, then a read of them, each word taking 7 ticks; in the
 * slot one memory leaves and another comes in the middle of the write if `swap`. */
typedef struct script { unsigned step; uint32_t got; } script;

static bool drive(const devs *d, script *s)   /* false: ended */
{
    static const struct { uint32_t data, bits; bool first; } steps[] = {
        { TEST_SPI_WRITE << 8 | 0x20, 16, true }, { 0x21, 8, false }, { 0x22, 8, false },
        { TEST_SPI_READ << 8 | 0x20, 16, true }, { 0, 16, false },
    };
    if (rd(d, TEST_SPICTL_STATUS) & TEST_SPI_BUSY)
        return true;
    if (s->step == 5) {
        s->got = rd(d, TEST_SPICTL_DATA);
        wr(d, TEST_SPICTL_SELECT, 0);
        return false;
    }
    if (steps[s->step].first)
        only(d, 2);
    wr(d, TEST_SPICTL_CTRL, TEST_SPI_CTRL(steps[s->step].bits, 0, 0));
    wr(d, TEST_SPICTL_DATA, steps[s->step].data);
    s->step++;
    return true;
}

/* The frame, a snapshot at every tick of it restored into the machine that ran on and into a
 * fresh one, each to the same end. */
static void test_devices_cut(bool swap)
{
    uint64_t end = 0;
    for (unsigned cut = 0; cut < 50; cut++) {
        devs d = devs_add(uam_world_new(), "main"), f = devs_add(uam_world_new(), "main");
        tm_sealed(d.m);
        tm_sealed(f.m);
        wr(&d, TEST_SPICTL_TIME, 7);
        if (swap)
            uam_slot_request(d.s, d.mem[2], 11);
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
            for (; t < 50; t++) {
                /* (a restore undoes no step the script had made at the cut) */
                if (!pass || t != cut)
                    drive(x, &s);
                if (!pass && t == cut) {
                    CHECK(uam_snapshot_take(d.m, &snap) == UAM_OK, "taken");
                    at = s;
                }
                uam_machine_run(x->m, 1);
            }
            const uint64_t e = digest(x->m);
            end = end ? end : e;
            const uint32_t want = swap ? (0x22 + 7 * 0x20) % 256 << 8 | (0x22 + 7 * 0x21) % 256
                                       : 0x2122;
            CHECK(s.step == 5 && s.got == want, "cut %u pass %u: %u steps, got %04x", cut, pass,
                  s.step, s.got);
            CHECK(e == end, "cut %u pass %u: another end", cut, pass);
        }
        uam_snapshot_free(snap);
        uam_world_free(d.w);
        uam_world_free(f.w);
    }
}

/* A fuzz harness's restore: of a world, only what changed, inside a frame. */
static void test_partial(void)
{
    uam_world *w = uam_world_new();
    devs x = devs_add(w, "x"), y = devs_add(w, "y");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    wr(&x, TEST_SPICTL_TIME, 0);
    only(&x, 2);
    word(&x, TEST_SPI_WRITE << 16 | 0x10 << 8 | 1, 24, 0);
    wr(&x, TEST_SPICTL_CTRL, TEST_SPI_CTRL(8, 0, 0));
    wr(&x, TEST_SPICTL_TIME, 6);
    wr(&x, TEST_SPICTL_DATA, 2);
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a world snapshot");
    const uint64_t at = uam_world_snapshot_digest(ws);
    const uint8_t *m1 = test_spimem_bytes(x.mem[1]);
    for (unsigned k = 0; k < 4; k++) {
        if (k == 1 || k == 2)
            uam_slot_request(x.s, k == 1 ? NULL : x.mem[2], 0);
        uam_machine_run(x.m, 20);
        if (k == 3)
            wr(&x, TEST_SPICTL_SELECT, 1);
        CHECK((m1[0x11] == 2) == (k == 0 || k == 3), "%u: the byte arrived, or its target was gone", k);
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
    printf("test_spi: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

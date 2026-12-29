/*
 * test_slot.c - Slots (uam/slot.h, REDESIGN 25.3), without a guest that takes part: an
 * occupant taken out, put in and exchanged, each step seen in its order by a probe device and
 * the board's ends; when a change takes effect; a request replaced; idle levels; ports both
 * ways, one offer of the board's shared by two occupants included; a machine's reset and a
 * domain's with a parked occupant; what a slot refuses (25.9), each with its line; a timer
 * left armed by a detach op, logged; the observer; snapshots with a request standing, and
 * restored across a change either way, into the machine and into a fresh one, whole and
 * partial (uam_world_snapshot_restore_changed), and refused by a machine sealed with another
 * occupant in; a parked occupant's record standing still
 * over a run; slots behind slots. A change from outside (uam_slot_change), without a recorder
 * (test_record.c has it with one): its tick, last of all that is due there; one asked for
 * before the last entered; beside a request that stands; in no snapshot, and dropped by a
 * restore, a partial one too; on a machine asleep in a world, woken for it; what refuses it.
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

/* ---- what the log said ---------------------------------------------------------------- */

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

/* ---- the devices ------------------------------------------------------------------------ */

#define RAM   0x80000000u
#define CARD  0x20000000u
#define CRAM  0x20001000u

/* What happened, in order. */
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

/* A card: input "in", output "out", offers "val" (value: its number), needs "svc" (value). A
 * timer every `period` ticks counts, reads "svc" where joined, and turns "out" over. Each
 * step of a change it is told of is noted with whether its need is joined (p) and its
 * registers decode (r). */
typedef struct probe {
    uam_device         dev;
    uam_signal         out;
    uam_port_value_ref svc;
    uam_timer          t;
    uint32_t           number, period, count, in;
    uint64_t           heard;
    bool               leaves_timer;
} probe;

static probe *probe_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), probe, dev); }

static void probe_note(const probe *p, const char *what)
{
    const uam_region *r = uam_space_region(uam_machine_space(p->dev.brick.machine),
                                           p->dev.brick.name);
    note("%s.%s[p%dr%d];", p->dev.brick.name, what, uam_port_joined(&p->svc.ref),
         r && !r->disabled);
}

static void probe_tick(void *ctx)
{
    probe *p = ctx;
    uam_clock *c = uam_device_clock(&p->dev);
    uam_clock_arm(c, &p->t, uam_clock_now(c) + p->period);
    p->count++;
    if (uam_port_joined(&p->svc.ref))
        p->heard += uam_port_call_read(&p->svc);
    uam_signal_set(&p->out, !p->out.level);
}

static void probe_in(void *ctx, unsigned input, int level)
{
    (void)input;
    probe *p = ctx;
    p->in = (uint32_t)level;
    probe_note(p, level ? "in=1" : "in=0");
}

static uint64_t probe_val(void *ctx) { return ((probe *)ctx)->number; }
static const uam_port_value_ops probe_val_ops = { .read = probe_val };

static void probe_reset(uam_brick *b, uam_reset_kind kind)
{
    probe *p = probe_of(b);
    probe_note(p, kind == UAM_RESET_SYSTEM ? "reset" : "reset-other");
    p->count = 0;
    if (p->period)
        uam_clock_arm(uam_device_clock(&p->dev), &p->t,
                      uam_clock_now(uam_device_clock(&p->dev)) + p->period);
}

static void probe_detach(uam_brick *b)
{
    probe *p = probe_of(b);
    probe_note(p, "detach");
    if (!p->leaves_timer)
        uam_clock_cancel(uam_device_clock(&p->dev), &p->t);
}

static void probe_destroy(uam_brick *b)
{
    probe *p = probe_of(b);
    uam_clock_cancel(uam_machine_clock(b->machine), &p->t);
    uam_signal_set(&p->out, 0);
}

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    const probe *p = probe_of(b);
    uam_state_put_signal(w, &p->out);
    uam_state_put_timer(w, &p->t);
    uam_state_put_u32(w, p->count);
    uam_state_put_u32(w, p->in);
    uam_state_put_u64(w, p->heard);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    probe *p = probe_of(b);
    uam_state_get_signal(r, &p->out);
    uam_state_get_timer(r, &p->t);
    p->count = uam_state_get_u32(r);
    p->in = uam_state_get_u32(r);
    p->heard = uam_state_get_u64(r);
}

static uam_status probe_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)off, (void)size;
    *v = UAM_CONTAINER_OF(d, probe, dev)->number;
    return UAM_OK;
}

static uam_status probe_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)d, (void)off, (void)size, (void)v;
    return UAM_OK;
}

#define PROBE_BRICK .kind = UAM_KIND_DEVICE, .type = "test-probe", .reset = probe_reset, \
                    .save = probe_save, .restore = probe_restore, .destroy = probe_destroy
static const uam_device_ops probe_ops = {
    .brick = { PROBE_BRICK, .detach = probe_detach }, .read = probe_read, .write = probe_write,
};
static const uam_device_ops fixed_ops = {   /* one that cannot be taken out */
    .brick = { PROBE_BRICK }, .read = probe_read, .write = probe_write,
};

static probe *probe_ex(uam_machine *m, const char *name, uint32_t number, uint32_t period,
                       const uam_device_ops *ops, unsigned need_flags)
{
    probe *p = uam_device_new(m, name, sizeof(*p), ops);
    if (!p)
        return NULL;
    p->number = number;
    p->period = period;
    uam_timer_init(&p->t, probe_tick, p);
    uam_line_out(&p->dev.brick, "out", &p->out);
    uam_line_in(&p->dev.brick, "in", probe_in, p, 0);
    uam_port_offer_value(&p->dev.brick, "val", &probe_val_ops, p);
    uam_port_need_value(&p->dev.brick, "svc", &p->svc, need_flags);
    return p;
}

static probe *probe_new(uam_machine *m, const char *name, uint32_t number, uint32_t period)
{
    return probe_ex(m, name, number, period, &probe_ops, 0);
}

/* The board: outputs "hold" (into the slot), offers "svc" (value 7, one peer), needs "val". */
typedef struct board {
    uam_device         dev;
    uam_signal         hold;
    uam_port_value_ref val;
} board;

static uint64_t board_svc(void *ctx) { (void)ctx; return 7; }
static const uam_port_value_ops board_svc_ops = { .read = board_svc };

static void board_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_signal(w, &((board *)(void *)uam_device_of(b))->hold);
}
static void board_restore(uam_brick *b, uam_state_reader *r)
{
    uam_state_get_signal(r, &((board *)(void *)uam_device_of(b))->hold);
}
static const uam_device_ops board_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-board", .save = board_save,
               .restore = board_restore },
};

static void board_sink(void *ctx, unsigned k, int level)
{
    (void)ctx;
    note("%s=%d;", k ? "irq" : "present", level);
}

/* ---- the rig ------------------------------------------------------------------------------ */

typedef struct rig {
    uam_world   *w;
    uam_machine *m;
    uam_slot    *s;
    probe       *a, *b;
    board       *bd;
} rig;

/* A machine whose hart spins (`j .`), and slot s of it with the cards a and b: "out" (idle
 * `idle_out`), "in" (idle 1), "val" (offers), "svc" (needs), registers at CARD and a memory
 * each at CRAM. `in`: 0 empty at power-on, 1 a, 2 b. Not sealed. */
static rig rig_add(uam_world *w, const char *name, unsigned in, uint32_t period, int idle_out)
{
    static const uint8_t spin[4] = { 0x6f, 0, 0, 0 };
    rig r = { .w = w, .m = uam_machine_new(w, name) };
    CHECK(r.m && uam_machine_add_hart(r.m, "hart0", &uam_isa_rv32), "a machine");
    uam_space *sp = uam_machine_space(r.m);
    CHECK(uam_space_map_rom(sp, "rom", RAM, 0x1000, spin, 4) == UAM_OK, "its memory");
    uam_machine_set_reset_pc(r.m, RAM);
    r.s = uam_slot_add(r.m, "slot0");
    r.a = probe_new(r.m, "a", 0xA, period);
    r.b = probe_new(r.m, "b", 0xB, period);
    r.bd = uam_device_new(r.m, "board", sizeof(board), &board_ops);
    CHECK(r.s && r.a && r.b && r.bd, "a slot, its cards, the board's end");
    uam_line_out(&r.bd->dev.brick, "hold", &r.bd->hold);
    uam_port_offer_value(&r.bd->dev.brick, "svc", &board_svc_ops, r.bd);
    uam_port_need_value(&r.bd->dev.brick, "val", &r.bd->val, 0);
    CHECK(tm_receiver(r.m, "rcv", board_sink, NULL, 2), "a receiver");
    CHECK(uam_slot_line_out(r.s, "out", idle_out) == UAM_OK
          && uam_slot_line_in(r.s, "in", 1) == UAM_OK
          && uam_slot_port(r.s, "val", &uam_port_value, true) == UAM_OK
          && uam_slot_port(r.s, "svc", &uam_port_value, false) == UAM_OK, "the slot's ends");
    probe *const c[2] = { r.a, r.b };
    static const char *const rams[2] = { "a-ram", "b-ram" };
    for (unsigned k = 0; k < 2; k++) {
        uam_device *d = &c[k]->dev;
        CHECK(uam_slot_occupant(r.s, d) == UAM_OK
              && uam_slot_map(r.s, d, sp, CARD, 0x100, NULL) == UAM_OK
              && uam_space_map_ram_ex(sp, rams[k], CRAM, 0x1000,
                                      &(uam_map_attrs){ .disabled = true }, NULL) == UAM_OK
              && uam_slot_region(r.s, d, sp, rams[k]) == UAM_OK
              && uam_slot_line_to(r.s, "out", d, "out") == UAM_OK
              && uam_slot_line_to(r.s, "in", d, "in") == UAM_OK
              && uam_slot_port_to(r.s, "val", d, "val") == UAM_OK
              && uam_slot_port_to(r.s, "svc", d, "svc") == UAM_OK, "occupant %s", d->brick.name);
    }
    CHECK(uam_wire_named(r.m, "slot0:present", "rcv:in0") == UAM_OK
          && uam_wire_named(r.m, "slot0:out", "rcv:in1") == UAM_OK
          && uam_wire_named(r.m, "board:hold", "slot0:in") == UAM_OK
          && uam_port_join_named(r.m, "board:val", "slot0:val") == UAM_OK
          && uam_port_join_named(r.m, "slot0:svc", "board:svc") == UAM_OK, "the board's joins");
    if (in)
        CHECK(uam_slot_initial(r.s, &c[in - 1]->dev) == UAM_OK, "what is in at power-on");
    return r;
}

static rig rig_new(unsigned in, uint32_t period)
{
    rig r = rig_add(uam_world_new(), "main", in, period, 0);
    tm_sealed(r.m);
    events[0] = 0;
    return r;
}

static uint64_t now(const rig *r) { return uam_clock_now(uam_machine_clock(r->m)); }
static void run(const rig *r, uint64_t n) { uam_machine_run(r->m, n); }

/* What the registers' place reads: a's or b's number, or ~0: nothing decodes there. */
static uint64_t id_at(const rig *r)
{
    uint64_t v = 0;
    return uam_bus_read(uam_machine_bus(r->m), CARD, 4, UAM_ACC_LE, &v) == UAM_OK ? v : ~0ull;
}

static bool ram_put(const rig *r, uint32_t v)
{
    return uam_bus_write(uam_machine_bus(r->m), CRAM + 8, 4, UAM_ACC_LE, v) == UAM_OK;
}
static uint64_t ram_get(const rig *r)
{
    uint64_t v = 0;
    return uam_bus_read(uam_machine_bus(r->m), CRAM + 8, 4, UAM_ACC_LE, &v) == UAM_OK ? v : ~0ull;
}

/* Everything the slot switches is as with occupant k in (0: none). */
static void check_in(const rig *r, unsigned k, const char *when)
{
    probe *const c[2] = { r->a, r->b };
    CHECK(uam_slot_now(r->s) == (k ? &c[k - 1]->dev : NULL), "%s: uam_slot_now", when);
    CHECK(id_at(r) == (k ? c[k - 1]->number : ~0ull), "%s: reads 0x%llx", when,
          (unsigned long long)id_at(r));
    CHECK((ram_get(r) != ~0ull) == (k != 0), "%s: the card's memory", when);
    CHECK(uam_port_joined(&r->bd->val.ref) == (k != 0)
          && (!k || uam_port_call_read(&r->bd->val) == c[k - 1]->number), "%s: the board's need",
          when);
    CHECK(tm_out(&uam_slot_device(r->s)->brick, "present")->level == (k != 0), "%s: present", when);
    CHECK(tm_out(&uam_slot_device(r->s)->brick, "out")->level == (k ? c[k - 1]->out.level : 0),
          "%s: the slot's output", when);
    for (unsigned i = 0; i < 2; i++) {
        CHECK(uam_port_joined(&c[i]->svc.ref) == (k == i + 1), "%s: %s's need", when,
              c[i]->dev.brick.name);
        CHECK(c[i]->in == (k == i + 1 ? (uint32_t)r->bd->hold.level : 1), "%s: %s's input %u",
              when, c[i]->dev.brick.name, c[i]->in);
        CHECK(uam_brick_parked(&c[i]->dev.brick) == (k != i + 1), "%s: %s parked", when,
              c[i]->dev.brick.name);
        if (c[i]->period)
            CHECK(c[i]->t.armed == (k == i + 1), "%s: %s's timer", when, c[i]->dev.brick.name);
    }
}

/* ---- the changes ---------------------------------------------------------------------------- */

typedef struct seen { unsigned n; uam_device *out, *in; uint64_t at; } seen;

static void observe(void *ctx, uam_slot *s, uam_device *out, uam_device *in)
{
    seen *o = ctx;
    o->n++;
    o->out = out;
    o->in = in;
    o->at = uam_clock_now(uam_machine_clock(uam_slot_device(s)->brick.machine));
}

static void test_changes(void)
{
    rig r = rig_add(uam_world_new(), "main", 1, 0, 0);
    events[0] = 0;
    tm_sealed(r.m);
    CHECK(strstr(events, "b.detach[p0r0];") && !strstr(events, "a.detach")
          && !strstr(events, "b.reset") && strstr(events, "a.reset"),
          "sealing: b parked, never reset; a reset: %s", events);
    check_in(&r, 1, "sealed with a in");
    seen o = { 0 };
    const int id = uam_machine_add_slot_observer(r.m, observe, &o);
    CHECK(id >= 0, "an observer");
    CHECK(ram_put(&r, 0xA5), "a's memory written");
    uam_signal_set(&r.a->out, 1);
    CHECK(tm_out(&uam_slot_device(r.s)->brick, "out")->level == 1, "a drives the slot's output");

    /* out: every step in its order, at the tick asked for, and not before */
    events[0] = 0;
    const uint64_t t0 = now(&r);
    CHECK(uam_slot_request(r.s, NULL, t0 + 100) == UAM_OK, "a request");
    uam_device *d = &r.a->dev;
    uint64_t when = 0;
    CHECK(uam_slot_pending(r.s, &d, &when) && !d && when == t0 + 100, "it stands");
    run(&r, 99);
    CHECK(!events[0] && uam_slot_now(r.s) == &r.a->dev, "nothing before its tick: %s", events);
    run(&r, 20);
    CHECK(!strcmp(events, "present=0;irq=0;a.in=1[p1r1];a.detach[p0r0];"), "taken out: %s", events);
    CHECK(o.n == 1 && o.out == &r.a->dev && !o.in && o.at == t0 + 100, "observed at %llu",
          (unsigned long long)(o.at - t0));
    CHECK(!uam_slot_pending(r.s, NULL, NULL), "no request stands");
    check_in(&r, 0, "empty");
    uam_signal_set(&r.a->out, 0);
    uam_signal_set(&r.a->out, 1);
    CHECK(tm_out(&uam_slot_device(r.s)->brick, "out")->level == 0, "a parked card drives nothing");
    events[0] = 0;
    uam_signal_set(&r.bd->hold, 1);
    uam_signal_set(&r.bd->hold, 0);
    CHECK(!events[0], "a parked card hears nothing: %s", events);

    /* in, at a tick already past: the next one */
    CHECK(uam_slot_request(r.s, &r.b->dev, 0) == UAM_OK && uam_slot_pending(r.s, NULL, &when)
          && when == now(&r) + 1, "a request for the past is for the next tick");
    run(&r, 5);
    CHECK(!strcmp(events, "b.reset[p0r0];b.in=0[p1r1];present=1;"), "put in: %s", events);
    check_in(&r, 2, "b in");
    CHECK(ram_get(&r) == 0 && ram_put(&r, 0xB5), "b's memory is its own");

    /* what is in already: nothing */
    events[0] = 0;
    o.n = 0;
    CHECK(uam_slot_request(r.s, &r.b->dev, 0) == UAM_OK, "a request for what is in");
    run(&r, 5);
    CHECK(!events[0] && !o.n, "does nothing: %s", events);

    /* an exchange at one tick; the board's level into the one put in; its level out */
    uam_signal_set(&r.bd->hold, 1);
    events[0] = 0;
    CHECK(uam_slot_request(r.s, &r.a->dev, now(&r) + 10) == UAM_OK, "an exchange");
    run(&r, 20);
    CHECK(!strcmp(events, "present=0;b.detach[p0r0];a.reset[p0r0];irq=1;a.in=1[p1r1];present=1;"),
          "exchanged: %s", events);
    CHECK(o.n == 1 && o.out == &r.b->dev && o.in == &r.a->dev, "one change observed");
    check_in(&r, 1, "a again");
    CHECK(ram_get(&r) == 0xA5, "its memory kept what it held: 0x%llx",
          (unsigned long long)ram_get(&r));

    /* a request replaced, by a later and by an earlier one */
    CHECK(uam_slot_request(r.s, NULL, now(&r) + 10) == UAM_OK
          && uam_slot_request(r.s, &r.b->dev, now(&r) + 50) == UAM_OK, "two requests");
    run(&r, 30);
    CHECK(uam_slot_now(r.s) == &r.a->dev, "the first is gone");
    run(&r, 30);
    CHECK(uam_slot_now(r.s) == &r.b->dev, "the second is carried out");
    CHECK(uam_slot_request(r.s, NULL, now(&r) + 50) == UAM_OK
          && uam_slot_request(r.s, &r.a->dev, now(&r) + 10) == UAM_OK, "two more");
    run(&r, 20);
    CHECK(uam_slot_now(r.s) == &r.a->dev, "the earlier one");
    run(&r, 60);
    CHECK(uam_slot_now(r.s) == &r.a->dev, "and no other");

    o.n = 0;
    uam_machine_remove_slot_observer(r.m, id);
    CHECK(uam_slot_request(r.s, NULL, 0) == UAM_OK, "a request");
    run(&r, 5);
    CHECK(!o.n && !uam_slot_now(r.s), "an observer removed is not told");
    CHECK(uam_slot_noccupants(r.s) == 2 && uam_slot_occupant_at(r.s, 1) == &r.b->dev
          && !uam_slot_occupant_at(r.s, 2) && uam_slot_find(r.s, "b") == &r.b->dev
          && !uam_slot_find(r.s, "c") && uam_device_slot(uam_slot_device(r.s)) == r.s
          && !uam_device_slot(&r.a->dev), "the lists");
    uam_world_free(r.w);
}

/* An output idle high, and an input the board wired nothing to. */
static void test_idle(void)
{
    rig r = rig_add(uam_world_new(), "main", 1, 0, 1);
    probe *c = probe_new(r.m, "c", 0xC, 0);
    uam_slot *s = uam_slot_add(r.m, "slot1");
    CHECK(c && s && uam_slot_occupant(s, &c->dev) == UAM_OK
          && uam_slot_line_in(s, "x", 1) == UAM_OK
          && uam_slot_line_to(s, "x", &c->dev, "in") == UAM_OK
          && uam_slot_initial(s, &c->dev) == UAM_OK, "a slot with an input left open");
    tm_sealed(r.m);
    uam_signal *out = tm_out(&uam_slot_device(r.s)->brick, "out");
    CHECK(out->level == 0, "a's level while it is in");
    CHECK(c->in == 1, "an open input stands at its idle level");
    uam_slot_request(r.s, NULL, 0);
    uam_slot_request(s, NULL, 0);
    run(&r, 5);
    CHECK(out->level == 1 && c->in == 1, "idle high");
    uam_slot_request(r.s, &r.a->dev, 0);
    uam_slot_request(s, &c->dev, 0);
    run(&r, 5);
    CHECK(out->level == 0 && c->in == 1, "and back");
    uam_world_free(r.w);
}

/* ---- resets ------------------------------------------------------------------------------------ */

static void test_resets(void)
{
    rig r = rig_add(uam_world_new(), "main", 1, 40, 0);
    uam_brick *d = uam_reset_domain(r.m, "dom", NULL);
    CHECK(d && uam_reset_domain_add(d, &r.a->dev.brick) == UAM_OK
          && uam_reset_domain_add(d, &r.b->dev.brick) == UAM_OK, "a domain with both cards");
    tm_sealed(r.m);
    check_in(&r, 1, "sealed");
    run(&r, 201);
    CHECK(r.a->count == 5 && !r.b->count && r.a->heard == 35, "a counts: %u, %u, heard %llu",
          r.a->count, r.b->count, (unsigned long long)r.a->heard);
    events[0] = 0;
    uam_slot_request(r.s, &r.b->dev, now(&r) + 1000);
    uam_machine_reset(r.m, RAM);
    CHECK(strstr(events, "a.reset") && !strstr(events, "b."), "a machine's reset skips b: %s", events);
    CHECK(uam_slot_pending(r.s, NULL, NULL), "the request stands");
    check_in(&r, 1, "after a reset");
    events[0] = 0;
    uam_reset_domain_pulse(d);
    run(&r, 5);
    CHECK(strstr(events, "a.reset") && !strstr(events, "b."), "a domain's too: %s", events);
    run(&r, 1100);
    check_in(&r, 2, "after the request");
    CHECK(r.b->count, "b counts");
    uam_slot_request(r.s, NULL, 0);
    run(&r, 5);
    events[0] = 0;
    uam_machine_reset(r.m, RAM);
    CHECK(!events[0], "both parked: neither is reset: %s", events);
    check_in(&r, 0, "empty after a reset");
    uam_world_free(r.w);
}

/* ---- refusals ------------------------------------------------------------------------------------ */

/* expr fails, and the log has the line. */
#define REFUSED(expr, line) do {                                                    \
        log_capture();                                                              \
        const bool ok_ = (expr);                                                    \
        const char *log_ = log_release();                                           \
        CHECK(!ok_ && strstr(log_, line), "%s: %s, logged:\n%s", #expr,             \
              ok_ ? "went through" : "refused", log_);                              \
    } while (0)

static bool ok(uam_status st) { return st == UAM_OK; }

static void refuse_seal(rig *r, const char *line)
{
    log_capture();
    const uam_status st = uam_world_seal(r->w);
    const char *log = log_release();
    CHECK(st != UAM_OK && strstr(log, line), "sealing: %s; wanted \"%s\", logged:\n%s",
          uam_status_str(st), line, log);
    uam_world_free(r->w);
}

static void test_refusals(void)
{
    rig r = rig_add(uam_world_new(), "main", 0, 0, 0);
    uam_slot *s1 = uam_slot_add(r.m, "slot1");
    uam_device *a = &r.a->dev;
    uam_space *sp = uam_machine_space(r.m);
    REFUSED(ok(uam_slot_occupant(s1, a)), "slot1: a is an occupant of slot0 already");
    REFUSED(ok(uam_slot_occupant(r.s, a)), "slot0: a is an occupant of slot0 already");
    REFUSED(ok(uam_slot_occupant(r.s, uam_slot_device(s1))), "slot0: slot1 is a slot, which no slot takes");
    REFUSED(ok(uam_slot_initial(r.s, &r.bd->dev)), "slot0: board is not one of its occupants (a, b)");
    REFUSED(ok(uam_slot_initial(s1, a)), "slot1: a is not one of its occupants (it has none)");
    REFUSED(ok(uam_slot_map(r.s, &r.bd->dev, sp, CARD, 0x100, NULL)), "slot0: board is not one of its occupants");
    REFUSED(ok(uam_slot_line_to(r.s, "nix", a, "out")), "slot0: it has no line \"nix\" declared");
    REFUSED(ok(uam_slot_line_to(r.s, "out", a, "in")), "is an input and the slot's out an output");
    REFUSED(ok(uam_slot_port_to(r.s, "nix", a, "val")), "slot0: it has no port \"nix\" declared");
    REFUSED(ok(uam_slot_port_to(r.s, "val", a, "svc")), "needs and the slot's val offers");
    REFUSED(ok(uam_slot_line_out(r.s, "out", 0)), "out");
    REFUSED(ok(uam_slot_request(r.s, a, 0)), "slot0: a request before the world is sealed");
    REFUSED(uam_slot_add(r.m, "slot0") != NULL, "\"slot0\"");
    REFUSED(ok(uam_machine_remove_device(r.m, a)), "a");
    REFUSED(ok(uam_machine_remove_device(r.m, uam_slot_device(r.s))), "slot0");
    uam_machine *o = uam_machine_new(r.w, "other");
    probe *far = o ? probe_new(o, "far", 1, 0) : NULL;
    CHECK(far && uam_machine_add_hart(o, "hart0", &uam_isa_rv32), "another machine");
    REFUSED(ok(uam_slot_occupant(r.s, &far->dev)), "slot0: far is not a device of the slot's machine, main");
    uam_device *win = NULL;
    CHECK(uam_space_map_remote(sp, "win", 0x50000000, 0x1000, uam_machine_space(o), 0, NULL) == UAM_OK,
          "a remote window");
    for (uam_brick *b = r.m->bricks; b; b = b->next)
        if (uam_brick_remote_owner(b))
            win = uam_brick_device(b);
    if (win)
        REFUSED(ok(uam_slot_occupant(r.s, win)), "is a remote window");
    uam_world_free(r.w);

    r = rig_new(1, 0);
    a = &r.a->dev;
    sp = uam_machine_space(r.m);
    REFUSED(ok(uam_slot_occupant(r.s, &r.bd->dev)), "slot0: declaring board: the world is sealed");
    REFUSED(ok(uam_slot_line_out(r.s, "z", 0)), "slot0: declaring z: the world is sealed");
    REFUSED(ok(uam_slot_port(r.s, "z", &uam_port_value, true)), "slot0: declaring z: the world is sealed");
    REFUSED(ok(uam_slot_map(r.s, a, sp, 0x3000000, 0x100, NULL)), "slot0: declaring a: the world is sealed");
    REFUSED(ok(uam_slot_initial(r.s, NULL)), "the world is sealed");
    REFUSED(ok(uam_slot_request(r.s, &r.bd->dev, 0)), "slot0: board is not one of its occupants (a, b)");
    CHECK(!uam_slot_pending(r.s, NULL, NULL), "a refused request does not stand");
    uam_world_free(r.w);

    /* at sealing */
    r = rig_add(uam_world_new(), "main", 0, 0, 0);
    probe *f = probe_ex(r.m, "fixed", 1, 0, &fixed_ops, 0);
    CHECK(f && uam_slot_occupant(r.s, &f->dev) == UAM_OK, "one that has no detach op");
    refuse_seal(&r, "main/fixed (test-probe): it cannot be taken out: its type has no detach op");

    r = rig_add(uam_world_new(), "main", 0, 0, 0);
    uam_slot *s2 = uam_slot_add(r.m, "slot2");
    probe *q = probe_ex(r.m, "q", 1, 0, &probe_ops, UAM_PORT_REQUIRED);
    CHECK(s2 && q && uam_slot_port(s2, "val", &uam_port_value, true) == UAM_OK
          && uam_port_join_named(r.m, "q:svc", "slot2:val") == UAM_OK, "a required end into a slot");
    refuse_seal(&r, "main/q:svc and main/slot2:val: a required end cannot run into a slot, which may "
                "be empty");

    r = rig_add(uam_world_new(), "main", 0, 0, 0);
    s2 = uam_slot_add(r.m, "slot2");
    q = probe_ex(r.m, "q", 1, 0, &probe_ops, UAM_PORT_REQUIRED);
    CHECK(s2 && q && uam_slot_occupant(s2, &q->dev) == UAM_OK
          && uam_slot_port(s2, "svc", &uam_port_value, false) == UAM_OK
          && uam_slot_port_to(s2, "svc", &q->dev, "svc") == UAM_OK, "an occupant's required end");
    refuse_seal(&r, "is left open: nothing is joined to the slot's end");

    r = rig_add(uam_world_new(), "main", 0, 0, 0);
    CHECK(uam_slot_region(r.s, &r.a->dev, uam_machine_space(r.m), "nowhere") == UAM_OK, "a region");
    refuse_seal(&r, "its region nowhere, handed to slot0, is not one of the space's");

    r = rig_add(uam_world_new(), "main", 0, 0, 0);
    CHECK(uam_space_map_ram(uam_machine_space(r.m), "low", CARD + 0x80, 0x100) == UAM_OK, "a RAM");
    refuse_seal(&r, "would overlap region low at the same priority (0) while it is in");
}

/* A detach op that does not keep its promise. */
static void test_left_timer(void)
{
    rig r = rig_new(1, 40);
    r.a->leaves_timer = true;
    log_capture();
    uam_slot_request(r.s, NULL, 0);
    run(&r, 5);
    const char *log = log_release();
    CHECK(strstr(log, "slot0: a left a timer armed for tick"), "logged:\n%s", log);
    uam_world_free(r.w);
}

/* ---- ports: a slot behind a slot -------------------------------------------------------------- */

/* A need of an occupant of slot1 runs through it into slot0's offer, the board's service being
 * what is in slot0. */
static void test_chain(void)
{
    rig r = rig_add(uam_world_new(), "main", 1, 0, 0);
    uam_slot *s = uam_slot_add(r.m, "slot1");
    probe *c = probe_new(r.m, "c", 0xC, 0);
    CHECK(s && c && uam_slot_occupant(s, &c->dev) == UAM_OK
          && uam_slot_port(s, "svc", &uam_port_value, false) == UAM_OK
          && uam_slot_port_to(s, "svc", &c->dev, "svc") == UAM_OK
          && uam_port_join_named(r.m, "slot1:svc", "slot0:val") == UAM_OK, "slot1 into slot0");
    CHECK(uam_slot_initial(s, &c->dev) == UAM_OK, "c in");
    tm_sealed(r.m);
#define HEARS() (uam_port_joined(&c->svc.ref) ? uam_port_call_read(&c->svc) : 0)
    CHECK(HEARS() == 0xA, "c hears a: 0x%llx", (unsigned long long)HEARS());
    uam_slot_request(r.s, &r.b->dev, 0);
    run(&r, 5);
    CHECK(HEARS() == 0xB, "c hears b: 0x%llx", (unsigned long long)HEARS());
    uam_slot_request(s, NULL, 0);
    run(&r, 5);
    CHECK(HEARS() == 0, "c is out");
    uam_slot_request(r.s, NULL, 0);
    run(&r, 5);
    uam_slot_request(s, &c->dev, 0);
    run(&r, 5);
    CHECK(HEARS() == 0, "c is in, slot0 empty");
    uam_slot_request(r.s, &r.a->dev, 0);
    run(&r, 5);
    CHECK(HEARS() == 0xA, "c hears a again");
#undef HEARS
    uam_world_free(r.w);
}

/* ---- snapshots ---------------------------------------------------------------------------------- */

static uint64_t digest(const rig *r)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(r->m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

/* From each of a, b and none in, with a request standing: a snapshot, the changes run past it,
 * restored (into the machine as it is after each number of changes, and into a fresh one of
 * another occupancy), and run on to the same end. */
static void test_snapshot(void)
{
    for (unsigned from = 0; from < 3; from++) {
        rig r = rig_new(1, 40);
        probe *const c[3] = { NULL, r.a, r.b };
        uam_slot_request(r.s, from ? &c[from]->dev : NULL, 0);
        run(&r, 150);
        ram_put(&r, 0x100 + from);
        uam_signal_set(&r.bd->hold, 1);
        const unsigned to = (from + 1) % 3;
        uam_slot_request(r.s, to ? &c[to]->dev : NULL, now(&r) + 70);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "a snapshot");
        const uint64_t at = uam_snapshot_digest(s);
        for (unsigned past = 0; past < 4; past++) {
            char what[80];
            snprintf(what, sizeof(what), "from %u, %u changes past", from, past);
            if (past) {
                run(&r, 100);
                check_in(&r, to, what);
            }
            if (past > 1) {
                const unsigned third = (from + past) % 3;
                uam_slot_request(r.s, third ? &c[third]->dev : NULL, now(&r) + 5);
                run(&r, 90);
                check_in(&r, third, what);
                ram_put(&r, 0x777);
            }
            events[0] = 0;
            CHECK(uam_snapshot_restore(r.m, s) == UAM_OK, "%s: restored", what);
            CHECK(!events[0], "%s: a restore calls no op and no sink: %s", what, events);
            CHECK(digest(&r) == at, "%s: the state it was", what);
            check_in(&r, from, what);
            CHECK(!from || ram_get(&r) == 0x100 + from, "%s: the card's memory", what);
            uam_device *d;
            uint64_t when;
            CHECK(uam_slot_pending(r.s, &d, &when) && d == (to ? &c[to]->dev : NULL)
                  && when == now(&r) + 70, "%s: the request stands again", what);
        }
        run(&r, 500);
        const uint64_t end = digest(&r);
        for (unsigned in = 0; in < 3; in++) {   /* a fresh machine, as it was sealed or run on */
            rig f = rig_new(1, 40);
            uam_slot_request(f.s, in ? &(in == 1 ? f.a : f.b)->dev : NULL, 0);
            run(&f, 33);
            CHECK(uam_snapshot_restore(f.m, s) == UAM_OK, "restored into a fresh machine");
            CHECK(digest(&f) == at, "fresh with %u in: the state it was", in);
            check_in(&f, from, "fresh");
            run(&f, 500);
            check_in(&f, to, "fresh, past the change");
            CHECK(digest(&f) == end, "fresh with %u in: the same end", in);
            uam_world_free(f.w);
        }
        rig o = rig_new(2, 40);   /* another configuration */
        REFUSED(ok(uam_snapshot_restore(o.m, s)), "initial occupant");
        uam_world_free(o.w);
        uam_snapshot_free(s);
        uam_world_free(r.w);
    }
}

/* A world of two, one of which changes its slot after the snapshot: a partial restore puts it
 * back, and leaves the other alone. */
static void test_partial(void)
{
    uam_world *w = uam_world_new();
    rig x = rig_add(w, "x", 1, 40, 0), y = rig_add(w, "y", 2, 40, 0);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    run(&x, 100);
    run(&y, 100);
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a world snapshot");
    const uint64_t at = uam_world_snapshot_digest(ws);
    for (unsigned k = 0; k < 3; k++) {
        unsigned n = 9;
        if (k < 2) {   /* a change carried out; a request made and not carried out */
            uam_slot_request(x.s, k ? &x.b->dev : NULL, now(&x) + 5);
            if (!k)
                run(&x, 50);
        }
        CHECK(uam_world_snapshot_restore_changed(w, ws, &n) == UAM_OK, "restored");
        CHECK(n == (k < 2), "%u: %u machines restored", k, n);
        check_in(&x, 1, "x");
        check_in(&y, 2, "y");
        CHECK(!uam_slot_pending(x.s, NULL, NULL), "%u: no request stands", k);
        uam_world_snapshot *now_ = NULL;
        CHECK(uam_world_snapshot_take(w, &now_) == UAM_OK && uam_world_snapshot_digest(now_) == at,
              "%u: the state it was", k);
        uam_world_snapshot_free(now_);
        CHECK(uam_world_snapshot_restore(w, ws) == UAM_OK, "%u: the baseline again", k);
    }
    uam_world_snapshot_free(ws);
    uam_world_free(w);
}

/* A parked card's record stands still while the machine runs on, the board's lines and the
 * other card at work. */
static void test_parked_still(void)
{
    rig r = rig_new(1, 40);
    run(&r, 100);
    uam_slot_request(r.s, &r.b->dev, 0);
    run(&r, 10);
    uint64_t was[4] = { r.a->count, r.a->heard, r.a->in, (uint64_t)r.a->out.level };
    for (unsigned i = 0; i < 20; i++) {
        uam_signal_set(&r.bd->hold, (int)(i & 1));
        run(&r, 77);
        CHECK(!r.a->t.armed && r.a->count == was[0] && r.a->heard == was[1] && r.a->in == was[2]
              && (uint64_t)r.a->out.level == was[3], "step %u: a parked card's state moved", i);
    }
    CHECK(r.b->count > 30, "b worked: %u", r.b->count);
    uam_world_free(r.w);
}

/* ---- changes from outside ----------------------------------------------------------------------- */

/* The change asked for of s: dev, at tick `when`. */
static bool asked_is(const uam_slot *s, const uam_device *dev, uint64_t when)
{
    uam_device *d = NULL;
    uint64_t t = 0;
    return uam_slot_asked(s, &d, &t) && d == dev && t == when;
}

static void test_outside(void)
{
    rig r = rig_new(1, 40);
    uam_device *a = &r.a->dev, *b = &r.b->dev;
    run(&r, 100);
    const uint64_t at = digest(&r);
    uam_snapshot *s = NULL;
    CHECK(uam_slot_change(r.s, b) == UAM_OK && asked_is(r.s, b, now(&r) + 1), "asked for b");
    check_in(&r, 1, "not entered");
    CHECK(digest(&r) == at && uam_snapshot_take(r.m, &s) == UAM_OK, "in no snapshot");
    run(&r, 2);
    check_in(&r, 2, "entered at the next tick");
    CHECK(!uam_slot_asked(r.s, NULL, NULL), "entered");

    /* Two before the tick: the later; the tick is the first's. */
    CHECK(uam_slot_change(r.s, a) == UAM_OK && uam_slot_change(r.s, NULL) == UAM_OK
          && asked_is(r.s, NULL, now(&r) + 1), "the last asked for counts");
    events[0] = 0;
    run(&r, 2);
    check_in(&r, 0, "taken out");
    CHECK(!strstr(events, "a."), "a was never in: %s", events);

    /* The run's requests: one for the same tick is made first, a later one still made. */
    uam_slot_request(r.s, a, now(&r) + 1);
    CHECK(uam_slot_change(r.s, b) == UAM_OK, "asked for");
    events[0] = 0;
    run(&r, 2);
    check_in(&r, 2, "the request first, then the change");
    CHECK(strstr(events, "a.reset"), "a was in between: %s", events);
    uam_slot_request(r.s, a, now(&r) + 30);
    CHECK(uam_slot_change(r.s, NULL) == UAM_OK, "asked for");
    run(&r, 10);
    check_in(&r, 0, "the change, the request to come");
    run(&r, 25);
    check_in(&r, 1, "the request made");

    /* A restore drops it. */
    CHECK(uam_slot_change(r.s, b) == UAM_OK && uam_snapshot_restore(r.m, s) == UAM_OK
          && !uam_slot_asked(r.s, NULL, NULL), "dropped by a restore");
    run(&r, 5);
    check_in(&r, 1, "never entered");
    CHECK(uam_slot_change(r.s, b) == UAM_OK, "asked for after it");
    run(&r, 2);
    check_in(&r, 2, "after the restore");
    uam_snapshot_free(s);

    rig o = rig_new(1, 0);
    REFUSED(uam_slot_change(r.s, &o.a->dev) != UAM_ERR_INVALID, "a is not one of its occupants (a, b)");
    CHECK(uam_slot_change(NULL, a) == UAM_ERR_INVALID, "no slot");
    uam_world_free(o.w);
    uam_world_free(r.w);
    r = rig_add(uam_world_new(), "main", 1, 0, 0);
    REFUSED(uam_slot_change(r.s, NULL) != UAM_ERR_INVALID, "a change before the world is sealed");
    uam_world_free(r.w);
}

/* A partial restore of a world finds the machine a change was only asked of; on threads there
 * is none. */
static void test_outside_world(void)
{
    uam_world *w = uam_world_new();
    rig x = rig_add(w, "x", 1, 40, 0), y = rig_add(w, "y", 2, 40, 0);
    CHECK(uam_clock_set_hz(uam_machine_clock(x.m), 1000000) == UAM_OK
          && uam_clock_set_hz(uam_machine_clock(y.m), 1000000) == UAM_OK
          && uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, uam_machine_world_span(x.m, 50)), "a run");
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a world snapshot");
    unsigned n = 9;
    CHECK(uam_slot_change(x.s, &x.b->dev) == UAM_OK, "asked of x");
    CHECK(uam_world_snapshot_restore_changed(w, ws, &n) == UAM_OK && n == 1
          && !uam_slot_asked(x.s, NULL, NULL), "dropped: %u machines restored", n);
    CHECK(uam_slot_change(y.s, NULL) == UAM_OK, "asked of y");
    CHECK(!uam_world_run(w, uam_machine_world_span(x.m, 100)), "a run");
    check_in(&x, 1, "x");
    check_in(&y, 0, "y");
    uam_world_snapshot_free(ws);
    uam_world_free(w);

    w = uam_world_new();
    x = rig_add(w, "x", 1, 40, 0), y = rig_add(w, "y", 2, 40, 0);
    uam_clock_set_hz(uam_machine_clock(x.m), 1000000);
    uam_clock_set_hz(uam_machine_clock(y.m), 1000000);
    CHECK(uam_world_add_threaded_runner(w, "runner", NULL) && uam_world_seal(w) == UAM_OK,
          "on threads");
    REFUSED(uam_slot_change(x.s, NULL) != UAM_ERR_ILLEGAL,
            "slot0: a change from outside on threads is refused, as live input is");
    uam_world_free(w);
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_WARN);
    test_changes();
    test_idle();
    test_resets();
    test_refusals();
    test_left_timer();
    test_chain();
    test_snapshot();
    test_partial();
    test_parked_still();
    test_outside();
    test_outside_world();
    printf("test_slot: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

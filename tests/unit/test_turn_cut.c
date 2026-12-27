/*
 * test_turn_cut.c - A time limit pauses the running hart inside its turn (REDESIGN 19.9):
 * a run cut at a time and run on ends in the state of the run that was not cut, whatever
 * the clocks, the harts and the backend; and a world with such a machine gives the turn
 * runner's state on the threaded runner.
 *
 * The machine: N 6502 harts (1 to 4) sharing RAM, and a device whose timer ticks every 37
 * root ticks (1 MHz root); each hart loops reading the device's counter and the low byte of
 * the time (uam_device_now), mixing both into a byte of shared RAM, storing it at an index
 * it bumps (a shared index, so which hart runs when lands in RAM). Clock kinds: the
 * instruction clock (harts in slices), each hart on a cycle clock of its own on unit cost,
 * on its cost table, or on unit cost at 2/3 of the root. Harts in rounds (several on cycle
 * clocks) take turns to a barrier, the round's end or the next timer; the time limit is
 * none: the running hart pauses at it and the next run goes on in that turn. Before that
 * rule a time limit ended every hart's turn, so a cut at T inside a turn reordered the
 * harts' accesses after T (1607 to 1998 of 1999 cuts differed on two to four harts).
 *
 * Checked, each against the run to T = 2000 whole (its world snapshot's digest):
 *   cut       run to T1, then on to T, for T1 swept over 1..T-1
 *   pieces    run in pieces of K ticks to T, K swept
 *   snapshot  run to T1, a world snapshot taken there, restored in a new world, run on to T
 *   wait      the 65C02: hart 0 waits (WAI) between the device's interrupts beside busy
 *             harts: a waiting hart's catch-up pauses at the limit (cut and snapshot)
 *   quantum   rounds of 64 (and of 8, with the timer every 13): cuts on and off a round's end
 * and the world: machine a of N harts on the clock kind, b of one hart, c of one hart that
 * waits with nothing armed and is woken by b's line; cross wires of 3 us; run to 200000
 * ticks (60000 in the short mode) on the turn runner, in one run and in seven, against the
 * threaded runner on two and three workers with perturbation seeds, in one run and in
 * seven: every digest the same.
 *
 * And passive timers (clock.h, uam_clock_arm_passive), from a stand-in presenter: a passive
 * timer every P ticks whose callback reads guest RAM 0..0x2ff (uam_space_read) and chains
 * its tick and a digest of what it read into the host's record of frames:
 *   invisible  the guest's state (the world snapshot's digest) at T the same with and
 *              without it, P 167, 111 and 64, every clock kind, 1 to 3 harts, busy or with
 *              hart 0 waiting between interrupts, interpreter and JIT; a hart that waits
 *              with nothing armed deadlocks at the same tick with and without
 *   frames     the frames (count and chain) the same across single cuts, pieces and
 *              snapshot restores (the presenter re-armed by the clock from the restored
 *              settled tick), and on the interpreter as on the JIT
 *   world      the world above with a presenter on each machine (c parks): the digest the
 *              same with and without on the turn runner, and the frames and digest of the
 *              threaded runner on two and three workers the turn runner's
 *
 * And the limit tested before the barrier (armed): a timer due at T (of the delivery order
 * class, as a world's message) armed before the run to T or after it, as a world takes in a
 * message due at the bound it ran to: the same stop and the same digest at T, and both run
 * on 300 ticks as the run not cut. For every T in 1..100 (1..1500 with --long), every clock
 * kind, 1 to 3 harts, busy, hart 0 waiting between interrupts or every hart waiting (only
 * hart 0 woken: rounds that idle), rounds of 4096, 64 and 8, interpreter and JIT.
 *
 * And steals (steals): the device steals cycles (uam_hart_steal) from each hart in turn at its
 * ticks, 1 to 3 harts on unit cost, on costs and at 2/3 of the root, busy or hart 0 waiting:
 * the run to 160 cut at every tick, and by snapshots, ends as the uncut one.
 *
 * And arrivals (arrivals): what two other machines send a machine of 1 to 3 harts on every
 * clock kind, by cross wires or on a bus, cut at every tick of 241, the senders' own ticks
 * among them.
 *
 * test_turn_cut [cuts | world | passive | armed | steals | arrivals]   the short mode (every clock kind, 1 to 4
 *                                harts, both backends, cuts at a stride and on and beside
 *                                every barrier's tick; the world to 60000 ticks, 4 seeds);
 *                                one part alone (the unit suite's turn-cut, turn-cut-world,
 *                                turn-cut-passive, turn-cut-armed, turn-cut-steals and
 *                                turn-cut-arrivals tests)
 * test_turn_cut ... --long       every cut, every piece length to 150, the world to 200000
 *                                ticks, 40 seeds, a machine of three harts too, T to 1500
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/isa/m6502.h"
#include "uam/snapshot.h"
#include "uam/world.h"

static int n_checks, n_failed;
#define CHECK(c, ...) do { n_checks++; if (!(c)) { n_failed++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); \
    fputc('\n', stderr); } } while (0)

static void die(const char *what)
{
    fprintf(stderr, "test_turn_cut: %s\n", what);
    exit(1);
}

/* ---- the device: a counter ticking every `period` root ticks ----------------------------- */

typedef struct tick {
    uam_device dev;
    uam_timer  t;
    uint64_t   period;
    uint32_t   count;
    uam_signal irq, irq2;
    bool       use_irq;   /* its line: raised at each tick, lowered by a read of the counter */
    uam_timer  msg;       /* a message from outside (armed): armed before or after a run */
    uint64_t   steal;     /* each tick steals 1 to this many cycles from the next hart (0: none) */
} tick;

static void msg_fire(void *ctx) { ((tick *)ctx)->count += 100; }

static void tick_fire(void *ctx)
{
    tick *d = ctx;
    d->count++;
    if (d->steal) {   /* (from the count alone: the same however the run is cut) */
        uam_machine *m = d->dev.brick.machine;
        if (uam_hart_steal(uam_machine_hart(m, d->count % uam_machine_nharts(m)), d->t.when,
                           1 + d->count * 7u % d->steal) != UAM_OK)
            d->count += 1000;   /* a hart that waits long holds as many as it may: counted */
    }
    if (d->use_irq) {
        uam_signal_set(&d->irq, 1);
        uam_signal_set(&d->irq2, d->count & 1);
    }
    uam_clock_arm(uam_machine_clock(d->dev.brick.machine), &d->t, d->t.when + d->period);
}

static uam_status tick_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    tick *d = UAM_CONTAINER_OF(dev, tick, dev);
    *val = off == 0 ? d->count & 0xff : off == 4 ? uam_device_now(dev) & 0xff : 0;
    if (off == 0 && d->use_irq)
        uam_signal_set(&d->irq, 0);
    return UAM_OK;
}

static uam_status tick_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static void tick_save(uam_brick *b, uam_state_writer *w)
{
    tick *d = UAM_CONTAINER_OF(uam_device_of(b), tick, dev);
    uam_state_put_u32(w, d->count);
    uam_state_put_timer(w, &d->t);
    uam_state_put_signal(w, &d->irq);
    uam_state_put_signal(w, &d->irq2);
    uam_state_put_timer(w, &d->msg);
}

static void tick_restore(uam_brick *b, uam_state_reader *r)
{
    tick *d = UAM_CONTAINER_OF(uam_device_of(b), tick, dev);
    d->count = uam_state_get_u32(r);
    uam_state_get_timer(r, &d->t);
    uam_state_get_signal(r, &d->irq);
    uam_state_get_signal(r, &d->irq2);
    uam_state_get_timer(r, &d->msg);
}

static void tick_in(void *ctx, unsigned input, int level)
{
    (void)input; (void)level;
    ((tick *)ctx)->count += 7;   /* a line from another machine changed: into the counter */
}

static const uam_device_ops tick_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,tick", .save = tick_save,
               .restore = tick_restore },
    .read = tick_read, .write = tick_write,
};

/* LDA $D000; EOR $D004; CLC; ADC $10; STA $10; LDX $11; STA $0200,X; INC $11; JMP $0400 */
static const uint8_t program[] = {
    0xAD, 0x00, 0xD0, 0x4D, 0x04, 0xD0, 0x18, 0x65, 0x10, 0x85, 0x10,
    0xA6, 0x11, 0x9D, 0x00, 0x02, 0xE6, 0x11, 0x4C, 0x00, 0x04,
};
/* (the 65C02) CLI; WAI; LDA $D004; CLC; ADC $10; STA $10; LDX $11; STA $0200,X; INC $11;
 * JMP $0401 */
static const uint8_t wprogram[] = {
    0x58, 0xCB, 0xAD, 0x04, 0xD0, 0x18, 0x65, 0x10, 0x85, 0x10,
    0xA6, 0x11, 0x9D, 0x00, 0x02, 0xE6, 0x11, 0x4C, 0x01, 0x04,
};
static const uint8_t vectors[] = { 0x00, 0x04, 0x00, 0x05 };
static const uint8_t irqh[] = { 0xAD, 0x00, 0xD0, 0xE6, 0x20, 0x40 };   /* LDA; INC $20; RTI */

/* ---- one configuration ------------------------------------------------------------------- */

enum { K_INSN, K_UNIT, K_COST, K_FIXED };
static const char *const kind_name[] = { "instruction", "unit", "cost", "2/3" };

typedef struct cfg {
    int      harts, kind;
    bool     jit, wait;      /* wait: hart 0 waits between interrupts (the 65C02) */
    bool     all;            /* (with wait) every hart waits, only hart 0 is woken */
    bool     irq;            /* the device's line to hart 0 */
    uint64_t period, quantum;
    uint64_t steal;          /* the device steals up to this many cycles a tick (0: none) */
} cfg;

static void cfg_name(const cfg *c, char *buf, size_t n)
{
    snprintf(buf, n, "%d hart%s, %s, %s%s%s, timer %llu, quantum %llu, steals %llu", c->harts,
             c->harts > 1 ? "s" : "", kind_name[c->kind], c->jit ? "JIT" : "interpreter",
             c->all ? ", all waiting" : c->wait ? ", waiting" : "", c->irq ? ", interrupt" : "",
             (unsigned long long)c->period, (unsigned long long)c->quantum,
             (unsigned long long)c->steal);
}

static tick *add_machine(uam_world *w, const char *nm, int harts, int kind, bool wait,
                         bool lines, const cfg *c)
{
    uam_machine *m = uam_machine_new(w, nm);
    uam_space *sp = uam_machine_space(m);
    if (!m || uam_space_map_ram(sp, "ram", 0, 0xD000) != UAM_OK
        || uam_space_map_ram(sp, "high", 0xE000, 0x2000) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), 1000000) != UAM_OK)
        die("cannot make a machine");
    if (c->quantum)
        uam_machine_set_quantum(m, c->quantum);
    for (int h = 0; h < harts; h++) {
        char name[16], cname[24];
        snprintf(name, sizeof(name), "hart%d", h);
        snprintf(cname, sizeof(cname), "hart%d.clock", h);
        uam_hart *hart = uam_machine_add_hart(m, name, &uam_isa_m6502);
        if (!hart || uam_m6502_configure(hart, wait ? &uam_m6502_w65c02 : &uam_m6502_nmos)
                     != UAM_OK)
            die("cannot make a hart");
        if (kind != K_INSN) {
            uam_clock *hc = uam_cycle_clock(m, cname, uam_machine_clock(m),
                                            kind == K_FIXED ? 2 : 1, kind == K_FIXED ? 3 : 1);
            if (!hc || uam_hart_set_clock(hart, hc) != UAM_OK
                || uam_hart_set_unit_cost(hart, kind != K_COST) != UAM_OK)
                die("cannot put a hart on a cycle clock");
        }
    }
    tick *d = uam_device_new(m, "tick", sizeof(tick), &tick_ops);
    if (!d)
        die("cannot make the device");
    uam_timer_init(&d->t, tick_fire, d);
    uam_timer_init(&d->msg, msg_fire, d);
    d->msg.order = UAM_TIMER_ORDER_DELIVERY;   /* as a link node delivers a message: its place
                                                * at a tick does not depend on when it was armed */
    uam_signal_init(&d->irq);
    uam_signal_init(&d->irq2);
    uam_line_out(&d->dev.brick, "irq", &d->irq);
    uam_line_out(&d->dev.brick, "irq2", &d->irq2);
    uam_line_in(&d->dev.brick, "in", tick_in, d, 0);
    d->period = c->period;
    d->steal = c->steal;
    d->use_irq = c->irq || lines;
    if (uam_space_map_device(sp, &d->dev, 0xD000, 0x10, NULL) != UAM_OK)
        die("cannot map the device");
    if (c->irq && !lines && uam_wire_named(m, "tick:irq", "hart0:irq0") != UAM_OK)
        die("cannot wire the interrupt");
    uam_machine_set_reset_pc(m, 0x0400);
    return d;
}

/* The guests, after sealing; `armed`: the device's timer runs. */
static void load(tick *d, bool wait, bool jit, bool armed)
{
    uam_machine *m = d->dev.brick.machine;
    uam_bus *bus = uam_machine_bus(m);
    if (wait)
        uam_bus_load_bytes(bus, 0x0400, wprogram, sizeof(wprogram));
    else
        uam_bus_load_bytes(bus, 0x0400, program, sizeof(program));
    uam_bus_load_bytes(bus, 0x0500, irqh, sizeof(irqh));
    uam_bus_load_bytes(bus, 0xFFFC, vectors, sizeof(vectors));
    uam_machine_reset(m, 0x0400);
    if (wait && uam_machine_nharts(m) > 1) {   /* the other harts busy, at $0600 */
        uint8_t p2[sizeof(program)];
        memcpy(p2, program, sizeof(p2));
        p2[sizeof(p2) - 2] = 0x06;   /* JMP $0600 */
        uam_bus_load_bytes(bus, 0x0600, p2, sizeof(p2));
        for (unsigned h = 1; h < uam_machine_nharts(m); h++)
            uam_hart_set_pc(uam_machine_hart(m, h), 0x0600);
    }
    if (jit)
        uam_machine_set_jit(m, true);
    if (armed)
        uam_clock_arm(uam_machine_clock(m), &d->t, d->period);
}

static uam_world *make(const cfg *c, uam_machine **mo)
{
    uam_world *w = uam_world_new();
    if (!w)
        die("cannot make a world");
    tick *d = add_machine(w, "main", c->harts, c->kind, c->wait, false, c);
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    load(d, c->wait, c->jit, true);
    *mo = d->dev.brick.machine;
    return w;
}

static uint64_t digest(uam_world *w)
{
    uam_world_snapshot *ws = NULL;
    if (uam_world_snapshot_take(w, &ws) != UAM_OK)
        die("cannot take a snapshot");
    const uint64_t v = uam_world_snapshot_digest(ws);
    uam_world_snapshot_forget(w, ws);
    uam_world_snapshot_free(ws);
    return v;
}

/* ---- the stand-in presenter: a passive timer every `period` ticks ------------------------ */

typedef struct presenter {
    uam_timer    t;
    uam_machine *m;
    uint64_t     n, chain;   /* frames fired, and a chain of each one's tick and RAM digest */
} presenter;

static uint64_t mix(uint64_t h, uint64_t v)
{
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h * 0xBF58476D1CE4E5B9ull;
}

static void pres_fire(void *ctx)
{
    presenter *p = ctx;
    uint64_t acc = 1469598103934665603ull;
    for (uint64_t a = 0; a < 0x300; a += 8) {
        uint64_t v = 0;
        uam_space_read(uam_machine_space(p->m), a, 8, 0, &v);
        acc = mix(acc, v);
    }
    p->n++;
    p->chain = mix(mix(p->chain, p->t.when), acc);
}

/* A presenter on m every `period` ticks (none for 0); the record carried on from `from`. */
static presenter *pres_new(uam_machine *m, uint64_t period, const presenter *from)
{
    presenter *p = calloc(1, sizeof(*p));
    if (!p)
        die("out of memory");
    p->m = m;
    if (from) {
        p->n = from->n;
        p->chain = from->chain;
    }
    uam_timer_init(&p->t, pres_fire, p);
    if (period && uam_clock_arm_passive(uam_machine_clock(m), &p->t, period) != UAM_OK)
        die("cannot arm a passive timer");
    return p;
}

static void pres_free(presenter *p)
{
    uam_clock_cancel_passive(uam_machine_clock(p->m), &p->t);
    free(p);
}

enum { CUT_ONE, CUT_PIECES, CUT_SNAPSHOT };

/* The digest at T of a run cut as `how` says at t1 (0: whole); with a presenter every
 * `period` ticks (0: none), its frames into *fr (NULL: not kept), and the stop into *why. */
static uint64_t run_p(const cfg *c, int how, uint64_t t1, uint64_t T, uint64_t period,
                      presenter *fr, uam_stop_reason *why, bool armed)
{
    uam_machine *m;
    uam_world *w = uam_world_new();
    if (!w)
        die("cannot make a world");
    tick *d = add_machine(w, "main", c->harts, c->kind, c->wait, false, c);
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    load(d, c->wait, c->jit, armed);
    m = d->dev.brick.machine;
    presenter *p = pres_new(m, period, NULL);
    if (t1 && how == CUT_PIECES) {
        for (uint64_t at = t1; at < T; at += t1) {
            uam_machine_set_max_time(m, at);
            if (uam_machine_run(m, 0) != UAM_STOP_TIME_LIMIT)
                break;
        }
    } else if (t1) {
        uam_machine_set_max_time(m, t1);
        const uam_stop_reason r = uam_machine_run(m, 0);
        if (how == CUT_SNAPSHOT && r == UAM_STOP_TIME_LIMIT) {
            /* restored in a new world, whose presenter the clock re-arms */
            uam_world_snapshot *ws = NULL;
            if (uam_world_snapshot_take(w, &ws) != UAM_OK)
                die("cannot take a snapshot");
            uam_world *w2 = uam_world_new();
            tick *d2 = w2 ? add_machine(w2, "main", c->harts, c->kind, c->wait, false, c) : NULL;
            if (!d2 || uam_world_seal(w2) != UAM_OK)
                die("cannot make a world");
            load(d2, c->wait, c->jit, armed);
            uam_machine *m2 = d2->dev.brick.machine;
            presenter *p2 = pres_new(m2, period, p);
            if (uam_world_snapshot_restore(w2, ws) != UAM_OK)
                die("cannot restore a snapshot");
            uam_world_snapshot_forget(w, ws);
            uam_world_snapshot_free(ws);
            pres_free(p);
            uam_world_free(w);
            w = w2;
            m = m2;
            p = p2;
        }
    }
    uam_machine_set_max_time(m, T);
    const uam_stop_reason r = uam_machine_run(m, 0);
    if (why)
        *why = r;
    else if (r != UAM_STOP_TIME_LIMIT)
        die("a run did not stop at its time limit");
    const uint64_t v = digest(w);
    if (fr) {
        fr->n = p->n;
        fr->chain = p->chain;
        fr->t.when = uam_clock_now(uam_machine_clock(m));   /* (where it stopped) */
    }
    pres_free(p);
    uam_world_free(w);
    return v;
}

/* The digest at T of a run cut as `how` says at t1 (0: whole). */
static uint64_t run(const cfg *c, int how, uint64_t t1, uint64_t T)
{
    uam_machine *m;
    uam_world *w = make(c, &m);
    if (t1 && how == CUT_PIECES) {
        for (uint64_t at = t1; at < T; at += t1) {
            uam_machine_set_max_time(m, at);
            uam_machine_run(m, 0);
        }
    } else if (t1) {
        uam_machine_set_max_time(m, t1);
        uam_machine_run(m, 0);
        if (how == CUT_SNAPSHOT) {   /* restored in a new world, which runs on */
            uam_world_snapshot *ws = NULL;
            if (uam_world_snapshot_take(w, &ws) != UAM_OK)
                die("cannot take a snapshot");
            uam_machine *m2;
            uam_world *w2 = make(c, &m2);
            if (uam_world_snapshot_restore(w2, ws) != UAM_OK)
                die("cannot restore a snapshot");
            uam_world_snapshot_forget(w, ws);
            uam_world_snapshot_free(ws);
            uam_world_free(w);
            w = w2;
            m = m2;
        }
    }
    uam_machine_set_max_time(m, T);
    if (uam_machine_run(m, 0) != UAM_STOP_TIME_LIMIT)
        die("a run did not stop at its time limit");
    const uint64_t v = digest(w);
    uam_world_free(w);
    return v;
}

static bool long_mode;
static unsigned armed_total, armed_pause;   /* the armed part's pauses, and those that differ */

/* Cuts at a stride, and on every timer's tick and a tick either side (a barrier, where the
 * rule tests the barrier first), and on every round's end and a tick either side. */
static bool cut_here(const cfg *c, uint64_t t1)
{
    if (long_mode || t1 % 7 == 3)
        return true;
    const uint64_t p = c->period, q = c->quantum ? c->quantum : 4096;
    const uint64_t rp = t1 % p, rq = t1 % q;
    return rp <= 1 || rp == p - 1 || rq <= 1 || rq == q - 1;
}

static void sweep(const cfg *c, int how, uint64_t T)
{
    char name[160];
    cfg_name(c, name, sizeof(name));
    const uint64_t whole = run(c, 0, 0, T);
    CHECK(whole == run(c, 0, 0, T), "%s: the whole run repeated differs", name);
    unsigned tried = 0, bad = 0;
    uint64_t first = 0;
    const uint64_t top = how == CUT_PIECES ? (long_mode ? 150 : 60) : T - 1;
    for (uint64_t t1 = 1; t1 <= top; t1++) {
        if (how != CUT_PIECES && !cut_here(c, t1))
            continue;
        if (how == CUT_PIECES && !long_mode && t1 > 12 && t1 % 5 != 1)
            continue;
        tried++;
        if (run(c, how, t1, T) != whole && !bad++)
            first = t1;
    }
    static const char *const how_name[] = { "cut at", "pieces of", "snapshot at" };
    CHECK(bad == 0, "%s: %u of %u runs (%s T1, then on to %llu) differ from the whole run, "
          "the first at %llu", name, bad, tried, how_name[how], (unsigned long long)T,
          (unsigned long long)first);
}

/* ---- the world ----------------------------------------------------------------------------- */

static uint64_t world_period;   /* a presenter on each machine every so many ticks (0: none) */
static uint64_t world_frames;   /* their frames' chains, mixed, of the last world_run */

static uint64_t world_run(const cfg *c, unsigned workers, uint64_t seed, int pieces,
                          uint64_t T)
{
    uam_world *w = uam_world_new();
    if (!w)
        die("cannot make a world");
    tick *a = add_machine(w, "a", c->harts, c->kind, false, true, c);
    tick *b = add_machine(w, "b", 1, K_INSN, false, true, c);
    tick *cc = add_machine(w, "c", 1, K_INSN, true, false, c);   /* waits, nothing armed */
    if (uam_wire_cross_named(w, "a/tick:irq", "b/tick:in", 3000000) != UAM_OK
        || uam_wire_cross_named(w, "b/tick:irq", "a/tick:in", 3000000) != UAM_OK
        || uam_wire_cross_named(w, "b/tick:irq2", "c/tick:in", 3000000) != UAM_OK)
        die("cannot draw the cross wires");
    if (workers) {
        uam_threaded_runner_config tc = { .threads = workers, .perturb_seed = seed };
        if (!uam_world_add_threaded_runner(w, "runner", &tc))
            die("cannot place the threaded runner");
    }
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal the world");
    load(a, false, c->jit, true);
    load(b, false, c->jit, true);
    load(cc, true, c->jit, false);
    uam_machine *ma = a->dev.brick.machine;
    presenter *pr[3] = { NULL, NULL, NULL };
    if (world_period) {
        pr[0] = pres_new(ma, world_period, NULL);
        pr[1] = pres_new(b->dev.brick.machine, world_period, NULL);
        pr[2] = pres_new(cc->dev.brick.machine, world_period, NULL);
    }
    for (int k = 1; k < pieces; k++)
        uam_world_run(w, uam_machine_world_span(ma, T * (uint64_t)k / (uint64_t)pieces));
    uam_world_run(w, uam_machine_world_span(ma, T));
    const uint64_t v = digest(w);
    world_frames = 0;
    for (int k = 0; k < 3; k++)
        if (pr[k]) {
            world_frames = mix(mix(world_frames, pr[k]->n), pr[k]->chain);
            pres_free(pr[k]);
        }
    uam_world_free(w);
    return v;
}

static void world_check(const cfg *c)
{
    char name[160];
    cfg_name(c, name, sizeof(name));
    const uint64_t T = long_mode ? 200000 : 60000;
    const uint64_t ref = world_run(c, 0, 0, 1, T);
    CHECK(world_run(c, 0, 0, 7, T) == ref, "world, a of %s: the turn runner in seven runs "
          "differs from one", name);
    const unsigned seeds = long_mode ? 40 : 4;
    for (unsigned workers = 2; workers <= 3; workers++) {
        unsigned bad = 0, tried = 0;
        for (unsigned s = 0; s < seeds; s++)
            for (int pieces = 1; pieces <= 7; pieces += 6) {
                tried++;
                bad += world_run(c, workers, s, pieces, T) != ref;
            }
        CHECK(bad == 0, "world, a of %s: %u of %u threaded runs on %u workers (seeds 0 to %u, "
              "in one run and in seven) differ from the turn runner", name, bad, tried, workers,
              seeds - 1);
    }
}

/* ---- passive timers ---------------------------------------------------------------------- */

/* The guest's state at T the same with a presenter every `period` ticks as without. */
static void passive_invisible(const cfg *c, uint64_t period, uint64_t T)
{
    char name[160];
    cfg_name(c, name, sizeof(name));
    presenter fr = { .n = 0 };
    const uint64_t without = run_p(c, CUT_ONE, 0, T, 0, NULL, NULL, true);
    const uint64_t with = run_p(c, CUT_ONE, 0, T, period, &fr, NULL, true);
    CHECK(with == without && fr.n > 0, "%s: a presenter every %llu ticks: the guest's state "
          "%016llx, %016llx without (%llu frames)", name, (unsigned long long)period,
          (unsigned long long)with, (unsigned long long)without, (unsigned long long)fr.n);
}

/* One hart that waits with nothing armed: the same stop at the same tick, and the same state,
 * with a presenter as without. */
static void passive_deadlock(int kind, bool jit, uint64_t T)
{
    const cfg c = { .harts = 1, .kind = kind, .jit = jit, .wait = true, .irq = true,
                    .period = 37 };
    char name[160];
    cfg_name(&c, name, sizeof(name));
    presenter fa = { .n = 0 }, fb = { .n = 0 };
    uam_stop_reason ra, rb;
    const uint64_t da = run_p(&c, CUT_ONE, 0, T, 0, &fa, &ra, false);
    const uint64_t db = run_p(&c, CUT_ONE, 0, T, 167, &fb, &rb, false);
    CHECK(ra == UAM_STOP_DEADLOCK && rb == ra && fa.t.when == fb.t.when && da == db,
          "%s, nothing armed: stop %d at %llu without a presenter, %d at %llu with (state %s)",
          name, (int)ra, (unsigned long long)fa.t.when, (int)rb, (unsigned long long)fb.t.when,
          da == db ? "the same" : "differs");
}

/* Cuts as cut_here, and on every frame's tick and a tick either side. */
static bool pcut_here(const cfg *c, uint64_t period, uint64_t t1)
{
    const uint64_t rp = t1 % period;
    return cut_here(c, t1) || rp <= 1 || rp == period - 1;
}

/* The frames, and the guest's state, of the run to T cut as `how` says: the whole run's.
 * *whole: the whole run's frames (for the backends' comparison). */
static void passive_frames(const cfg *c, int how, uint64_t period, uint64_t T,
                           presenter *whole)
{
    char name[160];
    cfg_name(c, name, sizeof(name));
    const uint64_t dw = run_p(c, CUT_ONE, 0, T, period, whole, NULL, true);
    unsigned tried = 0, bad = 0;
    uint64_t first = 0;
    const uint64_t top = how == CUT_PIECES ? (long_mode ? 150 : 60) : T - 1;
    for (uint64_t t1 = 1; t1 <= top; t1++) {
        if (how != CUT_PIECES && !pcut_here(c, period, t1))
            continue;
        if (how == CUT_PIECES && !long_mode && t1 > 12 && t1 % 5 != 1)
            continue;
        tried++;
        presenter fr = { .n = 0 };
        const uint64_t d = run_p(c, how, t1, T, period, &fr, NULL, true);
        if ((d != dw || fr.n != whole->n || fr.chain != whole->chain) && !bad++)
            first = t1;
    }
    static const char *const how_name[] = { "cut at", "pieces of", "snapshot at" };
    CHECK(bad == 0, "%s, a presenter every %llu ticks: %u of %u runs (%s T1, then on to %llu) "
          "differ from the whole run in frames or state, the first at %llu", name,
          (unsigned long long)period, bad, tried, how_name[how], (unsigned long long)T,
          (unsigned long long)first);
}

static void passive_world(const cfg *c)
{
    char name[160];
    cfg_name(c, name, sizeof(name));
    const uint64_t T = long_mode ? 200000 : 60000;
    world_period = 0;
    const uint64_t without = world_run(c, 0, 0, 1, T);
    world_period = 1009;
    const uint64_t ref = world_run(c, 0, 0, 1, T), fref = world_frames;
    CHECK(ref == without, "world, a of %s, presenters every %llu ticks: the guest's state "
          "differs from the run without", name, (unsigned long long)world_period);
    CHECK(world_run(c, 0, 0, 7, T) == ref && world_frames == fref, "world, a of %s, "
          "presenters: the turn runner in seven runs differs from one", name);
    const unsigned seeds = long_mode ? 40 : 4;
    for (unsigned workers = 2; workers <= 3; workers++) {
        unsigned bad = 0, tried = 0;
        for (unsigned sd = 0; sd < seeds; sd++)
            for (int pieces = 1; pieces <= 7; pieces += 6) {
                tried++;
                bad += world_run(c, workers, sd, pieces, T) != ref || world_frames != fref;
            }
        CHECK(bad == 0, "world, a of %s, presenters: %u of %u threaded runs on %u workers "
              "differ from the turn runner in frames or state", name, bad, tried, workers);
    }
    world_period = 0;
}

static void passive_part(uint64_t T)
{
    static const uint64_t periods[] = { 167, 111, 64 };
    for (int jit = 0; jit <= 1; jit++)
        for (int kind = K_INSN; kind <= K_FIXED; kind++) {
            for (int harts = 1; harts <= 3; harts++)
                for (int wait = 0; wait <= 1; wait++)
                    for (unsigned k = 0; k < 3; k++) {
                        const cfg c = { .harts = harts, .kind = kind, .jit = jit, .wait = wait,
                                        .irq = wait, .period = 37 };
                        passive_invisible(&c, periods[k], T);
                    }
            passive_deadlock(kind, jit, T);
        }
    /* frames across cuts, pieces and restores; interpreter = JIT */
    for (int kind = K_INSN; kind <= K_FIXED; kind++)
        for (int harts = 1; harts <= 3; harts++)
            for (int wait = 0; wait <= 1; wait++) {
                presenter w[2][3];
                for (int jit = 0; jit <= 1; jit++) {
                    const cfg c = { .harts = harts, .kind = kind, .jit = jit, .wait = wait,
                                    .irq = wait, .period = 37 };
                    passive_frames(&c, CUT_ONE, 111, T, &w[jit][0]);
                    passive_frames(&c, CUT_PIECES, 111, T, &w[jit][1]);
                    passive_frames(&c, CUT_SNAPSHOT, 111, T, &w[jit][2]);
                }
                const cfg c = { .harts = harts, .kind = kind, .wait = wait, .irq = wait,
                                .period = 37 };
                char name[160];
                cfg_name(&c, name, sizeof(name));
                CHECK(w[0][0].n == w[1][0].n && w[0][0].chain == w[1][0].chain,
                      "%s: the frames on the JIT differ from the interpreter's", name);
            }
    for (int jit = 0; jit <= 1; jit++)
        for (int kind = K_INSN; kind <= K_FIXED; kind++) {
            const cfg c = { .harts = 2, .kind = kind, .jit = jit, .period = 37 };
            passive_world(&c);
        }
}

/* ---- the pause state whoever armed a timer at the limit when ------------------------------ */

/* The machine of `c` in a world of its own, its device's message timer not armed. */
static tick *armed_make(const cfg *c, uam_world **wo)
{
    uam_world *w = uam_world_new();
    if (!w)
        die("cannot make a world");
    tick *d = add_machine(w, "main", c->harts, c->kind, c->wait, false, c);
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    load(d, c->wait, c->jit, true);
    if (c->all)   /* every hart runs the waiting program (only hart 0 is woken): rounds idle */
        for (unsigned h = 1; h < uam_machine_nharts(d->dev.brick.machine); h++)
            uam_hart_set_pc(uam_machine_hart(d->dev.brick.machine, h), 0x0400);
    *wo = w;
    return d;
}

static uam_stop_reason armed_run(tick *d, uint64_t t)
{
    uam_machine *m = d->dev.brick.machine;
    uam_machine_set_max_time(m, t);
    return uam_machine_run(m, 0);
}

static void armed_arm(tick *d, uint64_t t)
{
    uam_clock_arm(uam_machine_clock(d->dev.brick.machine), &d->msg, t);
}

/* For every T in 1..N: A, the message at T armed, run to T; B, run to T, the message at T
 * armed (as a world takes in a message due at the bound it ran to): the same stop and digest.
 * Then both run on to T + 300, each the run to there whole. */
static void armed_check(const cfg *c, uint64_t N)
{
    char name[160];
    cfg_name(c, name, sizeof(name));
    unsigned pd = 0, cd = 0;
    uint64_t first = 0;
    for (uint64_t T = 1; T <= N; T++) {
        const uint64_t E = T + 300;
        uam_world *wa, *wb, *ww;
        tick *a = armed_make(c, &wa), *b = armed_make(c, &wb), *x = armed_make(c, &ww);
        armed_arm(a, T);
        const uam_stop_reason ra = armed_run(a, T);
        const uam_stop_reason rb = armed_run(b, T);
        armed_arm(b, T);
        if (ra != rb || digest(wa) != digest(wb)) {
            if (!pd)
                first = T;
            pd++;
        }
        armed_arm(x, T);
        armed_run(x, E);
        armed_run(a, E);
        armed_run(b, E);
        const uint64_t dw = digest(ww);
        if (digest(wa) != dw || digest(wb) != dw)
            cd++;
        uam_world_free(wa);
        uam_world_free(wb);
        uam_world_free(ww);
        armed_total++;
    }
    armed_pause += pd;
    CHECK(pd == 0, "armed, %s: the pause at T differs at %u of %llu T (the first %llu) by "
          "whether the timer at T was armed before or after the run", name, pd,
          (unsigned long long)N, (unsigned long long)first);
    CHECK(cd == 0, "armed, %s: the run on differs from the whole run at %u of %llu T", name, cd,
          (unsigned long long)N);
}

static void armed_part(void)
{
    const uint64_t N = long_mode ? 1500 : 100;
    for (int jit = 0; jit <= 1; jit++)
        for (int kind = K_INSN; kind <= K_FIXED; kind++)
            for (int harts = 1; harts <= 3; harts++)
                for (int wait = 0; wait <= 2; wait++)
                    for (int qi = 0; qi < 3; qi++) {
                        const cfg c = { .harts = harts, .kind = kind, .jit = jit,
                                        .wait = wait != 0, .all = wait == 2, .irq = wait != 0,
                                        .period = 37, .quantum = qi == 2 ? 8 : qi ? 64 : 0 };
                        armed_check(&c, N);
                    }
    printf("test_turn_cut armed: %u pauses, %u differ by when the timer at T was armed\n",
           armed_total, armed_pause);
}

/* ---- steals ------------------------------------------------------------------------------ */

/* The device steals cycles from each hart in turn (uam_hart_steal), harts without bus timing:
 * each steal taken whole at an instruction boundary, or kept while a hart waits. The run to T
 * cut at every tick, and by snapshots restored in a new world: the uncut run's state each
 * time. And the steals reach it: without them the state is another. */
static void steals_part(uint64_t T)
{
    static const struct { uint64_t steal, period, quantum; } v[] = {
        { 12, 37, 0 }, { 40, 53, 64 }, { 9, 13, 8 } };
    for (int jit = 0; jit <= 1; jit++)
        for (int kind = K_UNIT; kind <= K_FIXED; kind++)
            for (int harts = 1; harts <= 3; harts++)
                for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++) {
                    const bool wait = harts == 2 && k != 1;
                    cfg c = { .harts = harts, .kind = kind, .jit = jit, .wait = wait,
                              .irq = wait, .period = v[k].period, .quantum = v[k].quantum,
                              .steal = v[k].steal };
                    char name[160];
                    cfg_name(&c, name, sizeof(name));
                    const uint64_t with = run(&c, CUT_ONE, 0, T);
                    unsigned bad = 0;
                    uint64_t first = 0;
                    for (uint64_t t1 = 1; t1 < T; t1++)
                        if (run(&c, CUT_ONE, t1, T) != with && !bad++)
                            first = t1;
                    CHECK(bad == 0, "%s: %u of the %llu cuts differ from the whole run, the first "
                          "at %llu", name, bad, (unsigned long long)T - 1,
                          (unsigned long long)first);
                    sweep(&c, CUT_SNAPSHOT, T);
                    c.steal = 0;
                    CHECK(run(&c, CUT_ONE, 0, T) != with, "%s: the steals change nothing", name);
                }
}

/* ---- arrivals ---------------------------------------------------------------------------- */

/*
 * What arrives from other machines at a machine in rounds. A timer fires once every hart has
 * reached it, when the timeline already reads as far as the one furthest on (REDESIGN 19.9):
 * an event due in between is not due yet, and is handed over at its own tick, in a later
 * round. Handed over with the earlier one, as it was until clean-up stage 8, it came sooner
 * where it had already arrived than where the run was cut before it was sent.
 *
 * The taker, in machine a, counts what it hears on a line from each of two senders (or on
 * its port, on their bus) and chains the time and the sender of each. The senders tick every
 * 4 and 5 us (or 7 and 9), every way in takes 5 us; the world is cut at every us, so at a sender's tick,
 * before it has sent, among them: a then runs to that event's very tick, without it.
 *
 * And a machine whose time rests past its limit (the clock at 2/3 of the root) hears what is
 * due exactly at the limit as if it had come before the run: it was late, until the same
 * stage, which marks a message and hands it over at once.
 */
typedef struct taker {
    uam_device     dev;
    uam_link_port *port;
    uam_timer      t;              /* a sender's: every `period` */
    uint64_t       period, count, chain;
    uam_signal     out;
} taker;

static void taker_in(void *ctx, unsigned input, int level)
{
    taker *d = ctx;
    d->count++;
    d->chain = mix(mix(d->chain, uam_clock_now(uam_machine_clock(d->dev.brick.machine))),
                   input * 2 + (level != 0));
}

static bool taker_can(void *ctx) { (void)ctx; return true; }

static void taker_rx(void *ctx, const uam_link_msg *msg)
{
    taker_in(ctx, msg->src, 1);
}

static void taker_fire(void *ctx)
{
    taker *d = ctx;
    if (d->port) {
        const uint8_t b = (uint8_t)d->count++;
        uam_link_send(d->port, 0, 0, UAM_LINK_DATA, &b, 1);
    } else {
        uam_signal_set(&d->out, !d->out.level);
    }
    uam_clock_arm(uam_machine_clock(d->dev.brick.machine), &d->t, d->t.when + d->period);
}

static void taker_save(uam_brick *b, uam_state_writer *w)
{
    taker *d = UAM_CONTAINER_OF(uam_device_of(b), taker, dev);
    uam_state_put_u64(w, d->count);
    uam_state_put_u64(w, d->chain);
    uam_state_put_signal(w, &d->out);
    uam_state_put_timer(w, &d->t);
}

static void taker_restore(uam_brick *b, uam_state_reader *r)
{
    taker *d = UAM_CONTAINER_OF(uam_device_of(b), taker, dev);
    d->count = uam_state_get_u64(r);
    d->chain = uam_state_get_u64(r);
    uam_state_get_signal(r, &d->out);
    uam_state_get_timer(r, &d->t);
}

static const uam_device_ops taker_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,taker", .save = taker_save,
               .restore = taker_restore },
};

static taker *add_taker(uam_machine *m, uint64_t period, bool bus)
{
    taker *d = uam_device_new(m, "taker", sizeof(taker), &taker_ops);
    if (!d)
        die("cannot make the taker");
    d->period = period;
    uam_timer_init(&d->t, taker_fire, d);
    uam_signal_init(&d->out);
    uam_line_out(&d->dev.brick, "out", &d->out);
    uam_line_in(&d->dev.brick, "in0", taker_in, d, 0);
    uam_line_in(&d->dev.brick, "in1", taker_in, d, 1);
    if (bus) {
        d->port = uam_machine_add_link_port(m, "net", "net", 5000000);
        if (!d->port)
            die("cannot add a link port");
        uam_link_port_set_frontend(d->port, taker_can, taker_rx, NULL, d);
    }
    return d;
}

/* The world run to cut (0: not cut), then to T: its digest; what a heard in *heard. */
static uint64_t arrivals_run(const cfg *c, bool bus, const uint64_t period[2], uint64_t cut,
                             uint64_t T, uint64_t *heard)
{
    uam_world *w = uam_world_new();
    if (!w)
        die("cannot make a world");
    tick *m[3];
    taker *k[3];
    static const char *const nm[] = { "a", "b", "c" };
    for (int i = 0; i < 3; i++) {
        m[i] = add_machine(w, nm[i], i ? 1 : c->harts, i ? K_INSN : c->kind, false, false, c);
        k[i] = add_taker(m[i]->dev.brick.machine, i ? period[i - 1] : 0, bus);
    }
    if (!bus && (uam_wire_cross_named(w, "b/taker:out", "a/taker:in0", 5000000) != UAM_OK
                 || uam_wire_cross_named(w, "c/taker:out", "a/taker:in1", 5000000) != UAM_OK))
        die("cannot draw the cross wires");
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal the world");
    for (int i = 0; i < 3; i++) {
        load(m[i], false, c->jit, i == 0);
        if (i)
            uam_clock_arm(uam_machine_clock(m[i]->dev.brick.machine), &k[i]->t, k[i]->period);
    }
    uam_machine *ma = m[0]->dev.brick.machine;
    if (cut)
        uam_world_run(w, uam_machine_world_span(ma, cut));
    uam_world_run(w, uam_machine_world_span(ma, T));
    *heard = k[0]->count;
    const uint64_t v = digest(w);
    uam_world_free(w);
    return v;
}

static void arrivals_part(void)
{
    static const uint64_t period[][2] = { { 4, 5 }, { 7, 9 } };
    const uint64_t T = long_mode ? 1500 : 241;   /* (a send at 236; at 2/3 the hart rests at 242) */
    for (int bus = 0; bus <= 1; bus++)
        for (int kind = K_INSN; kind <= K_FIXED; kind++)
            for (int harts = 1; harts <= 3; harts++)
                for (int p = 0; p < 2; p++)
                    for (int jit = 0; jit <= 1; jit++) {
                        if (!long_mode && jit != ((harts + p) & 1))
                            continue;   /* (each backend on every kind and way in) */
                        const cfg c = { .harts = harts, .kind = kind, .jit = jit, .period = 37,
                                        .quantum = harts == 3 ? 16 : 0,
                                        .steal = kind == K_COST ? 12 : 0 };
                        char name[160];
                        cfg_name(&c, name, sizeof(name));
                        uint64_t heard = 0, h = 0, first = 0;
                        const uint64_t whole = arrivals_run(&c, bus, period[p], 0, T, &heard);
                        unsigned bad = 0;
                        for (uint64_t cut = 1; cut < T; cut++)
                            if (arrivals_run(&c, bus, period[p], cut, T, &h) != whole && !bad++)
                                first = cut;
                        CHECK(heard > T / period[p][1], "arrivals, %s: %llu heard", name,
                              (unsigned long long)heard);
                        CHECK(bad == 0, "arrivals by %s every %llu and %llu, %s: %u of the %llu "
                              "cuts differ from the whole run, the first at %llu",
                              bus ? "a bus" : "cross wires", (unsigned long long)period[p][0],
                              (unsigned long long)period[p][1], name, bad,
                              (unsigned long long)T - 1, (unsigned long long)first);
                    }
}

int main(int argc, char **argv)
{
    bool cuts = true, world = true, passive = true, armed = true, steals = true;
    bool arrivals = true;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--long"))
            long_mode = true;
        else if (!strcmp(argv[i], "cuts"))
            world = passive = armed = steals = arrivals = false;
        else if (!strcmp(argv[i], "world"))
            cuts = passive = armed = steals = arrivals = false;
        else if (!strcmp(argv[i], "passive"))
            cuts = world = armed = steals = arrivals = false;
        else if (!strcmp(argv[i], "armed"))
            cuts = world = passive = steals = arrivals = false;
        else if (!strcmp(argv[i], "steals"))
            cuts = world = passive = armed = arrivals = false;
        else if (!strcmp(argv[i], "arrivals"))
            cuts = world = passive = armed = steals = false;
        else {
            fprintf(stderr, "usage: test_turn_cut [cuts | world | passive | armed | steals | "
                    "arrivals] [--long]\n");
            return 2;
        }
    }
    const uint64_t T = 2000;
    for (int jit = 0; jit <= 1 && cuts; jit++) {
        for (int kind = K_INSN; kind <= K_FIXED; kind++)
            for (int harts = 1; harts <= 4; harts++) {
                if (!long_mode && kind == K_INSN && harts > 2)
                    continue;
                const cfg c = { .harts = harts, .kind = kind, .jit = jit, .period = 37 };
                sweep(&c, CUT_ONE, T);
                if (harts > 1 && (long_mode || harts <= 3)) {
                    sweep(&c, CUT_PIECES, T);
                    sweep(&c, CUT_SNAPSHOT, T);
                }
            }
        for (int kind = K_UNIT; kind <= K_FIXED; kind++) {
            /* hart 0 waits between the device's interrupts beside a busy hart */
            const cfg wc = { .harts = 2, .kind = kind, .jit = jit, .wait = true, .irq = true,
                             .period = 37 };
            sweep(&wc, CUT_ONE, T);
            sweep(&wc, CUT_SNAPSHOT, T);
            /* the interrupt to hart 0 of busy harts; rounds of 64 on three harts; rounds of 8
             * with the timer every 13 */
            const cfg ic = { .harts = 2, .kind = kind, .jit = jit, .irq = true, .period = 37 };
            const cfg q64 = { .harts = 3, .kind = kind, .jit = jit, .period = 37, .quantum = 64 };
            const cfg q8 = { .harts = 2, .kind = kind, .jit = jit, .period = 13, .quantum = 8 };
            sweep(&ic, CUT_ONE, T);
            sweep(&q64, CUT_ONE, T);
            sweep(&q8, CUT_ONE, T);
        }
    }
    for (int jit = 0; jit <= 1 && world; jit++)
        for (int kind = K_INSN; kind <= K_FIXED; kind++) {
            const cfg c = { .harts = 2, .kind = kind, .jit = jit, .period = 37 };
            world_check(&c);
            if (long_mode && kind != K_INSN) {
                const cfg c3 = { .harts = 3, .kind = kind, .jit = jit, .period = 37 };
                world_check(&c3);
            }
        }
    if (passive)
        passive_part(T);
    if (armed)
        armed_part();
    if (steals)
        steals_part(long_mode ? T : 160);
    if (arrivals)
        arrivals_part();
    const int parts = cuts + world + passive + armed + steals + arrivals;
    printf("test_turn_cut%s%s: %d checks, %d failed\n", parts > 1 ? "" : cuts ? " cuts" :
           world ? " world" : passive ? " passive" : armed ? " armed" : steals ? " steals" : " arrivals", long_mode ? " --long" : "",
           n_checks, n_failed);
    return n_failed ? 1 : 0;
}

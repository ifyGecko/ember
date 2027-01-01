/*
 * test_line_restore.c - A restore drives no line (uam/state.h, uam/wire.h): what a device's
 * restore does to its outputs changes their levels and reaches no input, so that no edge, no
 * interrupt and no reset comes of a restore.
 *
 * The line is the test memory's (boards/busram.c), which restores its output with
 * uam_signal_set, as a board's own device may. It rises at a tick of its timer and stays
 * high until the guest lowers it. It runs into the machine's reset inputs, a reset domain's,
 * an edge-latching interrupt controller placed before or after it, and through a fan-out and
 * a wired-OR into both; and into another machine of the world through a cross wire. Each run
 * is cut at every tick before, while and after the line is high; the snapshot is restored on
 * a fresh machine and in place (over a machine whose line is high, and one whose line is
 * low), on the interpreter and the JIT, and must hold what was saved and end as the run that
 * was not cut.
 */
#include "queued.h"   /* the -queued and -threaded builds (tests/meson.build) */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "busram.h"
#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/port.h"
#include "uam/snapshot.h"
#include "uam/state.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            if (n_failed++ < 40) {                                         \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

/* ---- an edge-latching interrupt controller ---------------------------------------------- */

/* A rise of "in" latches; "out" is high while latched; a write acknowledges, whatever the
 * level of "in". It restores its output as state.h says, without a call. */
typedef struct edgec {
    uam_device dev;
    uam_signal out;
    bool       level, latched;
} edgec;

static edgec *to_edgec(uam_brick *b) { return (edgec *)uam_device_of(b); }

static void edgec_in(void *ctx, unsigned input, int level)
{
    (void)input;
    edgec *e = ctx;
    e->latched |= level && !e->level;
    e->level = level != 0;
    uam_signal_set(&e->out, e->latched);
}

static uam_status edgec_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off, (void)size, (void)v;
    edgec *e = (edgec *)d;
    e->latched = false;
    uam_signal_set(&e->out, 0);
    return UAM_OK;
}

static uam_status edgec_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)off, (void)size;
    *v = ((edgec *)d)->latched;
    return UAM_OK;
}

static void edgec_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    edgec *e = to_edgec(b);
    e->latched = false;
    uam_signal_set(&e->out, 0);
}

static void edgec_save(uam_brick *b, uam_state_writer *w)
{
    const edgec *e = to_edgec(b);
    uam_state_put_bool(w, e->level);
    uam_state_put_bool(w, e->latched);
    uam_state_put_signal(w, &e->out);
}

static void edgec_restore(uam_brick *b, uam_state_reader *r)
{
    edgec *e = to_edgec(b);
    e->level = uam_state_get_bool(r);
    e->latched = uam_state_get_bool(r);
    uam_state_get_signal(r, &e->out);
}

static const uam_device_ops edgec_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-edge", .reset = edgec_reset,
               .save = edgec_save, .restore = edgec_restore },
    .read = edgec_read, .write = edgec_write,
};

/* ---- the guest ---------------------------------------------------------------------------- */

#define RAM   0x80000000u
#define DATA  0x80001000u   /* +0 starts, +4 loops, +8 interrupts */
#define LINE  0x10000000u   /* the test memory: bit 0 written at +0 is the line */
#define EDGE  0x10001000u
#define RAISE 90u           /* the line rises at this tick */
#define END   330u

enum { T0 = 5, T1 = 6, T2 = 7, S0 = 8, S1 = 9, S2 = 18, T3 = 28, T4 = 29 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return (uint32_t)(imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_addi(unsigned rd, unsigned rs1, int imm) { return rv_i(0x13, 0, rd, rs1, imm); }
static uint32_t rv_lw(unsigned rd, unsigned rs1, int imm) { return rv_i(0x03, 2, rd, rs1, imm); }
static uint32_t rv_csrw(unsigned csr, unsigned rs1) { return rv_i(0x73, 1, 0, rs1, (int)csr); }
static uint32_t rv_s(unsigned f3, unsigned rs2, unsigned rs1, int imm)
{
    return (uint32_t)(imm >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
         | (uint32_t)(imm & 31) << 7 | 0x23;
}
static uint32_t rv_bnez(unsigned rs, int off)
{
    return (uint32_t)(off >> 12 & 1) << 31 | (uint32_t)(off >> 5 & 63) << 25 | rs << 15 | 1u << 12
         | (uint32_t)(off >> 1 & 15) << 8 | (uint32_t)(off >> 11 & 1) << 7 | 0x63;
}
static uint32_t rv_j(int off)
{
    const uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20 | (u >> 12 & 0xFF) << 12 | 0x6F;
}
static uint32_t rv_lui(unsigned rd, uint32_t v) { return (v & 0xFFFFF000u) | rd << 7 | 0x37; }

/* Start: counted, interrupts on. Then a loop, counted, which lowers the line each 16th
 * time. An interrupt: counted, acknowledged; the line stays as it is. */
static void put_guest(uam_machine *m)
{
    enum { HANDLER = 0x100 };
    const uint32_t boot[] = {
        rv_lui(S0, DATA), rv_lui(S1, LINE), rv_lui(S2, EDGE),
        rv_lw(T0, S0, 0), rv_addi(T0, T0, 1), rv_s(2, T0, S0, 0),
        rv_lui(T0, RAM), rv_addi(T0, T0, HANDLER), rv_csrw(0x305, T0),         /* mtvec */
        rv_lui(T0, 0x1000), rv_addi(T0, T0, -0x800), rv_csrw(0x304, T0),       /* mie.MEIE */
        rv_addi(T0, 0, 8), rv_csrw(0x300, T0),                                 /* mstatus.MIE */
        /* loop: */
        rv_lw(T1, S0, 4), rv_addi(T1, T1, 1), rv_s(2, T1, S0, 4),
        rv_i(0x13, 7, T2, T1, 15), rv_bnez(T2, 8), rv_s(0, 0, S1, 0), rv_j(-24),
    };
    const uint32_t handler[] = {
        rv_lw(T3, S0, 8), rv_addi(T3, T3, 1), rv_s(2, T3, S0, 8), rv_s(2, 0, S2, 0), 0x30200073,
    };
    uint8_t *ram = uam_bus_region(uam_machine_bus(m), "ram")->host;
    memcpy(ram, boot, sizeof(boot));
    memcpy(ram + HANDLER, handler, sizeof(handler));
}

static uint32_t data_at(uam_machine *m, unsigned off)
{
    uint32_t v;
    memcpy(&v, uam_bus_region(uam_machine_bus(m), "ram")->host + (DATA - RAM) + off, 4);
    return v;
}

/* ---- one machine --------------------------------------------------------------------------- */

/* Where the line goes. */
typedef enum { TO_SYSTEM, TO_CPU, TO_DOMAIN, TO_EDGE_BEFORE, TO_EDGE_AFTER, TO_BOTH, N_TO } target;

static const char *const to_name[N_TO] = {
    "the system reset", "the CPU reset", "a domain's reset", "an edge latch placed before",
    "an edge latch placed after", "a fan-out to an OR into the CPU reset and to an edge latch",
};

/* A machine "name" of w with the guest, the test memory "line" and the edge latch "edge"
 * (`before` the memory), whose output is the hart's external interrupt. */
static uam_machine *machine_in(uam_world *w, const char *name, bool before)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_ram(uam_machine_space(m), "ram", RAM, 0x2000) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), 1000000000u) != UAM_OK)
        return NULL;
    uam_machine_set_reset_pc(m, RAM);
    uam_device *l = before ? NULL : test_busram_create(m, "line", LINE, 0x100);
    edgec *e = uam_device_new(m, "edge", sizeof(*e), &edgec_ops);
    if (!e)
        return NULL;
    uam_signal_init(&e->out);
    uam_line_in(&e->dev.brick, "in", edgec_in, e, 0);
    uam_line_out(&e->dev.brick, "out", &e->out);
    if (before)
        l = test_busram_create(m, "line", LINE, 0x100);
    if (!l || uam_space_map_device(uam_machine_space(m), l, LINE, 0x100, NULL) != UAM_OK
        || uam_space_map_device(uam_machine_space(m), &e->dev, EDGE, 0x100, NULL) != UAM_OK
        || uam_wire_named(m, "edge:out", "hart0:mei") != UAM_OK || !uam_machine_resets(m))
        return NULL;
    test_busram_set_line_at(l, LINE);
    return m;
}

static uam_device *line_of(uam_machine *m) { return uam_device_of(uam_machine_find(m, "line")); }

static uam_machine *make(target to, bool jit)
{
    uam_world *w = uam_world_new();
    uam_machine *m = machine_in(w, "main", to == TO_EDGE_BEFORE);
    bool ok = m != NULL;
    if (ok && to == TO_BOTH) {
        ok = uam_wire_fanout(m, "fan") && uam_wire_or(m, "or")
          && uam_wire_named(m, "line:irq", "fan:in") == UAM_OK
          && uam_wire_named(m, "fan:out", "or:in") == UAM_OK
          && uam_wire_named(m, "or:out", "reset:cpu") == UAM_OK
          && uam_wire_named(m, "fan:out", "edge:in") == UAM_OK;
    } else if (ok) {
        uam_brick *d = to == TO_DOMAIN ? uam_reset_domain(m, "dom", NULL) : NULL;
        ok = (to != TO_DOMAIN || (d && uam_reset_domain_add(d, uam_machine_find(m, "hart0")) == UAM_OK))
          && uam_wire_named(m, "line:irq", to == TO_SYSTEM ? "reset:system" : to == TO_CPU ? "reset:cpu"
                            : to == TO_DOMAIN ? "dom:reset" : "edge:in") == UAM_OK;
    }
    if (!ok || uam_world_seal(w) != UAM_OK) {
        fprintf(stderr, "FAIL: making the machine for %s\n", to_name[to]);
        exit(1);
    }
    put_guest(m);
    uam_machine_set_jit(m, jit);
    test_busram_raise_at(line_of(m), RAISE);
    return m;
}

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    const uint64_t d = uam_snapshot_take(m, &s) == UAM_OK ? uam_snapshot_digest(s) : 0;
    uam_snapshot_forget(m, s);
    uam_snapshot_free(s);
    return d;
}

static void check_restored(uam_machine *m, const uam_snapshot *s, unsigned k, uint64_t end, const char *what)
{
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "%s: %s", what, uam_snapshot_error());
    CHECK(digest(m) == uam_snapshot_digest(s), "%s: holds what was saved", what);
    uam_machine_run(m, END - k);
    CHECK(digest(m) == end, "%s: ends as the run not cut (%u starts, %u interrupts)", what,
          data_at(m, 0), data_at(m, 8));
}

static void test_machine(target to)
{
    uint64_t end[2];
    uam_snapshot *high = NULL;
    unsigned n_high = 0;
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = make(to, jit);
        uam_machine_run(m, RAISE + 1);
        if (!jit && to != TO_SYSTEM) {
            CHECK(test_busram_line(line_of(m)), "%s: the line is high", to_name[to]);
            CHECK(uam_snapshot_take(m, &high) == UAM_OK, "%s: a snapshot, high", to_name[to]);
        }
        uam_machine_run(m, END - RAISE - 1);
        end[jit] = digest(m);
        CHECK(!test_busram_line(line_of(m)), "%s: the line is low at the end", to_name[to]);
        const unsigned starts = to == TO_EDGE_BEFORE || to == TO_EDGE_AFTER ? 1 : 2;
        const unsigned irqs = starts == 1 || to == TO_BOTH ? 1 : 0;
        CHECK(data_at(m, 0) == starts && data_at(m, 8) == irqs, "%s: %u starts (want %u), %u interrupts (want %u)",
              to_name[to], data_at(m, 0), starts, data_at(m, 8), irqs);
        tm_free(m);
    }
    CHECK(end[0] == end[1], "%s: interpreter and JIT end alike", to_name[to]);
    for (unsigned k = 1; k < END; k++) {
        const bool jit = k & 1;
        char what[200];
        uam_machine *a = make(to, jit);
        uam_machine_run(a, k);
        n_high += test_busram_line(line_of(a));
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(a, &s) == UAM_OK, "%s, cut at %u: taken", to_name[to], k);
        for (int e = 0; e < 2; e++) {
            uam_machine *b = make(to, e);
            snprintf(what, sizeof(what), "%s, cut at %u on the %s, restored fresh on the %s", to_name[to], k,
                     jit ? "JIT" : "interpreter", e ? "JIT" : "interpreter");
            check_restored(b, s, k, end[0], what);
            tm_free(b);
        }
        uam_machine_run(a, END - k);
        CHECK(digest(a) == end[0], "%s, cut at %u: run on, as the run not cut", to_name[to], k);
        snprintf(what, sizeof(what), "%s, cut at %u, restored in place, the line low", to_name[to], k);
        check_restored(a, s, k, end[0], what);
        if (high) {
            CHECK(uam_snapshot_restore(a, high) == UAM_OK, "%s: back to high", to_name[to]);
            snprintf(what, sizeof(what), "%s, cut at %u, restored in place, the line high", to_name[to], k);
            check_restored(a, s, k, end[0], what);
        }
        uam_snapshot_free(s);
        tm_free(a);
    }
    CHECK(to == TO_SYSTEM || n_high > 20, "%s: %u cuts with the line high", to_name[to], n_high);
    uam_snapshot_free(high);
}

/* ---- what a tool sees, and what a restore asks for with a call --------------------------- */

static unsigned seen;

static void observe(void *ctx, const uam_line *out, const uam_line *in, int level)
{
    (void)ctx, (void)out, (void)in, (void)level;
    seen++;
}

/* A tool on the lines sees no change in a restore, and its tap works after it; an input it
 * holds high is let go. */
static void test_tools(void)
{
    uam_machine *m = make(TO_BOTH, false);
    uam_snapshot *low = NULL, *high = NULL;
    uam_machine_run(m, RAISE - 1);
    CHECK(uam_snapshot_take(m, &low) == UAM_OK, "low taken");
    const int id = uam_machine_add_line_observer(m, observe, NULL);
    uam_machine_run(m, 2);
    CHECK(seen >= 4, "the line's rise, through the fan-out and the OR, is seen (%u changes)", seen);
    CHECK(uam_snapshot_take(m, &high) == UAM_OK, "high taken");
    seen = 0;
    CHECK(uam_snapshot_restore(m, low) == UAM_OK && uam_snapshot_restore(m, high) == UAM_OK, "restored");
    CHECK(seen == 0, "a restore is no change on a wire (%u seen)", seen);
    CHECK(uam_line_drive(uam_line_of(uam_machine_find(m, "edge"), "in"), 1) == UAM_OK, "a tool holds edge:in");
    CHECK(uam_snapshot_restore(m, low) == UAM_OK, "restored with an input held");
    seen = 0;
    uam_machine_run(m, 2);
    CHECK(seen >= 4, "the rise is seen after the restores (%u changes)", seen);
    uam_machine_remove_line_observer(m, id);
    CHECK(uam_line_drive(uam_line_of(uam_machine_find(m, "edge"), "in"), 1) == UAM_OK, "held, no observer");
    CHECK(uam_snapshot_restore(m, low) == UAM_OK, "restored, the last tap off");
    uam_machine_run(m, END - (RAISE - 1));
    CHECK(data_at(m, 0) == 2 && data_at(m, 8) == 1, "one reset and one interrupt after it (%u, %u)",
          data_at(m, 0), data_at(m, 8));
    uam_snapshot_free(low);
    uam_snapshot_free(high);
    tm_free(m);
}

/* A device whose restore asks for resets with a call: the machine's through its notify
 * offer, a domain's with a pulse. */
typedef struct asker {
    uam_device      dev;
    uam_port_notify_ref ask;
    uam_brick      *dom;
} asker;

static void asker_save(uam_brick *b, uam_state_writer *w) { (void)b; uam_state_put_u8(w, 0); }

static void asker_restore(uam_brick *b, uam_state_reader *r)
{
    asker *a = (asker *)uam_device_of(b);
    (void)uam_state_get_u8(r);
    uam_port_call_notify(&a->ask, 0);
    uam_reset_domain_pulse(a->dom);
}

static const uam_device_ops asker_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-asker", .save = asker_save,
               .restore = asker_restore },
};

static unsigned n_resets;

static void count_reset(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)
{
    (void)m, (void)kind, (void)domain, (void)ctx;
    n_resets++;
}

static void test_asked(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = machine_in(w, "main", false);
    asker *a = m ? uam_device_new(m, "asker", sizeof(*a), &asker_ops) : NULL;
    if (!a) {
        CHECK(0, "the asker");
        uam_world_free(w);
        return;
    }
    uam_port_need_notify(&a->dev.brick, "ask", &a->ask, 0);
    a->dom = uam_reset_domain(m, "dom", NULL);
    CHECK(uam_reset_domain_add(a->dom, uam_machine_find(m, "hart0")) == UAM_OK
          && uam_port_join_named(m, "asker:ask", "reset:system") == UAM_OK, "joined");
    uam_machine_add_reset_hook(m, count_reset, NULL);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    put_guest(m);
    uam_machine_run(m, 20);
    uam_snapshot *s = NULL, *p = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "taken");
    n_resets = 0;
    CHECK(uam_snapshot_restore(m, s) == UAM_OK && digest(m) == uam_snapshot_digest(s), "restored as saved");
    uam_machine_run(m, 20);
    CHECK(n_resets == 0, "a restore asks for no reset (%u)", n_resets);
    /* One asked for before the snapshot is state, and a request after a restore counts. */
    uam_port_call_notify(&a->ask, 0);
    CHECK(uam_snapshot_take(m, &p) == UAM_OK, "taken with a reset asked for");
    uam_machine_run(m, 1);
    CHECK(n_resets == 1, "asked for, made (%u)", n_resets);
    CHECK(uam_snapshot_restore(m, p) == UAM_OK, "back to where it is asked for");
    uam_machine_run(m, 1);
    CHECK(n_resets == 2, "made again (%u)", n_resets);
    uam_snapshot_free(s);
    uam_snapshot_free(p);
    uam_world_free(w);
}

/* ---- two machines --------------------------------------------------------------------------- */

#define LATENCY 7000u   /* ps: seven ticks */

/* "s" has the line; "r", created before it or after, has the input at the cross wire's end:
 * its CPU reset (edge false) or its edge latch. */
static uam_world *pair(bool r_first, bool edge, bool jit)
{
    uam_world *w = uam_world_new();
    uam_machine *a = machine_in(w, r_first ? "r" : "s", false);
    uam_machine *b = machine_in(w, r_first ? "s" : "r", false);
    uam_machine *s = r_first ? b : a;
    if (!a || !b || uam_wire_cross_named(w, "s/line:irq", edge ? "r/edge:in" : "r/reset:cpu", LATENCY) != UAM_OK
        || uam_world_seal(w) != UAM_OK) {
        fprintf(stderr, "FAIL: making the pair\n");
        exit(1);
    }
    put_guest(a);
    put_guest(b);
    uam_machine_set_jit(a, jit);
    uam_machine_set_jit(b, jit);
    test_busram_raise_at(line_of(s), RAISE);
    return w;
}

static uam_machine *in_world(uam_world *w, const char *name)
{
    uam_machine *m = uam_world_machine(w, 0);
    return !strcmp(uam_machine_name(m), name) ? m : uam_world_machine(w, 1);
}

static uint64_t wdigest(uam_world *w)
{
    uam_world_snapshot *ws = NULL;
    const uint64_t d = uam_world_snapshot_take(w, &ws) == UAM_OK ? uam_world_snapshot_digest(ws) : 0;
    if (ws)
        uam_world_snapshot_forget(w, ws);
    uam_world_snapshot_free(ws);
    return d;
}

static void run_on(uam_world *w, uint64_t end, const char *what)
{
    uam_world_run(w, END * 1000u);
    uam_machine *r = in_world(w, "r");
    CHECK(wdigest(w) == end, "%s: ends as the world not cut (r: %u starts, %u interrupts)", what,
          data_at(r, 0), data_at(r, 8));
    CHECK(uam_machine_cross_late(r) == 0, "%s: no change late", what);
}

static void test_pair(bool r_first, bool edge)
{
    uam_world *w = pair(r_first, edge, false);
    uam_world_run(w, END * 1000u);
    const uint64_t end = wdigest(w);
    uam_machine *r = in_world(w, "r");
    CHECK(data_at(r, 0) == (edge ? 1 : 2) && data_at(r, 8) == (edge ? 1 : 0),
          "the pair: %u starts, %u interrupts of r", data_at(r, 0), data_at(r, 8));
    uam_world_free(w);
    const char *const n = edge ? "a cross wire into an edge latch" : "a cross wire into a CPU reset";
    for (unsigned k = RAISE - 10; k < RAISE + 110; k++) {
        const bool jit = k & 1;
        char what[200];
        uam_world *a = pair(r_first, edge, jit);
        uam_world_run(a, k * 1000u);
        uam_world_snapshot *ws = NULL;
        CHECK(uam_world_snapshot_take(a, &ws) == UAM_OK, "%s, cut at %u: %s", n, k, uam_snapshot_error());
        for (int other = 0; other < 2; other++) {   /* fresh; its machines in the other order too */
            uam_world *b = pair(r_first ^ other, edge, !jit);
            snprintf(what, sizeof(what), "%s, r %s, cut at %u, restored fresh%s", n, r_first ? "first" : "second",
                     k, other ? ", the machines in the other order" : "");
            CHECK(uam_world_snapshot_restore(b, ws) == UAM_OK, "%s: %s", what, uam_snapshot_error());
            if (!other) {
                CHECK(wdigest(b) == uam_world_snapshot_digest(ws), "%s: holds what was saved", what);
                run_on(b, end, what);
            } else {
                uam_world_run(b, END * 1000u);
                uam_machine *rb = in_world(b, "r");
                CHECK(data_at(rb, 0) == (edge ? 1 : 2) && data_at(rb, 8) == (edge ? 1 : 0),
                      "%s: %u starts, %u interrupts of r", what, data_at(rb, 0), data_at(rb, 8));
            }
            uam_world_free(b);
        }
        snprintf(what, sizeof(what), "%s, r %s, cut at %u, run on", n, r_first ? "first" : "second", k);
        run_on(a, end, what);
        for (int changed = 0; changed < 2; changed++) {
            snprintf(what, sizeof(what), "%s, r %s, cut at %u, restored in place%s", n, r_first ? "first" : "second",
                     k, changed ? ", what changed" : "");
            CHECK((changed ? uam_world_snapshot_restore_changed(a, ws, NULL)
                           : uam_world_snapshot_restore(a, ws)) == UAM_OK, "%s: %s", what, uam_snapshot_error());
            CHECK(wdigest(a) == uam_world_snapshot_digest(ws), "%s: holds what was saved", what);
            run_on(a, end, what);
        }
        uam_world_snapshot_free(ws);
        uam_world_free(a);
    }
}

int main(void)
{
    for (int to = 0; to < N_TO; to++)
        test_machine((target)to);
    test_tools();
    test_asked();
    for (int i = 0; i < 4; i++)
        test_pair(i & 1, i >> 1);
    printf("line_restore: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}

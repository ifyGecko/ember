/*
 * test_seal.c - Sealing a world (uam/world.h): joins recorded and carried out at sealing in
 * an order that does not depend on the order of the calls, fit (uam/brick.h) and the
 * world's rules each refusing with a line that names both bricks, every refusal of one
 * sealing reported, a refused world joining nothing, every placement of a hart and every
 * join and every device refused after sealing, a machine of a world not sealed neither
 * resetting nor running, a line's level reaching its sink at sealing, a device's clock,
 * every join form (named maps, a ROM device, a hart's line) and run-time decoding, a load
 * through a hart not reset refused and an image placed after the reset, and the CPU model
 * setters of every ISA that has one refused after sealing; a floppy's medium changed after
 * sealing warned of once, and all that names a removed device gone with it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/dev/clint.h"
#include "uam/dev/fdc.h"
#include "uam/dev/i8237.h"
#include "uam/dev/plic.h"
#include "uam/dev/uart16550.h"
#include "uam/isa/arm.h"
#include "uam/isa/avr.h"
#include "uam/isa/avr32.h"
#include "uam/isa/m6502.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/mips32.h"
#include "uam/isa/pic.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/spu.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/loader.h"
#include "uam/snapshot.h"
#include "uam/state.h"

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

/* The text logged since log_capture (static buffer). */
static const char *log_release(void)
{
    static char buf[8192];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* The log has a line containing every one of the strings (NULL-terminated). */
static bool has_line(const char *log, const char *const *parts)
{
    for (const char *line = log; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        bool all = true;
        for (const char *const *p = parts; *p && all; p++) {
            const char *hit = strstr(line, *p);
            all = hit && hit + strlen(*p) <= line + len;
        }
        if (all)
            return true;
        line = end ? end + 1 : NULL;
    }
    return false;
}
#define HAS_LINE(log, ...) has_line((log), (const char *const[]){ __VA_ARGS__, NULL })

static unsigned count_lines(const char *log, const char *part)
{
    unsigned n = 0;
    for (const char *p = log; (p = strstr(p, part)); p += strlen(part))
        n++;
    return n;
}

/* ---- a probe device ------------------------------------------------------------------- */

/* What happened, in order: "seal NAME;", "reset NAME;", "sink LEVEL;", "fit NAME;". */
static char events[1024];

static void note(const char *what, const char *name)
{
    size_t n = strlen(events);
    snprintf(events + n, sizeof(events) - n, "%s %s;", what, name);
}

typedef struct probe {
    uam_device  dev;
    uam_signal  line;
    uam_clock  *clock;      /* uam_device_clock at its seal op */
    uint32_t    reg;
    bool        refuse;     /* its fit op refuses, naming the first other device joined to it */
} probe;

static uam_status probe_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)off, (void)size;
    *v = ((probe *)d)->reg;
    return UAM_OK;
}

static uam_status probe_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off, (void)size;
    ((probe *)d)->reg = (uint32_t)v;
    return UAM_OK;
}

static void probe_seal(uam_brick *b)
{
    probe *p = (probe *)uam_device_of(b);
    p->clock = uam_device_clock(&p->dev);
    note("seal", b->name);
}

static void probe_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    note("reset", b->name);
}

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_u32(w, ((probe *)uam_device_of(b))->reg);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    ((probe *)uam_device_of(b))->reg = uam_state_get_u32(r);
}

static void probe_fit(uam_brick *b, uam_fit *f)
{
    probe *p = (probe *)uam_device_of(b);
    note("fit", b->name);
    if (!p->refuse)
        return;
    for (uam_brick *o = uam_fit_next(f, NULL, UAM_KIND_DEVICE); o; o = uam_fit_next(f, o, UAM_KIND_DEVICE))
        if (o != b && uam_fit_joined(f, b, o)) {
            uam_fit_refuse(f, b, o, "a probe refuses what it is joined to");
            return;
        }
}

static const uam_device_ops probe_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .fit = probe_fit, .seal = probe_seal,
               .reset = probe_reset, .save = probe_save, .restore = probe_restore },
    .read = probe_read, .write = probe_write,
};

/* A device with state but neither save nor restore, and one that is nondeterministic. */
static const uam_device_ops nosave_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-nosave" },
    .read = probe_read, .write = probe_write,
};
static const uam_device_ops wild_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-wild", .flags = UAM_BRICK_NONDETERMINISTIC
                                                                      | UAM_BRICK_STATELESS },
    .read = probe_read, .write = probe_write,
};

static void sink(void *ctx, unsigned input, int level);

/* A probe's ends: its output "line" and its inputs "in0" .. "in3" into `sink`. */
static probe *probe_new(uam_machine *m, const char *name)
{
    probe *p = uam_device_new(m, name, sizeof(*p), &probe_ops);
    if (p) {
        uam_signal_init(&p->line);
        uam_line_out(&p->dev.brick, "line", &p->line);
        uam_line_ins(&p->dev.brick, "in", sink, p, 0, 4);
    }
    return p;
}

/* The end `name` of probe p. */
static uam_line *end(probe *p, const char *name)
{
    return uam_line_of(&p->dev.brick, name);
}

/* A line's sink: the level it was given. */
static int sunk[4] = { -1, -1, -1, -1 };

static void sink(void *ctx, unsigned input, int level)
{
    (void)ctx;
    char what[16];
    snprintf(what, sizeof(what), "%d", level);
    note("sink", what);
    if (input < 4)
        sunk[input] = level;
}

/* ---- the order of the calls ------------------------------------------------------------ */

#define CLINT 0x02000000u
#define PLIC  0x0C000000u
#define UART  0x10000000u
#define RAM   0x80000000u

/* One machine: RAM, a CLINT, a PLIC and a UART, placed in one order; their joins recorded
 * in the order `order` gives (0: maps first; 1: lines first, everything backwards). The
 * snapshot's digest once sealed and run for a little. */
static uint64_t digest_of(int order)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "machine");
    if (!m)
        return 0;
    uam_space *as = uam_machine_space(m);
    CHECK(uam_space_map_ram(as, "ram", RAM, 0x10000) == UAM_OK, "RAM");
    uam_device *clint = uam_clint_create(m, "clint", 1);
    uam_device *plic = uam_plic_create(m, "plic", 8, 2);
    uam_device *uart = uam_uart16550_create(m, "uart0", NULL);
    CHECK(clint && plic && uart, "the devices");
    uam_machine_set_reset_pc(m, RAM);
    uam_status st = UAM_OK;
#define J(x) do { if (st == UAM_OK) st = (x); } while (0)
    if (order == 0) {
        J(uam_space_map_device(as, clint, CLINT, UAM_CLINT_SIZE, NULL));
        J(uam_space_map_device(as, plic, PLIC, UAM_PLIC_SIZE, NULL));
        J(uam_space_map_device(as, uart, UART, UAM_UART16550_SIZE, NULL));
        J(uam_wire_named(m, "clint:msip0", "hart0:msi"));
        J(uam_wire_named(m, "clint:mtip0", "hart0:mti"));
        J(uam_wire_named(m, "plic:ctx0", "hart0:mei"));
        J(uam_wire_named(m, "uart0:irq", "plic:in1"));
    } else {
        J(uam_wire_named(m, "uart0:irq", "plic:in1"));
        J(uam_wire_named(m, "plic:ctx0", "hart0:mei"));
        J(uam_wire_named(m, "clint:mtip0", "hart0:mti"));
        J(uam_wire_named(m, "clint:msip0", "hart0:msi"));
        J(uam_space_map_device(as, uart, UART, UAM_UART16550_SIZE, NULL));
        J(uam_space_map_device(as, plic, PLIC, UAM_PLIC_SIZE, NULL));
        J(uam_space_map_device(as, clint, CLINT, UAM_CLINT_SIZE, NULL));
    }
#undef J
    CHECK(st == UAM_OK, "order %d: the joins recorded", order);
    CHECK(!uam_space_region(as, "clint"), "order %d: no region before sealing", order);
    CHECK(tm_seal(m), "order %d: sealed", order);
    CHECK(uam_space_region(as, "clint") && uam_space_region(as, "plic")
          && uam_space_region(as, "uart0"), "order %d: the regions, under the devices' names", order);
    /* The guest raises the CLINT's software interrupt and arms its timer. */
    uint64_t v = 0;
    CHECK(uam_space_write(as, CLINT, 4, UAM_ACC_LE, 1) == UAM_OK
          && uam_space_write(as, CLINT + 0x4000, 4, UAM_ACC_LE, 50) == UAM_OK
          && uam_space_write(as, CLINT + 0x4004, 4, UAM_ACC_LE, 0) == UAM_OK
          && uam_space_read(as, CLINT, 4, UAM_ACC_LE, &v) == UAM_OK && v == 1,
          "order %d: the CLINT answers at its address", order);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "order %d: snapshot", order);
    uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    tm_free(m);
    return d;
}

static void test_order(void)
{
    uint64_t a = digest_of(0), b = digest_of(1);
    CHECK(a && a == b, "two orders of the same calls, one digest (%016llx, %016llx)",
          (unsigned long long)a, (unsigned long long)b);
}

/* ---- the phases ------------------------------------------------------------------------ */

static void test_phases(void)
{
    events[0] = 0;
    uam_machine *m = tm_new(&uam_isa_rv32);
    probe *a = probe_new(m, "a"), *b = probe_new(m, "b");
    CHECK(a && b, "two probes");
    uam_machine_set_reset_pc(m, RAM);
    /* A level set before sealing: recorded, not delivered. */
    uam_signal_set(&b->line, 1);
    CHECK(uam_wire(end(b, "line"), end(a, "in2")) == UAM_OK, "b's line recorded");
    CHECK(uam_wire(end(a, "line"), end(b, "in1")) == UAM_OK, "a's line recorded");
    CHECK(uam_space_map_device(uam_machine_space(m), &b->dev, 0x1000, 0x100, NULL) == UAM_OK, "b mapped");
    CHECK(sunk[2] == -1 && sunk[1] == -1 && !strstr(events, "sink"), "no level reached a sink before sealing");
    CHECK(!uam_device_clock(&a->dev), "no clock before sealing");
    CHECK(!strstr(events, "reset") && !strstr(events, "seal"), "nothing reset or sealed: %s", events);
    CHECK(!uam_world_sealed(uam_machine_world(m)), "not sealed");
    CHECK(tm_seal(m), "sealed");
    CHECK(uam_world_sealed(uam_machine_world(m)), "sealed, it says");
    CHECK(sunk[2] == 1 && sunk[1] == 0, "the levels at sealing: b's 1, a's 0 (%d, %d)", sunk[2], sunk[1]);
    /* Fit in the order placed, the lines in the order recorded, the seal ops in the order
     * placed, then the one reset. */
    CHECK(!strcmp(events, "fit a;fit b;sink 1;sink 0;seal a;seal b;reset a;reset b;"),
          "the phases in order: %s", events);
    CHECK(uam_machine_cpu(m, 0)->pc == RAM, "reset at the reset address");
    CHECK(a->clock == uam_machine_clock(m) && uam_device_clock(&a->dev) == uam_machine_clock(m),
          "a device's clock is its machine's");
    uint64_t v = 0;
    a->reg = 0;
    b->reg = 0x55;
    CHECK(uam_space_read(uam_machine_space(m), 0x1000, 4, UAM_ACC_LE, &v) == UAM_OK && v == 0x55,
          "b answers at its address");
    tm_free(m);

    /* A device's clock set to its machine's: the same. */
    m = tm_new(&uam_isa_rv32);
    a = probe_new(m, "a");
    CHECK(uam_device_set_clock(&a->dev, uam_machine_clock(m)) == UAM_OK, "a's clock set");
    CHECK(tm_seal(m) && a->clock == uam_machine_clock(m), "a's clock, set");
    tm_free(m);
}

/* ---- fit ------------------------------------------------------------------------------ */

/* Seal w, expecting a refusal; the log. */
static uam_hook_action no_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)cpu; (void)pc;
    return UAM_HOOK_CONTINUE;
}

static const char *seal_refused(uam_world *w, const char *what)
{
    log_capture();
    uam_status st = uam_world_seal(w);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && !uam_world_sealed(w), "%s: refused (%s)", what, uam_status_str(st));
    return log;
}

static void test_fit_rules(void)
{
    /* A brick's own fit op, with what it is joined to. */
    uam_machine *m = tm_new(&uam_isa_rv32);
    probe *a = probe_new(m, "a"), *b = probe_new(m, "b");
    a->refuse = true;
    CHECK(uam_wire(end(a, "line"), end(b, "in0")) == UAM_OK, "a's line to b");
    const char *log = seal_refused(uam_machine_world(m), "a fit op");
    CHECK(HAS_LINE(log, "fit:", "main/a (test-probe)", "main/b (test-probe)", "refuses"), "%s", log);
    tm_free(m);

    /* Snapshots: a device with state and no save/restore. */
    m = tm_new(&uam_isa_rv32);
    CHECK(uam_device_new(m, "plain", sizeof(probe), &nosave_ops), "a device without save");
    log_capture();
    uam_status st = uam_world_require(uam_machine_world(m), UAM_NEED_SNAPSHOT, "the test tool");
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "fit:", "main/plain (test-nosave)", "the test tool",
                                            "save/restore"), "snapshot need, at once: %s", log);
    CHECK(uam_world_fit_error(uam_machine_world(m))
          && strstr(uam_world_fit_error(uam_machine_world(m)), "main/plain"), "the fit error kept");
    log = seal_refused(uam_machine_world(m), "a snapshot need, at sealing");
    CHECK(HAS_LINE(log, "fit:", "main/plain (test-nosave)", "the test tool"), "%s", log);
    tm_free(m);

    /* Fuzzing: an unrestorable store. */
    m = tm_new(&uam_isa_rv32);
    uam_machine_note_unrestorable(m, "a disk written in place", "give it a copy");
    log_capture();
    st = uam_world_require(uam_machine_world(m), UAM_NEED_RESTORABLE, "the test tool");
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "fit:", "main (machine)", "the test tool",
                                            "a disk written in place", "give it a copy"),
          "restorable need: %s", log);
    tm_free(m);

    /* A world of two machines: every need a tool states holds there, before sealing and
     * after (the tools run on such worlds: nothing needs one machine). */
    uam_world *w = uam_world_new();
    uam_machine *x = uam_machine_new(w, "x"), *y = uam_machine_new(w, "y");
    uam_machine_add_hart(x, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(y, "hart0", &uam_isa_rv32);
    const unsigned every = UAM_NEED_DETERMINISTIC | UAM_NEED_RESTORABLE | UAM_NEED_SNAPSHOT
                         | UAM_NEED_ONE_THREAD;
    log_capture();
    st = uam_world_require(w, every, "the test tool");
    CHECK(st == UAM_OK && uam_world_seal(w) == UAM_OK
          && uam_world_require(w, every, "the test tool") == UAM_OK, "two machines: every need");
    log = log_release();
    CHECK(!strstr(log, "fit:"), "two machines: no refusal: %s", log);
    uam_world_free(w);

    /* Determinism. */
    m = tm_new(&uam_isa_rv32);
    CHECK(uam_device_new(m, "noise", sizeof(probe), &wild_ops), "a nondeterministic device");
    log_capture();
    st = uam_world_require(uam_machine_world(m), UAM_NEED_DETERMINISTIC | UAM_NEED_SNAPSHOT, "the test tool");
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "fit:", "main/noise (test-wild)", "the test tool",
                                            "nondeterministic"), "deterministic need: %s", log);
    CHECK(!strstr(log, "save/restore"), "a stateless device needs no save/restore: %s", log);
    tm_free(m);

    /* Harts of unlike ISAs fit; a hart placed once any hart has an instrument (here a pc
     * hook on the second alone) is refused. */
    m = tm_new(&uam_isa_rv32);
    uam_hart *dsp = uam_machine_add_hart(m, "dsp", &uam_isa_mips32);
    CHECK(dsp, "another ISA's hart placed");
    CHECK(uam_hart_add_pc_hook(dsp, 0x100, no_hook, NULL) == UAM_OK, "a hook on it alone");
    log_capture();
    CHECK(!uam_machine_add_hart(m, "late", &uam_isa_rv32), "no hart after an instrument");
    log = log_release();
    CHECK(strstr(log, "\"late\"") && strstr(log, "instruments"), "refused: %s", log);
    CHECK(uam_world_seal(uam_machine_world(m)) == UAM_OK, "harts of two ISAs seal");
    tm_free(m);

    /* A device's clock and space are its own machine's; overlapping maps. */
    w = uam_world_new();
    x = uam_machine_new(w, "x");
    y = uam_machine_new(w, "y");
    uam_machine_add_hart(x, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(y, "hart0", &uam_isa_rv32);
    probe *p = probe_new(x, "p"), *q = probe_new(x, "q");
    CHECK(uam_device_set_clock(&p->dev, uam_machine_clock(y)) == UAM_OK, "another machine's clock, recorded");
    log = seal_refused(w, "another machine's clock");
    CHECK(HAS_LINE(log, "fit:", "x/p (test-probe)", "y/clock (", "own machine"), "%s", log);
    uam_world_free(w);

    w = uam_world_new();
    x = uam_machine_new(w, "x");
    y = uam_machine_new(w, "y");
    uam_machine_add_hart(x, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(y, "hart0", &uam_isa_rv32);
    p = probe_new(x, "p");
    CHECK(uam_space_map_device(uam_machine_space(y), &p->dev, 0x1000, 0x100, NULL) == UAM_OK,
          "mapped in another machine, recorded");
    log = seal_refused(w, "another machine's space");
    CHECK(HAS_LINE(log, "fit:", "x/p (test-probe)", "y/", "own machine"), "%s", log);
    uam_world_free(w);

    m = tm_new(&uam_isa_rv32);
    p = probe_new(m, "p");
    q = probe_new(m, "q");
    probe *r = probe_new(m, "r");
    uam_space *as = uam_machine_space(m);
    CHECK(uam_space_map_ram(as, "ram", 0x8000, 0x1000) == UAM_OK, "RAM");
    CHECK(uam_space_map_device(as, &p->dev, 0x1000, 0x100, NULL) == UAM_OK
          && uam_space_map_device(as, &q->dev, 0x1080, 0x100, NULL) == UAM_OK
          && uam_space_map_device(as, &r->dev, 0x8800, 0x100, NULL) == UAM_OK
          && uam_space_map_device(as, &r->dev, 0x1080, 0x80,
                                  &(uam_map_attrs){ .prio = 1, .name = "r-high" }) == UAM_OK,
          "overlaps recorded");
    log = seal_refused(uam_machine_world(m), "overlaps");
    CHECK(HAS_LINE(log, "fit:", "main/q (test-probe)", "main/p (test-probe)", "overlapping"), "%s", log);
    CHECK(HAS_LINE(log, "fit:", "main/r (test-probe)", "ram", "overlapping"), "against RAM: %s", log);
    CHECK(count_lines(log, "fit:") == 2, "a higher priority overlaps freely: %s", log);
    tm_free(m);
}

/* Clock nodes (REDESIGN 19.3): a parent of another machine, parents in a cycle, a clock
 * faster than the root, a ratio beyond 64 bits, a closed gate above a hart's clock; each
 * refusal names the node and the other brick. */
static void test_clock_nodes(void)
{
    uam_world *w = uam_world_new();
    uam_machine *x = uam_machine_new(w, "x"), *y = uam_machine_new(w, "y");
    uam_machine_add_hart(x, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(y, "hart0", &uam_isa_rv32);
    CHECK(uam_clock_node(x, "n", uam_machine_clock(y), 1, 2), "another machine's parent, recorded");
    const char *log = seal_refused(w, "another machine's parent");
    CHECK(HAS_LINE(log, "fit:", "x/n (clock-node)", "y/clock (instruction-clock)", "own machine"),
          "%s", log);
    uam_world_free(w);

    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_clock *root = uam_machine_clock(m);
    uam_clock *a = uam_clock_node(m, "a", root, 1, 2), *b = uam_clock_node(m, "b", a, 1, 2);
    CHECK(uam_clock_node_set_parent(a, b) == UAM_OK, "a cycle, recorded before sealing");
    log = seal_refused(uam_machine_world(m), "a cycle");
    CHECK(HAS_LINE(log, "fit:", "main/a (clock-node)", "main/b (clock-node)", "cycle"), "%s", log);
    CHECK(HAS_LINE(log, "fit:", "main/b (clock-node)", "main/a (clock-node)", "cycle"), "%s", log);
    tm_free(m);

    m = tm_new(&uam_isa_rv32);
    root = uam_machine_clock(m);
    a = uam_clock_node(m, "a", root, 3, 2);
    b = uam_clock_node(m, "b", root, 1, 2);
    uam_clock *c = uam_clock_node(m, "c", b, 4, 1);
    log = seal_refused(uam_machine_world(m), "faster than the root");
    CHECK(HAS_LINE(log, "fit:", "main/a (clock-node)", "main/clock (instruction-clock)",
                   "faster than the root"), "%s", log);
    CHECK(HAS_LINE(log, "fit:", "main/c (clock-node)", "main/clock (instruction-clock)",
                   "faster than the root"), "%s", log);
    CHECK(count_lines(log, "fit:") == 2, "b fits: %s", log);
    (void)c;
    tm_free(m);

    /* 64 bits: 2^-32 * 2^-32 * 3^-1 needs more; and a rate in Hz whose terms do not. */
    m = tm_new(&uam_isa_rv32);
    root = uam_machine_clock(m);
    a = uam_clock_node(m, "a", root, 1, 0xffffffffu);
    b = uam_clock_node(m, "b", a, 1, 0xfffffffbu);
    c = uam_clock_node(m, "c", b, 1, 3);
    log = seal_refused(uam_machine_world(m), "terms beyond 64 bits");
    CHECK(HAS_LINE(log, "fit:", "main/c (clock-node)", "main/clock (instruction-clock)", "64 bits"),
          "%s", log);
    CHECK(count_lines(log, "fit:") == 1, "b fits 64 bits: %s", log);
    tm_free(m);

    /* A closed gate above a hart's clock. */
    m = tm_new(&uam_isa_rv32);
    root = uam_machine_clock(m);
    a = uam_clock_node(m, "a", root, 1, 2);
    b = uam_clock_node(m, "b", root, 1, 2);
    c = uam_clock_node(m, "c", a, 1, 1);
    CHECK(uam_clock_gate(a, false) == UAM_OK && uam_clock_gate(b, false) == UAM_OK,
          "gates closed before sealing");
    CHECK(uam_hart_set_clock(uam_machine_hart(m, 0), c) == UAM_OK, "the hart on c");
    log = seal_refused(uam_machine_world(m), "a gate above a hart's clock");
    CHECK(HAS_LINE(log, "fit:", "main/a (clock-node)", "main/hart0 (rv32imac)", "gate"), "%s", log);
    CHECK(count_lines(log, "fit:") == 1, "b's gate is above no hart's clock: %s", log);
    tm_free(m);

    /* All fit: sealed, and the node's brick listed. */
    m = tm_new(&uam_isa_rv32);
    root = uam_machine_clock(m);
    a = uam_clock_node(m, "a", root, 2, 3);
    CHECK(a && uam_clock_gate(a, false) == UAM_OK && tm_seal(m), "a gated node seals");
    CHECK(uam_machine_find(m, "a") == &a->brick && a->brick.type->kind == UAM_KIND_CLOCK
          && !strcmp(a->brick.type->type, "clock-node"), "listed as a clock-node");
    log_capture();
    CHECK(!uam_clock_node(m, "late", root, 1, 1), "no node after sealing");
    log = log_release();
    CHECK(strstr(log, "late") && strstr(log, "sealed"), "refused: %s", log);
    tm_free(m);
}

/* Several refusals, all reported; a refused world joined nothing, ran nothing, and takes
 * nothing more. */
static void test_refused(void)
{
    events[0] = 0;
    sunk[0] = -1;
    uam_machine *m = tm_new(&uam_isa_rv32);
    probe *a = probe_new(m, "a"), *b = probe_new(m, "b");
    CHECK(uam_device_new(m, "plain", sizeof(probe), &nosave_ops), "a device without save");
    uam_machine *o = uam_machine_new(uam_machine_world(m), "other");
    CHECK(o && uam_machine_add_hart(o, "hart0", &uam_isa_rv32)
          && uam_hart_set_space(uam_machine_hart(m, 0), uam_machine_space(o)) == UAM_OK,
          "a hart in another machine's space");
    uam_space *as = uam_machine_space(m);
    uam_signal_set(&a->line, 1);
    CHECK(uam_wire(end(a, "line"), end(b, "in0")) == UAM_OK
          && uam_space_map_device(as, &a->dev, 0x1000, 0x100, NULL) == UAM_OK
          && uam_space_map_device(as, &b->dev, 0x1000, 0x100, NULL) == UAM_OK, "recorded");
    log_capture();
    uam_status need = uam_world_require(uam_machine_world(m), UAM_NEED_SNAPSHOT, "the test tool");
    log_release();
    CHECK(need != UAM_OK, "the need refused at once too");
    const char *log = seal_refused(uam_machine_world(m), "three rules broken");
    CHECK(HAS_LINE(log, "fit:", "main/hart0 (", "other/bus (") && HAS_LINE(log, "fit:", "main/b (", "main/a (")
          && HAS_LINE(log, "fit:", "main/plain (", "the test tool"), "each reported: %s", log);
    CHECK(strstr(log, "3 refusals"), "counted: %s", log);
    CHECK(!uam_space_region(as, "a") && !uam_space_region(as, "b"), "no region added");
    CHECK(sunk[0] == -1, "no line connected");
    CHECK(!strstr(events, "seal") && !strstr(events, "reset"), "no seal op, no reset: %s", events);
    CHECK(!uam_device_clock(&a->dev), "no clock");

    log_capture();
    uam_status st = uam_space_map_device(as, &b->dev, 0x2000, 0x100, NULL);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && strstr(log, "mapping b") && strstr(log, "sealing failed"),
          "a join after a refused sealing: %s", log);
    log_capture();
    st = uam_world_seal(uam_machine_world(m));
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "sealing failed"), "sealed again: %s", log);
    tm_free(m);
}

/* ---- after sealing ------------------------------------------------------------------- */

static void refused_after(uam_status st, const char *log, const char *what, const char *says)
{
    CHECK(st == UAM_ERR_SEALED, "%s after sealing: %s", what, uam_status_str(st));
    CHECK(count_lines(log, "\n") == 1 && strstr(log, says) && strstr(log, "sealed"),
          "%s: one line saying what was tried: %s", what, log);
}

static void test_after(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    probe *a = probe_new(m, "a");
    uam_space *as = uam_machine_space(m);
    CHECK(tm_seal(m), "sealed");
    uam_status st;
    const char *log;

    log_capture();
    uam_hart *h = uam_machine_add_hart(m, "hart1", &uam_isa_rv32);
    log = log_release();
    refused_after(h ? UAM_OK : UAM_ERR_SEALED, log, "a hart", "hart1");
    log_capture();
    st = uam_machine_add_harts(m, &uam_isa_rv32, 2);
    log = log_release();
    refused_after(st, log, "harts", "hart");
    log_capture();
    st = uam_space_map_device(as, &a->dev, 0x1000, 0x100, NULL);
    log = log_release();
    refused_after(st, log, "a map", "mapping a at 0x1000");
    log_capture();
    st = uam_space_set_unmapped(as, &a->dev);
    log = log_release();
    refused_after(st, log, "the unmapped device", "unmapped device to a");
    log_capture();
    st = uam_wire(end(a, "line"), end(a, "in0"));
    log = log_release();
    refused_after(st, log, "a wire", "wiring main/a:line to main/a:in0");
    log_capture();
    st = uam_device_set_clock(&a->dev, uam_machine_clock(m));
    log = log_release();
    refused_after(st, log, "a clock", "the clock of a");
    log_capture();
    uam_link_port *port = uam_machine_add_link_port(m, "eth0", "lan", 0);
    log = log_release();
    refused_after(port ? UAM_OK : UAM_ERR_SEALED, log, "a link port", "eth0");
    log_capture();
    st = uam_world_seal(uam_machine_world(m));
    log = log_release();
    refused_after(st, log, "sealing", "sealing the world");
    log_capture();
    probe *late = probe_new(m, "late");
    log = log_release();
    refused_after(late ? UAM_OK : UAM_ERR_SEALED, log, "a device", "placing device");
    CHECK(strstr(log, "\"late\""), "the line names it: %s", log);
    CHECK(uam_machine_nharts(m) == 1 && !uam_space_region(as, "a") && !uam_machine_find(m, "late"),
          "nothing placed or joined");
    tm_free(m);
}

/* ---- a machine of a world not sealed neither resets nor runs -------------------------- */

static void test_unsealed(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    events[0] = 0;
    probe_new(m, "a");
    log_capture();
    uam_status st = uam_machine_reset(m, 0x1000);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && count_lines(log, "\n") == 1 && strstr(log, "not sealed"),
          "a reset refused: %s", log);
    CHECK(!strstr(events, "reset") && !strstr(events, "seal"), "nothing reset, nothing sealed: %s",
          events);
    log_capture();
    uam_stop_reason r = uam_machine_run(m, 10);
    log = log_release();
    CHECK(r == UAM_STOP_ERROR && count_lines(log, "\n") == 1 && strstr(log, "not sealed"),
          "a run refused: %s", log);
    CHECK(uam_hart_icount(uam_machine_hart(m, 0)) == 0, "no instruction ran");
    CHECK(tm_seal(m) && strstr(events, "reset"), "sealing resets it, once: %s", events);
    CHECK(uam_machine_reset(m, 0x1000) == UAM_OK, "and from then on a reset is taken");
    tm_free(m);
}

/* The medium of a floppy drive changed on a sealed machine is in no snapshot and no log: the
 * controller says so the first time, and takes the change. Before sealing it says nothing. */
static void test_floppy_change(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_device *dma = uam_i8237_create(m, "dma", uam_machine_space(m));
    uam_device *fdc = uam_fdc_create(m, "fdc");
    CHECK(dma && fdc && uam_port_join_named(m, "fdc:dma", "dma:ch2") == UAM_OK, "a controller");
    log_capture();
    uam_status st = uam_fdc_insert(fdc, 0, NULL, false);
    const char *log = log_release();
    CHECK(st == UAM_OK && !*log, "before sealing: %s", log);
    tm_sealed(m);
    log_capture();
    st = uam_fdc_insert(fdc, 2, NULL, false);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && !*log, "no such drive, nothing changed: %s", log);
    log_capture();
    st = uam_fdc_insert(fdc, 1, NULL, false);
    log = log_release();
    CHECK(st == UAM_OK && count_lines(log, "\n") == 1
          && HAS_LINE(log, "main/fdc", "drive 1", "no snapshot and no log"), "after it: %s", log);
    log_capture();
    st = uam_fdc_insert(fdc, 0, NULL, false);
    log = log_release();
    CHECK(st == UAM_OK && !*log, "once: %s", log);
    tm_free(m);
}

/* ---- joins of every form, and what decodes at run time ----------------------------------- */

static void test_joins(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_space *as = uam_machine_space(m);
    probe *a = probe_new(m, "a"), *w = probe_new(m, "w"), *x = probe_new(m, "x");
    probe *r = probe_new(m, "r");
    uam_hart *h = uam_machine_hart(m, 0);
    probe *l = probe_new(m, "l");
    static const uint8_t prog[4] = { 0x11, 0x22, 0x33, 0x44 };
    CHECK(uam_space_map_device(as, &a->dev, 0x1000, 0x100, NULL) == UAM_OK
          && uam_space_map_device(as, &a->dev, 0x3000, 0x100, &(uam_map_attrs){ .name = "a-hi" }) == UAM_OK
          && uam_space_map_device(as, &w->dev, 0x5000, 0x100, &(uam_map_attrs){ .disabled = true }) == UAM_OK
          && uam_space_map_device(as, &x->dev, 0x6000, 0x100, NULL) == UAM_OK
          && uam_space_map_romd(as, &r->dev, 0x8000, 0x1000, prog, sizeof(prog),
                                &(uam_map_attrs){ .name = "rom" }) == UAM_OK, "maps recorded");
    uam_signal_set(&l->line, 1);
    sunk[2] = -1;
    CHECK(uam_wire(end(l, "line"), end(x, "in2")) == UAM_OK, "a wire recorded");
    CHECK(!uam_space_region(as, "a") && !uam_space_region(as, "rom") && sunk[2] == -1,
          "nothing joined before sealing");

    /* A loader translating through a hart not reset yet is refused; an image the machine
     * places after its resets is not. */
    char path[] = "/tmp/test_seal_imgXXXXXX";
    int fd = mkstemp(path);
    static const uint8_t img[4] = { 0xde, 0xad, 0xbe, 0xef };
    CHECK(fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img), "image written");
    if (fd >= 0)
        close(fd);
    CHECK(uam_space_map_ram(as, "ram", 0x80000000u, 0x10000) == UAM_OK, "RAM");
    uam_image_info info;
    log_capture();
    uam_status st = uam_load_image(as, h, path, 0x80000000u, &info);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && count_lines(log, "\n") == 1 && strstr(log, "hart0 has not been reset"),
          "a load through a hart not reset refused: %s", log);
    CHECK(uam_machine_add_image(m, h, path, 0x80000000u, &info) == UAM_OK && info.entry == 0x80000000u,
          "an image added, its entry read now");

    CHECK(tm_seal(m), "sealed");
    uam_region_info ai = uam_region_info_of(uam_space_region(as, "a"));
    uam_region_info hi = uam_region_info_of(uam_space_region(as, "a-hi"));
    CHECK(ai.base == 0x1000 && ai.dev == &a->dev && hi.base == 0x3000 && hi.dev == &a->dev,
          "one device under two names, each found");
    uam_region *rr = uam_space_region(as, "rom");
    CHECK(rr && uam_region_info_of(rr).kind == UAM_REGION_ROMD && uam_region_info_of(rr).dev == &r->dev
          && !memcmp(uam_space_romd_backing(rr), prog, sizeof(prog)) && uam_space_romd_backing(rr)[4] == 0,
          "the ROM device mapped at sealing with its first contents");
    CHECK(sunk[2] == 1, "the wire joined at sealing with its level");
    uint64_t v = 0;
    CHECK(uam_space_read(as, 0x80000000u, 4, 0, &v) == UAM_OK && v == 0xefbeadde,
          "the image placed after sealing's reset (%llx)", (unsigned long long)v);
    remove(path);

    /* Run-time decoding: enable and move, refused where mapping would be. */
    uam_region *wr = uam_space_region(as, "w");
    CHECK(wr && uam_region_info_of(wr).disabled, "mapped disabled");
    CHECK(uam_space_region_enable(as, wr, true) == UAM_OK && !uam_region_info_of(wr).disabled, "enabled");
    log_capture();
    st = uam_space_region_move(as, wr, 0x6080);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "region w overlaps x"), "a move onto x refused: %s", log);
    CHECK(uam_region_info_of(wr).base == 0x5000, "and the region left where it was");
    CHECK(uam_space_region_enable(as, wr, false) == UAM_OK
          && uam_space_region_move(as, wr, 0x6080) == UAM_OK, "a disabled region moves anywhere");
    log_capture();
    st = uam_space_region_enable(as, wr, true);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "region w overlaps x") && uam_region_info_of(wr).disabled,
          "enabling it over x refused: %s", log);
    CHECK(uam_space_region_move(as, wr, 0x7000) == UAM_OK && uam_space_region_enable(as, wr, true) == UAM_OK
          && uam_space_find(as, 0x7010) == wr, "moved clear and enabled, it decodes");

    log_capture();
    st = uam_space_map_romd(as, &r->dev, 0x9000, 0x1000, prog, sizeof(prog), NULL);
    log = log_release();
    refused_after(st, log, "a ROM device map", "mapping r at 0x9000");
    log_capture();
    st = uam_wire(end(l, "line"), end(x, "in3"));
    log = log_release();
    refused_after(st, log, "a wire", "wiring main/l:line to main/x:in3");
    log_capture();
    st = uam_machine_add_image(m, h, "img", 0, &info);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && count_lines(log, "\n") == 1 && strstr(log, "before sealing"),
          "an image after sealing refused: %s", log);
    tm_free(m);
}

/* ---- CPU models: set before sealing, refused after, for every ISA with a setter ------- */

#define CONFIGURE(fn, cfg) \
    static uam_status cfg_##fn(uam_hart *h) { return fn(h, &(cfg)); }
CONFIGURE(uam_mips_configure, uam_mips_ref)
CONFIGURE(uam_arm_configure, uam_arm_ref)
CONFIGURE(uam_ppc_configure, uam_ppc_booke_ref)
static uam_status cfg_ppc64(uam_hart *h) { return uam_ppc_configure(h, &uam_ppc64_ref); }
CONFIGURE(uam_spu_configure, uam_spu_base)
CONFIGURE(uam_avr_configure, uam_avr_xm_ref)
CONFIGURE(uam_avr32_configure, uam_avr32b_ref)
CONFIGURE(uam_pic_configure, uam_pic18_ref)
CONFIGURE(uam_mcs51_configure, uam_mcs51_8052_ref)
CONFIGURE(uam_m6502_configure, uam_m6502_w65c02)
CONFIGURE(uam_z80_configure, uam_z80_cmos_ref)
CONFIGURE(uam_xtensa_configure, uam_xtensa_lx7)

static void test_models(void)
{
    static const struct {
        const uam_isa *isa;
        uam_status   (*set)(uam_hart *);
        const char    *setter;
    } t[] = {
        { &uam_isa_mips32,   cfg_uam_mips_configure,   "uam_mips_configure" },
        { &uam_isa_arm,      cfg_uam_arm_configure,    "uam_arm_configure" },
        { &uam_isa_ppc32,    cfg_uam_ppc_configure,    "uam_ppc_configure" },
        { &uam_isa_ppc64,    cfg_ppc64,                "uam_ppc_configure" },
        { &uam_isa_spu,      cfg_uam_spu_configure,    "uam_spu_configure" },
        { &uam_isa_avr,      cfg_uam_avr_configure,    "uam_avr_configure" },
        { &uam_isa_avr32,    cfg_uam_avr32_configure,  "uam_avr32_configure" },
        { &uam_isa_pic,      cfg_uam_pic_configure,    "uam_pic_configure" },
        { &uam_isa_mcs51,    cfg_uam_mcs51_configure,  "uam_mcs51_configure" },
        { &uam_isa_m6502,    cfg_uam_m6502_configure,  "uam_m6502_configure" },
        { &uam_isa_z80,      cfg_uam_z80_configure,    "uam_z80_configure" },
        { &uam_isa_xtensa,   cfg_uam_xtensa_configure, "uam_xtensa_configure" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(t); i++) {
        uam_machine *m = tm_new(t[i].isa);
        CHECK(m, "%s machine", t[i].isa->name);
        if (!m)
            continue;
        uam_hart *h = uam_machine_hart(m, 0);
        CHECK(t[i].set(h) == UAM_OK, "%s: a model set before sealing", t[i].isa->name);
        CHECK(t[i].set(h) == UAM_OK, "%s: and set again", t[i].isa->name);
        CHECK(tm_seal(m), "%s: sealed", t[i].isa->name);
        log_capture();
        uam_status st = t[i].set(h);
        const char *log = log_release();
        CHECK(st == UAM_ERR_SEALED && HAS_LINE(log, "fit:", "main/hart0 (", t[i].setter, "before sealing"),
              "%s: a model after sealing refused, naming the hart and the setter (%s): %s",
              t[i].isa->name, uam_status_str(st), log);
        tm_free(m);
    }
    /* The Z80's I/O decode is part of its model too. */
    uam_machine *m = tm_new(&uam_isa_z80);
    CHECK(uam_z80_set_io_decode(uam_machine_hart(m, 0), 0xFF) == UAM_OK, "Z80 I/O decode before sealing");
    CHECK(tm_seal(m), "sealed");
    log_capture();
    uam_status st = uam_z80_set_io_decode(uam_machine_hart(m, 0), 0xFFFF);
    const char *log = log_release();
    CHECK(st == UAM_ERR_SEALED && strstr(log, "uam_z80_set_io_decode"), "after: %s", log);
    tm_free(m);
}

/* A hart's byte order: what its ISA declares; a board chooses it before sealing where the
 * ISA lets it, never after. */
static void test_byte_order(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(!uam_hart_big_endian(h) && uam_machine_cpu(m, 0)->endian == UAM_ACC_LE
          && uam_machine_cpu(m, 0)->fetch_endian == UAM_ACC_LE, "RV32: little-endian");
    log_capture();
    uam_status st = uam_hart_set_big_endian(h, true);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "main/hart0", "big-endian", "rv32imac", "little-endian only"),
          "a fixed little-endian ISA refuses big-endian, naming the hart and the ISA: %s", log);
    CHECK(!uam_hart_big_endian(h), "and stays little-endian");
    CHECK(uam_hart_set_big_endian(h, false) == UAM_OK, "its own order is accepted");
    tm_free(m);

    m = tm_new(&uam_isa_ppc32);
    h = uam_machine_hart(m, 0);
    CHECK(uam_hart_big_endian(h) && uam_machine_cpu(m, 0)->fetch_endian == UAM_ACC_BE, "PowerPC: big-endian");
    log_capture();
    st = uam_hart_set_big_endian(h, false);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && HAS_LINE(log, "little-endian", "big-endian only"),
          "a fixed big-endian ISA refuses little-endian: %s", log);
    CHECK(tm_seal(m), "sealed");
    log_capture();
    st = uam_hart_set_big_endian(h, true);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && HAS_LINE(log, "main/hart0", "byte order", "sealed"),
          "after sealing refused: %s", log);
    tm_free(m);

    /* MIPS: the order is chosen, little-endian unless the board says big; the module
     * resets in it (Config.BE) and its fetch follows */
    m = tm_new(&uam_isa_mips32);
    h = uam_machine_hart(m, 0);
    CHECK(!uam_hart_big_endian(h), "MIPS: little-endian by default");
    CHECK(uam_hart_set_big_endian(h, true) == UAM_OK && uam_hart_big_endian(h)
          && uam_machine_cpu(m, 0)->fetch_endian == UAM_ACC_BE, "MIPS: big-endian chosen");
    CHECK(uam_hart_set_big_endian(h, false) == UAM_OK && !uam_hart_big_endian(h), "and changed back");
    CHECK(uam_hart_set_big_endian(h, true) == UAM_OK, "and again");
    CHECK(tm_seal(m), "sealed");
    uint64_t config = 0;
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), 16u << 3, &config) == UAM_OK
          && (config & 1u << 15), "Config.BE at reset");
    log_capture();
    st = uam_hart_set_big_endian(h, false);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && uam_hart_big_endian(h), "fixed at sealing: %s", log);
    tm_free(m);
}

/* ---- a device removed ----------------------------------------------------------------- */

/* How many joins of machine m name device d, at either end. */
static unsigned joins_naming(const uam_machine *m, const uam_device *d)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < m->n_joins; i++) {
        const uam_join *j = &m->joins[i];
        n += j->from == &d->brick || j->dev == d || (j->in && j->in->brick == &d->brick)
             || (j->offer && j->offer->brick == &d->brick);
    }
    return n;
}

/* Everything a machine keeps about a device goes with it, sealed or not: its joins of every
 * form, carried out or not, its declared stall (a sum the allowance is made of) and its access
 * bits; the same of another device stays. */
static void test_removed(bool sealed)
{
    const char *when = sealed ? "sealed" : "not sealed";
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_space *as = uam_machine_space(m);
    uam_clock *node = uam_clock_node(m, "n", uam_machine_clock(m), 1, 2);
    probe *p[2] = { probe_new(m, "gone"), probe_new(m, "stays") };
    for (unsigned i = 0; i < 2; i++) {
        uam_device *d = &p[i]->dev;
        CHECK(uam_space_map_device(as, d, 0x1000 + 0x1000 * i, 0x100, NULL) == UAM_OK
              && uam_device_set_clock(d, node) == UAM_OK
              && uam_wire(end(p[i], "line"), end(p[!i], "in0")) == UAM_OK
              && uam_device_max_stall(d, 5 + i) == UAM_OK
              && uam_device_set_access_bits(d, UAM_ACC_BOARD) == UAM_OK, "%s: device %u", when, i);
    }
    CHECK(uam_space_set_unmapped(as, &p[0]->dev) == UAM_OK, "%s: the fallback", when);
    if (sealed) {
        tm_sealed(m);
        uam_bus_unmap_mmio(uam_machine_bus(m), uam_space_region(as, "gone"));   /* its mapper's */
        uam_bus_set_unmapped(uam_machine_bus(m), NULL);
    }
    CHECK(joins_naming(m, &p[0]->dev) == 5, "%s: %u joins before", when,
          joins_naming(m, &p[0]->dev));
    const uam_device *was = &p[0]->dev;   /* compared, not read */
    CHECK(uam_machine_remove_device(m, &p[0]->dev) == UAM_OK, "%s: removed", when);
    unsigned left = 0;
    for (uint32_t i = 0; i < m->n_joins; i++)
        left += m->joins[i].from == &was->brick || m->joins[i].dev == was;
    CHECK(!left && m->n_joins == 2, "%s: %u joins still name it, %u in all", when, left,
          m->n_joins);
    CHECK(m->n_clock_joins == 1 && uam_device_clock(&p[1]->dev) == (sealed ? node : NULL),
          "%s: the other device's clock stays", when);
    CHECK(m->n_stall_decl == 1 && m->stall_decl[0].dev == &p[1]->dev
          && m->stall_decl[0].cycles == 6, "%s: %u stalls declared", when, m->n_stall_decl);
    CHECK(m->n_access_bits == 1 && uam_device_access_bits(&p[1]->dev) == UAM_ACC_BOARD,
          "%s: the access bits, of %u devices", when, m->n_access_bits);
    if (!sealed)
        CHECK(tm_seal(m) != NULL, "and the machine seals without it");
    tm_free(m);
}

/* Joins recorded in another machine of the world (sealing would refuse them, by its name). */
static void test_removed_elsewhere(void)
{
    uam_world *w = uam_world_new();
    uam_machine *x = uam_machine_new(w, "x"), *y = uam_machine_new(w, "y");
    uam_machine_add_hart(x, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(y, "hart0", &uam_isa_rv32);
    probe *g = probe_new(x, "gone"), *o = probe_new(y, "other");
    CHECK(uam_wire(end(o, "line"), end(g, "in1")) == UAM_OK
          && uam_space_map_device(uam_machine_space(y), &g->dev, 0x1000, 0x100, NULL) == UAM_OK
          && uam_reset_domain_add(uam_reset_domain(y, "d", NULL), &g->dev.brick) == UAM_OK,
          "joins recorded in y");
    CHECK(joins_naming(y, &g->dev) == 3, "three joins of y name it");
    CHECK(uam_machine_remove_device(x, &g->dev) == UAM_OK && y->n_joins == 0,
          "removed from x: %u joins left in y", y->n_joins);
    if (!y->n_joins)
        CHECK(uam_world_seal(w) == UAM_OK, "the world seals without it");
    uam_world_free(w);
}

int main(void)
{
    test_order();
    test_byte_order();
    test_phases();
    test_fit_rules();
    test_clock_nodes();
    test_refused();
    test_after();
    test_unsealed();
    test_floppy_change();
    test_joins();
    test_models();
    test_removed(false);
    test_removed(true);
    test_removed_elsewhere();
    printf("test_seal: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

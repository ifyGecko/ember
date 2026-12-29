/*
 * test_wire.c - Wires (uam/wire.h): a brick's named line ends, published by devices and
 * by every ISA's harts; a level wire is the signal connected straight to the input's sink
 * at sealing, in the order the wires were drawn; the wired-OR and the fan-out; listing
 * ends with their levels and peers; every refusal (a duplicate end, publishing after
 * sealing, an output or an input wired twice, an end of another machine, a wire the wrong
 * way round, a wire after sealing) with both ends named; the outputs of the wire bricks
 * right after a snapshot restore; a device removed from a wire brick; the tools' side: an
 * observer of the wires (taps only while there is one, restore and removal with taps on)
 * and an input a tool holds high, ORed with its wires; a device's destroy op that lowers
 * its line into a hart and names the peers of its line and of its port (the machine's stop
 * brick) while its machine goes (every end still there: an ASan build sees the order).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/arm.h"
#include "uam/isa/avr.h"
#include "uam/isa/avr32.h"
#include "uam/isa/m6502.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/mips32.h"
#include "uam/isa/pic.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/snapshot.h"
#include "uam/state.h"
#include "uam/wire.h"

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

/* ---- test devices ----------------------------------------------------------------------- */

/* What the sinks were called with, in order: "NAME:INPUT=LEVEL;". */
static char calls[2048];

static void note(const char *name, unsigned input, int level)
{
    size_t n = strlen(calls);
    snprintf(calls + n, sizeof(calls) - n, "%s:%u=%d;", name, input, level);
}

/* A source: outputs "irq" and "o0" .. "o2", their levels saved. */
typedef struct src {
    uam_device dev;
    uam_signal irq, o[3];
} src;

/* A sink: inputs "in0" .. "in3", into one sink that notes each call and keeps the level
 * (saved: a consumer restores what it was driven to). */
typedef struct dst {
    uam_device dev;
    int        level[4];
    bool       joined_src;     /* its fit op: uam_fit_joined with the brick "a" */
} dst;

static uam_status dev_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)d, (void)off, (void)size;
    *v = 0;
    return UAM_OK;
}

static uam_status dev_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)d, (void)off, (void)size, (void)v;
    return UAM_OK;
}

static void src_save(uam_brick *b, uam_state_writer *w)
{
    src *s = (src *)uam_device_of(b);
    uam_state_put_signal(w, &s->irq);
    for (unsigned i = 0; i < 3; i++)
        uam_state_put_signal(w, &s->o[i]);
}

static void src_restore(uam_brick *b, uam_state_reader *r)
{
    src *s = (src *)uam_device_of(b);
    uam_state_get_signal(r, &s->irq);
    for (unsigned i = 0; i < 3; i++)
        uam_state_get_signal(r, &s->o[i]);
}

static void dst_save(uam_brick *b, uam_state_writer *w)
{
    dst *d = (dst *)uam_device_of(b);
    for (unsigned i = 0; i < 4; i++)
        uam_state_put_u8(w, (uint8_t)d->level[i]);
}

static void dst_restore(uam_brick *b, uam_state_reader *r)
{
    dst *d = (dst *)uam_device_of(b);
    for (unsigned i = 0; i < 4; i++)
        d->level[i] = uam_state_get_u8(r);
}

static void dst_fit(uam_brick *b, uam_fit *f)
{
    dst *d = (dst *)uam_device_of(b);
    uam_brick *a = NULL;
    for (uam_brick *x = uam_fit_next(f, NULL, UAM_KIND_DEVICE); x; x = uam_fit_next(f, x, UAM_KIND_DEVICE))
        if (!strcmp(x->name, "a"))
            a = x;
    d->joined_src = a && uam_fit_joined(f, b, a);
}

static const uam_device_ops src_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-src", .save = src_save,
               .restore = src_restore },
    .read = dev_read, .write = dev_write,
};
static const uam_device_ops dst_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-dst", .fit = dst_fit, .save = dst_save,
               .restore = dst_restore },
    .read = dev_read, .write = dev_write,
};

static void dst_sink(void *ctx, unsigned input, int level)
{
    dst *d = ctx;
    d->level[input] = level;
    note(d->dev.brick.name, input, level);
}

static src *src_new(uam_machine *m, const char *name)
{
    src *s = uam_device_new(m, name, sizeof(*s), &src_ops);
    if (s) {
        uam_line_out(&s->dev.brick, "irq", &s->irq);
        uam_line_outs(&s->dev.brick, "o", s->o, 3);
    }
    return s;
}

static dst *dst_new(uam_machine *m, const char *name)
{
    dst *d = uam_device_new(m, name, sizeof(*d), &dst_ops);
    if (d)
        uam_line_ins(&d->dev.brick, "in", dst_sink, d, 0, 4);
    return d;
}

static uam_line *end(void *dev, const char *name)
{
    return uam_line_of(&((uam_device *)dev)->brick, name);
}

static uam_machine *machine(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    if (m)
        uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000u, 0x1000);
    return m;
}

/* ---- publishing ------------------------------------------------------------------------ */

static void test_publish(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d");
    CHECK(a && d, "devices placed");
    CHECK(uam_brick_nlines(&a->dev.brick) == 4, "a has 4 ends (%u)", uam_brick_nlines(&a->dev.brick));
    uam_line *l = uam_brick_line_at(&a->dev.brick, 2);
    char p[64];
    CHECK(l && !strcmp(uam_line_name(l), "o1") && uam_line_is_out(l)
          && uam_line_brick(l) == &a->dev.brick && !strcmp(uam_line_path(l, p, sizeof(p)), "a:o1"),
          "a's third end is the output a:o1");
    CHECK(!uam_brick_line_at(&a->dev.brick, 4), "nothing beyond the last end");
    l = uam_line_of(&d->dev.brick, "in3");
    CHECK(l && !uam_line_is_out(l) && uam_line_level(l) == 0 && uam_line_npeers(l) == 0,
          "d:in3 is an input, low, wired to nothing");

    log_capture();
    uam_line_out(&a->dev.brick, "irq", &a->o[0]);
    uam_line_in(&d->dev.brick, "Bad:name", dst_sink, d, 0);
    uam_line *none = uam_line_of(&d->dev.brick, "in9");
    const char *log = log_release();
    CHECK(uam_brick_nlines(&a->dev.brick) == 4 && uam_brick_nlines(&d->dev.brick) == 4,
          "a duplicate end and an invalid name are not published");
    CHECK(HAS_LINE(log, "\"irq\"", "main/a", "it has a line of that name"), "duplicate logged:\n%s", log);
    CHECK(HAS_LINE(log, "\"Bad:name\"", "main/d"), "invalid name logged:\n%s", log);
    CHECK(!none && HAS_LINE(log, "main/d has no line \"in9\""), "an unknown end is NULL, logged:\n%s", log);

    /* A register view, placed in no machine, publishes nothing. */
    uam_device view;
    uam_device_init(&view, &src_ops, "view");
    uam_signal s;
    uam_signal_init(&s);
    uam_line_out(&view.brick, "irq", &s);
    CHECK(uam_brick_nlines(&view.brick) == 0 && !view.brick.lines, "a view publishes nothing");

    /* The harts' ends. */
    uam_brick *h = uam_hart_brick(uam_machine_hart(m, 0));
    CHECK(uam_brick_nlines(h) == 3 && uam_line_of(h, "msi") && uam_line_of(h, "mti")
          && uam_line_of(h, "mei"), "an rv32 hart publishes msi, mti, mei");

    tm_sealed(m);
    log_capture();
    uam_line_out(&a->dev.brick, "late", &a->o[2]);
    log = log_release();
    CHECK(uam_brick_nlines(&a->dev.brick) == 4 && HAS_LINE(log, "\"late\"", "main/a", "sealed"),
          "publishing after sealing is refused:\n%s", log);
    tm_free(m);
}

/* What each ISA's hart publishes: the names, in order. */
static void test_hart_ends(void)
{
    static const struct {
        const uam_isa *isa;
        unsigned       n;
        const char    *first, *last;
        const char    *out;      /* an output it publishes, or NULL */
    } isas[] = {
        { &uam_isa_rv32,       3, "msi", "mei", NULL },
        { &uam_isa_mips32,     9, "hw0", "swint1", "timer" },
        { &uam_isa_x86_64,     5, "intr", "a20m", NULL },
        { &uam_isa_arm,        4, "irq", "cntv", "cntp" },
        { &uam_isa_ppc32,     11, "int0", "cint", NULL },
        { &uam_isa_ppc32v,    11, "int0", "cint", NULL },
        { &uam_isa_ppc64,     10, "int0", "mcp", NULL },
        { &uam_isa_avr,       63, "irq1", "irq63", NULL },
        { &uam_isa_pic,        2, "periph", "low", NULL },
        { &uam_isa_mcs51,     32, "irq0", "irq31", NULL },
        { &uam_isa_m6502,     32, "irq0", "so", NULL },
        { &uam_isa_z80,        2, "int", "nmi", NULL },
        { &uam_isa_avr32,      6, "int0", "compare", "compare" },
        { &uam_isa_xtensa,    32, "irq0", "irq31", NULL },
    };
    for (size_t i = 0; i < sizeof(isas) / sizeof(isas[0]); i++) {
        uam_machine *m = tm_new(isas[i].isa);
        uam_brick *h = m ? uam_hart_brick(uam_machine_hart(m, 0)) : NULL;
        unsigned n = uam_brick_nlines(h);
        uam_line *f = uam_brick_line_at(h, 0), *l = n ? uam_brick_line_at(h, n - 1) : NULL;
        CHECK(h && n == isas[i].n && f && l && !strcmp(uam_line_name(f), isas[i].first)
              && !strcmp(uam_line_name(l), isas[i].last),
              "%s: %u ends, %s .. %s (has %u, %s .. %s)", isas[i].isa->name, isas[i].n,
              isas[i].first, isas[i].last, n, f ? uam_line_name(f) : "-", l ? uam_line_name(l) : "-");
        unsigned outs = 0;
        for (unsigned k = 0; k < n; k++) {
            uam_line *e = uam_brick_line_at(h, k);
            if (uam_line_is_out(e))
                outs++;
            else
                CHECK(e->sink == uam_cpu_irq_sink && e->ctx == uam_machine_hart(m, 0),
                      "%s: %s goes into uam_cpu_irq_sink with the hart", isas[i].isa->name, e->name);
        }
        if (isas[i].out)
            CHECK(outs && uam_line_is_out(uam_line_of(h, isas[i].out)), "%s: output %s",
                  isas[i].isa->name, isas[i].out);
        else
            CHECK(!outs, "%s: no output", isas[i].isa->name);
        tm_free(m);
    }
    /* The specific inputs land on their line numbers. */
    uam_machine *m = tm_new(&uam_isa_x86_64);
    uam_brick *h = uam_hart_brick(uam_machine_hart(m, 0));
    CHECK(uam_line_of(h, "smi")->input == UAM_X86_IRQ_SMI && uam_line_of(h, "a20m")->input
          == UAM_X86_IRQ_A20M, "x86 smi and a20m are their pins");
    tm_free(m);
    m = tm_new_order(&uam_isa_mips32, true);
    h = uam_hart_brick(uam_machine_hart(m, 0));
    CHECK(uam_line_of(h, "hw5")->input == UAM_MIPS_IRQ_HW5
          && uam_line_is_out(uam_line_of(h, "timer")) && uam_line_is_out(uam_line_of(h, "swint1"))
          && !uam_line_of(h, "swint2"),
          "mips hw5 is IP7; timer, swint0 and swint1 are the module's outputs");
    tm_free(m);
    m = tm_new(&uam_isa_avr);
    h = uam_hart_brick(uam_machine_hart(m, 0));
    CHECK(uam_line_of(h, "irq17")->input == 17, "avr irq17 is vector 17");
    tm_free(m);
}

/* ---- the level wire --------------------------------------------------------------------- */

static void test_level_wire(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d");
    uam_signal_set(&a->irq, 1);      /* before sealing: delivered at sealing */
    calls[0] = 0;
    CHECK(uam_wire(end(a, "o0"), end(d, "in2")) == UAM_OK, "a:o0 -> d:in2");
    CHECK(uam_wire_named(m, "a:irq", "d:in1") == UAM_OK, "a:irq -> d:in1 by path");
    CHECK(uam_wire_named(m, "main/a:o1", "main/d:in0") == UAM_OK, "a:o1 -> d:in0 by world path");
    CHECK(uam_wire_named(m, "a:o2", "hart0:mei") == UAM_OK, "a:o2 -> hart0:mei");
    CHECK(!calls[0] && a->irq.sink == NULL, "nothing delivered before sealing");
    CHECK(uam_line_npeers(end(a, "irq")) == 1 && uam_line_peer(end(a, "irq"), 0) == end(d, "in1")
          && uam_line_peer(end(d, "in1"), 0) == end(a, "irq") && !uam_line_peer(end(d, "in1"), 1),
          "peers are known from the wires recorded");
    CHECK(uam_line_level(end(d, "in1")) == 1 && uam_line_level(end(d, "in2")) == 0,
          "an input's level is its driver's");
    log_capture();
    CHECK(uam_wire_named(m, "a", "d:in0") == UAM_ERR_INVALID
          && uam_wire_named(m, "zz:irq", "d:in0") == UAM_ERR_INVALID
          && uam_wire(NULL, end(d, "in0")) == UAM_ERR_INVALID, "bad paths and NULL ends refused");
    const char *log = log_release();
    CHECK(HAS_LINE(log, "\"a\" is not a line's path") && HAS_LINE(log, "no brick \"zz\""),
          "and logged:\n%s", log);
    tm_sealed(m);
    /* Each sink is the signal's, with no object between; replayed in the order drawn. */
    CHECK(a->o[0].sink == dst_sink && a->o[0].ctx == d && a->o[0].input == 2, "a:o0 sinks into d input 2");
    CHECK(a->irq.sink == dst_sink && a->irq.ctx == d && a->irq.input == 1, "a:irq sinks into d input 1");
    CHECK(a->o[2].sink == uam_cpu_irq_sink && a->o[2].ctx == uam_machine_hart(m, 0)
          && a->o[2].input == UAM_RV_IRQ_MEI, "a:o2 sinks into the hart's mei");
    CHECK(!strcmp(calls, "d:2=0;d:1=1;d:0=0;"), "levels replayed in the order drawn (%s)", calls);
    calls[0] = 0;
    uam_signal_set(&a->o[1], 1);
    uam_signal_set(&a->o[1], 1);
    uam_signal_set(&a->o[1], 0);
    CHECK(!strcmp(calls, "d:0=1;d:0=0;"), "changes only (%s)", calls);
    log_capture();
    uam_status st = uam_wire_named(m, "a:o0", "d:in3");
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && HAS_LINE(log, "wiring main/a:o0 to main/d:in3", "sealed"),
          "a wire after sealing is refused:\n%s", log);
    tm_free(m);
}

/* ---- refusals -------------------------------------------------------------------------- */

/* Seal a world whose wiring is refused: the refusal line names both ends. */
static void refused(uam_machine *m, const char *what, const char *a, const char *b,
                    const char *reason)
{
    log_capture();
    uam_status st = uam_world_seal(uam_machine_world(m));
    const char *log = log_release();
    CHECK(st != UAM_OK, "%s: sealing refused", what);
    CHECK(HAS_LINE(log, "fit: ", a, b, reason), "%s: the refusal names %s and %s (%s):\n%s",
          what, a, b, reason, log);
    CHECK(!strcmp(calls, ""), "%s: nothing delivered (%s)", what, calls);
    tm_free(m);
}

static void test_refusals(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d");
    calls[0] = 0;
    uam_wire(end(a, "irq"), end(d, "in0"));
    uam_wire(end(a, "irq"), end(d, "in1"));
    refused(m, "output twice", "main/a:irq and main/d:in1", "", "the output is wired twice (also to main/d:in0)");

    m = machine();
    a = src_new(m, "a");
    src *b = src_new(m, "b");
    d = dst_new(m, "d");
    uam_wire(end(a, "irq"), end(d, "in0"));
    uam_wire(end(b, "irq"), end(d, "in0"));
    refused(m, "input twice", "main/b:irq and main/d:in0", "", "the input is wired twice (also from main/a:irq)");

    m = machine();
    a = src_new(m, "a");
    d = dst_new(m, "d");
    uam_wire(end(d, "in0"), end(a, "irq"));
    refused(m, "swapped", "main/d:in0 and main/a:irq", "", "these ends are the other way round");

    m = machine();
    a = src_new(m, "a");
    d = dst_new(m, "d");
    uam_wire(end(a, "irq"), end(a, "o0"));
    refused(m, "into an output", "main/a:irq and main/a:o0", "", "the second is an output");

    m = machine();
    uam_machine *m2 = uam_machine_new(uam_machine_world(m), "other");
    uam_machine_add_hart(m2, "hart0", &uam_isa_rv32);
    a = src_new(m, "a");
    d = dst_new(m2, "d");
    uam_wire(end(a, "irq"), end(d, "in0"));
    refused(m, "two machines", "main/a:irq and other/d:in0", "", "a wire joins two ends of one machine");
}

/* ---- the wire bricks ------------------------------------------------------------------- */

static void test_or(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a"), *b = src_new(m, "b");
    dst *d = dst_new(m, "d");
    uam_brick *o = uam_wire_or(m, "irq-or");
    CHECK(o && uam_brick_kind(o) == UAM_KIND_WIRE && !strcmp(uam_brick_type_name(o), "wired-or")
          && uam_machine_find(m, "irq-or") == o, "the OR is a wire brick, found by name");
    CHECK(uam_brick_nlines(o) == 2 && !uam_line_is_out(uam_line_of(o, "in"))
          && uam_line_is_out(uam_line_of(o, "out")), "ends in and out");
    uam_signal_set(&b->irq, 1);
    calls[0] = 0;
    CHECK(uam_wire(end(a, "irq"), uam_line_of(o, "in")) == UAM_OK
          && uam_wire_named(m, "b:irq", "irq-or:in") == UAM_OK
          && uam_wire_named(m, "irq-or:out", "d:in0") == UAM_OK, "two drivers into in, out into d");
    CHECK(uam_line_npeers(uam_line_of(o, "in")) == 2 && uam_line_level(uam_line_of(o, "in")) == 1,
          "in lists both drivers, its level their OR");
    tm_sealed(m);
    CHECK(d->dev.brick.type && d->joined_src == false, "d is not joined to a: an OR is between");
    CHECK(!strcmp(calls, "d:0=1;") && d->level[0] == 1, "b high: out high at sealing (%s)", calls);
    calls[0] = 0;
    uam_signal_set(&a->irq, 1);
    uam_signal_set(&b->irq, 0);
    CHECK(!strcmp(calls, ""), "one of two still high: no change (%s)", calls);
    uam_signal_set(&a->irq, 0);
    CHECK(!strcmp(calls, "d:0=0;"), "both low: out low (%s)", calls);
    uam_signal_set(&b->irq, 1);
    CHECK(!strcmp(calls, "d:0=0;d:0=1;") && uam_line_level(uam_line_of(o, "out")) == 1,
          "b high again: out high (%s)", calls);

    /* Restore: snapshot with the OR high, take it low, restore. */
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    uam_signal_set(&b->irq, 0);
    CHECK(d->level[0] == 0 && uam_line_level(uam_line_of(o, "out")) == 0, "low before restore");
    calls[0] = 0;
    CHECK(snap && uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    CHECK(!strcmp(calls, "") && d->level[0] == 1 && b->irq.level == 1, "the consumer restored itself");
    CHECK(uam_line_level(uam_line_of(o, "out")) == 1, "the OR's out is high after the restore");
    uam_signal_set(&b->irq, 0);
    CHECK(!strcmp(calls, "d:0=0;") && d->level[0] == 0, "and falls when its driver does (%s)", calls);
    uam_snapshot_free(snap);
    tm_free(m);
}

static void test_fanout(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d"), *e = dst_new(m, "e");
    uam_brick *f = uam_wire_fanout(m, "fan");
    CHECK(f && uam_brick_kind(f) == UAM_KIND_WIRE && !strcmp(uam_brick_type_name(f), "fan-out"),
          "the fan-out is a wire brick");
    uam_signal_set(&a->irq, 1);
    calls[0] = 0;
    /* Branches drawn before the driver: they get its level when it is wired. */
    CHECK(uam_wire_named(m, "fan:out", "e:in1") == UAM_OK
          && uam_wire_named(m, "fan:out", "d:in3") == UAM_OK
          && uam_wire_named(m, "a:irq", "fan:in") == UAM_OK
          && uam_wire_named(m, "fan:out", "d:in0") == UAM_OK
          && uam_wire_named(m, "fan:out", "hart0:msi") == UAM_OK, "fan-out wired");
    CHECK(uam_line_npeers(uam_line_of(f, "out")) == 4 && uam_line_peer(uam_line_of(f, "out"), 1)
          == end(d, "in3"), "out lists its four inputs in order");
    tm_sealed(m);
    CHECK(!strcmp(calls, "e:1=0;d:3=0;e:1=1;d:3=1;d:0=1;"), "sealing: order joined (%s)", calls);
    calls[0] = 0;
    uam_signal_set(&a->irq, 0);
    CHECK(!strcmp(calls, "e:1=0;d:3=0;d:0=0;"), "every branch, in the order joined (%s)", calls);
    calls[0] = 0;
    uam_signal_set(&a->irq, 1);
    CHECK(!strcmp(calls, "e:1=1;d:3=1;d:0=1;"), "and back (%s)", calls);
    CHECK(uam_line_level(uam_line_of(f, "out")) == 1 && uam_line_level(end(e, "in1")) == 1,
          "levels through the fan-out");

    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    uam_signal_set(&a->irq, 0);
    calls[0] = 0;
    CHECK(snap && uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    CHECK(!strcmp(calls, "") && d->level[0] == 1 && e->level[1] == 1, "consumers restored");
    uam_signal_set(&a->irq, 0);
    CHECK(!strcmp(calls, "e:1=0;d:3=0;d:0=0;"), "the branches fall after a restore (%s)", calls);
    uam_snapshot_free(snap);
    tm_free(m);
}

/* An OR into a fan-out into an OR: chained wire bricks, relevelled after a restore. */
static void test_chain(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d");
    /* Placed so that the downstream bricks come first in the list. */
    uam_wire_or(m, "or2");
    uam_wire_fanout(m, "fan");
    uam_wire_or(m, "or1");
    CHECK(uam_wire_named(m, "a:irq", "or1:in") == UAM_OK && uam_wire_named(m, "a:o0", "or1:in") == UAM_OK
          && uam_wire_named(m, "or1:out", "fan:in") == UAM_OK
          && uam_wire_named(m, "fan:out", "or2:in") == UAM_OK
          && uam_wire_named(m, "fan:out", "d:in1") == UAM_OK
          && uam_wire_named(m, "a:o1", "or2:in") == UAM_OK
          && uam_wire_named(m, "or2:out", "d:in0") == UAM_OK, "chain wired");
    tm_sealed(m);
    uam_signal_set(&a->o[0], 1);
    CHECK(d->level[0] == 1 && d->level[1] == 1, "through the chain");
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    uam_signal_set(&a->o[0], 0);
    CHECK(d->level[0] == 0 && d->level[1] == 0, "low");
    CHECK(snap && uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    CHECK(uam_line_level(uam_line_of(uam_machine_find(m, "or2"), "out")) == 1,
          "the last OR is high after the restore");
    calls[0] = 0;
    uam_signal_set(&a->o[0], 0);
    CHECK(!strcmp(calls, "d:0=0;d:1=0;"), "and the whole chain falls (%s)", calls);
    uam_snapshot_free(snap);
    tm_free(m);
}

/* A source removed while it drives an OR and a fan-out drives into it: nothing is left
 * pointing into it (the sanitizer build checks), and the OR's out falls. */
static void test_remove(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a"), *b = src_new(m, "b");
    dst *d = dst_new(m, "d"), *gone = dst_new(m, "gone");
    uam_wire_or(m, "or");
    uam_wire_fanout(m, "fan");
    uam_wire_named(m, "a:irq", "or:in");
    uam_wire_named(m, "b:irq", "or:in");
    uam_wire_named(m, "or:out", "d:in0");
    uam_wire_named(m, "b:o0", "fan:in");
    uam_wire_named(m, "fan:out", "gone:in0");
    uam_wire_named(m, "fan:out", "d:in1");
    tm_sealed(m);
    uam_signal_set(&a->irq, 1);
    CHECK(d->level[0] == 1, "or high");
    CHECK(uam_machine_remove_device(m, &a->dev) == UAM_OK, "remove a");
    CHECK(d->level[0] == 0, "the OR falls with its only high driver gone");
    CHECK(uam_machine_remove_device(m, &gone->dev) == UAM_OK, "remove gone");
    calls[0] = 0;
    uam_signal_set(&b->o[0], 1);
    CHECK(!strcmp(calls, "d:1=1;"), "the fan-out drives what is left (%s)", calls);
    CHECK(uam_line_npeers(uam_line_of(uam_machine_find(m, "fan"), "out")) == 1,
          "the removed device's wires are gone");
    tm_free(m);

    /* Level wires: an output into a removed device's input is left unconnected (nothing
     * calls into the freed device), and an input a removed device drove high reads low. */
    m = machine();
    b = src_new(m, "b");
    d = dst_new(m, "d");
    gone = dst_new(m, "gone");
    src *c = src_new(m, "c");
    uam_wire_named(m, "b:o1", "gone:in1");
    uam_wire_named(m, "c:o2", "d:in2");
    tm_sealed(m);
    uam_signal_set(&b->o[1], 1);
    uam_signal_set(&c->o[2], 1);
    CHECK(gone->level[1] == 1 && d->level[2] == 1, "both wires high");
    CHECK(uam_machine_remove_device(m, &gone->dev) == UAM_OK, "remove gone");
    CHECK(b->o[1].sink == NULL && b->o[1].ctx == NULL, "b:o1 points at nothing");
    calls[0] = 0;
    uam_signal_set(&b->o[1], 0);
    uam_signal_set(&b->o[1], 1);
    CHECK(!calls[0], "nothing called (%s)", calls);
    CHECK(uam_machine_remove_device(m, &c->dev) == UAM_OK, "remove c");
    CHECK(!strcmp(calls, "d:2=0;") && d->level[2] == 0, "d:in2 reads low with c gone (%s)", calls);
    tm_free(m);
}

/* The machine's reset requests: a brick "reset" with inputs "system" and "cpu", each
 * taking several wires, every one connected into the machine's reset sink. */
static void test_resets(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a"), *b = src_new(m, "b");
    uam_brick *r = uam_machine_resets(m);
    CHECK(r && r == uam_machine_resets(m) && uam_machine_find(m, "reset") == r
          && r->type->kind == UAM_KIND_MACHINE, "one reset brick, placed once");
    CHECK(uam_brick_nlines(r) == 2 && uam_line_of(r, "system") && uam_line_of(r, "cpu"),
          "inputs system and cpu");
    CHECK(uam_wire_named(m, "a:irq", "reset:system") == UAM_OK
          && uam_wire_named(m, "b:irq", "reset:system") == UAM_OK
          && uam_wire_named(m, "a:o0", "reset:cpu") == UAM_OK, "three requests wired");
    CHECK(tm_sealed(m), "two wires into one reset input are fit");
    CHECK(a->irq.sink && a->irq.ctx == m && a->irq.input == UAM_RESET_SYSTEM
          && b->irq.sink == a->irq.sink && a->o[0].sink == a->irq.sink
          && a->o[0].input == UAM_RESET_CPU, "each a signal into the machine's reset sink");
    tm_free(m);

    m = machine();
    CHECK(dst_new(m, "reset"), "a device named reset");
    log_capture();
    uam_brick *none = uam_machine_resets(m);
    const char *log = log_release();
    CHECK(!none && HAS_LINE(log, "\"reset\"", "taken"), "the name taken: NULL, logged:\n%s", log);
    tm_free(m);
}

/* fit's "joined": a wire joins the bricks of its two ends. */
static void test_joined(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d");
    CHECK(a && uam_wire_named(m, "a:o2", "d:in2") == UAM_OK, "a:o2 -> d:in2");
    tm_sealed(m);
    CHECK(d->joined_src, "a wire joins a and d for fit");
    tm_free(m);
}

/* ---- tools: observing the wires, holding an input ---------------------------------------- */

static char seen[2048];

static void observe(void *ctx, const uam_line *out, const uam_line *in, int level)
{
    char a[64], b[64];
    size_t n = strlen(seen);
    snprintf(seen + n, sizeof(seen) - n, "%s%s>%s=%d;", ctx ? (const char *)ctx : "",
             uam_line_path(out, a, sizeof(a)), uam_line_path(in, b, sizeof(b)), level);
}

static void test_observer(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d"), *e = dst_new(m, "e");
    uam_wire_or(m, "or");
    uam_wire_fanout(m, "fan");
    uam_wire_named(m, "a:irq", "d:in0");
    uam_wire_named(m, "a:o0", "or:in");
    uam_wire_named(m, "a:o1", "or:in");
    uam_wire_named(m, "or:out", "fan:in");
    uam_wire_named(m, "fan:out", "e:in1");
    uam_wire_named(m, "fan:out", "d:in3");
    tm_sealed(m);
    CHECK(a->irq.sink == dst_sink && a->irq.ctx == d, "no observer: the wire is the plain signal");

    int id = uam_machine_add_line_observer(m, observe, NULL);
    CHECK(id >= 0 && a->irq.sink != dst_sink && a->irq.level == 0, "an observer: the wire is tapped");
    seen[0] = calls[0] = 0;
    uam_signal_set(&a->irq, 1);
    uam_signal_set(&a->o[0], 1);
    uam_signal_set(&a->o[1], 1);
    CHECK(!strcmp(seen, "a:irq>d:in0=1;a:o0>or:in=1;or:out>fan:in=1;fan:out>e:in1=1;"
                        "fan:out>d:in3=1;a:o1>or:in=1;"), "every change a wire carries (%s)", seen);
    CHECK(!strcmp(calls, "d:0=1;e:1=1;d:3=1;"), "and the sinks as without it (%s)", calls);

    /* Restore with the taps on: levels from the snapshot, the taps still in place. */
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    uam_signal_set(&a->o[0], 0);
    uam_signal_set(&a->o[1], 0);
    CHECK(e->level[1] == 0, "all low");
    seen[0] = calls[0] = 0;
    CHECK(snap && uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    CHECK(!seen[0] && !calls[0] && e->level[1] == 1 && uam_line_level(uam_line_of(uam_machine_find(m, "or"), "out")) == 1,
          "restored without a call (%s / %s)", seen, calls);
    uam_signal_set(&a->o[0], 0);
    uam_signal_set(&a->o[1], 0);
    CHECK(!strcmp(seen, "a:o0>or:in=0;a:o1>or:in=0;or:out>fan:in=0;fan:out>e:in1=0;fan:out>d:in3=0;")
          && !strcmp(calls, "e:1=0;d:3=0;"), "and the wires still seen after it (%s / %s)", seen, calls);
    uam_snapshot_free(snap);

    /* Two observers, in the order added; the last one gone: the plain signals again. */
    int id2 = uam_machine_add_line_observer(m, observe, "2:");
    seen[0] = 0;
    uam_signal_set(&a->irq, 0);
    CHECK(!strcmp(seen, "a:irq>d:in0=0;2:a:irq>d:in0=0;"), "two observers (%s)", seen);
    uam_machine_remove_line_observer(m, id);
    CHECK(a->irq.sink != dst_sink, "one left: still tapped");
    uam_machine_remove_line_observer(m, id2);
    uam_machine_remove_line_observer(m, id2);
    CHECK(a->irq.sink == dst_sink && a->irq.ctx == d && a->irq.input == 0
          && a->o[0].sink != NULL && uam_line_level(end(e, "in1")) == 0, "none: untapped");
    seen[0] = 0;
    uam_signal_set(&a->irq, 1);
    CHECK(!seen[0] && d->level[0] == 1, "nothing seen");

    /* A device removed while tapped: its wires go, the others stay tapped. */
    id = uam_machine_add_line_observer(m, observe, NULL);
    CHECK(uam_machine_remove_device(m, &d->dev) == UAM_OK, "remove d, tapped");
    seen[0] = calls[0] = 0;
    uam_signal_set(&a->irq, 0);
    uam_signal_set(&a->o[1], 1);
    CHECK(!strcmp(seen, "a:o1>or:in=1;or:out>fan:in=1;fan:out>e:in1=1;") && !strcmp(calls, "e:1=1;"),
          "the wires to d gone, the rest seen (%s / %s)", seen, calls);
    uam_machine_remove_line_observer(m, id);
    tm_free(m);
}

static void test_drive(void)
{
    uam_machine *m = machine();
    src *a = src_new(m, "a");
    dst *d = dst_new(m, "d");
    uam_wire_or(m, "or");
    uam_wire_named(m, "a:irq", "d:in0");
    uam_wire_named(m, "a:o0", "or:in");
    uam_wire_named(m, "or:out", "d:in1");
    uam_machine_resets(m);
    CHECK(uam_wire_named(m, "a:o1", "reset:system") == UAM_OK, "a reset request wired");
    CHECK(uam_line_drive(end(d, "in2"), 1) == UAM_ERR_INVALID, "not before sealing");
    tm_sealed(m);
    CHECK(uam_line_drive(end(a, "irq"), 1) == UAM_ERR_INVALID
          && uam_line_drive(uam_line_of(uam_machine_find(m, "or"), "in"), 1) == UAM_ERR_INVALID
          && uam_line_drive(uam_line_of(uam_machine_find(m, "reset"), "system"), 1) == UAM_ERR_INVALID
          && uam_line_drive(NULL, 1) == UAM_ERR_INVALID,
          "an output, an input of many wires and none are refused");

    /* Held high, its wire moving underneath: the sink sees the OR, changes only. */
    calls[0] = 0;
    CHECK(uam_line_drive(end(d, "in0"), 1) == UAM_OK && uam_line_driven(end(d, "in0"))
          && uam_line_level(end(d, "in0")) == 1, "d:in0 held");
    uam_signal_set(&a->irq, 1);
    uam_signal_set(&a->irq, 0);
    CHECK(!strcmp(calls, "d:0=1;") && d->level[0] == 1, "the wire under a held input (%s)", calls);
    uam_signal_set(&a->irq, 1);
    calls[0] = 0;
    CHECK(uam_line_drive(end(d, "in0"), 0) == UAM_OK && !strcmp(calls, "") && d->level[0] == 1,
          "handed back with its wire high: no change (%s)", calls);
    CHECK(a->irq.sink == dst_sink && a->irq.ctx == d, "nothing held: no tap");
    uam_signal_set(&a->irq, 0);
    CHECK(!strcmp(calls, "d:0=0;"), "the wire again (%s)", calls);
    calls[0] = 0;
    uam_line_drive(end(d, "in0"), 1);
    uam_line_drive(end(d, "in0"), 1);
    uam_line_drive(end(d, "in0"), 0);
    CHECK(!strcmp(calls, "d:0=1;d:0=0;"), "held and handed back with its wire low (%s)", calls);

    /* An unwired input, and an OR's consumer. */
    calls[0] = 0;
    uam_line_drive(end(d, "in2"), 1);
    uam_signal_set(&a->o[0], 1);
    uam_line_drive(end(d, "in1"), 1);
    uam_signal_set(&a->o[0], 0);
    CHECK(!strcmp(calls, "d:2=1;d:1=1;") && d->level[1] == 1, "unwired; behind an OR (%s)", calls);

    /* A restore lets go without a call (the sink restores itself); a reset with one. */
    uam_snapshot *snap = NULL;
    uam_line_drive(end(d, "in2"), 0);
    uam_line_drive(end(d, "in1"), 0);
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot, nothing held");
    uam_line_drive(end(d, "in2"), 1);
    calls[0] = 0;
    CHECK(snap && uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    CHECK(!calls[0] && d->level[2] == 0 && !uam_line_driven(end(d, "in2"))
          && uam_line_level(end(d, "in2")) == 0, "the restore let go, silently (%s)", calls);
    uam_snapshot_free(snap);
    uam_line_drive(end(d, "in3"), 1);
    calls[0] = 0;
    CHECK(uam_machine_reset(m, 0x80000000u) == UAM_OK, "reset");
    CHECK(!strcmp(calls, "d:3=0;") && !uam_line_driven(end(d, "in3")), "a reset hands it back (%s)",
          calls);
    CHECK(a->irq.sink == dst_sink, "and the taps are off");

    /* A hart's input. */
    uam_line *mei = uam_line_of(uam_hart_brick(uam_machine_hart(m, 0)), "mei");
    CHECK(uam_brick_input_line(uam_hart_brick(uam_machine_hart(m, 0)), UAM_RV_IRQ_MEI) == mei,
          "a hart's input by its line number");
    CHECK(uam_line_drive(mei, 1) == UAM_OK && uam_line_level(mei) == 1, "the hart's mei held");
    tm_free(m);    /* with an input held: the taps come off before the devices go */
}

/* A device whose destroy op lowers its output, wired into the hart, and asks its line and
 * its port for their peers: the hart's input and the stop brick's offer, ends of bricks
 * that are not devices. */
typedef struct goer {
    uam_device          dev;
    uam_signal          irq;
    uam_port_notify_ref halt;
} goer;

static char goer_line_peer[32], goer_port_peer[32];
static int  goer_level = -1;

static void goer_destroy(uam_brick *b)
{
    goer *g = (goer *)uam_device_of(b);
    uam_signal_set(&g->irq, 0);
    goer_level = uam_line_level(uam_line_of(b, "irq"));
    uam_line *l = uam_line_peer(uam_line_of(b, "irq"), 0);
    uam_port *p = uam_port_peer(uam_port_of(b, "halt"), 0);
    snprintf(goer_line_peer, sizeof goer_line_peer, "%s", l ? uam_line_name(l) : "-");
    snprintf(goer_port_peer, sizeof goer_port_peer, "%s", p ? uam_port_name(p) : "-");
}

static const uam_device_ops goer_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "goer", .flags = UAM_BRICK_STATELESS,
               .destroy = goer_destroy },
};

static void test_destroy_ends(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    goer *g = m ? uam_device_new(m, "goer", sizeof(goer), &goer_ops) : NULL;
    CHECK(g, "the device");
    if (!g)
        return;
    uam_line_out(&g->dev.brick, "irq", &g->irq);
    uam_port_need_notify(&g->dev.brick, "halt", &g->halt, 0);
    CHECK(uam_wire_named(m, "goer:irq", "hart0:mei") == UAM_OK, "goer:irq to hart0:mei");
    CHECK(uam_machine_stops(m) && uam_port_join_named(m, "goer:halt", "stop:status") == UAM_OK,
          "goer:halt to stop:status");
    tm_sealed(m);
    uam_signal_set(&g->irq, 1);
    tm_free(m);
    CHECK(goer_level == 0, "the line lowered in the destroy op (%d)", goer_level);
    CHECK(!strcmp(goer_line_peer, "mei"), "the line's peer in the destroy op: %s", goer_line_peer);
    CHECK(!strcmp(goer_port_peer, "status"), "the port's peer in the destroy op: %s", goer_port_peer);
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_WARN);
    test_publish();
    test_hart_ends();
    test_level_wire();
    test_refusals();
    test_or();
    test_fanout();
    test_chain();
    test_remove();
    test_resets();
    test_joined();
    test_observer();
    test_drive();
    test_destroy_ends();
    printf("test_wire: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

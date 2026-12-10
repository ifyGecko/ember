/*
 * test_instrument.c - Instruments (uam/instrument.h): placed on a hart, a space or the
 * whole machine, before and after sealing, and removed; refused on a name a brick or an
 * instrument has (the line names both), on a target that is not a hart or a space of the
 * machine; listed apart from the bricks in the order placed and found by name and path;
 * no hart placed once one is on a hart or the machine; reset with the machine, removed
 * with it the last placed first; observing or altering, by type or per instance.
 * Coverage (uam/coverage.h) placed on one hart and on the machine, before and after
 * sealing. Compare logging, the history and call tracking on one hart of an RV32 and a
 * MIPS32 machine, and on both.
 * Snapshots with instruments: test_snapshot.c; MMIO rules: test_mmio.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/cmp.h"
#include "uam/coverage.h"
#include "uam/frames.h"
#include "uam/guard.h"
#include "uam/instrument.h"
#include "uam/rules.h"
#include "uam/snapshot.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"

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
    static char buf[4096];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* ---- a probe instrument ------------------------------------------------------------- */

static char gone[16];   /* the probes destroyed, by the first letter of their names */
static unsigned resets;

typedef struct probe {
    uam_instrument base;
    bool           alters;   /* the per-instance answer */
} probe;

static void probe_destroy(uam_brick *b)
{
    size_t n = strlen(gone);
    if (n + 1 < sizeof(gone))
        gone[n] = b->name[0];
}

static void probe_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)b;
    resets += kind == UAM_RESET_SYSTEM;
}

static bool probe_altering(const uam_instrument *i)
{
    return ((const probe *)(const void *)i)->alters;
}

static const uam_instrument_ops probe_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "test-probe", .reset = probe_reset,
               .destroy = probe_destroy },
    .altering = probe_altering,
};
static const uam_instrument_ops altering_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "test-alters", .flags = UAM_BRICK_ALTERING,
               .destroy = probe_destroy },
};
static const uam_brick_type not_instrument = { .kind = UAM_KIND_DEVICE, .type = "test-dev" };

static probe *place(uam_machine *m, const char *name, uam_brick *target)
{
    return uam_instrument_new(m, name, sizeof(probe), &probe_ops, target);
}

/* ---- placing, naming, listing ------------------------------------------------------- */

static void test_place(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    uam_machine *other = uam_machine_new(w, "other");
    uam_hart *h0 = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
    uam_hart *ho = uam_machine_add_hart(other, "hart0", &uam_isa_rv32);
    CHECK(h0 && ho && tm_receiver(m, "dev0", NULL, NULL, 0), "two machines, a device");
    uam_space *bus = uam_machine_space(m);

    /* On a space: harts may still be placed. */
    probe *s = place(m, "s-probe", uam_space_brick(bus));
    CHECK(s && uam_instrument_target(&s->base) == uam_space_brick(bus), "on the space");
    CHECK(uam_machine_add_hart(m, "hart1", &uam_isa_rv32) != NULL,
          "a hart placed beside an instrument on a space");

    /* Refusals. */
    log_capture();
    probe *bad = place(m, "dev0", NULL);
    const char *log = log_release();
    CHECK(!bad && strstr(log, "\"dev0\"") && strstr(log, "taken by device test-receiver"),
          "a device's name: %s", log);
    log_capture();
    bad = place(m, "hart1", NULL);
    log = log_release();
    CHECK(!bad && strstr(log, "taken by hart rv32"), "a hart's name: %s", log);
    log_capture();
    bad = place(m, "s-probe", NULL);
    log = log_release();
    CHECK(!bad && strstr(log, "\"s-probe\"") && strstr(log, "taken by instrument test-probe"),
          "an instrument's name: %s", log);
    log_capture();
    bool dev = tm_receiver(m, "s-probe", NULL, NULL, 0) != NULL;
    log = log_release();
    CHECK(!dev && strstr(log, "taken by instrument test-probe"),
          "a device on an instrument's name: %s", log);
    log_capture();
    bad = place(m, "x", uam_hart_brick(ho));
    log = log_release();
    CHECK(!bad && strstr(log, "not a hart or an address space of main"),
          "a hart of another machine: %s", log);
    log_capture();
    bad = place(m, "x", uam_machine_find(m, "dev0"));
    log = log_release();
    CHECK(!bad && strstr(log, "device \"dev0\""), "a device as target: %s", log);
    log_capture();
    bad = place(m, "Bad Name", NULL);
    bool wrong = uam_instrument_new(m, "x", sizeof(probe),
                                    (const uam_instrument_ops *)(const void *)&not_instrument,
                                    NULL) != NULL;
    log = log_release();
    CHECK(!bad && !wrong && strstr(log, "[a-z0-9_.-]+") && strstr(log, "not an instrument"),
          "a bad name, a type of another kind: %s", log);

    /* On a hart: no hart is placed after it. */
    probe *a = place(m, "a-probe", uam_hart_brick(h0));
    CHECK(a && uam_instrument_target(&a->base) == uam_hart_brick(h0), "on hart0");
    log_capture();
    uam_hart *late = uam_machine_add_hart(m, "hart2", &uam_isa_rv32);
    log = log_release();
    CHECK(!late && strstr(log, "an instrument on a hart or the machine"),
          "no hart after an instrument on a hart: %s", log);
    probe *mw = place(m, "m-probe", NULL);
    CHECK(mw && !uam_instrument_target(&mw->base), "on the whole machine");

    /* Listed apart from the bricks, in the order placed; found by name and path. */
    CHECK(uam_machine_ninstruments(m) == 3 && uam_machine_instrument_at(m, 0) == &s->base
          && uam_machine_instrument_at(m, 1) == &a->base
          && uam_machine_instrument_at(m, 2) == &mw->base && !uam_machine_instrument_at(m, 3),
          "three, in the order placed");
    bool listed = false;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b))
        listed |= b->type->kind == UAM_KIND_INSTRUMENT;
    CHECK(!listed, "not among the bricks");
    CHECK(uam_machine_find_instrument(m, "a-probe") == &a->base
          && uam_machine_find(m, "a-probe") == &a->base.brick
          && uam_world_find(w, "main/a-probe") == &a->base.brick
          && uam_brick_instrument(uam_world_find(w, "main/m-probe")) == &mw->base
          && !uam_machine_find_instrument(m, "dev0") && !uam_brick_instrument(uam_machine_find(m, "dev0")),
          "found by name and by path");
    CHECK(uam_brick_kind(&a->base.brick) == UAM_KIND_INSTRUMENT && a->base.brick.machine == m
          && !strcmp(uam_brick_type_name(&a->base.brick), "test-probe"), "a brick of kind instrument");

    /* Removed before sealing. */
    gone[0] = 0;
    uam_instrument_remove(&s->base);
    CHECK(!strcmp(gone, "s") && uam_machine_ninstruments(m) == 2
          && uam_machine_instrument_at(m, 0) == &a->base, "removed, the rest in order");

    /* Sealed: placed and removed all the same, and reset with the machine. */
    uam_space_map_ram(bus, "ram", 0x80000000u, 1 << 16);
    uam_machine_set_reset_pc(m, 0x80000000u);
    uam_space_map_ram(uam_machine_space(other), "ram", 0x80000000u, 1 << 16);
    uam_machine_set_reset_pc(other, 0x80000000u);
    resets = 0;
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(resets == 2, "sealing's reset resets both probes (%u)", resets);
    probe *b = place(m, "b-probe", uam_hart_brick(uam_machine_hart(m, 1)));
    probe *c = place(m, "c-probe", uam_space_brick(bus));
    CHECK(b && c && uam_machine_ninstruments(m) == 4, "two more placed after sealing");
    resets = 0;
    uam_machine_reset(m, 0x80000000u);
    CHECK(resets == 4, "a system reset resets each (%u)", resets);
    uam_instrument_remove(&b->base);
    CHECK(!strcmp(gone, "sb") && uam_machine_ninstruments(m) == 3, "removed after sealing");
    uam_instrument_remove(NULL);
    CHECK(uam_machine_run(m, 100) != UAM_STOP_ERROR, "runs");

    /* The world frees the rest, the last placed first. */
    uam_world_free(w);
    CHECK(!strcmp(gone, "sbcma"), "the rest removed with the machine, last placed first (%s)",
          gone);
}

/* ---- observing or altering ---------------------------------------------------------- */

static void test_altering(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    probe *p = place(m, "p", NULL);
    uam_instrument *q = uam_instrument_new(m, "q", sizeof(uam_instrument), &altering_ops,
                                           uam_space_brick(uam_machine_space(m)));
    CHECK(p && q, "two placed");
    CHECK(!uam_instrument_altering(&p->base), "a probe observes");
    p->alters = true;
    CHECK(uam_instrument_altering(&p->base), "until this one says it alters");
    CHECK(uam_instrument_altering(q), "a type that always alters");
    tm_free(m);
}

/* Coverage on hart 1 alone, then on the whole machine; placed before and after sealing;
 * one coverage per hart; removing it turns the pass off. */
static void test_coverage(void)
{
    static uint8_t map[1u << 12];
    uam_cov_state cs;
    uam_cov_state_init(&cs, map, sizeof(map), NULL);
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = uam_machine_new(uam_world_new(), "main");
        uam_hart *h0 = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
        uam_hart *h1 = uam_machine_add_hart(m, "hart1", &uam_isa_rv32);
        CHECK(h0 && h1, "two harts");
        if (sealed)
            tm_seal(m);
        uam_cpu *c0 = uam_machine_cpu(m, 0), *c1 = uam_machine_cpu(m, 1);
        uam_brick *b1 = uam_machine_find(m, "hart1");

        uam_instrument *one = uam_coverage_create_blocks(m, "cov1", b1, &cs, NULL);
        CHECK(one && uam_instrument_target(one) == b1 && !uam_instrument_altering(one),
              "sealed %d: observing coverage on hart1", sealed);
        CHECK(uam_coverage_state(one, 1) == &cs && !uam_coverage_state(one, 0)
              && c1->cov == &cs && !c0->cov, "sealed %d: hart1 counts in the caller's state",
              sealed);
        log_capture();
        uam_instrument *all = uam_coverage_create_blocks(m, "cov-all", NULL, &cs, NULL);
        const char *line = log_release();
        CHECK(!all && strstr(line, "hart1 has coverage already"),
              "sealed %d: a second coverage on hart1 refused (%s)", sealed, line);
        CHECK(!uam_machine_find_instrument(m, "cov-all") && !c0->cov,
              "sealed %d: the refused one leaves nothing", sealed);
        uam_instrument_remove(one);
        CHECK(!c1->cov, "sealed %d: removed, off", sealed);

        uam_cov_site site = { .pc = 0x80000000u, .a = 1, .b = 0 };
        char err[128];
        all = uam_coverage_create(m, "cov-all", NULL, &site, 1, &cs, err, sizeof(err));
        CHECK(all && !uam_instrument_target(all), "sealed %d: on the machine: %s", sealed, err);
        uam_cov_state *s1 = uam_coverage_state(all, 1);
        CHECK(uam_coverage_state(all, 0) == &cs && c0->cov == &cs && s1 && s1 != &cs
              && s1->map == map && c1->cov == s1 && !uam_coverage_state(all, 2),
              "sealed %d: hart0 in the caller's state, hart1 in a copy on the same map", sealed);
        CHECK(!uam_coverage_create(m, "cov-x", NULL, NULL, 0, &cs, err, sizeof(err))
              && strstr(err, "no site"), "sealed %d: no site refused: %s", sealed, err);
        log_capture();
        CHECK(!uam_machine_add_hart(m, "hart2", &uam_isa_rv32), "sealed %d: no hart after it",
              sealed);
        log_release();
        uam_instrument_remove(all);
        CHECK(!c0->cov && !c1->cov, "sealed %d: off on both", sealed);
        all = uam_coverage_create_blocks(m, "cov-all", NULL, &cs, NULL);
        CHECK(all && c0->cov && c1->cov, "sealed %d: placed again; freed with the machine",
              sealed);
        uam_world_free(uam_machine_world(m));
    }
}

/* ---- the instruments of a hart, on one hart of two unlike ones ----------------------- */

/* hart0 an RV32, hart1 a big-endian MIPS32, as the rv32-mips-test board has them; sealed
 * or not. */
static uam_machine *two_isas(bool sealed)
{
    uam_machine *m = uam_machine_new(uam_world_new(), "main");
    uam_hart *rv = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
    uam_hart *mips = uam_machine_add_hart(m, "hart1", &uam_isa_mips32);
    CHECK(rv && mips && uam_hart_set_big_endian(mips, true) == UAM_OK, "an RV32 and a MIPS32");
    uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000u, 1 << 16);
    uam_machine_set_reset_pc(m, 0x80000000u);
    if (sealed)
        tm_sealed(m);
    return m;
}

static void test_cmp(void)
{
    uam_cmp_state *cs = uam_cmp_state_create(0);
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = two_isas(sealed);
        uam_cpu *c0 = uam_machine_cpu(m, 0), *c1 = uam_machine_cpu(m, 1);
        uam_brick *b1 = uam_machine_find(m, "hart1");
        uam_instrument *one = uam_cmp_create(m, "cmp1", b1, cs);
        CHECK(one && uam_instrument_target(one) == b1 && !uam_instrument_altering(one)
              && !strcmp(uam_brick_type_name(&one->brick), "cmp") && c1->cmp == cs && !c0->cmp,
              "sealed %d: observing, on the MIPS hart alone", sealed);
        uam_cmp_attach(one, false);
        CHECK(!c1->cmp, "sealed %d: detached", sealed);
        uam_cmp_attach(one, true);
        CHECK(c1->cmp == cs && !c0->cmp, "sealed %d: attached again, on hart1 alone", sealed);
        log_capture();
        uam_instrument *all = uam_cmp_create(m, "cmp-all", NULL, cs);
        const char *line = log_release();
        CHECK(!all && strstr(line, "hart1 logs its compares already") && !c0->cmp
              && !uam_machine_find_instrument(m, "cmp-all"),
              "sealed %d: a second one on hart1 refused, nothing left (%s)", sealed, line);
        uam_instrument_remove(one);
        CHECK(!c1->cmp && !uam_machine_ninstruments(m), "sealed %d: removed, off", sealed);
        all = uam_cmp_create(m, "cmp-all", NULL, cs);
        CHECK(all && c0->cmp == cs && c1->cmp == cs, "sealed %d: on every hart", sealed);
        CHECK(uam_machine_find_instrument_type(m, "cmp") == all
              && !uam_machine_find_instrument_type(m, "coverage"), "sealed %d: found by type",
              sealed);
        uam_world_free(uam_machine_world(m));   /* removes it */
    }
    uam_cmp_state_destroy(cs);
}

static void test_history(void)
{
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = two_isas(sealed);
        uam_hart *h0 = uam_machine_hart(m, 0), *h1 = uam_machine_hart(m, 1);
        uam_instrument *one = uam_history_create(m, "hist1", uam_hart_brick(h1), 8);
        CHECK(one && !uam_instrument_altering(one) && uam_hart_history_on(h1)
              && !uam_hart_history_on(h0), "sealed %d: a history on the MIPS hart alone", sealed);
        log_capture();
        uam_instrument *all = uam_history_create(m, "hist-all", NULL, 8);
        uam_instrument *none = uam_history_create(m, "hist-0", uam_hart_brick(h0), 0);
        const char *line = log_release();
        CHECK(!all && !none && strstr(line, "hart1 keeps a history already")
              && strstr(line, "at least one event") && !uam_hart_history_on(h0),
              "sealed %d: a second one on hart1 and an empty one refused (%s)", sealed, line);
        uam_history_clear(one);
        uam_instrument_remove(one);
        CHECK(!uam_hart_history_on(h1), "sealed %d: removed, off", sealed);
        all = uam_history_create(m, "hist-all", NULL, 8);
        CHECK(all && uam_hart_history_on(h0) && uam_hart_history_on(h1),
              "sealed %d: on every hart", sealed);
        uam_world_free(uam_machine_world(m));
    }
}

static void test_frames(void)
{
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = two_isas(sealed);
        uam_cpu *c0 = uam_machine_cpu(m, 0), *c1 = uam_machine_cpu(m, 1);
        uam_brick *b0 = uam_machine_find(m, "hart0"), *b1 = uam_machine_find(m, "hart1");
        uam_instrument *one = uam_frames_create(m, "frames", b1);
        CHECK(one && !uam_instrument_altering(one) && c1->frames && !c0->frames
              && uam_frames_state(one, 1) == c1->frames && !uam_frames_state(one, 0),
              "sealed %d: call tracking on the MIPS hart alone", sealed);
        CHECK(uam_frames_guard(one, true, UAM_GUARD_LOG) == UAM_OK && c1->frames->guard
              && uam_frames_add_return_site(one, 0x80000100u) == UAM_OK
              && uam_frames_guard(one, true, UAM_GUARD_FAULT) == UAM_ERR_INVALID,
              "sealed %d: the return guard on it", sealed);
        log_capture();
        uam_instrument *again = uam_frames_create(m, "frames-1", b1);
        uam_instrument *other = uam_frames_create(m, "frames-0", b0);
        const char *line = log_release();
        CHECK(!again && !other && strstr(line, "hart1 tracks its calls already")
              && strstr(line, "state frames already") && !c0->frames
              && uam_machine_ninstruments(m) == 1,
              "sealed %d: a second on hart1, and one on hart0 (one record), refused: %s",
              sealed, line);
        uam_instrument_remove(one);
        CHECK(!c1->frames, "sealed %d: removed, off", sealed);
        other = uam_frames_create(m, "frames", NULL);
        CHECK(other && c0->frames && c1->frames, "sealed %d: on every hart", sealed);
        uam_world_free(uam_machine_world(m));
    }
}

/* An executor trace on the MIPS hart alone. */
static void test_trace(void)
{
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = two_isas(sealed);
        uam_hart *h0 = uam_machine_hart(m, 0), *h1 = uam_machine_hart(m, 1);
        uam_instrument *one = uam_trace_create(m, "trace1", uam_hart_brick(h1), UAM_TRACE_EXC);
        CHECK(one && !uam_instrument_altering(one) && uam_hart_trace(h1) == UAM_TRACE_EXC
              && !uam_hart_trace(h0) && uam_trace_flags(one) == UAM_TRACE_EXC
              && !strcmp(uam_brick_type_name(&one->brick), "trace"),
              "sealed %d: a trace on the MIPS hart alone", sealed);
        uam_trace_set_flags(one, UAM_TRACE_EXC | UAM_TRACE_BLOCKS);
        uam_trace_set_range(one, 0x80000000u, 0x80001000u, 5);
        CHECK(uam_hart_trace(h1) == (UAM_TRACE_EXC | UAM_TRACE_BLOCKS) && !uam_hart_trace(h0),
              "sealed %d: its flags changed, on hart1 alone", sealed);
        log_capture();
        uam_instrument *all = uam_trace_create(m, "trace-all", NULL, UAM_TRACE_EXC);
        const char *line = log_release();
        CHECK(!all && strstr(line, "hart1 is traced already") && !uam_hart_trace(h0),
              "sealed %d: a second one over hart1 refused (%s)", sealed, line);
        uam_instrument_remove(one);
        CHECK(!uam_hart_trace(h1), "sealed %d: removed, off", sealed);
        all = uam_trace_create(m, "trace-all", NULL, UAM_TRACE_IR);
        CHECK(all && uam_hart_trace(h0) == UAM_TRACE_IR && uam_hart_trace(h1) == UAM_TRACE_IR,
              "sealed %d: on every hart", sealed);
        uam_world_free(uam_machine_world(m));
    }
}

/* A register of a hart, by its debugger name. */
static uint64_t hreg(uam_cpu *c, const char *name)
{
    unsigned r;
    uint64_t v = 0;
    CHECK(uam_isa_reg_by_name(c->isa, name, &r) && c->isa->gdb->read_reg(c, r, &v), "reg %s", name);
    return v;
}

/* A rule set is on the whole machine; hart=NAME puts a rule on one hart of the two. */
static void test_rules(void)
{
    static const uint8_t spin[4] = { 0x6f, 0, 0, 0 };   /* RV32 j . */
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = two_isas(sealed);
        uam_space_load_bytes(uam_machine_space(m), 0x80000000u, spin, sizeof(spin));
        /* MIPS kseg0 0x80001000 is physical 0x1000 */
        uam_space_map_ram(uam_machine_space(m), "low", 0, 1 << 16);
        uam_cpu *c0 = uam_machine_cpu(m, 0), *c1 = uam_machine_cpu(m, 1);
        log_capture();
        uam_instrument *bad = uam_rules_create(m, "on-hart1", uam_machine_find(m, "hart1"));
        const char *line = log_release();
        CHECK(!bad && strstr(line, "whole machine"), "sealed %d: a set on a hart refused (%s)",
              sealed, line);
        uam_instrument *rs = uam_rules_create(m, "rules", NULL);
        char err[256] = "";
        CHECK(rs && !uam_instrument_target(rs) && !uam_instrument_altering(rs)
              && !strcmp(uam_brick_type_name(&rs->brick), "rules"), "sealed %d: a set", sealed);
        CHECK(uam_rules_add(rs, "pc=0x80001008,hart=hart1,set r8=0x55", err, sizeof(err)) >= 0,
              "sealed %d: a rule on hart1: %s", sealed, err);
        /* a register only the MIPS hart has: named with hart=, refused without it on
         * harts of unlike ISAs, refused on the hart that lacks it */
        CHECK(uam_rules_add(rs, "pc=0x80001008,set r8=1", err, sizeof(err)) < 0
              && strstr(err, "unlike ISAs") && strstr(err, "hart=NAME"),
              "sealed %d: a register without hart= on unlike ISAs: %s", sealed, err);
        CHECK(uam_rules_add(rs, "pc=0x80001008,if t0==0,stop", err, sizeof(err)) < 0
              && strstr(err, "unlike ISAs"), "sealed %d: one both ISAs have, too: %s", sealed, err);
        CHECK(uam_rules_add(rs, "pc=0x80001008,hart=hart0,set r8=1", err, sizeof(err)) < 0
              && strstr(err, "'r8' is neither a register of rv32"),
              "sealed %d: r8 is no RV32 register: %s", sealed, err);
        CHECK(uam_rules_add(rs, "pc=0x80001008,hart=main/hart0,set t0=1", err, sizeof(err)) >= 0
              && uam_rules_enable(rs, 1, false, err, sizeof(err)) == UAM_OK,
              "sealed %d: t0 on main/hart0 (off: the RV32 hart spins at 0x80000000): %s",
              sealed, err);
        CHECK(uam_instrument_altering(rs), "sealed %d: storing, altering", sealed);
        if (!sealed)
            tm_sealed(m);   /* placed before the seal: it stays */
        /* the MIPS hart runs through nops, the RV32 one spins */
        uam_hart_set_pc(uam_machine_hart(m, 1), 0x80001000u);
        const uam_stop_reason why = uam_machine_run(m, 20000);
        CHECK(hreg(c1, "r8") == 0x55 && hreg(c0, "t0") == 0, "sealed %d: it fired on the MIPS "
              "hart alone (%llx / %llx; %s, pc %llx)", sealed, (unsigned long long)hreg(c1, "r8"),
              (unsigned long long)hreg(c0, "t0"), uam_stop_reason_str(why),
              (unsigned long long)c1->pc);
        uam_rule_info ri;
        CHECK(uam_rules_get(rs, 0, &ri) && ri.fired == 1, "sealed %d: once", sealed);
        uam_instrument_remove(rs);
        CHECK(!uam_machine_ninstruments(m), "sealed %d: removed", sealed);
        uam_world_free(uam_machine_world(m));
    }
}

static uam_hook_action set_r8(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)pc;
    unsigned r;
    if (uam_isa_reg_by_name(cpu->isa, "r8", &r))
        cpu->isa->gdb->write_reg(cpu, r, (uintptr_t)ctx);
    return UAM_HOOK_CONTINUE;
}

/* A board's altering hook on the MIPS hart alone, and the snapshot rule for it. */
static void test_hook(void)
{
    static const uint8_t spin[4] = { 0x6f, 0, 0, 0 };   /* RV32 j . */
    for (int sealed = 0; sealed < 2; sealed++) {
        uam_machine *m = two_isas(sealed);
        uam_space_load_bytes(uam_machine_space(m), 0x80000000u, spin, sizeof(spin));
        uam_space_map_ram(uam_machine_space(m), "low", 0, 1 << 16);
        uam_cpu *c1 = uam_machine_cpu(m, 1);
        uam_brick *b1 = uam_machine_find(m, "hart1");
        uam_instrument *h = uam_hook_create(m, "hle", b1);
        CHECK(h && uam_instrument_altering(h) && uam_instrument_target(h) == b1
              && !strcmp(uam_brick_type_name(&h->brick), "hook"), "sealed %d: an altering hook "
              "on hart1", sealed);
        CHECK(uam_hook_add(h, 0x80001008u, set_r8, (void *)(uintptr_t)0x66) == UAM_OK
              && uam_hook_add(h, 0x80001010u, NULL, NULL) == UAM_ERR_INVALID,
              "sealed %d: a pc of it", sealed);
        if (!sealed)
            tm_sealed(m);
        uam_hart_set_pc(uam_machine_hart(m, 1), 0x80001000u);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK, "sealed %d: a snapshot with it", sealed);
        uam_machine_run(m, 20000);
        CHECK(hreg(c1, "r8") == 0x66 && hreg(uam_machine_cpu(m, 0), "t3") == 0,
              "sealed %d: it ran on the MIPS hart", sealed);
        CHECK(uam_snapshot_restore(m, s) == UAM_OK && hreg(c1, "r8") == 0,
              "sealed %d: restored with it", sealed);
        uam_instrument_remove(h);
        CHECK(uam_snapshot_restore(m, s) != UAM_OK && uam_snapshot_error()
              && strstr(uam_snapshot_error(), "hook \"hle\""), "sealed %d: refused without "
              "it: %s", sealed, uam_snapshot_error() ? uam_snapshot_error() : "");
        uam_machine_run(m, 20000);
        CHECK(hreg(c1, "r8") == 0, "sealed %d: removed, it no longer runs", sealed);
        h = uam_hook_create(m, "hle", NULL);
        CHECK(h && uam_hook_add(h, 0x80001008u, set_r8, (void *)(uintptr_t)0x77) == UAM_OK
              && uam_snapshot_restore(m, s) == UAM_OK, "sealed %d: one of that name on every "
              "hart fits again", sealed);
        uam_snapshot_free(s);
        uam_world_free(uam_machine_world(m));
    }
}

int main(void)
{
    test_place();
    test_altering();
    test_coverage();
    test_cmp();
    test_history();
    test_frames();
    test_rules();
    test_trace();
    test_hook();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}

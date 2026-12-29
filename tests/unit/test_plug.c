/*
 * test_plug.c - The tick a slot's change is made at on harts of a cycle clock, where an
 * instruction takes several ticks: uam-run's --plug (src/runner/plug.c as it is) and a change
 * from outside (uam_slot_change).
 *
 * The rule (REDESIGN 25.19, src/runner/plug.h): the timer a tick
 * before the change's fires at the first instruction boundary at or after it, and the change is
 * made at the next boundary, the request's. So a change for tick T is made at the first
 * boundary at or after T where an instruction ends at T - 1, and one instruction after the one
 * that passed T where one spans both. It is the same in every run: interpreter and JIT, whole,
 * cut at every tick, resumed from a snapshot at any, recorded and replayed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uam/bus.h"
#include "uam/isa/m6502.h"
#include "uam/machine_core.h"
#include "uam/record.h"
#include "uam/slot.h"
#include "uam/snapshot.h"

#include "card.h"
#include "plug.h"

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

#define END 400u    /* the runs' last tick */
#define T_MAX 120u  /* the changes' ticks: 1 to this */

/* 2 to 7 cycles an instruction, the period (62) no divisor of anything here. */
static const uint8_t program[] = {
    0xE6, 0x10,         /* 0400 INC $10     5 */
    0xEA,               /* 0402 NOP         2 */
    0xEE, 0x00, 0x02,   /* 0403 INC $0200   6 */
    0xA2, 0x00,         /* 0406 LDX #0      2 */
    0xFE, 0x00, 0x02,   /* 0408 INC $0200,X 7 */
    0xA5, 0x10,         /* 040B LDA $10     3 */
    0x8D, 0x01, 0x02,   /* 040D STA $0201   4 */
    0xE3, 0x20,         /* 0410 ISC ($20,X) 8 */
    0x20, 0x20, 0x04,   /* 0412 JSR 0420    6 */
    0x4C, 0x00, 0x04,   /* 0415 JMP 0400    3 */
};
static const uint8_t sub[] = { 0xEA, 0x60 };           /* 0420 NOP, RTS: 2, 6 */
static const uint8_t vectors[] = { 0x00, 0x04, 0x00, 0x04 };

typedef struct rig {
    uam_world     *w;
    uam_machine   *m;
    uam_slot      *s;
    uam_recorder  *rec;
    uam_replayer  *rep;
    unsigned       n;       /* changes seen */
    uint64_t       at;      /* the last one's tick */
} rig;

static void seen(void *ctx, uam_slot *s, uam_device *out, uam_device *in)
{
    (void)s, (void)out, (void)in;
    rig *r = ctx;
    r->n++;
    r->at = uam_clock_now(uam_machine_clock(r->m));
}

/* A 6502 on its cost table (harts: one, or two in rounds; timed: its bus too) and an empty
 * slot of one card. */
static void rig_make(rig *r, unsigned harts, bool timed, bool jit, const char *rec,
                     const char *rep)
{
    memset(r, 0, sizeof(*r));
    r->w = uam_world_new();
    r->m = uam_machine_new(r->w, "main");
    uam_space *sp = uam_machine_space(r->m);
    uam_clock *root = uam_machine_clock(r->m);
    CHECK(uam_space_map_ram(sp, "ram", 0, 0xB000) == UAM_OK
          && uam_space_map_ram(sp, "high", 0xE000, 0x2000) == UAM_OK
          && uam_clock_set_hz(root, 1000000) == UAM_OK, "the machine");
    for (unsigned h = 0; h < harts; h++) {
        char name[16], cname[24];
        snprintf(name, sizeof(name), "hart%u", h);
        snprintf(cname, sizeof(cname), "hart%u.clock", h);
        uam_hart *hart = uam_machine_add_hart(r->m, name, &uam_isa_m6502);
        CHECK(hart && uam_m6502_configure(hart, &uam_m6502_nmos) == UAM_OK
              && uam_hart_set_clock(hart, uam_cycle_clock(r->m, cname, root, 1, 1)) == UAM_OK
              && (!timed || uam_hart_set_bus_timing(hart, true) == UAM_OK), "a hart");
    }
    r->s = uam_slot_add(r->m, "slot0");
    uam_device *c = test_card_create(r->m, "card", 1);
    CHECK(r->s && c && uam_slot_occupant(r->s, c) == UAM_OK
          && uam_slot_map(r->s, c, sp, 0xB000, TEST_CARD_SIZE, NULL) == UAM_OK, "the slot");
    uam_machine_set_reset_pc(r->m, 0x0400);
    if (rec)
        CHECK((r->rec = uam_world_add_recorder(r->w, "rec", rec)) != NULL, "the recorder");
    if (rep)
        CHECK((r->rep = uam_world_add_replayer(r->w, "rep", rep)) != NULL, "the replayer");
    CHECK(uam_world_seal(r->w) == UAM_OK, "sealed");
    uam_bus *bus = uam_machine_bus(r->m);
    uam_bus_load_bytes(bus, 0x0400, program, sizeof(program));
    uam_bus_load_bytes(bus, 0x0420, sub, sizeof(sub));
    uam_bus_load_bytes(bus, 0xFFFC, vectors, sizeof(vectors));
    CHECK(uam_machine_reset(r->m, 0x0400) == UAM_OK, "reset");
    if (jit)
        CHECK(uam_machine_set_jit(r->m, true), "the JIT");
    CHECK(uam_machine_add_slot_observer(r->m, seen, r) >= 0, "the observer");
}

static void run_to(rig *r, uint64_t t)
{
    uam_machine_set_max_time(r->m, t);
    const uam_stop_reason why = uam_machine_run(r->m, 0);
    CHECK(why == UAM_STOP_TIME_LIMIT, "stopped by %s", uam_stop_reason_str(why));
}

static uint64_t digest(rig *r)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "a snapshot");
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

static void plug(rig *r, unsigned t)
{
    char text[32], err[200];
    snprintf(text, sizeof(text), "slot0=card@%u", t);
    plug_arg a;
    CHECK(plug_parse(text, false, &a, err, sizeof(err))
          && plugs_place(r->w, &a, 1, PLUG_FRESH, NULL, NULL), "--plug %s", text);
}

/* The boundaries of the one hart's instructions, by its clock. */
static unsigned boundaries(uint64_t *b, unsigned max)
{
    rig r;
    unsigned n = 0;
    rig_make(&r, 1, false, false, NULL, NULL);
    b[n++] = 0;
    while (n < max && b[n - 1] < END) {
        uam_machine_run(r.m, 1);
        b[n++] = uam_clock_now(uam_machine_clock(r.m));
    }
    uam_world_free(r.w);
    return n;
}

static uint64_t next_at(const uint64_t *b, uint64_t t)   /* the first at or after t */
{
    while (*b < t)
        b++;
    return *b;
}

/* --plug at every tick: where the change lands, and that nothing about how the machine is run
 * moves it or changes what it leaves. */
static void test_plug(unsigned harts, bool timed, const char *log)
{
    uint64_t b[END];
    const unsigned nb = boundaries(b, END);
    unsigned late = 0;
    CHECK(nb > 40 && b[nb - 1] >= END, "%u boundaries", nb);
    for (unsigned t = 1; t <= T_MAX; t++) {
        rig r;
        rig_make(&r, harts, timed, false, NULL, NULL);
        plug(&r, t);
        run_to(&r, END);
        const uint64_t at = r.at, d = digest(&r);
        CHECK(r.n == 1 && at >= t, "@%u: %u changes, the last at %llu", t, r.n,
              (unsigned long long)at);
        if (harts == 1 && !timed) {
            const uint64_t armed = next_at(b, t - 1), want = next_at(b, armed + 1);
            CHECK(at == want, "@%u: made at %llu, by the rule %llu", t, (unsigned long long)at,
                  (unsigned long long)want);
            late += at != next_at(b, t);
        }
        uam_world_free(r.w);

        rig_make(&r, harts, timed, true, NULL, NULL);
        plug(&r, t);
        run_to(&r, END);
        CHECK(r.at == at && digest(&r) == d, "@%u on the JIT: at %llu, not %llu", t,
              (unsigned long long)r.at, (unsigned long long)at);
        uam_world_free(r.w);

        /* Cut at every tick; and resumed from a snapshot, at each tick near the change. */
        rig_make(&r, harts, timed, t & 1, NULL, NULL);
        plug(&r, t);
        for (unsigned c = 1; c < t + 12; c++) {
            run_to(&r, c);
            if (c + 9 < t)
                continue;
            uam_snapshot *s = NULL;
            CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "a snapshot");
            rig f;
            rig_make(&f, harts, timed, c & 1, NULL, NULL);
            plug(&f, t);
            CHECK(uam_snapshot_restore(f.m, s) == UAM_OK, "restored: %s", uam_snapshot_error());
            run_to(&f, END);
            CHECK((r.n ? !f.n : f.n == 1 && f.at == at) && digest(&f) == d,
                  "@%u resumed at %u: at %llu, not %llu", t, c, (unsigned long long)f.at,
                  (unsigned long long)at);
            uam_snapshot_free(s);
            uam_world_free(f.w);
        }
        run_to(&r, END);
        CHECK(r.at == at && digest(&r) == d, "@%u cut at every tick: at %llu, not %llu", t,
              (unsigned long long)r.at, (unsigned long long)at);
        uam_world_free(r.w);

        /* Recorded (no entry: a change of the run) and replayed. */
        rig_make(&r, harts, timed, t & 1, log, NULL);
        plug(&r, t);
        CHECK(uam_recorder_begin(r.rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
        run_to(&r, END);
        CHECK(r.at == at && uam_recorder_entries(r.rec) == 0
              && uam_recorder_end(r.rec) == UAM_OK, "@%u recorded: at %llu, not %llu", t,
              (unsigned long long)r.at, (unsigned long long)at);
        uam_world_free(r.w);
        rig_make(&r, harts, timed, !(t & 1), NULL, log);
        plug(&r, t);
        char why[300];
        uam_replay_result res = { 0 };
        CHECK(uam_replayer_begin(r.rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin: %s", why);
        run_to(&r, END);
        uam_replayer_result(r.rep, &res);
        CHECK(r.at == at && res.agree, "@%u replayed: at %llu, not %llu: %s", t,
              (unsigned long long)r.at, (unsigned long long)at, res.why);
        uam_world_free(r.w);
    }
    if (harts == 1 && !timed)
        CHECK(late > T_MAX / 2, "an instruction spans the tick at most ticks: %u late", late);
}

/* A change from outside asked for between runs at every tick: at the first boundary after it,
 * and at the same tick of its replay, wherever that is cut. */
static void test_outside(bool timed, const char *log)
{
    uint64_t b[END];
    boundaries(b, END);
    for (unsigned t = 1; t <= T_MAX; t++) {
        rig r;
        rig_make(&r, 1, timed, t & 1, log, NULL);
        CHECK(uam_recorder_begin(r.rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
        run_to(&r, t);
        const uint64_t now = uam_clock_now(uam_machine_clock(r.m));
        CHECK(uam_slot_change(r.s, uam_slot_find(r.s, "card")) == UAM_OK, "asked for");
        run_to(&r, END);
        const uint64_t at = r.at, d = digest(&r);
        CHECK(r.n == 1 && uam_recorder_entries(r.rec) == 1, "one change, one entry");
        CHECK(timed || at == next_at(b, now + 1), "asked for at %llu, made at %llu, not %llu",
              (unsigned long long)now, (unsigned long long)at,
              (unsigned long long)next_at(b, now + 1));
        CHECK(uam_recorder_end(r.rec) == UAM_OK, "end");
        uam_world_free(r.w);
        for (unsigned cut = 0; cut < 2; cut++) {
            rig_make(&r, 1, timed, cut, NULL, log);
            char why[300];
            uam_replay_result res = { 0 };
            CHECK(uam_replayer_begin(r.rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
                  "begin: %s", why);
            for (unsigned c = 1; cut && c < t + 12; c++)
                run_to(&r, c);
            run_to(&r, END);
            uam_replayer_result(r.rep, &res);
            CHECK(r.n == 1 && r.at == at && digest(&r) == d && res.agree && res.entered == 1,
                  "replayed%s: at %llu, not %llu: %s", cut ? ", cut at every tick" : "",
                  (unsigned long long)r.at, (unsigned long long)at, res.why);
            uam_world_free(r.w);
        }
    }
}

int main(void)
{
    char log[] = "/tmp/test_plug.XXXXXX";
    const int fd = mkstemp(log);
    if (fd >= 0)
        close(fd);
    test_plug(1, false, log);
    test_plug(1, true, log);
    test_plug(2, false, log);
    test_outside(false, log);
    test_outside(true, log);
    unlink(log);
    printf("test_plug: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

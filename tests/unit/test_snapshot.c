/*
 * test_snapshot.c - Unit tests for state streams (uam/state.h) and machine
 * snapshots (uam/snapshot.h): exact re-execution after restore (interpreter
 * and JIT), incremental and full restores, files, refusals, extra state,
 * timer tie order, restoring from a PC hook, and the instruments a snapshot is taken
 * with (the altering ones in its brick list, the observing ones nowhere).
 *
 * The machine runs a hand-encoded MIPS32 big-endian program that writes a
 * different RAM page every iteration, reads a timer-driven test device, and
 * takes CP0 timer interrupts.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/blockdev.h"
#include "uam/dev/ahci.h"
#include "uam/dev/fdc.h"
#include "uam/dev/i8237.h"
#include "uam/dev/ide.h"
#include "uam/dev/nvme.h"
#include "uam/dev/pci.h"
#include "uam/instrument.h"
#include "uam/isa/mips32.h"
#include "uam/snapshot.h"
#include "uam/state.h"
#include "uam/uninit.h"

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

#define EQ64(got, want, what) do {                                         \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

static const char *scratch_dir(void)
{
    const char *d = getenv("TMPDIR");
    return d && *d ? d : "/tmp";
}

/* ------------------------------------------------------------------------ */
/* State streams                                                             */
/* ------------------------------------------------------------------------ */

static void test_stream(void)
{
    uam_state_writer *w = uam_state_writer_new(NULL);
    const uint8_t blob[5] = { 1, 2, 3, 4, 5 };
    uam_state_begin(w, "first");
    uam_state_put_u8(w, 0xAB);
    uam_state_put_u16(w, 0xBEEF);
    uam_state_put_u32(w, 0xDEADBEEFu);
    uam_state_put_u64(w, UINT64_C(0x0123456789ABCDEF));
    uam_state_put_bool(w, true);
    uam_state_put_bytes(w, blob, sizeof(blob));
    uam_state_end(w);
    uam_state_begin(w, "second");
    uam_state_put_u32(w, 7);
    uam_state_end(w);
    CHECK(uam_state_writer_ok(w), "writer ok");
    size_t len;
    const uint8_t *data = uam_state_writer_data(w, &len);

    uam_state_reader *r = uam_state_reader_new(data, len, NULL);
    const char *name = uam_state_next(r);
    CHECK(name && !strcmp(name, "first"), "first record");
    EQ64(uam_state_get_u8(r), 0xAB, "u8");
    EQ64(uam_state_get_u16(r), 0xBEEF, "u16");
    EQ64(uam_state_get_u32(r), 0xDEADBEEFu, "u32");
    EQ64(uam_state_get_u64(r), UINT64_C(0x0123456789ABCDEF), "u64");
    CHECK(uam_state_get_bool(r), "bool");
    uint8_t got[5] = { 0 };
    uam_state_get_bytes(r, got, sizeof(got));
    CHECK(!memcmp(got, blob, sizeof(blob)), "bytes");
    uam_state_leave(r, "first");
    name = uam_state_next(r);
    CHECK(name && !strcmp(name, "second"), "second record");
    EQ64(uam_state_get_u32(r), 7, "second value");
    uam_state_leave(r, "second");
    CHECK(uam_state_next(r) == NULL && uam_state_ok(r), "clean end of stream");
    uam_state_reader_free(r);

    /* A record not read to its end is an error (save and restore disagree). */
    r = uam_state_reader_new(data, len, NULL);
    uam_state_next(r);
    uam_state_get_u8(r);
    uam_state_leave(r, "first");
    CHECK(!uam_state_ok(r) && strstr(uam_state_error(r), "unread"), "partial read refused: %s",
          uam_state_error(r) ? uam_state_error(r) : "(none)");
    uam_state_reader_free(r);

    /* Reading past a record, or a byte array of the wrong size, fails and sticks. */
    r = uam_state_reader_new(data, len, NULL);
    uam_state_next(r);
    uam_state_skip(r);
    uam_state_next(r);
    uam_state_get_u64(r);   /* only 4 bytes in "second" */
    CHECK(!uam_state_ok(r), "overrun refused");
    EQ64(uam_state_get_u32(r), 0, "gets return 0 after an error");
    uam_state_reader_free(r);

    r = uam_state_reader_new(data, len, NULL);
    uam_state_next(r);
    for (int i = 0; i < 5; i++)
        uam_state_get_u8(r);   /* skip to the bytes field, misaligned on purpose */
    uint8_t small[4];
    uam_state_get_bytes(r, small, sizeof(small));
    CHECK(!uam_state_ok(r), "wrong-size byte array refused");
    uam_state_reader_free(r);

    /* Truncated stream. */
    r = uam_state_reader_new(data, len - 3, NULL);
    while (uam_state_next(r))
        uam_state_skip(r);
    CHECK(!uam_state_ok(r), "truncated stream refused");
    uam_state_reader_free(r);
    uam_state_writer_free(w);
}

/* Timers with equal deadlines fire in their saved order, however their
 * owners happen to restore them. */
typedef struct tie_timer {
    uam_timer t;
    char      tag;
    char     *log;
} tie_timer;

static void tie_fire(void *ctx)
{
    tie_timer *tt = ctx;
    size_t n = strlen(tt->log);
    tt->log[n] = tt->tag;
    tt->log[n + 1] = 0;
}

/* A record name longer than the reader's buffer (a crafted file) fails the stream. */
static void test_long_name(void)
{
    enum { N = 4000 };
    uint8_t *s = calloc(1, 2 + N + 8);
    CHECK(s != NULL, "allocate");
    s[0] = (uint8_t)N;
    s[1] = (uint8_t)(N >> 8);
    memset(s + 2, 'A', N);                          /* then a payload length of 0 */
    uam_state_reader *r = uam_state_reader_new(s, 2 + N + 8, NULL);
    CHECK(r != NULL, "reader");
    fprintf(stderr, "(an expected state error follows)\n");
    CHECK(uam_state_next(r) == NULL, "a 4000-byte record name is refused");
    uam_state_reader_free(r);
    free(s);
}

static void test_timer_ties(void)
{
    uint64_t icount = 0;
    uam_sched s;
    uam_sched_init(&s, &icount);
    char log[16] = "";
    tie_timer tt[4];
    const char tags[4] = { 'A', 'B', 'C', 'D' };
    for (int i = 0; i < 4; i++) {
        tt[i] = (tie_timer){ .tag = tags[i], .log = log };
        uam_timer_init(&tt[i].t, tie_fire, &tt[i]);
    }
    uam_timer_arm(&s, &tt[0].t, 100);   /* A, B, C tie at 100; D comes first */
    uam_timer_arm(&s, &tt[1].t, 100);
    uam_timer_arm(&s, &tt[2].t, 100);
    uam_timer_arm(&s, &tt[3].t, 50);

    uam_state_writer *w = uam_state_writer_new(&s);
    uam_state_begin(w, "timers");
    for (int i = 3; i >= 0; i--)       /* saved in another order than armed */
        uam_state_put_timer(w, &tt[i].t);
    uam_state_end(w);
    size_t len;
    const uint8_t *data = uam_state_writer_data(w, &len);

    uam_sched_cancel_all(&s);
    EQ64(uam_sched_count(&s), 0, "all timers cancelled");
    uam_state_reader *r = uam_state_reader_new(data, len, &s);
    uam_state_next(r);
    for (int i = 3; i >= 0; i--)
        uam_state_get_timer(r, &tt[i].t);
    uam_state_leave(r, "timers");
    EQ64(uam_sched_count(&s), 0, "nothing armed before arm_timers");
    uam_state_arm_timers(r);
    CHECK(uam_sched_check(&s), "list well formed");
    uam_sched_skip_to(&s, 100);
    uam_sched_run_due(&s);
    CHECK(!strcmp(log, "DABC"), "firing order after restore: %s (want DABC)", log);
    uam_state_reader_free(r);
    uam_state_writer_free(w);
}

/* ------------------------------------------------------------------------ */
/* The test machine                                                          */
/* ------------------------------------------------------------------------ */

#define RAM_SIZE  (UINT64_C(4) << 20)
#define TICK_PHYS UINT64_C(0x1F000000)
#define LOOP_PC   UINT64_C(0x80000010)
#define CP0(r, s) ((r) * 8 + (s))

/* A device with a periodic timer: reads return how often it has fired. */
typedef struct tickdev {
    uam_device dev;
    uam_sched *sched;
    uam_timer  timer;
    uint32_t   count;
    bool       save_timer;   /* false: "forgets" its timer (a buggy device) */
} tickdev;

static void tick_fire(void *ctx)
{
    tickdev *t = ctx;
    t->count++;
    uam_timer_arm(t->sched, &t->timer, uam_sched_now(t->sched) + 333);
}

static uam_status tick_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = UAM_CONTAINER_OF(d, tickdev, dev)->count;
    return UAM_OK;
}

static uam_status tick_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static void tick_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    tickdev *t = UAM_CONTAINER_OF(d, tickdev, dev);
    uam_timer_cancel(t->sched, &t->timer);
}

static void tick_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    tickdev *t = UAM_CONTAINER_OF(d, tickdev, dev);
    uam_state_put_u32(w, t->count);
    if (t->save_timer)
        uam_state_put_timer(w, &t->timer);
}

static void tick_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    tickdev *t = UAM_CONTAINER_OF(d, tickdev, dev);
    t->count = uam_state_get_u32(r);
    if (t->save_timer)
        uam_state_get_timer(r, &t->timer);
}

static const uam_device_ops tick_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,tick", .save = tick_save,
               .restore = tick_restore, .destroy = tick_destroy },
    .endian = UAM_ACC_BE, .read = tick_read, .write = tick_write,
};

/* The same device type without snapshot support. */
static const uam_device_ops tick_ops_nosnap = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,tick-nosnap", .destroy = tick_destroy },
    .endian = UAM_ACC_BE, .read = tick_read, .write = tick_write,
};

/* Another type, and none at all, under the same contract. */
static const uam_device_ops tock_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,tock", .save = tick_save,
               .restore = tick_restore, .destroy = tick_destroy },
    .endian = UAM_ACC_BE, .read = tick_read, .write = tick_write,
};

static const uam_device_ops untyped_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .save = tick_save, .restore = tick_restore,
               .destroy = tick_destroy },
    .endian = UAM_ACC_BE, .read = tick_read, .write = tick_write,
};

static const uam_device_ops stateless_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,stateless", .flags = UAM_BRICK_STATELESS,
               .destroy = tick_destroy },
    .endian = UAM_ACC_BE, .read = tick_read, .write = tick_write,
};

static void put32(uam_machine *m, uint64_t pa, uint32_t w)
{
    uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "load word");
}

static uint32_t gpr(uam_machine *m, unsigned r)
{
    return (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), r * 4, 32);
}

static tickdev *add_tick(uam_machine *m, const uam_device_ops *ops, const char *name, uint64_t base)
{
    tickdev *t = uam_device_new(m, name, sizeof(*t), ops);
    CHECK(t, "place the device");
    if (!t)
        exit(1);
    t->sched = uam_machine_sched(m);
    t->save_timer = true;
    uam_timer_init(&t->timer, tick_fire, t);
    CHECK(uam_space_map_device(uam_machine_space(m), &t->dev, base, 0x100, NULL) == UAM_OK,
          "map %s", name);
    return t;
}

/*
 *   0x00 lui  t1, 0x8010         buffer at 0x80100000
 *   0x04 lui  t2, 0x000F
 *   0x08 ori  t2, t2, 0xF000     page mask 0x000FF000 (256 pages)
 *   0x0c lui  t7, 0xBF00         tick device (kseg1)
 * loop:
 *   0x10 addiu t0, t0, 1
 *   0x14 sll  t3, t0, 12
 *   0x18 and  t3, t3, t2
 *   0x1c addu t3, t3, t1
 *   0x20 sw   t0, 0(t3)          one page per iteration
 *   0x24 lw   t6, 0(t7)          tick count
 *   0x28 addu t5, t5, t6
 *   0x2c b    loop
 *   0x30 nop
 * CP0 timer handler (0x180): count in k0, re-arm 500 Count cycles ahead.
 *
 * build_open places what the machine has, a test may place more, and build_ready seals it
 * and starts the timers; build does both.
 */
static uam_machine *build_open(uint64_t ram_size)
{
    uam_machine *m = tm_new_order(&uam_isa_mips32, true);
    CHECK(m, "machine init");
    uam_machine_set_board_name(m, "snap-test");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, ram_size) == UAM_OK, "map ram");
    add_tick(m, &tick_ops, "tick", TICK_PHYS);
    static const uint32_t prog[] = {
        0x3C098010u, 0x3C0A000Fu, 0x354AF000u, 0x3C0FBF00u,
        0x25080001u, 0x00085B00u, 0x016A5824u, 0x01695821u,
        0xAD680000u, 0x8DEE0000u, 0x01AE6821u, 0x1000FFF8u, 0x00000000u,
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(prog); i++)
        put32(m, 4 * i, prog[i]);
    static const uint32_t handler[] = {
        0x275A0001u, 0x401B4800u, 0x277B01F4u, 0x409B5800u, 0x42000018u,
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(handler); i++)
        put32(m, 0x180 + 4 * i, handler[i]);
    return m;
}

static uam_machine *build_ready(uam_machine *m, bool jit)
{
    tickdev *t = UAM_CONTAINER_OF(uam_brick_device(uam_machine_find(m, "tick")), tickdev, dev);
    tm_seal_at(m, 0x80000000u);
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->isa->sysreg_write(c, CP0(12, 0), (1u << 15) | 1u);   /* IM7 | IE */
    c->isa->sysreg_write(c, CP0(11, 0), 700);              /* Compare */
    uam_timer_arm(uam_machine_sched(m), &t->timer, 333);
    if (jit)
        uam_machine_set_jit(m, true);
    return m;
}

static uam_machine *build(uint64_t ram_size, bool jit)
{
    return build_ready(build_open(ram_size), jit);
}

/* Everything observable: memory, registers, CP0, time, the device. */
static uint64_t state_hash(uam_machine *m)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
#define MIX(v) (h = (h ^ (uint64_t)(v)) * UINT64_C(0x100000001b3))
    const uam_region *ram = uam_bus_region(uam_machine_bus(m), "ram");
    for (uint64_t i = 0; i < ram->size; i += 8) {
        uint64_t w;
        memcpy(&w, ram->host + i, 8);
        MIX(w);
    }
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (size_t i = 0; i < c->regfile_size; i++)
        MIX(c->regfile[i]);
    MIX(c->pc);
    MIX(c->icount);
    MIX(uam_sched_now(uam_machine_sched(m)));
    MIX(uam_sched_next(uam_machine_sched(m)));
    MIX(uam_sched_count(uam_machine_sched(m)));
    static const uint32_t cp0[] = { CP0(9, 0), CP0(11, 0), CP0(12, 0), CP0(13, 0), CP0(14, 0) };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cp0); i++) {
        uint64_t v = 0;
        c->isa->sysreg_read(c, cp0[i], &v);
        MIX(v);
    }
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b))
        if (b->type == &tick_ops.brick)
            MIX(UAM_CONTAINER_OF(uam_brick_device(b), tickdev, dev)->count);
#undef MIX
    return h;
}

/* ------------------------------------------------------------------------ */
/* Machine snapshots                                                         */
/* ------------------------------------------------------------------------ */

/* Restore + re-run gives bit-identical results, repeatedly; the incremental
 * path (restoring the baseline) undoes JIT fast-path stores; translated code
 * survives. */
static void test_restore_loop(bool jit)
{
    const char *mode = jit ? "jit" : "interp";
    uam_machine *m = build(RAM_SIZE, jit);
    uam_machine_run(m, 20000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "%s: take", mode);
    if (!s) {
        tm_free(m);
        return;
    }
    const uint64_t h0 = state_hash(m);
    uam_machine_run(m, 30000);
    const uint64_t h1 = state_hash(m);
    CHECK(h1 != h0, "%s: the run changed the state", mode);
    CHECK(gpr(m, 26) > 0, "%s: timer interrupts were taken", mode);

    uint64_t translated = 0;
    for (int i = 0; i < 5; i++) {
        CHECK(uam_snapshot_restore(m, s) == UAM_OK, "%s: restore %d", mode, i);
        CHECK(state_hash(m) == h0, "%s: state after restore %d matches the snapshot", mode, i);
        CHECK(uam_sched_check(uam_machine_sched(m)), "%s: timer list well formed", mode);
        uam_machine_run(m, 30000);
        CHECK(state_hash(m) == h1, "%s: re-run %d is bit-identical", mode, i);
        if (i == 1)
            translated = uam_machine_exec(m, 0)->stats.blocks_translated;
    }
    EQ64(uam_machine_exec(m, 0)->stats.blocks_translated, translated, "translated code survives restores");

    /* A stop requested after the snapshot does not survive the restore. */
    uam_machine_stop(m, 3);
    CHECK(uam_machine_run(m, 1000) == UAM_STOP_REQUEST, "%s: stop request pending", mode);
    uam_snapshot_restore(m, s);
    uam_machine_run(m, 30000);
    CHECK(state_hash(m) == h1, "%s: runs again after a restore that follows a stop", mode);
    if (jit)
        CHECK(uam_machine_exec(m, 0)->stats.blocks_native > 0, "jit: blocks ran natively");

    uam_snapshot_info info;
    uam_snapshot_get_info(s, &info);
    EQ64(info.mem_bytes, RAM_SIZE, "info: memory covered");
    CHECK(info.mem_pages > 0 && info.mem_pages <= 257, "info: only non-zero pages stored (%llu)",
          (unsigned long long)info.mem_pages);
    CHECK(!strcmp(info.board, "snap-test") && !strcmp(info.machine, "main"), "info: names");
    /* The list sealing made, in the order placed: the hart (its type is its ISA), the
     * space and the clock placed with it, the device. */
    static const struct { uam_kind kind; const char *type, *name; } want[] = {
        { UAM_KIND_HART, "mips32", "hart0" }, { UAM_KIND_SPACE, "bus", "bus" },
        { UAM_KIND_CLOCK, "instruction-clock", "clock" }, { UAM_KIND_DEVICE, "test,tick", "tick" },
    };
    CHECK(info.nbricks == UAM_ARRAY_LEN(want), "info: %u bricks", (unsigned)info.nbricks);
    for (uint32_t i = 0; i < UAM_ARRAY_LEN(want); i++) {
        uam_snapshot_brick b = { 0 };
        CHECK(uam_snapshot_brick_at(s, i, &b) && b.kind == want[i].kind
              && !strcmp(b.type, want[i].type) && !strcmp(b.name, want[i].name),
              "info: brick %u is %s \"%s\"", (unsigned)i, b.type ? b.type : "-",
              b.name ? b.name : "-");
    }
    uam_snapshot_brick none;
    CHECK(!uam_snapshot_brick_at(s, info.nbricks, &none), "info: no brick past the list");
    uam_snapshot_free(s);
    tm_free(m);
}

/*
 * Two processors run one program: an LL/SC increment of a shared counter, each
 * keeping a private sum (t5) of the values it obtained - which depends on how
 * the two were interleaved - and storing each value into a page of its own.
 */
static uam_machine *build_smp(bool jit)
{
    uam_machine *m = tm_new_order(&uam_isa_mips32, true);
    CHECK(m, "smp: machine init");
    uam_machine_set_board_name(m, "snap-smp");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) == UAM_OK, "smp: map ram");
    CHECK(uam_machine_add_harts(m, &uam_isa_mips32, 1) == UAM_OK
          && uam_hart_set_big_endian(uam_machine_hart(m, 1), true) == UAM_OK, "smp: second processor");
    static const uint32_t prog[] = {
        0x3C098010u, /* lui  t1, 0x8010         shared counter at 0x80100000 */
        0x3C0A000Fu, /* lui  t2, 0x000f */
        0x354AF000u, /* ori  t2, t2, 0xf000     page mask */
        0xC1280000u, /* ll   t0, 0(t1)          loop */
        0x25080001u, /* addiu t0, t0, 1 */
        0x01006025u, /* or   t4, t0, zero */
        0xE1280000u, /* sc   t0, 0(t1) */
        0x1100FFFBu, /* beq  t0, zero, loop */
        0x00000000u, /* nop */
        0x01AC6821u, /* addu t5, t5, t4         private sum */
        0x000C5B00u, /* sll  t3, t4, 12 */
        0x016A5824u, /* and  t3, t3, t2 */
        0x01695821u, /* addu t3, t3, t1 */
        0xAD6C0004u, /* sw   t4, 4(t3)          one page per value */
        0x1000FFF4u, /* b    loop */
        0x00000000u, /* nop */
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(prog); i++)
        put32(m, 4 * i, prog[i]);
    uam_machine_set_quantum(m, 97);
    tm_seal_at(m, 0x80000000u);
    if (jit)
        uam_machine_set_jit(m, true);
    return m;
}

static uint64_t smp_hash(uam_machine *m)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
#define MIX(v) (h = (h ^ (uint64_t)(v)) * UINT64_C(0x100000001b3))
    const uam_region *ram = uam_bus_region(uam_machine_bus(m), "ram");
    for (uint64_t i = 0; i < ram->size; i += 8) {
        uint64_t w;
        memcpy(&w, ram->host + i, 8);
        MIX(w);
    }
    for (unsigned c = 0; c < uam_machine_ncpus(m); c++) {
        uam_cpu *cpu = uam_machine_cpu(m, c);
        for (size_t i = 0; i < cpu->regfile_size; i++)
            MIX(cpu->regfile[i]);
        MIX(cpu->pc);
        MIX(cpu->icount);
    }
    MIX(uam_sched_now(uam_machine_sched(m)));
#undef MIX
    return h;
}

/* A multiprocessor machine: snapshots hold every processor and where the
 * interleaving stands (mid-slice here: 97 does not divide the run lengths),
 * so restore + re-run is bit-identical, as is a run split in two. */
static void test_smp(bool jit)
{
    const char *mode = jit ? "smp jit" : "smp interp";
    uam_machine *m = build_smp(jit);
    uam_machine *ref = build_smp(jit);
    uam_machine_run(ref, 50000);   /* one uninterrupted run */
    const uint64_t want = smp_hash(ref);
    CHECK(gpr(ref, 13) != 0 && uam_cpu_reg_read(uam_machine_cpu(ref, 1), 13 * 4, 32) != 0,
          "%s: both processors counted", mode);
    tm_free(ref);

    uam_machine_run(m, 20000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "%s: take", mode);
    if (!s) {
        tm_free(m);
        return;
    }
    const uint64_t h0 = smp_hash(m);
    uam_machine_run(m, 30000);
    CHECK(smp_hash(m) == want, "%s: a run split in two matches the uninterrupted one", mode);
    for (int i = 0; i < 4; i++) {
        CHECK(uam_snapshot_restore(m, s) == UAM_OK, "%s: restore %d", mode, i);
        CHECK(smp_hash(m) == h0, "%s: state after restore %d matches the snapshot", mode, i);
        uam_machine_run(m, 30000);
        CHECK(smp_hash(m) == want, "%s: re-run %d is bit-identical", mode, i);
    }

    /* A snapshot only fits a machine with as many processors. */
    uam_machine *one = tm_new_order(&uam_isa_mips32, true);
    CHECK(one, "smp: uniprocessor init");
    uam_machine_set_board_name(one, "snap-smp");
    uam_bus_map_ram(uam_machine_bus(one), "ram", 0, RAM_SIZE);
    tm_seal_at(one, 0x80000000u);
    CHECK(uam_snapshot_restore(one, s) == UAM_ERR_INVALID, "%s: refused with one processor", mode);
    tm_free(one);
    uam_snapshot_free(s);
    tm_free(m);
}

/* Instructions every processor has run (they all start at 0). */
static uint64_t smp_insns(uam_machine *m)
{
    uint64_t n = 0;
    for (unsigned c = 0; c < uam_machine_ncpus(m); c++)
        n += uam_machine_cpu(m, c)->icount;
    return n;
}

typedef struct smp_hook {
    uam_machine  *m;
    unsigned      arrivals, at;   /* act on arrival number `at` */
    uam_snapshot *snap;           /* take: out; restore: in */
    bool          restore, done;
} smp_hook;

static uam_hook_action smp_hook_fn(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu; (void)pc;
    smp_hook *h = ctx;
    if (h->done || ++h->arrivals != h->at)
        return UAM_HOOK_CONTINUE;
    h->done = true;
    if (h->restore)
        CHECK(uam_snapshot_restore(h->m, h->snap) == UAM_OK, "smp hook: restore");
    else
        CHECK(uam_snapshot_take(h->m, &h->snap) == UAM_OK, "smp hook: take");
    return UAM_HOOK_CONTINUE;
}

/* Snapshots taken and restored by a PC hook, in the middle of a slice of
 * either processor, continue exactly like the uninterrupted run. */
static void test_smp_in_hook(bool jit)
{
    const char *mode = jit ? "smp hook jit" : "smp hook interp";
    uam_machine *m = build_smp(jit);
    uam_machine_run(m, 50000);
    const uint64_t want = smp_hash(m);
    tm_free(m);

    for (unsigned c = 0; c < 2; c++) {
        /* take on processor c's 300th store, mid-slice; finish the run; restore it
         * between runs and run to the same total */
        m = build_smp(jit);
        smp_hook h = { .m = m, .at = 300 };
        uam_exec_add_pc_hook(uam_machine_exec(m, c), 0x80000034u, smp_hook_fn, &h);
        uam_machine_run(m, 50000);
        CHECK(h.done && h.snap, "%s: cpu %u: snapshot taken", mode, c);
        CHECK(smp_hash(m) == want, "%s: cpu %u: taking does not disturb the run", mode, c);
        if (!h.snap) {
            tm_free(m);
            continue;
        }
        uam_exec_remove_pc_hook(uam_machine_exec(m, c), 0x80000034u, smp_hook_fn, &h);
        CHECK(uam_snapshot_restore(m, h.snap) == UAM_OK, "%s: cpu %u: restore", mode, c);
        uam_machine_run(m, 50000 - smp_insns(m));
        CHECK(smp_hash(m) == want, "%s: cpu %u: resumed from a mid-slice snapshot", mode, c);

        /* restore that snapshot from a hook, later in another run */
        smp_hook r = { .m = m, .at = 500, .snap = h.snap, .restore = true };
        uam_snapshot *start = NULL;
        CHECK(uam_snapshot_take(m, &start) == UAM_OK, "%s: take", mode);
        uam_snapshot_restore(m, h.snap);
        uam_machine_run(m, 3000);
        uam_exec_add_pc_hook(uam_machine_exec(m, 1 - c), 0x80000034u, smp_hook_fn, &r);
        uam_machine_run(m, 20000);
        CHECK(r.done, "%s: cpu %u: restored from a hook", mode, c);
        uam_exec_remove_pc_hook(uam_machine_exec(m, 1 - c), 0x80000034u, smp_hook_fn, &r);
        uam_machine_run(m, 50000 - smp_insns(m));
        CHECK(smp_hash(m) == want, "%s: cpu %u: a hook's restore resumes exactly", mode, c);
        uam_snapshot_free(start);
        uam_snapshot_free(h.snap);
        tm_free(m);
    }
}

/* Restoring a snapshot that is not the baseline (full compare), and files. */
static void test_full_and_file(void)
{
    uam_machine *m = build(RAM_SIZE, true);
    uam_machine_run(m, 20000);
    uam_snapshot *s, *s2;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take s");
    const uint64_t h0 = state_hash(m);
    uam_machine_run(m, 30000);
    const uint64_t h1 = state_hash(m);
    uam_machine_run(m, 30000);
    CHECK(uam_snapshot_take(m, &s2) == UAM_OK, "take s2 (new baseline)");
    const uint64_t h2 = state_hash(m);
    uam_machine_run(m, 10000);

    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore an older snapshot");
    CHECK(state_hash(m) == h0, "full restore matches");
    uam_machine_run(m, 30000);
    CHECK(state_hash(m) == h1, "re-run after full restore is identical");
    CHECK(uam_snapshot_restore(m, s2) == UAM_OK, "restore the newer one");
    CHECK(state_hash(m) == h2, "and back again");

    char path[512];
    snprintf(path, sizeof(path), "%s/uam-test-%d.snap", scratch_dir(), (int)getpid());
    CHECK(uam_snapshot_save(s, path) == UAM_OK, "save to %s", path);
    tm_free(m);

    /* A fresh machine (interpreter this time) resumes from the file. */
    m = build(RAM_SIZE, false);
    CHECK(uam_machine_load_snapshot(m, path) == UAM_OK, "load + restore from file");
    CHECK(state_hash(m) == h0, "state from file matches");
    uam_machine_run(m, 30000);
    CHECK(state_hash(m) == h1, "re-run from file is identical (across backends)");
    tm_free(m);

    /* A corrupted file is refused. */
    FILE *f = fopen(path, "r+b");
    CHECK(f != NULL, "reopen");
    if (f) {
        fseek(f, 200, SEEK_SET);
        int c = fgetc(f);
        fseek(f, 200, SEEK_SET);
        fputc(c ^ 0x40, f);
        fclose(f);
    }
    uam_snapshot *bad = NULL;
    fprintf(stderr, "(expected snapshot errors follow)\n");
    CHECK(uam_snapshot_load(path, &bad) != UAM_OK && !bad, "corrupt file refused");
    CHECK(uam_snapshot_load("/nonexistent/uam.snap", &bad) != UAM_OK, "missing file refused");
    remove(path);
    uam_snapshot_free(s);
    uam_snapshot_free(s2);
}

static void test_refusals(void)
{
    uam_snapshot *s = NULL;

    /* A device with no save/restore. */
    uam_machine *m = build_open(RAM_SIZE);
    add_tick(m, &tick_ops_nosnap, "legacy", TICK_PHYS + 0x1000);
    build_ready(m, false);
    CHECK(uam_snapshot_take(m, &s) == UAM_ERR_INVALID && !s, "device without save refused");
    tm_free(m);

    /* Stateless devices are fine. */
    m = build_open(RAM_SIZE);
    add_tick(m, &stateless_ops, "plain", TICK_PHYS + 0x1000);
    build_ready(m, false);
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "stateless device accepted");
    uam_snapshot_free(s);
    s = NULL;
    tm_free(m);

    /* An armed timer nobody saves. */
    m = build(RAM_SIZE, false);
    uam_device *tick = uam_brick_device(uam_machine_find(m, "tick"));
    UAM_CONTAINER_OF(tick, tickdev, dev)->save_timer = false;
    uam_machine_run(m, 1000);
    CHECK(uam_snapshot_take(m, &s) == UAM_ERR_INVALID && !s, "unsaved armed timer refused");
    tm_free(m);

    /* Restore into an incompatible machine changes nothing. */
    m = build(RAM_SIZE, false);
    uam_machine_run(m, 5000);
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    tm_free(m);
    uam_machine *other = build(RAM_SIZE * 2, false);
    uam_machine_run(other, 100);
    uint64_t before = state_hash(other);
    CHECK(uam_snapshot_restore(other, s) == UAM_ERR_INVALID, "other RAM size refused");
    CHECK(state_hash(other) == before, "refused restore left the machine alone");
    tm_free(other);

    other = build_open(RAM_SIZE);
    add_tick(other, &tick_ops, "extra", TICK_PHYS + 0x1000);
    build_ready(other, false);
    CHECK(uam_snapshot_restore(other, s) == UAM_ERR_INVALID, "extra device refused");
    tm_free(other);

    other = build(RAM_SIZE, false);
    uam_machine_set_board_name(other, "something-else");
    CHECK(uam_snapshot_restore(other, s) == UAM_ERR_INVALID, "other board refused");
    tm_free(other);
    uam_snapshot_free(s);
}

/* The device table a restore keeps for repeat restores is rebuilt when the device list
 * changes. Nothing is placed after sealing; a device taken out (uam_machine_remove_device,
 * for the core's tests) makes the next restore of that snapshot check the machine again
 * (and refuse it: the snapshot lists the device gone). The machine's brick list loses
 * the device too, so a snapshot taken afterwards lists what is there. */
static void test_device_cache(void)
{
    uam_machine *m = build_open(RAM_SIZE);
    tickdev *late = add_tick(m, &tick_ops, "late", TICK_PHYS + 0x1000);
    build_ready(m, false);
    uam_machine_run(m, 5000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "cache: take");
    uam_machine_run(m, 5000);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "cache: restore builds the table");
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "cache: restore reuses it");
    CHECK(m->snap_devs != NULL, "cache: the table is kept");
    uam_bus_unmap_mmio(uam_machine_bus(m), uam_bus_region(uam_machine_bus(m), "late"));
    CHECK(uam_machine_remove_device(m, &late->dev) == UAM_OK, "cache: a device taken out");
    CHECK(m->snap_devs == NULL, "cache: taking a device out drops the table");
    fprintf(stderr, "(expected snapshot errors follow)\n");
    CHECK(uam_snapshot_restore(m, s) == UAM_ERR_INVALID,
          "cache: a device taken out after the table was built is seen");
    CHECK(strstr(uam_snapshot_error(), "the machine has no brick 4, device test,tick \"late\""),
          "cache: the refusal names the device gone (%s)", uam_snapshot_error());
    uam_snapshot *after = NULL;
    CHECK(uam_snapshot_take(m, &after) == UAM_OK, "cache: take without the device");
    uam_snapshot_info in = { 0 };
    if (after)
        uam_snapshot_get_info(after, &in);
    CHECK(in.nbricks == 4, "cache: the list lost the device (%u bricks)", (unsigned)in.nbricks);
    for (uint32_t i = 0; after && i < in.nbricks; i++) {
        uam_snapshot_brick b;
        CHECK(uam_snapshot_brick_at(after, i, &b) && strcmp(b.name, "late"),
              "cache: brick %u is not the device gone", (unsigned)i);
    }
    CHECK(after && uam_snapshot_restore(m, after) == UAM_OK, "cache: and restores");
    uam_snapshot_free(after);
    uam_snapshot_free(s);
    tm_free(m);
}

/* ---- snapshot files ---- */

static uint8_t *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    uint8_t *d = NULL;
    *len = 0;
    if (f && fseek(f, 0, SEEK_END) == 0) {
        long n = ftell(f);
        rewind(f);
        d = n > 0 ? malloc((size_t)n) : NULL;
        if (d && fread(d, 1, (size_t)n, f) == (size_t)n)
            *len = (size_t)n;
    }
    if (f)
        fclose(f);
    return d;
}

static void write_all(const char *path, const uint8_t *d, size_t len)
{
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(d, 1, len, f) == len, "write %s", path);
    if (f)
        fclose(f);
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* Loading `len` bytes `d` is refused, with a line holding `want` (NULL: any line). */
static void load_refused(const char *path, const uint8_t *d, size_t len, const char *want,
                         const char *what)
{
    write_all(path, d, len);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_load(path, &s) == UAM_ERR_INVALID && !s, "%s: refused", what);
    CHECK(!want || strstr(uam_snapshot_error(), want), "%s: the line \"%s\" says \"%s\"", what,
          uam_snapshot_error(), want ? want : "");
    CHECK(!strchr(uam_snapshot_error(), '\n'), "%s: one line", what);
    uam_snapshot_free(s);
}

/* The file layout (version 6: board, the machine count (one), the world's time and its
 * state (none), then the machine: its name, the brick list in two parts - the sealed
 * bricks, then the altering instruments, none here - the state, then the regions, each
 * naming its space after its own name), and a file that is from an older ember
 * (version 1 to 4), truncated anywhere, has an absurd count, a world of several machines or
 * a world state beside one machine, an
 * over-long string, a NUL in a string, a wrong checksum or bytes after it, is refused
 * with one line and without reading outside what it holds (run under the address
 * sanitizer, the build-asan setup). */
static void test_file_format(void)
{
    uam_machine *m = build(RAM_SIZE, false);
    uam_machine_run(m, 5000);
    char path[512], bad[512];
    snprintf(path, sizeof(path), "%s/uam-test-fmt-%d.snap", scratch_dir(), (int)getpid());
    snprintf(bad, sizeof(bad), "%s/uam-test-bad-%d.snap", scratch_dir(), (int)getpid());
    CHECK(uam_machine_save_snapshot(m, path) == UAM_OK, "file: save");
    const uint64_t wt = uam_machine_world_time(m);
    tm_free(m);
    size_t len;
    uint8_t *d = read_all(path, &len);
    CHECK(d && len > 100, "file: read back");
    if (!d) {
        remove(path);
        return;
    }

    /* The header, field by field. */
    static const struct { uint8_t kind; const char *type, *name; } want[] = {
        { UAM_KIND_HART, "mips32", "hart0" }, { UAM_KIND_SPACE, "bus", "bus" },
        { UAM_KIND_CLOCK, "instruction-clock", "clock" }, { UAM_KIND_DEVICE, "test,tick", "tick" },
    };
    size_t o = 0;
    CHECK(!memcmp(d, "UAMSNAP", 8), "file: magic");
    CHECK(le32(d + 8) == 6 && le32(d + 12) == 0, "file: version 6, flags 0");
    o = 16;
    CHECK(le16(d + o) == 9 && !memcmp(d + o + 2, "snap-test", 9), "file: board");
    o += 2 + 9;
    const size_t machines_at = o;
    CHECK(le32(d + o) == 1, "file: one machine");
    CHECK(wt && (le32(d + o + 4) | (uint64_t)le32(d + o + 8) << 32) == wt,
          "file: the machine's world time (%llu)", (unsigned long long)wt);
    CHECK(le32(d + o + 12) == 0 && le32(d + o + 16) == 0, "file: no world state");
    o += 4 + 8 + 8;
    CHECK(le16(d + o) == 4 && !memcmp(d + o + 2, "main", 4), "file: machine");
    o += 2 + 4;
    const size_t count_at = o;
    CHECK(le32(d + o) == UAM_ARRAY_LEN(want), "file: brick count %u", (unsigned)le32(d + o));
    o += 4;
    const size_t list_at = o;
    for (size_t i = 0; i < UAM_ARRAY_LEN(want) && o + 5 < len; i++) {
        size_t tl = strlen(want[i].type), nl = strlen(want[i].name);
        CHECK(d[o] == want[i].kind, "file: brick %zu kind", i);
        CHECK(le16(d + o + 1) == tl && !memcmp(d + o + 3, want[i].type, tl), "file: brick %zu type", i);
        o += 3 + tl;
        CHECK(le16(d + o) == nl && !memcmp(d + o + 2, want[i].name, nl), "file: brick %zu name", i);
        o += 2 + nl;
    }
    CHECK(o + 4 < len && le32(d + o) == 0, "file: no altering instrument");
    o += 4;
    const size_t list_end = o;
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_load(path, &s) == UAM_OK, "file: loads");
    uam_snapshot_info in = { 0 };
    if (s)
        uam_snapshot_get_info(s, &in);
    EQ64(le32(d + o) | (uint64_t)le32(d + o + 4) << 32, in.pc, "file: pc after the list");
    uam_snapshot_free(s);
    /* After pc, icount and now, the state; then the one region: "ram" of space "bus", at
     * 0, RAM, a store of its own. */
    const size_t state_len = le32(d + o + 24);
    size_t ro = o + 32 + state_len;
    CHECK(ro + 40 < len && le32(d + ro) == 1, "file: one region");
    ro += 4;
    CHECK(ro + 36 < len && le16(d + ro) == 3 && !memcmp(d + ro + 2, "ram", 3), "file: its name");
    ro += 5;
    CHECK(ro + 31 < len && le16(d + ro) == 3 && !memcmp(d + ro + 2, "bus", 3),
          "file: then its space");
    ro += 5;
    CHECK(ro + 26 < len && le32(d + ro) == 0 && le32(d + ro + 8) == (uint32_t)RAM_SIZE
          && d[ro + 16] == UAM_REGION_RAM && d[ro + 18] == 0,
          "file: base, size, kind, a store of its own");

    uint8_t *t = malloc(len + 1);
    if (!t) {
        free(d);
        remove(path);
        return;
    }
    fprintf(stderr, "(expected snapshot errors follow)\n");

    memcpy(t, d, len);
    t[8] = 1;
    load_refused(bad, t, len, "from an older ember (format version 1", "file: version 1");
    t[8] = 2;
    load_refused(bad, t, len, "from an older ember (format version 2", "file: version 2");
    t[8] = 3;
    load_refused(bad, t, len, "from an older ember (format version 3", "file: version 3");
    t[8] = 4;
    load_refused(bad, t, len, "from an older ember (format version 4", "file: version 4");
    t[8] = 5;
    load_refused(bad, t, len, "from an older ember (format version 5; this one reads version 6)",
                 "file: version 5");
    t[8] = 7;
    load_refused(bad, t, len, "format version 7 is not one", "file: a later version");
    memcpy(t, d, len);
    t[machines_at] = 2;
    load_refused(bad, t, len, "the file is a snapshot of a world of 2 machines",
                 "file: a world of two machines");
    t[machines_at] = 0;
    load_refused(bad, t, len, "a machine count of 0 is none", "file: no machine");
    t[machines_at] = t[machines_at + 1] = t[machines_at + 2] = 0xff;
    load_refused(bad, t, len, "a machine count of 16777215 is more than the file holds",
                 "file: an absurd machine count");
    memcpy(t, d, len);
    t[machines_at + 12] = 1;
    load_refused(bad, t, len, "a world state of 1 bytes in a world of one machine",
                 "file: a world state beside one machine");

    /* Every cut through the header and the list, and a spread of cuts through the rest. */
    for (size_t n = 0; n < list_end + 40; n++)
        load_refused(bad, d, n, NULL, "file: truncated in the header");
    for (size_t n = list_end + 40; n < len; n += 997)
        load_refused(bad, d, n, NULL, "file: truncated");
    load_refused(bad, d, len - 1, "truncated", "file: the checksum cut");
    load_refused(bad, d, list_at + 7, "brick count of 4 is more than the file holds",
                 "file: a list cut before its bricks could fit");
    /* cut in the middle of the second brick's name length */
    const size_t name_len_at = list_at + 3 + strlen(want[0].type) + 2 + strlen(want[0].name)
                               + 3 + strlen(want[1].type);
    load_refused(bad, d, name_len_at + 1, "truncated", "file: a truncated list");

    memcpy(t, d, len);
    t[count_at] = t[count_at + 1] = t[count_at + 2] = 0xff;
    t[count_at + 3] = 0x0f;
    load_refused(bad, t, len, "brick count of 268435455 is more than the file holds",
                 "file: an absurd brick count");
    t[count_at] = 0xe8;
    t[count_at + 1] = 0x03;
    t[count_at + 2] = t[count_at + 3] = 0;
    load_refused(bad, t, list_at + 100, "brick count of 1000 is more than the file holds",
                 "file: a count beyond what is left");

    /* The first brick's type claims 0xffff bytes: more than a short file has left. */
    memcpy(t, d, len);
    t[list_at + 1] = t[list_at + 2] = 0xff;
    load_refused(bad, t, list_at + 200, "a string of 65535 bytes is longer than the rest",
                 "file: an over-long string");
    memcpy(t, d, len);
    t[16] = t[17] = 0xff;
    load_refused(bad, t, list_at, "a string of 65535 bytes is longer than the rest",
                 "file: an over-long board name");

    memcpy(t, d, len);
    t[list_at + 3] = 0;
    load_refused(bad, t, len, "holds a NUL byte", "file: a NUL in a type");
    memcpy(t, d, len);
    t[list_at] = 200;
    load_refused(bad, t, len, "brick 0 has an unknown kind (200)", "file: an unknown kind");
    memcpy(t, d, len);
    t[list_at] = UAM_KIND_INSTRUMENT;
    load_refused(bad, t, len, "brick 0 has an instrument's kind", "file: an instrument sealed");
    memcpy(t, d, len);
    t[list_end - 4] = t[list_end - 3] = t[list_end - 2] = 0xff;
    t[list_end - 1] = 0x0f;
    load_refused(bad, t, len, "instrument count of 268435455 is more than the file holds",
                 "file: an absurd instrument count");
    memcpy(t, d, len);
    t[list_at + 3] ^= 0x20;   /* "Mips32be": still a string, no longer what was summed */
    load_refused(bad, t, len, "checksum mismatch", "file: a changed name");
    memcpy(t, d, len);
    t[len] = 0;
    load_refused(bad, t, len + 1, "1 bytes after the checksum", "file: a byte after the checksum");

    free(t);
    free(d);
    remove(bad);
    remove(path);
}

/* A machine of the build with one more device, `extra`, of the given type (NULL: none). */
static uam_machine *build_extra(const uam_device_ops *ops, const uam_device_ops *ops2)
{
    uam_machine *m = build_open(RAM_SIZE);
    if (ops)
        add_tick(m, ops, "extra", TICK_PHYS + 0x1000);
    if (ops2)
        add_tick(m, ops2, "extra2", TICK_PHYS + 0x2000);
    return build_ready(m, false);
}

/* Restoring s into m is refused, leaves m as it was, and the line says `want`. */
static void refused(uam_machine *m, const uam_snapshot *s, const char *want, const char *what)
{
    uam_machine_run(m, 100);
    const uint64_t before = state_hash(m);
    CHECK(uam_snapshot_restore(m, s) == UAM_ERR_INVALID, "%s: refused", what);
    CHECK(state_hash(m) == before, "%s: the machine is left alone", what);
    CHECK(!strcmp(uam_snapshot_error(), want), "%s: the line is \"%s\", want \"%s\"", what,
          uam_snapshot_error(), want);
}

/* A snapshot carries its machine's brick list; a machine built otherwise refuses it at the
 * first brick that differs, naming it on both sides. */
static void test_brick_list(void)
{
    uam_machine *m = build_extra(&tick_ops, NULL);
    uam_machine_run(m, 5000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "list: take");
    const uint64_t h = state_hash(m);
    tm_free(m);
    if (!s)
        return;

    m = build_extra(&tick_ops, NULL);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "list: a machine built the same way restores it");
    CHECK(state_hash(m) == h, "list: and is in its state");
    CHECK(!*uam_snapshot_error(), "list: no refusal kept after a success");
    tm_free(m);

    fprintf(stderr, "(expected snapshot errors follow)\n");
    m = build_extra(&tock_ops, NULL);
    refused(m, s, "brick 4 is test,tick \"extra\", the machine has test,tock \"extra\"",
            "list: another type under the same name");
    tm_free(m);

    m = build_extra(&untyped_ops, NULL);
    refused(m, s, "brick 4 is test,tick \"extra\", the machine has ? \"extra\"",
            "list: a device of no type");
    tm_free(m);

    m = build_extra(&tick_ops, &tick_ops);
    refused(m, s, "the machine has 6 bricks, the snapshot 5: the snapshot has no brick 5, "
            "device test,tick \"extra2\"", "list: one device more");
    tm_free(m);

    m = build_extra(NULL, NULL);
    refused(m, s, "the snapshot has 5 bricks, the machine 4: the machine has no brick 4, "
            "device test,tick \"extra\"", "list: one device fewer");
    tm_free(m);

    uam_snapshot_free(s);

    /* An untyped device is written with no type and matches itself. */
    m = build_extra(&untyped_ops, NULL);
    s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "list: take with an untyped device");
    uam_snapshot_brick b = { 0 };
    CHECK(s && uam_snapshot_brick_at(s, 4, &b) && !strcmp(b.type, "") && !strcmp(b.name, "extra"),
          "list: an untyped device has the empty type");
    char path[512];
    snprintf(path, sizeof(path), "%s/uam-test-list-%d.snap", scratch_dir(), (int)getpid());
    CHECK(s && uam_snapshot_save(s, path) == UAM_OK, "list: save");
    tm_free(m);
    m = build_extra(&untyped_ops, NULL);
    CHECK(uam_machine_load_snapshot(m, path) == UAM_OK, "list: and restores from its file");
    tm_free(m);
    m = build_extra(&tick_ops, NULL);
    CHECK(uam_machine_load_snapshot(m, path) == UAM_ERR_INVALID
          && !strcmp(uam_snapshot_error(),
                     "brick 4 is ? \"extra\", the machine has test,tick \"extra\""),
          "list: a file's list is compared too (%s)", uam_snapshot_error());
    tm_free(m);
    remove(path);
    uam_snapshot_free(s);
}

/* Dirty tracking stops when the machine forgets its baseline: writers get their
 * direct path back, and a later snapshot still round-trips exactly. */
static void test_dirty_stop(void)
{
    uam_machine *m = build(RAM_SIZE, true);
    uam_machine_run(m, 20000);

    /* The one-shot helper keeps no baseline. */
    char path[512];
    snprintf(path, sizeof(path), "%s/uam-test-dirty-%d.snap", scratch_dir(), (int)getpid());
    CHECK(uam_machine_save_snapshot(m, path) == UAM_OK, "dirty: save to a file");
    CHECK(!uam_machine_bus(m)->track_dirty, "dirty: save to a file leaves no tracking on");
    CHECK(uam_machine_load_snapshot(m, path) == UAM_OK, "dirty: load from a file");
    CHECK(!uam_machine_bus(m)->track_dirty, "dirty: load from a file leaves no tracking on");
    remove(path);

    uam_snapshot *other = NULL, *s = NULL;
    CHECK(uam_snapshot_take(m, &other) == UAM_OK, "dirty: take another");
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "dirty: take");
    if (!s) {
        uam_snapshot_free(other);
        tm_free(m);
        return;
    }
    const uint64_t h0 = state_hash(m);
    CHECK(uam_machine_bus(m)->track_dirty, "dirty: tracking is on after a take");
    const uint64_t clean = UINT64_C(0x00100000) + 7 * UAM_PAGE_SIZE;
    CHECK(uam_bus_page_host(uam_machine_bus(m), clean, true) == NULL,
          "dirty: a clean page is withheld from writers");
    uam_machine_run(m, 30000);
    const uint64_t h1 = state_hash(m);

    /* Forgetting a snapshot that is not the baseline changes nothing. */
    uam_snapshot_forget(m, other);
    CHECK(uam_machine_bus(m)->track_dirty, "dirty: forgetting another snapshot keeps tracking on");
    uam_snapshot_free(other);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "dirty: restore the baseline");
    CHECK(state_hash(m) == h0, "dirty: restore matches");
    uam_snapshot_forget(m, s);
    CHECK(!uam_machine_bus(m)->track_dirty, "dirty: tracking is off once the baseline is forgotten");
    CHECK(uam_bus_page_host(uam_machine_bus(m), clean, true) != NULL, "dirty: writers get the page back");
    uam_machine_run(m, 30000);
    CHECK(state_hash(m) == h1, "dirty: the run is the same without tracking");

    /* Restoring the forgotten snapshot compares every page and still lands exactly. */
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "dirty: full restore after a forget");
    CHECK(state_hash(m) == h0, "dirty: full restore matches");
    CHECK(uam_machine_bus(m)->track_dirty, "dirty: a restore makes it the baseline again");

    /* A new snapshot taken while tracking was off round-trips. */
    uam_snapshot_forget(m, NULL);
    uam_machine_run(m, 10000);
    uam_snapshot *s2 = NULL;
    CHECK(uam_snapshot_take(m, &s2) == UAM_OK, "dirty: take again");
    const uint64_t h2 = state_hash(m);
    uam_machine_run(m, 30000);
    const uint64_t h3 = state_hash(m);
    for (int i = 0; i < 3; i++) {
        CHECK(uam_snapshot_restore(m, s2) == UAM_OK, "dirty: restore s2 %d", i);
        CHECK(state_hash(m) == h2, "dirty: s2 restore %d matches", i);
        uam_machine_run(m, 30000);
        CHECK(state_hash(m) == h3, "dirty: s2 re-run %d matches", i);
    }
    /* The uninitialised-read check needs the tracking: forgetting keeps it on. */
    CHECK(uam_uninit_create(m, "uninit", NULL, 0xA5A5A5A5u) != NULL, "dirty: uninit on");
    uam_snapshot_forget(m, NULL);
    CHECK(uam_machine_bus(m)->track_dirty, "dirty: tracking stays on for the uninitialised-read check");
    uam_snapshot_free(s2);
    uam_snapshot_free(s);
    tm_free(m);
}

/* ------------------------------------------------------------------------ */
/* Disks: a volatile backend's written sectors are machine state            */
/* ------------------------------------------------------------------------ */

/* An image of `bytes` bytes whose every byte is its sector number (mod 256), opened as the
 * store "disk" of world w. */
static uam_blockdev *disk_image(uam_world *w, char *path, size_t bytes, uint32_t ss,
                                unsigned flags)
{
    uint8_t *img = malloc(bytes);
    for (size_t k = 0; img && k < bytes; k++)
        img[k] = (uint8_t)(k / ss);
    int fd = mkstemp(path);
    CHECK(img && fd >= 0 && write(fd, img, bytes) == (ssize_t)bytes, "disk image");
    if (fd >= 0)
        close(fd);
    free(img);
    return uam_blockdev_open_file(w, "disk", path, ss, flags);
}

static uint8_t sector_byte(uam_blockdev *bd, uint64_t lba)
{
    uint8_t buf[2048];
    CHECK(bd->sector_size <= sizeof(buf) && uam_blockdev_read(bd, lba, buf, 1) == UAM_OK,
          "read sector %llu", (unsigned long long)lba);
    return buf[0];
}

static void put_sector(uam_blockdev *bd, uint64_t lba, uint8_t v)
{
    uint8_t buf[2048];
    memset(buf, v, bd->sector_size);
    CHECK(uam_blockdev_write(bd, lba, buf, 1) == UAM_OK, "write sector %llu", (unsigned long long)lba);
}

/* One storage controller with a volatile disk in it: a restore takes back what was
 * written to the disk since the snapshot, and only that. */
static void disk_round_trip(const char *what, uam_device *dev, uam_blockdev *bd, uam_machine *m)
{
    CHECK(dev != NULL, "place the device");
    put_sector(bd, 3, 0xA3);                 /* before the snapshot: kept */
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "%s: take", what);
    if (!s)
        return;
    put_sector(bd, 3, 0xB3);                 /* after it: undone */
    put_sector(bd, 9, 0xB9);
    EQ64(sector_byte(bd, 9), 0xB9, "written sector reads back");
    for (int i = 0; i < 3; i++) {
        CHECK(uam_snapshot_restore(m, s) == UAM_OK, "%s: restore %d", what, i);
        EQ64(sector_byte(bd, 3), 0xA3, "a sector written before the snapshot is kept");
        EQ64(sector_byte(bd, 9), 9, "a sector written after the snapshot reads the image again");
        EQ64(sector_byte(bd, 4), 4, "an untouched sector reads the image");
        if (i == 1)
            put_sector(bd, 4, 0xC4);         /* between restores 1 and 2 */
    }
    /* The snapshot through a file, into a fresh machine state. */
    put_sector(bd, 9, 0xD9);
    char path[512];
    snprintf(path, sizeof(path), "%s/uam-test-disk-%d.snap", scratch_dir(), (int)getpid());
    CHECK(uam_snapshot_save(s, path) == UAM_OK, "%s: save", what);
    uam_snapshot *f = NULL;
    CHECK(uam_snapshot_load(path, &f) == UAM_OK, "%s: load", what);
    remove(path);
    if (f) {
        CHECK(uam_snapshot_restore(m, f) == UAM_OK, "%s: restore from the file", what);
        EQ64(sector_byte(bd, 9), 9, "the file's snapshot holds the disk too");
        EQ64(sector_byte(bd, 3), 0xA3, "... with what was written before it");
        uam_snapshot_free(f);
    }
    uam_snapshot_free(s);
}

static void test_disk_state(void)
{
    static const struct { const char *name; size_t bytes; } kinds[] = {
        { "ahci", 65536 }, { "ide", 65536 }, { "nvme", 65536 }, { "fdc", 1474560 },
    };
    for (size_t k = 0; k < UAM_ARRAY_LEN(kinds); k++) {
        uam_machine *m = build_open(RAM_SIZE);
        char path[] = "/tmp/uam-test-disk-XXXXXX";
        uam_blockdev *bd = disk_image(uam_machine_world(m), path, kinds[k].bytes, 512,
                                      UAM_BLK_VOLATILE);
        CHECK(bd != NULL, "%s: open the image", kinds[k].name);
        uam_device *dev = NULL;
        if (bd && k == 0) {
            dev = uam_ahci_create(m, "ahci", 2, 0xFFFE, 1, 0);
            CHECK(uam_ahci_attach(dev, 0, bd, false) == UAM_OK, "ahci: attach");
        } else if (bd && k == 1) {
            dev = uam_ide_create(m, "ide", 0xFFFE, 3, 0);
            CHECK(uam_ide_attach(dev, 0, 1, bd, false) == UAM_OK, "ide: attach");
        } else if (bd && k == 2) {
            uam_pci_bus *pb = uam_pci_bus_create(m, "pci", uam_machine_space(m), 0x10000000000ull);
            CHECK(pb != NULL, "place the bus");
            dev = uam_nvme_create(m, "nvme", 0xFFFE, 2, 0);
            CHECK(uam_nvme_attach(dev, 1, bd) == UAM_OK, "nvme: attach");
            CHECK(uam_pci_register(pb, uam_nvme_func(dev), 3, 0) == UAM_OK, "nvme: register");
        } else if (bd) {
            uam_device *dma = uam_i8237_create(m, "dma", uam_machine_space(m));
            CHECK(dma != NULL, "place the device");
            dev = uam_fdc_create(m, "fdc");
            CHECK(uam_port_join_named(m, "fdc:dma", "dma:ch2") == UAM_OK, "fdc: join channel 2");
            CHECK(uam_fdc_insert(dev, 1, bd, false) == UAM_OK, "fdc: insert");
        }
        build_ready(m, false);
        if (dev)
            disk_round_trip(kinds[k].name, dev, bd, m);
        tm_free(m);   /* the disk with it */
        /* The image file itself never changed. */
        uam_world *w = uam_world_new();
        bd = uam_blockdev_open_file(w, "disk", path, 512, UAM_BLK_READONLY);
        CHECK(bd && sector_byte(bd, 3) == 3 && sector_byte(bd, 9) == 9, "%s: the image is untouched",
              kinds[k].name);
        uam_world_free(w);
        unlink(path);
    }

    /* A record saved before disks were: the overlay is emptied (the disk as opened). */
    char path[] = "/tmp/uam-test-disk-XXXXXX";
    uam_world *dw = uam_world_new();
    uam_blockdev *bd = disk_image(dw, path, 65536, 512, UAM_BLK_VOLATILE);
    put_sector(bd, 2, 0xE2);
    uam_state_writer *w = uam_state_writer_new(NULL);
    uam_state_begin(w, "old");
    uam_state_put_u32(w, 7);
    uam_state_end(w);
    size_t len;
    const uint8_t *data = uam_state_writer_data(w, &len);
    uam_state_reader *r = uam_state_reader_new(data, len, NULL);
    CHECK(uam_state_next(r) != NULL, "old record");
    EQ64(uam_state_get_u32(r), 7, "old field");
    uam_blockdev_load(bd, r);
    uam_state_leave(r, "old");
    CHECK(uam_state_ok(r), "a record without the disk still loads");
    EQ64(sector_byte(bd, 2), 2, "... with the disk as it was opened");
    uam_state_reader_free(r);
    uam_state_writer_free(w);
    uam_world_free(dw);
    unlink(path);
}

/* State registered with uam_machine_add_state travels with the snapshot. */
typedef struct analysis {
    uint64_t hits;
} analysis;

static void analysis_save(void *ctx, uam_state_writer *w)
{
    uam_state_put_u64(w, ((analysis *)ctx)->hits);
}

static void analysis_restore(void *ctx, uam_state_reader *r)
{
    ((analysis *)ctx)->hits = uam_state_get_u64(r);
}

static uam_hook_action analysis_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu; (void)pc;
    ((analysis *)ctx)->hits++;
    return UAM_HOOK_CONTINUE;
}

static void test_extra_state(void)
{
    analysis a = { 0 };
    uam_machine *m = build(RAM_SIZE, false);
    CHECK(uam_machine_add_state(m, "analysis", analysis_save, analysis_restore, &a) == UAM_OK,
          "add state");
    CHECK(uam_machine_add_state(m, "analysis", analysis_save, analysis_restore, &a)
              == UAM_ERR_INVALID, "duplicate name refused");
    uam_exec_add_pc_hook(uam_machine_exec(m, 0), LOOP_PC, analysis_hook, &a);
    uam_machine_run(m, 10000);
    uam_snapshot *s;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    uint64_t at_snap = a.hits;
    uam_machine_run(m, 10000);
    CHECK(a.hits > at_snap, "hits grew");
    uam_snapshot_restore(m, s);
    EQ64(a.hits, at_snap, "extra state restored");

    /* A machine without that state cannot take the snapshot. */
    uam_machine *other = build(RAM_SIZE, false);
    CHECK(uam_snapshot_restore(other, s) == UAM_ERR_INVALID, "missing extra state refused");
    tm_free(other);
    uam_snapshot_free(s);
    tm_free(m);
}

/* A PC hook takes a snapshot and later restores it, without leaving the run. */
typedef struct hook_ctx {
    uam_machine  *m;
    uam_snapshot *s;
    unsigned      hits, restores;
} hook_ctx;

static uam_hook_action snap_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu; (void)pc;
    hook_ctx *h = ctx;
    h->hits++;
    if (h->hits == 100)
        uam_snapshot_take(h->m, &h->s);
    else if (h->hits == 200 || h->hits == 300 || h->hits == 400) {
        uam_snapshot_restore(h->m, h->s);
        h->restores++;
    } else if (h->hits == 450)
        return UAM_HOOK_STOP;
    return UAM_HOOK_CONTINUE;
}

static uam_hook_action stop_at_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu; (void)pc;
    unsigned *left = ctx;
    return --*left == 0 ? UAM_HOOK_STOP : UAM_HOOK_CONTINUE;
}

static void test_hook_restore(bool jit)
{
    uam_machine *m = build(RAM_SIZE, jit);
    hook_ctx h = { .m = m };
    uam_exec_add_pc_hook(uam_machine_exec(m, 0), LOOP_PC, snap_hook, &h);
    uam_stop_reason why = uam_machine_run(m, 10000000);
    EQ64(why, UAM_STOP_HOOK, "run ends at the stopping hit");
    EQ64(h.restores, 3, "three restores from the hook");
    /* Arrival k at the loop sees t0 = k - 1; restored to arrival 100, then 50 more. */
    EQ64(gpr(m, 8), 149, "guest resumed exactly at the snapshot each time");

    /* The same as a straight run to arrival 150. */
    uam_machine *ref = build(RAM_SIZE, jit);
    unsigned limit = 150;
    uam_exec_add_pc_hook(uam_machine_exec(ref, 0), LOOP_PC, stop_at_hook, &limit);
    EQ64(uam_machine_run(ref, 10000000), UAM_STOP_HOOK, "reference run stops");
    EQ64(gpr(ref, 8), 149, "reference run");
    EQ64(uam_machine_cpu(ref, 0)->icount, uam_machine_cpu(m, 0)->icount,
         "same instruction count as the reference");
    EQ64(state_hash(ref), state_hash(m), "same state as the reference");
    uam_snapshot_free(h.s);
    tm_free(ref);
    tm_free(m);
}

/* A run stopped by a pc hook and continued, or resumed from a snapshot taken at the stop,
 * ends with the uncut run's snapshot digest: the hooks' note that they ran at the stop's
 * (pc, icount) is state only while the hart stands there. The note still steps the resumed
 * hart past the hook instead of firing it again. */
typedef struct count_hook {
    unsigned hits, stop_at;   /* stop on hit stop_at (0: never) */
} count_hook;

static uam_hook_action count_stop_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu; (void)pc;
    count_hook *h = ctx;
    return ++h->hits == h->stop_at ? UAM_HOOK_STOP : UAM_HOOK_CONTINUE;
}

static uint64_t snap_digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK || !s)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static void test_hook_stop_digest(bool jit, bool smp)
{
    char mode[64];
    snprintf(mode, sizeof(mode), "hook stop digest %s %s", smp ? "smp" : "one", jit ? "jit" : "interp");
    const uint64_t total = 40000, pc = smp ? UINT64_C(0x80000034) : LOOP_PC;
    const unsigned c = smp ? 1 : 0, at = 120;
    #define BUILD() (smp ? build_smp(jit) : build(RAM_SIZE, jit))

    /* the uncut run, without the hook; and with one that never stops, to count arrivals */
    uam_machine *ref = BUILD();
    CHECK(uam_machine_run(ref, total) == UAM_STOP_INSN_LIMIT, "%s: uncut run", mode);
    const uint64_t want = snap_digest(ref), want_hash = smp_hash(ref);
    tm_free(ref);
    ref = BUILD();
    count_hook rh = { 0 };
    uam_exec_add_pc_hook(uam_machine_exec(ref, c), pc, count_stop_hook, &rh);
    uam_machine_run(ref, total);
    CHECK(rh.hits > at, "%s: the hook fires (%u)", mode, rh.hits);
    EQ64(snap_digest(ref), want, "a hook that never stops: the uncut run's digest");
    tm_free(ref);

    /* stopped at hit `at`, a snapshot taken there, continued */
    uam_machine *m = BUILD();
    count_hook h = { .stop_at = at };
    uam_exec_add_pc_hook(uam_machine_exec(m, c), pc, count_stop_hook, &h);
    CHECK(uam_machine_run(m, total) == UAM_STOP_HOOK, "%s: stops at the hook", mode);
    CHECK(uam_machine_cpu(m, c)->pc == pc, "%s: at the hooked pc", mode);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "%s: take at the stop", mode);
    uam_machine_run(m, total - smp_insns(m));
    EQ64(h.hits, rh.hits, "hits: the stopping arrival does not fire again");
    EQ64(smp_hash(m), want_hash, "continued: the uncut run's state");
    EQ64(snap_digest(m), want, "continued: the uncut run's digest");
    tm_free(m);

    /* resumed from that snapshot on another machine with the hook */
    if (s) {
        uam_machine *r = BUILD();
        count_hook h2 = { 0 };
        uam_exec_add_pc_hook(uam_machine_exec(r, c), pc, count_stop_hook, &h2);
        CHECK(uam_snapshot_restore(r, s) == UAM_OK, "%s: restore", mode);
        uam_machine_run(r, total - smp_insns(r));
        EQ64(h2.hits + at, rh.hits, "resumed: the stopping arrival does not fire again");
        EQ64(smp_hash(r), want_hash, "resumed: the uncut run's state");
        EQ64(snap_digest(r), want, "resumed: the uncut run's digest");
        tm_free(r);
        uam_snapshot_free(s);
    }
    #undef BUILD
}

/* ---- instruments ------------------------------------------------------------------ */

/* An instrument with a value of its own, kept as the record "probe:NAME" when asked. */
typedef struct probe {
    uam_instrument base;
    uint64_t       value;
} probe;

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_u64(w, ((probe *)(void *)b)->value);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    ((probe *)(void *)b)->value = uam_state_get_u64(r);
}

static const uam_instrument_ops watcher_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "test-watcher" },
};
static const uam_instrument_ops patch_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "test-patch", .flags = UAM_BRICK_ALTERING,
               .save = probe_save, .restore = probe_restore },
};

static probe *place_probe(uam_machine *m, const char *name, const uam_instrument_ops *ops)
{
    probe *p = uam_instrument_new(m, name, sizeof(probe), ops,
                                  uam_space_brick(uam_machine_space(m)));
    CHECK(p, "instruments: %s placed", name);
    return p;
}

static bool restore_names(uam_machine *m, uam_snapshot *s, const char *want, const char *what)
{
    bool refused = uam_snapshot_restore(m, s) == UAM_ERR_INVALID;
    CHECK(refused && strstr(uam_snapshot_error(), want), "instruments: %s: refused, naming "
          "\"%s\" (%s)", what, want, uam_snapshot_error());
    return refused;
}

/* A snapshot taken with an altering instrument lists it after the sealed bricks and is
 * refused by the machine without it and by the machine with one more, each named, in
 * memory and from a file; its record comes back with it. An observing instrument changes
 * nothing of what a snapshot holds: the files are the same bytes. */
static void test_instruments(void)
{
    uam_machine *m = build(RAM_SIZE, false);
    uam_machine_run(m, 3000);
    char a[512], b[512];
    snprintf(a, sizeof(a), "%s/uam-test-in-a-%d.snap", scratch_dir(), (int)getpid());
    snprintf(b, sizeof(b), "%s/uam-test-in-b-%d.snap", scratch_dir(), (int)getpid());

    /* Observing: the same bytes with and without (one placed, one removed again). */
    CHECK(uam_machine_save_snapshot(m, a) == UAM_OK, "instruments: saved without");
    probe *w1 = place_probe(m, "watch1", &watcher_ops);
    probe *w2 = place_probe(m, "watch2", &watcher_ops);
    uam_instrument_remove(&w2->base);
    CHECK(uam_machine_save_snapshot(m, b) == UAM_OK, "instruments: saved with a watcher");
    size_t la, lb;
    uint8_t *da = read_all(a, &la), *db = read_all(b, &lb);
    CHECK(da && db && la == lb && !memcmp(da, db, la),
          "instruments: an observing instrument leaves the file byte for byte (%zu, %zu)", la, lb);
    free(da);
    free(db);

    /* Altering: listed second, its record saved. */
    probe *p = place_probe(m, "patch", &patch_ops);
    CHECK(uam_instrument_save_as(&p->base, "probe:patch") == UAM_OK, "instruments: a record");
    CHECK(uam_instrument_save_as(&p->base, "probe:again") == UAM_ERR_INVALID,
          "instruments: one record per instrument");
    p->value = 41;
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "instruments: taken with patch");
    uam_snapshot_info in = { 0 };
    uam_snapshot_brick sb = { 0 };
    if (s)
        uam_snapshot_get_info(s, &in);
    CHECK(in.nbricks == 5 && in.ninstruments == 1 && uam_snapshot_brick_at(s, 4, &sb)
          && sb.kind == UAM_KIND_INSTRUMENT && !strcmp(sb.type, "test-patch")
          && !strcmp(sb.name, "patch"), "instruments: the sealed four, then patch (%u, %u)",
          (unsigned)in.nbricks, (unsigned)in.ninstruments);
    CHECK(uam_snapshot_save(s, a) == UAM_OK, "instruments: saved with patch");
    p->value = 7;
    CHECK(uam_snapshot_restore(m, s) == UAM_OK && p->value == 41,
          "instruments: restored, the record with it (%llu)", (unsigned long long)p->value);

    /* Without it: refused, naming it, even with the restore's check cached before. */
    uam_instrument_remove(&p->base);
    restore_names(m, s, "\"patch\", which the machine does not have", "without patch");
    uam_snapshot *f = NULL;
    CHECK(uam_snapshot_load(a, &f) == UAM_OK, "instruments: loaded");
    if (f) {
        uam_snapshot_get_info(f, &in);
        CHECK(in.ninstruments == 1, "instruments: the file lists it");
        restore_names(m, f, "test-patch \"patch\", which the machine does not have",
                      "the file without patch");
    }

    /* With it again, and one more: refused, naming the extra one. */
    p = place_probe(m, "patch", &patch_ops);
    CHECK(uam_instrument_save_as(&p->base, "probe:patch") == UAM_OK, "instruments: the record");
    CHECK(uam_snapshot_restore(m, s) == UAM_OK && p->value == 41,
          "instruments: restored with patch placed again");
    CHECK(!f || uam_snapshot_restore(m, f) == UAM_OK, "instruments: so is the file");
    probe *x = place_probe(m, "extra", &patch_ops);
    restore_names(m, s, "has the altering instrument test-patch \"extra\", which the snapshot "
                  "was taken without", "with one more");
    uam_instrument_remove(&x->base);
    /* Placed in another order: refused. */
    uam_instrument_remove(&p->base);
    x = place_probe(m, "extra", &patch_ops);
    p = place_probe(m, "patch", &patch_ops);
    uam_instrument_save_as(&p->base, "probe:patch");
    uam_snapshot *two = NULL;
    CHECK(uam_snapshot_take(m, &two) == UAM_OK, "instruments: taken with two");
    uam_instrument_remove(&x->base);
    uam_instrument_remove(&p->base);
    p = place_probe(m, "patch", &patch_ops);
    uam_instrument_save_as(&p->base, "probe:patch");
    x = place_probe(m, "extra", &patch_ops);
    restore_names(m, two, "altering instrument 0 is test-patch \"extra\" in the snapshot",
                  "in another order");
    uam_snapshot_forget(m, NULL);
    uam_snapshot_free(two);
    uam_snapshot_free(f);
    uam_snapshot_free(s);
    (void)w1;
    remove(a);
    remove(b);
    tm_free(m);
}

/* A region's place and enable bit a run changes (uam_space_region_move, _enable): a
 * snapshot holds the place of each away from where sealing left it, and a restore puts every
 * region back to the snapshot's place or its sealed one, before any record is read (so a
 * device that does not place its regions again is right). The places are in the state
 * digest (in one order, whatever order the regions were moved in), and a machine whose
 * regions are where sealing left them saves none. */
static bool at(uam_machine *m, const char *name, uint64_t base, bool on)
{
    const uam_region *r = uam_space_region(uam_machine_space(m), name);
    if (!r)
        return false;
    const uam_region_info i = uam_region_info_of(r);
    return i.base == base && i.disabled == !on;
}

static uam_machine *build_places(void)
{
    uam_machine *m = build_open(RAM_SIZE);
    uam_device *tick = uam_brick_device(uam_machine_find(m, "tick"));
    uam_space *sp = uam_machine_space(m);
    CHECK(uam_space_map_device(sp, tick, 0x1E000000u, 0x100,
                               &(uam_map_attrs){ .disabled = true, .name = "win" }) == UAM_OK,
          "places: map the device's window, off");
    CHECK(uam_space_map_ram_ex(sp, "wram", 0x1D000000u, 0x1000,
                               &(uam_map_attrs){ .disabled = true }, NULL) == UAM_OK,
          "places: map the RAM window, off");
    return build_ready(m, false);
}

static void test_places(void)
{
    uam_machine *m = build_places();
    uam_space *sp = uam_machine_space(m);
    uam_region *win = uam_space_region(sp, "win"), *wram = uam_space_region(sp, "wram");
    CHECK(win && wram, "places: the windows");
    if (!win || !wram)
        return;
    uam_snapshot *s0, *s1, *s2;
    char p0[512], p1[512], p2[512];
    snprintf(p0, sizeof(p0), "%s/uam-places0-%d.snap", scratch_dir(), (int)getpid());
    snprintf(p1, sizeof(p1), "%s/uam-places1-%d.snap", scratch_dir(), (int)getpid());
    snprintf(p2, sizeof(p2), "%s/uam-places2-%d.snap", scratch_dir(), (int)getpid());
    CHECK(uam_snapshot_take(m, &s0) == UAM_OK, "places: take s0 (as sealed)");
    CHECK(uam_space_region_move(sp, win, 0x1E100000u) == UAM_OK
          && uam_space_region_enable(sp, win, true) == UAM_OK
          && uam_space_region_move(sp, wram, 0x1D200000u) == UAM_OK
          && uam_space_region_enable(sp, wram, true) == UAM_OK, "places: both moved and on");
    put32(m, 0x1D200000u, 0x5a5a1234u);
    CHECK(uam_snapshot_take(m, &s1) == UAM_OK, "places: take s1 (moved)");
    CHECK(uam_snapshot_digest(s1) != uam_snapshot_digest(s0), "places: the RAM window's word");
    CHECK(uam_snapshot_restore(m, s0) == UAM_OK, "places: restore s0");
    CHECK(at(m, "win", 0x1E000000u, false) && at(m, "wram", 0x1D000000u, false),
          "places: s0 puts both back where sealing left them");
    CHECK(uam_snapshot_restore(m, s1) == UAM_OK, "places: restore s1");
    CHECK(at(m, "win", 0x1E100000u, true) && at(m, "wram", 0x1D200000u, true),
          "places: s1 puts both where it was taken");
    uint64_t v = 0;
    CHECK(uam_space_read(sp, 0x1D200000u, 4, UAM_ACC_BE, &v) == UAM_OK && v == 0x5a5a1234u,
          "places: the RAM window holds its word where s1 has it");
    /* Moved away and back: nothing away, no record; and only the word differs from s0. */
    put32(m, 0x1D200000u, 0);
    CHECK(uam_space_region_enable(sp, win, false) == UAM_OK
          && uam_space_region_move(sp, win, 0x1E000000u) == UAM_OK
          && uam_space_region_enable(sp, wram, false) == UAM_OK
          && uam_space_region_move(sp, wram, 0x1D000000u) == UAM_OK, "places: both back");
    CHECK(uam_snapshot_take(m, &s2) == UAM_OK, "places: take s2 (back as sealed)");
    CHECK(uam_snapshot_digest(s2) == uam_snapshot_digest(s0), "places: s2's digest is s0's");
    CHECK(uam_snapshot_save(s0, p0) == UAM_OK && uam_snapshot_save(s1, p1) == UAM_OK
          && uam_snapshot_save(s2, p2) == UAM_OK, "places: save the three");
    FILE *f0 = fopen(p0, "rb"), *f2 = fopen(p2, "rb");
    bool same = f0 && f2;
    for (int a = 0, b = 0; same && (a != EOF || b != EOF);)
        same = (a = fgetc(f0)) == (b = fgetc(f2));
    CHECK(same, "places: s2's file is s0's, byte for byte (no record when nothing is away)");
    if (f0)
        fclose(f0);
    if (f2)
        fclose(f2);
    /* The places are in the digest: a state that differs from s2 only in where a region
     * sits, or only in whether it is enabled, digests otherwise. */
    CHECK(uam_space_region_move(sp, win, 0x1E200000u) == UAM_OK, "places: win moved, off");
    uam_snapshot *s3, *s4, *s5, *s6;
    CHECK(uam_snapshot_take(m, &s3) == UAM_OK, "places: take s3");
    CHECK(uam_snapshot_digest(s3) != uam_snapshot_digest(s2),
          "places: a device window moved (and nothing else) digests otherwise");
    CHECK(uam_space_region_move(sp, win, 0x1E000000u) == UAM_OK
          && uam_space_region_enable(sp, win, true) == UAM_OK, "places: win back, on");
    CHECK(uam_snapshot_take(m, &s4) == UAM_OK, "places: take s4");
    CHECK(uam_snapshot_digest(s4) != uam_snapshot_digest(s2)
          && uam_snapshot_digest(s4) != uam_snapshot_digest(s3),
          "places: a region enabled where sealing left it (and nothing else) digests otherwise");
    /* Canonical: the same places reached in another order of moves digest alike. */
    CHECK(uam_space_region_enable(sp, win, false) == UAM_OK
          && uam_space_region_move(sp, wram, 0x1D300000u) == UAM_OK
          && uam_space_region_move(sp, win, 0x1E300000u) == UAM_OK, "places: wram, then win");
    CHECK(uam_snapshot_take(m, &s5) == UAM_OK, "places: take s5");
    CHECK(uam_space_region_move(sp, wram, 0x1D000000u) == UAM_OK
          && uam_space_region_move(sp, win, 0x1E000000u) == UAM_OK
          && uam_space_region_move(sp, win, 0x1E300000u) == UAM_OK
          && uam_space_region_move(sp, wram, 0x1D300000u) == UAM_OK, "places: win, then wram");
    CHECK(uam_snapshot_take(m, &s6) == UAM_OK, "places: take s6");
    CHECK(uam_snapshot_digest(s5) == uam_snapshot_digest(s6),
          "places: the digest does not depend on the order regions were moved in");
    CHECK(uam_snapshot_restore(m, s3) == UAM_OK, "places: restore s3");
    uam_snapshot *s7;
    CHECK(uam_snapshot_take(m, &s7) == UAM_OK
          && uam_snapshot_digest(s7) == uam_snapshot_digest(s3), "places: s3 restored digests as s3");
    uam_snapshot_free(s7);
    tm_free(m);

    /* A fresh machine (its regions as sealed) takes the place from the file, and a restore
     * of s0 after it puts them back. */
    m = build_places();
    CHECK(uam_machine_load_snapshot(m, p1) == UAM_OK, "places: load s1 into a fresh machine");
    CHECK(at(m, "win", 0x1E100000u, true) && at(m, "wram", 0x1D200000u, true),
          "places: the file's places");
    CHECK(uam_space_read(uam_machine_space(m), 0x1D200000u, 4, UAM_ACC_BE, &v) == UAM_OK
          && v == 0x5a5a1234u, "places: the RAM window's word from the file");
    CHECK(uam_machine_load_snapshot(m, p0) == UAM_OK, "places: load s0 after it");
    CHECK(at(m, "win", 0x1E000000u, false) && at(m, "wram", 0x1D000000u, false),
          "places: back where sealing left them");
    tm_free(m);
    remove(p0);
    remove(p1);
    remove(p2);
    uam_snapshot_free(s0);
    uam_snapshot_free(s1);
    uam_snapshot_free(s2);
    uam_snapshot_free(s3);
    uam_snapshot_free(s4);
    uam_snapshot_free(s5);
    uam_snapshot_free(s6);
}

int main(void)
{
    test_stream();
    test_long_name();
    test_timer_ties();
    test_restore_loop(false);
    test_restore_loop(true);
    test_smp(false);
    test_smp(true);
    test_smp_in_hook(false);
    test_smp_in_hook(true);
    test_full_and_file();
    test_refusals();
    test_device_cache();
    test_brick_list();
    test_file_format();
    test_dirty_stop();
    test_disk_state();
    test_extra_state();
    test_hook_restore(false);
    test_hook_restore(true);
    for (int smp = 0; smp < 2; smp++) {
        test_hook_stop_digest(false, smp);
        test_hook_stop_digest(true, smp);
    }
    test_instruments();
    test_places();
    printf("test_snapshot: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}

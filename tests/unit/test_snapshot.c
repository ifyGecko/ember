/*
 * test_snapshot.c - Unit tests for state streams (uam/state.h) and machine
 * snapshots (uam/snapshot.h): exact re-execution after restore (interpreter
 * and JIT), incremental and full restores, files, refusals, extra state,
 * timer tie order, and restoring from a PC hook.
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
    uam_machine *m = tm_new(&uam_isa_mips32be);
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
        uam_exec_enable_jit(uam_machine_exec(m, 0));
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
    uam_exec_run(uam_machine_exec(m, 0), 20000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "%s: take", mode);
    if (!s) {
        tm_free(m);
        return;
    }
    const uint64_t h0 = state_hash(m);
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    const uint64_t h1 = state_hash(m);
    CHECK(h1 != h0, "%s: the run changed the state", mode);
    CHECK(gpr(m, 26) > 0, "%s: timer interrupts were taken", mode);

    uint64_t translated = 0;
    for (int i = 0; i < 5; i++) {
        CHECK(uam_snapshot_restore(m, s) == UAM_OK, "%s: restore %d", mode, i);
        CHECK(state_hash(m) == h0, "%s: state after restore %d matches the snapshot", mode, i);
        CHECK(uam_sched_check(uam_machine_sched(m)), "%s: timer list well formed", mode);
        uam_exec_run(uam_machine_exec(m, 0), 30000);
        CHECK(state_hash(m) == h1, "%s: re-run %d is bit-identical", mode, i);
        if (i == 1)
            translated = uam_machine_exec(m, 0)->stats.blocks_translated;
    }
    EQ64(uam_machine_exec(m, 0)->stats.blocks_translated, translated, "translated code survives restores");

    /* A stop requested after the snapshot does not survive the restore. */
    uam_exec_stop(uam_machine_exec(m, 0), 3);
    CHECK(uam_exec_run(uam_machine_exec(m, 0), 1000) == UAM_STOP_REQUEST, "%s: stop request pending", mode);
    uam_snapshot_restore(m, s);
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    CHECK(state_hash(m) == h1, "%s: runs again after a restore that follows a stop", mode);
    if (jit)
        CHECK(uam_machine_exec(m, 0)->stats.blocks_native > 0, "jit: blocks ran natively");

    uam_snapshot_info info;
    uam_snapshot_get_info(s, &info);
    EQ64(info.mem_bytes, RAM_SIZE, "info: memory covered");
    CHECK(info.mem_pages > 0 && info.mem_pages <= 257, "info: only non-zero pages stored (%llu)",
          (unsigned long long)info.mem_pages);
    CHECK(!strcmp(info.board, "snap-test") && !strcmp(info.isa, "mips32be"), "info: names");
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
    uam_machine *m = tm_new(&uam_isa_mips32be);
    CHECK(m, "smp: machine init");
    uam_machine_set_board_name(m, "snap-smp");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) == UAM_OK, "smp: map ram");
    CHECK(uam_machine_add_harts(m, &uam_isa_mips32be, 1) == UAM_OK, "smp: second processor");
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
        uam_exec_enable_jit(uam_machine_exec(m, 0));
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
    uam_exec_run(uam_machine_exec(ref, 0), 50000);   /* one uninterrupted run */
    const uint64_t want = smp_hash(ref);
    CHECK(gpr(ref, 13) != 0 && uam_cpu_reg_read(uam_machine_cpu(ref, 1), 13 * 4, 32) != 0,
          "%s: both processors counted", mode);
    tm_free(ref);

    uam_exec_run(uam_machine_exec(m, 0), 20000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "%s: take", mode);
    if (!s) {
        tm_free(m);
        return;
    }
    const uint64_t h0 = smp_hash(m);
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    CHECK(smp_hash(m) == want, "%s: a run split in two matches the uninterrupted one", mode);
    for (int i = 0; i < 4; i++) {
        CHECK(uam_snapshot_restore(m, s) == UAM_OK, "%s: restore %d", mode, i);
        CHECK(smp_hash(m) == h0, "%s: state after restore %d matches the snapshot", mode, i);
        uam_exec_run(uam_machine_exec(m, 0), 30000);
        CHECK(smp_hash(m) == want, "%s: re-run %d is bit-identical", mode, i);
    }

    /* A snapshot only fits a machine with as many processors. */
    uam_machine *one = tm_new(&uam_isa_mips32be);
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
    uam_exec_run(uam_machine_exec(m, 0), 50000);
    const uint64_t want = smp_hash(m);
    tm_free(m);

    for (unsigned c = 0; c < 2; c++) {
        /* take on processor c's 300th store, mid-slice; finish the run; restore it
         * between runs and run to the same total */
        m = build_smp(jit);
        smp_hook h = { .m = m, .at = 300 };
        uam_exec_add_pc_hook(uam_machine_exec(m, c), 0x80000034u, smp_hook_fn, &h);
        uam_exec_run(uam_machine_exec(m, 0), 50000);
        CHECK(h.done && h.snap, "%s: cpu %u: snapshot taken", mode, c);
        CHECK(smp_hash(m) == want, "%s: cpu %u: taking does not disturb the run", mode, c);
        if (!h.snap) {
            tm_free(m);
            continue;
        }
        uam_exec_remove_pc_hook(uam_machine_exec(m, c), 0x80000034u, smp_hook_fn, &h);
        CHECK(uam_snapshot_restore(m, h.snap) == UAM_OK, "%s: cpu %u: restore", mode, c);
        uam_exec_run(uam_machine_exec(m, 0), 50000 - smp_insns(m));
        CHECK(smp_hash(m) == want, "%s: cpu %u: resumed from a mid-slice snapshot", mode, c);

        /* restore that snapshot from a hook, later in another run */
        smp_hook r = { .m = m, .at = 500, .snap = h.snap, .restore = true };
        uam_snapshot *start = NULL;
        CHECK(uam_snapshot_take(m, &start) == UAM_OK, "%s: take", mode);
        uam_snapshot_restore(m, h.snap);
        uam_exec_run(uam_machine_exec(m, 0), 3000);
        uam_exec_add_pc_hook(uam_machine_exec(m, 1 - c), 0x80000034u, smp_hook_fn, &r);
        uam_exec_run(uam_machine_exec(m, 0), 20000);
        CHECK(r.done, "%s: cpu %u: restored from a hook", mode, c);
        uam_exec_remove_pc_hook(uam_machine_exec(m, 1 - c), 0x80000034u, smp_hook_fn, &r);
        uam_exec_run(uam_machine_exec(m, 0), 50000 - smp_insns(m));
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
    uam_exec_run(uam_machine_exec(m, 0), 20000);
    uam_snapshot *s, *s2;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take s");
    const uint64_t h0 = state_hash(m);
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    const uint64_t h1 = state_hash(m);
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    CHECK(uam_snapshot_take(m, &s2) == UAM_OK, "take s2 (new baseline)");
    const uint64_t h2 = state_hash(m);
    uam_exec_run(uam_machine_exec(m, 0), 10000);

    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore an older snapshot");
    CHECK(state_hash(m) == h0, "full restore matches");
    uam_exec_run(uam_machine_exec(m, 0), 30000);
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
    uam_exec_run(uam_machine_exec(m, 0), 30000);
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
    uam_exec_run(uam_machine_exec(m, 0), 1000);
    CHECK(uam_snapshot_take(m, &s) == UAM_ERR_INVALID && !s, "unsaved armed timer refused");
    tm_free(m);

    /* Restore into an incompatible machine changes nothing. */
    m = build(RAM_SIZE, false);
    uam_exec_run(uam_machine_exec(m, 0), 5000);
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    tm_free(m);
    uam_machine *other = build(RAM_SIZE * 2, false);
    uam_exec_run(uam_machine_exec(other, 0), 100);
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
 * (and refuse it: the snapshot holds a record for the device gone). */
static void test_device_cache(void)
{
    uam_machine *m = build_open(RAM_SIZE);
    tickdev *late = add_tick(m, &tick_ops, "late", TICK_PHYS + 0x1000);
    build_ready(m, false);
    uam_exec_run(uam_machine_exec(m, 0), 5000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "cache: take");
    uam_exec_run(uam_machine_exec(m, 0), 5000);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "cache: restore builds the table");
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "cache: restore reuses it");
    CHECK(m->snap_devs != NULL, "cache: the table is kept");
    uam_bus_unmap_mmio(uam_machine_bus(m), uam_bus_region(uam_machine_bus(m), "late"));
    CHECK(uam_machine_remove_device(m, &late->dev) == UAM_OK, "cache: a device taken out");
    CHECK(m->snap_devs == NULL, "cache: taking a device out drops the table");
    fprintf(stderr, "(expected snapshot errors follow)\n");
    CHECK(uam_snapshot_restore(m, s) == UAM_ERR_INVALID,
          "cache: a device taken out after the table was built is seen");
    uam_snapshot_free(s);
    tm_free(m);
}

/* Dirty tracking stops when the machine forgets its baseline: writers get their
 * direct path back, and a later snapshot still round-trips exactly. */
static void test_dirty_stop(void)
{
    uam_machine *m = build(RAM_SIZE, true);
    uam_exec_run(uam_machine_exec(m, 0), 20000);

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
    uam_exec_run(uam_machine_exec(m, 0), 30000);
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
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    CHECK(state_hash(m) == h1, "dirty: the run is the same without tracking");

    /* Restoring the forgotten snapshot compares every page and still lands exactly. */
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "dirty: full restore after a forget");
    CHECK(state_hash(m) == h0, "dirty: full restore matches");
    CHECK(uam_machine_bus(m)->track_dirty, "dirty: a restore makes it the baseline again");

    /* A new snapshot taken while tracking was off round-trips. */
    uam_snapshot_forget(m, NULL);
    uam_exec_run(uam_machine_exec(m, 0), 10000);
    uam_snapshot *s2 = NULL;
    CHECK(uam_snapshot_take(m, &s2) == UAM_OK, "dirty: take again");
    const uint64_t h2 = state_hash(m);
    uam_exec_run(uam_machine_exec(m, 0), 30000);
    const uint64_t h3 = state_hash(m);
    for (int i = 0; i < 3; i++) {
        CHECK(uam_snapshot_restore(m, s2) == UAM_OK, "dirty: restore s2 %d", i);
        CHECK(state_hash(m) == h2, "dirty: s2 restore %d matches", i);
        uam_exec_run(uam_machine_exec(m, 0), 30000);
        CHECK(state_hash(m) == h3, "dirty: s2 re-run %d matches", i);
    }
    /* The uninitialised-read check needs the tracking: forgetting keeps it on. */
    CHECK(uam_machine_uninit_enable(m, 0xA5A5A5A5u) == UAM_OK, "dirty: uninit on");
    uam_snapshot_forget(m, NULL);
    CHECK(uam_machine_bus(m)->track_dirty, "dirty: tracking stays on for the uninitialised-read check");
    uam_snapshot_free(s2);
    uam_snapshot_free(s);
    tm_free(m);
}

/* ------------------------------------------------------------------------ */
/* Disks: a volatile backend's written sectors are machine state            */
/* ------------------------------------------------------------------------ */

/* An image of `bytes` bytes whose every byte is its sector number (mod 256). */
static uam_blockdev *disk_image(char *path, size_t bytes, uint32_t ss, unsigned flags)
{
    uint8_t *img = malloc(bytes);
    for (size_t k = 0; img && k < bytes; k++)
        img[k] = (uint8_t)(k / ss);
    int fd = mkstemp(path);
    CHECK(img && fd >= 0 && write(fd, img, bytes) == (ssize_t)bytes, "disk image");
    if (fd >= 0)
        close(fd);
    free(img);
    return uam_blockdev_open_file(path, ss, flags);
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
        uam_blockdev *bd = disk_image(path, kinds[k].bytes, 512, UAM_BLK_VOLATILE);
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
            dev = uam_fdc_create(m, "fdc", dma, 2);
            CHECK(uam_fdc_insert(dev, 1, bd, false) == UAM_OK, "fdc: insert");
        }
        build_ready(m, false);
        if (dev)
            disk_round_trip(kinds[k].name, dev, bd, m);
        tm_free(m);
        uam_blockdev_close(bd);
        /* The image file itself never changed. */
        bd = uam_blockdev_open_file(path, 512, UAM_BLK_READONLY);
        CHECK(bd && sector_byte(bd, 3) == 3 && sector_byte(bd, 9) == 9, "%s: the image is untouched",
              kinds[k].name);
        uam_blockdev_close(bd);
        unlink(path);
    }

    /* A record saved before disks were: the overlay is emptied (the disk as opened). */
    char path[] = "/tmp/uam-test-disk-XXXXXX";
    uam_blockdev *bd = disk_image(path, 65536, 512, UAM_BLK_VOLATILE);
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
    uam_blockdev_close(bd);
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
    uam_exec_run(uam_machine_exec(m, 0), 10000);
    uam_snapshot *s;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    uint64_t at_snap = a.hits;
    uam_exec_run(uam_machine_exec(m, 0), 10000);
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
    uam_stop_reason why = uam_exec_run(uam_machine_exec(m, 0), 10000000);
    EQ64(why, UAM_STOP_HOOK, "run ends at the stopping hit");
    EQ64(h.restores, 3, "three restores from the hook");
    /* Arrival k at the loop sees t0 = k - 1; restored to arrival 100, then 50 more. */
    EQ64(gpr(m, 8), 149, "guest resumed exactly at the snapshot each time");

    /* The same as a straight run to arrival 150. */
    uam_machine *ref = build(RAM_SIZE, jit);
    unsigned limit = 150;
    uam_exec_add_pc_hook(uam_machine_exec(ref, 0), LOOP_PC, stop_at_hook, &limit);
    EQ64(uam_exec_run(uam_machine_exec(ref, 0), 10000000), UAM_STOP_HOOK, "reference run stops");
    EQ64(gpr(ref, 8), 149, "reference run");
    EQ64(uam_machine_cpu(ref, 0)->icount, uam_machine_cpu(m, 0)->icount,
         "same instruction count as the reference");
    EQ64(state_hash(ref), state_hash(m), "same state as the reference");
    uam_snapshot_free(h.s);
    tm_free(ref);
    tm_free(m);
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
    test_dirty_stop();
    test_disk_state();
    test_extra_state();
    test_hook_restore(false);
    test_hook_restore(true);
    printf("test_snapshot: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}

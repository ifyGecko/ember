/*
 * test_dma_map.c - A device's addresses translated through a port (uam/dma_map.h, REDESIGN
 * 26.4): uam_dma_move and uam_dma_translate against a model, and the test boards' table
 * (tests/boards/iomap.c).
 *
 *   - the need open: the space's DMA calls, byte for byte and status for status
 *   - ranges over pages of every size, joined, scattered and missing ones: what is moved, what
 *     a miss says and that it moved nothing, also with an answer a byte and more of them than
 *     fit at first
 *   - all is asked before anything moves: a transfer over the answerer's own table
 *   - answers that break the contract: the line, the status, the run's stop, nothing moved
 *   - a unit that must be whole and in place
 *   - what a write leaves: the hart's reservation at the translated address, and the DMA
 *     observers' record
 *   - iomap: its registers, room, reset and snapshots, and two devices joined to it
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/dma_map.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"

#include "../boards/iomap.h"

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

/* ---- the log --------------------------------------------------------------------------- */

static char  log_text[4096];
static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

static void log_release(void)
{
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    log_text[fread(log_text, 1, sizeof(log_text) - 1, log_file)] = 0;
    fclose(log_file);
}

/* ---- a machine with two devices that move data and an answerer ----------------------------- */

#define RAM 0x40000u

typedef struct mover {
    uam_device           dev;
    uam_port_dma_map_ref map;
} mover;

static const uam_device_ops mover_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-mover", .flags = UAM_BRICK_STATELESS },
};

/* The answerer under test: pages of `size` bytes from 0, page i at frame[i] * size, frame 0 a
 * miss with code 100 + i. */
#define MAX_PAGES 512u
static struct {
    uint64_t size;
    uint32_t n;
    uint16_t frame[MAX_PAGES];
    unsigned asks;
    uint32_t bad_at, bad_len;      /* the ask of this number (from 1) is answered bad_len bytes */
    bool     bad_add;              /* and the ask's length beside */
    uint32_t stream;               /* the last ask's */
    bool     zeroed;               /* every answer was handed over as zeros */
} t;

static bool t_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    (void)ctx;
    t.asks++;
    t.stream = ask->stream;
    t.zeroed &= !out->paddr && !out->len && !out->fault;
    const uint64_t i = ask->addr / t.size, off = ask->addr % t.size;
    if (i >= t.n || !t.frame[i]) {
        out->fault = 100 + (uint32_t)i;
        out->paddr = 0x100;        /* what a miss leaves here counts for nothing */
        out->len = ask->len;
        return false;
    }
    out->paddr = t.frame[i] * t.size + off;
    out->len = (uint32_t)(t.size - off < ask->len ? t.size - off : ask->len);
    if (t.asks == t.bad_at)
        out->len = t.bad_len + (t.bad_add ? ask->len : 0);
    return true;
}
static const uam_port_dma_map_ops t_ops = { t_map };

typedef struct rig {
    uam_machine *m;
    uam_space   *s;
    mover       *a, *b;
    uam_device  *iomap;
} rig;

typedef enum { OPEN, TABLE, IOMAP } joined_to;

static rig rig_new(joined_to to)
{
    rig r = { .m = tm_new(&uam_isa_rv32) };
    if (!r.m)
        exit(1);
    r.s = uam_machine_space(r.m);
    r.a = uam_device_new(r.m, "disk0", sizeof(*r.a), &mover_ops);
    r.b = uam_device_new(r.m, "disk1", sizeof(*r.b), &mover_ops);
    uam_port_need_dma_map(&r.a->dev.brick, "map", &r.a->map, 0);
    uam_port_need_dma_map(&r.b->dev.brick, "map", &r.b->map, 0);
    r.iomap = test_iomap_create(r.m, "iomap0");
    uam_port_offer_dma_map(tm_receiver(r.m, "table0", NULL, NULL, 0), "dma-map", &t_ops, NULL);
    CHECK(r.iomap && uam_space_map_ram(r.s, "ram", 0, RAM) == UAM_OK
          && uam_space_map_device(r.s, r.iomap, 0x100000, TEST_IOMAP_SIZE, NULL) == UAM_OK, "place");
    const char *offer = to == TABLE ? "table0:dma-map" : "iomap0:dma-map";
    if (to != OPEN)
        CHECK(uam_port_join_named(r.m, "disk0:map", offer) == UAM_OK
              && uam_port_join_named(r.m, "disk1:map", offer) == UAM_OK, "join");
    memset(&t, 0, sizeof(t));
    t.zeroed = true;
    tm_seal_at(r.m, 0);
    return r;
}

static uint64_t seed = 0x9E3779B97F4A7C15u;
static uint32_t rnd(uint32_t n)
{
    seed ^= seed >> 12; seed ^= seed << 25; seed ^= seed >> 27;
    return n ? (uint32_t)((seed * 0x2545F4914F6CDD1DULL >> 32) % n) : 0;
}
static void noise(uint8_t *p, size_t n) { while (n--) *p++ = (uint8_t)rnd(256); }

static uam_status move(const rig *r, uint64_t addr, uint32_t len, bool write, void *buf, uam_dma_miss *miss)
{
    const uam_dma_ask ask = { .addr = addr, .len = len, .stream = 7, .write = write };
    return uam_dma_move(&r->a->map, r->s, &r->a->dev, &ask, buf, miss);
}

/* ---- the need open --------------------------------------------------------------------------- */

static void test_open(void)
{
    rig r = rig_new(OPEN);
    uint8_t in[256], out[256];
    uam_dma_miss miss = { .addr = 1, .fault = 2, .write = true };
    noise(in, sizeof(in));
    CHECK(move(&r, 0x1234, 256, true, in, &miss) == UAM_OK && move(&r, 0x1234, 256, false, out, &miss) == UAM_OK
          && !memcmp(in, out, 256), "there and back");
    CHECK(move(&r, RAM - 0x80, 256, false, out, &miss) == UAM_ERR_FAULT, "past the end");
    CHECK(miss.addr == 1 && miss.fault == 2 && miss.write && !t.asks, "no miss, and nobody asked");
    memset(out, 0, sizeof(out));
    const uam_dma_ask ask = { .addr = 0x1234, .len = 256 };
    CHECK(uam_dma_move(NULL, r.s, NULL, &ask, out, NULL) == UAM_OK && !memcmp(in, out, 256), "without a port");
    CHECK(!strcmp(uam_port_type_of(uam_port_of(&r.a->dev.brick, "map"))->name, "dma-map"), "the type's name");
    tm_free(r.m);
}

/* ---- against a model ----------------------------------------------------------------------------- */

static void test_ranges(void)
{
    rig r = rig_new(TABLE);
    static uint8_t model[RAM], ram[RAM], buf[0x8000], was[0x8000];
    unsigned missed = 0, moved = 0;
    static const uint32_t sizes[] = { 1, 3, 16, 128, 512, 4096 };
    for (unsigned round = 0; round < 3000; round++) {
        if (round % 10 == 0) {
            memset(t.frame, 0, sizeof(t.frame));
            t.size = sizes[rnd(6)];
            t.n = MAX_PAGES;
            const uint32_t frames = (uint32_t)(RAM / t.size);
            for (unsigned i = 0; i < t.n; i++)   /* some follow the one before */
                t.frame[i] = rnd(40) == 0 ? 0
                             : i && rnd(2) && t.frame[i - 1] ? (uint16_t)(1 + t.frame[i - 1] % (frames - 1))
                             : (uint16_t)(1 + rnd((frames < 65535 ? frames : 65535) - 1));
            noise(model, RAM);
            CHECK(uam_space_dma_write(r.s, NULL, 0, model, RAM) == UAM_OK, "fill");
        }
        const uint64_t span = t.size * t.n < 0x8000 ? t.size * t.n : 0x8000;
        const uint64_t addr = rnd((uint32_t)span);
        const uint32_t len = rnd(8) ? rnd(300) : rnd(0x8000);
        const bool write = rnd(2);
        noise(buf, len);
        memcpy(was, buf, len);
        /* the model */
        uint64_t hole = UINT64_MAX;
        for (uint32_t i = 0; i < len && hole == UINT64_MAX; i++)
            if ((addr + i) / t.size >= t.n || !t.frame[(addr + i) / t.size])
                hole = addr + i;
        if (hole == UINT64_MAX)
            for (uint32_t i = 0; i < len; i++) {
                uint8_t *p = &model[t.frame[(addr + i) / t.size] * t.size + (addr + i) % t.size];
                if (write)
                    *p = buf[i];
                else
                    was[i] = *p;
            }
        uam_dma_miss miss = { 0 };
        const uam_status st = move(&r, addr, len, write, buf, &miss);
        CHECK(st == (hole == UINT64_MAX ? UAM_OK : UAM_ERR_XLATE), "round %u: %s", round, uam_status_str(st));
        if (hole != UINT64_MAX) {
            missed++;
            CHECK(miss.addr == hole && miss.write == write && miss.fault == 100 + hole / t.size,
                  "round %u: missed at 0x%" PRIx64 " code %u, not 0x%" PRIx64, round, miss.addr, miss.fault, hole);
        } else {
            moved += len != 0;
        }
        CHECK(!memcmp(buf, was, len), "round %u: the buffer", round);
        CHECK(uam_space_dma_read(r.s, NULL, 0, ram, RAM) == UAM_OK && !memcmp(ram, model, RAM), "round %u: the memory",
              round);
        CHECK(!len || t.stream == 7, "the stream");
    }
    CHECK(missed > 300 && moved > 300 && t.zeroed, "%u missed, %u moved", missed, moved);

    /* a miss need not be asked about; what the space does not take is its own error */
    t.size = 4096, t.n = 2, t.frame[0] = 5, t.frame[1] = RAM / 4096;
    CHECK(move(&r, 0x2000, 4, true, buf, NULL) == UAM_ERR_XLATE, "nobody wants to know");
    CHECK(move(&r, 0x1000, 4, true, buf, NULL) == UAM_ERR_FAULT, "translated, to nothing");
    tm_free(r.m);
}

/* The table is in the memory written: every answer is of before the write. */
static uam_space *own;
static bool own_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    (void)ctx;
    uint8_t frame = 0;
    uam_space_peek_bytes(own, 0x1000 + ask->addr / 64, &frame, 1);
    const uint32_t room = 64 - (uint32_t)(ask->addr % 64);
    *out = (uam_dma_answer){ .paddr = frame * 64u + ask->addr % 64, .len = ask->len < room ? ask->len : room };
    return frame != 0;
}

static void test_all_first(void)
{
    static const uam_port_dma_map_ops ops = { own_map };
    rig r = rig_new(OPEN);
    own = r.s;
    r.a->map.ref = (uam_port_ref){ .ops = &ops };
    /* 48 pages, the first of which is the table: more answers than fit at first */
    uint8_t table[48], buf[48 * 64], out[48 * 64];
    for (unsigned i = 0; i < 48; i++)
        table[i] = (uint8_t)(i ? 0x80 + i * 7 % 64 : 0x40);
    CHECK(uam_space_dma_write(r.s, NULL, 0x1000, table, 48) == UAM_OK, "the table");
    memset(buf, 0, sizeof(buf));
    noise(buf + 64, sizeof(buf) - 64);
    CHECK(move(&r, 0, sizeof(buf), true, buf, NULL) == UAM_OK, "over its own table");
    bool same = true;
    for (unsigned i = 0; i < 48; i++)
        same &= uam_space_dma_read(r.s, NULL, table[i] * 64u, out, 64) == UAM_OK && !memcmp(out, buf + 64 * i, 64);
    CHECK(same, "where the table said before");
    CHECK(move(&r, 0, 1, true, buf, NULL) == UAM_ERR_XLATE, "and now it has none");
    r.a->map.ref = (uam_port_ref){ 0 };
    tm_free(r.m);
}

/* ---- answers that break the contract --------------------------------------------------------------- */

static rig bad_rig;
static uam_status bad_status;
static uam_dma_miss bad_miss;
static uint8_t bad_buf[0x3000];
static bool bad_write;
static void bad_timer(void *ctx)
{
    (void)ctx;
    bad_status = move(&bad_rig, 0x800, 0x2000, bad_write, bad_buf, &bad_miss);
}

static void test_bad(void)
{
    static const struct { uint32_t at, len; bool add; uint64_t addr; const char *line; } bad[] = {
        { 1, 0, false, 0x800, "[error] machine: disk0:map: main/table0 answered 0 bytes at 0x800, asked for 8192\n" },
        { 2, 0, false, 0x1000, "[error] machine: disk0:map: main/table0 answered 0 bytes at 0x1000, asked for 6144\n" },
        { 1, 1, true, 0x800, "[error] machine: disk0:map: main/table0 answered 8193 bytes at 0x800, asked for 8192\n" },
        { 3, 1, true, 0x2000, "[error] machine: disk0:map: main/table0 answered 2049 bytes at 0x2000, asked for 2048\n" },
    };
    for (unsigned n = 0; n < 16; n++) {
        const unsigned i = n % 8;
        rig r = bad_rig = rig_new(TABLE);
        bad_write = i & 1;
        t.size = 4096, t.n = 3, t.frame[0] = 9, t.frame[1] = 12, t.frame[2] = 11;
        t.bad_at = bad[i / 2].at, t.bad_len = bad[i / 2].len, t.bad_add = bad[i / 2].add;
        static const uint8_t loop[4] = { 0x6F, 0, 0, 0 };   /* j . */
        static uint8_t before[RAM], after[RAM];
        CHECK(uam_space_load_bytes(r.s, 0, loop, 4) == UAM_OK && uam_machine_set_jit(r.m, n >= 8) == (n >= 8), "a loop");
        memset(bad_buf, 0xA5, sizeof(bad_buf));
        CHECK(uam_space_dma_read(r.s, NULL, 0, before, RAM) == UAM_OK, "the memory");
        uam_timer timer;
        uam_timer_init(&timer, bad_timer, NULL);
        uam_clock_arm(uam_machine_clock(r.m), &timer, 100);
        bad_status = UAM_OK;
        log_capture();
        const uam_stop_reason why = uam_machine_run(r.m, 1000);
        log_release();
        CHECK(why == UAM_STOP_ERROR && uam_hart_icount(uam_machine_hart(r.m, 0)) == 100, "case %u: the run stops: %s after %u", i,
              uam_stop_reason_str(why), (unsigned)uam_hart_icount(uam_machine_hart(r.m, 0)));
        CHECK(bad_status == UAM_ERR_INVALID, "case %u: %s", i, uam_status_str(bad_status));
        CHECK(!strcmp(log_text, bad[i / 2].line), "case %u: the line: %s", i, log_text);
        CHECK(bad_miss.addr == bad[i / 2].addr && bad_miss.write == bad_write && !bad_miss.fault, "case %u: where", i);
        CHECK(uam_space_dma_read(r.s, NULL, 0, after, RAM) == UAM_OK && !memcmp(before, after, RAM), "case %u: written", i);
        bool kept = true;
        for (unsigned k = 0; k < sizeof(bad_buf); k++)
            kept &= bad_buf[k] == 0xA5;
        CHECK(kept, "case %u: read", i);
        CHECK(uam_machine_run(r.m, 50) == UAM_STOP_INSN_LIMIT, "and it can go on");
        tm_free(r.m);
    }
}

/* ---- the asking alone ---------------------------------------------------------------------------------- */

static bool fixed_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    const uam_dma_piece **next = ctx;
    (void)ask;
    *out = (uam_dma_answer){ .paddr = (*next)->paddr, .len = (*next)->len, .fault = 9 };
    (*next)++;
    return true;
}

static void test_units(void)
{
    static const uam_port_dma_map_ops ops = { fixed_map };
    rig r = rig_new(OPEN);
    static const struct {
        uint64_t addr; uint32_t len, unit; uam_dma_piece a[4]; uam_status st; uint64_t at; unsigned n;
        uam_dma_piece p[3];
    } c[] = {
        { 0x80, 0x100, 128, { { 0x280, 0x80 }, { 0x700, 0x80 } }, UAM_OK, 0, 2, { { 0x280, 0x80 }, { 0x700, 0x80 } } },
        /* pieces that follow each other are one, but not over the end of the addresses */
        { 0x80, 0x100, 128, { { 0x280, 0x80 }, { 0x300, 0x80 } }, UAM_OK, 0, 1, { { 0x280, 0x100 } } },
        { 0, 0x30, 1, { { 0x10, 0x10 }, { 0x20, 0x10 }, { 0x10, 0x10 } }, UAM_OK, 0, 2, { { 0x10, 0x20 }, { 0x10, 0x10 } } },
        { 0, 0x200, 1, { { UINT64_MAX - 0xFF, 0x100 }, { 0, 0x100 } }, UAM_OK, 0, 2, { { UINT64_MAX - 0xFF, 0x100 }, { 0, 0x100 } } },
        /* a range of less than a unit, one from the middle of a unit, one past 2^64 */
        { 0x90, 0x10, 128, { { 0x290, 0x10 } }, UAM_OK, 0, 1, { { 0x290, 0x10 } } },
        { 0x90, 0x90, 128, { { 0x290, 0x70 }, { 0x500, 0x20 } }, UAM_OK, 0, 2, { { 0x290, 0x70 }, { 0x500, 0x20 } } },
        { UINT64_MAX - 0x7F, 0x100, 128, { { 0, 0x80 }, { 0x800, 0x80 } }, UAM_OK, 0, 2, { { 0, 0x80 }, { 0x800, 0x80 } } },
        { 0x80, 0, 128, { { 0, 0 } }, UAM_OK, 0, 0, { { 0, 0 } } },
        /* divided, and out of place */
        { 0x80, 0x100, 128, { { 0x280, 0x40 } }, UAM_ERR_XLATE, 0xC0, 0, { { 0, 0 } } },
        { 0x80, 0x100, 128, { { 0x280, 0xFF } }, UAM_ERR_XLATE, 0x17F, 0, { { 0, 0 } } },
        { 0x80, 0x100, 128, { { 0x280, 0x80 }, { 0x340, 0x80 } }, UAM_ERR_XLATE, 0x100, 0, { { 0, 0 } } },
        { 0x88, 0x08, 128, { { 0x280, 0x08 } }, UAM_ERR_XLATE, 0x88, 0, { { 0, 0 } } },
        { 0x80, 0x100, 128, { { 0x281, 0x100 } }, UAM_ERR_XLATE, 0x80, 0, { { 0, 0 } } },
        /* more than there is room for */
        { 0, 0x40, 1, { { 0x100, 0x10 }, { 0x200, 0x10 }, { 0x300, 0x10 }, { 0x400, 0x10 } }, UAM_ERR_NOMEM, 0, 0, { { 0, 0 } } },
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        const uam_dma_piece *next = c[i].a;
        r.a->map.ref = (uam_port_ref){ .ops = &ops, .ctx = &next };
        uam_dma_piece p[3] = { { 0 } };
        unsigned n = 99;
        uam_dma_miss miss = { .fault = 5 };
        const uam_dma_ask ask = { .addr = c[i].addr, .len = c[i].len, .write = i & 1 };
        const uam_status st = uam_dma_translate(&r.a->map, &r.a->dev, &ask, c[i].unit, p, 3, &n, &miss);
        CHECK(st == c[i].st && n == c[i].n, "case %u: %s, %u pieces", i, uam_status_str(st), n);
        for (unsigned k = 0; k < c[i].n; k++)
            CHECK(p[k].paddr == c[i].p[k].paddr && p[k].len == c[i].p[k].len, "case %u: piece %u", i, k);
        if (st == UAM_ERR_XLATE)
            CHECK(miss.addr == c[i].at && !miss.fault && miss.write == (i & 1), "case %u: at 0x%" PRIx64, i, miss.addr);
    }
    r.a->map.ref = (uam_port_ref){ 0 };
    tm_free(r.m);
}

/* ---- what a write leaves -------------------------------------------------------------------------------------- */

static struct { unsigned n; uint64_t addr[4]; size_t len[4]; const uam_brick *who; bool write; } seen;
static void on_dma(void *ctx, const uam_access *acc, const uam_region *rg, uint64_t addr, size_t len, bool write,
                   uam_status st)
{
    (void)ctx; (void)rg; (void)st;
    if (seen.n < 4) {
        seen.addr[seen.n] = addr;
        seen.len[seen.n] = len;
    }
    seen.n++;
    seen.who = acc->master;
    seen.write = write;
}

static void test_effects(void)
{
    rig r = rig_new(TABLE);
    t.size = 4096, t.n = 3, t.frame[0] = 9, t.frame[1] = 20, t.frame[2] = 21;
    uint8_t buf[0x3000] = { 0 };
    uam_reservation *v = &uam_machine_cpu(r.m, 0)->resv;
    static const struct { uint64_t resv, addr; uint32_t len; bool write, lost; } c[] = {
        { 0x9100, 0x100, 16, true, true },      /* where it lies */
        { 0x9100, 0x900, 16, true, false },
        { 0x9100, 0x100, 16, false, false },    /* read */
        { 0x9100, 0x3100, 16, true, false },    /* missed */
        { 0x14F80, 0xFF0, 0x1000, true, true },  /* the second of two pieces */
    };
    for (unsigned i = 0; i < sizeof(c) / sizeof(c[0]); i++) {
        *v = (uam_reservation){ .valid = true, .addr = c[i].resv, .size = 4 };
        move(&r, c[i].addr, c[i].len, c[i].write, buf, NULL);
        CHECK(v->valid == !c[i].lost, "case %u: the reservation", i);
    }
    CHECK(uam_space_add_dma_observer(r.s, on_dma, NULL) >= 0, "observe");
    CHECK(move(&r, 0x800, 0x2800, true, buf, NULL) == UAM_OK, "move");
    CHECK(seen.n == 2 && seen.addr[0] == 0x9800 && seen.len[0] == 0x800 && seen.addr[1] == 0x14000
          && seen.len[1] == 0x2000 && seen.who == &r.a->dev.brick && seen.write, "%u transfers seen", seen.n);
    CHECK(move(&r, 0x800, 0x2801, true, buf, NULL) == UAM_ERR_XLATE && seen.n == 2, "none of a miss");
    tm_free(r.m);
}

/* ---- the table of the test boards --------------------------------------------------------------------------------- */

static uint32_t reg(const rig *r, uint32_t off)
{
    uint64_t v = 0;
    CHECK(uam_space_read(r->s, 0x100000 + off, 4, UAM_ACC_BE, &v) == UAM_OK, "a register");
    return (uint32_t)v;
}
static void set(const rig *r, uint64_t page, uint64_t frame, uint32_t how)
{
    const uint32_t v[5] = { (uint32_t)(page >> 32), (uint32_t)page, (uint32_t)(frame >> 32), (uint32_t)frame, how };
    for (unsigned i = 0; i < 5; i++)
        CHECK(uam_space_write(r->s, 0x100000 + 4 * i, 4, UAM_ACC_BE, v[i]) == UAM_OK, "a register");
}

static void test_iomap(void)
{
    rig r = rig_new(IOMAP);
    const uint64_t high = UINT64_C(0xFEDC000000000000);
    uint8_t in[0x100], out[0x100];
    uam_dma_miss miss;
    noise(in, sizeof(in));
    CHECK(move(&r, high, 4, false, out, &miss) == UAM_ERR_XLATE && miss.fault == TEST_IOMAP_NONE && miss.addr == high,
          "nothing is there");
    set(&r, high + 0x123, 0x5678, TEST_IOMAP_READ);   /* the low bits do not count */
    set(&r, high + 0x1000, 0x9000, TEST_IOMAP_WRITE);
    CHECK(reg(&r, TEST_IOMAP_COUNT) == 2 && reg(&r, TEST_IOMAP_PAGE_HI) == 0xFEDC0000
          && reg(&r, TEST_IOMAP_FRAME_LO) == 0x9000 && !reg(&r, TEST_IOMAP_SET), "the registers");
    CHECK(uam_space_dma_write(r.s, NULL, 0x5F80, in, 0x80) == UAM_OK
          && uam_space_dma_write(r.s, NULL, 0x9000, in + 0x80, 0x80) == UAM_OK, "fill");
    CHECK(move(&r, high + 0xF80, 0x100, false, out, &miss) == UAM_OK && !memcmp(in, out, 0x100), "two pages");
    CHECK(move(&r, high + 0x1F80, 0x100, false, out, &miss) == UAM_ERR_XLATE && miss.addr == high + 0x2000
          && miss.fault == TEST_IOMAP_NONE && !miss.write, "a third");
    CHECK(move(&r, high + 0x1000, 4, true, in, &miss) == UAM_OK, "one to write");
    CHECK(move(&r, high + 0xFF0, 0x20, true, in, &miss) == UAM_ERR_XLATE && miss.addr == high + 0xFF0
          && miss.fault == TEST_IOMAP_READ_ONLY && miss.write, "one to read");
    /* the other device is answered from the same table */
    const uam_dma_ask ask = { .addr = high + 0x1000, .len = 4 };
    CHECK(uam_dma_move(&r.b->map, r.s, &r.b->dev, &ask, out, &miss) == UAM_OK && !memcmp(out, in, 4), "the second device");

    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "take");
    set(&r, high, 0xA000, TEST_IOMAP_WRITE);
    CHECK(reg(&r, TEST_IOMAP_COUNT) == 2 && move(&r, high, 4, true, in, &miss) == UAM_OK, "changed");
    set(&r, high, 0, TEST_IOMAP_OUT);
    set(&r, high, 0, TEST_IOMAP_OUT);
    CHECK(reg(&r, TEST_IOMAP_COUNT) == 1 && move(&r, high, 4, false, out, &miss) == UAM_ERR_XLATE
          && move(&r, high + 0x1000, 4, false, out, &miss) == UAM_OK, "taken out, the other stays");
    for (unsigned i = 0; i < TEST_IOMAP_PAGES; i++)
        set(&r, (uint64_t)i << 12, 0x1000, TEST_IOMAP_READ);
    CHECK(reg(&r, TEST_IOMAP_COUNT) == TEST_IOMAP_PAGES && reg(&r, TEST_IOMAP_SET) == 1, "full");
    CHECK(uam_snapshot_restore(r.m, s) == UAM_OK && reg(&r, TEST_IOMAP_COUNT) == 2 && !reg(&r, TEST_IOMAP_SET)
          && move(&r, high, 4, true, in, &miss) == UAM_ERR_XLATE && miss.fault == TEST_IOMAP_READ_ONLY
          && move(&r, high + 0x1000, 4, true, in, &miss) == UAM_OK, "restored");
    uam_snapshot_free(s);
    CHECK(uam_machine_reset(r.m, 0) == UAM_OK && !reg(&r, TEST_IOMAP_COUNT) && !reg(&r, TEST_IOMAP_PAGE_HI), "reset");
    tm_free(r.m);
}

int main(void)
{
    test_open();
    test_ranges();
    test_all_first();
    test_bad();
    test_units();
    test_effects();
    test_iomap();
    printf("test_dma_map: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}

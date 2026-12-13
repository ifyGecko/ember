/*
 * test_regs.c - Register tables (uam/regs.h): the state stream's two run calls; every
 * access kind; sizes, lanes and byte order; whole registers; slots; arrays, banks,
 * windows, overlays and aliases; unlisted offsets; peek; reset; save layouts against
 * records written by hand, and a snapshot round trip; a kept save; every refusal of the
 * table check with its exact line; two table devices against hand-written twins; the
 * tools' side (names, the listing, the trace, the monitor, a debugger's refusal); and the
 * fast paths against the engine, access for access, on chains of every shape.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/debug.h"
#include "uam/host.h"
#include "uam/isa/riscv.h"
#include "uam/monitor.h"
#include "uam/regs.h"
#include "uam/snapshot.h"

#include "regs_mini_uart.h"
#include "../../src/core/regs_int.h"

#include "trace.h"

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

#define BASE 0x10000000u
#define LE   UAM_ACC_LE
#define BE   UAM_ACC_BE

/* ---- the machine and the bus --------------------------------------------------------- */

static uam_machine *machine(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    if (!m) {
        fprintf(stderr, "FAIL: no machine\n");
        exit(1);
    }
    return m;
}

static void map(uam_machine *m, void *dev, uint64_t base, uint64_t size)
{
    if (!dev || uam_space_map_device(uam_machine_space(m), dev, base, size, NULL) != UAM_OK) {
        fprintf(stderr, "FAIL: mapping a device at %#llx\n", (unsigned long long)base);
        exit(1);
    }
}

static uam_status rd(uam_machine *m, uint64_t a, unsigned size, unsigned order, uint64_t *v)
{
    *v = 0;
    return uam_bus_read(uam_machine_bus(m), a, size, order, v);
}

static uint64_t rdv(uam_machine *m, uint64_t a, unsigned size, unsigned order)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), a, size, order, &v);
    return v;
}

static uam_status wr(uam_machine *m, uint64_t a, unsigned size, unsigned order, uint64_t v)
{
    return uam_bus_write(uam_machine_bus(m), a, size, order, v);
}

/* ---- the log, captured ---------------------------------------------------------------- */

static FILE *cap_f;
static int   cap_fd = -1;
static char  cap_buf[8192];

static void cap_begin(void)
{
    fflush(stderr);
    cap_f = tmpfile();
    cap_fd = dup(2);
    dup2(fileno(cap_f), 2);
}

static const char *cap_end(void)
{
    fflush(stderr);
    dup2(cap_fd, 2);
    close(cap_fd);
    rewind(cap_f);
    size_t n = fread(cap_buf, 1, sizeof(cap_buf) - 1, cap_f);
    cap_buf[n] = 0;
    fclose(cap_f);
    return cap_buf;
}

/* ---- records -------------------------------------------------------------------------- */

typedef struct rec { uint8_t *p; size_t n; } rec;

static rec record_of(uam_brick *b, const uam_sched *s)
{
    uam_state_writer *w = uam_state_writer_new(s);
    uam_state_begin(w, "dev");
    b->type->save(b, w);
    uam_state_end(w);
    size_t n;
    const uint8_t *d = uam_state_writer_data(w, &n);
    rec r = { malloc(n ? n : 1), n };
    memcpy(r.p, d, n);
    uam_state_writer_free(w);
    return r;
}

typedef void (*hand_fn)(uam_state_writer *w, void *ctx);

static rec record_by_hand(hand_fn fn, void *ctx, const uam_sched *s)
{
    uam_state_writer *w = uam_state_writer_new(s);
    uam_state_begin(w, "dev");
    fn(w, ctx);
    uam_state_end(w);
    size_t n;
    const uint8_t *d = uam_state_writer_data(w, &n);
    rec r = { malloc(n ? n : 1), n };
    memcpy(r.p, d, n);
    uam_state_writer_free(w);
    return r;
}

static bool rec_eq(rec a, rec b)
{
    return a.n == b.n && !memcmp(a.p, b.p, a.n);
}

/* Restore record r into brick b; the stream's error, or NULL. */
static const char *restore_rec(uam_brick *b, rec r, uam_sched *s)
{
    static char err[256];
    uam_state_reader *rr = uam_state_reader_new(r.p, r.n, s);
    uam_state_next(rr);
    b->type->restore(b, rr);
    if (uam_state_ok(rr))
        uam_state_leave(rr, "dev");
    uam_state_arm_timers(rr);
    const char *e = uam_state_error(rr);
    snprintf(err, sizeof(err), "%s", e ? e : "");
    uam_state_reader_free(rr);
    return e ? err : NULL;
}

/* ---- 1. the state calls --------------------------------------------------------------- */

static void test_state(void)
{
    uint8_t bytes[37];
    for (unsigned i = 0; i < sizeof(bytes); i++)
        bytes[i] = (uint8_t)(i * 7 + 1);
    const size_t ns[] = { 0, 1, 37 };
    for (unsigned k = 0; k < 3; k++) {
        uam_state_writer *a = uam_state_writer_new(NULL), *b = uam_state_writer_new(NULL);
        uam_state_begin(a, "x");
        uam_state_put_raw(a, bytes, ns[k]);
        uam_state_end(a);
        uam_state_begin(b, "x");
        for (size_t i = 0; i < ns[k]; i++)
            uam_state_put_u8(b, bytes[i]);
        uam_state_end(b);
        size_t la, lb;
        const uint8_t *da = uam_state_writer_data(a, &la), *db = uam_state_writer_data(b, &lb);
        CHECK(la == lb && !memcmp(da, db, la), "put_raw of %zu bytes equals put_u8 calls", ns[k]);
        uam_state_writer_free(a);
        uam_state_writer_free(b);
    }
    uam_state_writer *w = uam_state_writer_new(NULL);
    uam_state_begin(w, "x");
    uam_state_put_raw(w, bytes, sizeof(bytes));
    uam_state_end(w);
    size_t n;
    const uint8_t *d = uam_state_writer_data(w, &n);
    uam_state_reader *r = uam_state_reader_new(d, n, NULL);
    const char *name = uam_state_next(r);
    CHECK(name && !strcmp(name, "x"), "a record");
    const uint8_t *p = uam_state_take(r, 10);
    CHECK(p == d + 2 + 1 + 8 && !memcmp(p, bytes, 10), "take gives the bytes in place");
    p = uam_state_take(r, 27);
    CHECK(p == d + 2 + 1 + 8 + 10 && uam_state_at_end(r), "take advances");
    CHECK(!uam_state_take(r, 1) && !uam_state_ok(r), "take past the end fails the stream");
    CHECK(uam_state_error(r) && strstr(uam_state_error(r), "state ends early"), "its text: %s",
          uam_state_error(r) ? uam_state_error(r) : "");
    CHECK(uam_state_get_u32(r) == 0 && uam_state_get_u8(r) == 0, "every get is 0 after it");
    uam_state_reader_free(r);
    uam_state_writer_free(w);
}

/* ---- 2. access kinds ------------------------------------------------------------------ */

typedef struct kdev {
    uam_reg_device rd;
    uint32_t plain, ro, rsv, w1c, w1s, rcr, scr, mix, cbw, failr;
    uam_signal line;
    int      wcalls, rcalls, after;
    uint64_t old, val, mask, seen;
} kdev;

static kdev *K(uam_reg_device *rd) { return (kdev *)rd; }

static uam_status k_wo_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i;
    K(rd)->wcalls++;
    K(rd)->old = old, K(rd)->val = val, K(rd)->mask = mask;
    return UAM_OK;
}

static uam_status k_sc_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    K(rd)->seen = K(rd)->scr;
    return UAM_OK;
}

static uam_status k_cbr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = 0x5000u + (unsigned)++K(rd)->rcalls;
    return UAM_OK;
}

static uam_status k_fail_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)rd; (void)r; (void)i; (void)old; (void)val; (void)mask;
    return UAM_ERR_FAULT;
}

static void k_after(uam_reg_device *rd, bool write)
{
    (void)write;
    K(rd)->after++;
}

static const uam_reg k_regs[] = {
    { .name = "PLAIN", .off = 0x00, .width = 4, UAM_REG_AT(kdev, plain), .wmask = ~0ull },
    { .name = "RO", .off = 0x04, .width = 4, UAM_REG_AT(kdev, ro), .reset = 0x1234 },
    { .name = "WO", .off = 0x08, .width = 4, .reset = 0xFF, .write = k_wo_write },
    { .name = "CONST", .off = 0x0C, .width = 4, .reset = 0xCAFE },
    { .name = "RSV", .off = 0x10, .width = 4, UAM_REG_AT(kdev, rsv), .wmask = 0x0F, .reset = 0xA0 },
    { .name = "W1C", .off = 0x14, .width = 4, UAM_REG_AT(kdev, w1c), .w1c = 0xFF },
    { .name = "W1S", .off = 0x18, .width = 4, UAM_REG_AT(kdev, w1s), .w1s = 0xFF },
    { .name = "RC", .off = 0x1C, .width = 4, UAM_REG_AT(kdev, rcr), .wmask = ~0ull, .rc = 0x3 },
    { .name = "SC", .off = 0x20, .width = 4, UAM_REG_AT(kdev, scr), .wmask = 0xFF, .sc = 0x80,
      .write = k_sc_write },
    { .name = "MIX", .off = 0x24, .width = 4, UAM_REG_AT(kdev, mix), .wmask = 0xF0, .w1c = 0x30 },
    { .name = "CBW", .off = 0x28, .width = 4, UAM_REG_AT(kdev, cbw), .wmask = ~0ull,
      .write = k_wo_write },
    { .name = "CBR", .off = 0x2C, .width = 4, .read = k_cbr_read },
    { .name = "FAIL", .off = 0x30, .width = 4, UAM_REG_AT(kdev, failr), .wmask = ~0ull,
      .write = k_fail_write },
    { .name = "LINE", .off = 0x34, .width = 4, UAM_REG_LINE_AT(kdev, line), .reset = 1 },
};
static const uam_reg_table k_table = { .name = "kinds", .regs = k_regs, .nregs = 14,
                                       .after = k_after };
static const uam_device_ops k_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-kinds", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore },
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

static int line_level = -1, line_changes;

static void line_sink(void *ctx, unsigned k, int level)
{
    (void)ctx; (void)k;
    line_level = level;
    line_changes++;
}

static void test_kinds(void)
{
    uam_machine *m = machine();
    kdev *k = uam_reg_device_new(m, "kinds", sizeof(kdev), &k_ops, &k_table);
    CHECK(k != NULL, "a table device");
    if (!k)
        return;
    uam_line_out(&k->rd.dev.brick, "irq", &k->line);
    uam_brick *recv = tm_receiver(m, "recv", line_sink, NULL, 1);
    uam_wire(uam_line_of(&k->rd.dev.brick, "irq"), uam_line_of(recv, "in0"));
    map(m, k, BASE, 0x40);
    tm_sealed(m);
    CHECK(line_level == 1 && k->line.level == 1, "reset drives the line to reset != 0 (%d)",
          line_level);
    CHECK(k->ro == 0x1234 && k->rsv == 0xA0, "reset values");
    const uint64_t B = BASE;

    CHECK(wr(m, B + 0, 4, LE, 0xDEADBEEF) == UAM_OK && k->plain == 0xDEADBEEF
          && rdv(m, B + 0, 4, LE) == 0xDEADBEEF, "plain");
    CHECK(wr(m, B + 4, 4, LE, 0xFFFF) == UAM_OK && k->ro == 0x1234 && rdv(m, B + 4, 4, LE) == 0x1234,
          "read-only");
    k->wcalls = 0;
    CHECK(wr(m, B + 8, 4, LE, 0x77) == UAM_OK && k->wcalls == 1 && k->old == 0xFF && k->val == 0x77
          && k->mask == 0xFFFFFFFF, "write-only: the callback (old %#llx)",
          (unsigned long long)k->old);
    CHECK(rdv(m, B + 8, 4, LE) == 0xFF, "write-only reads its reset");
    CHECK(rdv(m, B + 0xC, 4, LE) == 0xCAFE && wr(m, B + 0xC, 4, LE, 1) == UAM_OK
          && rdv(m, B + 0xC, 4, LE) == 0xCAFE, "constant");
    CHECK(wr(m, B + 0x10, 4, LE, 0xFFFFFFFF) == UAM_OK && k->rsv == 0xAF, "reserved bits keep "
          "their reset (%#x)", k->rsv);
    k->w1c = 0x1FF;
    CHECK(wr(m, B + 0x14, 4, LE, 0x0F) == UAM_OK && k->w1c == 0x1F0, "W1C (%#x)", k->w1c);
    k->w1s = 0x100;
    CHECK(wr(m, B + 0x18, 4, LE, 0x0F) == UAM_OK && k->w1s == 0x10F, "W1S (%#x)", k->w1s);
    k->rcr = 0xF;
    uint64_t v;
    CHECK(uam_bus_read(uam_machine_bus(m), B + 0x1C, 4, LE | UAM_ACC_DEBUG, &v) == UAM_OK
          && v == 0xF && k->rcr == 0xF, "a peek clears no rc bits");
    CHECK(rdv(m, B + 0x1C, 4, LE) == 0xF && k->rcr == 0xC, "a read clears them (%#x)", k->rcr);
    CHECK(wr(m, B + 0x20, 4, LE, 0x81) == UAM_OK && k->seen == 0x81 && k->scr == 0x01,
          "sc: the callback sees it set, then it clears (%#llx, %#x)",
          (unsigned long long)k->seen, k->scr);
    k->mix = 0x3C;
    CHECK(wr(m, B + 0x24, 4, LE, 0x30) == UAM_OK && k->mix == 0x0C, "wmask then w1c (%#x)", k->mix);
    k->mix = 0x0C;
    CHECK(wr(m, B + 0x24, 4, LE, 0xF0) == UAM_OK && k->mix == 0xCC, "w1c clears what wmask "
          "stored (%#x)", k->mix);
    k->cbw = 0x11223344;
    k->wcalls = 0;
    CHECK(wr(m, B + 0x28, 4, LE, 0xAABBCCDD) == UAM_OK && k->wcalls == 1 && k->old == 0x11223344
          && k->val == 0xAABBCCDD && k->mask == 0xFFFFFFFF && k->cbw == 0xAABBCCDD,
          "storage and callback, full write");
    CHECK(wr(m, B + 0x29, 1, LE, 0x55) == UAM_OK && k->wcalls == 2 && k->old == 0xAABBCCDD
          && k->val == 0x5500 && k->mask == 0xFF00 && k->cbw == 0xAABB55DD,
          "a narrow write: old, val and mask in register bits (%#llx %#llx %#llx)",
          (unsigned long long)k->old, (unsigned long long)k->val, (unsigned long long)k->mask);
    k->rcalls = 0;
    CHECK(rdv(m, B + 0x2C, 4, LE) == 0x5001 && rdv(m, B + 0x2C, 4, LE) == 0x5002, "read callback");
    CHECK(wr(m, B + 0x30, 4, LE, 0x99) == UAM_ERR_FAULT && k->failr == 0x99,
          "a failing callback's status passes out, the storage written before it");
    line_changes = 0;
    CHECK(rdv(m, B + 0x34, 4, LE) == 1, "a line reads its level");
    CHECK(wr(m, B + 0x34, 4, LE, 0) == UAM_OK && line_level == 0 && k->line.level == 0
          && line_changes == 1, "a write drives it");
    CHECK(wr(m, B + 0x35, 1, LE, 1) == UAM_OK && line_level == 0, "lanes without bit 0 leave it");
    CHECK(wr(m, B + 0x34, 1, LE, 2) == UAM_OK && line_level == 1, "a write of 2 drives it high");
    uam_machine_reset(m, 0);
    CHECK(line_level == 1 && k->ro == 0x1234 && k->plain == 0, "reset again");
    tm_free(m);
}

/* ---- 3. sizes, lanes, byte order ---------------------------------------------------- */

typedef struct ldev {
    uam_reg_device rd;
    uint8_t  b1;
    uint16_t h2;
    uint32_t w4, w4b, cbv;
    uint64_t d8;
    int      reads;
} ldev;

static uam_status l_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    ((ldev *)rd)->reads++;
    *v = ((ldev *)rd)->cbv;
    return UAM_OK;
}

static const uam_reg l_regs[] = {
    { .name = "B1", .off = 0x0, .width = 1, UAM_REG_AT(ldev, b1), .wmask = ~0ull },
    { .name = "H2", .off = 0x2, .width = 2, UAM_REG_AT(ldev, h2), .wmask = ~0ull },
    { .name = "W4", .off = 0x4, .width = 4, UAM_REG_AT(ldev, w4), .wmask = ~0ull },
    { .name = "D8", .off = 0x8, .width = 8, UAM_REG_AT(ldev, d8), .wmask = ~0ull },
    { .name = "W4B", .off = 0x14, .width = 4, UAM_REG_AT(ldev, w4b), .wmask = ~0ull },
    { .name = "CB", .off = 0x18, .width = 4, UAM_REG_AT(ldev, cbv), .wmask = ~0ull, .read = l_read },
};
static const uam_reg_table l_table = { .name = "lanes", .regs = l_regs, .nregs = 6 };
static const uam_device_ops l_ops_le = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-lanes", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};
static const uam_device_ops l_ops_be = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-lanes", .flags = UAM_BRICK_STATELESS },
    .endian = UAM_ACC_BE,
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};
/* impl 4: narrow writes by write_masked, or by read-merge-write without it. */
static const uam_device_ops l_ops_m = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-lanes", .flags = UAM_BRICK_STATELESS },
    .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};
static const uam_device_ops l_ops_rmw = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-lanes", .flags = UAM_BRICK_STATELESS },
    .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void l_init(ldev *d)
{
    d->b1 = 0x11;
    d->h2 = 0x2233;
    d->w4 = 0x44556677;
    d->d8 = 0x8899AABBCCDDEEFFull;
    d->w4b = 0x01020304;
    d->cbv = 0x0A0B0C0D;
}

typedef struct lcase { uint32_t off; unsigned size; uint64_t want; } lcase;

/* Reads of the image above, the device's order and the access's alike. */
static const lcase l_reads_le[] = {
    { 0x0, 1, 0x11 }, { 0x1, 1, 0 }, { 0x2, 2, 0x2233 }, { 0x3, 1, 0x22 }, { 0x2, 1, 0x33 },
    { 0x4, 4, 0x44556677 }, { 0x6, 2, 0x4455 }, { 0x7, 1, 0x44 }, { 0x4, 2, 0x6677 },
    { 0x8, 8, 0x8899AABBCCDDEEFFull }, { 0xC, 4, 0x8899AABB }, { 0xA, 2, 0xCCDD },
    { 0x9, 1, 0xEE }, { 0x5, 2, 0x5566 }, { 0x6, 4, 0xEEFF4455 }, { 0xE, 4, 0x00008899 },
    { 0x0, 8, 0x4455667722330011ull }, { 0x2, 4, 0x66772233 }, { 0x10, 4, 0 },
    { 0x14, 4, 0x01020304 }, { 0x15, 2, 0x0203 }, { 0x12, 4, 0 },
};
static const lcase l_reads_be[] = {
    { 0x0, 1, 0x11 }, { 0x1, 1, 0 }, { 0x2, 2, 0x2233 }, { 0x3, 1, 0x33 }, { 0x2, 1, 0x22 },
    { 0x4, 4, 0x44556677 }, { 0x6, 2, 0x6677 }, { 0x7, 1, 0x77 }, { 0x4, 2, 0x4455 },
    { 0x8, 8, 0x8899AABBCCDDEEFFull }, { 0xC, 4, 0xCCDDEEFF }, { 0xA, 2, 0xAABB },
    { 0x9, 1, 0x99 }, { 0x5, 2, 0x5566 }, { 0x6, 4, 0x66778899 }, { 0xE, 4, 0xEEFF0000 },
    { 0x0, 8, 0x1100223344556677ull }, { 0x2, 4, 0x22334455 }, { 0x10, 4, 0 },
    { 0x14, 4, 0x01020304 }, { 0x15, 2, 0x0203 }, { 0x12, 4, 0 },
};

/* A write, then the stored values (b1, h2, w4, d8, w4b). */
typedef struct lwcase {
    uint32_t off; unsigned size; uint64_t val;
    uint8_t b1; uint16_t h2; uint32_t w4; uint64_t d8; uint32_t w4b;
} lwcase;

static const lwcase l_writes_le[] = {
    { 0x0, 1, 0xA1, 0xA1, 0x2233, 0x44556677, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x3, 1, 0xA2, 0x11, 0xA233, 0x44556677, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x5, 1, 0xA3, 0x11, 0x2233, 0x4455A377, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x6, 2, 0xA4A5, 0x11, 0x2233, 0xA4A56677, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0xC, 4, 0xA6A7A8A9, 0x11, 0x2233, 0x44556677, 0xA6A7A8A9CCDDEEFFull, 0x01020304 },
    { 0x8, 8, 0x0102030405060708ull, 0x11, 0x2233, 0x44556677, 0x0102030405060708ull, 0x01020304 },
    { 0x5, 2, 0xB1B2, 0x11, 0x2233, 0x44B1B277, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x6, 4, 0xC1C2C3C4, 0x11, 0x2233, 0xC3C46677, 0x8899AABBCCDDC1C2ull, 0x01020304 },
    { 0x0, 8, 0xD1D2D3D4D5D6D7D8ull, 0xD8, 0xD5D6, 0xD1D2D3D4, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0xE, 4, 0xE1E2E3E4, 0x11, 0x2233, 0x44556677, 0xE3E4AABBCCDDEEFFull, 0x01020304 },
    { 0x12, 4, 0xF1F2F3F4, 0x11, 0x2233, 0x44556677, 0x8899AABBCCDDEEFFull, 0x01020304 },
};
static const lwcase l_writes_be[] = {
    { 0x0, 1, 0xA1, 0xA1, 0x2233, 0x44556677, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x3, 1, 0xA2, 0x11, 0x22A2, 0x44556677, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x5, 1, 0xA3, 0x11, 0x2233, 0x44A36677, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x6, 2, 0xA4A5, 0x11, 0x2233, 0x4455A4A5, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0xC, 4, 0xA6A7A8A9, 0x11, 0x2233, 0x44556677, 0x8899AABBA6A7A8A9ull, 0x01020304 },
    { 0x8, 8, 0x0102030405060708ull, 0x11, 0x2233, 0x44556677, 0x0102030405060708ull, 0x01020304 },
    { 0x5, 2, 0xB1B2, 0x11, 0x2233, 0x44B1B277, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0x6, 4, 0xC1C2C3C4, 0x11, 0x2233, 0x4455C1C2, 0xC3C4AABBCCDDEEFFull, 0x01020304 },
    { 0x0, 8, 0xD1D2D3D4D5D6D7D8ull, 0xD1, 0xD3D4, 0xD5D6D7D8, 0x8899AABBCCDDEEFFull, 0x01020304 },
    { 0xE, 4, 0xE1E2E3E4, 0x11, 0x2233, 0x44556677, 0x8899AABBCCDDE1E2ull, 0x01020304 },
    { 0x12, 4, 0xF1F2F3F4, 0x11, 0x2233, 0x44556677, 0x8899AABBCCDDEEFFull, 0x01020304 },
};

static void lanes_run(bool be)
{
    uam_machine *m = machine();
    ldev *d = uam_reg_device_new(m, "lanes", sizeof(ldev), be ? &l_ops_be : &l_ops_le, &l_table);
    CHECK(d != NULL, "a lanes device");
    if (!d) {
        tm_free(m);
        return;
    }
    map(m, d, BASE, 0x20);
    tm_sealed(m);
    const unsigned o = be ? BE : LE;
    const lcase *rc = be ? l_reads_be : l_reads_le;
    const size_t nr = be ? sizeof(l_reads_be) / sizeof(*rc) : sizeof(l_reads_le) / sizeof(*rc);
    for (size_t k = 0; k < nr; k++) {
        l_init(d);
        uint64_t v;
        uam_status st = rd(m, BASE + rc[k].off, rc[k].size, o, &v);
        CHECK(st == UAM_OK && v == rc[k].want, "%s read %u at +%#x: %#llx, want %#llx",
              be ? "BE" : "LE", rc[k].size, rc[k].off, (unsigned long long)v,
              (unsigned long long)rc[k].want);
    }
    const lwcase *wc = be ? l_writes_be : l_writes_le;
    const size_t nw = be ? sizeof(l_writes_be) / sizeof(*wc) : sizeof(l_writes_le) / sizeof(*wc);
    for (size_t k = 0; k < nw; k++) {
        l_init(d);
        CHECK(wr(m, BASE + wc[k].off, wc[k].size, o, wc[k].val) == UAM_OK
              && d->b1 == wc[k].b1 && d->h2 == wc[k].h2 && d->w4 == wc[k].w4
              && d->d8 == wc[k].d8 && d->w4b == wc[k].w4b,
              "%s write %u at +%#x: %#x %#x %#x %#llx %#x", be ? "BE" : "LE", wc[k].size,
              wc[k].off, d->b1, d->h2, d->w4, (unsigned long long)d->d8, d->w4b);
    }
    /* Every size at every aligned lane reads what the bytes say. */
    for (unsigned size = 1; size <= 8; size *= 2)
        for (unsigned off = 0x4; off + size <= 0x10; off += size) {
            l_init(d);
            uint64_t img = 0;
            for (unsigned q = 0; q < size; q++) {
                const unsigned p = off + q;
                uint8_t byte;
                if (p < 8)
                    byte = (uint8_t)(d->w4 >> 8 * (be ? 3 - (p - 4) : p - 4));
                else
                    byte = (uint8_t)(d->d8 >> 8 * (be ? 7 - (p - 8) : p - 8));
                img |= (uint64_t)byte << 8 * (be ? size - 1 - q : q);
            }
            CHECK(rdv(m, BASE + off, size, o) == img, "%s every lane: %u at +%#x", be ? "BE" : "LE",
                  size, off);
        }
    tm_free(m);
}

static void lanes_masked(bool masked)
{
    uam_machine *m = machine();
    ldev *d = uam_reg_device_new(m, "lanes", sizeof(ldev), masked ? &l_ops_m : &l_ops_rmw,
                                 &l_table);
    if (!d) {
        CHECK(0, "a lanes device");
        tm_free(m);
        return;
    }
    map(m, d, BASE, 0x20);
    tm_sealed(m);
    l_init(d);
    d->reads = 0;
    CHECK(wr(m, BASE + 0x19, 1, LE, 0xEE) == UAM_OK && d->cbv == 0x0A0BEE0D,
          "a narrow write through %s (%#x)", masked ? "write_masked" : "read-merge-write", d->cbv);
    CHECK(d->reads == (masked ? 0 : 1), "the read callback %s (%d)",
          masked ? "is not called" : "is called", d->reads);
    tm_free(m);
}

static void test_lanes(void)
{
    lanes_run(false);
    lanes_run(true);
    lanes_masked(true);
    lanes_masked(false);
}

/* ---- 4. whole; 5. slots ------------------------------------------------------------- */

typedef struct sdev {
    uam_reg_device rd;
    uint32_t r32;
    uint8_t  s[4];
    int      after;
} sdev;

static void s_after(uam_reg_device *rd, bool write)
{
    (void)write;
    ((sdev *)rd)->after++;
}

static const uam_reg w_regs[] = {
    { .name = "R", .off = 0, .width = 4, UAM_REG_AT(sdev, r32), .wmask = ~0ull },
};
static const uam_reg_table w_table = { .name = "whole", .regs = w_regs, .nregs = 1,
                                       .flags = UAM_REGS_WHOLE };
static const uam_reg s_regs[] = {
    { .name = "S0", .off = 0, .width = 1, UAM_REG_AT(sdev, s[0]), .wmask = ~0ull },
    { .name = "S1", .off = 1, .width = 1, UAM_REG_AT(sdev, s[1]), .wmask = ~0ull },
    { .name = "S2", .off = 2, .width = 1, UAM_REG_AT(sdev, s[2]), .wmask = ~0ull },
    { .name = "S3", .off = 3, .width = 1, UAM_REG_AT(sdev, s[3]), .wmask = ~0ull },
};
static const uam_reg_table s_table = { .name = "slots", .regs = s_regs, .nregs = 4,
                                       .flags = UAM_REGS_WHOLE, .after = s_after };
static const uam_device_ops s_ops_le = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-slots", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};
static const uam_device_ops s_ops_be = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-slots", .flags = UAM_BRICK_STATELESS },
    .endian = UAM_ACC_BE,
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void test_whole(void)
{
    uam_machine *m = machine();
    sdev *d = uam_reg_device_new(m, "whole", sizeof(sdev), &s_ops_le, &w_table);
    map(m, d, BASE, 4);
    tm_sealed(m);
    d->r32 = 0x11223344;
    CHECK(rdv(m, BASE + 2, 1, LE) == 0x44, "whole: a byte read at +2 gives the low byte");
    CHECK(rdv(m, BASE + 2, 2, LE) == 0x3344, "whole: a halfword at +2 the low half");
    CHECK(wr(m, BASE + 2, 1, LE, 0xAB) == UAM_OK && d->r32 == 0xAB, "whole: a byte write "
          "replaces the register (%#x)", d->r32);
    tm_free(m);
}

static void slots_run(bool be, unsigned shift)
{
    uam_machine *m = machine();
    sdev *d = uam_reg_device_new(m, "slots", sizeof(sdev), be ? &s_ops_be : &s_ops_le, &s_table);
    uam_reg_device_set_slots(&d->rd, shift);
    map(m, d, BASE, 4u << shift);
    tm_sealed(m);
    const unsigned o = be ? BE : LE, w = 1u << shift;
    for (unsigned size = 1; size <= 4 && size <= w; size *= 2)
        for (unsigned at = 0; at + size <= w; at += size) {
            memcpy(d->s, "\x10\x20\x30\x40", 4);
            const bool hit = shift == 0 || (be ? at + size == w : at == 0);
            d->after = 0;
            const uint64_t v = rdv(m, BASE + w + at, size, o);
            CHECK(v == (hit ? 0x20u : 0u) && d->after == 1, "%s shift %u: read %u at slot+%u: "
                  "%#llx (after %d)", be ? "BE" : "LE", shift, size, at, (unsigned long long)v,
                  d->after);
            d->after = 0;
            CHECK(wr(m, BASE + 2 * w + at, size, o, 0x5A) == UAM_OK && d->after == 1
                  && d->s[2] == (hit ? 0x5A : 0x30) && d->s[1] == 0x20 && d->s[3] == 0x40,
                  "%s shift %u: write %u at slot+%u (%#x)", be ? "BE" : "LE", shift, size, at,
                  d->s[2]);
        }
    tm_free(m);
}

static void test_slots(void)
{
    slots_run(false, 0);
    slots_run(true, 0);
    slots_run(false, 2);
    slots_run(true, 2);
}

/* ---- 6. arrays, banks, windows, overlays, aliases ---------------------------------- */

typedef struct gdev {
    uam_reg_device rd;
    uint32_t arr[4];
    uint32_t arr2[4];      /* 16-bit registers in 32-bit slots */
    uint32_t bk[3];
    uint8_t  sel, idx, lcr, dll;
    uint64_t rte[4];
    uint32_t t32;
    int      rbr_reads, thr_writes;
    uint64_t thr;
} gdev;

static uam_status g_rbr(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = 0x40u + (unsigned)((gdev *)rd)->rbr_reads++;
    return UAM_OK;
}

static uam_status g_thr(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                        uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    ((gdev *)rd)->thr_writes++;
    ((gdev *)rd)->thr = val;
    return UAM_OK;
}

static const uam_reg win_regs[] = {
    { .name = "ID", .off = 0x00, .width = 4, .reset = 0x11 },
    { .name = "RTE.lo", .off = 0x10, .width = 4, .count = 4, .stride = 2,
      UAM_REG_ARRAY_AT(gdev, rte), .wmask = ~0ull },
    { .name = "RTE.hi", .off = 0x11, .width = 4, .count = 4, .stride = 2,
      UAM_REG_ARRAY_AT(gdev, rte), .slsb = 32, .wmask = ~0ull },
};
static const uam_reg_table win_table = { .name = "win", .regs = win_regs, .nregs = 3 };

static const uam_reg g_regs[] = {
    { .name = "ARR", .off = 0x00, .width = 4, .count = 4, .stride = 8, UAM_REG_ARRAY_AT(gdev, arr),
      .wmask = ~0ull },
    { .name = "ARR2", .off = 0x40, .width = 2, .count = 4, .stride = 4,
      .store = UAM_REG_INT, .at = offsetof(gdev, arr2), .swidth = 2, .sstride = 4,
      .wmask = ~0ull },
    { .name = "BANKED", .off = 0x60, .width = 4, .count = 3, .flags = UAM_REG_BANK,
      UAM_REG_BANK_AT(gdev, sel, 0x0F), UAM_REG_ARRAY_AT(gdev, bk), .wmask = ~0ull },
    { .name = "SEL", .off = 0x64, .width = 1, UAM_REG_AT(gdev, sel), .wmask = 0xFF },
    { .name = "IDX", .off = 0x70, .width = 1, UAM_REG_AT(gdev, idx), .wmask = 0xFF },
    { .name = "DATA", .off = 0x74, .width = 4, .flags = UAM_REG_WINDOW, .window = &win_table,
      UAM_REG_INDEX_AT(gdev, idx, 0xFF) },
    { .name = "DLL", .off = 0x80, .width = 1, .flags = UAM_REG_COND, UAM_REG_AT(gdev, dll),
      UAM_REG_COND_AT(gdev, lcr, 0x80, 0x80), .wmask = 0xFF },
    { .name = "RBR", .off = 0x80, .width = 1, .flags = UAM_REG_RD, .read = g_rbr },
    { .name = "THR", .off = 0x80, .width = 1, .flags = UAM_REG_WR, .write = g_thr },
    { .name = "LCR", .off = 0x83, .width = 1, UAM_REG_AT(gdev, lcr), .wmask = 0xFF },
    { .name = "T", .off = 0x90, .width = 4, UAM_REG_AT(gdev, t32), .wmask = 0xFFFF },
    { .name = "TSET", .off = 0x94, .width = 4, .flags = UAM_REG_ALIAS_SET, .alias = 10 },
    { .name = "TCLR", .off = 0x98, .width = 4, .flags = UAM_REG_ALIAS_CLR, .alias = 10 },
    { .name = "TINV", .off = 0x9C, .width = 4, .flags = UAM_REG_ALIAS_INV, .alias = 10 },
};
static const uam_reg_table g_table = { .name = "geo", .regs = g_regs, .nregs = 14 };
static const uam_device_ops g_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-geo", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

/* A sparse table: binary search, with interleaved arrays. */
typedef struct bdev { uam_reg_device rd; uint32_t a[4], b[4], far; } bdev;
static const uam_reg b_regs[] = {
    { .name = "FAR", .off = 0x8000, .width = 4, UAM_REG_AT(bdev, far), .wmask = ~0ull },
    { .name = "A", .off = 0x0, .width = 4, .count = 4, .stride = 0x1000, UAM_REG_ARRAY_AT(bdev, a),
      .wmask = ~0ull },
    { .name = "B", .off = 0x800, .width = 4, .count = 4, .stride = 0x1000,
      UAM_REG_ARRAY_AT(bdev, b), .wmask = ~0ull },
};
static const uam_reg_table b_table = { .name = "sparse", .regs = b_regs, .nregs = 3 };
static const uam_device_ops b_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-sparse", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void test_geometry(void)
{
    uam_machine *m = machine();
    gdev *g = uam_reg_device_new(m, "geo", sizeof(gdev), &g_ops, &g_table);
    bdev *b = uam_reg_device_new(m, "sparse", sizeof(bdev), &b_ops, &b_table);
    CHECK(g && b, "the devices");
    if (!g || !b) {
        tm_free(m);
        return;
    }
    map(m, g, BASE, 0x100);
    map(m, b, BASE + 0x10000, 0x10000);
    tm_sealed(m);
    const uint64_t G = BASE;

    for (unsigned i = 0; i < 4; i++)
        CHECK(wr(m, G + 8 * i, 4, LE, 0x100 + i) == UAM_OK && g->arr[i] == 0x100 + i, "ARR[%u]", i);
    CHECK(rdv(m, G + 0x10, 4, LE) == 0x102 && rdv(m, G + 0x4, 4, LE) == 0
          && wr(m, G + 0xC, 4, LE, 9) == UAM_OK && g->arr[1] == 0x101, "a gap between instances "
          "is unlisted");
    CHECK(wr(m, G + 0x42, 1, LE, 0x77) == UAM_OK && rdv(m, G + 0x44, 2, LE) == 0
          && wr(m, G + 0x44, 2, LE, 0xBEEF) == UAM_OK && g->arr2[1] == 0xBEEF && g->arr2[0] == 0,
          "ARR2: sstride given (%#x %#x)", g->arr2[0], g->arr2[1]);
    for (unsigned i = 0; i < 3; i++) {
        g->sel = (uint8_t)i;
        CHECK(wr(m, G + 0x60, 4, LE, 0xB0 + i) == UAM_OK && g->bk[i] == 0xB0 + i
              && rdv(m, G + 0x60, 4, LE) == 0xB0 + i, "bank %u", i);
    }
    CHECK(wr(m, G + 0x64, 1, LE, 3) == UAM_OK && g->sel == 3 && rdv(m, G + 0x60, 4, LE) == 0
          && wr(m, G + 0x60, 4, LE, 1) == UAM_OK && g->bk[0] == 0xB0 && g->bk[1] == 0xB1
          && g->bk[2] == 0xB2, "an out-of-range selector is unlisted");
    CHECK(wr(m, G + 0x64, 1, LE, 0x11) == UAM_OK && rdv(m, G + 0x60, 4, LE) == 0xB1,
          "the selector's mask bounds it");

    wr(m, G + 0x70, 1, LE, 0x00);
    CHECK(rdv(m, G + 0x74, 4, LE) == 0x11, "window: ID");
    wr(m, G + 0x70, 1, LE, 0x13);
    CHECK(wr(m, G + 0x74, 4, LE, 0xAAAA0001) == UAM_OK && g->rte[1] == 0xAAAA000100000000ull,
          "window: RTE[1].hi (%#llx)", (unsigned long long)g->rte[1]);
    wr(m, G + 0x70, 1, LE, 0x12);
    CHECK(wr(m, G + 0x74, 4, LE, 0x12345678) == UAM_OK && g->rte[1] == 0xAAAA000112345678ull,
          "window: RTE[1].lo");
    CHECK(wr(m, G + 0x75, 1, LE, 0xEE) == UAM_OK && g->rte[1] == 0xAAAA00011234EE78ull,
          "window: the data register's lanes reach the inner one (%#llx)",
          (unsigned long long)g->rte[1]);
    CHECK(rdv(m, G + 0x76, 2, LE) == 0x1234, "window: a narrow read");
    wr(m, G + 0x70, 1, LE, 0x05);
    CHECK(rdv(m, G + 0x74, 4, LE) == 0 && wr(m, G + 0x74, 4, LE, 5) == UAM_OK
          && g->rte[0] == 0 && g->rte[1] == 0xAAAA00011234EE78ull, "an index naming nothing is "
          "unlisted");

    g->lcr = 0;
    g->rbr_reads = 0;
    CHECK(rdv(m, G + 0x80, 1, LE) == 0x40 && g->rbr_reads == 1, "overlay: RBR");
    CHECK(wr(m, G + 0x80, 1, LE, 0x61) == UAM_OK && g->thr_writes == 1 && g->thr == 0x61
          && g->dll == 0, "overlay: THR");
    CHECK(wr(m, G + 0x83, 1, LE, 0x80) == UAM_OK && wr(m, G + 0x80, 1, LE, 0x0C) == UAM_OK
          && g->dll == 0x0C && g->thr_writes == 1 && rdv(m, G + 0x80, 1, LE) == 0x0C
          && g->rbr_reads == 1, "overlay: DLL when the condition holds");
    wr(m, G + 0x83, 1, LE, 0x03);
    CHECK(rdv(m, G + 0x80, 1, LE) == 0x41, "overlay: switched back");

    g->t32 = 0x0F0F;
    CHECK(wr(m, G + 0x94, 4, LE, 0xFFFF00F0) == UAM_OK && g->t32 == 0x0FFF, "alias SET (%#x)",
          g->t32);
    CHECK(wr(m, G + 0x98, 4, LE, 0xFFFF0003) == UAM_OK && g->t32 == 0x0FFC, "alias CLR (%#x)",
          g->t32);
    CHECK(wr(m, G + 0x9C, 4, LE, 0xFFFFFFFF) == UAM_OK && g->t32 == 0xF003, "alias INV (%#x)",
          g->t32);
    CHECK(rdv(m, G + 0x94, 4, LE) == 0, "an alias reads its reset");

    const uint64_t S = BASE + 0x10000;
    for (unsigned i = 0; i < 4; i++) {
        wr(m, S + 0x1000 * i, 4, LE, 0xA0 + i);
        wr(m, S + 0x800 + 0x1000 * i, 4, LE, 0xB0 + i);
    }
    wr(m, S + 0x8000, 4, LE, 0xFA);
    CHECK(b->a[3] == 0xA3 && b->b[2] == 0xB2 && b->far == 0xFA
          && rdv(m, S + 0x2800, 4, LE) == 0xB2 && rdv(m, S + 0x3000, 4, LE) == 0xA3
          && rdv(m, S + 0x3004, 4, LE) == 0 && rdv(m, S + 0x8000, 4, LE) == 0xFA,
          "a sparse table: binary search, interleaved arrays");
    tm_free(m);
}

/* ---- 7. unlisted offsets ------------------------------------------------------------ */

typedef struct udev {
    uam_reg_device rd;
    uint32_t r;
    int      calls;
    unsigned last_i, last_size;
    bool     last_null;
    uint64_t last_val, last_mask;
} udev;

static uam_status u_oread(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    udev *u = (udev *)rd;
    u->calls++;
    u->last_null = r == NULL;
    u->last_i = i;
    u->last_size = uam_regs_access_size(rd);
    *v = 0xC0DE;
    return UAM_OK;
}

static uam_status u_owrite(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                           uint64_t val, uint64_t mask)
{
    (void)old;
    udev *u = (udev *)rd;
    u->calls++;
    u->last_null = r == NULL;
    u->last_i = i;
    u->last_size = uam_regs_access_size(rd);
    u->last_val = val;
    u->last_mask = mask;
    return UAM_OK;
}

static const uam_reg u_regs[] = {
    { .name = "R", .off = 0, .width = 4, UAM_REG_AT(udev, r), .wmask = ~0ull },
};
static const uam_reg_table u_raz = { .name = "raz", .regs = u_regs, .nregs = 1 };
static const uam_reg_table u_fault = { .name = "fault", .regs = u_regs, .nregs = 1,
                                       .unlisted = UAM_REGS_FAULT };
static const uam_reg_table u_other = { .name = "other", .regs = u_regs, .nregs = 1,
                                       .unlisted = UAM_REGS_OTHER, .other_read = u_oread,
                                       .other_write = u_owrite };
static const uam_device_ops u_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-unlisted", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void test_unlisted(void)
{
    uam_machine *m = machine();
    udev *a = uam_reg_device_new(m, "raz", sizeof(udev), &u_ops, &u_raz);
    udev *f = uam_reg_device_new(m, "fault", sizeof(udev), &u_ops, &u_fault);
    udev *o = uam_reg_device_new(m, "other", sizeof(udev), &u_ops, &u_other);
    map(m, a, BASE, 0x10);
    map(m, f, BASE + 0x10, 0x10);
    map(m, o, BASE + 0x20, 0x10);
    tm_sealed(m);
    uint64_t v = 1;
    CHECK(rd(m, BASE + 4, 4, LE, &v) == UAM_OK && v == 0 && wr(m, BASE + 4, 4, LE, 5) == UAM_OK
          && a->r == 0, "RAZ/WI");
    a->r = 0x11223344;
    CHECK(rdv(m, BASE, 8, LE) == 0x11223344 && wr(m, BASE, 8, LE, 0xFFFFFFFF55555555ull) == UAM_OK
          && a->r == 0x55555555, "RAZ/WI: the uncovered bytes of a covered access");
    CHECK(rd(m, BASE + 0x14, 4, LE, &v) == UAM_ERR_FAULT && wr(m, BASE + 0x14, 4, LE, 5)
          == UAM_ERR_FAULT, "FAULT");
    f->r = 7;
    CHECK(rd(m, BASE + 0x10, 8, LE, &v) == UAM_ERR_FAULT && wr(m, BASE + 0x10, 8, LE, 1)
          == UAM_ERR_FAULT && f->r == 7, "FAULT: a partly covered access, with no effect");
    CHECK(rd(m, BASE + 0x28, 2, LE, &v) == UAM_OK && v == 0xC0DE && o->calls == 1 && o->last_null
          && o->last_i == 8 && o->last_size == 2, "OTHER read: r NULL, i the offset, the size");
    CHECK(wr(m, BASE + 0x2C, 4, LE, 0xABCD) == UAM_OK && o->calls == 2 && o->last_null
          && o->last_i == 12 && o->last_size == 4 && o->last_val == 0xABCD
          && o->last_mask == 0xFFFFFFFF, "OTHER write");
    CHECK(uam_bus_read(uam_machine_bus(m), BASE + 0x28, 4, LE | UAM_ACC_DEBUG, &v) == UAM_ERR_FAULT
          && o->calls == 2, "OTHER: a peek is refused");
    tm_free(m);
}

/* ---- 8. peek ------------------------------------------------------------------------ */

typedef struct pdev {
    uam_reg_device rd;
    uint32_t plain, rcr;
    int      pure, side, peeks, after;
} pdev;

static uam_status p_pure(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = 0x900u + (unsigned)((pdev *)rd)->pure++;
    return UAM_OK;
}

static uam_status p_side(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = 0x700u + (unsigned)((pdev *)rd)->side++;
    return UAM_OK;
}

static uam_status p_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    ((pdev *)rd)->peeks++;
    *v = 0x600;
    return UAM_OK;
}

static void p_after(uam_reg_device *rd, bool write)
{
    (void)write;
    ((pdev *)rd)->after++;
}

static const uam_reg p_regs[] = {
    { .name = "PLAIN", .off = 0x0, .width = 4, UAM_REG_AT(pdev, plain), .wmask = ~0ull },
    { .name = "PURE", .off = 0x4, .width = 4, .flags = UAM_REG_PURE, .read = p_pure },
    { .name = "PEEKED", .off = 0x8, .width = 4, .read = p_side, .peek = p_peek },
    { .name = "SIDE", .off = 0xC, .width = 4, .read = p_side },
    { .name = "RC", .off = 0x10, .width = 4, UAM_REG_AT(pdev, rcr), .rc = ~0ull },
};
static const uam_reg_table p_table = { .name = "peek", .regs = p_regs, .nregs = 5,
                                       .after = p_after };
static const uam_device_ops p_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-peek", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void test_peek(void)
{
    uam_machine *m = machine();
    pdev *p = uam_reg_device_new(m, "pk", sizeof(pdev), &p_ops, &p_table);
    map(m, p, BASE, 0x20);
    tm_sealed(m);
    uam_bus *bus = uam_machine_bus(m);
    uint64_t v = 0;
    p->plain = 0x1234;
    p->rcr = 0xFF;
    p->after = 0;
    CHECK(uam_regs_peek(&p->rd.dev, 0, 4, &v) == UAM_OK && v == 0x1234, "peek: storage");
    CHECK(uam_regs_peek(&p->rd.dev, 4, 4, &v) == UAM_OK && v == 0x900 && p->pure == 1,
          "peek: a pure read callback is called");
    CHECK(uam_regs_peek(&p->rd.dev, 8, 4, &v) == UAM_OK && v == 0x600 && p->peeks == 1
          && p->side == 0, "peek: the peek callback instead of read");
    CHECK(uam_regs_peek(&p->rd.dev, 0xC, 4, &v) == UAM_ERR_FAULT && p->side == 0,
          "peek: a read with side effects and no peek");
    CHECK(uam_bus_read(bus, BASE + 0xC, 4, LE | UAM_ACC_DEBUG, &v) == UAM_ERR_FAULT
          && uam_bus_read(bus, BASE + 0xA, 4, LE | UAM_ACC_DEBUG, &v) == UAM_ERR_FAULT,
          "the same through the bus, alone or with a peekable neighbour");
    CHECK(uam_bus_read(bus, BASE + 0x10, 4, LE | UAM_ACC_DEBUG, &v) == UAM_OK && v == 0xFF
          && p->rcr == 0xFF && p->after == 0, "no rc cleared, no after");
    CHECK(rdv(m, BASE + 0x10, 4, LE) == 0xFF && p->rcr == 0 && p->after == 1, "a read does both");
    tm_free(m);
}

/* ---- 9. reset ----------------------------------------------------------------------- */

typedef struct rdev {
    uam_reg_device rd;
    uint32_t a, keep, arr[3];
    uint64_t rte[2];
    uint8_t  idx;
    uam_signal line;
    int      hook;
    unsigned kind;
    uint32_t seen_a;
} rdev;

static void r_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    rdev *d = (rdev *)rd;
    d->hook++;
    d->kind = (unsigned)kind;
    d->seen_a = d->a;
}

static const uam_reg rw_regs[] = {
    { .name = "E.lo", .off = 0, .width = 4, .count = 2, .stride = 1, UAM_REG_ARRAY_AT(rdev, rte),
      .reset = 0x10000 },
    { .name = "E.hi", .off = 2, .width = 4, .count = 2, .stride = 1, UAM_REG_ARRAY_AT(rdev, rte),
      .slsb = 32, .reset = 0xFF },
};
static const uam_reg_table rw_table = { .name = "rwin", .regs = rw_regs, .nregs = 2 };
static const uam_reg r_regs[] = {
    { .name = "A", .off = 0x0, .width = 4, UAM_REG_AT(rdev, a), .reset = 0xA5A5 },
    { .name = "KEEP", .off = 0x4, .width = 4, .flags = UAM_REG_KEEP, UAM_REG_AT(rdev, keep),
      .reset = 0x1 },
    { .name = "NONE", .off = 0x8, .width = 4, .reset = 0x77 },
    { .name = "ARR", .off = 0x10, .width = 4, .count = 3, .stride = 4, UAM_REG_ARRAY_AT(rdev, arr),
      .reset = 0x33 },
    { .name = "LINE", .off = 0x20, .width = 1, UAM_REG_LINE_AT(rdev, line), .reset = 1 },
    { .name = "IDX", .off = 0x24, .width = 1, UAM_REG_AT(rdev, idx), .wmask = 0xFF },
    { .name = "DATA", .off = 0x28, .width = 4, .flags = UAM_REG_WINDOW, .window = &rw_table,
      UAM_REG_INDEX_AT(rdev, idx, 0xFF) },
};
static const uam_reg_table r_table = { .name = "reset", .regs = r_regs, .nregs = 7,
                                       .reset = r_hook };
static const uam_device_ops r_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-reset", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void test_reset(void)
{
    uam_machine *m = machine();
    rdev *d = uam_reg_device_new(m, "rst", sizeof(rdev), &r_ops, &r_table);
    map(m, d, BASE, 0x40);
    d->keep = 0x99;
    tm_sealed(m);
    CHECK(d->hook == 1 && d->kind == UAM_RESET_SYSTEM && d->seen_a == 0xA5A5, "the hook runs "
          "after the values, with the kind");
    CHECK(d->a == 0xA5A5 && d->keep == 0x99 && d->arr[0] == 0x33 && d->arr[2] == 0x33
          && d->line.level == 1, "every instance, KEEP left, a line driven");
    CHECK(d->rte[0] == 0x000000FF00010000ull && d->rte[1] == 0x000000FF00010000ull,
          "inner window tables reset (%#llx)", (unsigned long long)d->rte[0]);
    d->a = 0;
    d->rte[1] = 0;
    uam_regs_reset(&d->rd.dev.brick, UAM_RESET_DOMAIN);
    CHECK(d->a == 0xA5A5 && d->rte[1] == 0x000000FF00010000ull && d->hook == 2
          && d->kind == UAM_RESET_DOMAIN, "again, by the op");
    tm_free(m);
}

/* ---- 10. save layouts ---------------------------------------------------------------- */

typedef struct vdev {
    uam_reg_device rd;
    uint32_t r32, arr[3];
    uint64_t q64;            /* seen as two 32-bit registers */
    uam_signal line, lines[2];
    uint8_t  u8;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    bool     flag;
    uint8_t  blob[5];
    uam_signal sig;
    uam_timer t1, t2;
    uint32_t n;              /* the configuration count */
    uint8_t  chan[3][4];     /* per-channel: u8 a, u8 b, u16 c */
    uint32_t dyn_n;
    uint16_t dyn[6];
    uint8_t  fifo[4];
    uint8_t  fifo_n;
    int      restored;
} vdev;

static void v_call_save(uam_reg_device *rd, uam_state_writer *w)
{
    vdev *d = (vdev *)rd;
    uam_state_put_u8(w, d->fifo_n);
    for (unsigned i = 0; i < d->fifo_n; i++)
        uam_state_put_u8(w, d->fifo[i]);
}

static void v_call_restore(uam_reg_device *rd, uam_state_reader *r)
{
    vdev *d = (vdev *)rd;
    d->fifo_n = uam_state_get_u8(r);
    for (unsigned i = 0; i < d->fifo_n && i < 4; i++)
        d->fifo[i] = uam_state_get_u8(r);
}

static void v_restored(uam_reg_device *rd)
{
    ((vdev *)rd)->restored++;
}

static const uam_reg v_regs[] = {
    { .name = "R32", .off = 0x00, .width = 4, UAM_REG_AT(vdev, r32), .wmask = ~0ull },
    { .name = "ARR", .off = 0x10, .width = 4, .count = 3, .stride = 4, UAM_REG_ARRAY_AT(vdev, arr),
      .wmask = ~0ull },
    { .name = "LINE", .off = 0x20, .width = 1, UAM_REG_LINE_AT(vdev, line) },
    { .name = "Q.lo", .off = 0x30, .width = 4, UAM_REG_AT(vdev, q64), .wmask = ~0ull },
    { .name = "Q.hi", .off = 0x34, .width = 4, UAM_REG_AT(vdev, q64), .slsb = 32, .wmask = ~0ull },
    { .name = "LINES", .off = 0x38, .width = 1, .count = 2, .stride = 1,
      UAM_REG_LINE_AT(vdev, lines) },
    { .name = "CH", .off = 0x40, .width = 1, .count = 3, .stride = 4,
      .store = UAM_REG_INT, .at = offsetof(vdev, chan), .swidth = 1, .sstride = 4, .wmask = 0xFF },
};
static const uam_save_item v_chan[] = {
    { UAM_SAVE_AT(UAM_SAVE_REG, vdev, chan), .reg = 6 },
    { .kind = UAM_SAVE_U8, .at = 1 },
    { .kind = UAM_SAVE_U16, .at = 2 },
};
static const uam_save_item v_dynitems[] = {
    { .kind = UAM_SAVE_U16, .at = 0 },
};
static const uam_save_item v_save[] = {
    { UAM_SAVE_AT(UAM_SAVE_EXPECT, vdev, n) },
    { .kind = UAM_SAVE_REG, .reg = 0 },
    { .kind = UAM_SAVE_REG, .reg = 1 },
    { .kind = UAM_SAVE_REG, .reg = 2 },
    { .kind = UAM_SAVE_REG, .reg = 3 },
    { .kind = UAM_SAVE_REG, .reg = 4 },
    { .kind = UAM_SAVE_REG, .reg = 5 },
    { UAM_SAVE_AT(UAM_SAVE_U8, vdev, u8) },
    { UAM_SAVE_AT(UAM_SAVE_U16, vdev, u16) },
    { UAM_SAVE_AT(UAM_SAVE_U32, vdev, u32) },
    { UAM_SAVE_AT(UAM_SAVE_U64, vdev, u64) },
    { UAM_SAVE_AT(UAM_SAVE_BOOL, vdev, flag) },
    { UAM_SAVE_AT(UAM_SAVE_BYTES, vdev, blob), .len = 5 },
    { UAM_SAVE_AT(UAM_SAVE_SIGNAL, vdev, sig) },
    { UAM_SAVE_AT(UAM_SAVE_TIMER, vdev, t1) },
    { UAM_SAVE_AT(UAM_SAVE_TIMER, vdev, t2) },
    { UAM_SAVE_AT(UAM_SAVE_GROUP, vdev, chan), .count = 3, .stride = 4, .items = v_chan,
      .nitems = 3 },
    { UAM_SAVE_AT(UAM_SAVE_GROUP, vdev, dyn), .count = UAM_SAVE_COUNT_AT,
      .count_at = offsetof(vdev, dyn_n), .stride = 2, .items = v_dynitems, .nitems = 1 },
    { UAM_SAVE_AT(UAM_SAVE_U16, vdev, dyn), .count = 2 },
    { .kind = UAM_SAVE_CALL, .save = v_call_save, .restore = v_call_restore },
};
static const uam_reg_table v_table = { .name = "vsave", .regs = v_regs, .nregs = 7,
                                       .save = v_save, .nsave = 20, .restored = v_restored };
static const uam_device_ops v_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-save", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void v_by_hand(uam_state_writer *w, void *ctx)
{
    const vdev *d = ctx;
    uam_state_put_u32(w, d->n);
    uam_state_put_u32(w, d->r32);
    for (unsigned i = 0; i < 3; i++)
        uam_state_put_u32(w, d->arr[i]);
    uam_state_put_signal(w, &d->line);
    uam_state_put_u64(w, d->q64);
    uam_state_put_u64(w, d->q64);
    uam_state_put_signal(w, &d->lines[0]);
    uam_state_put_signal(w, &d->lines[1]);
    uam_state_put_u8(w, d->u8);
    uam_state_put_u16(w, d->u16);
    uam_state_put_u32(w, d->u32);
    uam_state_put_u64(w, d->u64);
    uam_state_put_bool(w, d->flag);
    uam_state_put_bytes(w, d->blob, 5);
    uam_state_put_signal(w, &d->sig);
    uam_state_put_timer(w, &d->t1);
    uam_state_put_timer(w, &d->t2);
    for (unsigned c = 0; c < 3; c++) {
        uam_state_put_u8(w, d->chan[c][0]);
        uam_state_put_u8(w, d->chan[c][1]);
        uam_state_put_u16(w, (uint16_t)(d->chan[c][2] | d->chan[c][3] << 8));
    }
    for (unsigned i = 0; i < d->dyn_n; i++)
        uam_state_put_u16(w, d->dyn[i]);
    uam_state_put_u16(w, d->dyn[0]);
    uam_state_put_u16(w, d->dyn[1]);
    uam_state_put_u8(w, d->fifo_n);
    for (unsigned i = 0; i < d->fifo_n; i++)
        uam_state_put_u8(w, d->fifo[i]);
}

static void v_fill(vdev *d, uam_sched *s, unsigned seed)
{
    d->n = 3;
    d->r32 = 0x11111111u * seed;
    for (unsigned i = 0; i < 3; i++)
        d->arr[i] = 0x100 * seed + i;
    d->line.level = (int)(seed & 1);
    d->q64 = 0x0102030405060708ull * seed;
    d->lines[0].level = 1;
    d->lines[1].level = (int)(seed & 1);
    d->u8 = (uint8_t)(0x80 + seed);
    d->u16 = (uint16_t)(0x8000 + seed);
    d->u32 = 0x80000000u + seed;
    d->u64 = 0x8000000000000000ull + seed;
    d->flag = seed & 1;
    memcpy(d->blob, "abcde", 5);
    d->blob[0] = (uint8_t)('a' + seed);
    d->sig.level = 1;
    if (seed & 1)
        uam_timer_arm(s, &d->t1, 1000 + seed);
    else
        uam_timer_cancel(s, &d->t1);
    for (unsigned c = 0; c < 3; c++)
        for (unsigned q = 0; q < 4; q++)
            d->chan[c][q] = (uint8_t)(c * 16 + q + seed);
    d->dyn_n = 2 + seed % 3;
    for (unsigned i = 0; i < 6; i++)
        d->dyn[i] = (uint16_t)(0x200 * seed + i);
    d->fifo_n = 2;
    d->fifo[0] = (uint8_t)seed;
    d->fifo[1] = 0x5A;
}

static void v_timer(void *ctx) { (void)ctx; }

/* The default layout. */
typedef struct ddev {
    uam_reg_device rd;
    uint32_t a, ns, both;
    uint16_t h;
    uint64_t q;
    uint8_t  idx;
    uint32_t inner;
} ddev;
static const uam_reg dw_regs[] = {
    { .name = "IN", .off = 0, .width = 4, UAM_REG_AT(ddev, inner), .wmask = ~0ull },
};
static const uam_reg_table dw_table = { .name = "dwin", .regs = dw_regs, .nregs = 1 };
static const uam_reg d_regs[] = {
    { .name = "A", .off = 0x0, .width = 4, UAM_REG_AT(ddev, a), .wmask = ~0ull },
    { .name = "NS", .off = 0x4, .width = 4, .flags = UAM_REG_NOSAVE, UAM_REG_AT(ddev, ns) },
    { .name = "NONE", .off = 0x8, .width = 4, .reset = 3 },
    { .name = "RD", .off = 0xC, .width = 4, .flags = UAM_REG_RD, UAM_REG_AT(ddev, both) },
    { .name = "WR", .off = 0xC, .width = 4, .flags = UAM_REG_WR, UAM_REG_AT(ddev, both),
      .wmask = ~0ull },
    { .name = "H", .off = 0x10, .width = 2, UAM_REG_AT(ddev, h), .wmask = ~0ull },
    { .name = "Q.lo", .off = 0x18, .width = 4, UAM_REG_AT(ddev, q) },
    { .name = "Q.hi", .off = 0x1C, .width = 4, UAM_REG_AT(ddev, q), .slsb = 32 },
    { .name = "IDX", .off = 0x20, .width = 1, UAM_REG_AT(ddev, idx), .wmask = 0xFF },
    { .name = "DATA", .off = 0x24, .width = 4, .flags = UAM_REG_WINDOW, .window = &dw_table,
      UAM_REG_INDEX_AT(ddev, idx, 0xFF) },
};
static const uam_reg_table d_table = { .name = "dsave", .regs = d_regs, .nregs = 10 };
static const uam_device_ops d_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-default", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void d_by_hand(uam_state_writer *w, void *ctx)
{
    const ddev *d = ctx;
    uam_state_put_u32(w, d->a);
    uam_state_put_u32(w, d->both);
    uam_state_put_u16(w, d->h);
    uam_state_put_u64(w, d->q);
    uam_state_put_u8(w, d->idx);
}

static void test_save(void)
{
    uam_machine *m = machine(), *m2 = machine();
    vdev *a = uam_reg_device_new(m, "v", sizeof(vdev), &v_ops, &v_table);
    vdev *b = uam_reg_device_new(m2, "v", sizeof(vdev), &v_ops, &v_table);
    ddev *da = uam_reg_device_new(m, "d", sizeof(ddev), &d_ops, &d_table);
    ddev *db = uam_reg_device_new(m2, "d", sizeof(ddev), &d_ops, &d_table);
    CHECK(a && b && da && db, "the save devices");
    if (!a || !b || !da || !db) {
        tm_free(m);
        tm_free(m2);
        return;
    }
    uam_timer_init(&a->t1, v_timer, a);
    uam_timer_init(&a->t2, v_timer, a);
    uam_timer_init(&b->t1, v_timer, b);
    uam_timer_init(&b->t2, v_timer, b);
    tm_sealed(m);
    tm_sealed(m2);
    uam_sched *s = uam_clock_sched(uam_machine_clock(m)), *s2 = uam_clock_sched(uam_machine_clock(m2));
    for (unsigned seed = 1; seed <= 4; seed++) {
        v_fill(a, s, seed);
        b->n = 3;
        rec got = record_of(&a->rd.dev.brick, s), want = record_by_hand(v_by_hand, a, s);
        CHECK(rec_eq(got, want), "explicit layout, seed %u: the record equals the one written by "
              "hand (%zu, %zu bytes)", seed, got.n, want.n);
        b->restored = 0;
        b->dyn_n = a->dyn_n;
        const char *e = restore_rec(&b->rd.dev.brick, got, s2);
        CHECK(!e && b->restored == 1, "restored into the twin (%s)", e ? e : "ok");
        rec again = record_of(&b->rd.dev.brick, s2);
        CHECK(rec_eq(got, again), "the twin saves the same bytes, seed %u", seed);
        CHECK(b->r32 == a->r32 && !memcmp(b->arr, a->arr, sizeof(a->arr)) && b->q64 == a->q64
              && b->line.level == a->line.level && b->lines[1].level == a->lines[1].level
              && b->u8 == a->u8 && b->u16 == a->u16 && b->u32 == a->u32 && b->u64 == a->u64
              && b->flag == a->flag && !memcmp(b->blob, a->blob, 5) && b->sig.level == 1
              && b->t1.armed == a->t1.armed && (!a->t1.armed || b->t1.when == a->t1.when)
              && !b->t2.armed && !memcmp(b->chan, a->chan, sizeof(a->chan))
              && !memcmp(b->dyn, a->dyn, sizeof(uint16_t) * a->dyn_n) && b->fifo_n == 2
              && b->fifo[0] == a->fifo[0] && b->fifo[1] == 0x5A, "the storage, field by field");
        free(got.p);
        free(want.p);
        free(again.p);
    }
    /* A configuration that does not match. */
    v_fill(a, s, 2);
    rec good = record_of(&a->rd.dev.brick, s);
    b->n = 4;
    b->restored = 0;
    const char *e = restore_rec(&b->rd.dev.brick, good, s2);
    CHECK(e && strstr(e, "vsave configuration is 3 in the snapshot but 4 in this machine")
          && b->restored == 0, "EXPECT: a mismatch fails the stream, no restored hook (%s)",
          e ? e : "");
    b->n = 3;
    /* A truncated record: nothing past the failed run is written. */
    rec cut = good;
    cut.n = 2 + 3 + 8 + 4 + 4 + 2;   /* the expect, R32, and half of ARR[0] */
    cut.p = malloc(good.n);
    memcpy(cut.p, good.p, good.n);
    const uint64_t plen = cut.n - 13;
    for (unsigned q = 0; q < 8; q++)
        cut.p[2 + 1 + q] = (uint8_t)(plen >> 8 * q);
    b->r32 = 0xEEEEEEEE;
    b->arr[0] = 0xEEEEEEEE;
    b->u8 = 0xEE;
    e = restore_rec(&b->rd.dev.brick, cut, s2);
    CHECK(e && strstr(e, "state ends early") && b->r32 == 0xEEEEEEEE && b->arr[0] == 0xEEEEEEEE
          && b->u8 == 0xEE && b->restored == 0, "truncated: the stream fails, the failed run "
          "writes nothing (%s)", e ? e : "");
    free(cut.p);
    free(good.p);

    /* The default layout. */
    da->a = 0xA1A2A3A4;
    da->ns = 0x5;
    da->both = 0xB0B1;
    da->h = 0xC0C1;
    da->q = 0x0102030405060708ull;
    da->idx = 0x7;
    da->inner = 0x99;
    rec dg = record_of(&da->rd.dev.brick, s), dw = record_by_hand(d_by_hand, da, s);
    CHECK(rec_eq(dg, dw), "default layout: NOSAVE, no storage, a duplicate and a window left "
          "out (%zu, %zu bytes)", dg.n, dw.n);
    CHECK(!restore_rec(&db->rd.dev.brick, dg, s2) && db->a == da->a && db->both == da->both
          && db->h == da->h && db->q == da->q && db->idx == da->idx && db->ns == 0
          && db->inner == 0, "default layout restored");
    free(dg.p);
    free(dw.p);
    tm_free(m);
    tm_free(m2);
}

/* An EXPECT inside a group counted in the device: read back through the stream's own calls. */
typedef struct edev {
    uam_reg_device rd;
    uint32_t r;
    uint32_t n;
    uint16_t cfg[4];
} edev;
static const uam_reg e_regs[] = {
    { .name = "R", .off = 0, .width = 4, UAM_REG_AT(edev, r), .wmask = ~0ull },
};
static const uam_save_item e_group[] = { { .kind = UAM_SAVE_EXPECT, .len = 2 } };
static const uam_save_item e_save[] = {
    { .kind = UAM_SAVE_REG, .reg = 0 },
    { UAM_SAVE_AT(UAM_SAVE_GROUP, edev, cfg), .count = UAM_SAVE_COUNT_AT,
      .count_at = offsetof(edev, n), .stride = 2, .items = e_group, .nitems = 1 },
};
static const uam_reg_table e_table = { .name = "esave", .regs = e_regs, .nregs = 1,
                                       .save = e_save, .nsave = 2 };
static const uam_device_ops e_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-expect", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void test_save_expect(void)
{
    uam_machine *m = machine(), *m2 = machine();
    edev *a = uam_reg_device_new(m, "e", sizeof(edev), &e_ops, &e_table);
    edev *b = uam_reg_device_new(m2, "e", sizeof(edev), &e_ops, &e_table);
    CHECK(a && b, "the expect devices");
    if (!a || !b) {
        tm_free(m);
        tm_free(m2);
        return;
    }
    tm_sealed(m);
    tm_sealed(m2);
    uam_sched *s = uam_clock_sched(uam_machine_clock(m)), *s2 = uam_clock_sched(uam_machine_clock(m2));
    a->r = 0x1234;
    a->n = b->n = 3;
    for (unsigned i = 0; i < 4; i++)
        a->cfg[i] = b->cfg[i] = (uint16_t)(10 + i);
    rec got = record_of(&a->rd.dev.brick, s);
    const char *e = restore_rec(&b->rd.dev.brick, got, s2);
    CHECK(!e && b->r == 0x1234, "dynamic EXPECT: matching configurations restore (%s)",
          e ? e : "ok");
    b->r = 0;
    b->cfg[1] = 7;
    e = restore_rec(&b->rd.dev.brick, got, s2);
    CHECK(e && strstr(e, "esave configuration is 11 in the snapshot but 7 in this machine"),
          "dynamic EXPECT: a mismatch fails the stream with its message (%s)", e ? e : "");
    free(got.p);
    tm_free(m);
    tm_free(m2);
}

/* ---- 11. a snapshot round trip ------------------------------------------------------ */

static void test_snapshot(void)
{
    uam_machine *m = machine();
    vdev *a = uam_reg_device_new(m, "v", sizeof(vdev), &v_ops, &v_table);
    ddev *d = uam_reg_device_new(m, "d", sizeof(ddev), &d_ops, &d_table);
    uam_timer_init(&a->t1, v_timer, a);
    uam_timer_init(&a->t2, v_timer, a);
    map(m, a, BASE, 0x100);
    map(m, d, BASE + 0x100, 0x100);
    tm_sealed(m);
    uam_sched *s = uam_clock_sched(uam_machine_clock(m));
    v_fill(a, s, 3);
    uam_timer_arm(s, &a->t2, 5000);
    d->a = 0x1234;
    d->h = 0x55;
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "a snapshot (%s)",
          uam_snapshot_error() ? uam_snapshot_error() : "");
    vdev keep = *a;
    v_fill(a, s, 4);
    a->dyn_n = keep.dyn_n;   /* a configuration count: not in the record */
    uam_timer_cancel(s, &a->t2);
    wr(m, BASE + 0x100, 4, LE, 0);
    wr(m, BASE + 0x110, 2, LE, 0);
    wr(m, BASE + 0x00, 4, LE, 0);
    CHECK(snap && uam_snapshot_restore(m, snap) == UAM_OK, "restored");
    CHECK(a->r32 == keep.r32 && !memcmp(a->arr, keep.arr, sizeof(keep.arr)) && a->q64 == keep.q64
          && a->u64 == keep.u64 && a->t1.armed && a->t1.when == keep.t1.when && a->t2.armed
          && a->t2.when == 5000 && !memcmp(a->chan, keep.chan, sizeof(keep.chan))
          && d->a == 0x1234 && d->h == 0x55, "every register as before, the timers at the same "
          "time");
    uam_snapshot_free(snap);
    tm_free(m);
}

/* ---- 12. a kept save ---------------------------------------------------------------- */

static void kept_save(uam_brick *b, uam_state_writer *w)
{
    const ddev *d = (const ddev *)uam_device_of(b);
    uam_state_put_u8(w, 0xEE);
    uam_state_put_u32(w, d->a);
}

static void kept_restore(uam_brick *b, uam_state_reader *r)
{
    ddev *d = (ddev *)uam_device_of(b);
    uam_state_get_u8(r);
    d->a = uam_state_get_u32(r);
}

static const uam_device_ops kept_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-kept", .reset = uam_regs_reset,
               .save = kept_save, .restore = kept_restore },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void kept_by_hand(uam_state_writer *w, void *ctx)
{
    uam_state_put_u8(w, 0xEE);
    uam_state_put_u32(w, ((const ddev *)ctx)->a);
}

static void test_kept(void)
{
    uam_machine *m = machine();
    ddev *d = uam_reg_device_new(m, "kept", sizeof(ddev), &kept_ops, &d_table);
    map(m, d, BASE, 0x100);
    tm_sealed(m);
    d->a = 0x4321;
    rec got = record_of(&d->rd.dev.brick, NULL), want = record_by_hand(kept_by_hand, d, NULL);
    CHECK(rec_eq(got, want), "a kept save writes its own bytes");
    d->h = 9;
    uam_machine_reset(m, 0);
    uint64_t v = 1;
    char nm[32];
    CHECK(d->h == 0 && uam_regs_peek(&d->rd.dev, 0, 4, &v) == UAM_OK && v == 0
          && uam_device_reg_name(&d->rd.dev, 0x10, false, nm, sizeof(nm))
          && !strcmp(nm, "H"), "reset, peek and names still from the table");
    free(got.p);
    free(want.p);
    tm_free(m);
}

/* ---- 13. refusals ------------------------------------------------------------------- */

typedef struct xdev { uam_reg_device rd; uint32_t a, b; uint64_t q; uint8_t s; } xdev;

static const uam_device_ops x_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-refuse", .flags = UAM_BRICK_STATELESS },
    .read = uam_regs_read, .write = uam_regs_write, .regs = uam_regs_view,
};

static uam_status x_r(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)rd; (void)r; (void)i;
    *v = 0;
    return UAM_OK;
}

static void x_cs(uam_reg_device *rd, uam_state_writer *w) { (void)rd; (void)w; }
static void x_cr(uam_reg_device *rd, uam_state_reader *r) { (void)rd; (void)r; }

static const uam_field x_bad0[] = { { "Z", 0, 0 } };
static const uam_field x_bad1[] = { { "F", 30, 4 } };
static const uam_reg x_inner_ok[] = { { .name = "I", .off = 0, .width = 4 } };
static const uam_reg x_inner_w2[] = { { .name = "I", .off = 0, .width = 2 } };
static const uam_reg x_inner_bad[] = { { .name = "I", .off = 0, .width = 4, .swidth = 3,
                                         .store = UAM_REG_INT } };
static const uam_reg_table x_win_ok = { .name = "in", .regs = x_inner_ok, .nregs = 1 };
static const uam_reg_table x_win_w2 = { .name = "in", .regs = x_inner_w2, .nregs = 1 };
static const uam_reg_table x_win_bad = { .name = "in", .regs = x_inner_bad, .nregs = 1 };
static const uam_reg x_inner_win[] = { { .name = "W", .off = 0, .width = 4,
                                         .flags = UAM_REG_WINDOW, .window = &x_win_ok,
                                         UAM_REG_INDEX_AT(xdev, s, 0xFF) } };
static const uam_reg_table x_win_win = { .name = "in", .regs = x_inner_win, .nregs = 1 };

typedef struct xcase {
    const char    *want;          /* the line after "[error] regs: " */
    uam_reg        regs[3];
    unsigned       nregs;
    uint16_t       tflags;
    uint8_t        unlisted;
    bool           other;
    const char    *tname;
    const uam_save_item *save;
    uint16_t       nsave;
    bool           noregs;
} xcase;

#define XREG(...) { __VA_ARGS__ }

static const uam_save_item x_s_unknown[] = { { .kind = 99 } };
static const uam_save_item x_s_reg9[] = { { .kind = UAM_SAVE_REG, .reg = 9 } };
static const uam_save_item x_s_regnone[] = { { .kind = UAM_SAVE_REG, .reg = 1 } };
static const uam_save_item x_s_bytes[] = { { .kind = UAM_SAVE_BYTES } };
static const uam_save_item x_s_expect[] = { { .kind = UAM_SAVE_EXPECT, .len = 8 } };
static const uam_save_item x_s_empty[] = { { .kind = UAM_SAVE_GROUP } };
static const uam_save_item x_s_g5[] = { { .kind = UAM_SAVE_U8 } };
static const uam_save_item x_s_g4[] = { { .kind = UAM_SAVE_GROUP, .items = x_s_g5, .nitems = 1 } };
static const uam_save_item x_s_g3[] = { { .kind = UAM_SAVE_GROUP, .items = x_s_g4, .nitems = 1 } };
static const uam_save_item x_s_g2[] = { { .kind = UAM_SAVE_GROUP, .items = x_s_g3, .nitems = 1 } };
static const uam_save_item x_s_g1[] = { { .kind = UAM_SAVE_GROUP, .items = x_s_g2, .nitems = 1 } };
static const uam_save_item x_s_deep[] = { { .kind = UAM_SAVE_GROUP, .items = x_s_g1, .nitems = 1 } };
static const uam_save_item x_s_nostride[] = { { .kind = UAM_SAVE_GROUP, .count = 2, .items = x_s_g5,
                                                .nitems = 1 } };
static const uam_save_item x_s_call1[] = { { .kind = UAM_SAVE_CALL, .save = x_cs } };
static const uam_save_item x_s_incall[] = { { .kind = UAM_SAVE_CALL, .save = x_cs,
                                              .restore = x_cr } };
static const uam_save_item x_s_callgrp[] = { { .kind = UAM_SAVE_GROUP, .items = x_s_incall,
                                               .nitems = 1 } };
static const uam_save_item x_s_fewer_in[] = { { .kind = UAM_SAVE_REG, .reg = 0 } };
static const uam_save_item x_s_fewer[] = { { .kind = UAM_SAVE_GROUP, .count = 2, .stride = 4,
                                             .items = x_s_fewer_in, .nitems = 1 } };

#define A4 .store = UAM_REG_INT, .at = offsetof(xdev, a)
#define CR "creating x (test-refuse): table t, "

static const xcase x_cases[] = {
    { .want = "creating x (test-refuse): table t: no registers",
      .noregs = true },
    { .want = "creating x (test-refuse): table: has no name",
      .regs = { XREG(.name = "A", .width = 4) },
      .nregs = 1,
      .tname = "" },
    { .want = CR "register 0: has no name",
      .regs = { XREG(.width = 4) },
      .nregs = 1 },
    { .want = CR "register 0 (A): width 3 is not 1, 2, 4 or 8",
      .regs = { XREG(.name = "A", .width = 3) },
      .nregs = 1 },
    { .want = CR "register 0 (A): storage width 3 is not 1, 2, 4 or 8",
      .regs = { XREG(.name = "A", .width = 1, A4, .swidth = 3) },
      .nregs = 1 },
    { .want = CR "register 0 (A): bits 8..39 lie outside its 4-byte storage",
      .regs = { XREG(.name = "A", .width = 4, A4, .swidth = 4, .slsb = 8) },
      .nregs = 1 },
    { .want = CR "register 0 (A): storage kind 3 is unknown",
      .regs = { XREG(.name = "A", .width = 4, .store = 3) },
      .nregs = 1 },
    { .want = CR "register 0 (A): storage at +0x100000000 runs past the device's 4096 bytes",
      .regs = { XREG(.name = "A", .width = 4, .store = UAM_REG_INT, .at = 1ull << 32) },
      .nregs = 1 },
    { .want = CR "register 1 (B): overlaps register 0 (A) at +0x2",
      .regs = { XREG(.name = "A", .width = 4), XREG(.name = "B", .off = 2, .width = 2) },
      .nregs = 2 },
    { .want = CR "register 1 (B): overlaps register 0 (A) at +0x8",
      .regs = { XREG(.name = "A", .width = 4, .count = 3, .stride = 8),
        XREG(.name = "B", .off = 6, .width = 4) },
      .nregs = 2 },
    { .want = CR "register 1 (B): can never be reached: register 0 (A) serves the same accesses before it",
      .regs = { XREG(.name = "A", .width = 4), XREG(.name = "B", .width = 4, .flags = UAM_REG_RD) },
      .nregs = 2 },
    { .want = CR "register 1 (B): can never be reached: register 0 (A) serves the same accesses before it",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_COND, UAM_REG_COND_AT(xdev, s, 1, 1)),
        XREG(.name = "B", .width = 4, .flags = UAM_REG_COND, UAM_REG_COND_AT(xdev, s, 1, 1)) },
      .nregs = 2 },
    { .want = CR "register 1 (B): alias names register 5, which does not exist",
      .regs = { XREG(.name = "A", .width = 4, A4), XREG(.name = "B", .off = 4, .width = 4,
                                                .flags = UAM_REG_ALIAS_SET, .alias = 5) },
      .nregs = 2 },
    { .want = CR "register 1 (B): alias names register 0 (A), which has no storage",
      .regs = { XREG(.name = "A", .width = 4), XREG(.name = "B", .off = 4, .width = 4,
                                            .flags = UAM_REG_ALIAS_SET, .alias = 0) },
      .nregs = 2 },
    { .want = CR "register 1 (B): alias has storage of its own",
      .regs = { XREG(.name = "A", .width = 4, A4), XREG(.name = "B", .off = 4, .width = 4, A4,
                                                .flags = UAM_REG_ALIAS_CLR, .alias = 0) },
      .nregs = 2 },
    { .want = CR "register 1 (B): alias has more than one alias flag",
      .regs = { XREG(.name = "A", .width = 4, A4),
        XREG(.name = "B", .off = 4, .width = 4,
             .flags = UAM_REG_ALIAS_CLR | UAM_REG_ALIAS_SET, .alias = 0) },
      .nregs = 2 },
    { .want = CR "register 0 (A): condition has no width",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_COND) },
      .nregs = 1 },
    { .want = CR "register 0 (A): condition is given without UAM_REG_COND",
      .regs = { XREG(.name = "A", .width = 4, UAM_REG_COND_AT(xdev, s, 1, 1)) },
      .nregs = 1 },
    { .want = CR "register 0 (A): condition width 3 is not 1, 2, 4 or 8",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_COND, .cond = { 0, 3, 1, 1 }) },
      .nregs = 1 },
    { .want = CR "register 0 (A): bank selector width 5 is not 1, 2, 4 or 8",
      .regs = { XREG(.name = "A", .width = 4, .count = 2, .flags = UAM_REG_BANK, .bank = { 0, 5, 1, 0 }) },
      .nregs = 1 },
    { .want = CR "register 0 (A): bank has 1 instances, fewer than 2",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_BANK, UAM_REG_BANK_AT(xdev, s, 1)) },
      .nregs = 1 },
    { .want = CR "register 0 (A): bank has a stride (4)",
      .regs = { XREG(.name = "A", .width = 4, .count = 2, .stride = 4, .flags = UAM_REG_BANK,
             UAM_REG_BANK_AT(xdev, s, 1)) },
      .nregs = 1 },
    { .want = CR "register 0 (A): window names no table",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_WINDOW, UAM_REG_INDEX_AT(xdev, s, 0xFF)) },
      .nregs = 1 },
    { .want = CR "register 0 (A): window index width 0 is not 1, 2, 4 or 8",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_WINDOW, .window = &x_win_ok) },
      .nregs = 1 },
    { .want = CR "register 0 (A): window table in's register 0 (I) is 2 bytes, not 4",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_WINDOW, .window = &x_win_w2,
             UAM_REG_INDEX_AT(xdev, s, 0xFF)) },
      .nregs = 1 },
    { .want = CR "register 0 (A): window table in's register 0 (W) is a window itself",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_WINDOW, .window = &x_win_win,
             UAM_REG_INDEX_AT(xdev, s, 0xFF)) },
      .nregs = 1 },
    { .want = "creating x (test-refuse): table t:in, register 0 (I): storage width 3 is not 1, 2, 4 or 8",
      .regs = { XREG(.name = "A", .width = 4, .flags = UAM_REG_WINDOW, .window = &x_win_bad,
             UAM_REG_INDEX_AT(xdev, s, 0xFF)) },
      .nregs = 1 },
    { .want = CR "register 0 (A): field 0 (Z) has no bits",
      .regs = { XREG(.name = "A", .width = 4, .fields = x_bad0, .nfields = 1) },
      .nregs = 1 },
    { .want = CR "register 0 (A): field 0 (F) lies outside the register's 4 bytes",
      .regs = { XREG(.name = "A", .width = 4, .fields = x_bad1, .nfields = 1) },
      .nregs = 1 },
    { .want = CR "register 0 (A): field list is missing (2 fields)",
      .regs = { XREG(.name = "A", .width = 4, .nfields = 2) },
      .nregs = 1 },
    { .want = CR "register 0 (A): count 65535 is reserved",
      .regs = { XREG(.name = "A", .width = 4, .count = 0xFFFF, .stride = 4) },
      .nregs = 1 },
    { .want = CR "register 0 (A): stride 2 is less than its width 4",
      .regs = { XREG(.name = "A", .width = 4, .count = 2, .stride = 2) },
      .nregs = 1 },
    { .want = "creating x (test-refuse): table t: is names-only (UAM_REGS_DESCRIBE) but the device's read "
      "op is the library's",
      .regs = { XREG(.name = "A", .width = 4) },
      .nregs = 1,
      .tflags = UAM_REGS_DESCRIBE },
    { .want = "creating x (test-refuse): table t: unlisted offsets go to the table's callbacks "
      "(UAM_REGS_OTHER) but other_read or other_write is missing",
      .regs = { XREG(.name = "A", .width = 4) },
      .nregs = 1,
      .unlisted = UAM_REGS_OTHER },
    { .want = "creating x (test-refuse): table t: unlisted offsets rule 7 is unknown",
      .regs = { XREG(.name = "A", .width = 4) },
      .nregs = 1,
      .unlisted = 7 },
    { .want = CR "save item 0: kind 99 is unknown",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_unknown,
      .nsave = 1 },
    { .want = CR "save item 0: names register 9, which does not exist",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_reg9,
      .nsave = 1 },
    { .want = CR "save item 0: names register 1 (B), which has no storage",
      .regs = { XREG(.name = "A", .width = 4, A4), XREG(.name = "B", .off = 4, .width = 4, .read = x_r) },
      .nregs = 2,
      .save = x_s_regnone,
      .nsave = 1 },
    { .want = CR "save item 0: has no length",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_bytes,
      .nsave = 1 },
    { .want = CR "save item 0: width 8 is not 1, 2 or 4",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_expect,
      .nsave = 1 },
    { .want = CR "save item 0: group has no items",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_empty,
      .nsave = 1 },
    { .want = CR "save item 0.0.0.0.0: groups nest deeper than 4",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_deep,
      .nsave = 1 },
    { .want = CR "save item 0: group repeats with stride 0",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_nostride,
      .nsave = 1 },
    { .want = CR "save item 0: needs both save and restore functions",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_call1,
      .nsave = 1 },
    { .want = CR "save item 0.0: a call cannot be in a group",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_callgrp,
      .nsave = 1 },
    { .want = CR "save item 0.0: register 0 (A) has 1 instances, fewer than the group's 2 repeats",
      .regs = { XREG(.name = "A", .width = 4, A4) },
      .nregs = 1,
      .save = x_s_fewer,
      .nsave = 1 },
};

static void test_refusals(void)
{
    uam_machine *m = machine();
    for (size_t k = 0; k < sizeof(x_cases) / sizeof(*x_cases); k++) {
        const xcase *c = &x_cases[k];
        uam_reg_table t = { .name = c->tname ? c->tname : "t", .regs = c->noregs ? NULL : c->regs,
                            .nregs = (uint16_t)c->nregs, .flags = c->tflags,
                            .unlisted = c->unlisted, .save = c->save, .nsave = c->nsave };
        cap_begin();
        void *d = uam_reg_device_new(m, "x", 4096, &x_ops, &t);
        const char *log = cap_end();
        char want[512];
        snprintf(want, sizeof(want), "[error] regs: %s\n", c->want);
        CHECK(!d && !uam_machine_find(m, "x") && !strcmp(log, want), "refusal %zu:\n  got  %s"
              "  want %s", k, log, want);
        xdev view;
        cap_begin();
        const uam_status st = uam_reg_device_init(&view.rd, &x_ops, "x", &t, NULL);
        log = cap_end();
        /* uam_reg_device_init knows no size: its storage bound is not checked. */
        if (strstr(c->want, "runs past")) {
            CHECK(st == UAM_OK, "init: no bound");
            uam_reg_device_fini(&view.rd);
        } else
            CHECK(st == UAM_ERR_INVALID && !strcmp(log, want), "init refusal %zu: %s", k, log);
    }
    tm_free(m);
}

/* ---- 14. equivalence with hand-written devices -------------------------------------- */

/* (a) A UART in miniature, as a table and as a switch: regs_mini_uart.h. */

/* (b) 4-byte registers with lanes, W1C, an array, write_masked. */
typedef struct mr {
    uam_reg_device rd;
    uint32_t ctrl, stat, arr[4];
} mr;

static const uam_reg mr_regs[] = {
    { .name = "CTRL", .off = 0x0, .width = 4, UAM_REG_AT(mr, ctrl), .wmask = 0xFFFF00FF },
    { .name = "STAT", .off = 0x4, .width = 4, UAM_REG_AT(mr, stat), .w1c = 0xFF },
    { .name = "ARR", .off = 0x10, .width = 4, .count = 4, .stride = 4, UAM_REG_ARRAY_AT(mr, arr),
      .wmask = ~0ull },
};
static const uam_reg_table mr_table = { .name = "mini-regs", .regs = mr_regs, .nregs = 3 };
static const uam_device_ops mr_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "mini-regs", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore },
    .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

static uam_status mrh_masked(uam_device *d, uint64_t off, unsigned size, uint64_t val,
                             uint64_t mask)
{
    (void)size;
    mr *r = (mr *)(void *)d;
    const uint32_t m = (uint32_t)mask, v = (uint32_t)val;
    switch (off) {
    case 0x0: r->ctrl = (r->ctrl & ~(0xFFFF00FFu & m)) | (v & 0xFFFF00FFu & m); break;
    case 0x4: r->stat &= ~(v & 0xFFu & m); break;
    case 0x10: case 0x14: case 0x18: case 0x1C:
        r->arr[(off - 0x10) / 4] = (r->arr[(off - 0x10) / 4] & ~m) | (v & m);
        break;
    default: break;
    }
    return UAM_OK;
}

static uam_status mrh_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    return mrh_masked(d, off, size, val, 0xFFFFFFFF);
}

static uam_status mrh_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const mr *r = (const mr *)(const void *)d;
    switch (off) {
    case 0x0: *val = r->ctrl; break;
    case 0x4: *val = r->stat; break;
    case 0x10: case 0x14: case 0x18: case 0x1C: *val = r->arr[(off - 0x10) / 4]; break;
    default: *val = 0; break;
    }
    return UAM_OK;
}

static void mrh_save(uam_brick *b, uam_state_writer *w)
{
    const mr *r = (const mr *)(const void *)uam_device_of(b);
    uam_state_put_u32(w, r->ctrl);
    uam_state_put_u32(w, r->stat);
    for (unsigned i = 0; i < 4; i++)
        uam_state_put_u32(w, r->arr[i]);
}

static void mrh_restore(uam_brick *b, uam_state_reader *rr)
{
    mr *r = (mr *)(void *)uam_device_of(b);
    r->ctrl = uam_state_get_u32(rr);
    r->stat = uam_state_get_u32(rr);
    for (unsigned i = 0; i < 4; i++)
        r->arr[i] = uam_state_get_u32(rr);
}

static void mrh_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mr *r = (mr *)(void *)uam_device_of(b);
    r->ctrl = r->stat = 0;
    memset(r->arr, 0, sizeof(r->arr));
}

static const uam_device_ops mrh_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "mini-regs-hand", .reset = mrh_reset,
               .save = mrh_save, .restore = mrh_restore },
    .impl_min = 4, .impl_max = 4,
    .read = mrh_read, .write = mrh_write, .write_masked = mrh_masked,
};

typedef struct eqrun {
    uam_machine *m;
    uint64_t     ta, ha, size;
    uam_brick   *tb, *hb;
    uam_signal  *tl, *hl;
    int          diffs;
} eqrun;

static void eq_compare_state(eqrun *e, const char *what)
{
    rec a = record_of(e->tb, NULL), b = record_of(e->hb, NULL);
    CHECK(rec_eq(a, b), "%s: the records agree", what);
    if (e->tl)
        CHECK(e->tl->level == e->hl->level, "%s: the lines agree", what);
    free(a.p);
    free(b.p);
}

static void eq_script(eqrun *e, const char *what, void (*between)(eqrun *, unsigned))
{
    static const uint64_t pats[] = { 0, ~0ull, 0x5555555555555555ull, 0xAAAAAAAAAAAAAAAAull };
    for (unsigned g = 0; g < 4; g++) {
        if (between)
            between(e, g);
        for (unsigned order = 0; order < 2; order++)
            for (unsigned size = 1; size <= 8; size *= 2)
                for (uint64_t off = 0; off + size <= e->size; off++) {
                    const unsigned o = order ? BE : LE;
                    const uam_status s1 = wr(e->m, e->ta + off, size, o, pats[g]);
                    const uam_status s2 = wr(e->m, e->ha + off, size, o, pats[g]);
                    uint64_t v1 = 0, v2 = 0;
                    const uam_status r1 = rd(e->m, e->ta + off, size, o, &v1);
                    const uam_status r2 = rd(e->m, e->ha + off, size, o, &v2);
                    if (s1 != s2 || r1 != r2 || v1 != v2 || (e->tl && e->tl->level != e->hl->level)) {
                        if (e->diffs++ < 8)
                            CHECK(0, "%s: group %u %s %u at +%#llx: write %d/%d, read %d/%d "
                                  "%#llx/%#llx", what, g, order ? "BE" : "LE", size,
                                  (unsigned long long)off, s1, s2, r1, r2,
                                  (unsigned long long)v1, (unsigned long long)v2);
                    }
                }
        eq_compare_state(e, what);
    }
}

static mu *eq_mu_t, *eq_mu_h;

static void eq_mu_feed(eqrun *e, unsigned g)
{
    (void)e;
    for (unsigned k = 0; k < 3 + g; k++) {
        mu_push(eq_mu_t, (uint8_t)(0x30 + g * 8 + k));
        mu_push(eq_mu_h, (uint8_t)(0x30 + g * 8 + k));
    }
}

static void test_equivalence(void)
{
    for (unsigned variant = 0; variant < 4; variant++) {
        const bool be = variant & 1;
        const unsigned shift = variant & 2 ? 2 : 0;
        uam_machine *m = machine();
        mu *t = uam_reg_device_new(m, "ut", sizeof(mu), be ? &mt_ops_be : &mt_ops_le, &mt_table);
        mu *h = uam_device_new(m, "uh", sizeof(mu), be ? &mh_ops_be : &mh_ops_le);
        if (!t || !h) {
            CHECK(0, "the UART pair");
            tm_free(m);
            return;
        }
        uam_reg_device_set_slots(&t->rd, shift);
        h->shift = shift;
        uam_line_out(&t->rd.dev.brick, "irq", &t->irq);
        uam_line_out(&h->rd.dev.brick, "irq", &h->irq);
        const uint64_t size = 8u << shift;
        map(m, t, BASE, size);
        map(m, h, BASE + 0x1000, size);
        tm_sealed(m);
        eqrun e = { .m = m, .ta = BASE, .ha = BASE + 0x1000, .size = size, .tb = &t->rd.dev.brick,
                    .hb = &h->rd.dev.brick, .tl = &t->irq, .hl = &h->irq };
        eq_mu_t = t;
        eq_mu_h = h;
        char what[64];
        snprintf(what, sizeof(what), "uart %s shift %u", be ? "BE" : "LE", shift);
        /* The divisor latch and interrupts on, then the script. */
        wr(m, BASE + (3u << shift) + (be && shift ? 3 : 0), 1, LE, 0x83);
        wr(m, BASE + 0x1000 + (3u << shift) + (be && shift ? 3 : 0), 1, LE, 0x83);
        eq_script(&e, what, eq_mu_feed);
        tm_free(m);
    }
    uam_machine *m = machine();
    mr *t = uam_reg_device_new(m, "rt", sizeof(mr), &mr_ops, &mr_table);
    mr *h = uam_device_new(m, "rh", sizeof(mr), &mrh_ops);
    map(m, t, BASE, 0x20);
    map(m, h, BASE + 0x1000, 0x20);
    tm_sealed(m);
    eqrun e = { .m = m, .ta = BASE, .ha = BASE + 0x1000, .size = 0x20, .tb = &t->rd.dev.brick,
                .hb = &h->rd.dev.brick };
    t->stat = h->stat = 0xFFFF;
    eq_script(&e, "lanes", NULL);
    tm_free(m);
}

/* ---- 15. the tools' side: names, the listing, the trace, the monitor, a debugger ---- */

typedef struct tdev {
    uam_reg_device rd;
    uint8_t  lsr, lcr, dll, idx, sel;
    uint32_t prio[300], bk[2], ctrl;
    uint64_t rte[2];
    int      side;
} tdev;

static uam_status t_side(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    (void)r; (void)i;
    *v = (uint64_t)((tdev *)rd)->side++;
    return UAM_OK;
}

static uam_status t_ignore(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                           uint64_t val, uint64_t mask)
{
    (void)rd; (void)r; (void)i; (void)old; (void)val; (void)mask;
    return UAM_OK;
}

static uam_status t_fail(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                         uint64_t val, uint64_t mask)
{
    (void)rd; (void)r; (void)i; (void)old; (void)val; (void)mask;
    return UAM_ERR_FAULT;
}

static const uam_field t_lsr_fields[] = { { "DR", 0, 1 }, { "THRE", 5, 1 }, { "TEMT", 6, 1 } };
static const uam_reg t_io_regs[] = {
    { .name = "RTE.lo", .off = 0x10, .width = 4, .count = 2, .stride = 2,
      UAM_REG_ARRAY_AT(tdev, rte), .wmask = ~0ull },
    { .name = "RTE.hi", .off = 0x11, .width = 4, .count = 2, .stride = 2,
      UAM_REG_ARRAY_AT(tdev, rte), .slsb = 32, .wmask = ~0ull },
};
static const uam_reg_table t_io = { .name = "io", .regs = t_io_regs, .nregs = 2 };
static const uam_reg t_regs[] = {
    { .name = "DLL", .off = 0x0, .width = 1, .flags = UAM_REG_COND, UAM_REG_AT(tdev, dll),
      UAM_REG_COND_AT(tdev, lcr, 0x80, 0x80), .wmask = 0xFF },
    { .name = "RBR", .off = 0x0, .width = 1, .flags = UAM_REG_RD, .read = t_side },
    { .name = "THR", .off = 0x0, .width = 1, .flags = UAM_REG_WR, .write = t_ignore },
    { .name = "LCR", .off = 0x3, .width = 1, UAM_REG_AT(tdev, lcr), .wmask = 0xFF },
    { .name = "LSR", .off = 0x5, .width = 1, UAM_REG_AT(tdev, lsr), .fields = t_lsr_fields,
      .nfields = 3 },
    { .name = "PRIO", .off = 0x10, .width = 4, .count = 300, .stride = 4,
      UAM_REG_ARRAY_AT(tdev, prio), .wmask = ~0ull },
    { .name = "IDX", .off = 0x500, .width = 1, UAM_REG_AT(tdev, idx), .wmask = 0xFF },
    { .name = "IOWIN", .off = 0x504, .width = 4, .flags = UAM_REG_WINDOW, .window = &t_io,
      UAM_REG_INDEX_AT(tdev, idx, 0xFF) },
    { .name = "SEL", .off = 0x510, .width = 1, UAM_REG_AT(tdev, sel), .wmask = 0xFF },
    { .name = "BK", .off = 0x514, .width = 4, .count = 2, .flags = UAM_REG_BANK,
      UAM_REG_BANK_AT(tdev, sel, 0xFF), UAM_REG_ARRAY_AT(tdev, bk), .wmask = ~0ull },
    { .name = "CTRL", .off = 0x520, .width = 4, UAM_REG_AT(tdev, ctrl), .wmask = ~0ull },
    { .name = "BAD", .off = 0x524, .width = 4, .write = t_fail },
};
static const uam_reg_table t_table = { .name = "tools", .regs = t_regs, .nregs = 12 };
static const uam_device_ops t_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-tools", .flags = UAM_BRICK_STATELESS,
               .describe = uam_regs_describe },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

static void t_own_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    (void)b;
    line(ctx, "own description");
}

static const uam_reg t_small_regs[] = {
    { .name = "ONLY", .off = 0x0, .width = 4, .reset = 0x5 },
};
static const uam_reg_table t_small = { .name = "small", .regs = t_small_regs, .nregs = 1 };
static const uam_device_ops t_own_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-own", .flags = UAM_BRICK_STATELESS,
               .describe = t_own_describe },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

/* A hand-written device: no regs op. */
static uam_status th_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0x22;
    return UAM_OK;
}

static uam_status th_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static const uam_device_ops th_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-hand", .flags = UAM_BRICK_STATELESS },
    .read = th_read, .write = th_write, .peek = th_read,
};

typedef struct lines { char l[400][96]; unsigned n; } lines;

static void collect(void *ctx, const char *text)
{
    lines *ls = ctx;
    if (ls->n < 400)
        snprintf(ls->l[ls->n], sizeof(ls->l[0]), "%s", text);
    ls->n++;
}

typedef struct each_ctx { unsigned n; uint64_t prio299, rte_hi1, bk1; } each_ctx;

static void each_fn(void *ctx, const uam_reg *r, unsigned i, uint64_t off)
{
    each_ctx *e = ctx;
    e->n++;
    if (!strcmp(r->name, "PRIO") && i == 299)
        e->prio299 = off;
    if (!strcmp(r->name, "RTE.hi") && i == 1)
        e->rte_hi1 = off;
    if (!strcmp(r->name, "BK") && i == 1)
        e->bk1 = off;
}

static char *read_all(FILE *f)
{
    fflush(f);
    long n = ftell(f);
    rewind(f);
    char *buf = calloc(1, (size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n)
        buf[0] = 0;
    return buf;
}

static char *mon(uam_monitor *mo, const char *cmd)
{
    char *out = NULL;
    uam_monitor_execute(mo, cmd, &out);
    return out;
}

static void test_tools(void)
{
    uam_machine *m = machine();
    tdev *t = uam_reg_device_new(m, "dev", sizeof(tdev), &t_ops, &t_table);
    tdev *o = uam_reg_device_new(m, "own", sizeof(tdev), &t_own_ops, &t_small);
    uam_device *h = uam_device_new(m, "devb", sizeof(uam_device), &th_ops);
    sdev *sl = uam_reg_device_new(m, "slots", sizeof(sdev), &s_ops_le, &s_table);
    sdev *sb = uam_reg_device_new(m, "slots-be", sizeof(sdev), &s_ops_be, &s_table);
    if (!t || !o || !h || !sl || !sb) {
        CHECK(0, "the tools' devices");
        tm_free(m);
        return;
    }
    uam_reg_device_set_slots(&sl->rd, 2);
    uam_reg_device_set_slots(&sb->rd, 2);
    map(m, t, BASE, 0x1000);
    map(m, h, BASE + 0x1000, 0x10);
    map(m, o, BASE + 0x2000, 0x10);
    map(m, sl, BASE + 0x3000, 0x10);
    map(m, sb, BASE + 0x4000, 0x10);
    tm_sealed(m);
    t->lsr = 0x60;
    t->dll = 0x0C;
    t->prio[3] = 1;
    t->idx = 0x10;
    t->rte[0] = 0x0000000200010000ull;
    t->sel = 1;
    t->bk[0] = 0xA;
    t->bk[1] = 0xB;

    /* The listing. */
    static lines ls;
    memset(&ls, 0, sizeof(ls));
    uam_regs_describe(&t->rd.dev.brick, collect, &ls);
    static const struct { unsigned k; const char *want; } wl[] = {
        { 0, "+0x000 DLL = 0x0c (inactive)" },
        { 1, "+0x000 RBR (read has side effects)" },
        { 2, "+0x000 THR (write-only)" },
        { 3, "+0x003 LCR = 0x00" },
        { 4, "+0x005 LSR = 0x60  DR=0x0 THRE=0x1 TEMT=0x1" },
        { 5, "+0x010 PRIO[0] = 0x00000000" },
        { 8, "+0x01c PRIO[3] = 0x00000001" },
        { 260, "+0x40c PRIO[255] = 0x00000000" },
        { 261, "+0x410 PRIO[256..299] (44 more not shown)" },
        { 262, "+0x500 IDX = 0x10" },
        { 263, "+0x504 IOWIN = 0x00010000" },
        { 264, "+0x504 IOWIN:RTE[0].lo = 0x00010000" },
        { 265, "+0x504 IOWIN:RTE[1].lo = 0x00000000" },
        { 266, "+0x504 IOWIN:RTE[0].hi = 0x00000002" },
        { 267, "+0x504 IOWIN:RTE[1].hi = 0x00000000" },
        { 268, "+0x510 SEL = 0x01" },
        { 269, "+0x514 BK[0] = 0x0000000a" },
        { 270, "+0x514 BK[1] = 0x0000000b" },
        { 271, "+0x520 CTRL = 0x00000000" },
        { 272, "+0x524 BAD = 0x00000000" },
    };
    CHECK(ls.n == 273, "the listing has %u lines", ls.n);
    for (unsigned k = 0; k < sizeof(wl) / sizeof(*wl); k++)
        CHECK(!strcmp(ls.l[wl[k].k], wl[k].want), "listing line %u: '%s', want '%s'", wl[k].k,
              ls.l[wl[k].k], wl[k].want);
    CHECK(t->side == 0, "the listing reads nothing with side effects");
    lines ls2;
    memset(&ls2, 0, sizeof(ls2));
    uam_device_reg_lines(h, collect, &ls2);
    CHECK(ls2.n == 0, "no listing for a device without the op");
    each_ctx ec = { 0 };
    uam_device_reg_each(&t->rd.dev, each_fn, &ec);
    CHECK(ec.n == 1 + 1 + 1 + 1 + 1 + 300 + 1 + 1 + 4 + 1 + 2 + 1 + 1 && ec.prio299 == 0x4BC
          && ec.rte_hi1 == 0x504 && ec.bk1 == 0x514, "reg_each: every instance, a window's inner "
          "registers at its offset (%u)", ec.n);

    /* Names. */
    char nm[64];
    const char *n;
    n = uam_device_reg_name(&t->rd.dev, 5, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "LSR"), "name: plain");
    n = uam_device_reg_name(&t->rd.dev, 0x1E, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "PRIO[3]"), "name: array");
    n = uam_device_reg_name(&t->rd.dev, 0x514, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "BK[1]"), "name: bank");
    t->idx = 0x13;
    n = uam_device_reg_name(&t->rd.dev, 0x504, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "IOWIN:RTE[1].hi"), "name: window (%s)", n ? n : "NULL");
    t->idx = 0x10;
    n = uam_device_reg_name(&t->rd.dev, 0, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "RBR"), "name: overlay off");
    t->lcr = 0x80;
    n = uam_device_reg_name(&t->rd.dev, 0, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "DLL"), "name: overlay switched");
    t->lcr = 0;
    n = uam_device_reg_name(&t->rd.dev, 0, true, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "THR"), "name: the other direction");
    n = uam_device_reg_name(&sl->rd.dev, 8, false, nm, sizeof(nm));
    CHECK(n && !strcmp(n, "S2"), "name: a slot");
    CHECK(!uam_device_reg_name(&sl->rd.dev, 9, false, nm, sizeof(nm)),
          "name: a slot's other lane (little-endian)");
    for (unsigned at = 0; at < 4; at++) {
        /* Big-endian: the lanes an access ending at the slot's last byte starts at. */
        n = uam_device_reg_name(&sb->rd.dev, 8 + at, false, nm, sizeof(nm));
        CHECK(at == 1 ? !n : n && !strcmp(n, "S2"), "name: a big-endian slot at +%u", at);
    }
    strcpy(nm, "untouched");
    CHECK(!uam_device_reg_name(&t->rd.dev, 0x4F0, false, nm, sizeof(nm))
          && !strcmp(nm, "untouched"), "name: unlisted");
    CHECK(!uam_device_reg_name(h, 0, false, nm, sizeof(nm)), "name: a device without the op");

    /* The trace. */
    FILE *out = tmpfile();
    static rtrace rt;
    memset(&rt, 0, sizeof(rt));
    rt.flags = RT_MMIO | RT_MMIO_SUM;
    CHECK(rtrace_place(&rt, m, NULL, out), "the runner's trace");
    wr(m, BASE + 0x520, 4, LE, 0x11);
    wr(m, BASE + 0x524, 4, LE, 0x1);
    wr(m, BASE + 0x1000, 4, LE, 0x22);
    rdv(m, BASE + 0x1000, 4, LE);
    rdv(m, BASE + 0x0, 1, LE);
    wr(m, BASE + 0x0, 1, LE, 0x41);
    rdv(m, BASE + 0x5, 1, LE);
    rtrace_finish(&rt);
    rtrace_remove(&rt);
    char *text = read_all(out);
    fclose(out);
    CHECK(text && strstr(text, "mmio: w 4 0x10000520 dev+0x520 = 0x00000011 reg=CTRL\n"),
          "trace: a table device's line names its register");
    CHECK(text && strstr(text, "mmio: w 4 0x10000524 dev+0x524 = 0x00000001 (access fault) reg=BAD\n"),
          "trace: after the status");
    CHECK(text && strstr(text, "mmio: w 4 0x10001000 devb+0x0 = 0x00000022\n")
          && strstr(text, "mmio: r 4 0x10001000 devb+0x0 = 0x00000022\n"),
          "trace: a hand-written device's line as before");
    CHECK(text && strstr(text, "mmio: r 1 0x10000000 dev+0x0 = 0x00 reg=RBR\n")
          && strstr(text, "mmio: w 1 0x10000000 dev+0x0 = 0x41 reg=THR\n"),
          "trace: a direction pair");
    CHECK(text && strstr(text, "mmio:   0x10000520 dev+0x520: 0 reads, 1 writes (last 0x11), "
                         "first pc=0x0 reg=CTRL\n"), "summary: reg=NAME at the end");
    CHECK(text && strstr(text, "mmio:   0x10000000 dev+0x0: 1 reads (always 0x0), 1 writes "
                         "(last 0x41), first pc=0x0 reg=RBR/THR\n"), "summary: a pair");
    CHECK(text && strstr(text, "mmio:   0x10001000 devb+0x0: 1 reads (always 0x22), 1 writes "
                         "(last 0x22), first pc=0x0\n"), "summary: a hand-written device as "
          "before");
    if (n_failed && text)
        fprintf(stderr, "%s", text);
    free(text);

    /* The monitor. */
    uam_host *host = uam_host_create();
    uam_monitor *mo = host ? uam_monitor_create(m, host, NULL) : NULL;
    CHECK(mo != NULL, "a monitor");
    if (mo) {
        char *b1 = mon(mo, "bricks dev"), *b2 = mon(mo, "bricks devb");
        CHECK(b1 && !strcmp(b1, "device test-tools dev regions=1 peek regs describe\n"),
              "bricks: a table device (%s)", b1 ? b1 : "");
        CHECK(b2 && !strcmp(b2, "device test-hand devb regions=1 peek\n"),
              "bricks: a hand-written one (%s)", b2 ? b2 : "");
        char *d1 = mon(mo, "dev dev"), *d2 = mon(mo, "dev own"), *d3 = mon(mo, "dev devb");
        const char *dll = d1 ? strstr(d1, "+0x000 DLL") : NULL;
        CHECK(d1 && strstr(d1, "region dev 0x10000000+0x1000 prio 0\n+0x000 DLL = 0x0c (inactive)\n")
              && dll && !strstr(dll + 1, "+0x000 DLL")
              && strstr(d1, "+0x524 BAD = 0x00000000\ntype: test-tools\n"),
              "dev: the regions, then the listing once (%s)", d1 ? d1 : "");
        CHECK(d2 && strstr(d2, "region own 0x10002000+0x10 prio 0\nown description\n"
                           "+0x000 ONLY = 0x00000005\n"), "dev: an own description, then the "
              "listing (%s)", d2 ? d2 : "");
        CHECK(d3 && strstr(d3, "region devb 0x10001000+0x10 prio 0\n+0x000 0x00000022\n")
              && !strstr(d3, " reg"), "dev: a hand-written device's raw dump (%s)", d3 ? d3 : "");
        free(b1);
        free(b2);
        free(d1);
        free(d2);
        free(d3);
        uam_monitor_destroy(mo);
    }
    uam_host_destroy(host);

    /* A debugger's refusal names the register. */
    char why[256] = "";
    uint8_t byte;
    CHECK(uam_debug_read(uam_machine_hart(m, 0), BASE, true, &byte, 1, why, sizeof(why)) == 0
          && !strcmp(why, "physical 0x10000000 is register RBR of device region 'dev' "
                     "(test-tools), whose read has side effects"), "debug: %s", why);
    CHECK(uam_debug_read(uam_machine_hart(m, 0), BASE + 5, true, &byte, 1, why, sizeof(why)) == 1
          && byte == 0x60, "debug: a plain register reads");
    tm_free(m);
}

/* ---- 16. the fast paths and the engine agree --------------------------------------- */

/* Every chain shape the fast paths resolve, one longer than they take, and chains with a
 * member they leave to the engine (a bank, a window, an alias, read-to-clear, failing
 * callbacks). Two devices of one table: F accessed through the library's read and write
 * ops (the fast paths where they apply), E through uam_regs_access (always the engine).
 * Every access is compared: status, value, the callbacks' calls in order with what they
 * were given, `after`, unlisted callbacks, and every stored byte. */
typedef struct cdev {
    uam_reg_device rd;
    uint8_t  sel8, bsel, widx, pad;
    uint16_t sel16;
    uint32_t sel32;
    uint64_t sel64;
    uint32_t a, c, d, k[5], s1, bk[2], pl, plw, pl2, rc1, pl3, fl, pl4, tgt, in[2];
    uint64_t b, e;
    uint32_t counter;
    /* not state: what the callbacks saw */
    unsigned nlog;
    char     log[512];
} cdev;

#define CD_STATE_AT offsetof(cdev, sel8)
#define CD_STATE_END offsetof(cdev, nlog)

static void cd_log(uam_reg_device *rd, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static void cd_log(uam_reg_device *rd, const char *fmt, ...)
{
    cdev *c = (cdev *)rd;
    va_list ap;
    va_start(ap, fmt);
    if (c->nlog < sizeof(c->log))
        c->nlog += (unsigned)vsnprintf(c->log + c->nlog, sizeof(c->log) - c->nlog, fmt, ap);
    va_end(ap);
}

static uam_status cd_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    cdev *c = (cdev *)rd;
    *v = 0xA5A5A5A500000000ull | (uint64_t)(c->counter += 0x1011);
    cd_log(rd, "r %s[%u] size %u; ", r->name, i, uam_regs_access_size(rd));
    return UAM_OK;
}

/* A pure read: changes nothing. */
static uam_status cd_pure(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    *v = ((cdev *)rd)->a ^ 0x0F0F0F0Fu;
    cd_log(rd, "p %s[%u]; ", r->name, i);
    return UAM_OK;
}

static uam_status cd_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                           uint64_t val, uint64_t mask)
{
    ((cdev *)rd)->counter ^= (uint32_t)val;
    cd_log(rd, "w %s[%u] old %#llx val %#llx mask %#llx size %u; ", r->name, i,
           (unsigned long long)old, (unsigned long long)val, (unsigned long long)mask,
           uam_regs_access_size(rd));
    return UAM_OK;
}

static uam_status cd_fail_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *v)
{
    *v = 0x77;
    cd_log(rd, "fr %s[%u]; ", r->name, i);
    return UAM_ERR_FAULT;
}

static uam_status cd_fail_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                                uint64_t val, uint64_t mask)
{
    cd_log(rd, "fw %s[%u] old %#llx val %#llx mask %#llx; ", r->name, i,
           (unsigned long long)old, (unsigned long long)val, (unsigned long long)mask);
    return UAM_ERR_FAULT;
}

static uam_status cd_oread(uam_reg_device *rd, const uam_reg *r, unsigned off, uint64_t *v)
{
    (void)r;
    *v = 0x6600 + off;
    cd_log(rd, "or %u; ", off);
    return UAM_OK;
}

static uam_status cd_owrite(uam_reg_device *rd, const uam_reg *r, unsigned off, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)old;
    cd_log(rd, "ow %u %#llx %#llx; ", off, (unsigned long long)val, (unsigned long long)mask);
    return UAM_OK;
}

static void cd_after(uam_reg_device *rd, bool write)
{
    cd_log(rd, "after %d; ", write);
}

static const uam_reg cd_inner[] = {
    { .name = "IN0", .off = 0, .width = 4, UAM_REG_AT(cdev, in[0]), .wmask = ~0ull },
    { .name = "IN1", .off = 1, .width = 4, UAM_REG_AT(cdev, in[1]), .wmask = 0xFF00FF00,
      .write = cd_write },
};
static const uam_reg_table cd_win = { .name = "cd-inner", .regs = cd_inner, .nregs = 2 };

#define CD_COND8(m, v) .cond = { offsetof(cdev, sel8), 1, (m), (v) }

static const uam_reg cd_regs[] = {
    /* 0x00: a direction pair */
    { .name = "RX", .off = 0x00, .width = 4, .flags = UAM_REG_RD, .read = cd_read },
    { .name = "TX", .off = 0x00, .width = 4, .flags = UAM_REG_WR, .write = cd_write },
    /* 0x04: an overlay over a direction pair (the 16550's offset 0) */
    { .name = "OVA", .off = 0x04, .width = 4, .flags = UAM_REG_COND, CD_COND8(0x01, 0x01),
      UAM_REG_AT(cdev, a), .wmask = 0x00FFFFFF, .w1c = 0xFF000000, .reset = 0x11223344 },
    { .name = "RD2", .off = 0x04, .width = 4, .flags = UAM_REG_RD, .store = UAM_REG_INT,
      .at = offsetof(cdev, b), .swidth = 8, .slsb = 16 },
    { .name = "WR2", .off = 0x04, .width = 4, .flags = UAM_REG_WR, UAM_REG_AT(cdev, c),
      .wmask = 0x00FFFFFF, .w1s = 0x80000000, .write = cd_write },
    /* 0x08: four, an overlay of each direction over a pair; 16- and 32-bit conditions */
    { .name = "C1", .off = 0x08, .width = 4, .flags = UAM_REG_COND | UAM_REG_RD,
      .cond = { offsetof(cdev, sel16), 2, 0x0303, 0x0101 }, UAM_REG_AT(cdev, a) },
    { .name = "C2", .off = 0x08, .width = 4, .flags = UAM_REG_COND | UAM_REG_WR,
      .cond = { offsetof(cdev, sel32), 4, 0x03030303, 0x02020202 }, UAM_REG_AT(cdev, d),
      .wmask = ~0ull, .write = cd_write },
    { .name = "PR", .off = 0x08, .width = 4, .flags = UAM_REG_RD | UAM_REG_PURE,
      .read = cd_pure },
    { .name = "PW", .off = 0x08, .width = 4, .flags = UAM_REG_WR, .store = UAM_REG_INT,
      .at = offsetof(cdev, e), .swidth = 8, .slsb = 32, .wmask = 0xFFFF0FFF },
    /* 0x0C: five, one longer than the fast paths take; 64-bit conditions */
    { .name = "K1", .off = 0x0C, .width = 4, .flags = UAM_REG_COND,
      .cond = { offsetof(cdev, sel64), 8, 0xFF, 1 }, UAM_REG_AT(cdev, k[0]), .wmask = ~0ull },
    { .name = "K2", .off = 0x0C, .width = 4, .flags = UAM_REG_COND,
      .cond = { offsetof(cdev, sel64), 8, 0xFF, 2 }, UAM_REG_AT(cdev, k[1]), .wmask = ~0ull },
    { .name = "K3", .off = 0x0C, .width = 4, .flags = UAM_REG_COND,
      .cond = { offsetof(cdev, sel64), 8, 0xFF, 3 }, UAM_REG_AT(cdev, k[2]), .wmask = ~0ull },
    { .name = "K4", .off = 0x0C, .width = 4, .flags = UAM_REG_COND,
      .cond = { offsetof(cdev, sel64), 8, 0xFF, 4 }, UAM_REG_AT(cdev, k[3]), .wmask = ~0ull },
    { .name = "K5", .off = 0x0C, .width = 4, UAM_REG_AT(cdev, k[4]), .wmask = ~0ull,
      .write = cd_write },
    /* 0x10: a condition alone (false: unlisted) */
    { .name = "S1", .off = 0x10, .width = 4, .flags = UAM_REG_COND,
      .cond = { offsetof(cdev, sel64), 8, 0x0400000000000004ull, 0x0400000000000004ull },
      UAM_REG_AT(cdev, s1), .wmask = ~0ull, .read = cd_read },
    /* 0x14: a bank in a chain (its selector 2 or 3: out of bounds, unlisted) */
    { .name = "BK", .off = 0x14, .width = 4, .count = 2, .flags = UAM_REG_COND | UAM_REG_BANK,
      CD_COND8(0x08, 0x08), UAM_REG_BANK_AT(cdev, bsel, 0x03), UAM_REG_ARRAY_AT(cdev, bk),
      .wmask = ~0ull, .write = cd_write },
    { .name = "PL", .off = 0x14, .width = 4, UAM_REG_AT(cdev, pl), .wmask = ~0ull },
    /* 0x18: an alias in a chain (writes only) */
    { .name = "AL", .off = 0x18, .width = 4, .flags = UAM_REG_COND | UAM_REG_WR | UAM_REG_ALIAS_SET,
      CD_COND8(0x10, 0x10), .alias = 25, .write = cd_write },
    { .name = "PLW", .off = 0x18, .width = 4, UAM_REG_AT(cdev, plw), .wmask = 0x0FFFFFFF,
      .write = cd_write },
    /* 0x1C: a window in a chain (index 2 or 3: unlisted) */
    { .name = "WI", .off = 0x1C, .width = 4, .flags = UAM_REG_COND | UAM_REG_WINDOW,
      CD_COND8(0x20, 0x20), .window = &cd_win, UAM_REG_INDEX_AT(cdev, widx, 0x03) },
    { .name = "PL2", .off = 0x1C, .width = 4, UAM_REG_AT(cdev, pl2), .wmask = ~0ull,
      .read = cd_read },
    /* 0x20: read-to-clear in a chain (the engine reads it; a write is the fast path's) */
    { .name = "RC1", .off = 0x20, .width = 4, .flags = UAM_REG_COND, CD_COND8(0x40, 0x40),
      UAM_REG_AT(cdev, rc1), .wmask = ~0ull, .rc = 0x0F0F },
    { .name = "PL3", .off = 0x20, .width = 4, UAM_REG_AT(cdev, pl3), .wmask = ~0ull },
    /* 0x24: callbacks that fail, in a chain */
    { .name = "FL", .off = 0x24, .width = 4, .flags = UAM_REG_COND, CD_COND8(0x80, 0x80),
      UAM_REG_AT(cdev, fl), .wmask = ~0ull, .read = cd_fail_read, .write = cd_fail_write },
    { .name = "PL4", .off = 0x24, .width = 4, UAM_REG_AT(cdev, pl4), .wmask = ~0ull },
    /* 0x28: an entry alone (the inline path), the alias's target */
    { .name = "TGT", .off = 0x28, .width = 4, UAM_REG_AT(cdev, tgt), .wmask = 0xFFFF },
};
#define CD_NREGS (sizeof(cd_regs) / sizeof(cd_regs[0]))
#define CD_SPAN 0x2Cu

static const uam_reg_table cd_lanes = {
    .name = "chains", .regs = cd_regs, .nregs = CD_NREGS, .after = cd_after,
    .unlisted = UAM_REGS_OTHER, .other_read = cd_oread, .other_write = cd_owrite };
static const uam_reg_table cd_whole = {
    .name = "chains", .regs = cd_regs, .nregs = CD_NREGS, .after = cd_after,
    .flags = UAM_REGS_WHOLE, .unlisted = UAM_REGS_OTHER, .other_read = cd_oread,
    .other_write = cd_owrite };
static const uam_device_ops cd_ops_le = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "chains", .reset = uam_regs_reset },
    .read = uam_regs_read, .write = uam_regs_write, .peek = uam_regs_peek,
};
static const uam_device_ops cd_ops_be = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "chains", .reset = uam_regs_reset },
    .endian = UAM_ACC_BE, .read = uam_regs_read, .write = uam_regs_write,
    .peek = uam_regs_peek,
};

static void cd_select(cdev *c, unsigned sel)
{
    c->sel8 = (uint8_t)sel;
    c->bsel = (uint8_t)((sel >> 1) & 3);
    c->widx = (uint8_t)((sel >> 2) & 3);
    c->sel16 = (uint16_t)(sel * 0x0101u);
    c->sel32 = sel * 0x01010101u;
    c->sel64 = sel * 0x0101010101010101ull;
}

typedef struct cdrun {
    cdev       *f, *e;
    const char *what;
    unsigned    diffs, accesses, fast;
} cdrun;

/* One access on both; false (and a failed check, the first few) if they differ. */
static bool cd_one(cdrun *x, bool write, uint64_t off, unsigned size, uint64_t val)
{
    cdev *f = x->f, *e = x->e;
    f->nlog = e->nlog = 0;
    f->log[0] = e->log[0] = 0;
    const int route = uam_regs_route(&f->rd, off, size, write);
    uint64_t vf = 0xDEADBEEFDEADBEEFull, ve = vf;
    uam_status sf, se;
    if (write) {
        sf = uam_regs_write(&f->rd.dev, off, size, val);
        ve = val;
        se = uam_regs_access(&e->rd, off, size, true, &ve, 0);
        vf = ve = 0;
    } else {
        sf = uam_regs_read(&f->rd.dev, off, size, &vf);
        se = uam_regs_access(&e->rd, off, size, false, &ve, 0);
    }
    x->accesses++;
    x->fast += route != UAM_REGS_ROUTE_ENGINE;
    const bool same = sf == se && vf == ve && !strcmp(f->log, e->log)
        && !memcmp((char *)f + CD_STATE_AT, (char *)e + CD_STATE_AT, CD_STATE_END - CD_STATE_AT);
    if (!same && x->diffs++ < 6)
        CHECK(0, "%s: sel %#x %s %u at +%#llx (route %d): status %d/%d value %#llx/%#llx, "
              "calls \"%s\" / \"%s\"%s", x->what, f->sel8, write ? "write" : "read", size,
              (unsigned long long)off, route, sf, se, (unsigned long long)vf,
              (unsigned long long)ve, f->log, e->log,
              memcmp((char *)f + CD_STATE_AT, (char *)e + CD_STATE_AT,
                     CD_STATE_END - CD_STATE_AT) ? ", storage differs" : "");
    return same;
}

static const unsigned cd_sels[] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x10, 0x11,
    0x20, 0x24, 0x28, 0x2C, 0x40, 0x41, 0x80, 0x81, 0xFF,
};

/* What path an access at a chain takes, as uam_regs_route sees it. */
static void cd_routes(cdev *f, unsigned shift, bool be)
{
    struct { unsigned sel; uint64_t off; bool write; int want; } w[] = {
        { 0x00, 0x00, false, UAM_REGS_ROUTE_MORE },   /* RX */
        { 0x00, 0x00, true, UAM_REGS_ROUTE_MORE },    /* TX */
        { 0x00, 0x04, false, UAM_REGS_ROUTE_MORE },   /* RD2 */
        { 0x00, 0x04, true, UAM_REGS_ROUTE_MORE },    /* WR2 */
        { 0x01, 0x04, false, UAM_REGS_ROUTE_MORE },   /* OVA */
        { 0x01, 0x04, true, UAM_REGS_ROUTE_MORE },
        { 0x01, 0x08, false, UAM_REGS_ROUTE_MORE },   /* C1 */
        { 0x02, 0x08, true, UAM_REGS_ROUTE_MORE },    /* C2 */
        { 0x00, 0x08, false, UAM_REGS_ROUTE_MORE },   /* PR */
        { 0x00, 0x08, true, UAM_REGS_ROUTE_MORE },    /* PW */
        { 0x00, 0x0C, false, UAM_REGS_ROUTE_ENGINE }, /* five */
        { 0x01, 0x0C, true, UAM_REGS_ROUTE_ENGINE },
        { 0x04, 0x10, false, UAM_REGS_ROUTE_MORE },   /* S1 */
        { 0x00, 0x10, false, UAM_REGS_ROUTE_ENGINE }, /* unlisted */
        { 0x08, 0x14, false, UAM_REGS_ROUTE_ENGINE }, /* BK */
        { 0x00, 0x14, false, UAM_REGS_ROUTE_MORE },   /* PL */
        { 0x10, 0x18, true, UAM_REGS_ROUTE_ENGINE },  /* AL */
        { 0x10, 0x18, false, UAM_REGS_ROUTE_MORE },   /* PLW: AL serves no reads */
        { 0x20, 0x1C, false, UAM_REGS_ROUTE_ENGINE }, /* WI */
        { 0x00, 0x1C, true, UAM_REGS_ROUTE_MORE },    /* PL2 */
        { 0x40, 0x20, false, UAM_REGS_ROUTE_ENGINE }, /* RC1 read */
        { 0x40, 0x20, true, UAM_REGS_ROUTE_MORE },    /* RC1 write */
        { 0x80, 0x24, true, UAM_REGS_ROUTE_MORE },    /* FL */
        { 0x80, 0x24, false, UAM_REGS_ROUTE_MORE },
        { 0x00, 0x28, false, shift ? UAM_REGS_ROUTE_MORE : UAM_REGS_ROUTE_ALONE },
    };
    for (unsigned k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
        cd_select(f, w[k].sel);
        const uint64_t off = w[k].off << shift;
        const int got = uam_regs_route(&f->rd, off, 4, w[k].write);
        CHECK(got == w[k].want, "route: shift %u sel %#x %s at +%#llx: %d, expected %d", shift,
              w[k].sel, w[k].write ? "write" : "read", (unsigned long long)off, got, w[k].want);
        if (shift) {
            /* the slot rule: the lane that hits serves any size; the others go to the engine */
            for (unsigned size = 1; size <= 4; size *= 2) {
                const uint64_t hit = off + (be ? (1u << shift) - size : 0);
                const int g2 = uam_regs_route(&f->rd, hit, size, w[k].write);
                CHECK(g2 == w[k].want, "route: slot hit, size %u at +%#llx: %d", size,
                      (unsigned long long)hit, g2);
                const int g3 = uam_regs_route(&f->rd, hit ^ 1, size, w[k].write);
                CHECK(size == 4 || g3 == UAM_REGS_ROUTE_ENGINE, "route: slot miss, size %u "
                      "at +%#llx: %d", size, (unsigned long long)(hit ^ 1), g3);
            }
        } else {
            CHECK(uam_regs_route(&f->rd, off, 2, w[k].write) == UAM_REGS_ROUTE_ENGINE
                  && uam_regs_route(&f->rd, off + 1, 1, w[k].write) == UAM_REGS_ROUTE_ENGINE,
                  "route: a narrow access at +%#llx goes to the engine", (unsigned long long)off);
        }
    }
}

static void test_fast(void)
{
    for (unsigned variant = 0; variant < 8; variant++) {
        const bool be = variant & 1, whole = variant & 2;
        const unsigned shift = variant & 4 ? 2 : 0;
        uam_machine *m = machine();
        const uam_device_ops *ops = be ? &cd_ops_be : &cd_ops_le;
        const uam_reg_table *t = whole ? &cd_whole : &cd_lanes;
        cdev *f = uam_reg_device_new(m, "f", sizeof(cdev), ops, t);
        cdev *e = uam_reg_device_new(m, "e", sizeof(cdev), ops, t);
        CHECK(f && e, "the chain devices");
        if (!f || !e) {
            tm_free(m);
            return;
        }
        uam_reg_device_set_slots(&f->rd, shift);
        uam_reg_device_set_slots(&e->rd, shift);
        char what[64];
        snprintf(what, sizeof(what), "chains %s %s shift %u", be ? "BE" : "LE",
                 whole ? "whole" : "lanes", shift);
        cdrun x = { .f = f, .e = e, .what = what };
        cd_routes(f, shift, be);
        const uint64_t span = (uint64_t)CD_SPAN << shift;
        uint64_t pat = 0x0123456789ABCDEFull;
        for (unsigned q = 0; q < sizeof(cd_sels) / sizeof(cd_sels[0]); q++) {
            memset((char *)f + CD_STATE_AT, 0x5A + (int)q, CD_STATE_END - CD_STATE_AT);
            memset((char *)e + CD_STATE_AT, 0x5A + (int)q, CD_STATE_END - CD_STATE_AT);
            cd_select(f, cd_sels[q]);
            cd_select(e, cd_sels[q]);
            for (unsigned size = 1; size <= 8; size *= 2)
                for (uint64_t off = 0; off + size <= span; off++) {
                    pat = pat * 6364136223846793005ull + 1442695040888963407ull;
                    cd_one(&x, true, off, size, pat);
                    cd_one(&x, false, off, size, 0);
                    cd_one(&x, false, off, size, 0);
                }
        }
        CHECK(x.diffs == 0, "%s: %u of %u accesses differ", what, x.diffs, x.accesses);
        CHECK(x.fast > x.accesses / 20, "%s: %u of %u accesses took a fast path", what, x.fast,
              x.accesses);

        /* Peek at a chain: the engine's, the same on both, the selected entry's value. */
        uint64_t pv = 0;
        cd_select(f, 0x01);
        f->a = 0x12345678;
        CHECK(uam_regs_peek(&f->rd.dev, 4u << shift, 4, &pv) == UAM_OK && pv == 0x12345678,
              "%s: peek under the overlay: %#llx", what, (unsigned long long)pv);
        cd_select(f, 0x00);
        f->b = 0xAAAABBBBCCCCDDDDull;
        CHECK(uam_regs_peek(&f->rd.dev, 4u << shift, 4, &pv) == UAM_OK && pv == 0xBBBBCCCC,
              "%s: peek at the read entry: %#llx", what, (unsigned long long)pv);
        f->nlog = 0;
        CHECK(uam_regs_peek(&f->rd.dev, 0, 4, &pv) == UAM_ERR_FAULT && f->nlog == 0,
              "%s: peek at a read with side effects is refused, calling nothing", what);
        CHECK(uam_regs_peek(&f->rd.dev, 8u << shift, 4, &pv) == UAM_OK
              && pv == (0x12345678u ^ 0x0F0F0F0Fu) && !strncmp(f->log, "p PR", 4),
              "%s: peek at a pure read: %#llx", what, (unsigned long long)pv);
        tm_free(m);
    }
}

int main(void)
{
    test_state();
    test_kinds();
    test_lanes();
    test_whole();
    test_slots();
    test_geometry();
    test_unlisted();
    test_peek();
    test_reset();
    test_save();
    test_save_expect();
    test_snapshot();
    test_kept();
    test_refusals();
    test_equivalence();
    test_tools();
    test_fast();
    printf("test_regs: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

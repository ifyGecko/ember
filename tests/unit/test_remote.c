/*
 * test_remote.c - Remote windows (uam/space.h, uam_space_map_remote): memory of one machine
 * of a world read and written by another through a device region of its space, the owner
 * brought up to the access's time first.
 *
 * An owner that stores its clock every round and a reader that reads it back through a
 * window (and writes its own clock into the owner, which the owner reads back): each sees
 * exactly the latest store made before the access's time, at like and unlike clock rates,
 * along a chain of three machines (a catch-up from inside a catch-up), with a cross wire
 * and a link on the same pair; a write through a window dropping the owner's translations
 * of the code it overwrites; the bulk calls; the order at one tick (the owner's own timer,
 * a cross-wire change and a link message due at the access's time come after it); a fetch
 * from a window faulting; resets; the world's snapshot (both machines in one) and a
 * restore that continues as the uninterrupted run did; what is refused at sealing (a range
 * that is not memory, two readers of one owner, a cycle, an overlap), by the call (onto
 * itself, onto another world, after sealing) and at run time (a catch-up into a machine in a run of its own; running, or taking a
 * snapshot of, a machine in the middle of an access); the interpreter and the JIT alike,
 * a run twice alike, and 20 in a row. Every scenario's records are hashed and printed.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/mmio_rule.h"
#include "uam/snapshot.h"
#include "reset_peer.h"   /* tests/boards: a device of the owner resetting the reader */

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

static uint64_t fnv(uint64_t h, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++, v >>= 8)
        h = (h ^ (v & 0xFF)) * UINT64_C(0x100000001B3);
    return h;
}

static uint64_t digests = UINT64_C(1469598103934665603);   /* every scenario's, printed */

/* ---- RV32 encodings ---------------------------------------------------------------- */

enum { X0 = 0, T0 = 5, T1 = 6, T2 = 7, S1 = 9, A0 = 10, S2 = 18 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static uint32_t rv_s(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm;
    return (u >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
}

static uint32_t rv_lui(unsigned rd, uint32_t v) { return (v & 0xFFFFF000u) | rd << 7 | 0x37; }
static uint32_t rv_lw(unsigned rd, unsigned rs1, int imm) { return rv_i(0x03, 2, rd, rs1, imm); }
static uint32_t rv_addi(unsigned rd, unsigned rs1, int imm) { return rv_i(0x13, 0, rd, rs1, imm); }
static uint32_t rv_jalr(unsigned rs1) { return rv_i(0x67, 0, X0, rs1, 0); }
static uint32_t rv_csrw(unsigned csr, unsigned rs1) { return csr << 20 | rs1 << 15 | 1u << 12 | 0x73; }
static uint32_t rv_csrr(unsigned rd, unsigned csr) { return csr << 20 | 2u << 12 | rd << 7 | 0x73; }

static uint32_t rv_j(int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
           | (u >> 12 & 0xFF) << 12 | 0x6F;
}

#define CODE   0x1000u
#define CLK    0x10000000u
#define WINDOW 0x20000000u
#define WIN2   0x30000000u

/* ---- a clock device: offset 0 reads the machine's tick, offset 4 records what is written,
 * with the tick; a timer and a sink that act on the machine's own memory ------------------ */

#define REC_MAX 4096

typedef struct rec {
    uint64_t tick, val;
} rec;

typedef struct clk {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    rec            r[REC_MAX];
    unsigned       n;
    /* the order at one tick: what this machine's own events write into its RAM */
    uam_timer      t;
    uint64_t       t_at;            /* 0: none */
    uam_link_port *port;
    uam_signal     out;
    /* reads through a window from a timer of this machine (bulk), at these ticks */
    uam_timer      bt;
    uint64_t       bulk_at[4];
    unsigned       n_bulk, bulk_next;
    uint8_t        bulk[4][16];
    uint64_t       bulk_tick[4];
    uam_region    *bulk_win;
    uint64_t       bulk_off;
    /* inside the owner's run: what poking the reader does */
    uam_machine   *poke;
    uam_region    *poke_win;
    int            poked_run, poked_snap, poked_read;
} clk;

static void clk_rec(clk *c, uint64_t val)
{
    if (c->n < REC_MAX)
        c->r[c->n] = (rec){ uam_clock_now(c->clock), val };
    c->n++;
}

static void clk_timer(void *ctx)
{
    clk *c = ctx;
    uam_space_write(uam_machine_space(c->m), 0x400, 4, 0, 1);
}

static void clk_bulk(void *ctx)
{
    clk *c = ctx;
    unsigned i = c->bulk_next++;
    c->bulk_tick[i] = uam_clock_now(c->clock);
    if (uam_remote_read(c->bulk_win, c->bulk_off, c->bulk[i], sizeof(c->bulk[i])) != UAM_OK)
        memset(c->bulk[i], 0xEE, sizeof(c->bulk[i]));
    if (c->bulk_next < c->n_bulk)
        uam_clock_arm(c->clock, &c->bt, c->bulk_at[c->bulk_next]);
}

static void clk_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    clk *c = ctx;
    if (uam_world_sealed(uam_machine_world(c->m)) && level)
        uam_space_write(uam_machine_space(c->m), 0x404, 4, 0, 2);
}

static bool clk_can(void *ctx) { (void)ctx; return true; }

static void clk_rx(void *ctx, const uam_link_msg *msg)
{
    (void)msg;
    clk *c = ctx;
    uam_space_write(uam_machine_space(c->m), 0x408, 4, 0, 3);
}

static void clk_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    clk *c = UAM_CONTAINER_OF(uam_device_of(b), clk, dev);
    if (c->t_at)
        uam_clock_arm(c->clock, &c->t, c->t_at);
    if (c->n_bulk && c->bulk_next < c->n_bulk)
        uam_clock_arm(c->clock, &c->bt, c->bulk_at[c->bulk_next]);
}

static void clk_destroy(uam_brick *b)
{
    clk *c = UAM_CONTAINER_OF(uam_device_of(b), clk, dev);
    if (!c->clock)
        return;   /* placed bare (a refusal's drawing) */
    uam_clock_cancel(c->clock, &c->t);
    uam_clock_cancel(c->clock, &c->bt);
}

static uam_status clk_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    clk *c = UAM_CONTAINER_OF(dev, clk, dev);
    if (off == 8 && c->poke) {
        /* From inside this machine's run (a catch-up of it, or its own turn). */
        uam_stop_reason r = uam_machine_run(c->poke, 1);
        uam_snapshot *s = NULL;
        uam_status st = uam_snapshot_take(c->poke, &s);
        uam_snapshot_free(s);
        uint8_t b[4];
        uam_status rd = c->poke_win ? uam_remote_read(c->poke_win, 0, b, 4) : UAM_OK;
        c->poked_run += r == UAM_STOP_ERROR;
        c->poked_snap += st != UAM_OK;
        c->poked_read += rd == UAM_ERR_FAULT;
        *val = 0;
        return UAM_OK;
    }
    *val = uam_device_now(dev) & 0xFFFFFFFFu;
    return UAM_OK;
}

static uam_status clk_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    clk *c = UAM_CONTAINER_OF(dev, clk, dev);
    if (off == 4)
        clk_rec(c, val);
    if (off == 12 && c->port) {
        const uint8_t f[4] = { 1, 2, 3, 4 };
        uam_link_send(c->port, 0, 0, UAM_LINK_DATA, f, sizeof(f));
    }
    if (off == 16)
        uam_signal_set(&c->out, (int)val);
    return UAM_OK;
}

static void clk_save(uam_brick *b, uam_state_writer *w)
{
    clk *c = UAM_CONTAINER_OF(uam_device_of(b), clk, dev);
    uam_state_put_u32(w, c->n);
    uam_state_put_u32(w, c->bulk_next);
    uam_state_put_timer(w, &c->t);
    uam_state_put_timer(w, &c->bt);
}

static void clk_restore(uam_brick *b, uam_state_reader *r)
{
    clk *c = UAM_CONTAINER_OF(uam_device_of(b), clk, dev);
    c->n = uam_state_get_u32(r);
    c->bulk_next = uam_state_get_u32(r);
    uam_state_get_timer(r, &c->t);
    uam_state_get_timer(r, &c->bt);
}

static const uam_device_ops clk_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-clk", .reset = clk_reset,
               .destroy = clk_destroy, .save = clk_save, .restore = clk_restore },
    .read = clk_read, .write = clk_write,
};

/* ---- machines --------------------------------------------------------------------------- */

typedef struct tm {
    uam_machine *m;
    clk         *c;
} tm;

static void put_code(uam_machine *m, const uint32_t *p, size_t n)
{
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + CODE, p, n * 4);
}

enum guest { OWNER, READER, MIDDLE, SPIN, JUMPER, PATCHED, POKER };

static void put_guest(uam_machine *m, enum guest g)
{
    if (g == OWNER) {
        /* every round: its tick to 0x100; what the reader wrote at 0x104 to its recorder */
        const uint32_t p[] = { rv_lui(S2, CLK), rv_lw(T0, S2, 0), rv_s(T0, X0, 0x100),
                               rv_lw(T1, X0, 0x104), rv_s(T1, S2, 4), rv_j(-16) };
        put_code(m, p, 6);
    } else if (g == READER || g == MIDDLE) {
        /* every round: the owner's 0x100 read through the window, its own tick written to the
         * owner's 0x104; the middle of a chain is an owner too (its tick to its own 0x100) */
        const uint32_t p[] = { rv_lui(S1, WINDOW), rv_lui(S2, CLK), rv_lw(T1, S1, 0x100),
                               rv_lw(T0, S2, 0), rv_s(T0, S1, 0x104),
                               g == MIDDLE ? rv_s(T0, X0, 0x100) : rv_addi(T2, T2, 1),
                               rv_j(-16) };
        put_code(m, p, 7);
    } else if (g == SPIN) {
        const uint32_t p[] = { 0x0000006Fu };
        put_code(m, p, 1);
    } else if (g == JUMPER) {
        /* mtvec at 0x1100 (mcause to 0x180, then spin); a jump into the window */
        const uint32_t p[] = { rv_lui(T0, CODE), rv_addi(T0, T0, 0x100), rv_csrw(0x305, T0),
                               rv_lui(T1, WINDOW), rv_jalr(T1) };
        const uint32_t h[] = { rv_csrr(A0, 0x342), rv_s(A0, X0, 0x180), 0x0000006Fu };
        put_code(m, p, 5);
        memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + CODE + 0x100, h, sizeof(h));
    } else if (g == PATCHED) {
        /* t0 += 1 every round (the reader patches it to += 2), stored at 0x100 */
        const uint32_t p[] = { rv_addi(T0, T0, 1), rv_s(T0, X0, 0x100), rv_j(-8) };
        put_code(m, p, 3);
    } else {
        /* reads its clock's offset 8 (which pokes the reader) every round */
        const uint32_t p[] = { rv_lui(S2, CLK), rv_lw(T0, S2, 8), rv_addi(T1, T1, 1), rv_j(-8) };
        put_code(m, p, 4);
    }
}

static tm mk(uam_world *w, const char *name, uint64_t hz, enum guest g)
{
    tm t = { 0 };
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK)
        return t;
    put_guest(m, g);
    uam_machine_set_reset_pc(m, CODE);
    clk *c = uam_device_new(m, "clk", sizeof(*c), &clk_ops);
    if (!c || uam_space_map_device(uam_machine_space(m), &c->dev, CLK, 0x100, NULL) != UAM_OK)
        return t;
    c->m = m;
    c->clock = uam_machine_clock(m);
    uam_timer_init(&c->t, clk_timer, c);
    uam_timer_init(&c->bt, clk_bulk, c);
    uam_signal_init(&c->out);
    uam_line_out(&c->dev.brick, "out", &c->out);
    uam_line_in(&c->dev.brick, "in", clk_sink, c, 0);
    t.m = m;
    t.c = c;
    return t;
}

static uam_status win(tm *reader, uint64_t base, tm *owner, uint64_t owner_base, uint64_t size,
                      const char *name)
{
    return uam_space_map_remote(uam_machine_space(reader->m), name, base, size,
                                uam_machine_space(owner->m), owner_base, NULL);
}

static uam_remote_stats stats(tm *t, const char *name)
{
    uam_remote_stats s = { 0 };
    uam_remote_get_stats(uam_space_region(uam_machine_space(t->m), name), &s);
    return s;
}

/* World time conversions, as the runner's: a tick of hz down to picoseconds rounding down,
 * picoseconds up to a tick of hz rounding up. */
static uint64_t ps_of(uint64_t tick, uint64_t hz)
{
    return (uint64_t)((unsigned __int128)tick * 1000000000000u / hz);
}

static uint64_t tick_of(uint64_t ps, uint64_t hz)
{
    return (uint64_t)(((unsigned __int128)ps * hz + 999999999999u) / 1000000000000u);
}

/* What a window access at reader tick n sees of the owner: everything of its ticks before
 * this one. */
static uint64_t owner_bound(uint64_t n, uint64_t rhz, uint64_t ohz)
{
    return tick_of(ps_of(n, rhz), ohz);
}

/* ---- the reader's view of the window ------------------------------------------------------ */

typedef struct watch {
    rec      r[REC_MAX];
    unsigned n;
    uam_clock *clock;
    uint64_t  lo, hi;      /* the window's reads of this range only */
} watch;

static void on_access(void *ctx, const uam_region *r, uint64_t addr, unsigned size, bool is_write,
                      uint64_t val, uam_status st)
{
    (void)r, (void)size;
    watch *wt = ctx;
    if (is_write || st != UAM_OK || addr < wt->lo || addr >= wt->hi)
        return;
    if (wt->n < REC_MAX)
        wt->r[wt->n] = (rec){ uam_clock_now(wt->clock), val };
    wt->n++;
}

/* Every read v at tick t is the latest store before t: bound(t) - v spans at most a round
 * (`round` ticks) less one, over the reads after the first store (v != 0). */
static bool latest(const rec *r, unsigned n, uint64_t rhz, uint64_t ohz, unsigned round,
                   unsigned *used, int64_t *span)
{
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    *used = 0;
    for (unsigned i = 0; i < n && i < REC_MAX; i++) {
        if (!r[i].val)
            continue;
        int64_t d = (int64_t)owner_bound(r[i].tick, rhz, ohz) - (int64_t)(uint32_t)r[i].val;
        lo = d < lo ? d : lo;
        hi = d > hi ? d : hi;
        (*used)++;
    }
    *span = *used ? hi - lo : -1;
    return *used > 10 && hi - lo < (int64_t)round && lo > 0;
}

/* What the owner sees of the reader's writes: the latest made before the owner's tick, by the
 * reader's tick a write at that owner tick would have caught the owner up to. */
static uint64_t reader_bound(uint64_t k, uint64_t rhz, uint64_t ohz)
{
    /* the last reader tick s whose catch-up target (owner_bound(s)) is at most k, plus one */
    uint64_t s = tick_of(ps_of(k, ohz), rhz);
    while (owner_bound(s, rhz, ohz) <= k)
        s++;
    while (s && owner_bound(s - 1, rhz, ohz) > k)
        s--;
    return s;
}

static bool latest_back(const rec *r, unsigned n, uint64_t rhz, uint64_t ohz, unsigned round,
                        unsigned *used, int64_t *span)
{
    int64_t lo = INT64_MAX, hi = INT64_MIN;
    *used = 0;
    for (unsigned i = 0; i < n && i < REC_MAX; i++) {
        if (!r[i].val)
            continue;
        int64_t d = (int64_t)reader_bound(r[i].tick, rhz, ohz) - (int64_t)(uint32_t)r[i].val;
        lo = d < lo ? d : lo;
        hi = d > hi ? d : hi;
        (*used)++;
    }
    *span = *used ? hi - lo : -1;
    return *used > 10 && hi - lo < (int64_t)round && lo > 0;
}

static uint64_t recs_hash(uint64_t h, const rec *r, unsigned n)
{
    h = fnv(h, n);
    for (unsigned i = 0; i < n && i < REC_MAX; i++)
        h = fnv(fnv(h, r[i].tick), r[i].val);
    return h;
}

static uint64_t state_digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    uint64_t d = uam_snapshot_take(m, &s) == UAM_OK ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

static uint64_t late(const tm *t)
{
    return t->m->cross_in ? t->m->cross_in->late : 0;
}

/* ---- exactness ----------------------------------------------------------------------- */

/*
 * The owner a (created first, so that ties would favour it) and the reader b, at the rates
 * given; the reader's window onto a's first page. `extra`: a cross wire from a to b
 * (latency 3 us, so that b runs in turns bounded by a), a link both ways and a third
 * machine c whose busy loop a hears over the link; `chain`: b reads a through a middle
 * machine m instead (b -> m -> a: b reads m, m reads a), so that a catch-up of m catches a
 * up from inside it. Run to 200 us of world time.
 */
typedef struct exact_cfg {
    uint64_t rhz, ohz;
    bool     extra, chain, jit;
} exact_cfg;

static uint64_t exact(exact_cfg cfg, const char *what)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", cfg.ohz, OWNER);
    tm mid = { 0 }, c = { 0 };
    if (cfg.chain)
        mid = mk(w, "m", cfg.ohz, MIDDLE);
    tm b = mk(w, "b", cfg.rhz, READER);
    if (cfg.extra)
        c = mk(w, "c", 500000000u, SPIN);
    uint64_t h = 0;
    watch *wb = calloc(1, sizeof(*wb)), *wm = calloc(1, sizeof(*wm));
    if (!a.m || !b.m || (cfg.chain && !mid.m) || (cfg.extra && !c.m) || !wb || !wm)
        goto out;
    tm *own = cfg.chain ? &mid : &a;
    CHECK(win(&b, WINDOW, own, 0, 0x1000, "win") == UAM_OK, "%s: a window", what);
    if (cfg.chain)
        CHECK(win(&mid, WINDOW, &a, 0, 0x1000, "win") == UAM_OK, "%s: the middle's window", what);
    if (cfg.extra) {
        CHECK(uam_wire_cross(uam_line_of(&a.c->dev.brick, "out"), uam_line_of(&b.c->dev.brick, "in"),
                             3000000) == UAM_OK, "%s: a cross wire a -> b", what);
        a.c->port = uam_machine_add_link_port(a.m, "p", "net", 2000000);
        b.c->port = uam_machine_add_link_port(b.m, "p", "net", 2000000);
        c.c->port = uam_machine_add_link_port(c.m, "p", "net", 2500000);
        CHECK(a.c->port && b.c->port && c.c->port, "%s: link ports", what);
        uam_link_port_set_frontend(a.c->port, clk_can, clk_rx, NULL, a.c);
        uam_link_port_set_frontend(b.c->port, clk_can, clk_rx, NULL, b.c);
        uam_link_port_set_frontend(c.c->port, clk_can, clk_rx, NULL, c.c);
    }
    if (uam_world_seal(w) != UAM_OK) {
        CHECK(0, "%s: sealed: %s", what, uam_world_fit_error(w) ? uam_world_fit_error(w) : "");
        goto out;
    }
    uam_machine_set_jit(a.m, cfg.jit);
    uam_machine_set_jit(b.m, cfg.jit);
    if (cfg.chain)
        uam_machine_set_jit(mid.m, cfg.jit);
    if (cfg.extra)
        uam_machine_set_jit(c.m, cfg.jit);
    *wb = (watch){ .clock = uam_machine_clock(b.m), .lo = WINDOW + 0x100, .hi = WINDOW + 0x104 };
    uam_space_add_dev_observer(uam_machine_space(b.m), on_access, wb);
    if (cfg.chain) {
        *wm = (watch){ .clock = uam_machine_clock(mid.m), .lo = WINDOW + 0x100, .hi = WINDOW + 0x104 };
        uam_space_add_dev_observer(uam_machine_space(mid.m), on_access, wm);
    }
    if (cfg.extra) {
        /* a toggles its cross wire and sends a message every so often, from its guest's
         * point of view: here from the host between runs, at like times each run */
        for (uint64_t t = 20000000; t <= 200000000; t += 20000000) {
            CHECK(!uam_world_run(w, t), "%s: ran to %llu ps", what, (unsigned long long)t);
            uam_space_write(uam_machine_space(a.m), CLK + 16, 4, 0, (t / 20000000) & 1);
            uam_space_write(uam_machine_space(a.m), CLK + 12, 4, 0, 0);
            uam_space_write(uam_machine_space(c.m), CLK + 12, 4, 0, 0);
        }
    } else {
        CHECK(!uam_world_run(w, 200000000), "%s: ran to 200 us", what);
    }
    unsigned used;
    int64_t span;
    tm *pairs[2][2] = { { &b, own }, { &mid, &a } };
    watch *ws[2] = { wb, wm };
    for (unsigned k = 0; k < (cfg.chain ? 2u : 1u); k++) {
        tm *rd = pairs[k][0], *ow = pairs[k][1];
        const uint64_t rhz = uam_clock_hz(uam_machine_clock(rd->m));
        const uint64_t ohz = uam_clock_hz(uam_machine_clock(ow->m));
        CHECK(latest(ws[k]->r, ws[k]->n, rhz, ohz, k || cfg.chain ? 7 : 6, &used, &span),
              "%s: %s reads %s's latest store before its time: %u reads, a spread of %lld",
              what, uam_machine_name(rd->m), uam_machine_name(ow->m), used, (long long)span);
        if (ow == &a)
            CHECK(latest_back(a.c->r, a.c->n, rhz, ohz, 7, &used, &span),
                  "%s: a sees %s's latest write before its time: %u reads, a spread of %lld",
                  what, uam_machine_name(rd->m), used, (long long)span);
        uam_remote_stats s = stats(rd, "win");
        CHECK(s.catch_ups > 1000 && !s.ahead && !s.refused && s.reads >= ws[k]->n,
              "%s: %s's window: %llu reads %llu writes %llu catch-ups %llu ahead %llu refused",
              what, uam_machine_name(rd->m), (unsigned long long)s.reads,
              (unsigned long long)s.writes, (unsigned long long)s.catch_ups,
              (unsigned long long)s.ahead, (unsigned long long)s.refused);
    }
    CHECK(!late(&a) && !late(&b), "%s: no cross-wire change late", what);
    h = UINT64_C(1469598103934665603);
    h = recs_hash(recs_hash(recs_hash(h, wb->r, wb->n), wm->r, wm->n), a.c->r, a.c->n);
    tm *all[4] = { &a, &b, &mid, &c };
    for (unsigned i = 0; i < 4; i++)
        if (all[i]->m)
            h = fnv(fnv(h, uam_machine_icount(all[i]->m)), state_digest(all[i]->m));
out:
    free(wb);
    free(wm);
    uam_world_free(w);
    return h;
}

static void test_exact(void)
{
    static const struct { exact_cfg c; const char *what; } cases[] = {
        { { 1000000000u, 1000000000u, false, false, false }, "like rates" },
        { { 1000000000u, 250000000u, false, false, false }, "owner at 250 MHz" },
        { { 1000000000u, 300000000u, false, false, false }, "owner at 300 MHz" },
        { { 250000000u, 1000000000u, false, false, false }, "reader at 250 MHz" },
        { { 1000000000u, 1000000000u, true, false, false }, "a cross wire and a link" },
        { { 1000000000u, 400000000u, false, true, false }, "a chain of three" },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        exact_cfg c = cases[i].c;
        uint64_t in = exact(c, cases[i].what);
        c.jit = true;
        uint64_t j1 = exact(c, cases[i].what), j2 = exact(c, cases[i].what);
        CHECK(in && in == j1 && j1 == j2, "%s: interpreter and JIT alike, twice: %016llx %016llx "
              "%016llx", cases[i].what, (unsigned long long)in, (unsigned long long)j1,
              (unsigned long long)j2);
        printf("test_remote: %s digest %016llx\n", cases[i].what, (unsigned long long)j1);
        digests = fnv(digests, j1);
    }
    /* 20 runs in a row alike (a cross wire, a link and the window on one pair) */
    const exact_cfg c = { 1000000000u, 1000000000u, true, false, true };
    const uint64_t first = exact(c, "20 runs");
    unsigned same = 0;
    for (unsigned k = 0; k < 20; k++)
        same += exact(c, "20 runs") == first;
    CHECK(first && same == 20, "20 runs in a row alike: %u of 20", same);
}

/* ---- a write through a window drops the owner's translations ---------------------------- */

/* b patches a's `addi t0,t0,1` to `addi t0,t0,2` at b's tick 50000 (a's 0x1000, through the
 * window onto a's first two pages); a's count steps by 2 from then on. */
static uint64_t patch_once(bool jit)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, PATCHED), b = mk(w, "b", 1000000000u, SPIN);
    uint64_t h = 0;
    if (!a.m || !b.m || win(&b, WINDOW, &a, 0, 0x2000, "win") != UAM_OK
        || uam_world_seal(w) != UAM_OK)
        goto out;
    uam_machine_set_jit(a.m, jit);
    uam_machine_set_jit(b.m, jit);
    uam_space *bs = uam_machine_space(b.m);
    CHECK(!uam_world_run(w, 50000000), "to 50 us");
    uint64_t before = 0, after = 0, v = 0;
    uam_space_read(bs, WINDOW + 0x100, 4, 0, &before);   /* a tool's read through it */
    CHECK(uam_space_write(bs, WINDOW + CODE, 4, 0, rv_addi(T0, T0, 2)) == UAM_OK, "patched");
    CHECK(!uam_world_run(w, 80000000), "to 80 us");
    uam_space_read(bs, WINDOW + 0x100, 4, 0, &after);
    /* 3 instructions a round: 10000 rounds in 30 us, each now adding 2 */
    CHECK(after - before >= 19998 && after - before <= 20002,
          "a's count rose by %llu in 30 us after the patch (about 20000: the new code runs)",
          (unsigned long long)(after - before));
    CHECK(before >= 16665 && before <= 16668, "and by 1 a round before it: %llu",
          (unsigned long long)before);
    uam_space_read(uam_machine_space(a.m), CODE, 4, 0, &v);
    CHECK(v == rv_addi(T0, T0, 2), "a's code holds the patch");
    h = fnv(fnv(fnv(UINT64_C(1469598103934665603), before), after), state_digest(a.m));
out:
    uam_world_free(w);
    return h;
}

static void test_patch(void)
{
    uint64_t i = patch_once(false), j = patch_once(true);
    CHECK(i && i == j, "interpreter and JIT alike: %016llx %016llx", (unsigned long long)i,
          (unsigned long long)j);
    digests = fnv(digests, j);
}

/* ---- the order at one tick; the bulk calls -------------------------------------------- */

/* a's own timer at tick 100 writes 1 at 0x400, b's cross wire (100 ns) writes 2 at 0x404 and
 * b's message (100 ns) 3 at 0x408, all at a's tick 100; b's timer reads 0x400 .. 0x40F of a
 * through its window at b's ticks 99, 100 and 101 (b at 1 GHz like a): at 100, before all
 * three, which come after the access; at 101 every one. */
static void test_order(void)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 1000000000u, SPIN);
    CHECK(a.m && b.m, "two machines");
    CHECK(win(&b, WINDOW, &a, 0, 0x1000, "win") == UAM_OK
          && uam_wire_cross(uam_line_of(&b.c->dev.brick, "out"), uam_line_of(&a.c->dev.brick, "in"),
                            100000) == UAM_OK, "a window b -> a, a cross wire b -> a");
    b.c->port = uam_machine_add_link_port(b.m, "p", "net", 100000);
    a.c->port = uam_machine_add_link_port(a.m, "p", "net", 100000);
    CHECK(a.c->port && b.c->port, "ports");
    uam_link_port_set_frontend(a.c->port, clk_can, clk_rx, NULL, a.c);
    a.c->t_at = 100;
    b.c->n_bulk = 3;
    b.c->bulk_at[0] = 99, b.c->bulk_at[1] = 100, b.c->bulk_at[2] = 101;
    b.c->bulk_off = 0x400;
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    b.c->bulk_win = uam_space_region(uam_machine_space(b.m), "win");
    /* at b's tick 0: the change and the message, 100 ns on */
    uam_space_write(uam_machine_space(b.m), CLK + 16, 4, 0, 1);
    uam_space_write(uam_machine_space(b.m), CLK + 12, 4, 0, 0);
    CHECK(!uam_world_run(w, 1000000), "ran to 1 us");
    uint32_t v[3][4];
    memcpy(v, b.c->bulk, sizeof(v));
    CHECK(b.c->bulk_next == 3 && b.c->bulk_tick[0] == 99 && b.c->bulk_tick[1] == 100
          && b.c->bulk_tick[2] == 101, "three bulk reads at 99, 100, 101");
    CHECK(!v[0][0] && !v[0][1] && !v[0][2] && !v[1][0] && !v[1][1] && !v[1][2],
          "at 99 and 100 nothing of a's tick 100: %u %u %u / %u %u %u", v[0][0], v[0][1], v[0][2],
          v[1][0], v[1][1], v[1][2]);
    CHECK(v[2][0] == 1 && v[2][1] == 2 && v[2][2] == 3, "at 101 its timer, the cross-wire change "
          "and the message: %u %u %u", v[2][0], v[2][1], v[2][2]);
    uam_remote_stats s = stats(&b, "win");
    CHECK(s.reads == 3 && s.catch_ups >= 2 && !s.ahead && !s.refused, "three bulk reads (a may "
          "stand at 99 already), a never ahead: %llu %llu %llu", (unsigned long long)s.reads,
          (unsigned long long)s.catch_ups, (unsigned long long)s.ahead);
    digests = fnv(digests, ((uint64_t)v[1][0] << 32 | v[2][0]) ^ v[2][1] ^ (uint64_t)v[2][2] << 8);

    /* The bulk write, and what is refused. */
    uam_region *wr = uam_space_region(uam_machine_space(b.m), "win");
    const uint8_t pat[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uint8_t back[8] = { 0 };
    CHECK(uam_remote_write(wr, 0x800, pat, 8) == UAM_OK && uam_remote_read(wr, 0x800, back, 8) == UAM_OK
          && !memcmp(pat, back, 8), "a bulk write and read back");
    uint64_t x = 0;
    uam_space_read(uam_machine_space(a.m), 0x804, 4, 0, &x);
    CHECK(x == 0x08070605u, "in a's memory, in memory order: %llx", (unsigned long long)x);
    log_capture();
    uam_status s1 = uam_remote_read(wr, 0xFFC, back, 8);
    uam_status s2 = uam_remote_read(uam_space_region(uam_machine_space(b.m), "clk"), 0, back, 4);
    const char *log = log_release();
    CHECK(s1 == UAM_ERR_INVALID && s2 == UAM_ERR_INVALID && strstr(log, "leaves window win")
          && strstr(log, "no remote window"), "a range past its end, a region that is not one: "
          "%s", log);
    uam_world_free(w);
}

/* ---- a fetch from a window -------------------------------------------------------------- */

static void test_fetch(void)
{
    for (int jit = 0; jit < 2; jit++) {
        uam_world *w = uam_world_new();
        tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 1000000000u, JUMPER);
        CHECK(a.m && b.m && win(&b, WINDOW, &a, CODE, 0x1000, "win") == UAM_OK
              && uam_world_seal(w) == UAM_OK, "a window onto a's code");
        uam_machine_set_jit(b.m, jit);
        CHECK(!uam_world_run(w, 100000), "ran");
        uint64_t cause = 0;
        uam_space_read(uam_machine_space(b.m), 0x180, 4, 0, &cause);
        uam_remote_stats s = stats(&b, "win");
        CHECK(cause == 1 && !s.reads && !s.catch_ups, "%s: a jump into the window takes an "
              "instruction access fault (mcause %llu), and the owner is not asked (%llu reads)",
              jit ? "JIT" : "interpreter", (unsigned long long)cause, (unsigned long long)s.reads);
        uam_world_free(w);
    }
}

/* ---- inside the owner's run ---------------------------------------------------------- */

/* b reads a through a window; a's guest reads its clock's offset 8 every round, whose read
 * runs b, takes a snapshot of b and reads b's window: from inside a catch-up (b is in the
 * middle of an access) running b and its snapshot are refused, and from a's own turn a
 * catch-up of a (in a run of its own) is refused, the access faulting. */
static void test_nested(void)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, POKER), b = mk(w, "b", 1000000000u, READER);
    CHECK(a.m && b.m && win(&b, WINDOW, &a, 0, 0x1000, "win") == UAM_OK
          && uam_world_seal(w) == UAM_OK, "sealed");
    a.c->poke = b.m;
    a.c->poke_win = uam_space_region(uam_machine_space(b.m), "win");
    log_capture();
    CHECK(!uam_world_run(w, 20000), "ran to 20 ns");
    const char *log = log_release();
    uam_remote_stats s = stats(&b, "win");
    CHECK(a.c->poked_run > 0 && a.c->poked_snap > 0, "running b and taking its snapshot from a "
          "catch-up refused: %d %d", a.c->poked_run, a.c->poked_snap);
    CHECK(strstr(log, "running b: it is in the middle of an access through a remote window")
          && strstr(log, "machine b is in the middle of an access"), "said so: %s", log);
    CHECK(a.c->poked_read > 0 && s.refused > 0 && strstr(log, "b/win: an access at tick")
          && strstr(log, "a is in a run of its own"), "a catch-up of a from a's own run "
          "refused (%d, %llu): %s", a.c->poked_read, (unsigned long long)s.refused, log);
    CHECK(uam_machine_icount(b.m) > 0 && s.catch_ups > 0, "b ran, caught a up");
    uam_world_free(w);
}

/* ---- snapshots ------------------------------------------------------------------------- */

typedef struct pair {
    uam_world *w;
    tm         a, b;
    watch     *wb;
} pair;

static pair pair_new(bool jit)
{
    pair p = { .w = uam_world_new(), .wb = calloc(1, sizeof(watch)) };
    p.a = mk(p.w, "a", 1000000000u, OWNER);
    p.b = mk(p.w, "b", 400000000u, READER);
    if (!p.a.m || !p.b.m || !p.wb || win(&p.b, WINDOW, &p.a, 0, 0x1000, "win") != UAM_OK
        || uam_wire_cross(uam_line_of(&p.a.c->dev.brick, "out"),
                          uam_line_of(&p.b.c->dev.brick, "in"), 5000000) != UAM_OK
        || uam_world_seal(p.w) != UAM_OK) {
        p.a.m = NULL;
        return p;
    }
    uam_machine_set_jit(p.a.m, jit);
    uam_machine_set_jit(p.b.m, jit);
    *p.wb = (watch){ .clock = uam_machine_clock(p.b.m), .lo = WINDOW + 0x100, .hi = WINDOW + 0x104 };
    uam_space_add_dev_observer(uam_machine_space(p.b.m), on_access, p.wb);
    return p;
}

static void pair_free(pair *p)
{
    uam_world_free(p->w);
    free(p->wb);
}

static void test_snapshot(void)
{
    for (int jit = 0; jit < 2; jit++) {
        /* Uninterrupted, to 60 us. */
        pair p = pair_new(jit);
        CHECK(p.a.m, "a pair");
        CHECK(!uam_world_run(p.w, 60000000), "ran to 60 us");
        const uint64_t da = state_digest(p.a.m), db = state_digest(p.b.m);
        const uint64_t ha = recs_hash(0, p.a.c->r, p.a.c->n);
        const unsigned nb = p.wb->n;
        rec *tail = malloc(sizeof(rec) * REC_MAX);
        memcpy(tail, p.wb->r, sizeof(rec) * REC_MAX);
        pair_free(&p);

        /* Cut at 25 us (b's turns end where a's cross wire bounds them: the machines stand at
         * unlike times): the world's snapshot, on to 60 us; restored, on to 60 us again. */
        p = pair_new(jit);
        uam_world_snapshot *ws = NULL;
        CHECK(!uam_world_run(p.w, 25000000), "ran to 25 us");
        const unsigned cut = p.wb->n;
        CHECK(uam_world_snapshot_take(p.w, &ws) == UAM_OK, "the world's snapshot at 25 us");
        CHECK(!uam_world_run(p.w, 60000000), "on to 60 us");
        CHECK(p.wb->n == nb && !memcmp(p.wb->r, tail, sizeof(rec) * (nb < REC_MAX ? nb : REC_MAX))
              && state_digest(p.a.m) == da && state_digest(p.b.m) == db,
              "%s: cut, as uninterrupted (%u reads, %u)", jit ? "JIT" : "interpreter", p.wb->n, nb);
        CHECK(uam_world_snapshot_restore(p.w, ws) == UAM_OK, "both restored: %s",
              uam_snapshot_error());
        p.wb->n = cut;
        CHECK(!uam_world_run(p.w, 60000000), "on to 60 us again");
        CHECK(p.wb->n == nb && !memcmp(p.wb->r, tail, sizeof(rec) * (nb < REC_MAX ? nb : REC_MAX))
              && state_digest(p.a.m) == da && state_digest(p.b.m) == db
              && recs_hash(0, p.a.c->r, p.a.c->n) == ha, "%s: restored and continued, as "
              "uninterrupted, with reads both sides of the snapshot (%u before, %u after)",
              jit ? "JIT" : "interpreter", cut, p.wb->n - cut);
        uam_world_snapshot_free(ws);
        digests = fnv(fnv(digests, da), db);
        free(tail);
        pair_free(&p);
    }
}

/* ---- resets ---------------------------------------------------------------------------- */

static void test_reset(void)
{
    pair p = pair_new(true);
    CHECK(p.a.m, "a pair");
    CHECK(!uam_world_run(p.w, 10000000), "ran to 10 us");
    CHECK(uam_machine_reset(p.a.m, CODE) == UAM_OK, "a (the owner) reset");
    CHECK(!uam_world_run(p.w, 20000000), "on to 20 us");
    CHECK(uam_machine_reset(p.b.m, CODE) == UAM_OK, "b (the reader) reset");
    CHECK(!uam_world_run(p.w, 30000000), "on to 30 us");
    unsigned used;
    int64_t span;
    CHECK(latest(p.wb->r, p.wb->n, 400000000u, 1000000000u, 6, &used, &span),
          "through both resets b reads a's latest store: %u reads, a spread of %lld", used,
          (long long)span);
    uam_remote_stats s = stats(&p.b, "win");
    CHECK(!s.ahead && !s.refused, "nothing ahead, nothing refused");
    digests = recs_hash(digests, p.wb->r, p.wb->n);
    pair_free(&p);
}

/* ---- the owner's map after sealing ---------------------------------------------------- */

/* b's window reaches a's [0, 0x1000), in a's RAM; a has a device region "late" (disabled, at
 * 0x8000, priority 1) and RAM "hi" (0x20000+0x1000, priority 1). After sealing, a change of a's
 * map that would leave the window on something other than RAM or ROM is refused, logged, the
 * region as it was: "late" enabled or moved over the range, "ram" disabled or moved away, an
 * alias of "late" or an MMIO rule decoded there. RAM over RAM, a device moved there disabled,
 * a rule under RAM: allowed. And the window reads a's memory still. */
static void test_owner_map(void)
{
    for (int jit = 0; jit < 2; jit++) {
        uam_world *w = uam_world_new();
        tm a = mk(w, "a", 1000000000u, OWNER), b = mk(w, "b", 1000000000u, READER);
        uam_device *d = a.m ? uam_device_new(a.m, "late", sizeof(clk), &clk_ops) : NULL;
        const uam_map_attrs dis = { .prio = 1, .disabled = true }, one = { .prio = 1 };
        CHECK(d && uam_space_map_device(uam_machine_space(a.m), d, 0x8000, 0x100, &dis) == UAM_OK
              && uam_space_map_ram_ex(uam_machine_space(a.m), "hi", 0x20000, 0x1000, &one, NULL)
                 == UAM_OK
              && win(&b, WINDOW, &a, 0, 0x1000, "win") == UAM_OK && uam_world_seal(w) == UAM_OK,
              "sealed");
        uam_machine_set_jit(a.m, jit);
        uam_machine_set_jit(b.m, jit);
        uam_space *as = uam_machine_space(a.m);
        uam_region *late = uam_space_region(as, "late"), *ram = uam_space_region(as, "ram");
        uam_region *hi = uam_space_region(as, "hi");
        CHECK(!uam_world_run(w, 5000000), "ran to 5 us");
        const uam_remote_stats s0 = stats(&b, "win");

        log_capture();
        const uam_status e1 = uam_space_region_move(as, late, 0x800);   /* disabled: allowed */
        const uam_status e2 = uam_space_region_enable(as, late, true);  /* there: refused */
        const bool late_off = uam_region_info_of(late).disabled;
        const uam_status e3 = uam_space_region_move(as, late, 0x8000);
        const uam_status e4 = uam_space_region_enable(as, late, true);
        const uam_status e5 = uam_space_region_move(as, late, 0xF00);   /* enabled: refused */
        const uint64_t late_at = uam_region_info_of(late).base;
        const uam_status e6 = uam_space_region_enable(as, ram, false);  /* a hole: refused */
        const uam_status e7 = uam_space_region_move(as, ram, 0x40000);  /* away: refused */
        const uam_region_info ri = uam_region_info_of(ram);
        const uam_status e8 = uam_space_region_move(as, hi, 0);         /* RAM over RAM */
        const uam_status e9 = uam_space_region_enable(as, hi, false);   /* RAM under it */
        const uam_status e10 = uam_space_region_enable(as, hi, true);
        const uam_status e11 = uam_space_region_move(as, hi, 0x20000);
        const uam_map_attrs two = { .prio = 2 };
        const uam_status e12 = uam_space_map_alias(as, "dev-alias", 0x400, 0x100, late, 0, &two);
        const uam_status e13 = uam_space_map_alias(as, "ram-alias", 0x400, 0x100, hi, 0, &two);
        const uam_mmio_rule rule = { .addr = 0x200, .size = 0x10, .policy = UAM_MMIO_ZERO };
        uam_instrument *r1 = uam_mmio_rule_create(a.m, "over", NULL, &rule, 2, NULL);
        uam_instrument *r2 = uam_mmio_rule_create(a.m, "under", NULL, &rule, -1, NULL);
        const char *log = log_release();
        CHECK(e1 == UAM_OK && e2 == UAM_ERR_INVALID && late_off && e3 == UAM_OK
              && e4 == UAM_OK && e5 == UAM_ERR_INVALID && late_at == 0x8000,
              "a device region enabled or moved over the window's range refused, left as it "
              "was: %d %d %d %d %d", e1, e2, e3, e4, e5);
        CHECK(e6 == UAM_ERR_INVALID && e7 == UAM_ERR_INVALID && !ri.disabled && ri.base == 0,
              "the RAM under the window disabled or moved away refused: %d %d", e6, e7);
        CHECK(e8 == UAM_OK && e9 == UAM_OK && e10 == UAM_OK && e11 == UAM_OK && e13 == UAM_OK,
              "RAM over RAM, moved and switched: %d %d %d %d %d", e8, e9, e10, e11, e13);
        CHECK(e12 == UAM_ERR_INVALID && !r1 && r2 && !uam_space_region(as, "dev-alias")
              && !uam_space_region(as, "over"), "an alias of a device's region and a rule "
              "decoded in the range refused, a rule under the RAM placed");
        CHECK(strstr(log, "a/bus: enabling region late: window b/win reaches 0x0+0x1000 of it, "
                     "RAM or ROM only (data only), and at 0x800 is region late, a device's then")
              && strstr(log, "moving region late") && strstr(log, "disabling region ram")
              && strstr(log, "at 0x0 nothing is mapped then") && strstr(log, "moving region ram")
              && strstr(log, "mapping an alias of a device's region as dev-alias at 0x400+0x100 "
                        "(priority 2): window b/win")
              && strstr(log, "mapping rule over at 0x200+0x10"), "each said so: %s", log);
        if (r2)
            uam_instrument_remove(r2);
        CHECK(!uam_world_run(w, 10000000), "on to 10 us");
        const uam_remote_stats s1 = stats(&b, "win");
        CHECK(s1.reads > s0.reads && !s1.refused, "the window reads a's memory still");
        uam_world_free(w);
    }
}

/* A device of the owner (tests/boards/reset_peer.c) resets the reader every 3 of its ticks
 * while the reader is in a run, which on the turn runner is inside a catch-up only: the
 * reader in the middle of an access, its hart inside an instruction. Refused each time,
 * logged, the reader untouched: the run as the one whose device only counts, the
 * interpreter and the JIT. */
static uint64_t reset_inside(bool jit, bool try, unsigned *tried, unsigned *refused_n,
                             char *log, size_t loglen)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, OWNER), b = mk(w, "b", 400000000u, READER);
    reset_peer *rp = a.m ? reset_peer_new(a.m, "rp", b.m, CODE, 3, try) : NULL;
    uint64_t h = 0;
#ifdef UAM_TEST_THREADED   /* (the reader in a run on another thread is not a catch-up) */
    uam_world_add_turn_runner(w, "runner");
#endif
    if (!rp || win(&b, WINDOW, &a, 0, 0x1000, "win") != UAM_OK || uam_world_seal(w) != UAM_OK)
        goto out;
    uam_machine_set_jit(a.m, jit);
    uam_machine_set_jit(b.m, jit);
    log_capture();
    const bool stopped = uam_world_run(w, 20000000);
    snprintf(log, loglen, "%s", log_release());
    *tried = reset_peer_tried(rp);
    *refused_n = reset_peer_refused(rp);
    h = stopped ? 0 : fnv(fnv(fnv(fnv(UINT64_C(1469598103934665603), uam_machine_icount(a.m)),
                                  uam_machine_icount(b.m)), state_digest(a.m)), state_digest(b.m));
out:
    uam_world_free(w);
    return h;
}

static void test_reset_inside(void)
{
    for (int jit = 0; jit < 2; jit++) {
        unsigned t0, r0, t1, r1;
        static char l0[8192], l1[8192];
        const uint64_t ref = reset_inside(jit, false, &t0, &r0, l0, sizeof(l0));
        const uint64_t got = reset_inside(jit, true, &t1, &r1, l1, sizeof(l1));
        CHECK(ref && t0 > 0 && !r0, "%s: the owner's device inside the reader's catch-ups %u "
              "times", jit ? "JIT" : "interpreter", t0);
        CHECK(t1 == t0 && r1 == t1, "%s: each reset of the reader from there refused: %u of %u",
              jit ? "JIT" : "interpreter", r1, t1);
        CHECK(got == ref, "%s: the run as the one that resets nothing", jit ? "JIT" : "interpreter");
        CHECK(strstr(l1, "resetting b: it is in the middle of an access through a remote window, "
                     "whose owner runs"), "said so: %.300s", l1);
        printf("test_remote: reset inside%s: %u of the reader's resets refused\n",
               jit ? " (JIT)" : "", r1);
        digests = fnv(digests, ref);
    }
}

/* ---- refusals -------------------------------------------------------------------------- */

typedef void (*drawing)(uam_world *w, tm *a, tm *b, tm *c);

/* Seal a world of a, b, c with `draw` mapping its windows; the log of a refused sealing
 * (NULL if it sealed). */
static const char *refused(drawing draw)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 1000000000u, SPIN);
    tm c = mk(w, "c", 1000000000u, SPIN);
    log_capture();
    draw(w, &a, &b, &c);
    uam_status st = uam_world_seal(w);
    const char *log = log_release();
    uam_world_free(w);
    return st == UAM_OK ? NULL : log;
}

static void draw_ok(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w;
    win(b, WINDOW, a, 0, 0x1000, "win");
    win(c, WINDOW, b, 0x1000, 0x1000, "win");   /* a chain c -> b -> a */
    win(b, WIN2, a, 0x8000, 0x100, "win2");     /* two windows of b onto a */
}

static void draw_device(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w, (void)c;
    win(b, WINDOW, a, CLK, 0x100, "win");
}

static void draw_hole(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w, (void)c;
    win(b, WINDOW, a, 0xF000, 0x2000, "win");   /* past the end of a's RAM */
}

static void draw_over(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w, (void)c;
    uam_device *d = uam_device_new(a->m, "late", sizeof(clk), &clk_ops);
    uam_map_attrs at = { .prio = 1 };
    uam_space_map_device(uam_machine_space(a->m), d, 0x800, 0x100, &at);
    win(b, WINDOW, a, 0, 0x1000, "win");
}

static void draw_two(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w;
    win(b, WINDOW, a, 0, 0x1000, "win");
    win(c, WINDOW, a, 0, 0x1000, "win");
}

static void draw_cycle(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w, (void)c;
    win(b, WINDOW, a, 0, 0x1000, "win");
    win(a, WINDOW, b, 0, 0x1000, "win");
}

static void draw_cycle3(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w;
    win(b, WINDOW, a, 0, 0x1000, "win");
    win(c, WINDOW, b, 0, 0x1000, "win");
    win(a, WINDOW, c, 0, 0x1000, "win");
}

static void draw_overlap(uam_world *w, tm *a, tm *b, tm *c)
{
    (void)w, (void)c;
    win(b, CLK, a, 0, 0x1000, "win");   /* over b's clock device */
}

static void test_refusals(void)
{
    CHECK(!refused(draw_ok), "a chain and two windows of one reader onto one owner seal");
    const char *log = refused(draw_device);
    CHECK(log && strstr(log, "b/win (remote-window)") && strstr(log, "a/clk (test-clk)")
          && strstr(log, "data only") && strstr(log, "mapped over 0x10000000+0x100"),
          "onto a device region: %s", log ? log : "sealed");
    log = refused(draw_hole);
    CHECK(log && strstr(log, "b/win (remote-window)") && strstr(log, "at 0x10000 nothing is mapped"),
          "onto a hole: %s", log ? log : "sealed");
    log = refused(draw_over);
    CHECK(log && strstr(log, "b/win (remote-window)") && strstr(log, "a/late (test-clk)")
          && strstr(log, "mapped over 0x800+0x100"), "a device mapped over the range: %s",
          log ? log : "sealed");
    log = refused(draw_two);
    CHECK(log && strstr(log, "two machines have windows onto a") && strstr(log, "c/win")
          && strstr(log, "b/win"), "two readers of one owner: %s", log ? log : "sealed");
    log = refused(draw_cycle);
    CHECK(log && strstr(log, "form a cycle") && strstr(log, "a/win (remote-window)")
          && strstr(log, "b/win (remote-window)"), "a cycle of two: %s", log ? log : "sealed");
    log = refused(draw_cycle3);
    CHECK(log && strstr(log, "form a cycle back to c"), "a cycle of three: %s",
          log ? log : "sealed");
    log = refused(draw_overlap);
    CHECK(log && strstr(log, "b/win (remote-window)") && strstr(log, "b/clk (test-clk)")
          && strstr(log, "overlapping"), "over another region of the reader: %s",
          log ? log : "sealed");

    /* When the call is made. */
    uam_world *w = uam_world_new(), *w2 = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 1000000000u, SPIN);
    tm z = mk(w2, "z", 1000000000u, SPIN);
    log_capture();
    uam_status s1 = win(&b, WINDOW, &b, 0, 0x1000, "self");
    uam_status s2 = win(&b, WINDOW, &z, 0, 0x1000, "far");
    uam_status s3 = win(&b, WINDOW, &a, 0, 0, "empty");
    uam_status s4 = win(&b, WINDOW, &a, 0, 0x1000, "clk");
    log = log_release();
    CHECK(s1 == UAM_ERR_INVALID && strstr(log, "the owner is the reader's own machine"),
          "onto itself: %s", log);
    CHECK(s2 == UAM_ERR_INVALID && strstr(log, "a machine of another world"), "onto another "
          "world: %s", log);
    CHECK(s3 == UAM_ERR_INVALID && strstr(log, "not a range"), "an empty range");
    CHECK(s4 != UAM_OK, "a name taken in the reader");
    CHECK(win(&b, WINDOW, &a, 0, 0x1000, "win") == UAM_OK && uam_world_seal(w) == UAM_OK, "sealed");
    log_capture();
    uam_status s5 = win(&b, WIN2, &a, 0, 0x1000, "win2");
    uam_status s6 = uam_machine_remove_device(b.m, uam_brick_device(uam_machine_find(b.m, "win")));
    log = log_release();
    CHECK(s5 == UAM_ERR_SEALED && strstr(log, "sealed"), "after sealing: %s", log);
    CHECK(s6 == UAM_ERR_INVALID && strstr(log, "it is a remote window"), "removing it: %s", log);
    uam_brick *br = uam_machine_find(b.m, "win");
    CHECK(br && !strcmp(uam_brick_type_name(br), "remote-window")
          && uam_brick_kind(br) == UAM_KIND_DEVICE && !uam_machine_find(a.m, "win"),
          "a brick of the reader, kind device, type remote-window");
    uam_world_free(w);
    uam_world_free(w2);
}

/* ---- a tool's stops and steps (REDESIGN 21.2, 21.6) ------------------------------------- */

static unsigned tool_hits, tool_stop_at;

static uam_hook_action tool_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    (void)cpu;
    (void)pc;
    return ++tool_hits == tool_stop_at ? UAM_HOOK_STOP : UAM_HOOK_CONTINUE;
}

/* The owner a and the reader b at 1 GHz, the window onto a's first page; `hook_in` (0 a,
 * 1 b, -1 none): a pc hook on its loop that stops at its tool_stop_at-th pass; `steps`
 * steps of b of 777 instructions first. Runs to 100 us (taking back a stop of the hook's
 * that ended a run, as a tool does); the digest of both machines. *caught: a stop inside a
 * catch-up ended the run (and was not taken back). */
static uint64_t tool_run(int hook_in, unsigned steps, bool jit, bool *caught)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, OWNER), b = mk(w, "b", 1000000000u, READER);
    uint64_t h = 0;
    *caught = false;
    tool_hits = 0;
#ifdef UAM_TEST_THREADED   /* a tool's world: the turn runner (the tools refuse the threaded) */
    uam_world_add_turn_runner(w, "runner");
#endif
    if (!a.m || !b.m || win(&b, WINDOW, &a, 0, 0x1000, "win") != UAM_OK
        || uam_world_seal(w) != UAM_OK)
        goto out;
    uam_machine_set_jit(a.m, jit);
    uam_machine_set_jit(b.m, jit);
    uam_world_set_end(w, UAM_WORLD_END_FIRST);
    if (hook_in >= 0)
        uam_machine_add_pc_hook(hook_in ? b.m : a.m, CODE + (hook_in ? 8 : 4), tool_hook, NULL);
    for (unsigned i = 0; i < steps; i++) {
        bool done = false;
        const uint64_t before = uam_machine_icount(b.m);
        CHECK(uam_world_step(w, 1, 777, &done) && done
              && uam_machine_icount(b.m) == before + 777,
              "step %u of b: %llu instructions on", i,
              (unsigned long long)(uam_machine_icount(b.m) - before));
    }
    for (;;) {
        const bool ended = uam_world_run(w, 100000000);
        if (!ended)
            break;
        const int by = uam_world_ended_by(w);
        if (uam_world_caught_stop(w) >= 0) {
            CHECK(by == 0 && uam_world_caught_stop(w) == 1 && !uam_world_resume(w, 0),
                  "a stop inside a catch-up: of the owner, in its reader's turn, not taken back");
            *caught = true;
            break;
        }
        CHECK(by == hook_in && uam_world_reason(w, (unsigned)by) == UAM_STOP_HOOK
              && uam_world_resume(w, (unsigned)by), "the hook's stop taken back (%d)", by);
        if (by != hook_in)
            break;
    }
    h = fnv(fnv(fnv(fnv(UINT64_C(1469598103934665603), uam_machine_icount(a.m)),
                    uam_machine_icount(b.m)), state_digest(a.m)), state_digest(b.m));
out:
    uam_world_free(w);
    return h;
}

static void test_tools(void)
{
    bool caught;
    for (int jit = 0; jit < 2; jit++) {
        tool_stop_at = 0;
        const uint64_t ref = tool_run(-1, 0, jit, &caught);
        CHECK(ref && tool_run(-1, 20, jit, &caught) == ref,
              "steps of b, then the run: as the run without them (%016llx)",
              (unsigned long long)ref);
        /* (a hook is in the machine's snapshot: the references have it, never stopping) */
        const uint64_t ref_b = tool_run(1, 0, jit, &caught), ref_a = tool_run(0, 0, jit, &caught);
        unsigned took = 0, in_catch = 0;
        for (unsigned at = 100; at < 3000; at += 97) {
            tool_stop_at = at;
            took += tool_run(1, 0, jit, &caught) == ref_b && !caught;
        }
        CHECK(took == 30, "a stop of b's taken back goes on as the run without it: %u of 30",
              took);
        for (unsigned at = 100; at < 3000; at += 97) {
            tool_stop_at = at;
            const uint64_t d = tool_run(0, 0, jit, &caught);
            in_catch += caught;
            if (!caught)
                CHECK(d == ref_a, "a's stop at %u, taken back: as the run without it", at);
        }
        CHECK(in_catch > 0, "a's stops inside a catch-up: %u of 30", in_catch);
        printf("test_remote: tools%s: %u of a's 30 stops inside a catch-up\n", jit ? " (JIT)" : "",
               in_catch);
    }
    tool_stop_at = 0;
}

int main(void)
{
    test_exact();
    test_patch();
    test_order();
    test_fetch();
    test_nested();
    test_snapshot();
    test_reset();
    test_owner_map();
    test_reset_inside();
    test_refusals();
    test_tools();
    printf("test_remote: digest %016llx\n", (unsigned long long)digests);
    printf("test_remote: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}

/*
 * test_scanout.c - The scan-out presenter (uam/dev/scanout.h) and the tests' 3D device over the
 * 3D library (boards/gfxtoy.h), driven from outside on a machine whose hart only spins.
 *
 * The presenter: every colour format, layout and byte order gives the frame uam_gfx_read gives;
 * frames at multiples of the period, stamped with them; no DMA observer called, no register read
 * and the machine's state digest the one without it; pixels in a device's registers or in nothing
 * are black; nothing shown, a depth or unknown format, a surface with no pixels or too large
 * present no frame and are counted; the refusals.
 *
 * The device: what each command does and how long it is BUSY; the interrupt line; the refusals (a
 * command while BUSY, none such, a target too large, too many vertices, a bad program, a program
 * or a target in no memory); a snapshot taken while a draw is BUSY, restored into a new world and
 * into the machine that ran on: the same state at every later point; reset; and random registers,
 * commands and programs, with snapshots between: no crash, and a restored machine ends alike.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "gfxtoy.h"
#include "uam/clock.h"
#include "uam/dev/scanout.h"
#include "uam/gfx_ir.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"
#include "uam/video.h"
#include "uam/world.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                  \
        n_checks++;                                            \
        if (!(cond)) {                                         \
            n_failed++;                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                      \
            fputc('\n', stderr);                               \
        }                                                      \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

static uint64_t rng = 0x9E3779B97F4A7C15u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static uint32_t below(uint32_t n) { return rnd() % n; }

#define RAM_SIZE 0x100000u
#define TOY      0x10000000u
#define PERIOD   1000u

typedef struct rig {
    uam_world       *w;
    uam_machine     *m;
    uam_device      *toy;
    uam_video       *video;
    uam_instrument  *shows;
    uint8_t         *ram;
    int              irqs;      /* rises of the line */
    /* what the presenter is told is shown (when the rig's own) */
    uam_gfx_surface  s;
    bool             on;
} rig;

static bool rig_shown(void *ctx, uam_gfx_surface *s)
{
    const rig *r = ctx;
    *s = r->s;
    return r->on;
}

static void irq_sink(void *ctx, unsigned n, int level)
{
    (void)n;
    ((rig *)ctx)->irqs += level != 0;
}

enum { NO_PRESENTER, OF_RIG, OF_TOY };

static rig *rig_new(int presenter)
{
    rig *r = calloc(1, sizeof *r);
    r->m = tm_new(&uam_isa_rv32);
    r->w = uam_machine_world(r->m);
    uam_space *s = uam_machine_space(r->m);
    uam_space_map_ram(s, "ram", 0, RAM_SIZE);
    r->toy = test_gfxtoy_create(r->m, "gfxtoy", NULL, NULL, false);
    uam_space_map_device(s, r->toy, TOY, GFXTOY_SIZE, NULL);
    uam_wire(uam_line_of(&r->toy->brick, "irq"),
             uam_line_of(tm_receiver(r->m, "far", irq_sink, r, 1), "in0"));
    if (presenter) {
        r->video = uam_video_digest_create(r->w, "video");
        r->shows = uam_scanout_presenter_create(r->m, NULL, NULL,
            presenter == OF_TOY ? test_gfxtoy_shown : rig_shown,
            presenter == OF_TOY ? (void *)r->toy : (void *)r, r->video, PERIOD);
        CHECK(r->shows, "a presenter");
    }
    tm_seal_at(r->m, 0);
    r->ram = uam_bus_region(uam_machine_bus(r->m), "ram")->host;
    const uint32_t spin = 0x0000006Fu;
    memcpy(r->ram, &spin, 4);
    return r;
}

static void rig_free(rig *r)
{
    tm_free(r->m);
    free(r);
}

static void run_to(rig *r, uint64_t t)
{
    uam_machine_set_max_time(r->m, t);
    uam_machine_run(r->m, 0);
}

static uint64_t digest(rig *r)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(r->m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static uint64_t now(const rig *r) { return uam_clock_now(uam_machine_clock(r->m)); }

/* What is refused is said in an error line; the refusals here are expected. */
static void quiet(bool on) { uam_log_set_threshold(on ? (uam_log_level)-1 : UAM_LOG_WARN); }

/* ---- the presenter ------------------------------------------------------------------------- */

static bool ram_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    const rig *r = ctx;
    if (addr > RAM_SIZE || n > RAM_SIZE - addr)
        return false;
    memcpy(buf, r->ram + addr, n);
    return true;
}
static bool ram_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx; (void)addr; (void)buf; (void)n;
    return false;
}

static int dma_seen;
static void dma_observer(void *ctx, const uam_access *acc, const struct uam_region *r,
                         uint64_t addr, size_t len, bool is_write, uam_status st)
{
    (void)ctx; (void)acc; (void)r; (void)addr; (void)len; (void)is_write; (void)st;
    dma_seen++;
}

static size_t frames(rig *r, uam_video_mark *last)
{
    const size_t n = uam_video_digest_marks(r->video, NULL, 0);
    uam_video_mark *all = calloc(n + 1, sizeof *all);
    uam_video_digest_marks(r->video, all, n);
    if (n && last)
        *last = all[n - 1];
    free(all);
    return n;
}

static void test_presenter(void)
{
    static const uint8_t formats[] = { UAM_GFX_A8R8G8B8, UAM_GFX_A8B8G8R8, UAM_GFX_R8G8B8A8,
        UAM_GFX_B8G8R8A8, UAM_GFX_R5G6B5, UAM_GFX_A1R5G5B5, UAM_GFX_R5G5B5A1, UAM_GFX_A4R4G4B4 };
    rig *r = rig_new(OF_RIG), *plain = rig_new(NO_PRESENTER);
    uam_gfx *g = uam_gfx_create(&(uam_gfx_mem){ ram_read, ram_write, r });
    const int id = uam_space_add_dma_observer(uam_machine_space(r->m), dma_observer, NULL);
    for (uint32_t i = 0x1000; i < RAM_SIZE; i++)
        r->ram[i] = plain->ram[i] = (uint8_t)rnd();
    uint64_t t = 0;
    size_t want = 0;
    for (unsigned f = 0; f < UAM_ARRAY_LEN(formats); f++)
        for (unsigned swz = 0; swz <= 1; swz++)
            for (unsigned be = 0; be <= 1; be++) {
                const unsigned w = swz ? 64 : 1 + below(150), h = swz ? 32 : 1 + below(90);
                r->s = (uam_gfx_surface){ .addr = 0x1000 + 64 * below(1000),
                    .pitch = swz ? 0 : 4 * w + 64 * below(3), .w = (uint16_t)w, .h = (uint16_t)h,
                    .format = formats[f], .layout = swz ? UAM_GFX_SWIZZLED : UAM_GFX_LINEAR,
                    .endian = be ? UAM_ACC_BE : UAM_ACC_LE };
                r->on = true;
                uint32_t *px = calloc((size_t)w * h, 4);
                CHECK(uam_gfx_read(g, &r->s, NULL, px, w * 4) == UAM_OK, "read format %u", formats[f]);
                t += PERIOD;
                run_to(r, t + 1);
                want++;
                uam_video_mark last = { 0 };
                CHECK(frames(r, &last) == want && last.time == t, "frame %zu at %llu", want, ULL(t));
                CHECK(last.digest == uam_video_frame_digest(w, h, UAM_PIXEL_XRGB8888, px, w * 4),
                      "format %u, layout %u, %s: the picture", formats[f], swz, be ? "BE" : "LE");
                free(px);
            }
    CHECK(uam_scanout_presenter_skipped(r->shows) == 0, "none skipped");

    /* Half of it in RAM, half in no memory; and all of it in registers. */
    r->s = (uam_gfx_surface){ .addr = RAM_SIZE - 16 * 4 * 4, .pitch = 16 * 4, .w = 16, .h = 8,
                              .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_LE };
    uint32_t px[16 * 8] = { 0 };
    memcpy(px, r->ram + r->s.addr, 16 * 4 * 4);
    for (unsigned k = 0; k < 2; k++) {
        t += PERIOD;
        run_to(r, t + 1);
        uam_video_mark last = { 0 };
        CHECK(frames(r, &last) == ++want
              && last.digest == uam_video_frame_digest(16, 8, UAM_PIXEL_XRGB8888, px, 16 * 4),
              "%s: black", k ? "registers" : "no memory");
        r->s.addr = TOY;
        memset(px, 0, sizeof px);
    }

    /* Nothing it can present. */
    const uam_gfx_surface good = { .addr = 0x1000, .pitch = 256, .w = 8, .h = 8,
                                   .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_LE };
    for (unsigned k = 0; k < 7; k++) {
        r->s = good;
        r->on = k != 0;
        switch (k) {
        case 1: r->s.format = UAM_GFX_D16; break;
        case 2: r->s.format = UAM_GFX_D24S8; break;
        case 3: r->s.format = 0xEE; break;
        case 4: r->s.w = 0; break;
        case 5: r->s.h = UAM_SCANOUT_MAX_DIM + 1; break;
        case 6: r->s.layout = 9; break;
        }
        t += PERIOD;
        run_to(r, t + 1);
        CHECK(frames(r, NULL) == want && uam_scanout_presenter_skipped(r->shows) == k + 1,
              "case %u: no frame, counted", k);
    }
    CHECK(dma_seen == 0, "no DMA observer called (%d)", dma_seen);
    uam_space_remove_dma_observer(uam_machine_space(r->m), id);
    run_to(plain, t + 1);
    CHECK(digest(r) && digest(r) == digest(plain), "the machine's state is the one without it");
    CHECK(uam_scanout_presenter_skipped(NULL) == 0, "skipped of none");

    /* Removed, its stream is free again and nothing more comes. */
    uam_instrument_remove(r->shows);
    run_to(r, t + 3 * PERIOD);
    CHECK(frames(r, NULL) == want && !uam_backend_taker(&r->video->backend), "removed");
    uam_gfx_destroy(g);
    rig_free(plain);
    rig_free(r);

    /* Refusals. */
    quiet(true);
    uam_machine *m = tm_new(&uam_isa_rv32), *other = tm_new(&uam_isa_rv32);
    uam_video *v = uam_video_digest_create(uam_machine_world(m), "video");
    rig dummy = { 0 };
    CHECK(!uam_scanout_presenter_create(NULL, NULL, NULL, rig_shown, &dummy, v, 1), "no machine");
    CHECK(!uam_scanout_presenter_create(m, NULL, uam_machine_space(other), rig_shown, &dummy, v, 1),
          "another machine's space");
    CHECK(!uam_scanout_presenter_create(m, NULL, NULL, NULL, &dummy, v, 1), "no callback");
    CHECK(!uam_scanout_presenter_create(m, NULL, NULL, rig_shown, &dummy, NULL, 1), "no stream");
    CHECK(!uam_scanout_presenter_create(m, NULL, NULL, rig_shown, &dummy, v, 0), "no period");
    CHECK(uam_scanout_presenter_create(m, NULL, NULL, rig_shown, &dummy, v, 1), "one is made");
    CHECK(!uam_scanout_presenter_create(m, "second", NULL, rig_shown, &dummy, v, 1), "taken");
    quiet(false);
    tm_free(m);
    tm_free(other);
}

/* ---- the device ---------------------------------------------------------------------------- */

static void wr(rig *r, uint32_t off, uint32_t v)
{
    uam_space_write(uam_machine_space(r->m), TOY + off, 4, UAM_ACC_LE, v);
}
static uint32_t rd(rig *r, uint32_t off)
{
    uint64_t v = 0;
    uam_space_read(uam_machine_space(r->m), TOY + off, 4, UAM_ACC_LE, &v);
    return (uint32_t)v;
}

/* Ticks the command keeps it BUSY; its ERROR_CODE (0: none) in *error. */
static uint64_t go(rig *r, uint32_t command, uint32_t *error)
{
    const uint64_t t0 = now(r);
    uint64_t t = t0;
    wr(r, GFXTOY_STATUS, GFXTOY_DONE | GFXTOY_ERROR);
    wr(r, GFXTOY_COMMAND, command);
    while (rd(r, GFXTOY_STATUS) & GFXTOY_BUSY)
        run_to(r, ++t);
    *error = rd(r, GFXTOY_STATUS) & GFXTOY_ERROR ? rd(r, GFXTOY_ERROR_CODE) : 0;
    return t - t0 - 1;      /* a timer due at a run's limit fires in the run after it */
}

#define COLOR 0x10000u
#define DEPTH 0x40000u
#define CODE  0x60000u
#define VERTS 0x70000u

static void put_ins(uint8_t *p, const uam_gfx_ins *in)
{
    memcpy(p, in, sizeof *in);      /* the tests' hosts are little-endian, as memory here is */
}

/* A target of 64 x 48, a triangle over half of it, its programs in memory. */
static void set_up(rig *r)
{
    const uam_gfx_src in0 = { .file = UAM_GFX_FILE_INPUT, .index = 0, .swz = UAM_GFX_XYZW };
    const uam_gfx_src lit = { .file = UAM_GFX_FILE_LITERAL, .index = 0, .swz = UAM_GFX_XYZW };
    const uam_gfx_ins vp = { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
                             .src = { in0 } };
    const uam_gfx_ins fp = { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
                             .src = { lit } };
    const float verts[12] = { -1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1 }, color[4] = { 1, 0.5f, 0, 1 };
    put_ins(r->ram + CODE, &vp);
    put_ins(r->ram + CODE + 0x100, &fp);
    memcpy(r->ram + CODE + 0x100 + GFXTOY_INS_BYTES, color, sizeof color);
    memcpy(r->ram + VERTS, verts, sizeof verts);
    wr(r, GFXTOY_COLOR_ADDR, COLOR);
    wr(r, GFXTOY_COLOR_PITCH, 256);
    wr(r, GFXTOY_COLOR_SIZE, GFXTOY_WH(64u, 48u));
    wr(r, GFXTOY_COLOR_FORMAT, GFXTOY_FMT(UAM_GFX_A8R8G8B8, UAM_GFX_LINEAR, 0));
    wr(r, GFXTOY_CLEAR_COLOR, 0xFF203040u);
    wr(r, GFXTOY_CLEAR_WHAT, 1);
    wr(r, GFXTOY_VERTEX_ADDR, VERTS);
    wr(r, GFXTOY_VERTEX_STRIDE, 16);
    wr(r, GFXTOY_VERTEX_COUNT, 3);
    wr(r, GFXTOY_PRIMITIVE, UAM_GFX_TRIANGLES);
    wr(r, GFXTOY_INPUT(0), GFXTOY_IN(UAM_GFX_V_F32, 4, 0));
}

static uint32_t pixel(const rig *r, unsigned x, unsigned y)
{
    uint32_t v;
    memcpy(&v, r->ram + COLOR + y * 256 + x * 4, 4);
    return v;
}

static void load_programs(rig *r)
{
    uint32_t e;
    wr(r, GFXTOY_CODE_ADDR, CODE);
    wr(r, GFXTOY_CODE_SIZE, 1);
    CHECK(go(r, GFXTOY_LOAD_VERTEX, &e) == 51 && !e, "the vertex program: error %u", e);
    wr(r, GFXTOY_CODE_ADDR, CODE + 0x100);
    wr(r, GFXTOY_CODE_SIZE, 1 | 1u << 16);
    CHECK(go(r, GFXTOY_LOAD_FRAGMENT, &e) == 51 && !e, "the fragment program: error %u", e);
}

static void test_commands(void)
{
    rig *r = rig_new(OF_TOY);
    uint32_t e;
    CHECK(rd(r, GFXTOY_ID) == GFXTOY_ID_VALUE, "ID");
    set_up(r);
    CHECK(go(r, GFXTOY_CLEAR, &e) == 100 + 64 * 48 / 16 && !e, "clear: error %u", e);
    CHECK(pixel(r, 0, 0) == 0xFF203040u && pixel(r, 63, 47) == 0xFF203040u, "cleared");
    load_programs(r);
    const uint64_t t = go(r, GFXTOY_DRAW, &e);
    const uint32_t n = rd(r, GFXTOY_SAMPLES);
    CHECK(!e && n > 1300 && n < 1700 && t == 100 + 12 + n / 4, "draw: error %u, %u samples, %llu "
          "ticks", e, n, ULL(t));
    CHECK(pixel(r, 2, 40) == 0xFFFF8000u && pixel(r, 60, 4) == 0xFF203040u, "drawn: %08x %08x",
          pixel(r, 2, 40), pixel(r, 60, 4));
    CHECK(frames(r, NULL) == 0, "nothing is shown before a PRESENT");
    CHECK(go(r, GFXTOY_PRESENT, &e) == 10 && !e && rd(r, GFXTOY_FRAMES) == 1, "present");
    run_to(r, 10 * PERIOD + 1);
    uam_video_mark last = { 0 };
    CHECK(frames(r, &last) && last.digest == uam_video_frame_digest(64, 48, UAM_PIXEL_XRGB8888,
          r->ram + COLOR, 256), "shown");

    /* The line: enabled bits of STATUS. */
    CHECK(r->irqs == 0, "no interrupt unless enabled");
    wr(r, GFXTOY_ENABLE, GFXTOY_DONE);
    CHECK(r->irqs == 1, "DONE was set already");
    go(r, GFXTOY_PRESENT, &e);
    CHECK(r->irqs == 2, "and again at the end of a command");
    wr(r, GFXTOY_ENABLE, 0);

    /* A second command while BUSY: refused, the first goes on. */
    wr(r, GFXTOY_STATUS, GFXTOY_DONE | GFXTOY_ERROR);
    wr(r, GFXTOY_COMMAND, GFXTOY_CLEAR);
    wr(r, GFXTOY_COMMAND, GFXTOY_PRESENT);
    CHECK(rd(r, GFXTOY_STATUS) == (GFXTOY_BUSY | GFXTOY_ERROR)
          && rd(r, GFXTOY_ERROR_CODE) == GFXTOY_E_COMMAND && rd(r, GFXTOY_FRAMES) == 2, "busy");
    run_to(r, now(r) + 1000);
    CHECK(rd(r, GFXTOY_STATUS) == (GFXTOY_DONE | GFXTOY_ERROR), "the first ended");

    go(r, 77, &e);
    CHECK(e == GFXTOY_E_COMMAND, "no such command: %u", e);
    wr(r, GFXTOY_COLOR_SIZE, GFXTOY_WH(64u, GFXTOY_MAX_DIM + 1));
    go(r, GFXTOY_CLEAR, &e);
    CHECK(e == GFXTOY_E_STATE, "a target too large: %u", e);
    wr(r, GFXTOY_COLOR_SIZE, GFXTOY_WH(64u, 48u));
    wr(r, GFXTOY_VERTEX_COUNT, GFXTOY_MAX_VERTICES + 1);
    go(r, GFXTOY_DRAW, &e);
    CHECK(e == GFXTOY_E_STATE, "too many vertices: %u", e);
    wr(r, GFXTOY_VERTEX_COUNT, 3);
    wr(r, GFXTOY_COLOR_ADDR, 0x40000000u);
    go(r, GFXTOY_DRAW, &e);
    CHECK(e == GFXTOY_E_MEMORY && rd(r, GFXTOY_FAULT_ADDR) >= 0x40000000u, "no memory: %u at %08x",
          e, rd(r, GFXTOY_FAULT_ADDR));
    wr(r, GFXTOY_COLOR_ADDR, COLOR);
    wr(r, GFXTOY_CODE_ADDR, 0x40000000u);
    go(r, GFXTOY_LOAD_VERTEX, &e);
    CHECK(e == GFXTOY_E_MEMORY && rd(r, GFXTOY_FAULT_ADDR) == 0x40000000u, "code in no memory: %u", e);
    wr(r, GFXTOY_CODE_ADDR, CODE);
    wr(r, GFXTOY_CODE_SIZE, GFXTOY_MAX_INS + 1);
    go(r, GFXTOY_LOAD_VERTEX, &e);
    CHECK(e == GFXTOY_E_PROGRAM, "too long a program: %u", e);
    memset(r->ram + CODE, 0xFF, GFXTOY_INS_BYTES);
    wr(r, GFXTOY_CODE_SIZE, 1);
    go(r, GFXTOY_LOAD_VERTEX, &e);
    CHECK(e == GFXTOY_E_PROGRAM, "no program: %u", e);

    uam_machine_reset(r->m, 0);
    CHECK(rd(r, GFXTOY_STATUS) == 0 && rd(r, GFXTOY_FRAMES) == 0 && rd(r, GFXTOY_COLOR_ADDR) == 0
          && rd(r, GFXTOY_ID) == GFXTOY_ID_VALUE, "reset");
    rig_free(r);
}

/* Cut while a draw is BUSY. */
static void test_busy_cut(void)
{
    rig *r = rig_new(OF_TOY);
    uint32_t e;
    set_up(r);
    wr(r, GFXTOY_ENABLE, GFXTOY_DONE);
    go(r, GFXTOY_CLEAR, &e);
    load_programs(r);
    wr(r, GFXTOY_STATUS, GFXTOY_DONE);
    const uint64_t t = now(r);
    wr(r, GFXTOY_COMMAND, GFXTOY_DRAW);
    run_to(r, t + 100);
    CHECK(rd(r, GFXTOY_STATUS) == GFXTOY_BUSY, "cut while BUSY");
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "a snapshot while BUSY: %s", uam_snapshot_error());
    rig *q = rig_new(OF_TOY);
    CHECK(s && uam_snapshot_restore(q->m, s) == UAM_OK, "restored: %s", uam_snapshot_error());
    uint64_t after[4];
    for (unsigned pass = 0; pass < 3; pass++) {     /* on; a new world; back, and on again */
        rig *x = pass == 1 ? q : r;
        if (pass == 2)
            CHECK(uam_snapshot_restore(r->m, s) == UAM_OK, "back in the same machine");
        for (unsigned k = 0; k < 4; k++) {
            run_to(x, t + 150 + k * 200);
            if (k == 2) {       /* the restored programs draw */
                go(x, GFXTOY_DRAW, &e);
                CHECK(!e, "a draw after it: %u", e);
                go(x, GFXTOY_PRESENT, &e);
            }
            const uint64_t d = digest(x);
            if (pass == 0)
                after[k] = d;
            CHECK(d && d == after[k], "pass %u, point %u: another state", pass, k);
        }
        CHECK(rd(x, GFXTOY_STATUS) & GFXTOY_DONE, "it ended");
    }
    uam_snapshot_free(s);
    rig_free(q);
    rig_free(r);
}

/* Anything a guest may write. */
static void random_step(rig *r)
{
    static const uint32_t commands[] = { GFXTOY_CLEAR, GFXTOY_DRAW, GFXTOY_DRAW, GFXTOY_PRESENT,
                                         GFXTOY_LOAD_VERTEX, GFXTOY_LOAD_FRAGMENT };
    switch (below(8)) {
    case 0:         /* a register, anything */
        wr(r, 4 * below(GFXTOY_SIZE / 4), below(3) ? rnd() : below(256));
        break;
    case 1:         /* a small target somewhere */
        wr(r, GFXTOY_COLOR_ADDR, 0x1000 + 4 * below(0x30000));
        wr(r, GFXTOY_COLOR_SIZE, GFXTOY_WH(1 + below(80), 1 + below(80)));
        break;
    case 2:
        wr(r, below(2) ? GFXTOY_COLOR_FORMAT : GFXTOY_TEXTURE_FORMAT,
           GFXTOY_FMT(below(20), below(4), below(2)));
        break;
    case 3: {       /* an instruction changed, one byte of it */
        const uint32_t at = CODE + (below(2) ? 0x100 : 0) + below(GFXTOY_INS_BYTES + 16);
        const uint8_t v = (uint8_t)(below(2) ? rnd() : below(16));
        uam_space_write(uam_machine_space(r->m), at, 1, UAM_ACC_LE, v);
        break;
    }
    case 4:
        set_up(r);
        break;
    case 5: {
        const uint32_t n = 1 + below(2);
        wr(r, GFXTOY_CODE_ADDR, CODE + 0x100 * below(2));
        wr(r, GFXTOY_CODE_SIZE, n | below(3) << 16);
        break;
    }
    default:
        run_to(r, now(r) + below(4) * 400);
        wr(r, GFXTOY_COMMAND, commands[below(UAM_ARRAY_LEN(commands))]);
        break;
    }
}

static void test_random(unsigned rounds, unsigned steps)
{
    quiet(true);
    rig *r = rig_new(OF_TOY), *q = rig_new(OF_TOY);
    uint64_t samples = 0;
    for (unsigned i = 0; i < rounds; i++) {
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "round %u: a snapshot", i);
        const uint64_t seed = rng;
        for (unsigned k = 0; k < steps; k++) {
            random_step(r);
            samples += rd(r, GFXTOY_SAMPLES);
        }
        const uint64_t end = rng;
        rng = seed;
        CHECK(uam_snapshot_restore(q->m, s) == UAM_OK, "round %u: restored", i);
        for (unsigned k = 0; k < steps; k++)
            random_step(q);
        CHECK(rng == end && digest(r) == digest(q), "round %u: another state", i);
        uam_snapshot_free(s);
    }
    CHECK(samples > 10000, "it drew (%llu)", ULL(samples));
    quiet(false);
    rig_free(q);
    rig_free(r);
}

int main(void)
{
    test_presenter();
    test_commands();
    test_busy_cut();
    test_random(60, 60);
    printf("test_scanout: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed != 0;
}

/*
 * test_gfx_stream.c - The capture stream of the 3D library (uam/gfx_stream.h).
 *
 * Random sessions of clears, draws and shown surfaces with every part of the state, programs,
 * textures in every layout (among them surfaces drawn before), vertex streams, index buffers and
 * inline vertices, memory that is not there, and a guest that writes memory in between. After each
 * call three things are held against each other: a context with a capture, one without over a copy
 * of the memory, and the reference rasteriser over the reader of the stream: the same bytes in every
 * surface the call named, the same counts. No byte is read that the stream never gave.
 *
 * Memory that cannot be written; what is sent for memory that did not change (nothing); more programs
 * than slots; a restore in the middle, followed by the reader that was there and by one that begins at
 * the RESET; a context that draws nothing; a writer that closes. The bytes themselves: their hash is the
 * golden one (tests/unit/gfx_stream_golden.txt) on every host.
 *
 * Bytes that are no stream: every beginning of one, versions, changed, cut, joined and made-up
 * ones. The reader refuses or plays them; run it under the sanitizers.
 *
 *   test_gfx_stream GOLDEN | --write FILE
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx_stream.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && ++n_failed <= 50) {                                 \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)
#define ULL(x) ((unsigned long long)(x))

static uint64_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static unsigned below(unsigned n) { return rnd() % n; }
static bool one_in(unsigned n) { return !below(n); }

/* ---- memory ---------------------------------------------------------------------------------- */

#define SIZE   0x80000u
#define VERTS  0x60000u         /* vertices and indices from here on, no surface */
#define HOLE   0x2A040u         /* not there */
#define HOLE_E 0x2C100u
#define ROM    0x50000u         /* cannot be written, where `rom` is on */
#define ROM_E  0x58000u

typedef struct mem {
    uint8_t  ram[SIZE];
    bool     rom;
    uint64_t reads;
} mem;

static bool there(uint64_t addr, size_t n)
{
    return addr < SIZE && n <= SIZE - addr && (addr + n <= HOLE || addr >= HOLE_E);
}
static bool mem_peek(void *ctx, uint64_t addr, void *buf, size_t n)
{
    if (!there(addr, n))
        return false;
    memcpy(buf, ((mem *)ctx)->ram + addr, n);
    return true;
}
static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    ((mem *)ctx)->reads++;
    return mem_peek(ctx, addr, buf, n);
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    mem *m = ctx;
    if (!there(addr, n) || (m->rom && addr < ROM_E && addr + n > ROM))
        return false;
    memcpy(m->ram + addr, buf, n);
    return true;
}

/* ---- the stream, and its reader ------------------------------------------------------------------ */

typedef struct tape {
    uint8_t *bytes;
    size_t   n, room, fed;
    size_t   closes_at;         /* the writer says no from here on; 0: never */
    int      after;             /* calls after it said no */
    int      flushes, ended;
    mem     *m;
} tape;

static bool tape_write(void *ctx, const void *bytes, size_t n)
{
    tape *t = ctx;
    if (t->closes_at && t->n >= t->closes_at) {
        t->after++;
        return false;
    }
    if (t->n + n > t->room) {
        t->room = 2 * (t->n + n);
        t->bytes = realloc(t->bytes, t->room);
        if (!t->bytes)
            abort();
    }
    memcpy(t->bytes + t->n, bytes, n);
    t->n += n;
    return true;
}
static void tape_flush(void *ctx) { ((tape *)ctx)->flushes++; }
static void tape_ended(void *ctx) { ((tape *)ctx)->ended++; }
static bool tape_peek(void *ctx, uint64_t addr, void *buf, size_t n)
{
    const tape *t = ctx;
    if (t->closes_at && t->n >= t->closes_at && t->after)
        ((tape *)ctx)->after++;
    return mem_peek(t->m, addr, buf, n);
}

typedef struct screen {
    uam_gfx_reader *r;
    uam_gfx        *g;
    uam_gfx_counts  counts;         /* the last draw's */
    int             clears, draws, resets, presents, made, gone;
    uint64_t        time;
    uam_gfx_surface shown;
    bool            careful;        /* only what is cheap */
} screen;

static uint64_t pixels(const uam_gfx_state *s)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < s->ncolor && i < UAM_GFX_MAX_COLOR; i++)
        n += (uint64_t)s->color[i].w * s->color[i].h;
    return n + (uint64_t)s->depth.w * s->depth.h;
}
static void on_reset(void *ctx) { ((screen *)ctx)->resets++; }
static void on_program(void *ctx, const uam_gfx_program *p, bool made)
{
    screen *c = ctx;
    const uam_gfx_code code = uam_gfx_program_code(p);
    CHECK(code.nins && uam_gfx_program_ins(p, code.nins - 1).op < UAM_GFX_OP_COUNT, "a program");
    c->made += made;
    c->gone += !made;
}
static void on_clear(void *ctx, const uam_gfx_state *s, unsigned what, const float rgba[4], uint32_t zs)
{
    screen *c = ctx;
    c->clears++;
    if (!c->careful || pixels(s) < 100000)
        CHECK(uam_gfx_clear(c->g, s, what, rgba, zs) != UAM_ERR_INVALID, "a clear is refused");
}
static void on_draw(void *ctx, const uam_gfx_state *s, const uam_gfx_program *vp,
                    const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    screen *c = ctx;
    c->draws++;
    if (!c->careful || (pixels(s) < 100000 && d->count < 300))
        CHECK(uam_gfx_draw(c->g, s, vp, fp, k, d, &c->counts) != UAM_ERR_INVALID, "a draw is refused");
}
static void on_present(void *ctx, uint64_t time, const uam_gfx_surface *s)
{
    screen *c = ctx;
    c->presents++;
    c->time = time;
    c->shown = *s;
}

static screen *screen_new(void)
{
    screen *c = calloc(1, sizeof *c);
    c->r = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = c, .reset = on_reset, .clear = on_clear,
        .program = on_program, .draw = on_draw, .present = on_present, .max_memory = 1 << 26,
        .max_vertices = 1 << 20 });
    const uam_gfx_mem m = uam_gfx_reader_mem(c->r);
    c->g = uam_gfx_create(&m);
    return c;
}
static void screen_free(screen *c)
{
    uam_gfx_destroy(c->g);
    uam_gfx_reader_destroy(c->r);
    free(c);
}
/* What the tape has gained, in pieces. */
static void feed(tape *t, screen *c)
{
    uam_status st = UAM_OK;
    while (t->fed < t->n && st == UAM_OK) {
        size_t n = one_in(3) ? 1 + below(20) : 1 + below(100000);
        n = n < t->n - t->fed ? n : t->n - t->fed;
        st = uam_gfx_reader_feed(c->r, t->bytes + t->fed, n);
        t->fed += n;
    }
    CHECK(st == UAM_OK && !uam_gfx_reader_error(c->r), "record %llu: %s",
          ULL(uam_gfx_reader_records(c->r)), uam_gfx_reader_error(c->r));
}

/* ---- programs ------------------------------------------------------------------------------------- */

#define SRC(f, i, ...) { .file = UAM_GFX_FILE_##f, .index = (i), .swz = UAM_GFX_XYZW, __VA_ARGS__ }
#define NVP 5u
#define NFP 8u
static uam_gfx_program *vps[NVP], *fps[NFP];

static uam_gfx_program *program(unsigned stage, const uam_gfx_ins *ins, unsigned n, const float *lits,
                                unsigned nlits)
{
    char why[160] = "";
    uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)stage, .ins = ins,
        .nins = n, .lits = lits, .nlits = nlits }, why, sizeof why);
    CHECK(p, "program: %s", why);
    return p;
}

static void make_programs(void)
{
    for (unsigned i = 0; i < NVP; i++) {
        uam_gfx_ins ins[4] = { { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
                                 .src = { SRC(INPUT, i == 4 ? 9 : 0) } } };
        for (unsigned a = 0; a < 3; a++)
            ins[1 + a] = (uam_gfx_ins){ .op = UAM_GFX_OP_MAD, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
                .dst = (uint16_t)(1 + a), .src = { SRC(INPUT, (uint16_t)(1 + (a + i) % 4)),
                    SRC(CONST, (uint16_t)(a * i * 7)), SRC(LITERAL, (uint16_t)(a & 1)) } };
        const float lits[8] = { 0.1f, 0.2f, (float)i / 8, 1, 0, 0.5f, 0.25f, 0.5f };
        vps[i] = program(UAM_GFX_STAGE_VERTEX, ins, 4, lits, 2);
    }
    static const uint8_t shape[4] = { UAM_GFX_TEX_2D, UAM_GFX_TEX_CUBE, UAM_GFX_TEX_1D, UAM_GFX_TEX_2D };
    for (unsigned i = 0; i < NFP; i++) {
        const uint8_t u = (uint8_t)(i < 4 ? i : i == 4 ? 15 : 0);
        const uam_gfx_ins ins[5] = {
            { .op = UAM_GFX_OP_TEX, .file = UAM_GFX_FILE_TEMP, .mask = 15, .unit = u,
              .target = shape[u & 3], .src = { SRC(INPUT, 0) } },
            { .op = i & 1 ? UAM_GFX_OP_MUL : UAM_GFX_OP_ADD, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
              .dst = UAM_GFX_OUT_COLOR(0), .src = { SRC(TEMP, 0), SRC(INPUT, 1) } },
            { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
              .dst = UAM_GFX_OUT_COLOR(1), .src = { SRC(CONST, (uint16_t)(3 * i)) } },
            { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 7, .dst = UAM_GFX_OUT_COLOR(2),
              .src = { SRC(INPUT, 2, .neg = 1) } },
            { .op = UAM_GFX_OP_TXL, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .unit = 3,
              .scale = -1, .sat = 1, .dst = UAM_GFX_OUT_COLOR(3), .target = UAM_GFX_TEX_2D,
              .src = { SRC(INPUT, 1) } },
        };
        /* 5: nothing sampled, 6: no program of more than two, 7: two units */
        fps[i] = program(UAM_GFX_STAGE_FRAGMENT, i == 5 ? ins + 2 : ins, i == 5 ? 2 : i == 7 ? 5 : 3,
                         NULL, 0);
    }
}

/* ---- random calls ------------------------------------------------------------------------------------ */

/* Compilers call what stands in one list, or on both sides of an operator, in the order they like:
 * here every random number is a statement, or the golden bytes would be one compiler's. */
static float unit(void) { return (float)below(1001) / 1000; }
static uint8_t byte(unsigned n) { return (uint8_t)below(n); }
static uint8_t order(void) { return one_in(3) ? UAM_ACC_BE : UAM_ACC_LE; }
static void units(float *v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        v[i] = unit();
}

static uam_gfx_surface random_surface(bool depth, unsigned w, unsigned h)
{
    static const uint8_t color[] = { UAM_GFX_A8R8G8B8, UAM_GFX_A8R8G8B8, UAM_GFX_RGBA32F,
        UAM_GFX_A8B8G8R8, UAM_GFX_R8G8B8A8, UAM_GFX_B8G8R8A8, UAM_GFX_R5G6B5, UAM_GFX_A1R5G5B5,
        UAM_GFX_R5G5B5A1, UAM_GFX_A4R4G4B4 };
    uam_gfx_surface s = { .w = (uint16_t)w, .h = (uint16_t)h, .endian = order() };
    s.format = depth ? (one_in(3) ? UAM_GFX_D16 : UAM_GFX_D24S8) : color[below(sizeof color)];
    const uint32_t row = w * (uint32_t)uam_gfx_format_size(s.format);
    s.pitch = row + 16 * below(3);
    if (!(w & (w - 1)) && !(h & (h - 1)) && one_in(2))
        s.layout = UAM_GFX_SWIZZLED;
    s.addr = 64 * below((VERTS - 40 * 40 * 16 - 40 * 32) / 64);
    if (one_in(12))
        s.addr = HOLE - 64 * below(20);
    return s;
}

static uam_gfx_texture random_texture(unsigned shape)
{
    uam_gfx_texture t = { .shape = (uint8_t)shape };
    t.endian = order();
    t.format = (uint8_t)(1 + below(UAM_GFX_BC3));
    t.layout = byte(3);
    t.levels = byte(8);
    t.wrap_s = byte(4);
    t.wrap_t = byte(4);
    t.mag = byte(2);
    t.min = byte(2);
    t.mip = byte(3);
    t.lod_clamp = byte(2);
    t.lod_bias = unit() - 0.5f;
    t.lod_max = 3 * unit();
    units(t.border, 4);
    t.face_pitch = 64 * below(100);
    if (t.format == UAM_GFX_D16 || t.format == UAM_GFX_D24S8)
        t.format = UAM_GFX_A8R8G8B8;
    for (unsigned i = 0; i < 4; i++)
        t.remap[i] = one_in(3) ? byte(7) : 0;
    const bool power = t.layout == UAM_GFX_SWIZZLED;
    t.w = (uint16_t)(power ? 1u << below(6) : 1 + below(40));
    t.h = (uint16_t)(shape == UAM_GFX_TEX_CUBE ? t.w : shape == UAM_GFX_TEX_1D ? 1
                     : power ? 1u << below(6) : 1 + below(40));
    t.pitch = t.w * 16u + 16 * below(3);
    t.addr = 16 * below(VERTS / 16 - 0x1400);
    return t;
}

static uam_gfx_state random_state(void)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    const bool power = one_in(3);
    const unsigned w = power ? 1u << below(6) : 1 + below(40), h = power ? 1u << below(6)
                                                                         : 1 + below(40);
    s.ncolor = (uint8_t)(one_in(3) ? below(5) : 1);
    for (unsigned i = 0; i < s.ncolor; i++)
        s.color[i] = random_surface(false, w, h);
    if (!s.ncolor || one_in(2))
        s.depth = random_surface(true, w, h);
    s.scissor_on = one_in(3);
    s.scissor.x = byte(8);
    s.scissor.y = byte(8);
    s.scissor.w = (uint16_t)(1 + below(60));
    s.scissor.h = (uint16_t)(1 + below(60));
    s.cull = one_in(4) ? byte(4) : 0;
    s.front = byte(2);
    s.clip_z = byte(2);
    s.provoking = byte(2);
    s.flat = one_in(3) ? rnd() : 0;
    s.viewport = (uam_gfx_viewport){ 0, (float)h, (float)w, -(float)h, 0.25f * unit(), 1 };
    s.depth_test.test = byte(2);
    s.depth_test.write = byte(2);
    s.depth_test.func = (uint8_t)(1 + below(7));
    s.depth_offset.slope = unit() - 0.5f;
    s.depth_offset.steps = (float)below(9) - 4;
    s.alpha_test.test = one_in(5);
    s.alpha_test.func = byte(8);
    s.alpha_test.ref = unit();
    s.stencil_test = byte(3);
    for (unsigned i = 0; i < 2; i++) {
        uam_gfx_stencil *t = &s.stencil[i];
        t->func = (uint8_t)(1 + below(7));
        t->ref = byte(256);
        t->mask = byte(256);
        t->keep = one_in(3) ? byte(256) : 0;
        t->fail = byte(8);
        t->zfail = byte(8);
        t->zpass = byte(8);
    }
    s.blend.on = one_in(2) ? byte(16) : 0;
    s.blend.op_rgb = byte(5);
    s.blend.op_a = byte(5);
    s.blend.src_rgb = byte(15);
    s.blend.dst_rgb = byte(14);
    s.blend.src_a = byte(15);
    s.blend.dst_a = byte(14);
    units(s.blend.constant, 4);
    for (unsigned i = 0; i < 4; i++)
        s.color_keep[i] = one_in(4) ? byte(16) : 0;
    s.tex[0] = random_texture(UAM_GFX_TEX_2D);
    s.tex[1] = random_texture(UAM_GFX_TEX_CUBE);
    s.tex[2] = random_texture(UAM_GFX_TEX_1D);
    s.tex[3] = random_texture(UAM_GFX_TEX_2D);
    if (one_in(4))
        s.tex[15] = random_texture(UAM_GFX_TEX_2D);
    return s;
}

/* The buffers: a table of vertices as binary32 vectors and as bytes, and a table of indices. */
#define ELEMENTS 400u
#define POS      VERTS
#define BYTES    (VERTS + 0x8000)
#define INDICES  (VERTS + 0x10000)

static void fill(mem *m)
{
    for (uint32_t i = 0; i < SIZE; i++)
        m->ram[i] = (uint8_t)rnd();
    for (uint32_t i = 0; i < ELEMENTS; i++) {
        const float w = one_in(8) ? 0.1f + unit() : 1;
        float v[4];
        units(v, 3);
        v[0] = (2.6f * v[0] - 1.3f) * w;
        v[1] = (2.6f * v[1] - 1.3f) * w;
        v[2] *= w;
        v[3] = w;
        memcpy(m->ram + POS + i * 16, v, 16);
    }
}

typedef struct call {
    uam_gfx_state     s;
    uam_gfx_draw_info d;
    uam_gfx_consts    k;
    unsigned          vp, fp;       /* a number + 1, or 0 */
} call;
static float inputs[3000 * 4 * 4], fixed[16 * 4], consts[2][300 * 4];

static call random_draw(bool only)
{
    call c = { .s = random_state() };
    uam_gfx_state *s = &c.s;
    c.d.prim = byte(3);
    c.d.count = one_in(6) ? below(200) : below(20);
    c.vp = one_in(4) ? 0 : 1 + below(NVP);
    c.fp = one_in(5) ? 0 : 1 + below(NFP);
    const unsigned how = below(3);
    if (how) {                      /* streams */
        s->stream[0] = (uam_gfx_stream){ .addr = POS, .type = UAM_GFX_V_F32, .endian = UAM_ACC_LE };
        s->stream[0].stride = one_in(9) ? 512 : 16;
        s->stream[0].ncomp = (uint8_t)(3 + below(2));
        for (unsigned i = 1; i < 5; i++) {
            uam_gfx_stream *t = &s->stream[i];
            if (one_in(4))
                continue;
            t->addr = BYTES + below(64);
            t->type = (uint8_t)(2 + below(6));
            t->stride = below(40);
            t->ncomp = 3;
            t->divisor = one_in(4) ? 1 + below(3) : 0;
            t->endian = order();
        }
        c.d.first = one_in(3) ? below(100) : 0;
        c.d.instance = below(12);
    }
    if (how == 2) {                 /* with indices */
        c.d.index.addr = INDICES + 2 * below(100);
        c.d.index.type = (uint8_t)(1 + below(2));
        c.d.index.endian = order();
        /* among the targets: not where they are not drawn */
        if (!only && one_in(9))
            c.d.index.addr = HOLE - 2 * below(20);
    } else if (!how) {
        c.d.ninputs = (uint8_t)(1 + below(4));
        c.d.inputs = inputs;
        if (one_in(5))
            c.d.count = 300 + below(2700);
        for (uint32_t i = 0; i < c.d.count * c.d.ninputs * 4; i++)
            inputs[i] = i % (c.d.ninputs * 4u) == 3 ? 1 : 2.4f * unit() - 1.2f;
    }
    if (!how || one_in(3)) {
        c.d.fixed = fixed;
        units(fixed, 64);
    }
    if (!one_in(6)) {
        c.k = (uam_gfx_consts){ .vertex = consts[0], .fragment = consts[1] };
        c.k.nvertex = below(300);
        c.k.nfragment = below(300);
        for (unsigned i = below(8); i; i--) {
            float *v = consts[below(2)];
            v += below(1200);
            *v = 2 * unit() - 0.5f;
        }
    }
    return c;
}

/* ---- comparing ----------------------------------------------------------------------------------------- */

/* The bytes of a surface in two memories; the first difference, or 0. */
static uint64_t differs(const uam_gfx_mem *a, const uam_gfx_mem *b, const uam_gfx_surface *s)
{
    const uint32_t row = s->w * (uint32_t)uam_gfx_format_size(s->format);
    for (unsigned y = 0; y < s->h; y++) {
        const uint64_t at = s->addr + (uint64_t)y * (s->layout == UAM_GFX_LINEAR ? s->pitch : row);
        uint8_t p[640], q[640];
        for (uint32_t i = 0; i < row; i += 2) {
            const bool ra = a->read(a->ctx, at + i, p, 2), rb = b->read(b->ctx, at + i, q, 2);
            if (ra != rb || (ra && memcmp(p, q, 2)))
                return at + i;
        }
    }
    return 0;
}

static bool same_counts(const uam_gfx_counts *a, const uam_gfx_counts *b)
{
    return a->samples == b->samples && a->faults == b->faults && a->fault_addr == b->fault_addr &&
           a->stopped == b->stopped;
}

/* ---- sessions -------------------------------------------------------------------------------------------- */

enum { ONLY = 1, ROMS = 2, RESTORES = 4 };

typedef struct session {
    mem      m, plain, saved;
    uam_gfx *g, *h;             /* over m, with a capture; over plain, without */
    tape     t;
    screen  *c;
    bool     only;
    int      drawn;
} session;

static session *begin(uint64_t seed, unsigned flags)
{
    session *x = calloc(1, sizeof *x);
    rng = seed;
    fill(&x->m);
    x->m.rom = x->plain.rom = flags & ROMS;
    memcpy(x->plain.ram, x->m.ram, SIZE);
    x->only = flags & ONLY;
    x->t.m = &x->m;
    x->g = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, &x->m });
    x->h = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, &x->plain });
    x->c = screen_new();
    uam_gfx_set_capture_only(x->g, x->only);
    CHECK(uam_gfx_capture_begin(x->g, &(uam_gfx_capture){ .write = tape_write, .flush = tape_flush,
        .peek = tape_peek, .ended = tape_ended, .ctx = &x->t }) == UAM_OK, "begin");
    memset(consts, 0, sizeof consts);
    return x;
}

static void end(session *x)
{
    uam_gfx_destroy(x->g);
    CHECK(x->t.ended == 1, "the end is told");
    if (!x->t.closes_at) {
        feed(&x->t, x->c);
        CHECK(uam_gfx_reader_ended(x->c->r), "the stream ends");
        CHECK(uam_gfx_reader_unknown(x->c->r) == 0, "%llu bytes the stream never gave",
              ULL(uam_gfx_reader_unknown(x->c->r)));
    }
    uam_gfx_destroy(x->h);
    screen_free(x->c);
    free(x->t.bytes);
    free(x);
}

/* The guest writes: the same into both memories. */
static void guest_writes(session *x)
{
    for (unsigned k = below(4); k; k--) {
        const uint32_t at = below(SIZE - 300), most = one_in(4) ? 300 : 12, n = 1 + below(most);
        const uint8_t v = (uint8_t)rnd();
        for (uint32_t i = 0; i < n; i++) {
            if (at + i >= POS && at + i < POS + ELEMENTS * 16)
                continue;           /* the positions stay sound */
            /* another value than what was there: one that is the same is not seen to be written */
            x->m.ram[at + i] = (uint8_t)(x->m.ram[at + i] + 1 + v % 200);
            x->plain.ram[at + i] = x->m.ram[at + i];
        }
    }
    if (one_in(3))                  /* small indices, now and then a wild one */
        for (uint32_t i = 0; i < 400; i++) {
            const uint32_t v = one_in(300) ? rnd() : below(ELEMENTS - 100);
            x->m.ram[INDICES + i * 2] = x->plain.ram[INDICES + i * 2] = (uint8_t)v;
            x->m.ram[INDICES + i * 2 + 1] = x->plain.ram[INDICES + i * 2 + 1] = (uint8_t)(v >> 8);
        }
}

static void compare(session *x, const uam_gfx_surface *s, const char *what)
{
    const uam_gfx_mem a = { mem_peek, mem_write, &x->plain }, b = uam_gfx_reader_mem(x->c->r);
    const uint64_t at = differs(&a, &b, s);
    CHECK(!at, "%s: the reader's memory differs at %llx", what, ULL(at));
}

static void step(session *x)
{
    guest_writes(x);
    x->m.reads = x->plain.reads = 0;
    const unsigned what = below(20);
    if (what < 5) {
        const uam_gfx_state s = random_state();
        unsigned set = rnd() & ((1u << s.ncolor) - 1);
        if (s.depth.format && one_in(2))
            set |= UAM_GFX_CLEAR_DEPTH;
        if (s.depth.format == UAM_GFX_D24S8 && one_in(2))
            set |= UAM_GFX_CLEAR_STENCIL;
        float rgba[4];
        units(rgba, 4);
        const uint32_t zs = rnd();
        const uam_status a = uam_gfx_clear(x->g, &s, set, rgba, zs);
        const uam_status b = uam_gfx_clear(x->h, &s, set, rgba, zs);
        CHECK(b != UAM_ERR_INVALID && a == (x->only ? UAM_OK : b), "clear: %d, %d", (int)a, (int)b);
        feed(&x->t, x->c);
        for (unsigned i = 0; !x->m.rom && i < s.ncolor; i++)
            if (set >> i & 1)
                compare(x, &s.color[i], "a cleared target");
        if (!x->m.rom && set >> 8)
            compare(x, &s.depth, "a cleared depth");
    } else if (what < 17) {
        const call c = random_draw(x->only);
        const uam_gfx_program *vp = c.vp ? vps[c.vp - 1] : NULL, *fp = c.fp ? fps[c.fp - 1] : NULL;
        uam_gfx_counts a, b;
        const int before = x->c->draws;
        const uam_status p = uam_gfx_draw(x->g, &c.s, vp, fp, &c.k, &c.d, &a);
        const uam_status q = uam_gfx_draw(x->h, &c.s, vp, fp, &c.k, &c.d, &b);
        CHECK(q != UAM_ERR_INVALID, "a draw is refused");
        if (x->only)
            CHECK(p == UAM_OK && a.samples == (c.d.count >= 3) && !a.faults, "drawn by nobody");
        else
            CHECK(p == q && same_counts(&a, &b), "draw: %d, %d", (int)p, (int)q);
        feed(&x->t, x->c);
        CHECK(x->c->draws == before + (c.d.count >= 3), "a draw");
        if (c.d.count >= 3 && !x->m.rom) {
            CHECK(same_counts(&x->c->counts, &b), "the reader's: %llu pixels, %llu faults; %llu, %llu",
                  ULL(x->c->counts.samples), ULL(x->c->counts.faults), ULL(b.samples), ULL(b.faults));
            for (unsigned i = 0; i < c.s.ncolor; i++)
                compare(x, &c.s.color[i], "a target");
            if (c.s.depth.format)
                compare(x, &c.s.depth, "the depth");
        }
        x->drawn += b.samples > 0;
    } else {
        const bool depth = one_in(6);
        const unsigned w = 1 + below(40), h = 1 + below(40);
        const uam_gfx_surface s = random_surface(depth, w, h);
        const uint64_t time = (uint64_t)rnd() << 20;
        const int before = x->c->presents, flushes = x->t.flushes;
        uam_gfx_capture_present(x->g, &s, time);
        feed(&x->t, x->c);
        CHECK(x->c->presents == before + 1 && x->t.flushes == flushes + 1 && x->c->time == time &&
              x->c->shown.addr == s.addr && x->c->shown.format == s.format && x->c->shown.w == s.w,
              "a frame");
        compare(x, &s, "a shown surface");
    }
    CHECK(x->only ? !x->m.reads : x->m.reads == x->plain.reads, "%llu reads, %llu without a capture",
          ULL(x->m.reads), ULL(x->plain.reads));
    CHECK(x->only || !memcmp(x->m.ram, x->plain.ram, SIZE), "the capture changed memory");
}

/* The machine goes back to where it was at `saved`. */
static void restore(session *x)
{
    memcpy(x->m.ram, x->saved.ram, SIZE);
    memcpy(x->plain.ram, x->saved.ram, SIZE);
    uam_gfx_capture_resync(x->g);
}

static void test_sessions(void)
{
    static char name[64];
    int drawn = 0;
    for (unsigned i = 0; i < 24; i++) {
        const unsigned flags = i % 6 == 3 ? ONLY : i % 6 == 4 ? ROMS : i % 6 == 5 ? RESTORES : 0;
        snprintf(name, sizeof name, "session %u%s", i, flags == ONLY ? ", drawing nothing"
                 : flags == ROMS ? ", ROM" : flags ? ", restored" : "");
        where = name;
        session *x = begin(0x1234567 + i * 977, flags);
        int resets = 0;
        for (unsigned k = 0; k < 120; k++) {
            if (flags == RESTORES && k % 20 == 5)
                x->saved = x->m;
            if (flags == RESTORES && k % 20 == 19) {
                restore(x);
                resets++;
            }
            step(x);
        }
        CHECK(x->c->resets <= resets && x->c->resets + 1 >= resets, "%d resets of %d",
              x->c->resets, resets);
        CHECK(uam_gfx_reader_flags(x->c->r) == (flags == ONLY ? UAM_GFX_STREAM_ONLY : 0), "flags");
        drawn += x->drawn;
        end(x);
    }
    CHECK(drawn > 600, "only %d draws drew something", drawn);
}

/* ---- what is sent ------------------------------------------------------------------------------------------- */

static uam_gfx_state plain_state(void)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    s.ncolor = 1;
    s.color[0] = (uam_gfx_surface){ .addr = 0x1000, .pitch = 128, .w = 32, .h = 32,
        .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_LE };
    s.viewport = (uam_gfx_viewport){ 0, 32, 32, -32, 0, 1 };
    s.stream[0] = (uam_gfx_stream){ .addr = POS, .stride = 16, .type = UAM_GFX_V_F32, .ncomp = 4,
                                    .endian = UAM_ACC_LE };
    s.stream[1] = s.stream[0];
    s.tex[0] = (uam_gfx_texture){ .addr = 0x8000, .pitch = 64, .w = 16, .h = 16, .shape = UAM_GFX_TEX_2D,
        .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_LE };
    s.tex[3] = s.tex[0];            /* fps[0] does not sample it */
    s.tex[3].addr = 0x9000;
    return s;
}

static size_t draw_bytes(session *x, const uam_gfx_state *s, const uam_gfx_program *fp)
{
    const size_t before = x->t.n;
    uam_gfx_draw(x->g, s, vps[0], fp, NULL, &(uam_gfx_draw_info){ .count = 6 }, NULL);
    feed(&x->t, x->c);
    return x->t.n - before;
}

static void test_economy(void)
{
    where = "what is sent";
    session *x = begin(99, 0);
    uam_gfx_state s = plain_state();
    const size_t whole = 32 * 32 * 4 + 16 * 16 * 4 + 6 * 16;
    size_t n = draw_bytes(x, &s, fps[0]);
    CHECK(n > whole && n < whole + 1000, "the first draw: %zu bytes", n);
    n = draw_bytes(x, &s, fps[0]);
    CHECK(n == 8 + 32, "the same draw: %zu bytes", n);
    x->m.ram[0x8000 + 70] ^= 1;     /* a texel */
    n = draw_bytes(x, &s, fps[0]);
    CHECK(n == 8 + 32 + 8 + 8 + 1, "a byte of a texture: %zu bytes", n);
    x->m.ram[0x9000] ^= 1;          /* of a texture that no program samples */
    x->m.ram[0x8000 + 16 * 64] ^= 1;    /* after the texture */
    n = draw_bytes(x, &s, fps[0]);
    CHECK(n == 8 + 32, "what the draw does not read: %zu bytes", n);
    s.cull = UAM_GFX_CULL_BACK;
    n = draw_bytes(x, &s, fps[0]);
    CHECK(n == 8 + 32 + 8 + 42, "a member of the state: %zu bytes", n);
    n = x->t.n;
    uam_gfx_capture_present(x->g, &s.color[0], 5);
    CHECK(x->t.n - n == 8 + 8 + 19, "a frame: %zu bytes", x->t.n - n);
    s.color[0].addr = 0x4000;       /* cleared whole: not sent before */
    n = x->t.n;
    uam_gfx_clear(x->g, &s, UAM_GFX_CLEAR_COLOR(0), (const float[4]){ 1, 0, 0, 1 }, 0);
    CHECK(x->t.n - n < 100, "a clear: %zu bytes", x->t.n - n);
    memset(x->m.ram + 0x4000, 7, 4096);
    n = draw_bytes(x, &s, fps[0]);
    CHECK(n < 120, "4096 equal bytes: %zu bytes", n);

    /* More programs than there are slots, then the first again. */
    s.stream[1].type = UAM_GFX_V_NONE;
    uam_gfx_ins ins = { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
                        .src = { SRC(LITERAL, 0) } };
    for (unsigned i = 0; i < 2 * UAM_GFX_STREAM_PROGRAMS + 10; i++) {
        const float lit[4] = { (float)(i % 300) / 300, 0, 0, 1 };
        uam_gfx_program *p = program(UAM_GFX_STAGE_FRAGMENT, &ins, 1, lit, 1);
        draw_bytes(x, &s, p);
        draw_bytes(x, &s, p);
        uam_gfx_program_destroy(p);
        uint8_t a[4], b[4];
        const uam_gfx_mem m = uam_gfx_reader_mem(x->c->r);
        CHECK(mem_peek(&x->m, 0x4000 + 16 * 132, a, 4) && m.read(m.ctx, 0x4000 + 16 * 132, b, 4) &&
              !memcmp(a, b, 4), "program %u draws another colour", i);
    }
    CHECK(x->c->made > 500 && x->c->made - x->c->gone <= (int)UAM_GFX_STREAM_PROGRAMS,
          "%d programs made, %d gone", x->c->made, x->c->gone);
    end(x);
}

/* A reader that begins at a RESET: the header, then the bytes from there on. */
static void test_reset(void)
{
    where = "a reader that begins later";
    session *x = begin(4242, RESTORES);
    for (unsigned k = 0; k < 30; k++)
        step(x);
    x->saved = x->m;
    restore(x);
    restore(x);                     /* twice is once */
    const size_t at = x->t.n;
    screen *late = screen_new();
    CHECK(uam_gfx_reader_feed(late->r, x->t.bytes, UAM_GFX_STREAM_HEADER) == UAM_OK, "a header");
    for (unsigned k = 0; k < 40; k++)
        step(x);
    CHECK(x->c->resets == 1 && x->t.bytes[at] == UAM_GFX_REC_RESET, "a RESET, one");
    CHECK(uam_gfx_reader_feed(late->r, x->t.bytes + at, x->t.n - at) == UAM_OK, "%s",
          uam_gfx_reader_error(late->r));
    CHECK(late->draws > 10 && !uam_gfx_reader_unknown(late->r), "%d draws", late->draws);
    const uam_gfx_surface all = { .addr = 0, .pitch = 512, .w = 128, .h = 256, .layout = UAM_GFX_LINEAR,
                                  .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_LE };
    uam_gfx_capture_present(x->g, &all, 1);
    CHECK(uam_gfx_reader_feed(late->r, x->t.bytes + x->t.fed, x->t.n - x->t.fed) == UAM_OK, "more");
    feed(&x->t, x->c);
    const uam_gfx_mem a = uam_gfx_reader_mem(late->r), b = uam_gfx_reader_mem(x->c->r);
    CHECK(!differs(&a, &b, &all), "two readers, two pictures");
    screen_free(late);
    end(x);
}

/* A writer that closes after so many bytes: nothing more is asked of it, and no call notices. */
static void test_closed(void)
{
    static const size_t at[] = { 1, 17, 5000, 200000 };
    where = "a writer that closes";
    for (unsigned i = 0; i < sizeof at / sizeof *at; i++) {
        session *x = begin(777 + i, 0);
        x->t.closes_at = at[i];
        for (unsigned k = 0; k < 60; k++) {
            guest_writes(x);
            const call c = random_draw(false);
            uam_gfx_counts a, b;
            uam_gfx_draw(x->g, &c.s, NULL, c.fp ? fps[c.fp - 1] : NULL, &c.k, &c.d, &a);
            uam_gfx_draw(x->h, &c.s, NULL, c.fp ? fps[c.fp - 1] : NULL, &c.k, &c.d, &b);
            uam_gfx_capture_present(x->g, &c.s.color[0], k);
            CHECK(same_counts(&a, &b) && !memcmp(x->m.ram, x->plain.ram, SIZE), "it is noticed");
        }
        uam_gfx_capture_resync(x->g);
        CHECK(x->t.after == 1, "asked %d times after it closed at %zu", x->t.after, at[i]);
        end(x);
    }

    where = "refusals";
    mem *m = calloc(1, sizeof *m);
    tape t = { .m = m };
    uam_gfx *g = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, m });
    const uam_gfx_capture good = { .write = tape_write, .peek = tape_peek, .ctx = &t };
    uam_gfx_capture bad = good;
    bad.peek = NULL;
    CHECK(uam_gfx_capture_begin(g, &bad) == UAM_ERR_INVALID, "no peek");
    bad = good;
    bad.write = NULL;
    CHECK(uam_gfx_capture_begin(g, &bad) == UAM_ERR_INVALID, "no write");
    CHECK(uam_gfx_capture_begin(NULL, &good) == UAM_ERR_INVALID
          && uam_gfx_capture_begin(g, NULL) == UAM_ERR_INVALID && !t.n, "nothing");
    uam_gfx_capture_end(g);
    uam_gfx_capture_resync(g);
    const uam_gfx_state s = plain_state();
    uam_gfx_capture_present(g, &s.color[0], 1);
    CHECK(!t.n, "no capture");
    CHECK(uam_gfx_capture_begin(g, &good) == UAM_OK && t.n == UAM_GFX_STREAM_HEADER, "a header");
    CHECK(uam_gfx_capture_begin(g, &good) == UAM_ERR_INVALID && t.n == UAM_GFX_STREAM_HEADER, "two");
    uam_gfx_surface none = s.color[0];
    none.w = 0;
    uam_gfx_capture_present(g, &none, 1);
    uam_gfx_capture_present(g, NULL, 1);
    none = s.color[0];
    none.format = UAM_GFX_L8;       /* a texture's only */
    uam_gfx_capture_present(g, &none, 1);
    uam_gfx_draw(g, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 3, .prim = 9 }, NULL);
    uam_gfx_draw(g, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 2 }, NULL);
    uam_gfx_clear(g, &s, UAM_GFX_CLEAR_DEPTH, NULL, 0);
    uam_gfx_clear(g, &s, 0, NULL, 0);
    CHECK(t.n == UAM_GFX_STREAM_HEADER, "calls that do nothing write nothing");
    uam_gfx_capture_end(g);
    uam_gfx_capture_end(g);
    CHECK(t.n == UAM_GFX_STREAM_HEADER + 16, "the end, once");
    uam_gfx_destroy(g);
    free(t.bytes);
    free(m);
}

/* ---- the bytes ----------------------------------------------------------------------------------------- */

static void golden_text(char *buf, size_t n)
{
    buf[0] = 0;
    for (unsigned i = 0; i < 3; i++) {
        where = "golden";
        session *x = begin(31 + i, i == 1 ? ONLY : RESTORES);
        for (unsigned k = 0; k < 150; k++) {
            if (k == 60)
                x->saved = x->m;
            if (k == 100)
                restore(x);
            step(x);
        }
        uam_gfx_capture_end(x->g);
        uint64_t h = 0xCBF29CE484222325u;       /* FNV-1a */
        for (size_t b = 0; b < x->t.n; b++)
            h = (h ^ x->t.bytes[b]) * 0x100000001B3u;
        snprintf(buf + strlen(buf), n - strlen(buf), "stream %u: %zu bytes %016llx\n", i, x->t.n, ULL(h));
        end(x);
    }
}

static void check_golden(const char *path)
{
    char got[512], want[512] = "", line[256];
    golden_text(got, sizeof got);
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    while (fgets(line, sizeof line, fp))
        if (line[0] != '#')
            snprintf(want + strlen(want), sizeof want - strlen(want), "%s", line);
    fclose(fp);
    CHECK(!strcmp(got, want), "got\n%sgolden\n%s(another host: a rule of src/gfx/gfx_int.h is broken; "
          "this one: the format changed, and its version is to be raised)", got, want);
}

static int write_golden(const char *path)
{
    char text[512];
    golden_text(text, sizeof text);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_gfx_stream: the bytes of three streams, version %u\n%s", UAM_GFX_STREAM_VERSION,
            text);
    return fclose(fp) ? 1 : 0;
}

/* ---- bytes that are no stream --------------------------------------------------------------------------- */

static uam_status play(const uint8_t *b, size_t n)
{
    screen *c = screen_new();
    c->careful = true;
    const size_t cut = n ? below((unsigned)n) : 0;
    uam_status st = uam_gfx_reader_feed(c->r, b, cut);
    st = uam_gfx_reader_feed(c->r, b + cut, n - cut);
    CHECK((st == UAM_OK) == !uam_gfx_reader_error(c->r), "a reason, if refused");
    CHECK(uam_gfx_reader_feed(c->r, b, 0) == st, "it stays refused");
    screen_free(c);
    return st;
}

static void put32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> 8 * i);
}

static void test_hostile(void)
{
    where = "hostile bytes";
    session *x = begin(5, 0);
    for (unsigned k = 0; k < 12; k++)
        step(x);
    uam_gfx_capture_end(x->g);
    const size_t n = x->t.n;
    uint8_t *good = malloc(n), *b = malloc(2 * n);
    memcpy(good, x->t.bytes, n);
    end(x);
    size_t at[4096], nrec = 0;      /* where its records begin */
    for (size_t p = UAM_GFX_STREAM_HEADER; p < n && nrec < 4096; nrec++) {
        at[nrec] = p;
        p += 8 + ((size_t)good[p + 4] | (size_t)good[p + 5] << 8 | (size_t)good[p + 6] << 16);
    }
    CHECK(play(good, n) == UAM_OK, "the stream itself");
    CHECK(nrec > 40, "%zu records", nrec);

    /* A beginning of a stream is well-formed and not ended; a byte more is refused. */
    for (unsigned k = 0; k < 300; k++) {
        const size_t m = k < 40 ? k : below((unsigned)n);
        screen *c = screen_new();
        c->careful = true;
        CHECK(uam_gfx_reader_feed(c->r, good, m) == UAM_OK && !uam_gfx_reader_ended(c->r), "%zu bytes", m);
        screen_free(c);
    }
    memcpy(b, good, n);
    b[n] = 0;
    CHECK(play(b, n + 1) == UAM_ERR_INVALID, "a byte after the end");
    for (unsigned i = 0; i < UAM_GFX_STREAM_HEADER; i++) {
        memcpy(b, good, n);
        b[i] ^= 0x40;
        CHECK(play(b, n) == UAM_ERR_INVALID, "byte %u of the header", i);
    }
    CHECK(play(good + 16, n - 16) == UAM_ERR_INVALID, "no header");
    memcpy(b, good, 16);
    put32(b + 16, UAM_GFX_REC_MEMORY);
    put32(b + 20, UAM_GFX_STREAM_MAX_RECORD + 1);
    CHECK(play(b, 24) == UAM_ERR_INVALID, "a record longer than any");
    put32(b + 16, 0);
    put32(b + 20, 0);
    CHECK(play(b, 24) == UAM_ERR_INVALID, "a record of no type");

    unsigned refused = 0;
    for (unsigned k = 0; k < 2500; k++) {
        size_t m = n;
        memcpy(b, good, n);
        const size_t r = at[below((unsigned)nrec)], len = (size_t)b[r + 4] | (size_t)b[r + 5] << 8;
        switch (k % 6) {
        case 0:         /* bytes of a record, its head left alone */
            for (unsigned i = 1 + below(4); i; i--) {
                const size_t to = r + 8 + (len ? below((unsigned)(len < 64 ? len : 64)) : 0);
                b[to] = byte(256);
            }
            break;
        case 1:         /* any byte */
            for (unsigned i = 1 + below(6); i; i--) {
                const size_t to = 16 + below((unsigned)n - 16);
                b[to] = byte(256);
            }
            break;
        case 2: {       /* a word of a record: large, small or 0 */
            size_t to = r + 4 + 4 * below(1 + (unsigned)(len < 64 ? len : 64) / 4);
            to = to + 4 <= n ? to : r;
            const uint32_t small = below(3);
            put32(b + to, one_in(2) ? UINT32_MAX - small : small);
            break;
        }
        case 3: {       /* a record left out */
            const size_t next = r + 8 + len;
            if (next < n) {
                memmove(b + r, b + next, n - next);
                m = n - (next - r);
            }
            break;
        }
        case 4: {       /* a record twice */
            const size_t next = r + 8 + len;
            if (next < n) {
                memmove(b + next + (next - r), b + next, n - next);
                memcpy(b + next, b + r, next - r);
                m = n + (next - r);
            }
            break;
        }
        default: {      /* made-up records */
            m = 16;
            while (m + 400 < n && m < 20000) {
                const unsigned l = below(300);
                put32(b + m, 1 + below(17));
                put32(b + m + 4, l);
                for (unsigned i = 0; i < l; i++)
                    b[m + 8 + i] = (uint8_t)(one_in(2) ? 0 : rnd());
                m += 8 + l;
            }
            break;
        }
        }
        refused += play(b, m) != UAM_OK;
    }
    CHECK(refused > 1000 && refused < 2500, "%u of 2500 refused", refused);

    /* More memory than the reader takes. */
    uam_gfx_reader *small = uam_gfx_reader_create(&(uam_gfx_player){ .max_memory = 1 << 16 });
    CHECK(uam_gfx_reader_feed(small, good, n) == UAM_ERR_NOMEM && uam_gfx_reader_error(small),
          "a limit on memory");
    uam_gfx_reader_destroy(small);
    /* A player that listens to nothing. */
    uam_gfx_reader *deaf = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = NULL });
    CHECK(uam_gfx_reader_feed(deaf, good, n) == UAM_OK && uam_gfx_reader_ended(deaf), "no player");
    uam_gfx_reader_destroy(deaf);
    uam_gfx_reader_destroy(NULL);
    CHECK(!uam_gfx_reader_create(NULL), "no player at all");
    free(good);
    free(b);
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx_stream GOLDEN | --write FILE\n");
        return 2;
    }
    rng = 1;
    make_programs();
    int rc = 0;
    if (argc == 3) {
        rc = !strcmp(argv[1], "--write") ? write_golden(argv[2]) : 2;
    } else {
        test_sessions();
        test_economy();
        test_reset();
        test_closed();
        check_golden(argv[1]);
        test_hostile();
        printf("test_gfx_stream: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    }
    for (unsigned i = 0; i < NVP; i++)
        uam_gfx_program_destroy(vps[i]);
    for (unsigned i = 0; i < NFP; i++)
        uam_gfx_program_destroy(fps[i]);
    return rc || n_failed;
}

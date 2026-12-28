/*
 * gfxtoy.c - A 3D device for ember's own tests (gfxtoy.h): registers in a table, state for the
 * 3D library made from them at each command, a timer that ends the command.
 *
 * What it shows a device's author: the library keeps nothing, so the registers, the code of the
 * programs and the timer are all there is to save; a program is made again from its code after a
 * restore; whatever a guest writes, the library refuses or draws, and the device bounds only how
 * much work one command can ask for.
 */
#include <string.h>

#include "uam/clock.h"
#include "uam/dev/gfx_capture.h"
#include "uam/gfx_ir.h"
#include "uam/regs.h"
#include "uam/state.h"

#include "gfxtoy.h"

#define NREGS (GFXTOY_SIZE / 4)

/* A program as the guest gave it, and what was made of it (not state). */
typedef struct code {
    uint32_t         nins, nlits;       /* 0 instructions: none */
    uint8_t          bytes[GFXTOY_MAX_INS * GFXTOY_INS_BYTES + GFXTOY_MAX_LITS * 16];
    uam_gfx_program *made;              /* NULL: none, or not made yet */
} code;

typedef struct gfxtoy {
    uam_reg_device rd;                  /* first: a table device is a device */
    uam_space     *space;
    uam_gfx       *gfx;
    uam_clock     *clock;
    uam_timer      timer;               /* the end of the command under way */
    uam_signal     irq;
    uint32_t       reg[NREGS];          /* every register, at its offset */
    uint32_t       result;              /* ERROR_CODE of the command under way */
    uint32_t       shown[4];            /* COLOR_ADDR .. COLOR_FORMAT of the last PRESENT */
    code           prog[2];             /* by enum uam_gfx_stage */
    code           reading;             /* a LOAD's, or a restore's, until it is taken */
} gfxtoy;

#define REG(t, off) ((t)->reg[(off) / 4])

static gfxtoy *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, gfxtoy, rd); }
static gfxtoy *of_brick(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), gfxtoy, rd.dev); }

/* ---- memory -------------------------------------------------------------------------- */

static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    gfxtoy *t = ctx;
    return uam_space_dma_read(t->space, &t->rd.dev, addr, buf, n) == UAM_OK;
}

static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    gfxtoy *t = ctx;
    return uam_space_dma_write(t->space, &t->rd.dev, addr, buf, n) == UAM_OK;
}

/* ---- programs -------------------------------------------------------------------------- */

static uint32_t le(const uint8_t *p, unsigned n)
{
    uint32_t v = 0;
    while (n--)
        v = v << 8 | p[n];
    return v;
}

static void decode(const uint8_t *p, uam_gfx_ins *in)
{
    *in = (uam_gfx_ins){
        .op = p[0], .scale = (int8_t)p[1], .sat = p[2], .prec = p[3], .file = p[4], .mask = p[5],
        .dst = (uint16_t)le(p + 6, 2), .cc_write = p[8], .cc_test = p[9], .cc_reg = p[10],
        .cc_swz = p[11], .unit = p[12], .target = p[13], .jump = (uint16_t)le(p + 14, 2),
    };
    for (unsigned i = 0; i < 3; i++) {
        const uint8_t *q = p + 16 + 8 * i;
        in->src[i] = (uam_gfx_src){ .index = (uint16_t)le(q, 2), .file = q[2], .swz = q[3],
                                    .abs = q[4], .neg = q[5], .rel = q[6] };
    }
}

static size_t code_bytes(const code *c)
{
    return c->nins * (size_t)GFXTOY_INS_BYTES + c->nlits * (size_t)16;
}

/* c's program, made if it is not there. false: it has code that is no program. */
static bool make(code *c, unsigned stage)
{
    static const char *const names[2] = { "vertex", "fragment" };
    uam_gfx_ins ins[GFXTOY_MAX_INS];
    float lits[GFXTOY_MAX_LITS * 4];
    char why[128] = "";
    if (c->made || !c->nins)
        return true;
    for (uint32_t i = 0; i < c->nins; i++)
        decode(c->bytes + i * GFXTOY_INS_BYTES, &ins[i]);
    for (uint32_t i = 0; i < c->nlits * 4; i++) {
        const uint32_t bits = le(c->bytes + c->nins * GFXTOY_INS_BYTES + i * 4, 4);
        memcpy(&lits[i], &bits, 4);
    }
    c->made = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)stage, .ins = ins,
        .nins = c->nins, .lits = lits, .nlits = c->nlits }, why, sizeof why);
    if (!c->made)
        uam_log(UAM_LOG_DEBUG, "gfxtoy", "the %s program is refused: %s", names[stage], why);
    return c->made != NULL;
}

/* Take what is in t->reading as a stage's code. One that is the same keeps its program: fuzz
 * iterations restore the same code again and again. */
static void take(gfxtoy *t, unsigned stage)
{
    code *c = &t->prog[stage];
    const code *r = &t->reading;
    if (c->nins == r->nins && c->nlits == r->nlits && !memcmp(c->bytes, r->bytes, code_bytes(r)))
        return;
    uam_gfx_program_destroy(c->made);
    c->made = NULL;
    c->nins = r->nins;
    c->nlits = r->nlits;
    memcpy(c->bytes, r->bytes, code_bytes(r));
}

static uint32_t load(gfxtoy *t, unsigned stage)
{
    const uint32_t size = REG(t, GFXTOY_CODE_SIZE), addr = REG(t, GFXTOY_CODE_ADDR);
    code *r = &t->reading;
    uint32_t error = 0;
    r->nins = size & 0xFFFF;
    r->nlits = size >> 16;
    if (r->nins > GFXTOY_MAX_INS || r->nlits > GFXTOY_MAX_LITS || (!r->nins && r->nlits)) {
        error = GFXTOY_E_PROGRAM;
    } else if (r->nins && !mem_read(t, addr, r->bytes, code_bytes(r))) {
        REG(t, GFXTOY_FAULT_ADDR) = addr;
        error = GFXTOY_E_MEMORY;
    }
    if (error)
        r->nins = r->nlits = 0;
    take(t, stage);
    if (!error && !make(&t->prog[stage], stage)) {
        t->prog[stage].nins = t->prog[stage].nlits = 0;
        error = GFXTOY_E_PROGRAM;
    }
    return error;
}

/* ---- the library's state from the registers --------------------------------------------- */

static uam_gfx_surface surface(uint32_t addr, uint32_t pitch, uint32_t size, uint32_t format)
{
    return (uam_gfx_surface){ .addr = addr, .pitch = pitch, .w = (uint16_t)size,
        .h = (uint16_t)(size >> 16), .format = (uint8_t)format, .layout = (uint8_t)(format >> 8),
        .endian = format >> 16 & 1 ? UAM_ACC_BE : UAM_ACC_LE };
}

static bool make_state(const gfxtoy *t, uam_gfx_state *s)
{
    memset(s, 0, sizeof *s);
    const uint32_t size = REG(t, GFXTOY_COLOR_SIZE), w = size & 0xFFFF, h = size >> 16;
    if (w > GFXTOY_MAX_DIM || h > GFXTOY_MAX_DIM)
        return false;
    s->ncolor = 1;
    s->color[0] = surface(REG(t, GFXTOY_COLOR_ADDR), REG(t, GFXTOY_COLOR_PITCH), size,
                          REG(t, GFXTOY_COLOR_FORMAT));
    if (REG(t, GFXTOY_DEPTH_FORMAT) & 0xFF)
        s->depth = surface(REG(t, GFXTOY_DEPTH_ADDR), REG(t, GFXTOY_DEPTH_PITCH), size,
                           REG(t, GFXTOY_DEPTH_FORMAT));
    s->viewport = (uam_gfx_viewport){ 0, (float)h, (float)w, -(float)h, 0, 1 };
    s->clip_z = UAM_GFX_CLIP_Z_ZERO;
    s->cull = REG(t, GFXTOY_CULL) & 3;
    const uint32_t d = REG(t, GFXTOY_DEPTH_TEST), b = REG(t, GFXTOY_BLEND);
    s->depth_test = (uam_gfx_depth){ d & 1, d >> 1 & 1, d >> 4 & 7 };
    s->blend = (uam_gfx_blend){ .on = b & 1, .src_rgb = b >> 4 & 15, .src_a = b >> 4 & 15,
                                .dst_rgb = b >> 8 & 15, .dst_a = b >> 8 & 15 };
    for (unsigned i = 0; i < GFXTOY_INPUTS; i++) {
        const uint32_t in = REG(t, GFXTOY_INPUT(i));
        if (in >> 16 & 0xFF)
            s->stream[i] = (uam_gfx_stream){
                .addr = REG(t, GFXTOY_VERTEX_ADDR) + (uint64_t)(in & 0xFFFF),
                .stride = REG(t, GFXTOY_VERTEX_STRIDE), .type = (uint8_t)(in >> 16),
                .ncomp = (uint8_t)(in >> 24), .endian = UAM_ACC_LE };
    }
    const uint32_t f = REG(t, GFXTOY_TEXTURE_FORMAT), k = REG(t, GFXTOY_TEXTURE_SAMPLER);
    if (f & 0xFF)
        s->tex[0] = (uam_gfx_texture){ .addr = REG(t, GFXTOY_TEXTURE_ADDR),
            .pitch = REG(t, GFXTOY_TEXTURE_PITCH), .w = (uint16_t)REG(t, GFXTOY_TEXTURE_SIZE),
            .h = (uint16_t)(REG(t, GFXTOY_TEXTURE_SIZE) >> 16), .format = (uint8_t)f,
            .layout = (uint8_t)(f >> 8), .endian = f >> 16 & 1 ? UAM_ACC_BE : UAM_ACC_LE,
            .shape = UAM_GFX_TEX_2D, .levels = k >> 8 & 15, .mag = k & 1, .min = k >> 1 & 1,
            .mip = k >> 2 & 3, .wrap_s = k >> 4 & 3, .wrap_t = k >> 6 & 3 };
    return true;
}

/* ---- commands ------------------------------------------------------------------------------ */

static uint32_t error_of(gfxtoy *t, uam_status st, uint64_t fault)
{
    if (st == UAM_OK)
        return 0;
    if (st != UAM_ERR_FAULT)
        return GFXTOY_E_STATE;
    REG(t, GFXTOY_FAULT_ADDR) = (uint32_t)fault;
    return GFXTOY_E_MEMORY;
}

static uint32_t clear(gfxtoy *t, const uam_gfx_state *s)
{
    const uint32_t c = REG(t, GFXTOY_CLEAR_COLOR), what = REG(t, GFXTOY_CLEAR_WHAT);
    const float rgba[4] = { (float)(c >> 16 & 255) / 255.0f, (float)(c >> 8 & 255) / 255.0f,
                            (float)(c & 255) / 255.0f, (float)(c >> 24) / 255.0f };
    /* a clear does not say where it failed */
    return error_of(t, uam_gfx_clear(t->gfx, s, (what & 1 ? UAM_GFX_CLEAR_COLOR(0) : 0) |
                    (what & 2 ? UAM_GFX_CLEAR_DEPTH : 0), rgba, REG(t, GFXTOY_CLEAR_DEPTH)), 0);
}

static uint32_t draw(gfxtoy *t, const uam_gfx_state *s)
{
    float consts[GFXTOY_CONSTS * 4];
    const uint32_t x = REG(t, GFXTOY_INDEX_FORMAT);
    uam_gfx_counts n;
    memcpy(consts, &REG(t, GFXTOY_CONST(0)), sizeof consts);
    for (unsigned i = 0; i < 2; i++)
        if (!make(&t->prog[i], i))
            return GFXTOY_E_PROGRAM;
    const uam_status st = uam_gfx_draw(t->gfx, s, t->prog[UAM_GFX_STAGE_VERTEX].made,
        t->prog[UAM_GFX_STAGE_FRAGMENT].made,
        &(uam_gfx_consts){ .vertex = consts, .fragment = consts, .nvertex = GFXTOY_CONSTS,
                           .nfragment = GFXTOY_CONSTS },
        &(uam_gfx_draw_info){ .prim = (uint8_t)(REG(t, GFXTOY_PRIMITIVE) & 3),
                              .count = REG(t, GFXTOY_VERTEX_COUNT),
                              .first = REG(t, GFXTOY_VERTEX_FIRST),
                              .index = { .addr = REG(t, GFXTOY_INDEX_ADDR), .type = (uint8_t)x,
                                         .endian = x >> 16 & 1 ? UAM_ACC_BE : UAM_ACC_LE } }, &n);
    REG(t, GFXTOY_SAMPLES) = (uint32_t)n.samples;
    return error_of(t, st, n.fault_addr);
}

static void update_irq(gfxtoy *t)
{
    uam_signal_set(&t->irq, (REG(t, GFXTOY_STATUS) & REG(t, GFXTOY_ENABLE) &
                             (GFXTOY_DONE | GFXTOY_ERROR)) != 0);
}

static void refuse(gfxtoy *t, uint32_t error)
{
    REG(t, GFXTOY_STATUS) |= GFXTOY_ERROR;
    REG(t, GFXTOY_ERROR_CODE) = error;
}

static uam_status command(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                          uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    gfxtoy *t = of_rd(rd);
    uam_gfx_state s;
    uint64_t ticks = 100;
    if (REG(t, GFXTOY_STATUS) & GFXTOY_BUSY) {
        refuse(t, GFXTOY_E_COMMAND);
        update_irq(t);
        return UAM_OK;
    }
    const bool sound = make_state(t, &s);
    switch (val) {
    case GFXTOY_CLEAR:
        t->result = sound ? clear(t, &s) : GFXTOY_E_STATE;
        ticks += (uint64_t)s.color[0].w * s.color[0].h / 16;
        break;
    case GFXTOY_DRAW:
        REG(t, GFXTOY_SAMPLES) = 0;
        if (REG(t, GFXTOY_VERTEX_COUNT) > GFXTOY_MAX_VERTICES || !sound) {
            t->result = GFXTOY_E_STATE;
            break;
        }
        t->result = draw(t, &s);
        ticks += 4 * (uint64_t)REG(t, GFXTOY_VERTEX_COUNT) + REG(t, GFXTOY_SAMPLES) / 4;
        break;
    case GFXTOY_PRESENT:
        memcpy(t->shown, &REG(t, GFXTOY_COLOR_ADDR), sizeof t->shown);
        REG(t, GFXTOY_FRAMES)++;
        uam_gfx_capture_present(t->gfx, &s.color[0], uam_device_now(&rd->dev));
        t->result = 0;
        ticks = 10;
        break;
    case GFXTOY_LOAD_VERTEX:
    case GFXTOY_LOAD_FRAGMENT: {
        const unsigned stage = val == GFXTOY_LOAD_VERTEX ? UAM_GFX_STAGE_VERTEX
                                                         : UAM_GFX_STAGE_FRAGMENT;
        t->result = load(t, stage);
        ticks = 50 + t->prog[stage].nins;
        break;
    }
    default:
        refuse(t, GFXTOY_E_COMMAND);
        update_irq(t);
        return UAM_OK;
    }
    REG(t, GFXTOY_STATUS) |= GFXTOY_BUSY;
    uam_clock_arm(t->clock, &t->timer, uam_device_now(&rd->dev) + ticks);
    return UAM_OK;
}

static void ended(void *ctx)
{
    gfxtoy *t = ctx;
    REG(t, GFXTOY_STATUS) = (REG(t, GFXTOY_STATUS) & ~GFXTOY_BUSY) | GFXTOY_DONE;
    if (t->result)
        refuse(t, t->result);
    update_irq(t);
}

bool test_gfxtoy_shown(void *ctx, uam_gfx_surface *s)
{
    const gfxtoy *t = UAM_CONTAINER_OF((uam_device *)ctx, gfxtoy, rd.dev);
    *s = surface(t->shown[0], t->shown[1], t->shown[2], t->shown[3]);
    return REG(t, GFXTOY_FRAMES) != 0;
}

/* ---- registers ------------------------------------------------------------------------------- */

static uam_status line_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update_irq(of_rd(rd));
    return UAM_OK;
}

#define AT(n, o) .name = n, .off = (o), .width = 4, UAM_REG_AT(gfxtoy, reg[(o) / 4])
#define RW(n, o) { AT(n, o), .wmask = 0xFFFFFFFFu }

static const uam_field status_fields[] = { { "BUSY", 0, 1 }, { "DONE", 1, 1 }, { "ERROR", 2, 1 } };

static const uam_reg gfxtoy_regs[] = {
    { AT("ID", GFXTOY_ID), .reset = GFXTOY_ID_VALUE },
    { AT("STATUS", GFXTOY_STATUS), .w1c = GFXTOY_DONE | GFXTOY_ERROR, .write = line_write,
      .fields = status_fields, .nfields = 3 },
    { AT("ENABLE", GFXTOY_ENABLE), .wmask = GFXTOY_DONE | GFXTOY_ERROR, .write = line_write },
    { .name = "COMMAND", .off = GFXTOY_COMMAND, .width = 4, .write = command },
    { AT("ERROR_CODE", GFXTOY_ERROR_CODE) },
    { AT("FAULT_ADDR", GFXTOY_FAULT_ADDR) },
    { AT("SAMPLES", GFXTOY_SAMPLES) },
    { AT("FRAMES", GFXTOY_FRAMES) },
    RW("COLOR_ADDR", GFXTOY_COLOR_ADDR), RW("COLOR_PITCH", GFXTOY_COLOR_PITCH),
    RW("COLOR_SIZE", GFXTOY_COLOR_SIZE), RW("COLOR_FORMAT", GFXTOY_COLOR_FORMAT),
    RW("DEPTH_ADDR", GFXTOY_DEPTH_ADDR), RW("DEPTH_PITCH", GFXTOY_DEPTH_PITCH),
    RW("DEPTH_FORMAT", GFXTOY_DEPTH_FORMAT),
    RW("CLEAR_COLOR", GFXTOY_CLEAR_COLOR), RW("CLEAR_DEPTH", GFXTOY_CLEAR_DEPTH),
    RW("CLEAR_WHAT", GFXTOY_CLEAR_WHAT),
    RW("DEPTH_TEST", GFXTOY_DEPTH_TEST), RW("BLEND", GFXTOY_BLEND), RW("CULL", GFXTOY_CULL),
    RW("VERTEX_ADDR", GFXTOY_VERTEX_ADDR), RW("VERTEX_STRIDE", GFXTOY_VERTEX_STRIDE),
    RW("VERTEX_COUNT", GFXTOY_VERTEX_COUNT), RW("PRIMITIVE", GFXTOY_PRIMITIVE),
    RW("TEXTURE_ADDR", GFXTOY_TEXTURE_ADDR), RW("TEXTURE_PITCH", GFXTOY_TEXTURE_PITCH),
    RW("TEXTURE_SIZE", GFXTOY_TEXTURE_SIZE), RW("TEXTURE_FORMAT", GFXTOY_TEXTURE_FORMAT),
    RW("TEXTURE_SAMPLER", GFXTOY_TEXTURE_SAMPLER),
    RW("CODE_ADDR", GFXTOY_CODE_ADDR), RW("CODE_SIZE", GFXTOY_CODE_SIZE),
    RW("INDEX_ADDR", GFXTOY_INDEX_ADDR), RW("INDEX_FORMAT", GFXTOY_INDEX_FORMAT),
    RW("VERTEX_FIRST", GFXTOY_VERTEX_FIRST),
    { AT("INPUT", GFXTOY_INPUT(0)), .count = GFXTOY_INPUTS, .stride = 4, .wmask = 0xFFFFFFFFu },
    { AT("CONST", GFXTOY_CONST(0)), .count = GFXTOY_CONSTS * 4, .stride = 4, .wmask = 0xFFFFFFFFu },
};

/* After the registers' reset values. */
static void gfxtoy_reset(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    gfxtoy *t = of_rd(rd);
    if (t->clock)
        uam_clock_cancel(t->clock, &t->timer);
    t->result = 0;
    memset(t->shown, 0, sizeof t->shown);
    t->reading.nins = t->reading.nlits = 0;
    take(t, UAM_GFX_STAGE_VERTEX);
    take(t, UAM_GFX_STAGE_FRAGMENT);
    update_irq(t);
}

static const uam_reg_table gfxtoy_table = {
    .name = "gfxtoy", .regs = gfxtoy_regs, .nregs = UAM_ARRAY_LEN(gfxtoy_regs),
    .reset = gfxtoy_reset,
};

/* ---- the brick ---------------------------------------------------------------------------------- */

static void gfxtoy_seal(uam_brick *b)
{
    gfxtoy *t = of_brick(b);
    t->clock = uam_device_clock(&t->rd.dev);
}

static void gfxtoy_save(uam_brick *b, uam_state_writer *w)
{
    gfxtoy *t = of_brick(b);
    for (unsigned i = 0; i < NREGS; i++)
        uam_state_put_u32(w, t->reg[i]);
    uam_state_put_u32(w, t->result);
    for (unsigned i = 0; i < 4; i++)
        uam_state_put_u32(w, t->shown[i]);
    for (unsigned i = 0; i < 2; i++) {
        uam_state_put_u32(w, t->prog[i].nins);
        uam_state_put_u32(w, t->prog[i].nlits);
        uam_state_put_bytes(w, t->prog[i].bytes, code_bytes(&t->prog[i]));
    }
    uam_state_put_signal(w, &t->irq);
    uam_state_put_timer(w, &t->timer);
}

static void gfxtoy_restore(uam_brick *b, uam_state_reader *r)
{
    gfxtoy *t = of_brick(b);
    uam_gfx_capture_resync(t->gfx);
    for (unsigned i = 0; i < NREGS; i++)
        t->reg[i] = uam_state_get_u32(r);
    t->result = uam_state_get_u32(r);
    for (unsigned i = 0; i < 4; i++)
        t->shown[i] = uam_state_get_u32(r);
    for (unsigned i = 0; i < 2; i++) {
        t->reading.nins = uam_state_get_u32(r);
        t->reading.nlits = uam_state_get_u32(r);
        if (t->reading.nins > GFXTOY_MAX_INS || t->reading.nlits > GFXTOY_MAX_LITS) {
            uam_state_fail(r, "gfxtoy: a program longer than it holds");
            return;
        }
        uam_state_get_bytes(r, t->reading.bytes, code_bytes(&t->reading));
        take(t, i);
    }
    uam_state_get_signal(r, &t->irq);
    uam_state_get_timer(r, &t->timer);
}

static void gfxtoy_destroy(uam_brick *b)
{
    gfxtoy *t = of_brick(b);
    if (t->clock)
        uam_clock_cancel(t->clock, &t->timer);
    uam_gfx_program_destroy(t->prog[0].made);
    uam_gfx_program_destroy(t->prog[1].made);
    uam_gfx_destroy(t->gfx);
}

/* [1]: one that draws nothing. Its guests see other memory, so it is another brick, and a snapshot
 * of one is refused by the other. */
#define OPS(name) {                                                                             \
    .brick = { .kind = UAM_KIND_DEVICE, .type = name, .seal = gfxtoy_seal,                      \
               .reset = uam_regs_reset, .save = gfxtoy_save, .restore = gfxtoy_restore,         \
               .describe = uam_regs_describe, .destroy = gfxtoy_destroy },                      \
    .impl_min = 4, .impl_max = 4,                                                               \
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,      \
    .peek = uam_regs_peek, .regs = uam_regs_view,                                               \
}
static const uam_device_ops gfxtoy_ops[2] = { OPS("test,gfxtoy"), OPS("test,gfxtoy-capture") };

uam_device *test_gfxtoy_create(uam_machine *m, const char *name, uam_space *space,
                               uam_gfx_sink *sink, bool only)
{
    gfxtoy *t = uam_reg_device_new(m, name, sizeof(*t), &gfxtoy_ops[only], &gfxtoy_table);
    if (!t)
        return NULL;
    t->space = space ? space : uam_machine_space(m);
    uam_timer_init(&t->timer, ended, t);
    uam_signal_init(&t->irq);
    uam_line_out(&t->rd.dev.brick, "irq", &t->irq);
    t->gfx = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, t });
    if (!t->gfx) {
        uam_log(UAM_LOG_ERROR, "gfxtoy", "%s: out of memory", name);
        return NULL;        /* the machine frees the device */
    }
    uam_gfx_set_capture_only(t->gfx, only);
    if (sink && uam_gfx_capture_to(t->gfx, &t->rd.dev, t->space, sink) != UAM_OK)
        return NULL;
    return &t->rd.dev;
}

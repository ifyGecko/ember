/*
 * reader.c - Reading the stream of the 3D library's calls (uam/gfx_stream.h). The bytes may be
 * anything: each record is taken whole before it is looked at, every number is checked against
 * what it counts or names, and a call that the library would refuse is refused here, so that a
 * player gets none.
 */
#include <stdlib.h>

#include "stream_int.h"

struct uam_gfx_reader {
    uam_gfx_player   player;
    const char      *error;
    uam_status       status;
    bool             headed, ended;
    uint32_t         flags;
    uint64_t         records;
    uint8_t          buf[8 + UAM_GFX_STREAM_MAX_RECORD];
    size_t           have;              /* bytes of buf: the header, or the record under way */
    uam_gfxi_image   image;
    uint64_t         unknown;
    /* what the records have said */
    uam_gfx_state    state;
    float            consts[2][UAM_GFX_MAX_CONSTS * 4];
    uint32_t         nconsts[2];
    uam_gfx_program *program[UAM_GFX_STREAM_PROGRAMS];
    float           *inputs;            /* the next draw's */
    size_t           ninputs, room;     /* vectors */
};

static uam_status stop(uam_gfx_reader *r, uam_status st, const char *why)
{
    r->status = st;
    r->error = why;
    return st;
}
static uam_status refuse(uam_gfx_reader *r, const char *why)
{
    return stop(r, UAM_ERR_INVALID, why);
}

/* ---- memory --------------------------------------------------------------------------------- */

static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    uam_gfx_reader *r = ctx;
    return uam_gfxi_image_read(&r->image, addr, buf, n, &r->unknown);
}

static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    uam_gfx_reader *r = ctx;
    if (!n || addr > UINT64_MAX - (n - 1))
        return !n;
    for (size_t i = 0; i < n; ) {
        const unsigned lo = (unsigned)((addr + i) % UAM_GFXI_PAGE);
        const unsigned k = n - i < UAM_GFXI_PAGE - lo ? (unsigned)(n - i) : UAM_GFXI_PAGE - lo;
        const uam_gfxi_page *p = uam_gfxi_image_page(&r->image, addr + i, false);
        if (p && (p->b ? uam_gfxi_bits_any(p->b->hole, lo, lo + k) : p->hole))
            return false;
        i += k;
    }
    uam_gfxi_image_set(&r->image, addr, buf, 0, n);
    return true;
}

/* MEMORY, FILL, HOLE. */
static uam_status memory(uam_gfx_reader *r, unsigned type, uam_gfxi_io *x)
{
    uint64_t addr;
    uint32_t n;
    uint8_t value = 0;
    uam_gfxi_x64(x, &addr);
    if (type == UAM_GFX_REC_MEMORY)
        n = (uint32_t)x->left;
    else
        uam_gfxi_x32(x, &n);
    if (type == UAM_GFX_REC_FILL)
        uam_gfxi_x8(x, &value);
    if (x->bad || !n || n > UAM_GFX_STREAM_MAX_DATA || addr > UINT64_MAX - (n - 1))
        return refuse(r, "a range of memory that is none");
    if (type == UAM_GFX_REC_HOLE)
        uam_gfxi_image_hole(&r->image, addr, n);
    else
        uam_gfxi_image_set(&r->image, addr, type == UAM_GFX_REC_MEMORY ? x->in : NULL, value, n);
    if (type == UAM_GFX_REC_MEMORY)
        x->left = 0;
    if (!r->image.full && r->player.memory)
        r->player.memory(r->player.ctx, addr, n);
    return UAM_OK;
}

/* ---- programs, constants, vertices ------------------------------------------------------------- */

static void drop_program(uam_gfx_reader *r, unsigned i)
{
    if (r->program[i] && r->player.program)
        r->player.program(r->player.ctx, r->program[i], false);
    uam_gfx_program_destroy(r->program[i]);
    r->program[i] = NULL;
}

static uam_status program(uam_gfx_reader *r, uam_gfxi_io *x)
{
    uint16_t slot;
    uint8_t stage, none;
    uint32_t nins, nlits;
    uam_gfxi_x16(x, &slot);
    uam_gfxi_x8(x, &stage);
    uam_gfxi_x8(x, &none);
    uam_gfxi_x32(x, &nins);
    uam_gfxi_x32(x, &nlits);
    if (x->bad || slot >= UAM_GFX_STREAM_PROGRAMS || none || !nins || nins > UAM_GFX_MAX_INS ||
        nlits > UAM_GFX_MAX_INS || x->left != nins * (size_t)UAM_GFXI_INS_BYTES + nlits * (size_t)16)
        return refuse(r, "a program of another size than it says");
    uam_gfx_ins *ins = calloc(nins, sizeof *ins);
    float *lits = calloc(nlits + 1, 16);
    if (!ins || !lits) {
        free(ins);
        free(lits);
        return stop(r, UAM_ERR_NOMEM, "out of memory");
    }
    for (uint32_t i = 0; i < nins; i++)
        uam_gfxi_x_ins(x, &ins[i]);
    uam_gfxi_xf(x, lits, nlits * 4);
    const uam_gfx_code code = { .stage = stage, .nins = nins, .nlits = nlits, .ins = ins,
                                .lits = lits };
    const uam_status st = uam_gfx_program_check(&code, NULL, 0);
    uam_gfx_program *p = st == UAM_OK ? uam_gfx_program_create(&code, NULL, 0) : NULL;
    free(ins);
    free(lits);
    if (st == UAM_ERR_INVALID)
        return refuse(r, "a program that is none");
    if (!p)
        return stop(r, UAM_ERR_NOMEM, "out of memory");
    drop_program(r, slot);
    r->program[slot] = p;
    if (r->player.program)
        r->player.program(r->player.ctx, p, true);
    return UAM_OK;
}

static uam_status consts(uam_gfx_reader *r, uam_gfxi_io *x)
{
    uint8_t stage, none;
    uint16_t first, total, zero;
    uam_gfxi_x8(x, &stage);
    uam_gfxi_x8(x, &none);
    uam_gfxi_x16(x, &first);
    uam_gfxi_x16(x, &total);
    uam_gfxi_x16(x, &zero);
    if (x->bad || stage > UAM_GFX_STAGE_FRAGMENT || none || zero || total > UAM_GFX_MAX_CONSTS ||
        x->left % 16 || first + x->left / 16 > total)
        return refuse(r, "constants that are not there");
    uam_gfxi_xf(x, &r->consts[stage][first * 4u], (unsigned)(x->left / 4));
    r->nconsts[stage] = total;
    return UAM_OK;
}

static uam_status inputs(uam_gfx_reader *r, uam_gfxi_io *x)
{
    const size_t n = x->left / 16;
    if (!n || x->left % 16)
        return refuse(r, "vertices of a broken size");
    if (r->ninputs + n > (uint64_t)r->player.max_vertices * UAM_GFX_MAX_INPUTS)
        return refuse(r, "more vertices than the reader takes");
    if (r->ninputs + n > r->room) {
        const size_t room = 2 * (r->ninputs + n);
        float *v = calloc(room, 16);
        if (!v)
            return stop(r, UAM_ERR_NOMEM, "out of memory");
        if (r->ninputs)
            memcpy(v, r->inputs, r->ninputs * 16);
        free(r->inputs);
        r->inputs = v;
        r->room = room;
    }
    uam_gfxi_xf(x, r->inputs + r->ninputs * 4, (unsigned)(n * 4));
    r->ninputs += n;
    return UAM_OK;
}

/* ---- calls --------------------------------------------------------------------------------------- */

static uam_status clear(uam_gfx_reader *r, uam_gfxi_io *x)
{
    uint32_t what, zs;
    float rgba[4];
    uam_gfxi_x32(x, &what);
    uam_gfxi_xf(x, rgba, 4);
    uam_gfxi_x32(x, &zs);
    if (x->bad || !uam_gfxi_clear_ok(&r->state, what, rgba))
        return refuse(r, "a clear the library would refuse");
    if (r->player.clear)
        r->player.clear(r->player.ctx, &r->state, what, rgba, zs);
    return UAM_OK;
}

static uam_status draw(uam_gfx_reader *r, uam_gfxi_io *x)
{
    uam_gfxi_draw_rec d;
    float fixed[UAM_GFX_MAX_INPUTS * 4];
    uam_gfxi_x_draw(x, &d);
    if (x->bad || d.has_fixed > 1 || d.vp > UAM_GFX_STREAM_PROGRAMS || d.fp > UAM_GFX_STREAM_PROGRAMS)
        return refuse(r, "a draw that is none");
    if (d.has_fixed)
        uam_gfxi_xf(x, fixed, UAM_GFX_MAX_INPUTS * 4);
    const uam_gfx_program *vp = d.vp ? r->program[d.vp - 1] : NULL;
    const uam_gfx_program *fp = d.fp ? r->program[d.fp - 1] : NULL;
    if (x->bad || (d.vp && !vp) || (d.fp && !fp))
        return refuse(r, "a draw with a program that is not there");
    if (d.count > r->player.max_vertices)
        return refuse(r, "more vertices than the reader takes");
    if (r->ninputs != (uint64_t)d.count * d.ninputs)
        return refuse(r, "a draw with another number of vertices than came before it");
    const uam_gfx_draw_info info = { .prim = d.prim, .ninputs = d.ninputs, .count = d.count,
        .inputs = r->inputs, .first = d.first, .instance = d.instance,
        .fixed = d.has_fixed ? fixed : NULL, .index = d.index };
    if (!uam_gfxi_draw_ok(&r->state, vp, fp, &info))
        return refuse(r, "a draw the library would refuse");
    const uam_gfx_consts k = { .vertex = r->consts[0], .fragment = r->consts[1],
                               .nvertex = r->nconsts[0], .nfragment = r->nconsts[1] };
    if (r->player.draw)
        r->player.draw(r->player.ctx, &r->state, vp, fp, &k, &info);
    r->ninputs = 0;
    return UAM_OK;
}

static uam_status present(uam_gfx_reader *r, uam_gfxi_io *x)
{
    uint64_t time;
    uam_gfx_surface s;
    uam_gfxi_x64(x, &time);
    uam_gfxi_x_surface(x, &s);
    if (x->bad || !uam_gfxi_surface_ok(&s) ||
        !(uam_gfxi_is_color(s.format) || uam_gfxi_is_depth(s.format)))
        return refuse(r, "a frame that is no surface");
    if (r->player.present)
        r->player.present(r->player.ctx, time, &s);
    return UAM_OK;
}

/* ---- records -------------------------------------------------------------------------------------- */

static void forget(uam_gfx_reader *r)
{
    for (unsigned i = 0; i < UAM_GFX_STREAM_PROGRAMS; i++)
        drop_program(r, i);
    uam_gfxi_image_clear(&r->image);
    memset(&r->state, 0, sizeof r->state);
    memset(r->consts, 0, sizeof r->consts);
    memset(r->nconsts, 0, sizeof r->nconsts);
    r->ninputs = 0;
}

static uam_status one(uam_gfx_reader *r, uint32_t type, const uint8_t *p, uint32_t n)
{
    uam_gfxi_io x = { .in = p, .left = n };
    uam_status st = UAM_OK;
    switch (type) {
    case UAM_GFX_REC_RESET:
        forget(r);
        if (r->player.reset)
            r->player.reset(r->player.ctx);
        break;
    case UAM_GFX_REC_MEMORY: case UAM_GFX_REC_FILL: case UAM_GFX_REC_HOLE:
        st = memory(r, type, &x);
        break;
    case UAM_GFX_REC_RASTER: case UAM_GFX_REC_OUTPUT:
    case UAM_GFX_REC_SURFACE: case UAM_GFX_REC_STREAM: case UAM_GFX_REC_TEXTURE: {
        uint8_t i = 0;
        if (type != UAM_GFX_REC_RASTER && type != UAM_GFX_REC_OUTPUT)
            uam_gfxi_x8(&x, &i);
        const unsigned part = uam_gfxi_part_of(type, i);
        if (part == UAM_GFXI_PARTS)
            return refuse(r, "a part of the state that is none");
        uam_gfxi_x_part(&x, &r->state, part);
        break;
    }
    case UAM_GFX_REC_PROGRAM: st = program(r, &x); break;
    case UAM_GFX_REC_CONSTS:  st = consts(r, &x); break;
    case UAM_GFX_REC_INPUTS:  st = inputs(r, &x); break;
    case UAM_GFX_REC_CLEAR:   st = clear(r, &x); break;
    case UAM_GFX_REC_DRAW:    st = draw(r, &x); break;
    case UAM_GFX_REC_PRESENT: st = present(r, &x); break;
    case UAM_GFX_REC_END: {
        uint64_t records;
        uam_gfxi_x64(&x, &records);
        if (x.bad || records != r->records)
            return refuse(r, "the end, with another number of records");
        r->ended = true;
        break;
    }
    default:
        return refuse(r, "a record of no type");
    }
    if (st != UAM_OK)
        return st;
    if (x.bad || x.left)
        return refuse(r, "a record of a wrong length");
    /* the player's own writes count too */
    if (r->image.full)
        return stop(r, UAM_ERR_NOMEM, "more memory than the reader takes, or has");
    r->records++;
    return UAM_OK;
}

static uam_status header(uam_gfx_reader *r)
{
    static const uint8_t magic[4] = { 'U', 'A', 'M', 'G' };
    if (memcmp(r->buf, magic, 4))
        return refuse(r, "not a stream of 3D calls");
    if (uam_gfxi_get(r->buf + 4, 4, UAM_ACC_LE) != UAM_GFX_STREAM_VERSION)
        return refuse(r, "a stream of another version");
    r->flags = uam_gfxi_get(r->buf + 8, 4, UAM_ACC_LE);
    if ((r->flags & ~UAM_GFX_STREAM_ONLY) || uam_gfxi_get(r->buf + 12, 4, UAM_ACC_LE))
        return refuse(r, "a stream with a flag that is not known");
    r->headed = true;
    return UAM_OK;
}

uam_status uam_gfx_reader_feed(uam_gfx_reader *r, const void *bytes, size_t n)
{
    const uint8_t *p = bytes;
    while (n && r->status == UAM_OK) {
        if (r->ended)
            return refuse(r, "bytes after the end");
        size_t want = r->headed ? 8 : UAM_GFX_STREAM_HEADER;
        uint32_t len = 0;
        if (r->headed && r->have >= 8) {
            len = uam_gfxi_get(r->buf + 4, 4, UAM_ACC_LE);
            want += len;                /* checked when the head was whole */
        }
        const size_t k = n < want - r->have ? n : want - r->have;
        memcpy(r->buf + r->have, p, k);
        r->have += k;
        p += k;
        n -= k;
        if (r->have < want)
            break;
        if (!r->headed) {
            header(r);
            r->have = 0;
            continue;
        }
        if (want == 8) {                /* the head alone */
            len = uam_gfxi_get(r->buf + 4, 4, UAM_ACC_LE);
            if (len > UAM_GFX_STREAM_MAX_RECORD)
                return refuse(r, "a record longer than any");
            if (len)
                continue;
        }
        one(r, uam_gfxi_get(r->buf, 4, UAM_ACC_LE), r->buf + 8, len);
        r->have = 0;
    }
    return r->status;
}

/* ---- the reader --------------------------------------------------------------------------------------- */

uam_gfx_reader *uam_gfx_reader_create(const uam_gfx_player *p)
{
    uam_gfx_reader *r = p ? calloc(1, sizeof *r) : NULL;
    if (!r)
        return NULL;
    r->player = *p;
    r->status = UAM_OK;
    if (!r->player.max_vertices)
        r->player.max_vertices = UINT32_C(1) << 24;
    r->image.limit = p->max_memory ? p->max_memory : UINT64_C(1) << 30;
    return r;
}

void uam_gfx_reader_destroy(uam_gfx_reader *r)
{
    if (!r)
        return;
    forget(r);
    free(r->inputs);
    free(r);
}

bool uam_gfx_reader_ended(const uam_gfx_reader *r) { return r->ended; }
const char *uam_gfx_reader_error(const uam_gfx_reader *r) { return r->error; }
uint64_t uam_gfx_reader_records(const uam_gfx_reader *r) { return r->records; }
uint32_t uam_gfx_reader_flags(const uam_gfx_reader *r) { return r->flags; }
uint64_t uam_gfx_reader_unknown(const uam_gfx_reader *r) { return r->unknown; }
uam_gfx_mem uam_gfx_reader_mem(uam_gfx_reader *r)
{
    return (uam_gfx_mem){ mem_read, mem_write, r };
}

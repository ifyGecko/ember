/*
 * capture.c - Writing the 3D library's calls as a stream (uam/gfx_stream.h).
 *
 * Memory. The capture keeps an image of what the reader has been given: for every byte a call
 * names, what the run's memory held when the capture last looked. Before a call it compares the
 * memory the call can read with that, byte by byte, and sends what differs; what the call then
 * writes goes into the image, since the reader's own drawing writes it there too. So memory
 * that does not change is sent once, whoever changed what does, and no guess (a hash, a dirty bit) is
 * in it.
 *
 * A context that draws nothing (uam_gfx_set_capture_only) leaves the run's memory as it was, so the
 * image goes on saying what was seen there, a target keeps the reader's pixels, and only what the
 * guest itself writes into one is sent.
 *
 * Order: memory, then the parts of the state, the programs and the constants that changed, then the
 * call.
 */
#include <stdlib.h>

#include "stream_int.h"

/* Bytes that are the same and lie between two that are not are sent along, up to so many: a record
 * has a head of 16. Not where the run draws nothing: there they may be pixels of the reader's. */
#define GAP 16u
/* From here on equal bytes are a FILL. */
#define MIN_FILL 32u

typedef struct slot {
    uint8_t *bytes;             /* its PROGRAM record's payload after the slot's number; NULL: free */
    size_t   n;
    uint64_t hash;
} slot;

typedef struct capture {
    uam_gfxi_tap    tap;        /* first member */
    uam_gfx_capture c;
    bool            closed;     /* the writer said so, or memory ran out */
    bool            emptied;    /* closed, and what was kept is freed */
    bool            again;      /* a RESET is due */
    unsigned        gap;
    uint64_t        records;
    uint64_t        call;       /* number of the call under way */
    uam_gfxi_image  image;
    /* what the reader has */
    uint8_t         part[UAM_GFXI_PARTS][UAM_GFXI_MAX_PART];
    float           consts[2][UAM_GFX_MAX_CONSTS][4];
    uint32_t        nconsts[2];
    slot            slots[UAM_GFX_STREAM_PROGRAMS];
    unsigned        next_slot;
    /* memory about to be sent: a run of bytes, or of a hole (type 0: none) */
    unsigned        run;
    uint64_t        run_at;
    uint32_t        run_n;
    uint8_t         run_bytes[UAM_GFX_STREAM_MAX_DATA];
    uint8_t         page[UAM_GFXI_PAGE];
} capture;

static capture *of(uam_gfx *g) { return (capture *)(void *)g->tap; }

/* ---- records ------------------------------------------------------------------------------------ */

static void forget(capture *c)
{
    uam_gfxi_image_clear(&c->image);
    memset(c->part, 0, sizeof c->part);
    memset(c->consts, 0, sizeof c->consts);
    memset(c->nconsts, 0, sizeof c->nconsts);
    for (unsigned i = 0; i < UAM_GFX_STREAM_PROGRAMS; i++)
        free(c->slots[i].bytes);
    memset(c->slots, 0, sizeof c->slots);
    c->next_slot = 0;
}

static void put(capture *c, const void *bytes, size_t n)
{
    if (!c->closed && n && !c->c.write(c->c.ctx, bytes, n))
        c->closed = true;
}

static void record(capture *c, unsigned type, const void *head, size_t nhead, const void *body,
                   size_t nbody)
{
    uint8_t b[8 + 64];
    const uint32_t n = (uint32_t)(nhead + nbody);
    uam_gfxi_put(b, 4, UAM_ACC_LE, type);
    uam_gfxi_put(b + 4, 4, UAM_ACC_LE, n);
    if (nhead)
        memcpy(b + 8, head, nhead);     /* at most 64 */
    put(c, b, 8 + nhead);
    put(c, body, nbody);
    c->records++;
}

/* A call begins. */
static void begin(capture *c)
{
    c->call++;
    if (c->again && c->records) {
        forget(c);
        record(c, UAM_GFX_REC_RESET, NULL, 0, NULL, 0);
    }
    c->again = false;
}

/* ---- memory --------------------------------------------------------------------------------------- */

static void flush_run(capture *c)
{
    uint8_t head[13];
    uam_gfxi_io x = { .out = head, .left = sizeof head };
    const unsigned type = c->run;
    uint32_t n = c->run_n, same = 1;
    c->run = 0;
    if (!type)
        return;
    uam_gfxi_x64(&x, &c->run_at);
    if (type == UAM_GFX_REC_HOLE) {
        uam_gfxi_x32(&x, &n);
        record(c, UAM_GFX_REC_HOLE, head, 12, NULL, 0);
        return;
    }
    while (same < n && c->run_bytes[same] == c->run_bytes[0])
        same++;
    if (n >= MIN_FILL && same == n) {
        uam_gfxi_x32(&x, &n);
        uam_gfxi_x8(&x, &c->run_bytes[0]);
        record(c, UAM_GFX_REC_FILL, head, 13, NULL, 0);
    } else {
        record(c, UAM_GFX_REC_MEMORY, head, 8, c->run_bytes, n);
    }
}

/* n bytes (NULL: a hole), at most a page of them, to the reader; into the image too. */
static void send(capture *c, uint64_t addr, const uint8_t *bytes, uint32_t n)
{
    const unsigned type = bytes ? UAM_GFX_REC_MEMORY : UAM_GFX_REC_HOLE;
    if (c->run && (c->run != type || c->run_at + c->run_n != addr ||
                   c->run_n + n > UAM_GFX_STREAM_MAX_DATA))
        flush_run(c);
    if (!c->run) {
        c->run = type;
        c->run_at = addr;
        c->run_n = 0;
    }
    if (bytes) {
        memcpy(c->run_bytes + c->run_n, bytes, n);
        uam_gfxi_image_set(&c->image, addr, bytes, 0, n);
    } else {
        uam_gfxi_image_hole(&c->image, addr, n);
    }
    c->run_n += n;
}

static bool bit(const uint64_t *w, unsigned i) { return w[i / 64] >> i % 64 & 1; }

/* n bytes of page p from `lo` on, as they are now (NULL: a hole): send those that the reader does not
 * have; `seen`: hand them over as if it had. */
static void compare(capture *c, uam_gfxi_page *p, unsigned lo, const uint8_t *now, unsigned n,
                    bool seen)
{
    const uint64_t at = p->base + lo;
    const uam_gfxi_page_bytes *b = p->b;
    if (!now) {
        if (!(b ? uam_gfxi_bits_all(b->hole, lo, lo + n) : p->hole))
            send(c, at, NULL, n);
        return;
    }
    if (seen) {
        uam_gfxi_image_set(&c->image, at, now, 0, n);
        return;
    }
    if (b && uam_gfxi_bits_all(b->known, lo, lo + n) && !memcmp(b->data + lo, now, n))
        return;
    /* [from, to): to be sent, of which the last one differs. What it writes into the image
     * it has passed already. */
    unsigned from = 0, to = 0;
    for (unsigned i = 0; i < n; i++) {
        b = p->b;
        if (b && bit(b->known, lo + i) && b->data[lo + i] == now[i])
            continue;
        if (to && i - to > c->gap) {
            send(c, at + from, now + from, to - from);
            to = 0;
        }
        if (!to)
            from = i;
        to = i + 1;
    }
    if (to)
        send(c, at + from, now + from, to - from);
}

/* Read [addr, addr + n) of a page and compare it, by smaller pieces where some of it is not there. */
static void look(capture *c, uam_gfxi_page *p, unsigned lo, unsigned n, bool seen)
{
    const uint64_t at = p->base + lo;
    if (c->c.peek(c->c.ctx, at, c->page, n)) {
        compare(c, p, lo, c->page, n, seen);
        return;
    }
    if (n == 1) {
        compare(c, p, lo, NULL, 1, seen);
        return;
    }
    /* A page that is not there at all, mostly: ask for its ends first. */
    uint8_t one;
    if (n > 64 && !c->c.peek(c->c.ctx, at, &one, 1) && !c->c.peek(c->c.ctx, at + n - 1, &one, 1)) {
        unsigned i = 64;
        while (i < n && !c->c.peek(c->c.ctx, at + i, &one, 1))
            i += 64;
        /* every 64th byte is missing, and memory comes in pieces no smaller */
        if (i >= n) {
            compare(c, p, lo, NULL, n, seen);
            return;
        }
    }
    look(c, p, lo, n / 2, seen);
    look(c, p, lo + n / 2, n - n / 2, seen);
}

/* A call is about to use [addr, addr + n), modulo 2^64. */
static void sync(capture *c, uint64_t addr, uint64_t n, bool seen)
{
    while (n && !c->closed) {
        const unsigned lo = (unsigned)(addr % UAM_GFXI_PAGE);
        const unsigned k = n < UAM_GFXI_PAGE - lo ? (unsigned)n : UAM_GFXI_PAGE - lo;
        uam_gfxi_page *p = uam_gfxi_image_page(&c->image, addr, true);
        if (!p)
            return;
        /* Calls name the same bytes again and again: interleaved streams, an index buffer's vertices. */
        if (p->call != c->call || lo < p->lo || lo + k > p->hi) {
            look(c, p, lo, k, seen);
            if (!seen) {
                const bool joins = p->call == c->call && lo <= p->hi && lo + k >= p->lo;
                p->lo = joins && p->lo < lo ? p->lo : lo;
                p->hi = joins && p->hi > lo + k ? p->hi : lo + k;
                p->call = c->call;
            }
        }
        addr += k;
        n -= k;
    }
}

static void sync_surface(capture *c, const uam_gfx_surface *s, bool seen)
{
    const uint64_t row = (uint64_t)s->w * uam_gfx_format_size(s->format);
    if (s->layout != UAM_GFX_LINEAR || s->pitch == row) {
        sync(c, s->addr, row * s->h, seen);
        return;
    }
    for (unsigned y = 0; y < s->h; y++)
        sync(c, s->addr + (uint64_t)y * s->pitch, row, seen);
}

static void span(void *ctx, uint64_t addr, uint64_t n)
{
    sync(ctx, addr, n, false);
}

/* Elements [lo, hi] of a stream, hi - lo + 1 numbers that may wrap at 2^32. */
static void sync_elements(capture *c, const uam_gfx_stream *t, uint32_t lo, uint32_t hi)
{
    const uint64_t size = uam_gfxi_element_size(t);
    if (hi < lo) {
        sync_elements(c, t, lo, UINT32_MAX);
        lo = 0;
    }
    if (t->stride <= 256) {         /* with what lies between them: fewer, longer pieces */
        sync(c, t->addr + (uint64_t)lo * t->stride, (uint64_t)(hi - lo) * t->stride + size, false);
        return;
    }
    for (uint64_t i = lo; i <= hi && !c->closed; i++)
        sync(c, t->addr + i * t->stride, size, false);
}

/* What the draw's vertices are made of; `n` of them. */
static void sync_vertices(capture *c, uam_gfx *g, uint32_t n)
{
    const uam_gfx_draw_info *d = g->d;
    /* the inputs that the stage reads; the fixed one: the position, and attribute i from input i + 1 */
    const uint32_t mask = g->vp ? g->vp->inputs : (UINT32_C(2) << g->nattr) - 1;
    const unsigned size = d->index.type == UAM_GFX_INDEX_U16 ? 2 : 4;
    uint32_t lo = 0, hi = n - 1;
    bool dense = true;
    if (d->index.type) {
        uint64_t unknown = 0;
        sync(c, d->index.addr, (uint64_t)n * size, false);
        lo = UINT32_MAX;
        hi = 0;
        for (uint32_t i = 0; i < n && !c->closed; i++) {
            uint8_t b[4] = { 0 };
            if (!uam_gfxi_image_read(&c->image, d->index.addr + (uint64_t)i * size, b, size, &unknown))
                memset(b, 0, sizeof b);
            const uint32_t v = uam_gfxi_get(b, size, d->index.endian);
            lo = v < lo ? v : lo;
            hi = v > hi ? v : hi;
        }
        /* From the smallest to the largest at once, unless one far off would make that much. */
        dense = (uint64_t)hi - lo <= (uint64_t)n * 4 + 1024;
    }
    for (unsigned k = 0; k < UAM_GFX_MAX_INPUTS; k++) {
        const uam_gfx_stream *t = &g->s->stream[k];
        if (!t->type || !(mask >> k & 1))
            continue;
        if (t->divisor) {
            sync_elements(c, t, d->instance / t->divisor, d->instance / t->divisor);
        } else if (dense) {
            sync_elements(c, t, d->first + lo, d->first + hi);
        } else {
            uint64_t unknown = 0;
            for (uint32_t i = 0; i < n && !c->closed; i++) {
                uint8_t b[4] = { 0 };
                if (!uam_gfxi_image_read(&c->image, d->index.addr + (uint64_t)i * size, b, size,
                                         &unknown))
                    memset(b, 0, sizeof b);
                const uint32_t v = d->first + uam_gfxi_get(b, size, d->index.endian);
                sync_elements(c, t, v, v);
            }
        }
    }
}

/* ---- state, programs, constants --------------------------------------------------------------------- */

static void send_state(capture *c, const uam_gfx_state *state)
{
    uam_gfx_state s = *state;
    for (unsigned n = 0; n < UAM_GFXI_PARTS; n++) {
        uint8_t now[1 + UAM_GFXI_MAX_PART];
        uam_gfxi_io x = { .out = now + 1, .left = UAM_GFXI_MAX_PART };
        uam_gfxi_x_part(&x, &s, n);
        const size_t size = UAM_GFXI_MAX_PART - x.left;
        if (!memcmp(c->part[n], now + 1, size))
            continue;
        memcpy(c->part[n], now + 1, size);
        const unsigned type = uam_gfxi_part(n, &now[0]);
        const bool counted = type != UAM_GFX_REC_RASTER && type != UAM_GFX_REC_OUTPUT;
        record(c, type, NULL, 0, now + !counted, size + counted);
    }
}

/* The number of p's slot plus 1, once the reader has it there; 0 for no program. `other` is a number
 * whose slot is to stay. */
static uint16_t send_program(capture *c, const uam_gfx_program *p, uint16_t other)
{
    if (!p || c->closed)
        return 0;
    const size_t n = 12 + p->nins * (size_t)UAM_GFXI_INS_BYTES + p->nlits * (size_t)16;
    uint8_t *b = calloc(1, n);
    if (!b) {
        c->image.full = true;
        return 0;
    }
    uint8_t stage = p->stage, none = 0;
    uint32_t nins = p->nins, nlits = p->nlits;
    uam_gfxi_io x = { .out = b + 2, .left = n - 2 };        /* the slot goes in front */
    uam_gfxi_x8(&x, &stage);
    uam_gfxi_x8(&x, &none);
    uam_gfxi_x32(&x, &nins);
    uam_gfxi_x32(&x, &nlits);
    for (uint32_t i = 0; i < nins; i++) {
        uam_gfx_ins in = p->ins[i].i;
        uam_gfxi_x_ins(&x, &in);
    }
    uam_gfxi_xf(&x, p->lits, nlits * 4);
    uint64_t h = 0xCBF29CE484222325u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3u;
    for (unsigned i = 0; i < UAM_GFX_STREAM_PROGRAMS; i++) {
        const slot *s = &c->slots[i];
        if (s->bytes && s->hash == h && s->n == n && !memcmp(s->bytes, b, n)) {
            free(b);
            return (uint16_t)(i + 1);
        }
    }
    unsigned i = c->next_slot;
    if (i + 1 == other)
        i = (i + 1) % UAM_GFX_STREAM_PROGRAMS;
    c->next_slot = (i + 1) % UAM_GFX_STREAM_PROGRAMS;
    uint8_t number[2];
    uam_gfxi_put(number, 2, UAM_ACC_LE, i);
    record(c, UAM_GFX_REC_PROGRAM, number, 2, b + 2, n - 2);
    if (c->closed) {
        free(b);
        return 0;
    }
    free(c->slots[i].bytes);
    c->slots[i] = (slot){ b, n, h };
    return (uint16_t)(i + 1);
}

static void send_consts(capture *c, unsigned stage, const float *v, uint32_t n)
{
    n = !v ? 0 : n < UAM_GFX_MAX_CONSTS ? n : UAM_GFX_MAX_CONSTS;
    uint32_t lo = 0, hi = n;
    while (lo < hi && !memcmp(c->consts[stage][lo], v + lo * 4, 16))
        lo++;
    while (hi > lo && !memcmp(c->consts[stage][hi - 1], v + (hi - 1) * 4, 16))
        hi--;
    if (lo == hi && n == c->nconsts[stage])
        return;
    if (lo == hi)
        lo = hi = 0;
    uint8_t b[8 + 16 * UAM_GFX_MAX_CONSTS], s = (uint8_t)stage, none = 0;
    uint16_t first = (uint16_t)lo, total = (uint16_t)n, zero = 0;
    uam_gfxi_io x = { .out = b, .left = sizeof b };
    uam_gfxi_x8(&x, &s);
    uam_gfxi_x8(&x, &none);
    uam_gfxi_x16(&x, &first);
    uam_gfxi_x16(&x, &total);
    uam_gfxi_x16(&x, &zero);
    if (hi > lo) {
        memcpy(c->consts[stage][lo], v + lo * 4, (hi - lo) * 16);
        uam_gfxi_xf(&x, c->consts[stage][lo], (hi - lo) * 4);
    }
    c->nconsts[stage] = n;
    record(c, UAM_GFX_REC_CONSTS, NULL, 0, b, sizeof b - x.left);
}

/* The caller's own vertices: what does not come from memory. */
static void send_inputs(capture *c, const uam_gfx_draw_info *d, uint32_t count)
{
    enum { EACH = 1024 };
    uint8_t b[EACH * 16];
    uint64_t left = (uint64_t)count * d->ninputs;
    const float *v = d->inputs;
    while (left && !c->closed) {
        const unsigned n = left < EACH ? (unsigned)left : EACH;
        uam_gfxi_io x = { .out = b, .left = sizeof b };
        for (unsigned i = 0; i < n * 4; i++) {
            float f;
            memcpy(&f, &v[i], sizeof f);
            uam_gfxi_xf(&x, &f, 1);
        }
        record(c, UAM_GFX_REC_INPUTS, NULL, 0, b, n * (size_t)16);
        v += n * 4;
        left -= n;
    }
}

/* ---- the calls ---------------------------------------------------------------------------------------- */

/* Whether the stream cannot go on: it is closed, or the image or a program found no memory. */
static bool stopped(capture *c)
{
    if (c->image.full && !c->closed) {
        c->closed = true;
        if (c->c.failed)
            c->c.failed(c->c.ctx);
    }
    if (c->closed && !c->emptied) {
        c->emptied = true;
        forget(c);
    }
    return c->closed;
}

static void on_draw(uam_gfx *g, uint32_t count)
{
    capture *c = of(g);
    const uam_gfx_state *s = g->s;
    const uam_gfx_draw_info *d = g->d;
    if (stopped(c) || !count)
        return;
    begin(c);
    for (unsigned i = 0; i < s->ncolor; i++)
        sync_surface(c, &s->color[i], false);
    if (s->depth.format)
        sync_surface(c, &s->depth, false);
    for (unsigned i = 0; g->fp && i < UAM_GFX_MAX_UNITS; i++)
        if (g->fp->units >> i & 1)
            uam_gfxi_texture_spans(&s->tex[i], span, c);
    sync_vertices(c, g, count);
    flush_run(c);
    send_state(c, s);
    uam_gfxi_draw_rec r = { .prim = d->prim, .ninputs = d->ninputs, .has_fixed = d->fixed != NULL,
                            .count = count, .first = d->first, .instance = d->instance };
    if (d->index.type)
        r.index = d->index;
    r.vp = send_program(c, g->vp, 0);
    r.fp = send_program(c, g->fp, r.vp);
    send_consts(c, UAM_GFX_STAGE_VERTEX, g->k ? g->k->vertex : NULL, g->k ? g->k->nvertex : 0);
    send_consts(c, UAM_GFX_STAGE_FRAGMENT, g->k ? g->k->fragment : NULL,
                g->k ? g->k->nfragment : 0);
    if (stopped(c))
        return;
    send_inputs(c, d, count);
    uint8_t b[UAM_GFXI_DRAW_BYTES + UAM_GFX_MAX_INPUTS * 16];
    uam_gfxi_io x = { .out = b, .left = sizeof b };
    uam_gfxi_x_draw(&x, &r);
    if (d->fixed) {
        float fixed[UAM_GFX_MAX_INPUTS * 4];
        memcpy(fixed, d->fixed, sizeof fixed);
        uam_gfxi_xf(&x, fixed, UAM_GFX_MAX_INPUTS * 4);
    }
    record(c, UAM_GFX_REC_DRAW, NULL, 0, b, sizeof b - x.left);
}

/* Whether the clear leaves nothing of a surface as it was. Where some of it is not there, what lies
 * beside that stays too: a write is lost as a whole. */
static bool covers(capture *c, const uam_gfx_state *s, const uam_gfx_surface *t)
{
    if (s->scissor_on && (s->scissor.x || s->scissor.y || s->scissor.w < t->w ||
                          s->scissor.h < t->h))
        return false;
    const uint64_t row = (uint64_t)t->w * uam_gfx_format_size(t->format);
    const uint64_t pitch = t->layout == UAM_GFX_LINEAR ? t->pitch : row;
    for (unsigned y = 0; y < t->h; y++)
        for (uint64_t i = 0, n; i < row; i += n) {
            n = row - i < sizeof c->page ? row - i : sizeof c->page;
            if (!c->c.peek(c->c.ctx, t->addr + y * pitch + i, c->page, (size_t)n))
                return false;
        }
    return true;
}

static void on_clear(uam_gfx *g, const uam_gfx_state *s, unsigned what, const float *rgba, uint32_t zs)
{
    capture *c = of(g);
    if (stopped(c) || !what)
        return;
    begin(c);
    /* What is covered need not be sent before. */
    for (unsigned i = 0; i < s->ncolor; i++)
        if (what >> i & 1)
            sync_surface(c, &s->color[i], !s->color_keep[i] && covers(c, s, &s->color[i]));
    if (what & (UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL)) {
        const bool all = (what & UAM_GFX_CLEAR_DEPTH) &&
            (s->depth.format == UAM_GFX_D16 ||
             ((what & UAM_GFX_CLEAR_STENCIL) && !s->stencil[0].keep));
        sync_surface(c, &s->depth, all && covers(c, s, &s->depth));
    }
    flush_run(c);
    send_state(c, s);
    if (stopped(c))
        return;
    uint8_t b[24];
    uint32_t w = what;
    float v[4] = { 0, 0, 0, 0 };
    if (what & ((1u << UAM_GFX_MAX_COLOR) - 1))
        memcpy(v, rgba, sizeof v);
    uam_gfxi_io x = { .out = b, .left = sizeof b };
    uam_gfxi_x32(&x, &w);
    uam_gfxi_xf(&x, v, 4);
    uam_gfxi_x32(&x, &zs);
    record(c, UAM_GFX_REC_CLEAR, b, sizeof b, NULL, 0);
}

/* The call under way wrote n bytes, as the reader's will; or could not: then the reader has what
 * its own drawing put there, and is to be told what is. */
static void on_write(uam_gfx *g, uint64_t addr, const void *buf, size_t n, bool ok)
{
    capture *c = of(g);
    if (c->closed)
        return;
    if (ok)
        uam_gfxi_image_set(&c->image, addr, buf, 0, n);
    else if (addr <= UINT64_MAX - (n - 1))
        uam_gfxi_image_forget(&c->image, addr, n);
}

static void on_end(uam_gfx *g)
{
    capture *c = of(g);
    uint8_t b[8];
    uint64_t n = c->records;
    uam_gfxi_io x = { .out = b, .left = sizeof b };
    uam_gfxi_x64(&x, &n);
    record(c, UAM_GFX_REC_END, b, sizeof b, NULL, 0);
    forget(c);
    const uam_gfx_capture cfg = c->c;
    free(c);
    g->tap = NULL;
    if (cfg.ended)
        cfg.ended(cfg.ctx);
}

/* ---- the interface --------------------------------------------------------------------------------------- */

uam_status uam_gfx_capture_begin(uam_gfx *g, const uam_gfx_capture *cfg)
{
    if (!g || g->tap || !cfg || !cfg->write || !cfg->peek)
        return UAM_ERR_INVALID;
    capture *c = calloc(1, sizeof *c);
    if (!c)
        return UAM_ERR_NOMEM;
    c->tap = (uam_gfxi_tap){ on_draw, on_clear, on_write, on_end };
    c->c = *cfg;
    c->gap = g->only ? 0 : GAP;
    g->tap = &c->tap;
    uint8_t b[UAM_GFX_STREAM_HEADER] = { 'U', 'A', 'M', 'G' };
    uam_gfxi_put(b + 4, 4, UAM_ACC_LE, UAM_GFX_STREAM_VERSION);
    uam_gfxi_put(b + 8, 4, UAM_ACC_LE, g->only ? UAM_GFX_STREAM_ONLY : 0);
    put(c, b, sizeof b);
    return UAM_OK;
}

void uam_gfx_capture_present(uam_gfx *g, const uam_gfx_surface *s, uint64_t time)
{
    if (!g || !g->tap || of(g)->closed || !s || !uam_gfxi_surface_ok(s) ||
        !(uam_gfxi_is_color(s->format) || uam_gfxi_is_depth(s->format)))
        return;
    capture *c = of(g);
    begin(c);
    sync_surface(c, s, false);
    flush_run(c);
    if (stopped(c))
        return;
    uint8_t b[32];
    uam_gfx_surface t = *s;
    uam_gfxi_io x = { .out = b, .left = sizeof b };
    uam_gfxi_x64(&x, &time);
    uam_gfxi_x_surface(&x, &t);
    record(c, UAM_GFX_REC_PRESENT, b, sizeof b - x.left, NULL, 0);
    if (!c->closed && c->c.flush)
        c->c.flush(c->c.ctx);
}

void uam_gfx_capture_resync(uam_gfx *g)
{
    if (g && g->tap)
        of(g)->again = true;
}

void uam_gfx_capture_end(uam_gfx *g)
{
    if (g && g->tap)
        g->tap->end(g);
}

void uam_gfx_set_capture_only(uam_gfx *g, bool on)
{
    g->only = on;
}
